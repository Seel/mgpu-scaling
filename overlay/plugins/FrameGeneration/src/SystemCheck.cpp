#include "SystemCheck.h"

#include "CrossAdapterBridge.h"
#include "GameThreadTime.h"
#include "MGPUScaling.h"
#include "Upscaling.h"

#include <dxgi1_6.h>
#include <tlhelp32.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <format>
#include <intrin.h>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#	define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif

namespace syscheck
{
	namespace
	{
		// ntdll / powrprof, loaded at run time (no import libraries needed).
		using NtQuerySystemInformationFn = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
		using NtQueryTimerResolutionFn = LONG(NTAPI*)(PULONG, PULONG, PULONG);
		using NtQueryInformationThreadFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
		using PowerGetActiveSchemeFn = DWORD(WINAPI*)(HKEY, GUID**);
		using PowerReadFriendlyNameFn = DWORD(WINAPI*)(HKEY, const GUID*, const GUID*, const GUID*, PUCHAR, LPDWORD);

		constexpr ULONG kSystemProcessorPerformanceInformation = 8;

		// SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION (winternl.h), one per logical processor.
		struct CoreTimes
		{
			LARGE_INTEGER idle;
			LARGE_INTEGER kernel;  // includes idle
			LARGE_INTEGER user;
			LARGE_INTEGER reserved1[2];
			ULONG reserved2;
		};
		static_assert(sizeof(CoreTimes) == 48);

		// THREAD_BASIC_INFORMATION (NtQueryInformationThread, class 0): the thread's affinity mask.
		constexpr ULONG kThreadBasicInformation = 0;
		constexpr ULONG kThreadQuerySetWin32StartAddress = 9;
		struct ThreadBasic
		{
			LONG exitStatus;
			PVOID teb;
			HANDLE uniqueProcess;
			HANDLE uniqueThread;
			KAFFINITY affinity;
			LONG priority;
			LONG basePriority;
		};
		static_assert(sizeof(ThreadBasic) == 48);

		struct Gpu
		{
			winrt::com_ptr<IDXGIAdapter3> adapter;
			std::string name;
		};

		struct ReportRequest
		{
			bool pending = false;
			std::uint64_t frames = 0;
			std::uint64_t fgHits = 0;
			std::uint64_t fgSamples = 0;
			std::uint64_t moves = 0;
			DWORD topCpu = 0;
			std::uint32_t topCount = 0;
			double speed = 0.0;
			double wallSeconds = 0.0;
		};

		struct FileStamp
		{
			bool exists = false;
			FILETIME lastWrite{};
			DWORD sizeLow = 0;
			DWORD sizeHigh = 0;

			bool operator==(const FileStamp& a_other) const noexcept
			{
				return exists == a_other.exists && sizeLow == a_other.sizeLow && sizeHigh == a_other.sizeHigh &&
				       lastWrite.dwLowDateTime == a_other.lastWrite.dwLowDateTime &&
				       lastWrite.dwHighDateTime == a_other.lastWrite.dwHighDateTime;
			}
		};

		FileStamp StatFile(const char* a_path) noexcept
		{
			WIN32_FILE_ATTRIBUTE_DATA data{};
			if (!GetFileAttributesExA(a_path, GetFileExInfoStandard, &data))
				return {};
			return { true, data.ftLastWriteTime, data.nFileSizeLow, data.nFileSizeHigh };
		}

		struct State
		{
			bool started = false;
			DWORD thread = 0;
			HWND window = nullptr;
			Gpu render;
			Gpu display;

			NtQuerySystemInformationFn querySystem = nullptr;
			NtQueryTimerResolutionFn queryTimer = nullptr;
			NtQueryInformationThreadFn queryThread = nullptr;
			std::unordered_map<DWORD, std::uint64_t> threadCpu;  // CPU time (100 ns) per thread (background thread only)

			std::int64_t frequency = 0;
			std::int64_t windowStart = 0;
			std::vector<CoreTimes> cores;    // background thread only
			std::uint64_t processCpu = 0;    // kernel + user, 100 ns (background thread only)

			std::uint64_t frames = 0;
			std::uint64_t fgHits = 0;
			std::uint64_t fgSamples = 0;
			std::uint64_t moves = 0;
			DWORD lastCpu = ~0u;
			std::array<std::uint32_t, 64> perCpu{};

