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

			// Phases between our Present calls, from points the hooks mark: 0 our Present returned to the
			// game, 1 the first world-pass hook, 2 the end of imagespace; the next FrameBoundary closes it.
			// Only frames that passed all three in order count (menus and loading screens skip some).
			std::array<std::int64_t, 3> pointQpc{};
			std::array<std::uint64_t, 3> pointCycles{};
			std::array<bool, 3> pointSeen{};
			std::array<std::int64_t, 3> phaseTicks{};
			std::array<std::uint64_t, 3> phaseCycles{};
			std::array<std::int64_t, 3> phaseMax{};
			std::uint64_t phaseFrames = 0;
		};

		State& S() noexcept
		{
			static State state;
			return state;
		}

		thread_local bool ignoredThread = false;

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

		bool IsWait(Cat a_cat) noexcept { return a_cat == Cat::kFfxPresent || a_cat == Cat::kWait || a_cat == Cat::kDisplayWait; }

		bool Enter(Cat a_cat) noexcept
		{
			auto& s = S();
			if (!s.active || ignoredThread)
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
			const double waitsBusy = cyclesMs(s.waitCycles);  // includes the display-thread waits (a sleep)
			// Second-GPU mode: FFX's Present runs on the display thread; the game thread only waits when it is
			// more frames ahead of it than there are slots.
			const double displayWait = perFrame(Cat::kDisplayWait);
			const bool displayThread = s.calls[Index(Cat::kDisplayWait)] > 0;
			const double rest = (std::max)(0.0, frameMs - work - ffx - waits - displayWait);
			// Our work is CPU time; what the thread ran beyond that, FFX's Present and our waits is the rest's.
			const double restBusy = std::clamp(busyMs - work - ffxBusy - waitsBusy, 0.0, rest);
			const std::uint64_t hookCalls = s.calls[Index(Cat::kPostDisplay)] + s.calls[Index(Cat::kWorldHooks)] +
			                                s.calls[Index(Cat::kUpscalerHooks)];

			REX::INFO("[FG-GPU1] game thread: {:.2f} ms/frame (max {:.1f}), busy {:.2f} | MGPU Scaling work {:.2f} ms: Present {:.2f}, "
					  "PostDisplay {:.2f}, world hooks {:.2f}, upscaler hooks {:.2f} | MGPU Scaling waiting {:.2f} ms: FFX Present "
					  "{:.2f} (busy {:.2f}), {}fence/latency/limiter waits {:.2f} | the rest {:.2f} ms (busy {:.2f}, waiting {:.2f}): the "
					  "game, other plugins, the D3D11 driver | {} frames, {:.1f} hook calls/frame{}{}",
				frameMs, static_cast<double>(s.maxFrameTicks) * qpcMs, busyMs, work, present, postDisplay, world, upscaler,
				ffx + waits + displayWait, ffx, ffxBusy,
				displayThread ? std::format("waiting for the display thread {:.2f}, ", displayWait) : std::string(), waits, rest,
				restBusy, rest - restBusy, s.frames, static_cast<double>(hookCalls) / frames,
				s.offThread ? std::format(" | {} calls off the game thread (not timed)", s.offThread) : std::string(),
				busyMs > frameMs * 1.05 ? " | busy > frame: the cycle clock is not the TSC here, ignore busy" : "");

			// Where in the frame the game thread spends its time, ours included (2026-11-09: some sessions sit at
			// half the frame cap with the thread idle half the time; this shows in which part it waits).
			if (s.phaseFrames) {
				const double phaseFrames = static_cast<double>(s.phaseFrames);
				const auto wall = [&](size_t a_phase) { return static_cast<double>(s.phaseTicks[a_phase]) * qpcMs / phaseFrames; };
				const auto busy = [&](size_t a_phase) {
					return tscHz > 0.0 ? static_cast<double>(s.phaseCycles[a_phase]) * 1000.0 / tscHz / phaseFrames : 0.0;
				};
				const auto most = [&](size_t a_phase) { return static_cast<double>(s.phaseMax[a_phase]) * qpcMs; };
				REX::INFO("[FG-GPU1] game thread phases: our Present returns -> first world-pass hook {:.2f} ms (busy {:.2f}, max {:.1f}) "
						  "| -> end of imagespace {:.2f} (busy {:.2f}, max {:.1f}) | -> next Present: UI, other plugins' Present hooks "
						  "(HighFPSPhysicsFix's limiter) {:.2f} (busy {:.2f}, max {:.1f}) | {} of {} frames",
					wall(0), busy(0), most(0), wall(1), busy(1), most(1), wall(2), busy(2), most(2), s.phaseFrames, s.frames);
			}
			if (s.overflow)
				REX::WARN("[FG-GPU1] game thread timing: {} scopes nested deeper than {} were not timed", s.overflow, kMaxDepth);
		}
	}

	void IgnoreThisThread() noexcept
	{
		ignoredThread = true;
	}

	namespace
	{
		void RecordPoint(size_t a_point) noexcept
		{
			auto& s = S();
			if (!s.active || ignoredThread || GetCurrentThreadId() != s.thread)
				return;
			// Each point once per frame, in order: a later point needs the earlier ones.
			if (s.pointSeen[a_point] || (a_point > 0 && !s.pointSeen[a_point - 1]))
				return;
			s.pointQpc[a_point] = Qpc();
			s.pointCycles[a_point] = ThreadCycles();
			s.pointSeen[a_point] = true;
		}
	}

	void PresentReturns() noexcept
	{
		auto& s = S();
		s.pointSeen = {};
		RecordPoint(0);
	}

	void At(Point a_point) noexcept
	{
		RecordPoint(static_cast<size_t>(a_point));
	}

	void FrameBoundary() noexcept
	{
		auto& s = S();
		if (ignoredThread)
			return;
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

		if (s.pointSeen[0] && s.pointSeen[1] && s.pointSeen[2]) {
			const std::array<std::int64_t, 4> qpc{ s.pointQpc[0], s.pointQpc[1], s.pointQpc[2], now };
			const std::array<std::uint64_t, 4> cyc{ s.pointCycles[0], s.pointCycles[1], s.pointCycles[2], cycles };
			for (size_t phase = 0; phase < 3; ++phase) {
				const std::int64_t ticks = qpc[phase + 1] - qpc[phase];
				s.phaseTicks[phase] += ticks;
				s.phaseCycles[phase] += cyc[phase + 1] - cyc[phase];
				s.phaseMax[phase] = (std::max)(s.phaseMax[phase], ticks);
			}
			++s.phaseFrames;
		}
		s.pointSeen = {};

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
			s.phaseTicks = {};
			s.phaseCycles = {};
			s.phaseMax = {};
			s.phaseFrames = 0;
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
