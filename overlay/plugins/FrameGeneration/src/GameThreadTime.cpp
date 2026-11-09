#include "GameThreadTime.h"

#include <algorithm>
#include <array>
#include <format>
#include <intrin.h>
#include <string>

namespace gtt
{
	namespace
	{
		constexpr std::size_t kCats = static_cast<std::size_t>(Cat::kCount);
		constexpr std::size_t kMaxDepth = 32;

		struct Open
		{
			std::int64_t start = 0;  // QPC when this scope last became the innermost one
			Cat cat = Cat::kGame;
			bool cycles = false;     // this scope reads the thread's cycle time (waits only, outermost)
			std::uint64_t cycleStart = 0;
		};

		struct State
		{
			bool active = false;
			DWORD thread = 0;
			std::int64_t frequency = 0;

			std::array<Open, kMaxDepth> stack{};
			std::size_t depth = 0;
			int cyclesOpen = 0;

			// Since the last log line.
			std::array<std::int64_t, kCats> ticks{};   // exclusive wall time per category
			std::array<std::uint64_t, kCats> calls{};
			std::uint64_t ffxCycles = 0;   // thread cycles inside FFX's Present
			std::uint64_t waitCycles = 0;  // ...inside our other waits
			std::int64_t frameTicks = 0;
			std::int64_t maxFrameTicks = 0;
			std::uint64_t frameCycles = 0;
			std::uint64_t frames = 0;
			std::uint64_t offThread = 0;   // scopes or frame boundaries on another thread (not timed)
			std::uint64_t overflow = 0;    // scopes nested deeper than kMaxDepth (not timed)
			std::int64_t windowQpc = 0;
			std::uint64_t windowTsc = 0;

			std::int64_t lastBoundary = 0;
			std::uint64_t lastCycles = 0;
		};

		State& S() noexcept
		{
			static State state;
			return state;
		}

		std::int64_t Qpc() noexcept
		{
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			return now.QuadPart;
		}

		// CPU cycles this thread has run (TSC ticks; time spent waiting or descheduled is not counted).
		std::uint64_t ThreadCycles() noexcept
		{
			ULONG64 cycles = 0;
			QueryThreadCycleTime(GetCurrentThread(), &cycles);
			return cycles;
		}

		constexpr std::size_t Index(Cat a_cat) noexcept { return static_cast<std::size_t>(a_cat); }

		bool IsWait(Cat a_cat) noexcept { return a_cat == Cat::kFfxPresent || a_cat == Cat::kWait; }

		bool Enter(Cat a_cat) noexcept
		{
			auto& s = S();
			if (!s.active)
				return false;
			if (GetCurrentThreadId() != s.thread) {
				++s.offThread;
				return false;
			}
			if (s.depth >= kMaxDepth) {
				++s.overflow;
				return false;
			}
			const std::int64_t now = Qpc();
			if (s.depth > 0) {
				const Open& outer = s.stack[s.depth - 1];
				s.ticks[Index(outer.cat)] += now - outer.start;
			}
			Open& open = s.stack[s.depth++];
			open = Open{ now, a_cat, false, 0 };
			if (IsWait(a_cat) && s.cyclesOpen == 0) {
				open.cycles = true;
				open.cycleStart = ThreadCycles();
				++s.cyclesOpen;
			}
			++s.calls[Index(a_cat)];
			return true;
		}

		void Leave() noexcept
		{
			auto& s = S();
			if (s.depth == 0)
				return;
			const std::int64_t now = Qpc();
			const Open open = s.stack[--s.depth];
			s.ticks[Index(open.cat)] += now - open.start;
			if (open.cycles) {
				const std::uint64_t used = ThreadCycles() - open.cycleStart;
				(open.cat == Cat::kFfxPresent ? s.ffxCycles : s.waitCycles) += used;
				--s.cyclesOpen;
			}
			if (s.depth > 0)
				s.stack[s.depth - 1].start = now;
		}

