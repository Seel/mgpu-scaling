#pragma once

// DisplayThread - the display GPU's half of every frame on a thread of its own
// (plans/DISPLAY-THREAD.md, phase 2 of plans/CPU-BOUND.md). Second-GPU mode with FSR3 frame generation.
//
// Without it, the game's render thread calls DX12SwapChain::Present, which does both GPUs' work for the
// frame and ends in FFX's swap-chain Present. That Present first waits until FFX's presenter thread has
// composited the previous real frame, and FFX spins on the fence while it waits: ~3.2 ms of a 15 ms
// game-thread frame with frame generation on (CPU-BOUND.md, phase 1). All that time the game can neither
// simulate nor record the next frame, and the render GPU runs dry.
//
// With it, the game thread does only its own half of Present (the D3D11 work, the render GPU's copies:
// the bridge's side A), hands the frame over as a FramePacket and returns. This thread does everything
// that is submitted to the display GPU, in frame order:
//   kEarlyUnpack  a frame hook's lanes are on their way: the display GPU's copy queue reads them as they land
//   kUpscale      PostDisplay of a frame upscaled on the display GPU: FSR 4.1 is queued
//   kFrame        Present: the rest of the unpack, the frame's direct list (composite, FFX's prepare),
//                 FFX's Present, the display side's statistics (DX12SwapChain::PresentDisplaySide)
// One thread submitting everything for the display GPU in frame order keeps every queue in the same order
// as before; only the CPU work moves.
//
// Back-pressure: a frame slot is reused only after this thread finished the frame that used it last, so
// the game thread waits in PushFrame while frameSlots - 1 frames are pushed and not finished. With 2 slots
// the game may run one frame ahead of this thread, with 3 (bExtraFrameInFlight) two. The game thread's
// wait is timed (the game-thread line's "waiting for the display thread", and this thread's own line).
//
// This thread never touches D3D11 (the game's immediate context is not thread-safe). An exception here is
// caught and logged, and the game thread presents by itself again from its next frame on
// (FallbackRequested).

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>

#include "CrossAdapterBridge.h"
#include "FidelityFX.h"
#include "PostProcessSettings.h"

// Layout-identical to fo4hdr::CompositionConstants (48 bytes) exported by FO4Isotope_GetLastPresentationMapping.
struct IsotopePresentationMapping
{
	UINT width = 0;
	UINT height = 0;
	UINT mode = 0;
	float uiPaperWhiteNits = 250.0f;
	float sceneReferenceWhiteNits = 203.0f;
	float displayPeakNits = 1000.0f;
	UINT reserved0 = 0;
	UINT reserved1 = 0;
	UINT reserved2 = 0;
	UINT sharedUiEncoded = 0;
	UINT assumedContent = 0;
	float armorPeakUiRelative = 0.0f;
};
static_assert(sizeof(IsotopePresentationMapping) == 48);

// One game frame's display-GPU half, as the game thread hands it over at its Present.
struct FramePacket
{
	UINT slot = 0;                     // frame slot (the game thread's frameIndex)
	UINT64 bridgeFrame = 0;            // CrossAdapterBridge::SlotFrame(slot) after this frame's Transfer
	UINT64 d3d11FenceValue = 0;        // D3D11 signal value the render copy (or single-GPU display queue) waits for
	UINT extentWidth = 0;              // variable-lane render corner for this frame (TransferThread)
	UINT extentHeight = 0;
	LARGE_INTEGER presentQpc{};        // game thread's QPC at Present (for timeline stats)
	UINT syncInterval = 0;             // as FFX's Present gets it
	UINT flags = 0;
	bool crossAdapter = false;         // second GPU, transport up at Present
	bool transferred = false;          // the bridge's Transfer succeeded
	bool frameUpscaled = false;        // PostDisplay sent the scene for FSR 4.1 on the display GPU
	bool useUITiles = false;           // bSendUITilesOnly: this frame sent tileMap + tileAtlas instead of final frame
	uint32_t skipLaneMask = 0;         // lanes omitted from Transfer/Unpack for this frame
	bool wantFrameGeneration = false;  // the game's state allows it (the display side adds its own checks)
	float upscaleJitterX = 0.0f;       // the upscaler's jitter for this frame (render pixels)
	float upscaleJitterY = 0.0f;
	bool hasIsotopeMapping = false;    // FO4Isotope_GetLastPresentationMapping populated isotopeMapping
	IsotopePresentationMapping isotopeMapping{};
	PostProcessSettings postProcess{};  // live snapshot for RecordPresent (color grading on scene, UI & native frames)
	FidelityFX::FrameInputs ffx{};     // the game-state part (FidelityFX::CaptureGameState)
};

