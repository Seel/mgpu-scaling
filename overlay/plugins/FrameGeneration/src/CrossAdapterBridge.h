#pragma once

// CrossAdapterBridge - frame generation on a second GPU.
//
// The game renders with D3D11 on the render GPU (e.g. RTX 3090). Stock
// AAAFrameGeneration opens the game's shared D3D11 textures on a D3D12 device
// on that SAME adapter and runs FSR3 FG + presents there. In secondary-GPU mode
// there are two D3D12 devices:
//
//   device A  "interop"  render GPU   opens the D3D11 NT-handle textures (as before)
//   device B  "fg"       display GPU  FFX FG context, FFX swap chain, present
//
// and this class moves every input from A to B once per game frame:
//
//   D3D11 Signal(producer) -> A copy queue: Wait(producer), Wait(consumed[slot]),
//   then per lane: CopyTextureRegion texture -> row-major buffer placed in a
//   D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER heap, Signal(transfer = frame*kMaxLanes+lane);
//   finally Signal(copyDone).
//
//   Async unpack (bAsyncUnpack=1, default): B copy queue, per lane:
//   Wait(transfer of that lane), buffer -> texture (mirror or back buffer). A lane is
//   unpacked as soon as it has crossed, so the two PCIe trips overlap instead of adding
//   up, and B's direct queue never carries the 100+ MB read. Then Signal(consumed) +
//   Signal(unpack); B direct queue Wait(unpack) before the FFX work of the frame.
//   With bEarlyUnpack the reads of the early groups (depth/MVs, HUD-less) are submitted at
//   their hooks, right after their copies, so B reads them before Present is even called.
//
//   Serialised unpack (bAsyncUnpack=0, the original path): B direct queue
//   Wait(transfer of the last lane), unpack on the frame's direct list, FFX,
//   Signal(consumed).
//
//   D3D11 context: Wait(copyDone of the previous transfer) before the game
//   writes the slot again, so the render GPU never waits on PCIe for the
//   frame it is working on.
//
// Direct GPU copy (bDirectGPUCopy, async unpack only): instead of the cross-adapter heap in system
// memory, A's copy queue writes each lane straight into a block of B's VRAM that is mapped for the CPU
// through the resizable BAR (A opens the mapping with OpenExistingHeapFromAddress), plus a check value
// behind the data. One PCIe trip, no system RAM. B's side has two routes:
//   - D3D12 GPU upload heaps (Windows 11 24H2+, when B's driver offers them; iDirectGPUCopyRoute = 0):
//     B's D3D12 device creates and maps the block itself, and B's copy queue unpacks straight from it
//     after Wait(transfer), like the system-memory path. No Vulkan, no landing heap, no extra copy.
//   - Vulkan (PeerCopy.h; Windows 10, or iDirectGPUCopyRoute = 1): B's D3D12 cannot map VRAM there, so
//     a Vulkan device on B owns the block. Per lane on B's copy queue: Wait(transfer), Signal(landed) ->
//     Vulkan copies the block into a D3D12 landing heap and signals copied -> Wait(copied), then the
//     usual unpack, from the landing heap.
// The cross-adapter heaps stay allocated. Guard: at every frame start the CPU reads the check values
// of the copies that finished, through the block's mapping (which follows the block wherever the
// driver keeps it). A value missing where A wrote it means the block moved: frames go back through
// system memory and frame generation is off for the rest of the session (DirectCopyTripped).
//
// Threads. The render GPU's side (A: Transfer, TransferGroup, GateD3D11, the A-side statistics) runs on
// the game's render thread (Present and the render hooks). The display GPU's side (B: Unpack,
// UnpackGroup, WaitForLaneReads, the serialised path's calls, SignalDisplayListDone, MarkDisplayList) runs
// on the display thread (DisplayThread.h) in second-GPU mode, or on the game's render thread when there is none, always
// in frame order. The two sides share no "current frame": A records each frame's lanes per slot (frame
// number, transfer values, path) and B reads the slot's record. That is safe because a slot is reused
// only after the display side finished the frame that used it last (DisplayThread's back-pressure).
// No method throws; failures are logged and reported through the return value.

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <winrt/base.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "FrameSlots.h"
#include "PeerCopy.h"

class CrossAdapterBridge
{
public:
	// When a lane's source texture becomes final within the frame. The bridge starts the
	// cross-PCIe copy at the hook that marks it instead of waiting for Present:
	//   kWorld    depth and motion vectors, final after the world pass (PostAlpha)
	//   kHudless  the UI-free frame, final after the HUD-less capture (PostDisplay)
	//   kPresent  the finished frame, final only at Present
	enum class LaneTiming : std::uint8_t { kWorld = 0, kHudless = 1, kPresent = 2 };

	static constexpr UINT kSlots = kMaxFrameSlots;  // per-frame inputs, indexed by frameIndex; SlotCount() in use
	static constexpr UINT kMaxLanes = 8;  // per-lane transfer fence values are allocated in submission order

	// Timestamp marks on B's direct list (MarkDisplayList).
	static constexpr UINT kMarkListBegin = 0;
	static constexpr UINT kMarkAfterUnpack = 1;  // after the serialised unpack; unused in async mode
	static constexpr UINT kMarkListEnd = 2;      // also resolves the slot's queries
	static constexpr UINT kMarkUpsampleBegin = 3;  // depth rebuild (iHalfResDepthMV = 1); runs before the
	static constexpr UINT kMarkUpsampleEnd = 4;    // frame's list on the same queue, so its Resolve covers it

