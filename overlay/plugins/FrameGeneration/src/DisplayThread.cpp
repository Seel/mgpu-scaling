#include "DisplayThread.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <format>
#include <intrin.h>
#include <string>
#include <thread>

#include "DX12SwapChain.h"
#include "GameThreadTime.h"

namespace
{
	std::int64_t Qpc() noexcept
	{
		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);
		return now.QuadPart;
	}

	const char* KindName(DisplayThread::Kind a_kind) noexcept
	{
		switch (a_kind) {
		case DisplayThread::Kind::kEarlyUnpack:
			return "early unpack";
		case DisplayThread::Kind::kUpscale:
			return "FSR 4.1 submission";
		default:
			return "frame";
		}
	}

	const char* TransferKindName(TransferThread::Kind a_kind) noexcept
	{
		switch (a_kind) {
		case TransferThread::Kind::kGroup:
			return "early transfer";
		case TransferThread::Kind::kUpscale:
			return "FSR 4.1 forward";
		default:
			return "frame transfer";
		}
	}
}

bool DisplayThread::Start(UINT a_maxFramesInFlight)
{
	if (running)
		return true;
	{
		const std::lock_guard lock(mutex);
		if (alive) {
			REX::WARN("[FG-GPU1] display thread: the previous one has not ended yet; frames are presented from the game thread");
			return false;
		}
		maxInFlight = (std::max)(1u, a_maxFramesInFlight);
		stopping = false;
		discard = false;
		alive = true;
		queue.clear();
		framesPushed = 0;
		framesFinished = 0;
		statGameWaitTicks = 0;
		statGameWaitMax = 0;
		statGameWaits = 0;
		statGameFrames = 0;
	}
	fallback.store(false);

	LARGE_INTEGER qpf;
	QueryPerformanceFrequency(&qpf);
	frequency = qpf.QuadPart;
	windowQpc = Qpc();
	windowTsc = __rdtsc();

	try {
		std::thread(&DisplayThread::Run, this).detach();
	} catch (const std::exception& e) {
		{
			const std::lock_guard lock(mutex);
			alive = false;
		}
		REX::ERROR("[FG-GPU1] display thread: could not be started ({}); frames are presented from the game thread", e.what());
		return false;
	}
	running = true;
	return true;
}

bool DisplayThread::OnThisThread() const noexcept
{
	const DWORD id = threadId.load(std::memory_order_relaxed);
	return id != 0 && id == GetCurrentThreadId();
}

void DisplayThread::Push(const Work& a_work)
{
	{
		const std::lock_guard lock(mutex);
		// Dropping early work is harmless: Present's Unpack reads whatever was not read early, and
		// SecondaryUpscale::FinishSubmit queues an upscale that was not queued yet.
		if (!alive || stopping)
			return;
		queue.push_back(a_work);
	}
	workReady.notify_one();
}

bool DisplayThread::AcquireFrameSlot()
{
	const std::int64_t start = Qpc();
	std::unique_lock lock(mutex);
	bool waited = false;
	bool warned = false;
	while (alive && !stopping && framesPushed - framesFinished >= maxInFlight) {
		waited = true;
		if (workDone.wait_for(lock, std::chrono::seconds(2)) == std::cv_status::timeout && !warned &&
			framesPushed - framesFinished >= maxInFlight) {
			warned = true;
			REX::WARN("[FG-GPU1] display thread: frame {} has not left it for 2 s (in FFX's Present, or waiting for the "
					  "display GPU); the game thread keeps waiting",
				framesFinished + 1);
		}
	}
	if (!alive || stopping)
		return false;

	++framesPushed;
	++statGameFrames;
	if (waited) {
		const std::int64_t ticks = Qpc() - start;
		statGameWaitTicks += ticks;
		statGameWaitMax = (std::max)(statGameWaitMax, ticks);
		++statGameWaits;
	}
	return true;
}