class DisplayThread
{
public:
	enum class Kind : std::uint8_t
	{
		kEarlyUnpack,
		kUpscale,
		kFrame
	};

	struct Work
	{
		Kind kind = Kind::kFrame;
		UINT slot = 0;
		UINT64 bridgeFrame = 0;  // kEarlyUnpack: CrossAdapterBridge::SlotFrame(slot) after the TransferGroup
		CrossAdapterBridge::LaneTiming timing = CrossAdapterBridge::LaneTiming::kPresent;
		FramePacket packet{};    // kFrame
	};

	DisplayThread() = default;
	DisplayThread(const DisplayThread&) = delete;
	DisplayThread& operator=(const DisplayThread&) = delete;

	// Game thread. a_maxFramesInFlight: frames pushed and not finished before PushFrame waits (slots - 1).
	// False (logged) when the thread could not be started.
	bool Start(UINT a_maxFramesInFlight);
	// The game thread hands frames over (Start succeeded, not stopped since). Game thread only.
	[[nodiscard]] bool Running() const noexcept { return running.load(std::memory_order_relaxed); }

	// Early work for the frame being assembled: queued, never waits.
	void Push(const Work& a_work);
	// A frame at the game thread's Present: waits while the maximum of frames is pushed and not finished.
	// False when the thread is stopping or gone: the caller presents the frame itself.
	bool PushFrame(const FramePacket& a_packet);

	// Split handoff when TransferThread runs ahead of DisplayThread: the game thread acquires a slot
	// (same back-pressure wait and stats as PushFrame), passes the frame to TransferThread, and
	// TransferThread calls EnqueueAcquiredFrame once Transfer completes. CancelAcquiredFrame undoes
	// AcquireFrameSlot if TransferThread refused the work (stopping).
	bool AcquireFrameSlot();
	void CancelAcquiredFrame() noexcept;
	void EnqueueAcquiredFrame(const FramePacket& a_packet);

	// Finishes what was pushed and ends the thread (waits up to a_timeoutMs). Running() is false afterwards.
	// a_discard (process exit): the work not started yet is dropped instead, so no further frame reaches
	// either GPU and FFX's Present is not called again; only the item in progress is finished.
	// True when the thread has ended (or never ran); false on a timeout, or on the display thread itself.
	// While it is still alive nobody else may present: FFX's Present may still be running there.
	bool Stop(DWORD a_timeoutMs, bool a_discard = false) noexcept;
	// The thread exists (it may be finishing its last work after Stop).
	[[nodiscard]] bool Alive() noexcept;

	// The display side asks the game thread to present by itself again.
	[[nodiscard]] bool FallbackRequested() const noexcept { return fallback.load(std::memory_order_acquire); }
	void RequestFallback() noexcept { fallback.store(true, std::memory_order_release); }

	[[nodiscard]] bool OnThisThread() const noexcept;

	// PresentDisplaySide, on this thread: the time in FFX's Present for the frame just done.
	void AddFfxPresent(std::int64_t a_qpcTicks, std::uint64_t a_cycles, std::int64_t a_sinceGamePresent) noexcept;

private:
	void Run() noexcept;
	void RunItem(Work& a_work) noexcept;
	void LogStats(std::int64_t a_now);

