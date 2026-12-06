#pragma once

// FSR SDK 2.4 API headers, vendored unmodified under include/ffx2 (MIT). They describe both
// runtimes this plugin can load: the struct type IDs and layouts used with FidelityFX SDK 1.1.4
// are unchanged in 2.4, so the old runtime is driven with the same headers and simply never
// receives the structs that only 2.x knows (version descriptors, PrepareV2, HUD-less format).
#include <ffx2/api/include/ffx_api.hpp>
#include <ffx2/api/include/ffx_api_loader.h>
#include <ffx2/api/include/ffx_api_types.h>
#include <ffx2/api/include/dx12/ffx_api_dx12.hpp>
#include <ffx2/framegeneration/include/ffx_framegeneration.hpp>
#include <ffx2/framegeneration/include/dx12/ffx_api_framegeneration_dx12.hpp>
#include <ffx2/upscalers/include/ffx_upscale.hpp>

#include <string>

#include "Buffer.h"

// Entry points of whichever runtime DLL LoadFFX() loaded. The SDK's own ffx:: call helpers call
// the ffx* exports directly (meant for linking an import library), so calls go through here.
extern ffxFunctions ffxModule;

namespace ffxm
{
	template <class... Desc>
	inline ffx::ReturnCode CreateContext(ffx::Context& a_context, Desc&... a_desc)
	{
		return static_cast<ffx::ReturnCode>(ffxModule.CreateContext(&a_context, ffx::LinkHeaders(a_desc.header...), nullptr));
	}

	template <class... Desc>
	inline ffx::ReturnCode Configure(ffx::Context& a_context, Desc&... a_desc)
	{
		return static_cast<ffx::ReturnCode>(ffxModule.Configure(&a_context, ffx::LinkHeaders(a_desc.header...)));
	}

	template <class... Desc>
	inline ffx::ReturnCode Dispatch(ffx::Context& a_context, Desc&... a_desc)
	{
		return static_cast<ffx::ReturnCode>(ffxModule.Dispatch(&a_context, ffx::LinkHeaders(a_desc.header...)));
	}

	template <class... Desc>
	inline ffx::ReturnCode Query(ffx::Context& a_context, Desc&... a_desc)
	{
		return static_cast<ffx::ReturnCode>(ffxModule.Query(&a_context, ffx::LinkHeaders(a_desc.header...)));
	}

	template <class... Desc>
	inline ffx::ReturnCode QueryGlobal(Desc&... a_desc)
	{
		return static_cast<ffx::ReturnCode>(ffxModule.Query(nullptr, ffx::LinkHeaders(a_desc.header...)));
	}

	const char* ReturnCodeName(uint32_t a_rc);
}

class FidelityFX
{
public:
	static FidelityFX* GetSingleton()
	{
		// Never destroyed: at DLL_PROCESS_DETACH of an ending process the GPU drivers are already gone, and a
		// destructor would release D3D12 objects into them (CrossAdapterBridge::OnProcessExit).
		static FidelityFX* singleton = new FidelityFX();
		return singleton;
	}

	// iFSRRuntime. kLegacy is what this plugin shipped with and is driven exactly as before.
	enum class Runtime : int
	{
		kLegacy = 0,  // FidelityFX SDK 1.1.4: amd_fidelityfx_dx12.dll, FSR 3.1.4
		kSDK24 = 1    // FSR SDK 2.4: amd_fidelityfx_loader_dx12.dll + amd_fidelityfx_framegeneration_dx12.dll
	};

	HMODULE module = nullptr;
	Runtime runtime = Runtime::kLegacy;

	ffx::Context swapChainContext{};
	ffx::Context frameGenContext{};
	HWND window = nullptr;
	// The swap chain's real format, read from its back buffer after creation (an HDR add-on may have
	// changed it from the game's format). Frame generation is created with it.
	DXGI_FORMAT displayFormat = DXGI_FORMAT_UNKNOWN;
	// The format the game renders into its frame buffer and HUD-less copy (RGBA8 in SDR / ReShade
	// AutoHDR, R10G10B10A2_UNORM or R16G16B16A16_FLOAT with native HDR mods such as FO4Isotope).
	DXGI_FORMAT sourceFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
	// Frame generation knows the HUD-less frame's format: SDK 2.4 is told it, SDK 1.1.4 assumes
	// the back buffer's. False with 1.1.4 under a back buffer of another format (HDR add-on); frame
	// generation then stays off (DX12SwapChain::Present), because giving FFX no HUD-less frame
	// instead leaves it without a scene (black screen, found on test/mv-freeze-hud-bars).
	bool hudlessFormatKnown = true;