void DisplayThread::CancelAcquiredFrame() noexcept
{
	{
		const std::lock_guard lock(mutex);
		if (framesPushed > framesFinished)
			--framesPushed;
	}
	workDone.notify_all();
}

void DisplayThread::EnqueueAcquiredFrame(const FramePacket& a_packet)
{
	{
		const std::lock_guard lock(mutex);
		if (!alive || stopping)
			return;
		Work work;
		work.kind = Kind::kFrame;
		work.slot = a_packet.slot;
		work.packet = a_packet;
		queue.push_back(std::move(work));
	}
	workReady.notify_one();
}

bool DisplayThread::PushFrame(const FramePacket& a_packet)
{
	if (!AcquireFrameSlot())
		return false;
	EnqueueAcquiredFrame(a_packet);
	return true;
}

bool DisplayThread::Stop(DWORD a_timeoutMs, bool a_discard) noexcept
{
	if (OnThisThread())
		return false;
	std::unique_lock lock(mutex);
	running = false;
	if (!alive)
		return true;
	stopping = true;
	if (a_discard) {
		if (!queue.empty())
			REX::INFO("[FG-GPU1] display thread: {} item(s) not started yet dropped; the process is ending", queue.size());
		queue.clear();
		discard = true;
	}
	workReady.notify_one();
	workDone.notify_all();
	if (workDone.wait_for(lock, std::chrono::milliseconds(a_timeoutMs), [this] { return !alive; }))
		return true;
	REX::WARN("[FG-GPU1] display thread: still busy after {} ms (in FFX's Present, or waiting for the display GPU)",
		a_timeoutMs);
	return false;
}

bool DisplayThread::Alive() noexcept
{
	const std::lock_guard lock(mutex);
	return alive;
}

void DisplayThread::AddFfxPresent(std::int64_t a_qpcTicks, std::uint64_t a_cycles, std::int64_t a_sinceGamePresent) noexcept
{
	statFfxTicks += a_qpcTicks;
	statFfxCycles += a_cycles;
	if (a_sinceGamePresent > 0) {
		statLagTicks += a_sinceGamePresent;
		statLagMax = (std::max)(statLagMax, a_sinceGamePresent);
	}
}

void DisplayThread::Run() noexcept
{
	threadId.store(GetCurrentThreadId());
	// The game-thread line times only the game thread; this thread logs its own line.
	gtt::IgnoreThisThread();
	SetThreadDescription(GetCurrentThread(), L"MGPU Scaling display thread");
	// FFX's Present paces the frames: it should run as soon as a frame is handed over.
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
	REX::INFO("[FG-GPU1] display thread {} started: the display GPU's half of each frame and FFX's Present run here; the "
			  "game thread may be up to {} frame(s) ahead of it",
		GetCurrentThreadId(), maxInFlight);

	std::int64_t idleStart = Qpc();
	for (;;) {
		Work work;
		UINT64 backlog = 0;
		{
			std::unique_lock lock(mutex);
			workReady.wait(lock, [this] { return stopping || !queue.empty(); });
			if (discard)
				queue.clear();  // process exit: nothing more for either GPU
			if (queue.empty())
				break;  // stopping, and everything handed over is done (or dropped)
			work = std::move(queue.front());
			queue.pop_front();
			if (work.kind == Kind::kFrame)
				backlog = framesPushed - framesFinished - 1;
		}

		const std::int64_t start = Qpc();
		statIdleTicks += start - idleStart;
		RunItem(work);
		const std::int64_t end = Qpc();
		statWorkTicks += end - start;
		idleStart = end;
		if (work.kind == Kind::kFrame) {
			++statFrames;
			statBacklogSum += backlog;
			statBacklogMax = (std::max)(statBacklogMax, backlog);
			{
				const std::lock_guard lock(mutex);
				++framesFinished;
			}
			workDone.notify_all();
		} else {
			++statEarly;
		}

		if (end - windowQpc >= 10 * frequency)
			LogStats(end);
	}

	REX::INFO("[FG-GPU1] display thread {} ended", GetCurrentThreadId());
	threadId.store(0);
	{
		const std::lock_guard lock(mutex);
		alive = false;
	}
	workDone.notify_all();
}