	std::mutex mutex;
	std::condition_variable workReady;  // this thread waits for work
	std::condition_variable workDone;   // the game thread waits for room, Stop for the end
	std::deque<Work> queue;
	UINT64 framesPushed = 0;
	UINT64 framesFinished = 0;
	UINT maxInFlight = 1;
	bool stopping = false;
	bool discard = false;                // Stop(.., true): drop the queue instead of finishing it
	bool alive = false;                  // the thread runs (set by Start, cleared by the thread as it ends)
	std::atomic<bool> running{ false };  // frames are handed over (Start .. Stop)
	std::atomic<bool> fallback{ false };
	std::atomic<DWORD> threadId{ 0 };

	// Statistics. The game thread's waits are added under `mutex`; the rest is this thread's own.
	std::int64_t statGameWaitTicks = 0;
	std::int64_t statGameWaitMax = 0;
	UINT64 statGameWaits = 0;
	UINT64 statGameFrames = 0;

	std::int64_t frequency = 0;
	std::int64_t windowQpc = 0;
	std::uint64_t windowTsc = 0;
	UINT64 statFrames = 0;
	UINT64 statEarly = 0;
	std::int64_t statWorkTicks = 0;   // everything this thread did (frames and early work)
	std::int64_t statIdleTicks = 0;   // waiting for work
	std::int64_t statFfxTicks = 0;
	std::uint64_t statFfxCycles = 0;
	std::int64_t statLagTicks = 0;    // game thread's Present -> FFX's Present for the same frame
	std::int64_t statLagMax = 0;
	UINT64 statBacklogSum = 0;        // frames waiting behind the one taken
	UINT64 statBacklogMax = 0;
	UINT64 statErrors = 0;
};

// TransferThread - the render GPU's D3D12 cross-adapter copy submissions (bridge Side A) off Fallout 4's
// game thread (phase 3 of plans/CPU-BOUND.md). Runs in strict FIFO order ahead of DisplayThread:
//   kGroup    early world/hudless TransferGroup -> forwards kEarlyUnpack to DisplayThread
//   kUpscale  forwards kUpscale to DisplayThread (preserves ordering after kEarlyUnpack)
//   kFrame    Present's Transfer + bridge LogStats -> forwards kFrame to DisplayThread
// Never touches D3D11 and never spins; sleeps on a condition variable between submissions.
class TransferThread
{
public:
	enum class Kind : std::uint8_t
	{
		kGroup,
		kUpscale,
		kFrame
	};

	struct Work
	{
		Kind kind = Kind::kFrame;
		UINT slot = 0;
		UINT64 producerValue = 0;  // kGroup: D3D11 signal value for copyQueueA->Wait
		CrossAdapterBridge::LaneTiming timing = CrossAdapterBridge::LaneTiming::kPresent;
		UINT extentWidth = 0;
		UINT extentHeight = 0;
		bool earlyUnpack = false;
		FramePacket packet{};  // kFrame
	};

	TransferThread() = default;
	TransferThread(const TransferThread&) = delete;
	TransferThread& operator=(const TransferThread&) = delete;

	bool Start();
	[[nodiscard]] bool Running() const noexcept { return running.load(std::memory_order_relaxed); }

	bool Push(const Work& a_work);
	bool Stop(DWORD a_timeoutMs, bool a_discard = false) noexcept;
	[[nodiscard]] bool Alive() noexcept;
	[[nodiscard]] bool OnThisThread() const noexcept;

private:
	void Run() noexcept;
	void RunItem(Work& a_work) noexcept;

	std::mutex mutex;
	std::condition_variable workReady;
	std::condition_variable workDone;
	std::deque<Work> queue;
	bool stopping = false;
	bool discard = false;
	bool alive = false;
	std::atomic<bool> running{ false };
	std::atomic<DWORD> threadId{ 0 };
};