		void Log(State& s, std::int64_t a_now)
		{
			if (s.frames == 0)
				return;
			const double frames = static_cast<double>(s.frames);
			const double qpcMs = 1000.0 / static_cast<double>(s.frequency);
			const auto perFrame = [&](Cat a_cat) { return static_cast<double>(s.ticks[Index(a_cat)]) * qpcMs / frames; };

			// The thread's cycle time counts TSC ticks: calibrate the TSC against QPC over the window.
			const double windowSeconds = static_cast<double>(a_now - s.windowQpc) / static_cast<double>(s.frequency);
			const double tscHz = windowSeconds > 0.0 ? static_cast<double>(__rdtsc() - s.windowTsc) / windowSeconds : 0.0;
			const auto cyclesMs = [&](std::uint64_t a_cycles) {
				return tscHz > 0.0 ? static_cast<double>(a_cycles) * 1000.0 / tscHz / frames : 0.0;
			};

			const double frameMs = static_cast<double>(s.frameTicks) * qpcMs / frames;
			const double busyMs = cyclesMs(s.frameCycles);
			const double present = perFrame(Cat::kPresent);
			const double postDisplay = perFrame(Cat::kPostDisplay);
			const double world = perFrame(Cat::kWorldHooks);
			const double upscaler = perFrame(Cat::kUpscalerHooks);
			const double work = present + postDisplay + world + upscaler;
			const double ffx = perFrame(Cat::kFfxPresent);
			const double ffxBusy = cyclesMs(s.ffxCycles);
			const double waits = perFrame(Cat::kWait);
			const double waitsBusy = cyclesMs(s.waitCycles);
			const double rest = (std::max)(0.0, frameMs - work - ffx - waits);
			// Our work is CPU time; what the thread ran beyond that, FFX's Present and our waits is the rest's.
			const double restBusy = std::clamp(busyMs - work - ffxBusy - waitsBusy, 0.0, rest);
			const std::uint64_t hookCalls = s.calls[Index(Cat::kPostDisplay)] + s.calls[Index(Cat::kWorldHooks)] +
			                                s.calls[Index(Cat::kUpscalerHooks)];

			REX::INFO("[FG-GPU1] game thread: {:.2f} ms/frame (max {:.1f}), busy {:.2f} | MGPU Scaling work {:.2f} ms: Present {:.2f}, "
					  "PostDisplay {:.2f}, world hooks {:.2f}, upscaler hooks {:.2f} | MGPU Scaling waiting {:.2f} ms: FFX Present "
					  "{:.2f} (busy {:.2f}), fence/latency/limiter waits {:.2f} | the rest {:.2f} ms (busy {:.2f}, waiting {:.2f}): the "
					  "game, other plugins, the D3D11 driver | {} frames, {:.1f} hook calls/frame{}{}",
				frameMs, static_cast<double>(s.maxFrameTicks) * qpcMs, busyMs, work, present, postDisplay, world, upscaler,
				ffx + waits, ffx, ffxBusy, waits, rest, restBusy, rest - restBusy, s.frames, static_cast<double>(hookCalls) / frames,
				s.offThread ? std::format(" | {} calls off the game thread (not timed)", s.offThread) : std::string(),
				busyMs > frameMs * 1.05 ? " | busy > frame: the cycle clock is not the TSC here, ignore busy" : "");
			if (s.overflow)
				REX::WARN("[FG-GPU1] game thread timing: {} scopes nested deeper than {} were not timed", s.overflow, kMaxDepth);
		}
	}

	void FrameBoundary() noexcept
	{
		auto& s = S();
		const DWORD thread = GetCurrentThreadId();
		if (!s.active) {
			LARGE_INTEGER frequency;
			QueryPerformanceFrequency(&frequency);
			s.frequency = frequency.QuadPart;
			s.thread = thread;
			s.lastBoundary = Qpc();
			s.lastCycles = ThreadCycles();
			s.windowQpc = s.lastBoundary;
			s.windowTsc = __rdtsc();
			s.active = true;
			REX::INFO("[FG-GPU1] game thread {}: timing where each frame goes (one line every 10 s)", thread);
			return;
		}
		if (thread != s.thread) {
			++s.offThread;
			return;
		}

		const std::int64_t now = Qpc();
		const std::uint64_t cycles = ThreadCycles();
		const std::int64_t frame = now - s.lastBoundary;
		s.frameTicks += frame;
		s.maxFrameTicks = (std::max)(s.maxFrameTicks, frame);
		s.frameCycles += cycles - s.lastCycles;
		++s.frames;
		s.lastBoundary = now;
		s.lastCycles = cycles;

		if (now - s.windowQpc >= 10 * s.frequency) {
			Log(s, now);
			s.ticks = {};
			s.calls = {};
			s.ffxCycles = 0;
			s.waitCycles = 0;
			s.frameTicks = 0;
			s.maxFrameTicks = 0;
			s.frameCycles = 0;
			s.frames = 0;
			s.offThread = 0;
			s.overflow = 0;
			s.windowQpc = now;
			s.windowTsc = __rdtsc();
		}
	}

	Scope::Scope(Cat a_cat) noexcept :
		counted(Enter(a_cat))
	{}

	Scope::~Scope()
	{
		if (counted)
			Leave();
	}
}