void DisplayThread::RunItem(Work& a_work) noexcept
{
	try {
		DX12SwapChain::GetSingleton()->RunDisplayWork(a_work);
		return;
	} catch (const std::exception& e) {
		REX::CRITICAL("[FG-GPU1] display thread: {} failed: {}; the game thread presents by itself again from its next frame",
			KindName(a_work.kind), e.what());
	} catch (...) {
		REX::CRITICAL("[FG-GPU1] display thread: {} failed (unknown exception); the game thread presents by itself again from "
					  "its next frame",
			KindName(a_work.kind));
	}
	++statErrors;
	RequestFallback();
}

void DisplayThread::LogStats(std::int64_t a_now)
{
	std::int64_t gameWaitTicks = 0;
	std::int64_t gameWaitMax = 0;
	UINT64 gameWaits = 0;
	UINT64 gameFrames = 0;
	{
		const std::lock_guard lock(mutex);
		gameWaitTicks = statGameWaitTicks;
		gameWaitMax = statGameWaitMax;
		gameWaits = statGameWaits;
		gameFrames = statGameFrames;
		statGameWaitTicks = 0;
		statGameWaitMax = 0;
		statGameWaits = 0;
		statGameFrames = 0;
	}

	if (statFrames) {
		const double frames = static_cast<double>(statFrames);
		const double qpcMs = 1000.0 / static_cast<double>(frequency);
		const double seconds = static_cast<double>(a_now - windowQpc) / static_cast<double>(frequency);
		// Thread cycle time counts TSC ticks: calibrated against QPC over the window, as the game-thread line does.
		const double tscHz = seconds > 0.0 ? static_cast<double>(__rdtsc() - windowTsc) / seconds : 0.0;
		const double work = static_cast<double>(statWorkTicks) * qpcMs / frames;
		const double ffx = static_cast<double>(statFfxTicks) * qpcMs / frames;
		const double ffxBusy = tscHz > 0.0 ? static_cast<double>(statFfxCycles) * 1000.0 / tscHz / frames : 0.0;
		const double gameFramesD = gameFrames ? static_cast<double>(gameFrames) : 1.0;
		REX::INFO("[FG-GPU1] display thread: {} frames ({:.1f}/s) | per frame {:.2f} ms of work: FFX Present {:.2f} (busy {:.2f}), "
				  "the rest {:.2f} (unpack, direct list, FSR 4.1 and FFX submissions, {} early items) | idle {:.2f} ms | from the "
				  "game's Present to FFX's avg {:.2f} ms max {:.1f} | frames waiting behind the current one avg {:.2f} max {} | the "
				  "game thread waited for this thread {:.2f} ms/frame (on {} of {} frames, max {:.2f} ms){}",
			statFrames, frames / (seconds > 0.0 ? seconds : 1.0), work, ffx, ffxBusy, (std::max)(0.0, work - ffx), statEarly,
			static_cast<double>(statIdleTicks) * qpcMs / frames, static_cast<double>(statLagTicks) * qpcMs / frames,
			static_cast<double>(statLagMax) * qpcMs, static_cast<double>(statBacklogSum) / frames, statBacklogMax,
			static_cast<double>(gameWaitTicks) * qpcMs / gameFramesD, gameWaits, gameFrames,
			static_cast<double>(gameWaitMax) * qpcMs,
			statErrors ? std::format(" | {} errors (see the CRITICAL lines)", statErrors) : std::string());
	}

	statFrames = 0;
	statEarly = 0;
	statWorkTicks = 0;
	statIdleTicks = 0;
	statFfxTicks = 0;
	statFfxCycles = 0;
	statLagTicks = 0;
	statLagMax = 0;
	statBacklogSum = 0;
	statBacklogMax = 0;
	statErrors = 0;
	windowQpc = a_now;
	windowTsc = __rdtsc();
}