	// Copy-timer marks on the render GPU's copy queue: two per phase, in frame order.
	static constexpr UINT kMarkWorld = 0;
	static constexpr UINT kMarkHudless = 2;
	static constexpr UINT kMarkPresent = 4;

	static CrossAdapterBridge* GetSingleton()
	{
		// Never destroyed: at DLL_PROCESS_DETACH of an ending process the GPU drivers are already gone, and a
		// destructor would release D3D12 objects into them (CrossAdapterBridge::OnProcessExit).
		static CrossAdapterBridge* singleton = new CrossAdapterBridge();
		return singleton;
	}

	// Picks the adapter that frame generation should run and present on.
	// Never the game's adapter, never a software adapter. With a name filter, the
	// single hardware adapter whose description contains it (case-insensitive).
	// Without one, the adapter the monitor a_window is on is plugged into; failing that,
	// the only remaining hardware adapter. Ambiguity returns null rather than guessing.
	// "Plugged into" comes from the display configuration (QueryDisplayConfig), not from DXGI's
	// outputs: on Windows 11 those follow the per-app GPU preference, not the cable.
	static winrt::com_ptr<IDXGIAdapter1> SelectSecondaryAdapter(IDXGIAdapter* a_gameAdapter,
		HWND a_window, const std::string& a_nameFilter);

	static std::string AdapterName(IDXGIAdapter* a_adapter);

	// Where the game should render in secondary-GPU mode: on the GPU that does not present.
	// With two hardware adapters, returns the other one when the game picked the GPU that drives
	// the display (by the display configuration, as above) and the other drives none, or, with
	// a_nameFilter (sSecondaryGPUName), when the game picked the GPU it names. Otherwise null:
	// the game's own pick stands (also when a Windows GPU preference already put it on the
	// headless GPU).
	static winrt::com_ptr<IDXGIAdapter1> PickRenderAdapter(IDXGIAdapter* a_gameAdapter,
		const std::string& a_nameFilter);

	// a_deviceA: on the game's adapter. a_deviceB: on the secondary adapter.
	// a_device11/a_context11: the game's D3D11 device and immediate context (adapter A).
	// a_asyncUnpack: unpack on a copy queue of B (true) or on the caller's direct list (false).
	// a_slots: frames in flight (the FFX swap chain's buffer count), 2 or 3.
	// a_directCopy: bDirectGPUCopy (needs a_asyncUnpack); falls back to system memory, logged, if it
	// cannot be set up. a_forceVulkan (iDirectGPUCopyRoute = 1): the Vulkan route even where the display
	// GPU offers D3D12 GPU upload heaps.
	bool Initialize(ID3D12Device* a_deviceA, ID3D12Device* a_deviceB,
		ID3D11Device5* a_device11, ID3D11DeviceContext4* a_context11, bool a_asyncUnpack, UINT a_slots,
		bool a_directCopy, bool a_forceVulkan);
	[[nodiscard]] UINT SlotCount() const noexcept { return slotCount; }

	// bDirectGPUCopy carries the frames (set up for every lane, guard not tripped).
	[[nodiscard]] bool IsDirectCopy() const noexcept { return directCopy.load(std::memory_order_relaxed); }
	// The guard found a VRAM block of the display GPU moved (or a Vulkan submission failed): frames cross
	// through system memory again and frame generation stays off for the rest of the session.
	[[nodiscard]] bool DirectCopyTripped() const noexcept { return directCopyTripped.load(std::memory_order_relaxed); }

	// Once B's direct queue (the FFX game queue) exists. Enables its timestamps and the
	// fence that tells the unpack when the previous frame's direct-queue work is done.
	void SetDisplayQueue(ID3D12CommandQueue* a_queueB);

	[[nodiscard]] bool IsActive() const noexcept { return active.load(std::memory_order_relaxed); }
	[[nodiscard]] bool IsAsyncUnpack() const noexcept { return asyncUnpack; }

	// The frame number the render GPU's side gave the frame in a_slot (its latest Transfer/TransferGroup);
	// 0 before the slot's first frame. Read on the game thread to hand a frame to the display side.
	[[nodiscard]] UINT64 SlotFrame(UINT a_slot) const noexcept { return a_slot < kSlots ? slotTransfer[a_slot] : 0; }

	// B's side and FFX's Present run on the display thread (only changes log wording).
	void SetDisplayThread(bool a_on) noexcept { displayThread.store(a_on, std::memory_order_relaxed); }

	// Called first by OnProcessExit (process exit or crash): stops the worker threads, so nothing uses
	// the VRAM blocks while they are released. TransferThread and DisplayThread are reported separately
	// so Side A's views (peerHeapA) can still be closed if the render GPU is idle while DisplayThread is
	// stuck inside FFX's Present. Null by default.
	struct ExitWorkers
	{
		bool transferStopped = true;
		bool displayStopped = true;
	};
	using ExitCallback = ExitWorkers (*)() noexcept;
	void SetExitCallback(ExitCallback a_callback) noexcept { exitCallback = a_callback; }
	// Hooks process exit and unhandled crashes (RtlExitUserProcess, TerminateProcess, plus best-effort
	// NtTerminateProcess, UnhandledExceptionFilter, ucrtbase!abort) so OnProcessExit runs before Windows
	// tears the process down or a crash logger suspends threads. Installed for bDirectGPUCopy anyway; the
	// display thread asks for it too. False (logged) when the required exit hooks cannot be installed safely.
	bool HookProcessExit();

