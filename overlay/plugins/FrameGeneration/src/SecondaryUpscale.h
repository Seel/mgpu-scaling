#pragma once

// SecondaryUpscale - FG-GPU1: FSR 4.1 upscaling on the display GPU.
//
// With the upscaler's iUpscaleMethodPreference = 3, the render GPU draws the 3D scene at the
// quality mode's resolution with a sub-pixel jitter and no TAA (the upscaler, namespace up), and
// skips the upscale. This part then
//
//   render GPU   PostDisplay: copies the render-resolution scene (UI-free) into its lane and fills
//                the full-size frame buffer from it with a plain bilinear blit, so the UI is drawn
//                at full resolution over a background (SecondaryUpscaleCS.hlsl, Blit).
//   display GPU  as soon as the scene, depth and motion-vector lanes are read (before Present with
//                bEarlyUnpack): FSR 4.1 render -> display resolution on the direct queue.
//                At Present: the finished frame (blit + UI) is unpacked into a mirror; the composite
//                puts its UI over the FSR 4.1 result into the back buffer (Composite), and frame
//                generation reads the FSR 4.1 result as the UI-free frame.
//
// Frames Upscaling.dll renders natively (menus, before this is ready) are copied to the back
// buffer as they are, without frame generation: the depth and motion-vector lanes are sized for
// the render resolution. BeginFrame and ReadyFor run on the game's render thread; Submit and
// everything at Present on the thread that does the display GPU's work: the render thread, or the
// display thread in second-GPU mode (DisplayThread.h), in frame order. A slot's parameters are handed
// over with the frame (the display side finished the slot's previous frame before BeginFrame reuses it).
//
// Display format: the game renders RGBA8, but the swap chain can be another format, because an
// add-on such as ReShade's AutoHDR switches it to R10G10B10A2 (HDR10) or R16G16B16A16_FLOAT
// (scRGB) while FFX creates it. CopyResource cannot convert, so then the composite is created in
// the swap chain's format and native frames go through it too (Copy). Without FSR 4.1 upscaling
// the same pass is set up on its own ("conversion only"): the finished frame gets a mirror and is
// copied into the back buffer through the composite. With an RGBA8 swap chain nothing changes.
//
// Single-GPU mode (bFrameGenOnSecondaryGPU = 0) uses only that conversion pass, on the game's GPU:
// InitializeLocalConversion at swap-chain creation, SetLocalFrames with the D3D12 side of the game's
// finished frames, then RecordLocalConversion instead of the plain copy into the back buffer.

#include <d3d12.h>
#include <dxgi.h>
#include <winrt/base.h>

#include <array>
#include <atomic>
#include <cstdint>

#include "FrameSlots.h"
#include "PostProcessSettings.h"

struct IsotopePresentationMapping;

class SecondaryUpscale
{
public:
	static constexpr UINT kSlots = kMaxFrameSlots;  // arrays; the session uses Slots() of them

	static SecondaryUpscale* GetSingleton()
	{
		// Never destroyed: at DLL_PROCESS_DETACH of an ending process the GPU drivers are already gone, and a
		// destructor would release D3D12 objects into them (CrossAdapterBridge::OnProcessExit).
		static SecondaryUpscale* singleton = new SecondaryUpscale();
		return singleton;
	}

	// At swap-chain creation, after the FSR frame-generation contexts. When the upscaler's settings
	// ask for it and everything it needs is there, creates the FSR 4.1 context, its outputs and the
	// composite. False (logged) leaves the session exactly as before.
	// a_displayFormat is the swap chain's real format (read back after FFX created it), not the
	// format the game asked for. When it is not RGBA8 and upscaling is not set up, the conversion
	// pass is set up on its own (Converting()).
	bool Initialize(ID3D12Device* a_device, ID3D12CommandQueue* a_queue, UINT a_displayWidth, UINT a_displayHeight,
		DXGI_FORMAT a_displayFormat, DXGI_FORMAT a_sourceFormat);