			std::mutex reportMutex;
			std::condition_variable reportCv;
			ReportRequest report;
		};

		State& S() noexcept
		{
			// Never destroyed: BackgroundWorker is detached and State holds DXGI adapters + sync primitives
			// that must not run destructors at DLL_PROCESS_DETACH on the ExitProcess path.
			static State* state = new State();
			return *state;
		}

		std::atomic<std::int64_t> sleepLast{ 0 };  // QPC ticks of the latest Sleep(1)
		std::atomic<std::int64_t> sleepMax{ 0 };   // ...the longest since the last line
		volatile std::uint64_t speedSink = 0;

		std::int64_t Qpc() noexcept
		{
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			return now.QuadPart;
		}

		std::string Narrow(const wchar_t* a_text)
		{
			std::string out;
			for (; a_text && *a_text; ++a_text)
				out += (*a_text < 0x80) ? static_cast<char>(*a_text) : '?';
			return out;
		}

		std::uint64_t FileTime(const FILETIME& a_time) noexcept
		{
			return (static_cast<std::uint64_t>(a_time.dwHighDateTime) << 32) | a_time.dwLowDateTime;
		}

		std::uint64_t ProcessCpu() noexcept
		{
			FILETIME created{}, exited{}, kernel{}, user{};
			if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
				return 0;
			return FileTime(kernel) + FileTime(user);
		}

		std::vector<CoreTimes> ReadCores(const State& a_s)
		{
			std::vector<CoreTimes> cores;
			if (!a_s.querySystem)
				return cores;
			cores.resize(64);
			ULONG length = 0;
			if (a_s.querySystem(kSystemProcessorPerformanceInformation, cores.data(),
					static_cast<ULONG>(cores.size() * sizeof(CoreTimes)), &length) < 0) {
				cores.clear();
				return cores;
			}
			cores.resize(length / sizeof(CoreTimes));
			return cores;
		}

		// A dependent chain of 64-bit multiply + rotate (~4 cycles per step on this CPU generation; unlike a
		// multiply-add chain the compiler cannot fold two steps into one) on the calling thread's core: the best
		// of two short runs (~0.025 ms total), as an equivalent clock. Only the change between good and slow sessions matters.
		double SpeedTestGHz(std::int64_t a_frequency) noexcept
		{
			constexpr int kSteps = 15000;
			double best = 0.0;
			for (int run = 0; run < 2; ++run) {
				std::uint64_t x = speedSink + 0x9E3779B97F4A7C15ull;
				const std::int64_t start = Qpc();
				for (int step = 0; step < kSteps; ++step)
					x = _rotl64(x * 6364136223846793005ull, 7);
				const std::int64_t ticks = Qpc() - start;
				speedSink = x;
				if (ticks > 0) {
					const double seconds = static_cast<double>(ticks) / static_cast<double>(a_frequency);
					best = (std::max)(best, 4.0 * kSteps / seconds / 1e9);
				}
			}
			return best;
		}

		std::string Vram(const Gpu& a_gpu)
		{
			if (!a_gpu.adapter)
				return {};
			DXGI_QUERY_VIDEO_MEMORY_INFO local{};
			DXGI_QUERY_VIDEO_MEMORY_INFO system{};
			if (FAILED(a_gpu.adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) ||
				FAILED(a_gpu.adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &system)))
				return {};
			constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
			return std::format("{} {:.1f} of {:.1f} GB{} (+{:.1f} GB in system memory)", a_gpu.name,
				static_cast<double>(local.CurrentUsage) / kGiB, static_cast<double>(local.Budget) / kGiB,
				local.CurrentUsage > local.Budget ? " OVER BUDGET" : "", static_cast<double>(system.CurrentUsage) / kGiB);
		}

		// "CPU 7", "CPUs 0-3, 7", or "any" for the whole process mask.
		std::string Cpus(KAFFINITY a_mask, KAFFINITY a_all)
		{
			if (a_mask == 0)
				return "?";
			if (a_mask == a_all)
				return "any";
			std::string out;
			int count = 0;
			for (int cpu = 0; cpu < 64;) {
				if (!(a_mask & (KAFFINITY{ 1 } << cpu))) {
					++cpu;
					continue;
				}
				int last = cpu;
				while (last + 1 < 64 && (a_mask & (KAFFINITY{ 1 } << (last + 1))))
					++last;
				out += std::format("{}{}", out.empty() ? "" : ",", last > cpu ? std::format("{}-{}", cpu, last) : std::to_string(cpu));
				count += last - cpu + 1;
				cpu = last + 1;
			}
			return (count == 1 ? "CPU " : "CPUs ") + out;
		}