	// The process is ending (OnProcessExit has started, on any thread): nothing may reach either GPU any
	// more. The game thread's Present returns at once; the bridge refuses all work.
	[[nodiscard]] bool Exiting() const noexcept { return exiting.load(std::memory_order_acquire); }
	// A GPU was lost this session (device removed: a driver reset after a hang, or a GPU fault). From then
	// on nothing crosses between the GPUs and the direct copy's VRAM blocks are never touched again.
	[[nodiscard]] bool GpuLost() const noexcept { return gpuLost.load(std::memory_order_acquire); }

	// Registers one per-frame input. a_sources[slot] (SlotCount() of them) are single-subresource
	// textures on device A. With a_createMirror, same-sized textures are created on
	// device B and returned by Mirror(); without it, the caller names a destination
	// (the back buffer) per frame. a_variableExtent: only the top-left SetFrameExtent corner of the
	// lane is copied each frame (the render-resolution lanes, sized for the largest render size).
	// Returns the lane index, or -1 (logged; the bridge is deactivated).
	int AddLane(const char* a_name, const std::array<ID3D12Resource*, kSlots>& a_sources, bool a_createMirror,
		LaneTiming a_timing = LaneTiming::kPresent, bool a_variableExtent = false);

	// Game thread, before the frame's first transfer: the corner of the a_variableExtent lanes this frame
	// fills (the render size the game drew it at). 0 = the whole lane. Fixed for the frame at its first
	// transfer and recorded with the slot, so the display side copies the same corner.
	void SetFrameExtent(UINT a_width, UINT a_height) noexcept
	{
		extentWidth = a_width;
		extentHeight = a_height;
	}

	[[nodiscard]] ID3D12Resource* Mirror(int a_lane, UINT a_slot) const noexcept;

	// Once per game frame, after the D3D11 context signalled a_producerFenceA
	// (the fence object opened on device A) to a_producerValue. Finishes the frame's
	// transfer: copies every lane the early hooks did not (skipping bits set in a_skipLaneMask),
	// signals copy-done (the D3D11 gate and the next reuse of the slot wait for it) and updates stats.
	// a_presentQpc: optional QPC when the game thread entered Present (0 = use Transfer's start).
	HRESULT Transfer(ID3D12Fence* a_producerFenceA, UINT64 a_producerValue, UINT a_slot,
		LARGE_INTEGER a_presentQpc = {}, uint32_t a_skipLaneMask = 0);

	// Called from the frame hook at which this lane group's sources become final (depth and
	// motion vectors after the world pass, HUD-less after its capture). The first call of a
	// frame also starts it (slot waits, allocator reset). No-op with no lanes of that timing.
	HRESULT TransferGroup(ID3D12Fence* a_producerFenceA, UINT64 a_producerValue, UINT a_slot,
		LaneTiming a_timing);

	[[nodiscard]] bool HasLanes(LaneTiming a_timing) const noexcept;

	// --- Async path (IsAsyncUnpack) ---------------------------------------------------
	// After Transfer: B's copy queue unpacks every lane of a_slot as soon as it lands
	// (mirrors, and a_backBuffer for a_backBufferLane), releases the staging slot to A,
	// and a_queueB waits for the unpack. Call before executing the frame's direct list.
	// a_frame: SlotFrame(a_slot) right after that Transfer (a check that the slot still holds that frame).
	HRESULT Unpack(UINT a_slot, UINT64 a_frame, int a_backBufferLane, ID3D12Resource* a_backBuffer,
		ID3D12CommandQueue* a_queueB);

	// Early unpack (bEarlyUnpack): right after TransferGroup at a frame hook, B's copy queue is
	// given the read of that group's lanes too, so it starts as soon as they land instead of
	// at Present. Unpack then reads only what is left (the finished frame). No-op for kPresent,
	// on the serialised path, or when no lane of that timing was sent for a_frame (SlotFrame(a_slot)
	// right after that TransferGroup).
	HRESULT UnpackGroup(UINT a_slot, UINT64 a_frame, LaneTiming a_timing);

	// --- Serialised path (!IsAsyncUnpack) ---------------------------------------------
	// a_queueB waits for the whole transfer of a_slot's frame.
	HRESULT WaitTransfer(ID3D12CommandQueue* a_queueB, UINT a_slot);

	// On B's command list for this frame: staging -> mirror for every mirrored lane.
	void RecordUnpack(ID3D12GraphicsCommandList* a_listB, UINT a_slot);

	// On B's command list: staging -> a_destB for an unmirrored lane. a_destB is in
	// a_destState before and after.
	void RecordUnpackTo(ID3D12GraphicsCommandList* a_listB, int a_lane, UINT a_slot,
		ID3D12Resource* a_destB, D3D12_RESOURCE_STATES a_destState);

	// After B executed the list that unpacked a_slot's frame.
	HRESULT SignalConsumed(ID3D12CommandQueue* a_queueB, UINT a_slot);

