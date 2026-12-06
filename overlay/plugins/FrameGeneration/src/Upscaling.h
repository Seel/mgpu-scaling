#pragma once

#include "Buffer.h"
#include "FrameSlots.h"
#include "PostProcessSettings.h"

#include "SimpleIni.h"

#include <atomic>

class Upscaling
{
public:
	enum class FrameGenType : int { kFSR3 = 0, kDLSSG = 1, kXeSSFG = 2 };

	static Upscaling* GetSingleton()
	{
		// Never destroyed: at DLL_PROCESS_DETACH of an ending process the GPU drivers are already gone, and a
		// destructor would release D3D12 objects into them (CrossAdapterBridge::OnProcessExit).
		static Upscaling* singleton = new Upscaling();
		return singleton;
	}

	struct Settings
	{
		bool frameGenerationMode = true;
		bool frameLimitMode = true;
		bool disableInMenus = true;  ///< Disable frame generation in menus to avoid interpolation artifacts
		bool debugLogging = false;
		int frameGenType = 0;    // 0=FSR3, 1=DLSS-G, 2=XeSS-FG
		int frameGenFrames = 1;  // 1=2x, 2=3x, 3=4x (MFG, RTX 50+ only)
		bool secondaryGPU = false;       ///< Run FSR3 FG and present on a second GPU (the one driving the monitor)
		std::string secondaryGPUName;    ///< Optional: substring of the secondary GPU's name, if auto-selection is ambiguous
		bool sendHudlessFrame = true;    ///< Send the extra UI-free frame (off = less PCIe, HUD smears)
		// Test (branch test/mv-freeze-hud-bars): zero the motion vectors under the HUD bars so
		// frame generation holds them still. Re-read with the other settings, so it can be
		// flipped in the ini while the game runs.
		bool freezeHudMotionVectors = true;
		bool asyncUnpack = true;         ///< Secondary GPU unpacks on a copy queue, lane by lane (off = on the direct queue)
		bool earlyTransfer = true;       ///< Copy depth/MVs/HUD-less at their frame hooks, not at Present
		bool earlyUnpack = true;         ///< ...and queue the display GPU's read of them there too
		int halfResDepthMV = 1;          ///< 0 full, 1 depth at half res (rebuilt on the display GPU), 2 depth + MVs at half res
		int fsrRuntime = 1;              ///< 0 FidelityFX SDK 1.1.4 (FSR 3.1.4), 1 FSR SDK 2.4 (newest provider offered)
		int fsrSwapChainProvider = 0;    ///< SDK 2.4 only: 0 newest offered, 1 newest 3.x (A/B against 4.0.0 pacing)
		int fsrFrameGenProvider = 0;     ///< SDK 2.4 only: 0 newest offered (4.x ML where available), 1 newest 3.x
		bool fsrReduceCpuSpin = true;    ///< SDK 2.4 only: allow WaitForSingleObject + hybrid spin in FFX swap chain pacing (live)
		bool renderGPUPresent = true;    ///< Borderless windowed: present a hidden 16x16 D3D11 swap chain on the render GPU every frame so its driver gets frame boundaries (plans/SLOW-SESSIONS.md H1.3)
		bool extraFrameInFlight = true;  ///< Second-GPU mode: 3 swap-chain buffers instead of 2 (FrameSlots.h); restart
		bool directGpuCopy = false;      ///< Second-GPU mode: the render GPU writes into the display GPU's VRAM (PeerCopy.h); restart
		int directGpuCopyRoute = 0;      ///< bDirectGPUCopy's display-GPU side: 0 = D3D12 GPU upload heaps when offered (Win11 24H2+), else Vulkan; 1 = Vulkan; restart
		bool displayThread = true;       ///< Hidden test switch (ini only, not in MCM): 0 = FFX's Present on the game thread, for A/B runs; restart
		bool measureUITiles = false;     ///< Hidden measurement switch (ini only): 1 = run the D3D11 UI-tiles measurement pass every frame
		bool sendUITilesOnly = false;    ///< Second-GPU FSR 4.1 mode: send only 32x32 tiles containing UI instead of the full 4K final frame; restart
		int uiTileBudgetPercent = 15;    ///< Max % of screen tiles packed into the UI tile atlas before falling back to full frames (5..50); restart
		PostProcessSettings postProcess; ///< [PostProcess]: secondary-GPU sharpening and final color grading (live)
	};

	Settings settings;

	// What CreateFrameGenerationResources set up from settings.halfResDepthMV (0 when not on a
	// second GPU or when setup failed). Fixed for the session: the buffers and lanes are sized for it.
	int halfResMode = 0;
	// Whether CreateFrameGenerationResources registered the HUD-less lane (settings.sendHudlessFrame
	// at that time). Fixed for the session, so changing the setting in MCM waits for a restart
	// instead of leaving FSR3 with a lane that is no longer filled.
	bool hudlessActive = true;