	// FG-GPU1: FSR 4.1 upscaling on the display GPU (SDK 2.4 only; see SecondaryUpscale).
	ffx::Context upscaleContext{};
	std::string upscalerProvider;

	// What frame generation reads instead of the plugin's own buffers on a frame the display GPU
	// upscaled: the FSR 4.1 output as the UI-free frame, and the size and jitter it was rendered at.
	struct FrameOverride
	{
		ID3D12Resource* hudless = nullptr;
		uint32_t renderWidth = 0;
		uint32_t renderHeight = 0;
		float jitterX = 0.0f;  // render pixels, as Upscaling.dll applied it
		float jitterY = 0.0f;
	};

	// Everything Present reads about one game frame. The game state part (camera, jitter, dynamic
	// resolution, the moment of the frame) is captured on the game thread at its Present
	// (CaptureGameState), because in second-GPU mode FFX is driven from the display thread a frame or
	// two later, while the game already changes that state for the next frame.
	struct FrameInputs
	{
		UINT slot = 0;
		ID3D12GraphicsCommandList* commandList = nullptr;  // the frame's direct list (prepare dispatch)
		ID3D12Resource* backBuffer = nullptr;              // the composed frame (bSendHudlessFrame = 0 stand-in)
		bool useFrameGeneration = false;
		bool sendHudlessFrame = true;  // settings.sendHudlessFrame when the frame was presented
		bool hasOverride = false;
		FrameOverride frameOverride{};

		// Game state at the frame's Present.
		LARGE_INTEGER qpc{};  // frame time is measured between these
		uint32_t screenWidth = 0;
		uint32_t screenHeight = 0;
		float offsetX = 0.0f;  // the game's jitter
		float offsetY = 0.0f;
		float dynamicWidthRatio = 1.0f;
		float dynamicHeightRatio = 1.0f;
		float cameraNear = 0.0f;
		float cameraFar = 0.0f;
		float cameraPosition[3]{};
		float cameraUp[3]{};  // unit vectors
		float cameraRight[3]{};
		float cameraForward[3]{};
		float fovY = 1.0f;
	};
	// Fills a_inputs' game-state part from the live game (game thread only).
	static void CaptureGameState(FrameInputs& a_inputs);

	void LoadFFX();
	// Creates the FFX frame-generation swap chain and the frame generation context. With the SDK
	// 2.4 runtime a creation failure falls back to SDK 1.1.4 once, so the game still starts.
	void CreateSwapChain(IDXGIFactory5* a_dxgiFactory, DXGI_SWAP_CHAIN_DESC1* a_desc, HWND a_window,
		ID3D12CommandQueue* a_queue, IDXGISwapChain4** a_swapChain);
	// Configures frame generation for the frame and records its prepare dispatch on a_inputs.commandList.
	// Called by one thread at a time, in frame order (the render thread, or the display thread).
	void Present(const FrameInputs& a_inputs);

	// FSR 4.x upscaler on a_device for a_render -> a_display. Only the SDK 2.4 runtime, and only an
	// FSR 4 provider: false (logged) when the runtime, GPU or driver does not offer one.
	bool CreateUpscaler(ID3D12Device* a_device, uint32_t a_renderWidth, uint32_t a_renderHeight, uint32_t a_displayWidth,
		uint32_t a_displayHeight, DXGI_FORMAT a_sourceFormat, bool a_debugChecking);
	void DestroyUpscaler();
	ffx::ReturnCode DispatchUpscale(ffx::DispatchDescUpscale& a_dispatch);

	// The world camera's vertical field of view in radians (FSR upscaling and frame generation).
	// The renderer's camera state belongs to whichever pass ran last (a 2D camera after imagespace,
	// another one at Present), so it is sampled in the world pass and latched; 1 rad until then.
	static void SampleWorldCameraFov(float a_aspect, const char* a_where);
	static float VerticalFov();

	[[nodiscard]] const char* RuntimeName() const;
	// SDK 2.4 only: switches FFX swap chain pacing between spin-waiting (default) and OS fence waits / hybrid spin.
	void ApplyFramePacingTuning(bool a_reduceCpuSpin);

private:
	bool cpuSpinReduced = false;
	bool LoadRuntime(Runtime a_runtime);
	bool CreateContexts(IDXGIFactory5* a_dxgiFactory, DXGI_SWAP_CHAIN_DESC1* a_desc, HWND a_window,
		ID3D12CommandQueue* a_queue, IDXGISwapChain4** a_swapChain);
	void DestroyContexts(IDXGISwapChain4** a_swapChain);
	void LogEnvironment(HWND a_window);
};