	// --- Half-resolution depth (iHalfResDepthMV = 1) ------------------------------------
	// Depth crosses PCIe at half resolution and B rebuilds it at a_width x a_height (R32_FLOAT)
	// with the compute shader in a_shaderPath, so FSR3 keeps working at full resolution.
	// Call after SetDisplayQueue and before the depth lane is added. False (logged) leaves
	// nothing behind; the caller then sends depth at full resolution.
	bool CreateDepthUpsampler(UINT a_width, UINT a_height, const wchar_t* a_shaderPath);

	// The half-resolution depth lane; its mirrors become the rebuild's source.
	void SetDepthUpsampleLane(int a_lane);

	// The rebuilt full-resolution depth FSR3 reads for a_slot; null when not rebuilding.
	[[nodiscard]] ID3D12Resource* UpsampledDepth(UINT a_slot) const noexcept;

	// Serialised path: on the frame's direct list, after RecordUnpack. (Async path: Unpack
	// submits it on its own as soon as the depth lane has landed, while the rest still crosses.)
	void RecordDepthUpsample(ID3D12GraphicsCommandList* a_listB, UINT a_slot);

	// --- FSR 4.1 upscaling on B (async path) ------------------------------------------
	// a_queue waits until B's copy queue has read these lanes of a_slot's frame.
	// a_queued is false (and nothing is queued) while any of them has not been given to the copy
	// queue yet for that frame; the caller then tries again after Unpack at Present.
	HRESULT WaitForLaneReads(ID3D12CommandQueue* a_queue, UINT a_slot, const int* a_lanes, size_t a_count,
		bool& a_queued);

	// CPU: the direct list that last used a_slot has finished (allocator reuse). Normally already true.
	HRESULT WaitDisplayListDone(UINT a_slot);
	// Non-blocking version, for reading timestamps.
	[[nodiscard]] bool DisplayListDone(UINT a_slot) const noexcept;

	// --- Both paths -------------------------------------------------------------------
	// Timestamp on the frame's direct list on B (kMarkListBegin / kMarkAfterUnpack / kMarkListEnd).
	void MarkDisplayList(ID3D12GraphicsCommandList* a_listB, UINT a_slot, UINT a_mark);

	// After a_slot's frame's direct list was executed on a_queueB.
	HRESULT SignalDisplayListDone(ID3D12CommandQueue* a_queueB, UINT a_slot);

	// CPU time the thread that presents (the render thread, or the display thread) spent blocked in the
	// FFX swap chain's Present and in the frame-latency wait after it. Both are back-pressure from the
	// display GPU.
	void AddPresentBlock(double a_presentMs, double a_latencyWaitMs);

	// After Present, before the game's D3D11 work for the next frame is recorded:
	// the D3D11 context waits (on the GPU) for the transfer that last read
	// a_nextSlot, which the next frame is about to overwrite. With strict
	// alternation that is the previous frame's transfer, so the render GPU does
	// not wait for the copy of the frame it just finished.
	HRESULT GateD3D11(UINT a_nextSlot);

	// Every ~10 s: payload size, copy time, queue lag, per-frame timeline.
	void LogStats();

	void Shutdown() noexcept;

	// The render thread holds this while it uses the bridge for a frame (DX12SwapChain::Present and
	// TransferEarlyLanes), and so does the display thread for B's side of a frame (never across FFX's
	// Present), so OnProcessExit, which runs on whichever thread ends the process, never lands in
	// the middle of one. Held briefly; the two threads rarely meet on it.
	[[nodiscard]] std::unique_lock<std::recursive_timed_mutex> LockFrame()
	{
		return std::unique_lock<std::recursive_timed_mutex>(frameMutex);
	}

	// Process exit or unhandled crash (hooked exit/crash paths, any thread, before any driver unloads).
	// Once:
	// 1. Exiting() turns true and the bridge refuses all work, so no thread submits anything to either GPU.
	// 2. The worker threads drop unstarted work and end (the exit callback).
	// 3. bDirectGPUCopy: drains the render GPU's copies into the display GPU's VRAM blocks (unblocking any
	//    unflushed mid-frame producer/consumed fence wait if the game crashed before Present's Flush). As soon
	//    as the render GPU is idle and healthy, closes the render GPU's views (peerHeapA) FIRST — breaking
	//    the cross-GPU BAR link even if the display thread is stuck in FFX's Present. Only if the display GPU
	//    is also idle and healthy does it then free the display GPU's VRAM blocks; otherwise the blocks are
	//    left to Windows (safe once peerHeapA is closed).
	void OnProcessExit(const char* a_why) noexcept;
	// Stack-overflow-safe entry point: dispatches OnProcessExit onto a pre-created sleeping teardown thread
	// with a fresh stack and waits for it (uses minimal stack on the crashing thread).
	void OnProcessExitEmergency(const char* a_why) noexcept;

private:
	struct Lane
	{
		std::string name;
		LaneTiming timing = LaneTiming::kPresent;
		D3D12_RESOURCE_DESC desc{};
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};  // Offset relative to the slot base
		UINT64 slotStride = 0;
		UINT64 bytes = 0;
		std::array<winrt::com_ptr<ID3D12Resource>, kSlots> sourceA;
		winrt::com_ptr<ID3D12Heap> heapA;
		winrt::com_ptr<ID3D12Heap> heapB;
		winrt::com_ptr<ID3D12Resource> stagingA;
		winrt::com_ptr<ID3D12Resource> stagingB;
		std::array<winrt::com_ptr<ID3D12Resource>, kSlots> mirrorB;
		std::array<ID3D12Resource*, kSlots> verifiedDest{};        // last non-mirror dest verified per slot (B side)
		std::array<DXGI_FORMAT, kSlots> verifiedDestFormat{};      // ...and its format
		bool mismatchLogged = false;
		bool variableExtent = false;  // AddLane a_variableExtent