// ---------------------------------------------------------------------------------------
// TransferThread

bool TransferThread::Start()
{
	if (running)
		return true;
	{
		const std::lock_guard lock(mutex);
		if (alive) {
			REX::WARN("[FG-GPU1] transfer thread: the previous one has not ended yet; transfers stay on the game thread");
			return false;
		}
		stopping = false;
		discard = false;
		alive = true;
		queue.clear();
	}

	try {
		std::thread(&TransferThread::Run, this).detach();
	} catch (const std::exception& e) {
		{
			const std::lock_guard lock(mutex);
			alive = false;
		}
		REX::ERROR("[FG-GPU1] transfer thread: could not be started ({}); transfers stay on the game thread", e.what());
		return false;
	}
	running = true;
	return true;
}

bool TransferThread::OnThisThread() const noexcept
{
	const DWORD id = threadId.load(std::memory_order_relaxed);
	return id != 0 && id == GetCurrentThreadId();
}

bool TransferThread::Push(const Work& a_work)
{
	{
		const std::lock_guard lock(mutex);
		if (!alive || stopping)
			return false;
		queue.push_back(a_work);
	}
	workReady.notify_one();
	return true;
}

bool TransferThread::Stop(DWORD a_timeoutMs, bool a_discard) noexcept
{
	if (OnThisThread())
		return false;
	std::unique_lock lock(mutex);
	running = false;
	if (!alive)
		return true;
	stopping = true;
	if (a_discard) {
		if (!queue.empty())
			REX::INFO("[FG-GPU1] transfer thread: {} item(s) not started yet dropped; the process is ending", queue.size());
		queue.clear();
		discard = true;
	}
	workReady.notify_one();
	if (workDone.wait_for(lock, std::chrono::milliseconds(a_timeoutMs), [this] { return !alive; }))
		return true;
	REX::WARN("[FG-GPU1] transfer thread: still busy after {} ms", a_timeoutMs);
	return false;
}

bool TransferThread::Alive() noexcept
{
	const std::lock_guard lock(mutex);
	return alive;
}

void TransferThread::Run() noexcept
{
	threadId.store(GetCurrentThreadId());
	gtt::IgnoreThisThread();
	SetThreadDescription(GetCurrentThread(), L"MGPU Scaling transfer thread");
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
	REX::INFO("[FG-GPU1] transfer thread {} started: render-GPU cross-adapter copies run here", GetCurrentThreadId());

	for (;;) {
		Work work;
		{
			std::unique_lock lock(mutex);
			workReady.wait(lock, [this] { return stopping || !queue.empty(); });
			if (discard)
				queue.clear();
			if (queue.empty())
				break;
			work = std::move(queue.front());
			queue.pop_front();
		}
		RunItem(work);
	}

	REX::INFO("[FG-GPU1] transfer thread {} ended", GetCurrentThreadId());
	threadId.store(0);
	{
		const std::lock_guard lock(mutex);
		alive = false;
	}
	workDone.notify_all();
}

void TransferThread::RunItem(Work& a_work) noexcept
{
	auto* sc = DX12SwapChain::GetSingleton();
	try {
		sc->RunTransferWork(a_work);
		return;
	} catch (const std::exception& e) {
		REX::CRITICAL("[FG-GPU1] transfer thread: {} failed: {}; handing back to the game thread",
			TransferKindName(a_work.kind), e.what());
	} catch (...) {
		REX::CRITICAL("[FG-GPU1] transfer thread: {} failed (unknown exception); handing back to the game thread",
			TransferKindName(a_work.kind));
	}
	if (a_work.kind == Kind::kFrame) {
		a_work.packet.transferred = false;
		sc->displayThread.EnqueueAcquiredFrame(a_work.packet);
	}
	sc->displayThread.RequestFallback();
}