	// FG-GPU1: FSR 4.1 upscaling on the second GPU (SecondaryUpscale). Upscaling.dll reports each
	// frame, before it renders, whether it renders it for the second GPU to upscale, at which size
	// and with which jitter (render pixels). Cleared at Present, so a frame it did not report is native.
	struct ExternalFrame
	{
		bool valid = false;
		bool active = false;
		uint32_t width = 0;
		uint32_t height = 0;
		float jitterX = 0.0f;
		float jitterY = 0.0f;
		float sharpness = 0.0f;
		bool captured = false;  // PostDisplay already took the scene (it must not take the stretch back)
	};
	ExternalFrame externalFrame;
	// The lanes carry the render-resolution scene, depth and motion vectors (fixed for the session).
	bool secondaryUpscaleLanes = false;
	int sceneLane = -1;
	int depthLane = -1;
	int motionLane = -1;
	// Their size: the largest render size of the session (SecondaryUpscale::RenderWidth).
	UINT laneWidth = 0;
	UINT laneHeight = 0;
	// Full size of RenderTarget::kMain (for corner-only PreAlpha copies when secondaryUpscaleLanes is active).
	UINT mainWidth = 0;
	UINT mainHeight = 0;
	// The corner of the lanes this frame fills: the size the upscaler renders it at (the quality mode can
	// change in game), or the last such size for a native frame. Fixed at the frame's first hook
	// (LatchLaneExtent), so every copy, the blit and both GPUs agree; released at Present (Reset).
	UINT extentWidth = 0;
	UINT extentHeight = 0;
	UINT lastExtentWidth = 0;
	UINT lastExtentHeight = 0;
	bool extentLatched = false;
	void LatchLaneExtent();
	// PostDisplay copied this frame's scene for the second GPU (per frameIndex, cleared at Present).
	bool frameUpscaled[kMaxFrameSlots] = {};
	// FO4Isotope's presentationProxyDomain at PostDisplay (0=unknown, 1=vanillaSdr, 2=linear709, 3=linear2020, 4=sRGB, 5=gamma22).
	uint32_t frameSceneDomain[kMaxFrameSlots] = {};
	// Render GPU: the full-size frame buffer is filled from the scene before the UI is drawn.
	// Direct UAV write into kFrameBuffer skips the 4K intermediate texture and 66 MB CopyResource;
	// sceneBlitTarget is created lazily only as a fallback (no UAV bind on kFrameBuffer) or for bMeasureUITiles.
	Texture2D* sceneBlitTarget = nullptr;
	DXGI_FORMAT sceneBlitFormat = DXGI_FORMAT_UNKNOWN;
	ID3D11ComputeShader* sceneBlitCS = nullptr;
	winrt::com_ptr<ID3D11Buffer> sceneBlitConstants;  // SecondaryUpscale::BlitConstants (b0), for the extent below
	UINT sceneBlitConstantsWidth = 0;
	UINT sceneBlitConstantsHeight = 0;
	ID3D11Resource* directBlitFrameBuffer = nullptr;
	winrt::com_ptr<ID3D11UnorderedAccessView> directBlitUAV;
	bool directBlitLogged = false;
	bool CreateSceneBlit(DXGI_FORMAT a_format);
	bool EnsureSceneBlitTarget();
	void FillFrameBufferFromScene(ID3D11DeviceContext* a_context, ID3D11Resource* a_frameBuffer, UINT a_width, UINT a_height);

	// Render GPU: UI-tiles-only final-frame transfer (bSendUITilesOnly, plans/UI-TILES.md part 2).
	bool uiTilesActive = false;
	bool uiTilesIsotopeMapped = false;
	bool uiTilesFallback = false;
	UINT uiTilesX = 0;
	UINT uiTilesY = 0;
	UINT uiTileBudget = 0;
	int uiTileMapLane = -1;
	int uiTileAtlasLane = -1;
	Texture2D* uiTileMapShared[kMaxFrameSlots]{};
	Texture2D* uiTileAtlasShared[kMaxFrameSlots]{};
	winrt::com_ptr<ID3D12Resource> uiTileMapShared12[kMaxFrameSlots];
	winrt::com_ptr<ID3D12Resource> uiTileAtlasShared12[kMaxFrameSlots];
	ID3D11ComputeShader* packUITilesCS = nullptr;
	winrt::com_ptr<ID3D11Buffer> uiTilePackConstants;
	winrt::com_ptr<ID3D11Buffer> uiTileIsotopeConstants;
	winrt::com_ptr<ID3D11Buffer> uiTileCounter;
	winrt::com_ptr<ID3D11UnorderedAccessView> uiTileCounterUAV;
	static constexpr UINT kUiTileReadbackRing = 6;
	winrt::com_ptr<ID3D11Buffer> uiTileReadback[kUiTileReadbackRing];
	uint64_t uiTileSubmitted = 0;
	uint64_t uiTileCollected = 0;
	UINT uiTileFallbackFrames = 0;
	UINT64 uiTileStatTileFrames = 0;
	UINT64 uiTileStatFullFrames = 0;
	UINT64 uiTileStatFallbacks = 0;
	UINT64 uiTileStatOverflows = 0;
	UINT64 uiTileStatDirtySum = 0;
	UINT uiTileStatDirtyMax = 0;
	UINT64 uiTileStatMeasured = 0;
	LARGE_INTEGER uiTileStatLastLog{};
	bool CreateUITilePackResources(DXGI_FORMAT a_sceneFormat);
	bool PrepareUITilesFrame(ID3D11DeviceContext* a_context, UINT a_slot, bool a_frameUpscaled,
		ID3D11ShaderResourceView* a_finishedSRV, const void* a_isotopeMapping, bool a_hasIsotopeMapping);
	void DispatchPackUITiles(ID3D11DeviceContext* a_context, UINT a_slot, ID3D11ShaderResourceView* a_finishedSRV,
		const void* a_isotopeMapping, bool a_hasIsotopeMapping);
	void CollectUITileReadbacks(ID3D11DeviceContext* a_context);
	void LogUITileStats();