		// bDirectGPUCopy: B's VRAM block as A sees it, where B reads the lane, and the block's CPU mapping.
		// Null/-1 when the lane crosses through system memory only.
		// D3D12 route: the block is B's own GPU upload heap, read in place. Declared before A's view of it,
		// so a destructor run closes A's view first, then frees the block (the order that matters at exit).
		winrt::com_ptr<ID3D12Heap> blockHeapB;
		winrt::com_ptr<ID3D12Resource> blockB;
		winrt::com_ptr<ID3D12Heap> peerHeapA;
		winrt::com_ptr<ID3D12Resource> peerStagingA;
		// Vulkan route: B's landing heap the Vulkan copy fills (the block itself belongs to PeerCopy).
		winrt::com_ptr<ID3D12Heap> landingHeapB;
		winrt::com_ptr<ID3D12Resource> landingB;
		const volatile std::uint8_t* peerMapped = nullptr;
		int peerLane = -1;
		UINT64 checkOffset = 0;                    // the check value, behind the data in each slot
		std::array<UINT64, kSlots> checkPending{};  // value A wrote into a slot and nobody checked yet
		std::array<bool, kSlots> checkLate{};       // ...and it was missing at the first look
	};

	// GPU timestamps for one queue, kSlots x marks, converted to QPC ticks through
	// GetClockCalibration so the two GPUs and the CPU share one timeline.
	struct GpuTimer
	{
		static constexpr UINT kMaxMarks = 6;

		winrt::com_ptr<ID3D12QueryHeap> heap;
		winrt::com_ptr<ID3D12Resource> readback;
		const UINT64* mapped = nullptr;  // persistently mapped readback buffer (coherent on x86-64)
		UINT marks = 0;
		UINT64 frequency = 0;
		double qpcPerTick = 0.0;
		bool calibrated = false;
		UINT64 calibrationGpu = 0;
		UINT64 calibrationQpc = 0;
		std::array<UINT, kSlots> written{};  // bit per mark recorded since the slot was last read

		bool Create(ID3D12Device* a_device, ID3D12CommandQueue* a_queue, bool a_copyQueue, UINT a_marks);
		void Calibrate(ID3D12CommandQueue* a_queue);
		void Mark(ID3D12GraphicsCommandList* a_list, UINT a_slot, UINT a_mark);
		void Resolve(ID3D12GraphicsCommandList* a_list, UINT a_slot);
		// QPC ticks of every mark of a_slot; a_valid has a bit per mark that was written.
		// Clears the slot. False when nothing was recorded or the readback failed.
		bool Read(UINT a_slot, std::array<double, kMaxMarks>& a_qpc, UINT& a_valid);
		[[nodiscard]] bool Valid() const noexcept { return heap && readback && mapped && frequency; }
		void Reset() noexcept;
	};

	// iHalfResDepthMV = 1: B's compute pass from the half-resolution depth mirror to a
	// full-resolution depth texture per slot.
	struct DepthUpsampler
	{
		winrt::com_ptr<ID3D12RootSignature> rootSignature;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;  // per slot: SRV (half-res mirror), UAV (target)
		UINT descriptorSize = 0;
		std::array<winrt::com_ptr<ID3D12Resource>, kSlots> target;
		// Async path: its own direct list, submitted ahead of the frame's list.
		std::array<winrt::com_ptr<ID3D12CommandAllocator>, kSlots> allocators;
		winrt::com_ptr<ID3D12GraphicsCommandList> list;
		winrt::com_ptr<ID3D12Fence> sourceReadyFence;  // B copy queue: the depth lane of frame N has landed
		int lane = -1;
		UINT width = 0;
		UINT height = 0;

		[[nodiscard]] bool Ready() const noexcept { return pipeline && lane >= 0; }
	};

	struct Average
	{
		double sum = 0.0;
		double max = 0.0;
		UINT64 count = 0;
		void Add(double a_value)
		{
			max = (count == 0 || a_value > max) ? a_value : max;
			sum += a_value;
			++count;
		}
		[[nodiscard]] double Mean() const { return count ? sum / static_cast<double>(count) : 0.0; }
	};

	HRESULT CreateSharedFencePair(UINT64 a_initial, winrt::com_ptr<ID3D12Fence>& a_onA,
		winrt::com_ptr<ID3D12Fence>& a_onB);
	HRESULT CreateSharedHeapPair(UINT64 a_size, winrt::com_ptr<ID3D12Heap>& a_onA,
		winrt::com_ptr<ID3D12Heap>& a_onB);
	HRESULT WaitCpu(ID3D12Fence* a_fence, UINT64 a_value);
	// WaitCpu without the statistics (whose mutex a frozen thread may hold at exit), with its own timeout.
	static HRESULT WaitFence(ID3D12Fence* a_fence, UINT64 a_value, DWORD a_timeoutMs) noexcept;
	void Fail(const char* a_where, HRESULT a_hr);
	// Both devices still work. False once either was removed (logged once; the transport goes off for the
	// session: MarkGpuLost). Called on errors (Fail) and at exit/shutdown (per-frame polling is commented out).
	bool CheckDevices() noexcept;
	void MarkGpuLost(const char* a_which, HRESULT a_reason) noexcept;
	// Any of the direct copy's cross-GPU memory still exists (A's views, B's blocks or landing heaps, PeerCopy).
	[[nodiscard]] bool HasDirectMemory() const noexcept;
	// Event-driven GPU removal (TDR) detection: D3D12 signals every fence on a removed device to UINT64_MAX.
	// Zero per-frame polling; fires asynchronously via Windows threadpool if either GPU resets.
	struct DeviceRemovedWatch
	{
		winrt::com_ptr<ID3D12Fence> fence;
		HANDLE event = nullptr;
		HANDLE wait = nullptr;
		CrossAdapterBridge* owner = nullptr;
		const char* which = nullptr;
	};
	void StartDeviceRemovedWatch(DeviceRemovedWatch& a_watch, ID3D12Device* a_device, const char* a_which) noexcept;
	void StopDeviceRemovedWatch(DeviceRemovedWatch& a_watch) noexcept;
	static void CALLBACK OnDeviceRemovedWait(PVOID a_context, BOOLEAN a_timedOut) noexcept;

	// The part of a_lane the frame in a_slot copies: its SetFrameExtent corner for a variable lane, else all.
	// a_box is the corner; false when it is the whole lane.
	bool LaneBox(const Lane& a_lane, UINT a_slot, D3D12_BOX& a_box) const noexcept;

	// Records a_source(slot) -> a_dest with a_destState <-> COPY_DEST barriers. a_source is the lane's
	// staging buffer on B (cross-adapter heap) or its landing heap (direct copy).
	// False (logged once per lane) when a_dest does not match the lane's size/pitch.
	bool RecordLaneCopy(ID3D12GraphicsCommandList* a_list, Lane& a_lane, UINT a_slot, ID3D12Resource* a_dest,
		D3D12_RESOURCE_STATES a_destState, ID3D12Resource* a_source);

	// --- bDirectGPUCopy ---------------------------------------------------------------------
	enum class DirectRoute
	{
		kNone,
		kUploadHeap,  // B's D3D12 GPU upload heaps, read in place
		kVulkan,      // PeerCopy: Vulkan block + per-frame copy into a D3D12 landing heap
	};
	// The lane's VRAM block (a GPU upload heap, or PeerCopy's block plus a landing heap) and A's view of
	// the block. False (logged) when any of it fails; the caller then turns the direct copy off.
	bool AddDirectLane(Lane& a_lane, UINT64 a_heapSize);
	// D3D12 route: the lane's GPU upload heap on B, mapped. a_allocSize >= a_heapSize lets small
	// lanes avoid AMD's small-heap sub-allocator so OpenExistingHeapFromAddress succeeds on A.
	HRESULT CreateUploadHeapBlock(Lane& a_lane, UINT64 a_heapSize, UINT64 a_allocSize, void*& a_mapped);
	// Where B's unpack reads a directly copied lane: the block (D3D12 route) or the landing heap (Vulkan).
	static ID3D12Resource* DirectSourceB(const Lane& a_lane) noexcept
	{
		return a_lane.blockB ? a_lane.blockB.get() : a_lane.landingB.get();
	}
	// Drops every lane's direct-copy resources: A's views first, then B's side. Only with the GPUs idle
	// (or before any frame ran). a_leak: the GPUs may still use them, so nothing is released (A's views
	// included); the lanes forget them and Windows frees them with the process.
	void ReleaseDirectViewsA() noexcept;
	void ReleaseDirectBlocksB() noexcept;
	void ReleaseDirectLanes(bool a_leak = false) noexcept;
	[[nodiscard]] const char* DirectRouteName() const noexcept;
	// Set-up failure: system memory for the rest of the session, frame generation unaffected.
	void DisableDirectCopy();
	// The guard: system memory from the next frame on, frame generation off for the session.
	void TripDirectCopy(const std::string& a_why);
	// At a frame start: reads the check values of the copies that finished. a_reusedSlot's copies are
	// known to be done (PrepareFrame waited), so a value missing there trips the guard; elsewhere it
	// gets a second look one frame later.
	void CheckDirectCopy(UINT a_reusedSlot);
	// B's copy queue, after Wait(transfer of the lane): Signal(landed), the Vulkan copy, Wait(copied).
	HRESULT QueueDirectCopy(const Lane& a_lane, UINT a_slot);

	// Reads the timestamps the previous use of a_slot left behind (never blocks).
	void CollectTimings(UINT a_slot);
	void CalibrateTimers();

	// First transfer of a frame: waits for the slot's previous copy, resets the slot's
	// allocator and queues the consumed wait. Later phases of the same frame reuse it.
	HRESULT PrepareFrame(UINT a_slot);

	// One lane: texture -> staging on the copy queue, then its own transfer-fence value.
	// a_markBase is kMarkWorld/kMarkHudless/kMarkPresent; the first and last lane of a phase
	// bracket its timestamps, so the rendering between the phases is not counted as copy time.
	HRESULT SubmitLane(Lane& a_lane, size_t a_laneIndex, UINT a_slot, UINT a_markBase, bool a_firstInPhase,
		bool a_lastInPhase);

	// First read of a_frame on B's copy queue (at a hook or at Present): waits for the slot's
	// previous unpack, resets its allocator, queues the wait for the slot's previous direct list.
	// Closes a read that an earlier frame started but never finished.
	HRESULT BeginUnpack(UINT a_slot, UINT64 a_frame);
	// One read list per lane on B's copy queue, each waiting for its own transfer value.
	// a_markBase is kMarkWorld/kMarkHudless/kMarkPresent; a_resolve on the frame's last call.
	HRESULT SubmitUnpackLanes(UINT a_slot, const size_t* a_order, size_t a_count, UINT a_markBase, bool a_resolve,
		int a_backBufferLane, ID3D12Resource* a_backBuffer);

	// Depth rebuild: barriers + dispatch on a_list (timestamps included).
	void RecordUpsampleCommands(ID3D12GraphicsCommandList* a_list, UINT a_slot);
	// Async path: B's direct queue waits for the depth lane only, then runs the rebuild.
	HRESULT SubmitDepthUpsample(UINT a_slot, UINT64 a_frame, ID3D12CommandQueue* a_queueB);
	void ResetUpsampler() noexcept;

	std::atomic<bool> active{ false };  // read by both threads; Fail on either turns it off
	bool asyncUnpack = true;
	std::atomic<bool> displayThread{ false };  // SetDisplayThread
	ExitCallback exitCallback = nullptr;
	std::atomic<bool> exiting{ false };  // OnProcessExit started (Exiting)
	std::atomic<int> exitState{ 0 };     // 0 running, 1 OnProcessExit in progress, 2 done
	std::atomic<bool> gpuLost{ false };  // MarkGpuLost (GpuLost)

	winrt::com_ptr<ID3D12Device> deviceA;
	winrt::com_ptr<ID3D12Device> deviceB;
	DeviceRemovedWatch watchA;
	DeviceRemovedWatch watchB;
	winrt::com_ptr<ID3D11DeviceContext4> context11;

	winrt::com_ptr<ID3D12CommandQueue> copyQueueA;
	std::array<winrt::com_ptr<ID3D12CommandAllocator>, kSlots> allocatorsA;
	winrt::com_ptr<ID3D12GraphicsCommandList> listA;

	// Async unpack on the display GPU.
	winrt::com_ptr<ID3D12CommandQueue> copyQueueB;
	std::array<winrt::com_ptr<ID3D12CommandAllocator>, kSlots> allocatorsB;
	winrt::com_ptr<ID3D12GraphicsCommandList> listB;
	winrt::com_ptr<ID3D12Fence> unpackFenceB;  // B copy queue signals, B direct queue waits
	std::array<UINT64, kSlots> slotUnpack{};   // frame whose unpack last used each slot's allocator
	bool unpackStarted = false;                // a frame's read has been submitted in part (BeginUnpack)
	UINT64 unpackFrame = 0;                    // ...for this frame
	std::array<UINT64, kMaxLanes> laneUnpackFrame{};  // frame whose read of each lane was last submitted
	winrt::com_ptr<ID3D12Fence> readFenceB;           // B copy queue signals after each lane's read
	UINT64 readValue = 0;
	std::array<UINT64, kMaxLanes> laneReadValue{};    // readFenceB value of each lane's latest read

	// B's direct queue (FFX game queue). Not owned.
	ID3D12CommandQueue* displayQueue = nullptr;
	winrt::com_ptr<ID3D12Fence> displayDoneFenceB;  // B direct queue signals after each frame's list
	UINT64 displayDoneValue = 0;
	std::array<UINT64, kSlots> slotDisplayDone{};

	// A signals, B waits. Cross-adapter. Per-lane values (see LaneValue).
	winrt::com_ptr<ID3D12Fence> transferFenceA;
	winrt::com_ptr<ID3D12Fence> transferFenceB;
	// B signals, A waits. Cross-adapter.
	winrt::com_ptr<ID3D12Fence> consumedFenceA;
	winrt::com_ptr<ID3D12Fence> consumedFenceB;
	// A signals, D3D11 waits. Same adapter.
	winrt::com_ptr<ID3D12Fence> copyDoneFenceA;
	winrt::com_ptr<ID3D11Fence> copyDoneFence11;

	// Latest GPU-side waits submitted to copyQueueA / copyQueueB. Used only in OnProcessExit if the game
	// crashed mid-frame (e.g. between PostAlpha's unflushed D3D11 Signal and Present's Flush) so we can
	// CPU-signal an orphaned wait and drain the copy queues cleanly instead of timing out.
	winrt::com_ptr<ID3D12Fence> lastProducerFenceA;
	UINT64 lastProducerValue = 0;
	UINT64 lastConsumedWaitValue = 0;
	UINT64 lastDisplayDoneWaitValue = 0;

	HANDLE fenceEvent = nullptr;  // marks an initialised bridge (WaitCpu uses one event per thread)

	UINT slotCount = 2;                                  // frames in flight (Initialize)
	UINT64 transferValue = 0;                            // frame number of the latest Transfer
	std::array<UINT64, kSlots> slotTransfer{};           // frame that last used each slot
	std::array<LARGE_INTEGER, kSlots> slotPresentQpc{};  // CPU time Transfer was called for that frame

	// What A sent for the frame in each slot, for B's side (which may run a frame or two behind A on the
	// display thread): per lane the frame that sent it and its transfer value, the frame's path, and the
	// last transfer value of the whole frame (serialised path).
	std::array<std::array<UINT64, kMaxLanes>, kSlots> slotLaneFrame{};
	std::array<std::array<UINT64, kMaxLanes>, kSlots> slotLaneValue{};
	std::array<bool, kSlots> slotDirect{};
	std::array<UINT64, kSlots> slotLastLaneValue{};
	std::array<uint32_t, kSlots> slotSkipLaneMask{};

	// Early transfer: the frame is started by the first hook that has data ready.
	bool frameStarted = false;                          // a frame hook ran before Present
	UINT frameSlot = 0;                                 // slot of the frame being assembled
	UINT64 nextLaneValue = 0;                           // next per-lane transfer fence value
	std::array<UINT64, kMaxLanes> laneValue{};          // value signalled for each lane this frame
	std::array<UINT64, kMaxLanes> laneFrame{};          // frame that last copied each lane

	// bDirectGPUCopy: the Vulkan side owns the display GPU's VRAM blocks. Declared before `lanes`, so a
	// destructor run releases the render GPU's heaps on those blocks (in `lanes`) first, and only then
	// the blocks: never the other way round (see OnProcessExit).
	PeerCopy peer;

	std::vector<Lane> lanes;
	UINT64 bytesPerFrame = 0;  // every lane whole
	// SetFrameExtent: requested by the game thread, latched per slot at the frame's first transfer (B reads
	// the slot's record, like slotLaneFrame).
	UINT extentWidth = 0;
	UINT extentHeight = 0;
	std::array<UINT, kSlots> slotExtentWidth{};
	std::array<UINT, kSlots> slotExtentHeight{};

	// bDirectGPUCopy
	static constexpr UINT64 kCheckStride = 256;  // per lane and slot in the upload buffer; also the space behind the data
	std::recursive_timed_mutex frameMutex;  // LockFrame / OnProcessExit
	std::atomic<bool> directCopy{ false };         // lanes cross through B's VRAM blocks (all set up, guard not tripped)
	DirectRoute directRoute = DirectRoute::kNone;  // B's side of it, chosen in Initialize
	std::atomic<bool> directCopyTripped{ false };  // the guard tripped this session (A's check or B's Vulkan submission)
	bool frameDirect = false;        // the path of the frame being assembled, fixed in PrepareFrame (A; B reads slotDirect)
	UINT64 peerValue = 0;            // PeerCopy::Fence() values: landed/copied, two per lane per frame
	winrt::com_ptr<ID3D12Resource> checkUploadA;  // A: the check values A copies behind each lane's data
	UINT64* checkCpu = nullptr;                   // its persistent mapping

	DepthUpsampler upsampler;

	GpuTimer timerCopyA;    // render GPU copy queue: first lane start, last lane end
	GpuTimer timerCopyB;    // display GPU copy queue (async unpack): two marks per phase, like timerCopyA
	GpuTimer timerDisplay;  // display GPU direct queue: list begin, after unpack, list end

	// Statistics since the last LogStats. The ones both threads add to (present block, latency wait, submit
	// time, CPU waits) are guarded by statsMutex, which LogStats also holds; the rest are A's (CollectTimings
	// reads a slot's B timestamps only after the display side finished that slot's frame).
	std::mutex statsMutex;
	UINT64 statFrames = 0;
	Average statCopyA;        // ms, render GPU copy (all lanes)
	Average statUnpack;       // ms, display GPU unpack (copy queue, or the serialised part of the direct list)
	Average statDisplayList;  // ms, display GPU direct list
	// Timeline in ms after the CPU entered Present for that frame (both GPUs calibrated to QPC).
	Average statCopyAStart, statCopyAEnd, statUnpackStart, statUnpackEnd, statListStart, statListEnd;
	Average statUpsample;      // ms, depth rebuild on the display GPU (iHalfResDepthMV = 1)
	Average statUpsampleEnd;   // ms after Present at which it finished
	Average statPresentBlock;  // ms the render thread sat in the FFX swap chain's Present
	Average statLatencyWait;   // ms in the frame-latency wait after it
	Average statPeerCopy;      // ms, bDirectGPUCopy: B's Vulkan copies of a frame into the landing heaps
	UINT64 statBytes = 0;         // bytes the render GPU copied (variable lanes: their corner only)
	UINT64 statDirectFrames = 0;  // frames that crossed directly
	UINT64 statDirectChecks = 0;  // check values found where A wrote them
	UINT64 statDirectLate = 0;    // ...missing at the first look (found one frame later)
	double statCpuSubmitMs = 0.0;
	UINT64 statMaxLag = 0;
	UINT64 statCpuWaits = 0;
	std::atomic<UINT64> statGatePending{ 0 };  // GateD3D11 found the copy it queues a wait for still running
	std::atomic<UINT64> statGateCalls{ 0 };
	LARGE_INTEGER statLastLog{};
	LARGE_INTEGER qpcFrequency{};
};