	// Single-GPU mode, at swap-chain creation, when the back buffers (a_displayFormat) are not the
	// format the game renders (a_sourceFormat): sets up the conversion pass on the game's GPU for
	// a_slots frames in flight. False (logged): nothing is set up, the caller keeps its plain copy.
	bool InitializeLocalConversion(ID3D12Device* a_device, UINT a_width, UINT a_height, DXGI_FORMAT a_displayFormat,
		DXGI_FORMAT a_sourceFormat, UINT a_slots);
	// The D3D12 side of the game's finished frame per slot (CreateInterop). False (logged) when the
	// conversion cannot read them.
	bool SetLocalFrames(const std::array<ID3D12Resource*, kSlots>& a_frames);
	// Single-GPU conversion set up and bound: RecordLocalConversion replaces the plain copy.
	[[nodiscard]] bool ConvertsLocally() const noexcept { return local && converting && localBound; }
	// On the frame's direct list: the game's finished frame of a_slot converted into a_backBuffer
	// (PRESENT before and after).
	void RecordLocalConversion(ID3D12GraphicsCommandList* a_list, UINT a_slot, ID3D12Resource* a_backBuffer);

	// Set up for it: the lanes are sized for the render resolution and the finished frame is
	// unpacked into a mirror. Fixed for the session.
	[[nodiscard]] bool Planned() const noexcept { return planned; }
	// The swap chain is not RGBA8: every frame reaches the back buffer through the composite, so
	// the finished frame needs a mirror even without upscaling. Fixed for the session.
	[[nodiscard]] bool Converting() const noexcept { return converting; }
	// The finished frame is unpacked into a mirror and RecordPresent puts it into the back buffer.
	[[nodiscard]] bool OwnsPresent() const noexcept { return planned || converting; }
	[[nodiscard]] DXGI_FORMAT DisplayFormat() const noexcept { return displayFormat; }
	// Frames can be upscaled: planned, lanes bound, nothing has failed.
	[[nodiscard]] bool Ready() const noexcept { return planned && bound && !failed.load(std::memory_order_relaxed); }
	// The largest render size of the session (the lanes and FSR 4.1's context are sized for it): Quality's,
	// or the display size when the game started in Native AA. Each frame may render smaller (FrameWidth).
	[[nodiscard]] UINT RenderWidth() const noexcept { return renderWidth; }
	[[nodiscard]] UINT RenderHeight() const noexcept { return renderHeight; }
	// The render size of the frame upscaled in a_slot (BeginFrame), for frame generation's inputs.
	[[nodiscard]] UINT FrameWidth(UINT a_slot) const noexcept { return a_slot < kSlots ? params[a_slot].renderWidth : renderWidth; }
	[[nodiscard]] UINT FrameHeight(UINT a_slot) const noexcept { return a_slot < kSlots ? params[a_slot].renderHeight : renderHeight; }

	// The upscaler asks every frame before it renders at a_width x a_height: any size up to RenderWidth x
	// RenderHeight (the quality mode can be changed in game).
	bool ReadyFor(uint32_t a_width, uint32_t a_height);

	// SecondaryUpscaleCS.hlsl's b0: the frame's render size and the scale from display to render pixels.
	// Computed on the CPU, once, for both GPUs: the render GPU's Blit and the display GPU's Composite must
	// rebuild the same background bit for bit.
	struct BlitConstants
	{
		UINT renderWidth;
		UINT renderHeight;
		float scaleX;
		float scaleY;
	};
	static BlitConstants MakeBlitConstants(UINT a_renderWidth, UINT a_renderHeight, UINT a_displayWidth,
		UINT a_displayHeight) noexcept
	{
		return { a_renderWidth, a_renderHeight, static_cast<float>(a_renderWidth) / static_cast<float>(a_displayWidth),
			static_cast<float>(a_renderHeight) / static_cast<float>(a_displayHeight) };
	}

	// The finished frame's lane (CreateInterop), and the scene/depth/motion-vector lanes
	// (CreateFrameGenerationResources). BindLanes false (logged) means frames cannot be upscaled.
	void SetFinalLane(int a_lane);
	[[nodiscard]] bool HasFinalMirror() const noexcept;
	// Frames in flight this session (the bridge's slots).
	[[nodiscard]] UINT Slots() const noexcept;
	bool BindLanes(int a_sceneLane, int a_depthLane, int a_motionLane);
	bool BindUITileLanes(int a_tileMapLane, int a_tileAtlasLane);
	[[nodiscard]] bool UITilesBound() const noexcept { return uiTilesBound; }
	void Fail(const char* a_reason);