		std::string ModuleOfAddress(const void* a_address)
		{
			if (!a_address)
				return {};
			HMODULE mod = nullptr;
			if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					reinterpret_cast<LPCWSTR>(a_address), &mod) ||
				!mod)
				return {};
			wchar_t path[MAX_PATH]{};
			const DWORD len = GetModuleFileNameW(mod, path, MAX_PATH);
			if (!len)
				return {};
			path[MAX_PATH - 1] = L'\0';
			const DWORD limit = (std::min)(len, static_cast<DWORD>(MAX_PATH - 1));
			const wchar_t* name = path;
			for (DWORD i = 0; i < limit; ++i) {
				if (path[i] == L'\\' || path[i] == L'/')
					name = path + i + 1;
			}
			const auto offset = reinterpret_cast<std::uintptr_t>(a_address) - reinterpret_cast<std::uintptr_t>(mod);
			return std::format("{}+{:#x}", Narrow(name), offset);
		}

		// The process's threads: how many, the process mask, and the busiest since the last line with their
		// CPU share, the cores they may run on, priority, name and start module. (2026-11-09: in slow
		// sessions the game's helper work ran on one core; this shows whether its threads are pinned and
		// which DLL owns each busy thread.)
		std::string Threads(State& a_s, double a_wallSeconds)
		{
			DWORD_PTR processMask = 0, systemMask = 0;
			GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask);
			const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
			if (snapshot == INVALID_HANDLE_VALUE)
				return {};

			struct Row
			{
				DWORD id;
				double percent;
				KAFFINITY affinity;
				int priority;
				const void* startAddress;
				std::string name;
			};
			std::vector<Row> rows;
			std::unordered_map<DWORD, std::uint64_t> cpuNow;
			size_t count = 0;
			const DWORD process = GetCurrentProcessId();
			THREADENTRY32 entry{};
			entry.dwSize = sizeof(entry);
			for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
				if (entry.th32OwnerProcessID != process)
					continue;
				++count;
				HANDLE thread = OpenThread(THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
				if (!thread)
					thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
				if (!thread)
					continue;
				FILETIME created{}, exited{}, kernel{}, user{};
				if (GetThreadTimes(thread, &created, &exited, &kernel, &user)) {
					const std::uint64_t cpu = FileTime(kernel) + FileTime(user);
					cpuNow[entry.th32ThreadID] = cpu;
					const auto previous = a_s.threadCpu.find(entry.th32ThreadID);
					if (previous != a_s.threadCpu.end() && a_wallSeconds > 0.0 && cpu >= previous->second) {
						const double percent = static_cast<double>(cpu - previous->second) / 1e7 / a_wallSeconds * 100.0;
						if (percent >= 3.0) {
							Row row{ entry.th32ThreadID, percent, 0, GetThreadPriority(thread), nullptr, {} };
							if (a_s.queryThread) {
								ThreadBasic basic{};
								if (a_s.queryThread(thread, kThreadBasicInformation, &basic, sizeof(basic), nullptr) >= 0)
									row.affinity = basic.affinity;
								PVOID startAddress = nullptr;
								if (a_s.queryThread(thread, kThreadQuerySetWin32StartAddress, &startAddress, sizeof(startAddress), nullptr) >= 0)
									row.startAddress = startAddress;
							}
							PWSTR description = nullptr;
							if (SUCCEEDED(GetThreadDescription(thread, &description)) && description) {
								row.name = Narrow(description);
								LocalFree(description);
							}
							if (row.id == a_s.thread)
								row.name = "game thread";
							rows.push_back(std::move(row));
						}
					}
				}
				CloseHandle(thread);
			}
			CloseHandle(snapshot);
			a_s.threadCpu = std::move(cpuNow);

			std::sort(rows.begin(), rows.end(), [](const Row& a_left, const Row& a_right) { return a_left.percent > a_right.percent; });
			std::string busiest;
			for (size_t index = 0; index < rows.size() && index < 8; ++index) {
				const auto& row = rows[index];
				const std::string mod = ModuleOfAddress(row.startAddress);
				busiest += std::format("{}{} {:.0f}% on {}{}{}{}", busiest.empty() ? "" : "; ", row.id, row.percent,
					Cpus(row.affinity, processMask), row.priority != THREAD_PRIORITY_NORMAL ? std::format(" prio {}", row.priority) : "",
					row.name.empty() ? "" : " \"" + row.name + "\"",
					mod.empty() ? "" : " [" + mod + "]");
			}
			return std::format("{} threads, process on {} | busiest: {}", count, Cpus(processMask, systemMask),
				busiest.empty() ? "none over 3%" : busiest);
		}

		void Log(State& a_s, const ReportRequest& a_req)
		{
			const double frames = static_cast<double>((std::max)(a_req.frames, std::uint64_t{ 1 }));
			const double fgSamples = static_cast<double>((std::max)(a_req.fgSamples, std::uint64_t{ 1 }));
			const double wallSeconds = a_req.wallSeconds;

			// Every core's load, the process's share, the whole machine's.
			std::string perCore;
			double allCores = 0.0;
			const auto cores = ReadCores(a_s);
			if (!cores.empty() && cores.size() == a_s.cores.size()) {
				for (size_t index = 0; index < cores.size(); ++index) {
					const auto total = (cores[index].kernel.QuadPart - a_s.cores[index].kernel.QuadPart) +
					                   (cores[index].user.QuadPart - a_s.cores[index].user.QuadPart);
					const auto idle = cores[index].idle.QuadPart - a_s.cores[index].idle.QuadPart;
					const double busy = total > 0 ? 100.0 * static_cast<double>(total - idle) / static_cast<double>(total) : 0.0;
					allCores += busy / 100.0;
					perCore += std::format("{}{:.0f}", perCore.empty() ? "" : " ", busy);
				}
			}
			const std::uint64_t processCpu = ProcessCpu();
			const double processCores = wallSeconds > 0.0 ?
			                                static_cast<double>(processCpu - a_s.processCpu) / 1e7 / wallSeconds :
			                                0.0;

			// Sleep(1) on a thread of this process: ~1-2 ms when the timer resolution the game (or
			// HighFPSPhysicsFix) asks for is honoured, ~15.6 ms when Windows ignores it.
			const double qpcMs = 1000.0 / static_cast<double>(a_s.frequency);
			const double sleepLastMs = static_cast<double>(sleepLast.load()) * qpcMs;
			const double sleepMaxMs = static_cast<double>(sleepMax.exchange(0)) * qpcMs;
			std::string timer;
			if (a_s.queryTimer) {
				ULONG coarsest = 0, finest = 0, current = 0;
				if (a_s.queryTimer(&coarsest, &finest, &current) >= 0)
					timer = std::format(", system timer {:.2f} ms", static_cast<double>(current) / 1e4);
			}

			std::string vram;
			if (!CrossAdapterBridge::GetSingleton()->Exiting()) {
				vram = Vram(a_s.render);
				if (a_s.display.adapter && a_s.display.adapter != a_s.render.adapter) {
					const std::string other = Vram(a_s.display);
					vram += (vram.empty() || other.empty() ? "" : ", ") + other;
				}
			}

			REX::INFO("[FG-GPU1] system: game thread on CPU {} ({:.0f}% of frames, moved {} times), speed test {:.2f} GHz | "
					  "per-core busy %: {} | this process {:.1f} cores, all processes {:.1f} | Sleep(1) {:.1f} ms (max {:.1f}){} | "
					  "game window in front {:.0f}% of frames | VRAM {}",
				a_req.topCpu, 100.0 * static_cast<double>(a_req.topCount) / frames, a_req.moves, a_req.speed,
				perCore.empty() ? "n/a" : perCore, processCores, allCores, sleepLastMs, sleepMaxMs, timer,
				100.0 * static_cast<double>(a_req.fgHits) / fgSamples, vram.empty() ? "n/a" : vram);

			if (const std::string threads = Threads(a_s, wallSeconds); !threads.empty())
				REX::INFO("[FG-GPU1] threads: {}", threads);

			a_s.cores = cores;
			a_s.processCpu = processCpu;
		}

		// Background monitor: runs the heavy 10 s diagnostics (CreateToolhelp32Snapshot, DXGI VRAM queries,
		// per-core CPU deltas, log formatting), the 2 s Sleep(1) probe, and the 1 s settings-file watch,
		// keeping all of those syscalls and multi-ms stalls off Fallout 4's game thread.
		void BackgroundWorker() noexcept
		{
			gtt::IgnoreThisThread();
			SetThreadDescription(GetCurrentThread(), L"MGPU Scaling background monitor");
			auto& s = S();
			s.cores = ReadCores(s);
			s.processCpu = ProcessCpu();
			Threads(s, 0.0);  // baseline per-thread CPU times

			FileStamp userStamp = StatFile(mgpu::kUserSettings);
			FileStamp defaultStamp = StatFile(mgpu::kDefaultSettings);
			auto nextSleepProbe = std::chrono::steady_clock::now() + std::chrono::seconds(2);
			auto nextIniCheck = std::chrono::steady_clock::now() + std::chrono::seconds(1);

			for (;;) {
				if (CrossAdapterBridge::GetSingleton()->Exiting())
					return;

				ReportRequest req{};
				{
					std::unique_lock lock(s.reportMutex);
					s.reportCv.wait_for(lock, std::chrono::seconds(1), [&] { return s.report.pending; });
					if (s.report.pending) {
						req = s.report;
						s.report.pending = false;
					}
				}
				if (CrossAdapterBridge::GetSingleton()->Exiting())
					return;

				if (req.pending)
					Log(s, req);

				const auto now = std::chrono::steady_clock::now();
				if (now >= nextIniCheck) {
					nextIniCheck = now + std::chrono::seconds(1);
					const FileStamp curUser = StatFile(mgpu::kUserSettings);
					const FileStamp curDefault = StatFile(mgpu::kDefaultSettings);
					if (!(curUser == userStamp) || !(curDefault == defaultStamp)) {
						userStamp = curUser;
						defaultStamp = curDefault;
						Upscaling::GetSingleton()->RequestSettingsReload();
					}
				}
				if (now >= nextSleepProbe) {
					nextSleepProbe = now + std::chrono::seconds(2);
					const std::int64_t start = Qpc();
					Sleep(1);
					const std::int64_t ticks = Qpc() - start;
					sleepLast.store(ticks, std::memory_order_relaxed);
					std::int64_t longest = sleepMax.load(std::memory_order_relaxed);
					while (ticks > longest && !sleepMax.compare_exchange_weak(longest, ticks)) {
					}
				}
			}
		}
	}

	void Start() noexcept
	{
		// Windows 11 runs processes it considers in the background with EcoQoS (lower clocks) and may ignore
		// their timer-resolution requests. A game that loses focus while it loads could stay that way; ask for
		// neither, ever. (Older Windows do not know the timer flag: then the clock part alone.)
		PROCESS_POWER_THROTTLING_STATE throttling{};
		throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
		throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
		throttling.StateMask = 0;
		bool optedOut = SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof(throttling));
		bool timerToo = optedOut;
		if (!optedOut) {
			throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
			optedOut = SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof(throttling));
		}
		REX::INFO("[FG-GPU1] Windows power throttling for this process: {}",
			!optedOut ? std::format("could not opt out (error {})", GetLastError()) :
			timerToo  ? std::string("opted out (full speed, timer resolution requests honoured)") :
						std::string("opted out of EcoQoS (full speed); this Windows has no timer-resolution switch"));

		std::string plan = "unknown";
		if (HMODULE powrprof = LoadLibraryW(L"powrprof.dll")) {
			const auto getActive = reinterpret_cast<PowerGetActiveSchemeFn>(GetProcAddress(powrprof, "PowerGetActiveScheme"));
			const auto readName = reinterpret_cast<PowerReadFriendlyNameFn>(GetProcAddress(powrprof, "PowerReadFriendlyName"));
			GUID* scheme = nullptr;
			if (getActive && readName && getActive(nullptr, &scheme) == ERROR_SUCCESS && scheme) {
				wchar_t name[256]{};
				DWORD size = sizeof(name);
				if (readName(nullptr, scheme, nullptr, nullptr, reinterpret_cast<PUCHAR>(name), &size) == ERROR_SUCCESS)
					plan = Narrow(name);
				LocalFree(scheme);
			}
		}
		REX::INFO("[FG-GPU1] power plan \"{}\", process priority class {:#x}, {} logical processors", plan,
			GetPriorityClass(GetCurrentProcess()), GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
	}

	void SetDevices(ID3D12Device* a_render, ID3D12Device* a_display, HWND a_window) noexcept
	{
		auto& s = S();
		s.window = a_window;
		winrt::com_ptr<IDXGIFactory4> factory;
		if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put()))))
			return;
		const auto open = [&](ID3D12Device* a_device, Gpu& a_gpu) {
			if (!a_device)
				return;
			if (FAILED(factory->EnumAdapterByLuid(a_device->GetAdapterLuid(), IID_PPV_ARGS(a_gpu.adapter.put()))))
				return;
			DXGI_ADAPTER_DESC1 desc{};
			if (SUCCEEDED(a_gpu.adapter->GetDesc1(&desc)))
				a_gpu.name = Narrow(desc.Description);
		};
		open(a_render, s.render);
		if (a_display != a_render)
			open(a_display, s.display);
	}

	void Frame() noexcept
	{
		auto& s = S();
		const std::int64_t now = Qpc();
		if (!s.started) {
			s.started = true;
			s.thread = GetCurrentThreadId();
			LARGE_INTEGER frequency;
			QueryPerformanceFrequency(&frequency);
			s.frequency = frequency.QuadPart;
			s.windowStart = now;
			if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
				s.querySystem = reinterpret_cast<NtQuerySystemInformationFn>(GetProcAddress(ntdll, "NtQuerySystemInformation"));
				s.queryTimer = reinterpret_cast<NtQueryTimerResolutionFn>(GetProcAddress(ntdll, "NtQueryTimerResolution"));
				s.queryThread = reinterpret_cast<NtQueryInformationThreadFn>(GetProcAddress(ntdll, "NtQueryInformationThread"));
			}

			// The game thread itself too: explicitly full speed.
			THREAD_POWER_THROTTLING_STATE throttling{};
			throttling.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
			throttling.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
			throttling.StateMask = 0;
			SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &throttling, sizeof(throttling));

			try {
				std::thread(BackgroundWorker).detach();
			} catch (...) {
			}
			REX::INFO("[FG-GPU1] system check: one \"system:\" line every 10 s (game thread {}, priority {})", s.thread,
				GetThreadPriority(GetCurrentThread()));
			return;
		}
		if (GetCurrentThreadId() != s.thread)
			return;

		++s.frames;
		const DWORD cpu = GetCurrentProcessorNumber();
		if (cpu != s.lastCpu) {
			if (s.lastCpu != ~0u)
				++s.moves;
			s.lastCpu = cpu;
		}
		if (cpu < s.perCpu.size())
			++s.perCpu[cpu];
		// Sample GetForegroundWindow every 16 frames instead of every frame (only reported as a 10 s %).
		if ((s.frames & 15) == 1) {
			++s.fgSamples;
			if (s.window && GetForegroundWindow() == s.window)
				++s.fgHits;
		}

		if (now - s.windowStart >= 10 * s.frequency) {
			std::uint32_t topCount = 0;
			DWORD topCpu = 0;
			for (DWORD c = 0; c < s.perCpu.size(); ++c) {
				if (s.perCpu[c] > topCount) {
					topCount = s.perCpu[c];
					topCpu = c;
				}
			}
			ReportRequest req{};
			req.pending = true;
			req.frames = s.frames;
			req.fgHits = s.fgHits;
			req.fgSamples = s.fgSamples;
			req.moves = s.moves;
			req.topCpu = topCpu;
			req.topCount = topCount;
			req.speed = SpeedTestGHz(s.frequency);
			req.wallSeconds = static_cast<double>(now - s.windowStart) / static_cast<double>(s.frequency);
			{
				const std::lock_guard lock(s.reportMutex);
				s.report = req;
			}
			s.reportCv.notify_one();

			s.windowStart = now;
			s.frames = 0;
			s.fgHits = 0;
			s.fgSamples = 0;
			s.moves = 0;
			s.perCpu = {};
		}
	}
}