	bool highFPSPhysicsFixLoaded = false;

	FrameGenType activeFrameGenType = FrameGenType::kFSR3;
	bool d3d12Interop = false;
	// Single GPU with frame generation off at start (DX11Hooks::Install): no proxy, no frame-generation hooks,
	// only the upscaler runs. Fixed for the session.
	bool plainSingleGPU = false;
	double refreshRate = 0.0f;

	// One per frame in flight (DX12SwapChain::frameSlots), indexed by frameIndex.
	Texture2D* HUDLessBufferShared[kMaxFrameSlots]{};
	Texture2D* depthBufferShared[kMaxFrameSlots]{};
	Texture2D* motionVectorBufferShared[kMaxFrameSlots]{};
	Texture2D* UIColorAlphaShared[kMaxFrameSlots]{};

	winrt::com_ptr<ID3D12Resource> HUDLessBufferShared12[kMaxFrameSlots];
	winrt::com_ptr<ID3D12Resource> depthBufferShared12[kMaxFrameSlots];
	winrt::com_ptr<ID3D12Resource> motionVectorBufferShared12[kMaxFrameSlots];
	winrt::com_ptr<ID3D12Resource> UIColorAlphaShared12[kMaxFrameSlots];

	// Test: the all-zero texture ZeroHudMotionVectors copies from, cached lane desc/rects, and one-time log flag.
	winrt::com_ptr<ID3D11Texture2D> mvFreezeZeroTexture;
	bool mvFreezeLogged = false;
	bool mvFreezeDescCached = false;
	DXGI_FORMAT mvFreezeFormat = DXGI_FORMAT_UNKNOWN;
	UINT mvFreezeTexWidth = 0;
	UINT mvFreezeTexHeight = 0;
	UINT mvFreezeCachedImageW = 0;
	UINT mvFreezeCachedImageH = 0;
	UINT mvFreezeCachedScreenW = 0;
	UINT mvFreezeCachedScreenH = 0;
	struct CachedHudFreezeCopy
	{
		UINT dstX = 0;
		UINT dstY = 0;
		D3D11_BOX srcBox{};
		bool valid = false;
	};
	CachedHudFreezeCopy mvFreezeCopies[2]{};

	std::atomic<bool> settingsReloadRequested{ false };
	void RequestSettingsReload() noexcept { settingsReloadRequested.store(true, std::memory_order_relaxed); }

	ID3D11ComputeShader* copyDepthToSharedBufferCS = nullptr;
	ID3D11ComputeShader* generateSharedBuffersCS = nullptr;
	ID3D11ComputeShader* generateUIBufferCS = nullptr;
	ID3D11ComputeShader* halfResPostAlphaCS = nullptr;  // halfResMode: GenerateSharedBuffersCS at half res
	ID3D11ComputeShader* halfResCopyCS = nullptr;       // halfResMode: the no-reticle copy at half res

	bool setupBuffers = false;

	bool imagespaceComplete = false;

	void LoadSettings();
	void ReloadSettingsIfNeeded();

	void PostPostLoad();

	void CreateFrameGenerationResources();
	// Decides halfResMode and compiles what it needs; falls back to 0 (logged) on any failure.
	void SetupHalfResDepthMV(UINT a_width, UINT a_height);
	void PreAlpha();
	void PostAlpha();
	void CopyBuffersToSharedResources();
	// Test (branch test/mv-freeze-hud-bars): zero the motion vectors under the HUD rectangles so
	// frame generation holds those pixels still. Rectangles are in display (swap chain) pixels.
	void ZeroHudMotionVectors(ID3D11DeviceContext* a_context);
	void GenerateUIBuffer();

	static void TimerSleepQPC(int64_t targetQPC);

	void FrameLimiter(bool a_useFrameGeneration);

	void GameFrameLimiter();

	static double GetRefreshRate(HWND a_window);

	void PostDisplay(float a_preWidthRatio = 1.0f, float a_preHeightRatio = 1.0f);

	void Reset();

	static void InstallHooks();
};