	// PostDisplay of a frame the render GPU drew for upscaling, after its scene lane was sent (game
	// thread): records the frame's render size, jitter, sharpness and camera. Submit queues the upscale.
	void BeginFrame(UINT a_slot, UINT a_renderWidth, UINT a_renderHeight, float a_jitterX, float a_jitterY,
		float a_sharpness);
	// Right after BeginFrame (DX12SwapChain::StartUpscale, on the thread that does the display GPU's
	// work): queues the upscale if the three lanes' reads are queued already; FinishSubmit retries.
	void Submit(UINT a_slot);
	// Present, after the bridge's Unpack: queues the upscale if Submit could not yet. True when
	// the frame was upscaled.
	bool FinishSubmit(UINT a_slot);
	// SecondaryUpscaleCS.hlsl's b2: final color grading (applied over scene+UI and native frames).
	struct ColorGradeConstants
	{
		float vibrance = 0.0f;
		float saturation = 0.0f;
		UINT flags = 0;       // bit 0: write HudlessOutput, bit 1: BT.2020 luma, bit 2: linear HDR
		float uiMaxPq = 1.0f; // CompositeMapped: precomputed PQ ceiling for UI paper/reference white
	};
	static_assert(sizeof(ColorGradeConstants) == 16);

	// PostProcessCS.hlsl's b0: secondary-GPU sharpening parameters.
	struct PostProcessConstants
	{
		UINT renderWidth = 0;
		UINT renderHeight = 0;
		float depthScaleX = 1.0f;
		float depthScaleY = 1.0f;
		float cameraNear = 0.1f;
		float cameraFar = 1000.0f;
		float slowSharpIntensity = 0.0f;
		float slowSharpThreshold = 0.1f;
		INT slowSharpRadius = 8;
		float fineSharpStrength = 0.0f;
		UINT flags = 0;       // bit 0: depth mask, bit 1: local contrast, bit 2: luma-only
		UINT colorSpace = 0;  // 0 = sRGB, 1 = HDR10 PQ, 2 = Linear HDR FP16
	};
	static_assert(sizeof(PostProcessConstants) == 48);

	// SecondaryUpscaleCS.hlsl's b3: UI-tile packing parameters (render GPU, PackUITiles).
	struct TilePackConstants
	{
		UINT budget = 0;
		UINT flags = 0;  // bit 0: FO4Isotope FP16 scene -> PQ finished mapping
		float tolerance = 0.0f;
		UINT reserved = 0;
	};
	static_assert(sizeof(TilePackConstants) == 16);

	// On the frame's direct list: the composite (a_upscaled) or a copy of the finished frame into
	// the back buffer (PRESENT before and after); converted to the swap chain's format if needed.
	// When an HDR presentation proxy (e.g. FO4Isotope) renders FP16 into kFrameBuffer and converts
	// to R10G10B10A2 PQ at Present, a_isotopeMapping carries its per-frame mapping constants.
	void RecordPresent(ID3D12GraphicsCommandList* a_list, UINT a_slot, bool a_upscaled, ID3D12Resource* a_backBuffer,
		const IsotopePresentationMapping* a_isotopeMapping = nullptr, const PostProcessSettings* a_postProcess = nullptr,
		bool a_useUITiles = false);
	// The FSR 4.1 result of a_slot: the UI-free frame for frame generation.
	[[nodiscard]] ID3D12Resource* Output(UINT a_slot) const noexcept;
	// After the frame's list was executed.
	void EndFrame(UINT a_slot, bool a_upscaled);

	// Every ~10 s from Present.
	void LogStats();

	static const char* FormatName(DXGI_FORMAT a_format);

private:
	static constexpr UINT kMarkUpscaleBegin = 0;
	static constexpr UINT kMarkUpscaleEnd = 1;
	static constexpr UINT kMarkPostProcessBegin = 2;
	static constexpr UINT kMarkPostProcessEnd = 3;
	static constexpr UINT kMarkPresentBegin = 4;
	static constexpr UINT kMarkPresentEnd = 5;
	static constexpr UINT kMarks = 6;
	static constexpr UINT kDescriptorsPerTable = 7;  // t0 scene, t1 finished, t2 upscaled, t3 tileMap, t4 tileAtlas, u0 composite, u1 hudless output
	static constexpr UINT kCompositeTablesPerSlot = 2;  // 0: t2 = outputs[slot], 1: t2 = ppOutputs[slot]
	static constexpr UINT kDescriptorsPerSlot = kCompositeTablesPerSlot * kDescriptorsPerTable;

	static constexpr UINT kPpTablesPerSlot = 4;
	static constexpr UINT kPpDescriptorsPerTable = 3;  // t0, t1, u0
	static constexpr UINT kPpTableSlowH = 0;
	static constexpr UINT kPpTableSlowV = 1;
	static constexpr UINT kPpTableFineFromScratchB = 2;
	static constexpr UINT kPpTableFineFromOutput = 3;

	struct FrameParams
	{
		UINT renderWidth = 0;  // the frame's render size (the lanes' top-left corner it fills)
		UINT renderHeight = 0;
		float jitterX = 0.0f;
		float jitterY = 0.0f;
		float sharpness = 0.0f;
		float cameraNear = 0.0f;
		float cameraFar = 0.0f;
		float fovY = 1.0f;
		PostProcessSettings postProcess{};  // snapshotted on the game thread for TrySubmit
		LARGE_INTEGER qpc{};  // when BeginFrame ran: FSR's frame time is measured between these
	};

	// Reads the upscaler's settings and checks what upscaling here needs; sets the render size.
	bool PlanUpscale();
	// a_upscale: the Composite pass, FSR 4.1 outputs, upscale list and timestamps. Always: the root
	// signature, descriptors and the display-format composite; Copy when the swap chain is not RGBA8.
	bool CreatePipeline(bool a_upscale);
	bool CreateComputePipeline(const char* a_entry, winrt::com_ptr<ID3D12PipelineState>& a_pipeline);
	bool CreatePostProcessPipeline();
	bool CreatePostProcessComputePipeline(const char* a_entry, winrt::com_ptr<ID3D12PipelineState>& a_pipeline);
	bool CreatePostProcessScratch();
	bool WritePostProcessDescriptors();
	void RecordPostProcess(UINT a_slot, ID3D12Resource* a_depth, ID3D12Resource* a_output, bool a_runSlow, bool a_runFine);
	[[nodiscard]] ColorGradeConstants MakeColorGradeConstants(const PostProcessSettings* a_postProcess,
		bool a_writeHudless, bool a_bt2020, bool a_linearHdr, float a_uiMaxPq = 1.0f) const noexcept;
	// a_format can be written from a shader (typed UAV store) on a_device.
	static bool Storable(ID3D12Device* a_device, DXGI_FORMAT a_format);
	bool WriteFinishedDescriptors();
	bool WriteCompositeDescriptors();
	// Copy's table per slot: t1 = a_finished[slot] (read as a_format), u0 = the composite.
	bool WriteCopyDescriptors(const std::array<ID3D12Resource*, kSlots>& a_finished, DXGI_FORMAT a_format);
	void RecordCopyThroughComposite(ID3D12GraphicsCommandList* a_list, UINT a_slot, ID3D12Resource* a_finished,
		ID3D12Resource* a_backBuffer, const ColorGradeConstants& a_grade);
	bool TrySubmit(UINT a_slot);
	void CollectTimings(UINT a_slot);

	bool planned = false;
	bool converting = false;
	bool bound = false;
	std::atomic<bool> failed{ false };  // set by the display side, read by the game thread too (Ready, ReadyFor)
	DXGI_FORMAT displayFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
	DXGI_FORMAT sceneFormat = DXGI_FORMAT_R8G8B8A8_UNORM;  // kFrameBuffer's format (may be FP16 under FO4Isotope)
	bool isotopeMapped = false;  // FP16 scene upscaled by FSR 4.1 -> mapped to R10G10B10A2 PQ in CompositeMapped

	// Single-GPU conversion: the game's finished frames on the same device, bound by SetLocalFrames.
	bool local = false;
	bool localBound = false;
	bool loggedLocalFrame = false;
	UINT localSlots = 2;
	DXGI_FORMAT sourceFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
	std::array<ID3D12Resource*, kSlots> localFrames{};  // not owned (DX12SwapChain's WrappedResources)

	UINT renderWidth = 0;
	UINT renderHeight = 0;
	UINT displayWidth = 0;
	UINT displayHeight = 0;
	int qualityMode = 1;     // at game start
	int maxQualityMode = 1;  // the mode whose render size everything is sized for (PlanUpscale)

	int finalLane = -1;
	bool hasFinalMirror = false;
	int sceneLane = -1;
	int depthLane = -1;
	int motionLane = -1;
	int tileMapLane = -1;
	int tileAtlasLane = -1;
	bool uiTilesBound = false;

	winrt::com_ptr<ID3D12Device> device;
	ID3D12CommandQueue* queue = nullptr;  // the FFX game queue, not owned

	std::array<winrt::com_ptr<ID3D12Resource>, kSlots> outputs;         // FSR 4.1 results (sceneFormat, display size)
	std::array<winrt::com_ptr<ID3D12Resource>, kSlots> hudlessOutputs;  // graded / PQ-mapped FSR 4.1 results for FFX FG (sourceFormat)
	std::array<bool, kSlots> useHudlessOutput{};                        // true when Output(slot) returns hudlessOutputs[slot]
	winrt::com_ptr<ID3D12Resource> composite;                           // UI over the FSR 4.1 result, copied to the back buffer
	                                                                    // (display format)

	winrt::com_ptr<ID3D12RootSignature> rootSignature;
	winrt::com_ptr<ID3D12PipelineState> pipeline;             // Composite (upscaling only)
	winrt::com_ptr<ID3D12PipelineState> mappedPipeline;       // CompositeMapped (FP16 scene -> PQ HDR10 back buffer)
	winrt::com_ptr<ID3D12PipelineState> tilesPipeline;        // CompositeTiles (bSendUITilesOnly)
	winrt::com_ptr<ID3D12PipelineState> mappedTilesPipeline;  // CompositeMappedTiles (FP16 scene + bSendUITilesOnly)
	winrt::com_ptr<ID3D12PipelineState> copyPipeline;         // Copy: finished frame -> composite (non-matching swap chain or color grading)
	winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
	UINT descriptorSize = 0;

	// Secondary-GPU sharpening passes (PostProcessCS.hlsl), run right after FSR 4.1 on outputs[slot].
	bool ppReady = false;
	winrt::com_ptr<ID3D12RootSignature> ppRootSignature;
	winrt::com_ptr<ID3D12PipelineState> ppSlowSharpH;
	winrt::com_ptr<ID3D12PipelineState> ppSlowSharpV;
	winrt::com_ptr<ID3D12PipelineState> ppFineSharp;
	winrt::com_ptr<ID3D12DescriptorHeap> ppDescriptors;
	winrt::com_ptr<ID3D12Resource> ppScratchA;  // sceneFormat, display size (SlowSharpH output)
	std::array<winrt::com_ptr<ID3D12Resource>, kSlots> ppOutputs;  // sceneFormat, display size (SlowSharpV / FineSharp per-slot output; avoids 66 MB CopyResource)
	std::array<bool, kSlots> slotPostProcessed{};                  // true when this slot's sharpened scene lives in ppOutputs[slot] instead of outputs[slot]

	// The upscale's own list per slot, submitted ahead of the frame's list on the same queue.
	std::array<winrt::com_ptr<ID3D12CommandAllocator>, kSlots> allocators;
	winrt::com_ptr<ID3D12GraphicsCommandList> list;

	std::array<bool, kSlots> pending{};    // BeginFrame ran, upscale not queued yet
	std::array<bool, kSlots> submitted{};  // upscale queued for this frame
	std::array<FrameParams, kSlots> params{};
	bool lastFrameUpscaled = false;
	LARGE_INTEGER lastDispatch{};
	UINT lastRenderWidth = 0;  // the previous upscale's render size: a change resets FSR 4.1's history
	UINT lastRenderHeight = 0;

	// Timestamps on the direct queue (durations only).
	winrt::com_ptr<ID3D12QueryHeap> queryHeap;
	winrt::com_ptr<ID3D12Resource> readback;
	const UINT64* readbackMapped = nullptr;  // persistently mapped readback buffer
	UINT64 timestampFrequency = 0;
	double timestampToMs = 0.0;
	std::array<UINT, kSlots> written{};  // bit per mark recorded since the slot was last read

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

	Average statUpscale;      // ms, FSR 4.1 on the display GPU
	Average statPostProcess;  // ms, SlowSharp + FineSharp on the display GPU
	Average statComposite;    // ms, composite + copy into the back buffer
	UINT64 statUpscaled = 0;
	UINT64 statNative = 0;
	UINT64 statResets = 0;
	LARGE_INTEGER statLastLog{};
	bool loggedFirstDispatch = false;
	bool loggedSizeMismatch = false;
};
