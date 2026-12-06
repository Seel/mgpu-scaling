#include "Upscaling.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include <d3dcompiler.h>

#include "CrossAdapterBridge.h"
#include "DX12SwapChain.h"
#include "DirectXMath.h"
#include "FidelityFX.h"
#include "GameThreadTime.h"
#include "SecondaryUpscale.h"
#include "MGPUScaling.h"

// --- HUD motion-vector freeze test (branch test/mv-freeze-hud-bars) -----------------------
// Rectangles in display (swap chain) pixels, measured on a 3840x2160 screen: the health bar
// and the AP bar below it. Their motion vectors, plus a margin, are zeroed before the lane
// crosses so frame generation has nothing to move there. The rectangles are converted with the
// motion-vector lane's own scale against the swap chain, so they follow the render resolution
// (4K -> 2560x1440 at Quality, i.e. 2/3: 63,2051 602x17 -> 42,1367 402x12 and
// 63,2093 602x13 -> 42,1395 402x9).
namespace
{
	struct HudFreezeRect
	{
		float x, y, w, h;
	};

	constexpr HudFreezeRect kHudFreezeRects[] = {
		{ 63.0f, 2051.0f, 602.0f, 17.0f },
		{ 63.0f, 2093.0f, 602.0f, 13.0f },
	};
	constexpr int kHudFreezeMargin = 2;  // motion-vector texels on every side
	constexpr UINT kHudFreezeZeroWidth = 1024;
	constexpr UINT kHudFreezeZeroHeight = 64;
}

enum class RenderTarget
{
	kFrameBuffer = 0,

	kRefractionNormal = 1,
	
	kMainPreAlpha = 2,
	kMain = 3,
	kMainTemp = 4,

	kSSRRaw = 7,
	kSSRBlurred = 8,
	kSSRBlurredExtra = 9,

	kMainVerticalBlur = 14,
	kMainHorizontalBlur = 15,

	kSSRDirection = 10,
	kSSRMask = 11,

	kUI = 17,
	kUITemp = 18,

	kGbufferNormal = 20,
	kGbufferNormalSwap = 21,
	kGbufferAlbedo = 22,
	kGbufferEmissive = 23,
	kGbufferMaterial = 24, //  Glossiness, Specular, Backlighting, SSS

	kSSAO = 28,

	kTAAAccumulation = 26,
	kTAAAccumulationSwap = 27,

	kMotionVectors = 29,

	kUIDownscaled = 36,
	kUIDownscaledComposite = 37,

	kMainDepthMips = 39,

	kUnkMask = 57,

	kSSAOTemp = 48,
	kSSAOTemp2 = 49,
	kSSAOTemp3 = 50,

	kDiffuseBuffer = 58,
	kSpecularBuffer = 59,

	kDownscaledHDR = 64,
	kDownscaledHDRLuminance2 = 65,
	kDownscaledHDRLuminance3 = 66,
	kDownscaledHDRLuminance4 = 67,
	kDownscaledHDRLuminance5Adaptation = 68,
	kDownscaledHDRLuminance6AdaptationSwap = 69,
	kDownscaledHDRLuminance6 = 70,

	kCount = 101
};

enum class DepthStencilTarget
{
	kMainOtherOther = 0,
	kMainOther = 1,
	kMain = 2,
	kMainCopy = 3,
	kMainCopyCopy = 4,

	kShadowMap = 8,

	kCount = 13
};

ID3D11DeviceChild* CompileShader(const wchar_t* FilePath, const char* ProgramType, const char* Program = "main",
	const D3D_SHADER_MACRO* Defines = nullptr)
{
	auto rendererData = RE::BSGraphics::GetRendererData();
	auto device = reinterpret_cast<ID3D11Device*>(rendererData->device);

	// Compiler setup
	uint32_t flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;

	ID3DBlob* shaderBlob = nullptr;
	ID3DBlob* shaderErrors = nullptr;

	std::string str;
	std::wstring path{ FilePath };
	std::transform(path.begin(), path.end(), std::back_inserter(str), [](wchar_t c) {
		return (char)c;
	});
	if (!std::filesystem::exists(FilePath)) {
		REX::ERROR("Failed to compile shader; {} does not exist", str);
		return nullptr;
	}
	if (FAILED(D3DCompileFromFile(FilePath, Defines, D3D_COMPILE_STANDARD_FILE_INCLUDE, Program, ProgramType, flags, 0, &shaderBlob, &shaderErrors))) {
		REX::WARN("Shader compilation failed:\n\n{}", shaderErrors ? static_cast<char*>(shaderErrors->GetBufferPointer()) : "Unknown error");
		if (shaderErrors) shaderErrors->Release();
		if (shaderBlob) shaderBlob->Release();
		return nullptr;
	}
	if (shaderErrors) {
		REX::DEBUG("Shader logs:\n{}", static_cast<char*>(shaderErrors->GetBufferPointer()));
		shaderErrors->Release();
	}

	ID3D11ComputeShader* regShader;
	DX::ThrowIfFailed(device->CreateComputeShader(shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize(), nullptr, &regShader));
	shaderBlob->Release();
	return regShader;
}

void Upscaling::LoadSettings()
{
	CSimpleIniA ini;
	ini.SetUnicode();
	// Shipped defaults, then the user's MCM changes: the [FrameGeneration] section of MGPUScaling.ini.
	mgpu::LoadSettings(ini);
	const char* section = mgpu::kFrameGenerationSection;

	settings.frameGenerationMode = ini.GetBoolValue(section, "bFrameGenerationMode", true);
	settings.frameLimitMode = ini.GetBoolValue(section, "bFrameLimitMode", true);
	settings.disableInMenus = ini.GetBoolValue(section, "bDisableInMenus", true);
	settings.debugLogging = ini.GetBoolValue(section, "bEnableDebugLogging", false);
	settings.frameGenType = (int)ini.GetLongValue(section, "iFrameGenType", 0);
	// MCM stepper is 0-indexed (0=2x, 1=3x, 2=4x) but we store as numFramesToGenerate (1, 2, 3)
	settings.frameGenFrames = std::clamp((int)ini.GetLongValue(section, "iFrameGenFrames", 0) + 1, 1, 3);
	settings.secondaryGPU = ini.GetBoolValue(section, "bFrameGenOnSecondaryGPU", false);
	settings.secondaryGPUName = ini.GetValue(section, "sSecondaryGPUName", "");
	// bTransportHudLess was the old name of this switch; keep reading it so an existing
	// settings.ini (or a test build someone edited) is not silently reset to the default.
	if (ini.KeyExists(section, "bSendHudlessFrame"))
		settings.sendHudlessFrame = ini.GetBoolValue(section, "bSendHudlessFrame", true);
	else
		settings.sendHudlessFrame = ini.GetBoolValue(section, "bTransportHudLess", true);
	settings.asyncUnpack = ini.GetBoolValue(section, "bAsyncUnpack", true);
	settings.freezeHudMotionVectors = ini.GetBoolValue(section, "bFreezeHudMotionVectors", true);
	settings.earlyTransfer = ini.GetBoolValue(section, "bEarlyTransfer", true);
	settings.earlyUnpack = ini.GetBoolValue(section, "bEarlyUnpack", true);
	settings.halfResDepthMV = std::clamp(static_cast<int>(ini.GetLongValue(section, "iHalfResDepthMV", 1)), 0, 2);
	settings.fsrRuntime = std::clamp(static_cast<int>(ini.GetLongValue(section, "iFSRRuntime", 1)), 0, 1);
	settings.fsrSwapChainProvider = std::clamp(static_cast<int>(ini.GetLongValue(section, "iFSRSwapChainProvider", 0)), 0, 1);
	settings.fsrFrameGenProvider = std::clamp(static_cast<int>(ini.GetLongValue(section, "iFSRFrameGenProvider", 0)), 0, 1);
	settings.fsrReduceCpuSpin = ini.GetBoolValue(section, "bFSRReduceCpuSpin", true);
	settings.renderGPUPresent = ini.GetBoolValue(section, "bRenderGPUPresent", true);
	settings.extraFrameInFlight = ini.GetBoolValue(section, "bExtraFrameInFlight", true);
	settings.directGpuCopy = ini.GetBoolValue(section, "bDirectGPUCopy", false);
	settings.directGpuCopyRoute = std::clamp(static_cast<int>(ini.GetLongValue(section, "iDirectGPUCopyRoute", 0)), 0, 1);
	// Hidden test switches: only in a hand-edited MGPUScaling.ini.
	settings.displayThread = ini.GetBoolValue(section, "bDisplayThread", true);
	settings.measureUITiles = ini.GetBoolValue(section, "bMeasureUITiles", false);
	settings.sendUITilesOnly = ini.GetBoolValue(section, "bSendUITilesOnly", false);
	settings.uiTileBudgetPercent = std::clamp(static_cast<int>(ini.GetLongValue(section, "iUITileBudgetPercent", 15)), 5, 50);

	const char* ppSection = mgpu::kPostProcessSection;
	auto& pp = settings.postProcess;
	pp.enabled = ini.GetBoolValue(ppSection, "bEnablePostProcess", true);
	pp.slowSharpEnable = ini.GetBoolValue(ppSection, "bSlowSharpEnable", false);
	pp.slowSharpIntensity = std::clamp(static_cast<float>(ini.GetDoubleValue(ppSection, "fSlowSharpIntensity", 0.5)), 0.0f, 2.0f);
	pp.slowSharpThreshold = std::clamp(static_cast<float>(ini.GetDoubleValue(ppSection, "fSlowSharpThreshold", 0.1)), 0.01f, 0.5f);
	pp.slowSharpRadius = std::clamp(static_cast<int>(ini.GetLongValue(ppSection, "iSlowSharpRadius", 8)), 1, 16);
	pp.fineSharpEnable = ini.GetBoolValue(ppSection, "bFineSharpEnable", false);
	pp.fineSharpStrength = std::clamp(static_cast<float>(ini.GetDoubleValue(ppSection, "fFineSharpStrength", 0.7)), 0.0f, 1.5f);
	pp.fineSharpDepthMask = ini.GetBoolValue(ppSection, "bFineSharpDepthMask", true);
	pp.fineSharpLocalContrast = ini.GetBoolValue(ppSection, "bFineSharpLocalContrast", true);
	pp.fineSharpLumaOnly = ini.GetBoolValue(ppSection, "bFineSharpLumaOnly", true);
	pp.vibrance = std::clamp(static_cast<float>(ini.GetDoubleValue(ppSection, "fVibrance", 0.0)), -1.0f, 1.0f);
	pp.saturation = std::clamp(static_cast<float>(ini.GetDoubleValue(ppSection, "fSaturation", 0.0)), -1.0f, 1.0f);

	static bool loggedOnce = false;
	if (!loggedOnce) {
		REX::INFO("[Frame Generation] bFrameGenerationMode: {}", settings.frameGenerationMode);
		REX::INFO("[Frame Generation] bFrameLimitMode: {}", settings.frameLimitMode);
		REX::INFO("[Frame Generation] iFrameGenType: {} (0=FSR3, 1=DLSS-G, 2=XeSS-FG)", settings.frameGenType);
		REX::INFO("[Frame Generation] iFrameGenFrames: {} (1=2x, 2=3x MFG, 3=4x MFG)", settings.frameGenFrames);
		REX::INFO("[Frame Generation] bFrameGenOnSecondaryGPU: {} sSecondaryGPUName: \"{}\"",
			settings.secondaryGPU, settings.secondaryGPUName);
		REX::INFO("[Frame Generation] bSendHudlessFrame: {} (extra UI-free frame; off = less PCIe, HUD smears)",
			settings.sendHudlessFrame);
		REX::INFO("[Frame Generation] bFreezeHudMotionVectors (test): {}", settings.freezeHudMotionVectors);
		REX::INFO("[Frame Generation] bAsyncUnpack: {} (secondary GPU unpacks on a copy queue as each buffer arrives)",
			settings.asyncUnpack);
		REX::INFO("[Frame Generation] bEarlyTransfer: {} (depth/MVs/HUD-less cross during the frame, not at Present)",
			settings.earlyTransfer);
		REX::INFO("[Frame Generation] bEarlyUnpack: {} (secondary GPU reads depth/MVs/HUD-less as they land, not at Present)",
			settings.earlyUnpack);
		REX::INFO("[Frame Generation] iHalfResDepthMV: {} (0=full, 1=half-res depth rebuilt on the display GPU, "
				  "2=half-res depth and motion vectors)",
			settings.halfResDepthMV);
		REX::INFO("[Frame Generation] iFSRRuntime: {} (0=FidelityFX SDK 1.1.4 / FSR 3.1.4, 1=FSR SDK 2.4, newest provider offered) "
				  "iFSRSwapChainProvider: {} iFSRFrameGenProvider: {} (0=newest offered, 1=newest 3.x) bFSRReduceCpuSpin: {}",
			settings.fsrRuntime, settings.fsrSwapChainProvider, settings.fsrFrameGenProvider, settings.fsrReduceCpuSpin);
		REX::INFO("[Frame Generation] bRenderGPUPresent: {} (borderless windowed: 16x16 hidden D3D11 Present on the render GPU every frame for driver frame boundaries)",
			settings.renderGPUPresent);
		REX::INFO("[Frame Generation] bExtraFrameInFlight: {} (second-GPU mode: 3 frames in flight instead of 2, +1 frame latency)",
			settings.extraFrameInFlight);
		REX::INFO("[Frame Generation] bDirectGPUCopy: {} (second-GPU mode, experimental: the render GPU writes straight into "
				  "the display GPU's VRAM instead of through system memory)",
			settings.directGpuCopy);
		REX::INFO("[Frame Generation] iDirectGPUCopyRoute: {} (0=D3D12 GPU upload heaps when the display GPU offers them, "
				  "else Vulkan; 1=Vulkan)",
			settings.directGpuCopyRoute);
		REX::INFO("[Frame Generation] bSendUITilesOnly: {} iUITileBudgetPercent: {}% (second-GPU FSR 4.1 mode: send only "
				  "dirty 32x32 UI tiles instead of the full 4K final frame)",
			settings.sendUITilesOnly, settings.uiTileBudgetPercent);
		REX::INFO("[PostProcess] enabled={} | SlowSharp: enable={} intensity={:.2f} threshold={:.2f} radius={} | "
				  "FineSharp: enable={} strength={:.2f} depthMask={} localContrast={} lumaOnly={} | "
				  "vibrance={:.2f} saturation={:.2f}",
			pp.enabled, pp.slowSharpEnable, pp.slowSharpIntensity, pp.slowSharpThreshold, pp.slowSharpRadius,
			pp.fineSharpEnable, pp.fineSharpStrength, pp.fineSharpDepthMask, pp.fineSharpLocalContrast, pp.fineSharpLumaOnly,
			pp.vibrance, pp.saturation);
		loggedOnce = true;
	}
}

void Upscaling::ReloadSettingsIfNeeded()
{
	// File-change polling runs off the game thread (SystemCheck's background thread) and MCM triggers a
	// reload on PauseMenu close: avoid opening and parsing two INI files on the game thread every 60 frames.
	if (!settingsReloadRequested.exchange(false, std::memory_order_relaxed))
		return;
	LoadSettings();
}

void Upscaling::PostPostLoad()
{
	highFPSPhysicsFixLoaded = GetModuleHandleA("Data\\F4SE\\Plugins\\HighFPSPhysicsFix.dll") != nullptr;

	if (highFPSPhysicsFixLoaded)
		REX::INFO("[Frame Generation] HighFPSPhysicsFix.dll is loaded");
	else
		REX::INFO("[Frame Generation] HighFPSPhysicsFix.dll is not loaded");

	// Plain single-GPU mode: these hooks only feed frame generation (UI-free capture, depth and motion-vector
	// copies) or work around the proxy (WindowSizeChanged); the game keeps its own render path.
	if (plainSingleGPU) {
		REX::INFO("[Frame Generation] plain single-GPU mode: frame-generation render hooks not installed");
		return;
	}

	InstallHooks();
}

void Upscaling::CreateFrameGenerationResources()
{
	REX::INFO("[Frame Generation] Creating resources");
	
	setupBuffers = true;

	auto rendererData = RE::BSGraphics::GetRendererData();
	auto& main = rendererData->renderTargets[(uint)RenderTarget::kMain];
	auto dx12SwapChain = DX12SwapChain::GetSingleton();

	D3D11_TEXTURE2D_DESC mainDesc{};
	reinterpret_cast<ID3D11Texture2D*>(main.texture)->GetDesc(&mainDesc);
	mainWidth = mainDesc.Width;
	mainHeight = mainDesc.Height;

	// FG-GPU1 FSR 4.1 upscaling on the second GPU: the UI-free, depth and motion-vector lanes carry
	// only the render-resolution corner of the game's full-size targets, where Upscaling.dll has the
	// scene drawn. Otherwise they are full size, as before.
	auto secondaryUpscale = SecondaryUpscale::GetSingleton();
	secondaryUpscaleLanes = dx12SwapChain->secondaryGPU && dx12SwapChain->swapChain && secondaryUpscale->Planned();
	laneWidth = secondaryUpscaleLanes ? secondaryUpscale->RenderWidth() : mainDesc.Width;
	laneHeight = secondaryUpscaleLanes ? secondaryUpscale->RenderHeight() : mainDesc.Height;

	SetupHalfResDepthMV(laneWidth, laneHeight);
	// Latched with the lanes below; a later settings reload must not change it mid-session. The
	// upscaler needs the scene, so it is always sent then.
	hudlessActive = settings.sendHudlessFrame || secondaryUpscaleLanes;
	if (secondaryUpscaleLanes && !settings.sendHudlessFrame)
		REX::INFO("[FSR4] bSendHudlessFrame = 0 (test branch): FFX gets a copy of the composed frame as its UI-free input, "
				  "so the HUD is interpolated with the scene unless its motion vectors are frozen");
	const UINT halfWidth = (laneWidth + 1) / 2;
	const UINT halfHeight = (laneHeight + 1) / 2;
	sceneLane = -1;
	depthLane = -1;
	motionLane = -1;

	// Query kFrameBuffer's actual texture format: under native HDR mods that wrap the swap chain with
	// an FP16 proxy (e.g. FO4Isotope's PresentationSwapChain), kFrameBuffer is R16G16B16A16_FLOAT while
	// swapChainDesc.Format is R10G10B10A2_UNORM. HUDLessBufferShared and sceneBlitTarget must match
	// kFrameBuffer so CopySubresourceRegion / CopyResource never silently drop due to format mismatch.
	DXGI_FORMAT frameBufferFormat = dx12SwapChain->swapChainDesc.Format;
	{
		auto& frameBuffer = rendererData->renderTargets[(uint)RenderTarget::kFrameBuffer];
		if (frameBuffer.rtView) {
			winrt::com_ptr<ID3D11Resource> fbRes;
			reinterpret_cast<ID3D11RenderTargetView*>(frameBuffer.rtView)->GetResource(fbRes.put());
			winrt::com_ptr<ID3D11Texture2D> fbTex;
			if (fbRes && SUCCEEDED(fbRes->QueryInterface(IID_PPV_ARGS(fbTex.put())))) {
				D3D11_TEXTURE2D_DESC fbDesc{};
				fbTex->GetDesc(&fbDesc);
				if (fbDesc.Format != DXGI_FORMAT_UNKNOWN)
					frameBufferFormat = fbDesc.Format;
			}
		}
	}
	if (frameBufferFormat != dx12SwapChain->swapChainDesc.Format)
		REX::INFO("[FG] kFrameBuffer is format {} while the swap chain is format {} (HDR presentation proxy detected)",
			static_cast<int>(frameBufferFormat), static_cast<int>(dx12SwapChain->swapChainDesc.Format));

	for (UINT index = 0; index < dx12SwapChain->frameSlots; index++) {
		D3D11_TEXTURE2D_DESC texDesc{};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = {};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};

		reinterpret_cast<ID3D11Texture2D*>(main.texture)->GetDesc(&texDesc);
		reinterpret_cast<ID3D11ShaderResourceView*>(main.srView)->GetDesc(&srvDesc);
		reinterpret_cast<ID3D11RenderTargetView*>(main.rtView)->GetDesc(&rtvDesc);

		texDesc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;

		uavDesc.Format = texDesc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		uavDesc.Texture2D.MipSlice = 0;

		texDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

		// Match kFrameBuffer's actual format so CopySubresourceRegion from kFrameBuffer always succeeds.
		texDesc.Format = frameBufferFormat;
		srvDesc.Format = texDesc.Format;
		rtvDesc.Format = texDesc.Format;
		uavDesc.Format = texDesc.Format;
		// FSR 4.1 on the second GPU: the render-resolution corner of the frame buffer.
		texDesc.Width = laneWidth;
		texDesc.Height = laneHeight;

		HUDLessBufferShared[index] = new Texture2D(texDesc);
		HUDLessBufferShared[index]->CreateSRV(srvDesc);
		HUDLessBufferShared[index]->CreateRTV(rtvDesc);
		HUDLessBufferShared[index]->CreateUAV(uavDesc);

		texDesc.Format = DXGI_FORMAT_R32_FLOAT;
		srvDesc.Format = texDesc.Format;
		rtvDesc.Format = texDesc.Format;
		uavDesc.Format = texDesc.Format;

		// FG-GPU1 iHalfResDepthMV: depth crosses PCIe at half resolution (modes 1 and 2).
		texDesc.Width = halfResMode ? halfWidth : laneWidth;
		texDesc.Height = halfResMode ? halfHeight : laneHeight;

		depthBufferShared[index] = new Texture2D(texDesc);
		depthBufferShared[index]->CreateSRV(srvDesc);
		depthBufferShared[index]->CreateRTV(rtvDesc);
		depthBufferShared[index]->CreateUAV(uavDesc);

		auto& motionVector = rendererData->renderTargets[(uint)RenderTarget::kMotionVectors];
		D3D11_TEXTURE2D_DESC texDescMotionVector{};
		reinterpret_cast<ID3D11Texture2D*>(motionVector.texture)->GetDesc(&texDescMotionVector);

		texDesc.Format = texDescMotionVector.Format;
		srvDesc.Format = texDesc.Format;
		rtvDesc.Format = texDesc.Format;
		uavDesc.Format = texDesc.Format;

		// Motion vectors only at half resolution in mode 2.
		texDesc.Width = halfResMode == 2 ? halfWidth : laneWidth;
		texDesc.Height = halfResMode == 2 ? halfHeight : laneHeight;

		motionVectorBufferShared[index] = new Texture2D(texDesc);
		motionVectorBufferShared[index]->CreateSRV(srvDesc);
		motionVectorBufferShared[index]->CreateRTV(rtvDesc);
		motionVectorBufferShared[index]->CreateUAV(uavDesc);

		// UIColorAndAlpha buffer — DLSS-G only (skip 4K allocation + per-frame clear in FSR3/XeSS modes)
		if (activeFrameGenType == FrameGenType::kDLSSG) {
			texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			srvDesc.Format = texDesc.Format;
			rtvDesc.Format = texDesc.Format;
			uavDesc.Format = texDesc.Format;
			texDesc.Width = mainDesc.Width;
			texDesc.Height = mainDesc.Height;

			UIColorAlphaShared[index] = new Texture2D(texDesc);
			UIColorAlphaShared[index]->CreateSRV(srvDesc);
			UIColorAlphaShared[index]->CreateRTV(rtvDesc);
			UIColorAlphaShared[index]->CreateUAV(uavDesc);
		}

		{
			IDXGIResource1* dxgiResource = nullptr;
			DX::ThrowIfFailed(HUDLessBufferShared[index]->resource->QueryInterface(IID_PPV_ARGS(&dxgiResource)));

			if (dx12SwapChain->swapChain) {
				HANDLE sharedHandle = nullptr;
				DX::ThrowIfFailed(dxgiResource->CreateSharedHandle(
					nullptr,
					DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
					nullptr,
					&sharedHandle));

				DX::ThrowIfFailed(dx12SwapChain->GetInteropDevice()->OpenSharedHandle(
					sharedHandle,
					IID_PPV_ARGS(&HUDLessBufferShared12[index])));

				CloseHandle(sharedHandle);
			}
		}

		{
			IDXGIResource1* dxgiResource = nullptr;
			DX::ThrowIfFailed(depthBufferShared[index]->resource->QueryInterface(IID_PPV_ARGS(&dxgiResource)));

			if (dx12SwapChain->swapChain) {
				HANDLE sharedHandle = nullptr;
				DX::ThrowIfFailed(dxgiResource->CreateSharedHandle(
					nullptr,
					DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
					nullptr,
					&sharedHandle));

				DX::ThrowIfFailed(dx12SwapChain->GetInteropDevice()->OpenSharedHandle(
					sharedHandle,
					IID_PPV_ARGS(&depthBufferShared12[index])));

				CloseHandle(sharedHandle);
			}
		}

		{
			IDXGIResource1* dxgiResource = nullptr;
			DX::ThrowIfFailed(motionVectorBufferShared[index]->resource->QueryInterface(IID_PPV_ARGS(&dxgiResource)));

			if (dx12SwapChain->swapChain) {
				HANDLE sharedHandle = nullptr;
				DX::ThrowIfFailed(dxgiResource->CreateSharedHandle(
					nullptr,
					DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
					nullptr,
					&sharedHandle));

				DX::ThrowIfFailed(dx12SwapChain->GetInteropDevice()->OpenSharedHandle(
					sharedHandle,
					IID_PPV_ARGS(&motionVectorBufferShared12[index])));

				CloseHandle(sharedHandle);
			}
		}

		if (UIColorAlphaShared[index]) {
			IDXGIResource1* dxgiResource = nullptr;
			DX::ThrowIfFailed(UIColorAlphaShared[index]->resource->QueryInterface(IID_PPV_ARGS(&dxgiResource)));

			if (dx12SwapChain->swapChain) {
				HANDLE sharedHandle = nullptr;
				DX::ThrowIfFailed(dxgiResource->CreateSharedHandle(
					nullptr,
					DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
					nullptr,
					&sharedHandle));

				DX::ThrowIfFailed(dx12SwapChain->GetInteropDevice()->OpenSharedHandle(
					sharedHandle,
					IID_PPV_ARGS(&UIColorAlphaShared12[index])));

				CloseHandle(sharedHandle);
			}
			dxgiResource->Release();
		}
	}

	// Secondary-GPU mode: the resources above were opened on the render GPU. Register them
	// with the bridge and hand the frame-generation backends the copies on the secondary GPU
	// instead (FidelityFX::Present reads the *Shared12 arrays). UIColorAlpha is DLSS-G only.
	if (dx12SwapChain->secondaryGPU && dx12SwapChain->swapChain) {
		auto bridge = CrossAdapterBridge::GetSingleton();
		const UINT slots = bridge->SlotCount();
		// FSR 4.1 on the second GPU: each frame sends only the corner it was rendered in (LatchLaneExtent).
		const bool variableExtent = secondaryUpscaleLanes;
		const auto transport = [bridge, slots, variableExtent](const char* a_name,
								   winrt::com_ptr<ID3D12Resource> (&a_resources)[kMaxFrameSlots], CrossAdapterBridge::LaneTiming a_timing) {
			std::array<ID3D12Resource*, CrossAdapterBridge::kSlots> sources{};
			for (UINT slot = 0; slot < slots; ++slot)
				sources[slot] = a_resources[slot].get();
			const int lane = bridge->AddLane(a_name, sources, true, a_timing, variableExtent);
			if (lane < 0) {
				REX::CRITICAL("[FG-GPU1] cannot transport '{}'; frame generation will read stale data", a_name);
				return lane;
			}
			for (UINT slot = 0; slot < slots; ++slot)
				a_resources[slot].copy_from(bridge->Mirror(lane, slot));
			return lane;
		};
		// Registered in the order the data becomes final: the display GPU starts reading the
		// early lanes while the 3090 is still finishing the frame. Keeping depth and motion vectors
		// on kWorld (PostAlpha) starts their PCIe copy ~1–2 ms ahead of PostDisplay's scene lane so
		// the display GPU unpacks them before FSR 4.1 waits on the scene (plans/EARLY-TRANSFER-TIMING.md).
		depthLane = transport(halfResMode ? "depth (half res)" : secondaryUpscaleLanes ? "depth (render res)" : "depth",
			depthBufferShared12, CrossAdapterBridge::LaneTiming::kWorld);
		if (halfResMode == 1 && depthLane >= 0) {
			// FSR3 reads the full-resolution depth rebuilt from the half-resolution mirror.
			bridge->SetDepthUpsampleLane(depthLane);
			bool rebuilt = true;
			for (UINT slot = 0; slot < slots; ++slot)
				rebuilt = rebuilt && bridge->UpsampledDepth(slot);
			if (rebuilt) {
				for (UINT slot = 0; slot < slots; ++slot)
					depthBufferShared12[slot].copy_from(bridge->UpsampledDepth(slot));
			} else {
				REX::CRITICAL("[FG-GPU1] depth rebuild unavailable; FSR3 gets half-resolution depth at full render size. Set iHalfResDepthMV=0 or 2");
			}
		}
		motionLane = transport(halfResMode == 2 ? "motion vectors (half res)" :
							   secondaryUpscaleLanes  ? "motion vectors (render res)" :
														"motion vectors",
			motionVectorBufferShared12, CrossAdapterBridge::LaneTiming::kWorld);
		if (hudlessActive)
			sceneLane = transport(secondaryUpscaleLanes ? "scene (render res, UI-free)" : "HUD-less colour",
				HUDLessBufferShared12, CrossAdapterBridge::LaneTiming::kHudless);
	}

	// FSR 4.1 on the second GPU reads these three lanes' mirrors; the render GPU fills its frame
	// buffer from the scene. Without either, frames are shown at the render resolution.
	if (secondaryUpscaleLanes) {
		const bool bound = sceneLane >= 0 && depthLane >= 0 && motionLane >= 0 &&
		                   secondaryUpscale->BindLanes(sceneLane, depthLane, motionLane);
		if (!bound)
			secondaryUpscale->Fail("the scene, depth and motion-vector lanes could not be set up");
		else if (!CreateSceneBlit(frameBufferFormat))
			secondaryUpscale->Fail("SecondaryUpscaleCS.hlsl (Blit) did not compile on the render GPU");
		else if (settings.sendUITilesOnly)
			CreateUITilePackResources(frameBufferFormat);
	}
	if (dx12SwapChain->secondaryGPU && dx12SwapChain->swapChain && !hudlessActive) {
		// FSR3 treats an empty HUDLessColor as "use the back buffer", so the UI is
		// interpolated with the scene and smears a little. Saves one full frame across PCIe.
		for (auto& resource : HUDLessBufferShared12)
			resource = nullptr;
		REX::INFO("[FG-GPU1] bSendHudlessFrame=0: the extra UI-free frame is not sent (HUD will smear, ~25% less PCIe)");
	}

	copyDepthToSharedBufferCS = (ID3D11ComputeShader*)CompileShader(MGPU_SHADER(L"CopyDepthToSharedBufferCS.hlsl"), "cs_5_0");
	generateSharedBuffersCS = (ID3D11ComputeShader*)CompileShader(MGPU_SHADER(L"GenerateSharedBuffersCS.hlsl"), "cs_5_0");
	if (activeFrameGenType == FrameGenType::kDLSSG)
		generateUIBufferCS = (ID3D11ComputeShader*)CompileShader(MGPU_SHADER(L"GenerateUIBufferCS.hlsl"), "cs_5_0");

	REX::INFO("[FG] Frame generation resources created (HUDLess + Depth + MVec{})",
		activeFrameGenType == FrameGenType::kDLSSG ? " + UIColorAlpha" : "");
}

void Upscaling::LatchLaneExtent()
{
	if (extentLatched)
		return;
	extentLatched = true;
	extentWidth = laneWidth;
	extentHeight = laneHeight;
	if (!secondaryUpscaleLanes)
		return;

	// The size the upscaler reported for this frame at its start (UpdateUpscaling, before any hook). A native
	// frame (menus, loading) keeps the last upscaled size: its lanes are not read, so the smaller the better.
	const auto& frame = externalFrame;
	if (frame.valid && frame.active && frame.width && frame.height && frame.width <= laneWidth &&
		frame.height <= laneHeight) {
		if (lastExtentWidth && (frame.width != lastExtentWidth || frame.height != lastExtentHeight))
			REX::INFO("[FSR4] render size {}x{} -> {}x{} (quality mode changed in game); the lanes carry that corner of "
					  "their {}x{}",
				lastExtentWidth, lastExtentHeight, frame.width, frame.height, laneWidth, laneHeight);
		lastExtentWidth = frame.width;
		lastExtentHeight = frame.height;
	}
	if (lastExtentWidth && lastExtentHeight) {
		extentWidth = lastExtentWidth;
		extentHeight = lastExtentHeight;
	}
}

void Upscaling::SetupHalfResDepthMV(UINT a_width, UINT a_height)
{
	auto dx12SwapChain = DX12SwapChain::GetSingleton();
	auto bridge = CrossAdapterBridge::GetSingleton();

	// Only worth it when depth and motion vectors cross PCIe. Read once: the shared buffers and
	// lanes are sized for it, so a later settings reload cannot change it.
	halfResMode = (dx12SwapChain->secondaryGPU && dx12SwapChain->swapChain && bridge->IsActive()) ?
	                  settings.halfResDepthMV :
	                  0;
	// FSR 4.1 on the second GPU reconstructs from full-resolution depth and motion vectors; at the
	// render resolution they are small anyway (1440p: 29.5 MB for both).
	if (halfResMode && secondaryUpscaleLanes) {
		REX::INFO("[FSR4] iHalfResDepthMV = {} is ignored: the upscaler needs depth and motion vectors at the render "
				  "resolution ({}x{})",
			halfResMode, a_width, a_height);
		halfResMode = 0;
	}
	if (!halfResMode)
		return;

	const char* halfMotion = halfResMode == 2 ? "1" : "0";
	const D3D_SHADER_MACRO postAlpha[] = { { "ALPHA_MASK", "1" }, { "HALF_MV", halfMotion }, { nullptr, nullptr } };
	const D3D_SHADER_MACRO copyOnly[] = { { "ALPHA_MASK", "0" }, { "HALF_MV", halfMotion }, { nullptr, nullptr } };
	constexpr auto kShader = MGPU_SHADER(L"HalfResDepthMVCS.hlsl");
	halfResPostAlphaCS = (ID3D11ComputeShader*)CompileShader(kShader, "cs_5_0", "main", postAlpha);
	halfResCopyCS = (ID3D11ComputeShader*)CompileShader(kShader, "cs_5_0", "main", copyOnly);

	bool ready = halfResPostAlphaCS && halfResCopyCS;
	if (!ready)
		REX::ERROR("[FG-GPU1] HalfResDepthMVCS.hlsl did not compile; sending depth and motion vectors at full resolution");
	if (ready && halfResMode == 1)
		ready = bridge->CreateDepthUpsampler(a_width, a_height, MGPU_SHADER(L"DepthFromHalfResCS.hlsl"));

	if (!ready) {
		if (halfResPostAlphaCS)
			halfResPostAlphaCS->Release();
		if (halfResCopyCS)
			halfResCopyCS->Release();
		halfResPostAlphaCS = nullptr;
		halfResCopyCS = nullptr;
		halfResMode = 0;
		return;
	}

	REX::INFO("[FG-GPU1] iHalfResDepthMV={}: depth{} cross at {}x{}{}", halfResMode,
		halfResMode == 2 ? " and motion vectors" : "", (a_width + 1) / 2, (a_height + 1) / 2,
		halfResMode == 1 ? "; depth is rebuilt at full resolution on the display GPU" :
	                       "; FSR3 works at half resolution");
}

void Upscaling::PreAlpha()
{
	// Its copy only feeds PostAlpha, which does nothing without the proxy (a full-size RGBA16F copy per frame
	// for nothing otherwise).
	if (!d3d12Interop)
		return;

	auto rendererData = RE::BSGraphics::GetRendererData();
	auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);

	// FSR's camera FOV: by now the frame's camera list holds the world camera (FidelityFX::
	// SampleWorldCameraFov), in time for this frame's FSR 4.1 dispatch and frame generation.
	auto dx12SwapChain = DX12SwapChain::GetSingleton();
	if (dx12SwapChain->swapChainDesc.Height)
		FidelityFX::SampleWorldCameraFov(static_cast<float>(dx12SwapChain->swapChainDesc.Width) /
		                                     static_cast<float>(dx12SwapChain->swapChainDesc.Height),
			"the world pass (before alpha)");
	
	auto& colorMain = rendererData->renderTargets[(uint)RenderTarget::kMain];
	auto& colorPostAlpha = rendererData->renderTargets[(uint)RenderTarget::kMainTemp];

	// When FSR 4.1 on the second GPU is active for this frame, PostAlpha's shader only reads the top-left
	// extentWidth x extentHeight corner of colorMain: copy just that corner instead of the full 4K RGBA16F texture.
	if (setupBuffers && secondaryUpscaleLanes && externalFrame.valid && externalFrame.active) {
		LatchLaneExtent();
		if (extentWidth && extentHeight && (extentWidth < mainWidth || extentHeight < mainHeight) &&
			extentWidth <= mainWidth && extentHeight <= mainHeight) {
			const D3D11_BOX box{ 0, 0, 0, extentWidth, extentHeight, 1 };
			context->CopySubresourceRegion(reinterpret_cast<ID3D11Texture2D*>(colorMain.texture), 0, 0, 0, 0,
				reinterpret_cast<ID3D11Texture2D*>(colorPostAlpha.texture), 0, &box);
			return;
		}
	}
	context->CopyResource(reinterpret_cast<ID3D11Texture2D*>(colorMain.texture), reinterpret_cast<ID3D11Texture2D*>(colorPostAlpha.texture));
}

void Upscaling::PostAlpha()
{
	if (!d3d12Interop)
		return;

	if (!setupBuffers)
		CreateFrameGenerationResources();

	auto rendererData = RE::BSGraphics::GetRendererData();

	auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);
	auto dx12SwapChain = DX12SwapChain::GetSingleton();
	LatchLaneExtent();

	context->OMSetRenderTargets(0, nullptr, nullptr);

	{
		auto& colorPreAlpha = rendererData->renderTargets[(uint)RenderTarget::kMain];
		auto& colorPostAlpha = rendererData->renderTargets[(uint)RenderTarget::kMainTemp];

		auto& motionVector = rendererData->renderTargets[(uint)RenderTarget::kMotionVectors];
		auto& depth = rendererData->depthStencilTargets[(uint)DepthStencilTarget::kMain];

		{
			// iHalfResDepthMV: one thread per 2x2 block, same inputs and outputs. FSR 4.1 on the
			// second GPU: only the render-resolution corner the scene was drawn in.
			const UINT width = secondaryUpscaleLanes ? extentWidth : dx12SwapChain->swapChainDesc.Width;
			const UINT height = secondaryUpscaleLanes ? extentHeight : dx12SwapChain->swapChainDesc.Height;
			const UINT threadsX = halfResMode ? (width + 1) / 2 : width;
			const UINT threadsY = halfResMode ? (height + 1) / 2 : height;
			uint32_t dispatchX = (threadsX + 7) / 8;
			uint32_t dispatchY = (threadsY + 7) / 8;

			ID3D11ShaderResourceView* views[4] = {
				reinterpret_cast<ID3D11ShaderResourceView*>(colorPreAlpha.srView),
				reinterpret_cast<ID3D11ShaderResourceView*>(colorPostAlpha.srView),
				reinterpret_cast<ID3D11ShaderResourceView*>(motionVector.srView),
				reinterpret_cast<ID3D11ShaderResourceView*>(depth.srViewDepth)
			};

			context->CSSetShaderResources(0, ARRAYSIZE(views), views);

			ID3D11UnorderedAccessView* uavs[2] = { motionVectorBufferShared[dx12SwapChain->frameIndex]->uav.get(), depthBufferShared[dx12SwapChain->frameIndex]->uav.get()};
			context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

			context->CSSetShader(halfResMode ? halfResPostAlphaCS : generateSharedBuffersCS, nullptr, 0);

			context->Dispatch(dispatchX, dispatchY, 1);
		}

		ID3D11ShaderResourceView* views[4] = { nullptr, nullptr, nullptr, nullptr };
		context->CSSetShaderResources(0, ARRAYSIZE(views), views);

		ID3D11UnorderedAccessView* uavs[2] = { nullptr, nullptr };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		ID3D11ComputeShader* shader = nullptr;
		context->CSSetShader(shader, nullptr, 0);
	}

	// Test: the HUD bars' motion vectors are zeroed before the lane crosses (see
	// ZeroHudMotionVectors); this is the last write to the motion-vector lane each frame.
	ZeroHudMotionVectors(context);

	// Depth and motion vectors are final now: start their PCIe copy instead of waiting for Present.
	dx12SwapChain->TransferEarlyLanes(CrossAdapterBridge::LaneTiming::kWorld);
}

void Upscaling::ZeroHudMotionVectors(ID3D11DeviceContext* a_context)
{
	// Only needed when bSendHudlessFrame = 0 (HUD interpolated with the scene); when a UI-free
	// HUD-less frame is sent, zeroing fixed HUD rects would only degrade background motion vectors.
	if (!settings.freezeHudMotionVectors || (hudlessActive && settings.sendHudlessFrame))
		return;

	auto dx12SwapChain = DX12SwapChain::GetSingleton();
	auto& shared = motionVectorBufferShared[dx12SwapChain->frameIndex];
	if (!a_context || !shared || !shared->resource)
		return;

	const auto& sc = dx12SwapChain->swapChainDesc;
	if (!mvFreezeDescCached) {
		D3D11_TEXTURE2D_DESC mvDesc{};
		shared->resource->GetDesc(&mvDesc);
		mvFreezeFormat = mvDesc.Format;
		mvFreezeTexWidth = mvDesc.Width;
		mvFreezeTexHeight = mvDesc.Height;
		mvFreezeDescCached = true;
	}
	if (!sc.Width || !sc.Height || !mvFreezeTexWidth || !mvFreezeTexHeight)
		return;

	if (mvFreezeFormat != DXGI_FORMAT_R16G16_FLOAT) {
		if (!mvFreezeLogged) {
			mvFreezeLogged = true;
			REX::WARN("[FG-GPU1] HUD motion-vector freeze: the motion-vector lane is format {}, not R16G16_FLOAT; nothing is zeroed",
				static_cast<int>(mvFreezeFormat));
		}
		return;
	}

	if (!mvFreezeZeroTexture) {
		ID3D11Device* device = nullptr;
		shared->resource->GetDevice(&device);
		if (!device)
			return;

		D3D11_TEXTURE2D_DESC zeroDesc{};
		zeroDesc.Width = kHudFreezeZeroWidth;
		zeroDesc.Height = kHudFreezeZeroHeight;
		zeroDesc.MipLevels = 1;
		zeroDesc.ArraySize = 1;
		zeroDesc.Format = mvFreezeFormat;
		zeroDesc.SampleDesc.Count = 1;
		zeroDesc.Usage = D3D11_USAGE_DEFAULT;

		const HRESULT hr = device->CreateTexture2D(&zeroDesc, nullptr, mvFreezeZeroTexture.put());
		device->Release();
		if (FAILED(hr)) {
			REX::WARN("[FG-GPU1] HUD motion-vector freeze: the zero texture could not be created (hr={:#010x})",
				static_cast<std::uint32_t>(hr));
			return;
		}

		// Once, never again: R16G16_FLOAT is 4 bytes a texel.
		const UINT rowPitch = kHudFreezeZeroWidth * 4;
		std::vector<std::uint8_t> zeros(static_cast<size_t>(rowPitch) * kHudFreezeZeroHeight, 0);
		a_context->UpdateSubresource(mvFreezeZeroTexture.get(), 0, nullptr, zeros.data(), rowPitch,
			rowPitch * kHudFreezeZeroHeight);
	}

	// The lane holds the render-resolution image, so a display pixel maps by the lane's own scale
	// (4K -> 2560x1440 is 2/3, which turns 63,2051 602x17 into 42,1367 402x12). FSR 4.1 on the second GPU:
	// by the corner this frame fills, which follows the quality mode.
	LatchLaneExtent();
	const UINT imageWidth = secondaryUpscaleLanes ? extentWidth : mvFreezeTexWidth;
	const UINT imageHeight = secondaryUpscaleLanes ? extentHeight : mvFreezeTexHeight;

	if (imageWidth != mvFreezeCachedImageW || imageHeight != mvFreezeCachedImageH ||
		sc.Width != mvFreezeCachedScreenW || sc.Height != mvFreezeCachedScreenH) {
		mvFreezeCachedImageW = imageWidth;
		mvFreezeCachedImageH = imageHeight;
		mvFreezeCachedScreenW = sc.Width;
		mvFreezeCachedScreenH = sc.Height;

		const float sx = static_cast<float>(imageWidth) / static_cast<float>(sc.Width);
		const float sy = static_cast<float>(imageHeight) / static_cast<float>(sc.Height);
		static_assert(ARRAYSIZE(kHudFreezeRects) == ARRAYSIZE(mvFreezeCopies));
		for (size_t i = 0; i < ARRAYSIZE(kHudFreezeRects); ++i) {
			mvFreezeCopies[i].valid = false;
			const auto& r = kHudFreezeRects[i];

			// Outward rounding so the whole rectangle is covered, then the margin for the AA edge.
			int x0 = static_cast<int>(std::floor(r.x * sx)) - kHudFreezeMargin;
			int y0 = static_cast<int>(std::floor(r.y * sy)) - kHudFreezeMargin;
			int x1 = static_cast<int>(std::ceil((r.x + r.w) * sx)) + kHudFreezeMargin;
			int y1 = static_cast<int>(std::ceil((r.y + r.h) * sy)) + kHudFreezeMargin;

			x0 = (std::max)(0, x0);
			y0 = (std::max)(0, y0);
			x1 = (std::min)(x1, static_cast<int>(imageWidth));
			y1 = (std::min)(y1, static_cast<int>(imageHeight));

			const UINT w = x1 > x0 ? static_cast<UINT>(x1 - x0) : 0;
			const UINT h = y1 > y0 ? static_cast<UINT>(y1 - y0) : 0;
			if (!w || !h)
				continue;
			if (w > kHudFreezeZeroWidth || h > kHudFreezeZeroHeight) {
				REX::WARN("[FG-GPU1] HUD motion-vector freeze: rect {} is {}x{} lane texels, larger than the zero texture; skipped", i, w, h);
				continue;
			}

			mvFreezeCopies[i].dstX = static_cast<UINT>(x0);
			mvFreezeCopies[i].dstY = static_cast<UINT>(y0);
			mvFreezeCopies[i].srcBox = D3D11_BOX{ 0, 0, 0, w, h, 1 };
			mvFreezeCopies[i].valid = true;

			if (!mvFreezeLogged)
				REX::INFO("[FG-GPU1] HUD motion-vector freeze: rect {} display ({}, {}) {}x{} -> lane ({}, {}) {}x{} of {}x{}",
					i, r.x, r.y, r.w, r.h, x0, y0, w, h, imageWidth, imageHeight);
		}
		mvFreezeLogged = true;
	}

	for (const auto& copy : mvFreezeCopies) {
		if (!copy.valid)
			continue;
		a_context->CopySubresourceRegion(shared->resource.get(), 0, copy.dstX, copy.dstY, 0,
			mvFreezeZeroTexture.get(), 0, &copy.srcBox);
	}
}

void Upscaling::CopyBuffersToSharedResources()
{
	if (!d3d12Interop)
		return;

	if (!setupBuffers)
		CreateFrameGenerationResources();

	auto rendererData = RE::BSGraphics::GetRendererData();

	auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);
	auto dx12SwapChain = DX12SwapChain::GetSingleton();
	LatchLaneExtent();

	// FSR's camera FOV (when the hook above did not run this frame).
	if (dx12SwapChain->swapChainDesc.Height)
		FidelityFX::SampleWorldCameraFov(static_cast<float>(dx12SwapChain->swapChainDesc.Width) /
		                                     static_cast<float>(dx12SwapChain->swapChainDesc.Height),
			"the world pass (forward)");

	context->OMSetRenderTargets(0, nullptr, nullptr);

	auto& motionVector = rendererData->renderTargets[(uint)RenderTarget::kMotionVectors];

	if (halfResMode) {
		// iHalfResDepthMV: the shared buffers are smaller than the game's, so one pass shrinks
		// depth (and, in mode 2, motion vectors) instead of the copies below.
		auto& depth = rendererData->depthStencilTargets[(uint)DepthStencilTarget::kMain];
		const UINT threadsX = (dx12SwapChain->swapChainDesc.Width + 1) / 2;
		const UINT threadsY = (dx12SwapChain->swapChainDesc.Height + 1) / 2;

		ID3D11ShaderResourceView* views[4] = { nullptr, nullptr,
			reinterpret_cast<ID3D11ShaderResourceView*>(motionVector.srView),
			reinterpret_cast<ID3D11ShaderResourceView*>(depth.srViewDepth) };
		context->CSSetShaderResources(0, ARRAYSIZE(views), views);
		ID3D11UnorderedAccessView* uavs[2] = { motionVectorBufferShared[dx12SwapChain->frameIndex]->uav.get(),
			depthBufferShared[dx12SwapChain->frameIndex]->uav.get() };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);
		context->CSSetShader(halfResCopyCS, nullptr, 0);
		context->Dispatch((threadsX + 7) / 8, (threadsY + 7) / 8, 1);

		ID3D11ShaderResourceView* nullViews[4] = { nullptr, nullptr, nullptr, nullptr };
		context->CSSetShaderResources(0, ARRAYSIZE(nullViews), nullViews);
		ID3D11UnorderedAccessView* nullUavs[2] = { nullptr, nullptr };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(nullUavs), nullUavs, nullptr);
		context->CSSetShader(nullptr, nullptr, 0);

		// Test: zero the HUD bars' motion vectors in the shared lane.
		ZeroHudMotionVectors(context);
		return;
	}

	if (secondaryUpscaleLanes) {
		// FSR 4.1 on the second GPU: the render-resolution corner only.
		const D3D11_BOX box{ 0, 0, 0, extentWidth, extentHeight, 1 };
		context->CopySubresourceRegion(motionVectorBufferShared[dx12SwapChain->frameIndex]->resource.get(), 0, 0, 0, 0,
			reinterpret_cast<ID3D11Texture2D*>(motionVector.texture), 0, &box);
	} else {
		context->CopyResource(motionVectorBufferShared[dx12SwapChain->frameIndex]->resource.get(), reinterpret_cast<ID3D11Texture2D*>(motionVector.texture));
	}

	// Test: zero the HUD bars' motion vectors in the shared lane (the path for frames whose
	// post-alpha copy does not run).
	ZeroHudMotionVectors(context);

	{
		auto& depth = rendererData->depthStencilTargets[(uint)DepthStencilTarget::kMain];

		{
			const UINT width = secondaryUpscaleLanes ? extentWidth : dx12SwapChain->swapChainDesc.Width;
			const UINT height = secondaryUpscaleLanes ? extentHeight : dx12SwapChain->swapChainDesc.Height;
			uint32_t dispatchX = (uint32_t)std::ceil(float(width) / 8.0f);
			uint32_t dispatchY = (uint32_t)std::ceil(float(height) / 8.0f);


			ID3D11ShaderResourceView* views[1] = { reinterpret_cast<ID3D11ShaderResourceView*>(depth.srViewDepth) };
			context->CSSetShaderResources(0, ARRAYSIZE(views), views);

			ID3D11UnorderedAccessView* uavs[1] = { depthBufferShared[dx12SwapChain->frameIndex]->uav.get() };
			context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

			context->CSSetShader(copyDepthToSharedBufferCS, nullptr, 0);

			context->Dispatch(dispatchX, dispatchY, 1);
		}

		ID3D11ShaderResourceView* views[1] = { nullptr };
		context->CSSetShaderResources(0, ARRAYSIZE(views), views);

		ID3D11UnorderedAccessView* uavs[1] = { nullptr };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		ID3D11ComputeShader* shader = nullptr;
		context->CSSetShader(shader, nullptr, 0);
	}	
}

void Upscaling::TimerSleepQPC(int64_t targetQPC)
{
	LARGE_INTEGER currentQPC;
	do {
		QueryPerformanceCounter(&currentQPC);
	} while (currentQPC.QuadPart < targetQPC);
}

void Upscaling::FrameLimiter(bool a_useFrameGeneration)
{
	static LARGE_INTEGER lastFrame = {};

	if (d3d12Interop && settings.frameLimitMode) {

		// Stick within VRR bounds
		double bestRefreshRate = refreshRate - (refreshRate * refreshRate) / 3600.0;

		LARGE_INTEGER qpf;
		QueryPerformanceFrequency(&qpf);

		int64_t targetFrameTicks = int64_t(double(qpf.QuadPart) / (bestRefreshRate * (a_useFrameGeneration ? 0.5 : 1.0)));

		LARGE_INTEGER timeNow;
		QueryPerformanceCounter(&timeNow);
		int64_t delta = timeNow.QuadPart - lastFrame.QuadPart;
		if (delta < targetFrameTicks) {
			TimerSleepQPC(lastFrame.QuadPart + targetFrameTicks);
		}
	}

	QueryPerformanceCounter(&lastFrame);
}

void Upscaling::GameFrameLimiter()
{
	double bestRefreshRate = 60.0f;

	LARGE_INTEGER qpf;
	QueryPerformanceFrequency(&qpf);

	int64_t targetFrameTicks = int64_t(double(qpf.QuadPart) / bestRefreshRate);

	static LARGE_INTEGER lastFrame = {};
	LARGE_INTEGER timeNow;
	QueryPerformanceCounter(&timeNow);
	int64_t delta = timeNow.QuadPart - lastFrame.QuadPart;
	if (delta < targetFrameTicks) {
		TimerSleepQPC(lastFrame.QuadPart + targetFrameTicks);
	}
	QueryPerformanceCounter(&lastFrame);	
}

/*
* Copyright (c) 2022-2023 NVIDIA CORPORATION. All rights reserved
*
* Permission is hereby granted, free of charge, to any person obtaining a copy
* of this software and associated documentation files (the "Software"), to deal
* in the Software without restriction, including without limitation the rights
* to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
* copies of the Software, and to permit persons to whom the Software is
* furnished to do so, subject to the following conditions:
*
* The above copyright notice and this permission notice shall be included in all
* copies or substantial portions of the Software.
*
* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
* IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
* FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
* AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
* LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
* OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
* SOFTWARE.
*/

double Upscaling::GetRefreshRate(HWND a_window)
{
	HMONITOR monitor = MonitorFromWindow(a_window, MONITOR_DEFAULTTONEAREST);
	MONITORINFOEXW info;
	info.cbSize = sizeof(info);
	if (GetMonitorInfoW(monitor, &info) != 0) {
		// using the CCD get the associated path and display configuration
		UINT32 requiredPaths, requiredModes;
		if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &requiredPaths, &requiredModes) == ERROR_SUCCESS) {
			std::vector<DISPLAYCONFIG_PATH_INFO> paths(requiredPaths);
			std::vector<DISPLAYCONFIG_MODE_INFO> modes2(requiredModes);
			if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &requiredPaths, paths.data(), &requiredModes, modes2.data(), nullptr) == ERROR_SUCCESS) {
				// iterate through all the paths until find the exact source to match
				for (auto& p : paths) {
					DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName;
					sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
					sourceName.header.size = sizeof(sourceName);
					sourceName.header.adapterId = p.sourceInfo.adapterId;
					sourceName.header.id = p.sourceInfo.id;
					if (DisplayConfigGetDeviceInfo(&sourceName.header) == ERROR_SUCCESS) {
						// find the matched device which is associated with current device
						// there may be the possibility that display may be duplicated and windows may be one of them in such scenario
						// there may be two callback because source is same target will be different
						// as window is on both the display so either selecting either one is ok
						if (wcscmp(info.szDevice, sourceName.viewGdiDeviceName) == 0) {
							// get the refresh rate
							UINT numerator = p.targetInfo.refreshRate.Numerator;
							UINT denominator = p.targetInfo.refreshRate.Denominator;
							return (double)numerator / (double)denominator;
						}
					}
				}
			}
		}
	}
	REX::ERROR("Failed to retrieve refresh rate from swap chain");
	return 60;
}

void Upscaling::PostDisplay(float a_preWidthRatio, float a_preHeightRatio)
{
	if (!d3d12Interop)
		return;

	if (!setupBuffers)
		CreateFrameGenerationResources();

	auto dx12SwapChain = DX12SwapChain::GetSingleton();
	if (dx12SwapChain->secondaryGPU && !hudlessActive)
		return;  // nothing reads the HUD-less buffer, so don't spend bandwidth on the copy

	auto rendererData = RE::BSGraphics::GetRendererData();

	auto& swapChain = rendererData->renderTargets[(uint)RenderTarget::kFrameBuffer];
	winrt::com_ptr<ID3D11Resource> swapChainResource;
	reinterpret_cast<ID3D11RenderTargetView*>(swapChain.rtView)->GetResource(swapChainResource.put());

	auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);

	if (secondaryUpscaleLanes) {
		// FSR 4.1 on the second GPU. Upscaling.dll drew this frame's scene into the frame buffer's
		// render-resolution corner and skipped its own upscale (whichever plugin's hook on this call
		// runs first). Send the corner, and fill the frame buffer from it so the UI that follows is
		// drawn at full resolution over a background the display GPU can rebuild exactly.
		auto& frame = externalFrame;
		const UINT fi = dx12SwapChain->frameIndex;
		if (frame.captured)
			return;  // once per frame: the frame buffer now holds the stretch, not the scene
		frameUpscaled[fi] = false;
		frameSceneDomain[fi] = 0;
		LatchLaneExtent();
		// Rendered for upscaling at a size the lanes hold (the extent is that size then).
		const bool canBlit = sceneBlitCS != nullptr && sceneBlitConstants != nullptr;
		const bool scaled = frame.valid && frame.active && frame.width == extentWidth && frame.height == extentHeight;
		if (scaled) {
			frame.captured = true;
			{
				using PFN_GetProxyDomain = std::uint32_t (*)() noexcept;
				static const PFN_GetProxyDomain getProxyDomain = []() -> PFN_GetProxyDomain {
					HMODULE mod = GetModuleHandleA("FO4Isotope.dll");
					return mod ? reinterpret_cast<PFN_GetProxyDomain>(GetProcAddress(mod, "FO4Isotope_GetProxyColorDomain")) : nullptr;
				}();
				if (getProxyDomain)
					frameSceneDomain[fi] = getProxyDomain();
			}
			const D3D11_BOX box{ 0, 0, 0, extentWidth, extentHeight, 1 };
			context->CopySubresourceRegion(HUDLessBufferShared[fi]->resource.get(), 0, 0, 0, 0, swapChainResource.get(), 0, &box);
			frameUpscaled[fi] = canBlit && SecondaryUpscale::GetSingleton()->Ready();

			static bool loggedOnce = false;
			if (!loggedOnce) {
				REX::INFO("[FSR4] PostDisplay: scene {}x{} captured for the display GPU, frame buffer filled for the UI (frameIdx={})",
					extentWidth, extentHeight, fi);
				loggedOnce = true;
			}

			// HUDLessBufferShared[fi] is complete now: signal the fence and queue the scene lane's
			// PCIe copy + display-GPU FSR 4.1 before running FillFrameBufferFromScene (which only
			// reads HUDLessBufferShared[fi] via SRV), so the render GPU's copy engine overlaps with
			// the 4K stretch blit and copy back to kFrameBuffer (plans/EARLY-TRANSFER-TIMING.md).
			dx12SwapChain->TransferEarlyLanes(CrossAdapterBridge::LaneTiming::kHudless);
			// With bEarlyUnpack the display GPU has the scene, depth and motion vectors queued now, so
			// FSR 4.1 starts while this GPU is still drawing the UI. Otherwise it starts at Present.
			// (In second-GPU mode the display thread queues it, right after those reads.)
			if (frameUpscaled[fi]) {
				SecondaryUpscale::GetSingleton()->BeginFrame(fi, extentWidth, extentHeight, frame.jitterX, frame.jitterY,
					frame.sharpness);
				dx12SwapChain->StartUpscale(fi);
			}

			if (canBlit)
				FillFrameBufferFromScene(context, swapChainResource.get(), extentWidth, extentHeight);
			return;
		}

		if (canBlit && a_preWidthRatio > 0.0f && a_preHeightRatio > 0.0f &&
			(a_preWidthRatio < 0.999f || a_preHeightRatio < 0.999f)) {
			// Safety net: DrawWorld::Imagespace rendered into a dynamic-resolution corner without
			// UpdateUpscaling reporting an upscaled frame (e.g. a skipped Render_PreUI frame).
			// Stretch the corner to display size for the UI, without enabling FSR 4.1 or FG
			// (depth and motion vectors were not updated this frame).
			const UINT blitW = static_cast<UINT>(static_cast<float>(dx12SwapChain->swapChainDesc.Width) * a_preWidthRatio);
			const UINT blitH = static_cast<UINT>(static_cast<float>(dx12SwapChain->swapChainDesc.Height) * a_preHeightRatio);
			if (blitW > 0 && blitH > 0 && blitW <= laneWidth && blitH <= laneHeight) {
				frame.captured = true;
				const D3D11_BOX box{ 0, 0, 0, blitW, blitH, 1 };
				context->CopySubresourceRegion(HUDLessBufferShared[fi]->resource.get(), 0, 0, 0, 0, swapChainResource.get(), 0, &box);
				FillFrameBufferFromScene(context, swapChainResource.get(), blitW, blitH);
				static bool loggedFallback = false;
				if (!loggedFallback) {
					REX::WARN("[FSR4] PostDisplay: stretched unscaled dynamic-res frame ({}x{}, ratio {:.3f}x{:.3f}) to display size",
						blitW, blitH, a_preWidthRatio, a_preHeightRatio);
					loggedFallback = true;
				}
			}
		}

		dx12SwapChain->TransferEarlyLanes(CrossAdapterBridge::LaneTiming::kHudless);
		return;
	}

	context->CopyResource(HUDLessBufferShared[dx12SwapChain->frameIndex]->resource.get(), swapChainResource.get());

	static bool loggedOnce = false;
	if (!loggedOnce) {
		REX::INFO("[FG] PostDisplay captured HUDLess (frameIdx={})", dx12SwapChain->frameIndex);
		loggedOnce = true;
	}

	// The UI-free frame is final now: start its PCIe copy instead of waiting for Present.
	dx12SwapChain->TransferEarlyLanes(CrossAdapterBridge::LaneTiming::kHudless);
}

bool Upscaling::CreateSceneBlit(DXGI_FORMAT a_format)
{
	auto dx12SwapChain = DX12SwapChain::GetSingleton();
	const DXGI_FORMAT format = a_format;
	if (format != DXGI_FORMAT_R8G8B8A8_UNORM &&
		format != DXGI_FORMAT_R10G10B10A2_UNORM &&
		format != DXGI_FORMAT_R16G16B16A16_FLOAT) {
		REX::ERROR("[FSR4] CreateSceneBlit: unsupported frame buffer format {}", static_cast<int>(format));
		return false;
	}

	// The render size comes per frame in b0 (the quality mode can change in game).
	const std::string displayW = std::to_string(dx12SwapChain->swapChainDesc.Width);
	const std::string displayH = std::to_string(dx12SwapChain->swapChainDesc.Height);
	const D3D_SHADER_MACRO defines[] = { { "DISPLAY_WIDTH", displayW.c_str() }, { "DISPLAY_HEIGHT", displayH.c_str() },
		{ nullptr, nullptr } };
	sceneBlitCS = (ID3D11ComputeShader*)CompileShader(MGPU_SHADER(L"SecondaryUpscaleCS.hlsl"),
		"cs_5_0", "Blit", defines);
	if (!sceneBlitCS)
		return false;

	{
		winrt::com_ptr<ID3D11Device> device;
		reinterpret_cast<ID3D11DeviceContext*>(RE::BSGraphics::GetRendererData()->context)->GetDevice(device.put());
		D3D11_BUFFER_DESC constantsDesc{};
		constantsDesc.ByteWidth = sizeof(SecondaryUpscale::BlitConstants);
		constantsDesc.Usage = D3D11_USAGE_DEFAULT;
		constantsDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		if (!device || FAILED(device->CreateBuffer(&constantsDesc, nullptr, sceneBlitConstants.put())))
			return false;
		sceneBlitConstantsWidth = 0;
		sceneBlitConstantsHeight = 0;
	}

	sceneBlitFormat = format;
	return true;
}

bool Upscaling::EnsureSceneBlitTarget()
{
	if (sceneBlitTarget)
		return true;
	auto dx12SwapChain = DX12SwapChain::GetSingleton();
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = dx12SwapChain->swapChainDesc.Width;
	desc.Height = dx12SwapChain->swapChainDesc.Height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = sceneBlitFormat;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	sceneBlitTarget = new Texture2D(desc);

	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = desc.Format;
	uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
	sceneBlitTarget->CreateUAV(uavDesc);
	return true;
}

void Upscaling::FillFrameBufferFromScene(ID3D11DeviceContext* a_context, ID3D11Resource* a_frameBuffer, UINT a_width, UINT a_height)
{
	auto dx12SwapChain = DX12SwapChain::GetSingleton();
	const UINT fi = dx12SwapChain->frameIndex;

	// The frame buffer is written below; unbind it the way Upscaling.dll does before its own
	// upscale writes it at this point of the frame.
	a_context->OMSetRenderTargets(0, nullptr, nullptr);

	// Prefer writing directly into kFrameBuffer's UAV (avoids allocating a 4K intermediate texture
	// and copying 33-66 MB back every frame). Under FO4Isotope, require FO4Isotope_SupportsDirectUavSceneWrite
	// so SharedUiSeed still runs (sharedUiEncoded = 1); older FO4Isotope builds fall back to
	// sceneBlitTarget + CopyResource so HUD colors stay accurate.
	static const bool directBlitAllowed = []() {
		HMODULE mod = GetModuleHandleA("FO4Isotope.dll");
		if (!mod)
			return true;
		using PFN_SupportsDirectUav = bool (*)() noexcept;
		auto fn = reinterpret_cast<PFN_SupportsDirectUav>(GetProcAddress(mod, "FO4Isotope_SupportsDirectUavSceneWrite"));
		return fn && fn();
	}();
	ID3D11UnorderedAccessView* targetUAV = nullptr;
	bool needsCopyBack = false;
	if (directBlitAllowed && !settings.measureUITiles && a_frameBuffer) {
		if (directBlitFrameBuffer != a_frameBuffer) {
			directBlitFrameBuffer = a_frameBuffer;
			directBlitUAV = nullptr;
			winrt::com_ptr<ID3D11Texture2D> fbTex;
			if (SUCCEEDED(a_frameBuffer->QueryInterface(IID_PPV_ARGS(fbTex.put()))) && fbTex) {
				D3D11_TEXTURE2D_DESC fbDesc{};
				fbTex->GetDesc(&fbDesc);
				if ((fbDesc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0 &&
					fbDesc.Width == dx12SwapChain->swapChainDesc.Width &&
					fbDesc.Height == dx12SwapChain->swapChainDesc.Height) {
					winrt::com_ptr<ID3D11Device> device;
					a_context->GetDevice(device.put());
					D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
					uavDesc.Format = fbDesc.Format;
					uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
					if (device && SUCCEEDED(device->CreateUnorderedAccessView(fbTex.get(), &uavDesc, directBlitUAV.put()))) {
						if (!directBlitLogged) {
							REX::INFO("[FSR4] Blit writes directly into kFrameBuffer UAV ({}x{}, format {}); skipped intermediate target and CopyResource",
								fbDesc.Width, fbDesc.Height, static_cast<int>(fbDesc.Format));
							directBlitLogged = true;
						}
					}
				}
			}
		}
		targetUAV = directBlitUAV.get();
	}
	if (!targetUAV) {
		if (!EnsureSceneBlitTarget())
			return;
		targetUAV = sceneBlitTarget->uav.get();
		needsCopyBack = true;
		if (!directBlitLogged && !settings.measureUITiles) {
			REX::INFO("[FSR4] Blit uses sceneBlitTarget + CopyResource ({})",
				!directBlitAllowed ? "older FO4Isotope without direct-UAV support" : "kFrameBuffer has no UAV");
			directBlitLogged = true;
		}
	}

	// This frame's corner of the scene lane, with the same constants the display GPU's Composite gets.
	if (sceneBlitConstantsWidth != a_width || sceneBlitConstantsHeight != a_height) {
		const auto constants = SecondaryUpscale::MakeBlitConstants(a_width, a_height,
			dx12SwapChain->swapChainDesc.Width, dx12SwapChain->swapChainDesc.Height);
		a_context->UpdateSubresource(sceneBlitConstants.get(), 0, nullptr, &constants, 0, 0);
		sceneBlitConstantsWidth = a_width;
		sceneBlitConstantsHeight = a_height;
	}
	ID3D11Buffer* constantBuffers[1] = { sceneBlitConstants.get() };
	a_context->CSSetConstantBuffers(0, 1, constantBuffers);

	ID3D11ShaderResourceView* views[1] = { HUDLessBufferShared[fi]->srv.get() };
	a_context->CSSetShaderResources(0, 1, views);
	ID3D11UnorderedAccessView* uavs[1] = { targetUAV };
	a_context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
	a_context->CSSetShader(sceneBlitCS, nullptr, 0);
	a_context->Dispatch((dx12SwapChain->swapChainDesc.Width + 7) / 8, (dx12SwapChain->swapChainDesc.Height + 7) / 8, 1);

	ID3D11ShaderResourceView* nullViews[1] = { nullptr };
	a_context->CSSetShaderResources(0, 1, nullViews);
	ID3D11UnorderedAccessView* nullUavs[1] = { nullptr };
	a_context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
	ID3D11Buffer* nullBuffers[1] = { nullptr };
	a_context->CSSetConstantBuffers(0, 1, nullBuffers);
	a_context->CSSetShader(nullptr, nullptr, 0);

	if (needsCopyBack)
		a_context->CopyResource(a_frameBuffer, sceneBlitTarget->resource.get());
}

bool Upscaling::CreateUITilePackResources(DXGI_FORMAT a_sceneFormat)
{
	extern bool enbLoaded;
	auto dx12SwapChain = DX12SwapChain::GetSingleton();
	auto bridge = CrossAdapterBridge::GetSingleton();
	auto secondaryUpscale = SecondaryUpscale::GetSingleton();
	if (enbLoaded || !dx12SwapChain->swapChainBufferProxy || !bridge->IsActive() || !secondaryUpscale->Ready()) {
		REX::WARN("[UI-TILES] bSendUITilesOnly = 1 requires second-GPU FSR 4.1 mode without ENB; sending full finished frames");
		return false;
	}

	const UINT dispW = dx12SwapChain->swapChainDesc.Width;
	const UINT dispH = dx12SwapChain->swapChainDesc.Height;
	const DXGI_FORMAT atlasFormat = dx12SwapChain->swapChainDesc.Format;
	if (!dispW || !dispH)
		return false;

	uiTilesX = (dispW + 31u) / 32u;
	uiTilesY = (dispH + 31u) / 32u;
	const UINT totalTiles = uiTilesX * uiTilesY;
	uiTileBudget = std::clamp((totalTiles * static_cast<UINT>(settings.uiTileBudgetPercent) + 99u) / 100u, 64u, totalTiles);
	const UINT atlasRows = (uiTileBudget + 127u) / 128u;
	const UINT atlasWidth = 4096u;
	const UINT atlasHeight = atlasRows * 32u;
	uiTilesIsotopeMapped = (a_sceneFormat == DXGI_FORMAT_R16G16B16A16_FLOAT && atlasFormat == DXGI_FORMAT_R10G10B10A2_UNORM);

	const std::string displayW = std::to_string(dispW);
	const std::string displayH = std::to_string(dispH);
	const char* quantize = atlasFormat == DXGI_FORMAT_R10G10B10A2_UNORM   ? "1023" :
	                       atlasFormat == DXGI_FORMAT_R16G16B16A16_FLOAT ? "0" :
	                                                                       "255";
	const D3D_SHADER_MACRO defines[] = { { "DISPLAY_WIDTH", displayW.c_str() }, { "DISPLAY_HEIGHT", displayH.c_str() },
		{ "BACKGROUND_QUANTIZE_INT", quantize }, { nullptr, nullptr } };
	packUITilesCS = static_cast<ID3D11ComputeShader*>(
		CompileShader(MGPU_SHADER(L"SecondaryUpscaleCS.hlsl"), "cs_5_0", "PackUITiles", defines));
	if (!packUITilesCS) {
		REX::WARN("[UI-TILES] PackUITiles shader failed to compile; sending full finished frames");
		return false;
	}

	winrt::com_ptr<ID3D11Device> device;
	reinterpret_cast<ID3D11DeviceContext*>(RE::BSGraphics::GetRendererData()->context)->GetDevice(device.put());
	if (!device)
		return false;

	D3D11_BUFFER_DESC cbDesc{};
	cbDesc.ByteWidth = sizeof(SecondaryUpscale::TilePackConstants);
	cbDesc.Usage = D3D11_USAGE_DEFAULT;
	cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	SecondaryUpscale::TilePackConstants initPack{};
	initPack.budget = uiTileBudget;
	initPack.flags = uiTilesIsotopeMapped ? 1u : 0u;
	initPack.tolerance = uiTilesIsotopeMapped                      ? (1.5f / 1023.0f) :
	                     atlasFormat == DXGI_FORMAT_R10G10B10A2_UNORM ? (0.5f / 1023.0f) :
	                     atlasFormat == DXGI_FORMAT_R16G16B16A16_FLOAT ? 1.0e-4f :
	                                                                     (0.5f / 255.0f);
	D3D11_SUBRESOURCE_DATA initData{ &initPack, 0, 0 };
	if (FAILED(device->CreateBuffer(&cbDesc, &initData, uiTilePackConstants.put())))
		return false;

	cbDesc.ByteWidth = sizeof(IsotopePresentationMapping);
	if (FAILED(device->CreateBuffer(&cbDesc, nullptr, uiTileIsotopeConstants.put())))
		return false;

	D3D11_BUFFER_DESC counterDesc{};
	counterDesc.ByteWidth = 16;
	counterDesc.Usage = D3D11_USAGE_DEFAULT;
	counterDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	counterDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
	if (FAILED(device->CreateBuffer(&counterDesc, nullptr, uiTileCounter.put())))
		return false;

	D3D11_UNORDERED_ACCESS_VIEW_DESC counterUavDesc{};
	counterUavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
	counterUavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	counterUavDesc.Buffer.NumElements = 4;
	counterUavDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
	if (FAILED(device->CreateUnorderedAccessView(uiTileCounter.get(), &counterUavDesc, uiTileCounterUAV.put())))
		return false;

	D3D11_BUFFER_DESC stagingDesc{};
	stagingDesc.ByteWidth = 16;
	stagingDesc.Usage = D3D11_USAGE_STAGING;
	stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	for (auto& rb : uiTileReadback) {
		if (FAILED(device->CreateBuffer(&stagingDesc, nullptr, rb.put())))
			return false;
	}

	const UINT slots = dx12SwapChain->frameSlots;
	std::array<ID3D12Resource*, CrossAdapterBridge::kSlots> mapSources{};
	std::array<ID3D12Resource*, CrossAdapterBridge::kSlots> atlasSources{};

	for (UINT i = 0; i < slots; ++i) {
		D3D11_TEXTURE2D_DESC mapDesc{};
		mapDesc.Width = uiTilesX;
		mapDesc.Height = uiTilesY;
		mapDesc.MipLevels = 1;
		mapDesc.ArraySize = 1;
		mapDesc.Format = DXGI_FORMAT_R16_UINT;
		mapDesc.SampleDesc.Count = 1;
		mapDesc.Usage = D3D11_USAGE_DEFAULT;
		mapDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		mapDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
		uiTileMapShared[i] = new Texture2D(mapDesc);
		D3D11_UNORDERED_ACCESS_VIEW_DESC mapUav{};
		mapUav.Format = mapDesc.Format;
		mapUav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		uiTileMapShared[i]->CreateUAV(mapUav);

		winrt::com_ptr<IDXGIResource1> dxgiRes;
		HANDLE handle = nullptr;
		if (FAILED(uiTileMapShared[i]->resource->QueryInterface(IID_PPV_ARGS(dxgiRes.put()))) ||
			FAILED(dxgiRes->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle))) {
			REX::WARN("[UI-TILES] could not share R16_UINT tile map; sending full finished frames");
			return false;
		}
		const HRESULT hrOpen = dx12SwapChain->GetInteropDevice()->OpenSharedHandle(handle, IID_PPV_ARGS(uiTileMapShared12[i].put()));
		CloseHandle(handle);
		if (FAILED(hrOpen)) {
			REX::WARN("[UI-TILES] interop device failed to open tile map (hr={:#010x}); sending full finished frames",
				static_cast<std::uint32_t>(hrOpen));
			return false;
		}
		mapSources[i] = uiTileMapShared12[i].get();

		D3D11_TEXTURE2D_DESC atlasDesc{};
		atlasDesc.Width = atlasWidth;
		atlasDesc.Height = atlasHeight;
		atlasDesc.MipLevels = 1;
		atlasDesc.ArraySize = 1;
		atlasDesc.Format = atlasFormat;
		atlasDesc.SampleDesc.Count = 1;
		atlasDesc.Usage = D3D11_USAGE_DEFAULT;
		atlasDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		atlasDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
		uiTileAtlasShared[i] = new Texture2D(atlasDesc);
		D3D11_UNORDERED_ACCESS_VIEW_DESC atlasUav{};
		atlasUav.Format = atlasDesc.Format;
		atlasUav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		uiTileAtlasShared[i]->CreateUAV(atlasUav);

		dxgiRes = nullptr;
		handle = nullptr;
		if (FAILED(uiTileAtlasShared[i]->resource->QueryInterface(IID_PPV_ARGS(dxgiRes.put()))) ||
			FAILED(dxgiRes->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle))) {
			REX::WARN("[UI-TILES] could not share tile atlas; sending full finished frames");
			return false;
		}
		const HRESULT hrAtlas = dx12SwapChain->GetInteropDevice()->OpenSharedHandle(handle, IID_PPV_ARGS(uiTileAtlasShared12[i].put()));
		CloseHandle(handle);
		if (FAILED(hrAtlas)) {
			REX::WARN("[UI-TILES] interop device failed to open tile atlas (hr={:#010x}); sending full finished frames",
				static_cast<std::uint32_t>(hrAtlas));
			return false;
		}
		atlasSources[i] = uiTileAtlasShared12[i].get();
	}

	uiTileMapLane = bridge->AddLane("UI tile map", mapSources, true, CrossAdapterBridge::LaneTiming::kPresent, false);
	uiTileAtlasLane = bridge->AddLane("UI tile atlas", atlasSources, true, CrossAdapterBridge::LaneTiming::kPresent, false);
	if (uiTileMapLane < 0 || uiTileAtlasLane < 0 || !secondaryUpscale->BindUITileLanes(uiTileMapLane, uiTileAtlasLane)) {
		REX::WARN("[UI-TILES] could not register or bind UI tile lanes; sending full finished frames");
		return false;
	}

	QueryPerformanceCounter(&uiTileStatLastLog);
	uiTilesActive = true;
	REX::INFO("[UI-TILES] bSendUITilesOnly active: {}x{} grid ({} tiles of 32x32), budget {} tiles ({}% -> {}x{} atlas, {:.1f} MB vs {:.1f} MB full frame){}",
		uiTilesX, uiTilesY, totalTiles, uiTileBudget, settings.uiTileBudgetPercent, atlasWidth, atlasHeight,
		static_cast<double>(atlasWidth) * atlasHeight * (atlasFormat == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8.0 : 4.0) / (1024.0 * 1024.0),
		static_cast<double>(dispW) * dispH * (atlasFormat == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8.0 : 4.0) / (1024.0 * 1024.0),
		uiTilesIsotopeMapped ? ", FO4Isotope FP16->PQ" : "");
	return true;
}

void Upscaling::CollectUITileReadbacks(ID3D11DeviceContext* a_context)
{
	while (uiTileCollected < uiTileSubmitted) {
		ID3D11Buffer* rb = uiTileReadback[uiTileCollected % kUiTileReadbackRing].get();
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (a_context->Map(rb, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK)
			return;
		uint32_t counts[2]{};
		std::memcpy(counts, mapped.pData, sizeof(counts));
		a_context->Unmap(rb, 0);
		++uiTileCollected;

		const UINT dirty = counts[0];
		const UINT overflow = counts[1];
		uiTileStatDirtySum += dirty;
		uiTileStatDirtyMax = (std::max)(uiTileStatDirtyMax, dirty);
		++uiTileStatMeasured;
		if (overflow > 0)
			++uiTileStatOverflows;

		const UINT highThreshold = (uiTileBudget * 3u) / 4u;
		const UINT lowThreshold = uiTileBudget / 2u;
		if (overflow > 0 || dirty > highThreshold) {
			if (!uiTilesFallback) {
				uiTilesFallback = true;
				uiTileFallbackFrames = 0;
				++uiTileStatFallbacks;
			}
		} else if (uiTilesFallback && dirty < lowThreshold) {
			uiTilesFallback = false;
			uiTileFallbackFrames = 0;
		}
	}
}

void Upscaling::DispatchPackUITiles(ID3D11DeviceContext* a_context, UINT a_slot, ID3D11ShaderResourceView* a_finishedSRV,
	const void* a_isotopeMapping, bool a_hasIsotopeMapping)
{
	auto dx12SwapChain = DX12SwapChain::GetSingleton();
	a_context->OMSetRenderTargets(0, nullptr, nullptr);

	const UINT zero[4] = {};
	a_context->ClearUnorderedAccessViewUint(uiTileCounterUAV.get(), zero);

	LatchLaneExtent();
	if (sceneBlitConstantsWidth != extentWidth || sceneBlitConstantsHeight != extentHeight) {
		const auto constants = SecondaryUpscale::MakeBlitConstants(extentWidth, extentHeight,
			dx12SwapChain->swapChainDesc.Width, dx12SwapChain->swapChainDesc.Height);
		a_context->UpdateSubresource(sceneBlitConstants.get(), 0, nullptr, &constants, 0, 0);
		sceneBlitConstantsWidth = extentWidth;
		sceneBlitConstantsHeight = extentHeight;
	}

	if (uiTilesIsotopeMapped) {
		IsotopePresentationMapping mapping{};
		if (a_hasIsotopeMapping && a_isotopeMapping) {
			std::memcpy(&mapping, a_isotopeMapping, sizeof(mapping));
		} else {
			mapping.width = dx12SwapChain->swapChainDesc.Width;
			mapping.height = dx12SwapChain->swapChainDesc.Height;
			mapping.mode = 3;
			mapping.uiPaperWhiteNits = 250.0f;
			mapping.sceneReferenceWhiteNits = 203.0f;
			mapping.displayPeakNits = 1000.0f;
			mapping.sharedUiEncoded = 0;
			mapping.assumedContent = 1;
			mapping.armorPeakUiRelative = 0.0f;
		}
		a_context->UpdateSubresource(uiTileIsotopeConstants.get(), 0, nullptr, &mapping, 0, 0);
	}

	ID3D11Buffer* cbs[4] = { sceneBlitConstants.get(), uiTileIsotopeConstants.get(), nullptr, uiTilePackConstants.get() };
	a_context->CSSetConstantBuffers(0, 4, cbs);
	ID3D11ShaderResourceView* srvs[2] = { HUDLessBufferShared[a_slot]->srv.get(), a_finishedSRV };
	a_context->CSSetShaderResources(0, 2, srvs);
	ID3D11UnorderedAccessView* uavs[4] = { uiTileAtlasShared[a_slot]->uav.get(), nullptr, uiTileMapShared[a_slot]->uav.get(),
		uiTileCounterUAV.get() };
	a_context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
	a_context->CSSetShader(packUITilesCS, nullptr, 0);
	a_context->Dispatch(uiTilesX, uiTilesY, 1);

	ID3D11ShaderResourceView* nullSrvs[2] = {};
	a_context->CSSetShaderResources(0, 2, nullSrvs);
	ID3D11UnorderedAccessView* nullUavs[4] = {};
	a_context->CSSetUnorderedAccessViews(0, 4, nullUavs, nullptr);
	ID3D11Buffer* nullCbs[4] = {};
	a_context->CSSetConstantBuffers(0, 4, nullCbs);
	a_context->CSSetShader(nullptr, nullptr, 0);

	if (uiTileSubmitted - uiTileCollected < kUiTileReadbackRing) {
		a_context->CopyResource(uiTileReadback[uiTileSubmitted % kUiTileReadbackRing].get(), uiTileCounter.get());
		++uiTileSubmitted;
	}
}

bool Upscaling::PrepareUITilesFrame(ID3D11DeviceContext* a_context, UINT a_slot, bool a_frameUpscaled,
	ID3D11ShaderResourceView* a_finishedSRV, const void* a_isotopeMapping, bool a_hasIsotopeMapping)
{
	auto secondaryUpscale = SecondaryUpscale::GetSingleton();
	if (!uiTilesActive || !secondaryUpscale->Ready() || !secondaryUpscale->UITilesBound())
		return false;

	CollectUITileReadbacks(a_context);

	const bool eligible = a_frameUpscaled && a_finishedSRV != nullptr && HUDLessBufferShared[a_slot] != nullptr &&
	                      HUDLessBufferShared[a_slot]->srv != nullptr;
	if (!eligible) {
		++uiTileStatFullFrames;
		LogUITileStats();
		return false;
	}

	if (uiTilesFallback) {
		// While in full-frame fallback, probe once every 15 upscaled frames without risking dropped UI.
		if ((uiTileFallbackFrames++ % 15u) == 0u)
			DispatchPackUITiles(a_context, a_slot, a_finishedSRV, a_isotopeMapping, a_hasIsotopeMapping);
		++uiTileStatFullFrames;
		LogUITileStats();
		return false;
	}

	DispatchPackUITiles(a_context, a_slot, a_finishedSRV, a_isotopeMapping, a_hasIsotopeMapping);
	++uiTileStatTileFrames;
	LogUITileStats();
	return true;
}

void Upscaling::LogUITileStats()
{
	static const LONGLONG tenSeconds = [] {
		LARGE_INTEGER f{};
		QueryPerformanceFrequency(&f);
		return 10 * f.QuadPart;
	}();
	LARGE_INTEGER now{};
	QueryPerformanceCounter(&now);
	if (now.QuadPart - uiTileStatLastLog.QuadPart < tenSeconds)
		return;
	uiTileStatLastLog = now;
	if (!uiTileStatTileFrames && !uiTileStatFullFrames)
		return;

	const double avgDirty = uiTileStatMeasured ? static_cast<double>(uiTileStatDirtySum) / static_cast<double>(uiTileStatMeasured) : 0.0;
	const UINT totalTiles = uiTilesX * uiTilesY;
	REX::INFO("[UI-TILES] {} tile frames, {} full frames | dirty 32x32 tiles avg {:.0f} max {} of {} (budget {}) | fallbacks {} | overflows {}",
		uiTileStatTileFrames, uiTileStatFullFrames, avgDirty, uiTileStatDirtyMax, totalTiles, uiTileBudget,
		uiTileStatFallbacks, uiTileStatOverflows);
	uiTileStatTileFrames = 0;
	uiTileStatFullFrames = 0;
	uiTileStatFallbacks = 0;
	uiTileStatOverflows = 0;
	uiTileStatDirtySum = 0;
	uiTileStatDirtyMax = 0;
	uiTileStatMeasured = 0;
}

void Upscaling::GenerateUIBuffer()
{
	if (!d3d12Interop || !setupBuffers || !generateUIBufferCS || !UIColorAlphaShared[DX12SwapChain::GetSingleton()->frameIndex])
		return;

	auto dx12SwapChain = DX12SwapChain::GetSingleton();

	// Get the backbuffer SRV (final frame with UI composited)
	ID3D11ShaderResourceView* backbufferSRV = nullptr;
	extern bool enbLoaded;
	if (enbLoaded)
		backbufferSRV = dx12SwapChain->swapChainBufferProxyENB->srv;
	else
		backbufferSRV = dx12SwapChain->swapChainBufferProxy->srv.get();

	if (!backbufferSRV) {
		static bool loggedOnce = false;
		if (!loggedOnce) {
			REX::WARN("[FG] GenerateUIBuffer: no backbuffer SRV available");
			loggedOnce = true;
		}
		return;
	}

	auto rendererData = RE::BSGraphics::GetRendererData();
	auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);

	// Unbind render targets — the proxy backbuffer may still be bound as RTV from game rendering.
	// D3D11 silently returns zeros when reading a resource that's simultaneously bound as RTV.
	context->OMSetRenderTargets(0, nullptr, nullptr);

	uint32_t dispatchX = (uint32_t)std::ceil(float(dx12SwapChain->swapChainDesc.Width) / 8.0f);
	uint32_t dispatchY = (uint32_t)std::ceil(float(dx12SwapChain->swapChainDesc.Height) / 8.0f);

	// t0 = HUDLess (clean scene), t1 = Backbuffer (scene + UI)
	ID3D11ShaderResourceView* srvs[2] = {
		HUDLessBufferShared[dx12SwapChain->frameIndex]->srv.get(),
		backbufferSRV
	};
	context->CSSetShaderResources(0, 2, srvs);

	// u0 = UIColorAndAlpha output
	ID3D11UnorderedAccessView* uavs[1] = {
		UIColorAlphaShared[dx12SwapChain->frameIndex]->uav.get()
	};
	context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);

	context->CSSetShader(generateUIBufferCS, nullptr, 0);
	context->Dispatch(dispatchX, dispatchY, 1);

	// Unbind
	ID3D11ShaderResourceView* nullSRVs[2] = { nullptr, nullptr };
	context->CSSetShaderResources(0, 2, nullSRVs);
	ID3D11UnorderedAccessView* nullUAVs[1] = { nullptr };
	context->CSSetUnorderedAccessViews(0, 1, nullUAVs, nullptr);
	context->CSSetShader(nullptr, nullptr, 0);

	static bool loggedOnce = false;
	if (!loggedOnce) {
		REX::INFO("[FG] GenerateUIBuffer: dispatch={}x{}", dispatchX, dispatchY);
		loggedOnce = true;
	}
}

void Upscaling::Reset()
{
	// The next frame decides its own lane extent at its first hook.
	extentLatched = false;

	if (!d3d12Interop)
		return;

	if (!setupBuffers)
		CreateFrameGenerationResources();

	// In second-GPU FSR 4.1 mode, upscaled frames overwrite the active extent of all three lanes
	// every frame and non-upscaled frames (menus/loading) skip both FSR 4.1 and frame generation,
	// so clearing the shared targets every frame only wastes render-GPU bandwidth (~44 MB/frame).
	if (secondaryUpscaleLanes)
		return;

	auto rendererData = RE::BSGraphics::GetRendererData();
	auto context = reinterpret_cast<ID3D11DeviceContext*>(rendererData->context);

	auto dx12SwapChain = DX12SwapChain::GetSingleton();

	const UINT fi = dx12SwapChain->frameIndex;
	FLOAT clearColor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	if (hudlessActive && HUDLessBufferShared[fi])
		context->ClearRenderTargetView(HUDLessBufferShared[fi]->rtv.get(), clearColor);
	context->ClearRenderTargetView(depthBufferShared[fi]->rtv.get(), clearColor);
	context->ClearRenderTargetView(motionVectorBufferShared[fi]->rtv.get(), clearColor);
	if (UIColorAlphaShared[fi])
		context->ClearRenderTargetView(UIColorAlphaShared[fi]->rtv.get(), clearColor);
}

struct WindowSizeChanged
{
	static void thunk(RE::BSGraphics::Renderer*, unsigned int)
	{
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct SetUseDynamicResolutionViewportAsDefaultViewport
{
	static void thunk(RE::BSGraphics::RenderTargetManager* This, bool a_true)
	{
		const gtt::Scope timing(gtt::Cat::kPostDisplay);
		auto upscaling = Upscaling::GetSingleton();

		// Capture the dynamic resolution ratio DrawWorld::Imagespace rendered with before func()
		// chains into up::'s hook and resets it to 1.0f.
		float preWidthRatio = 1.0f;
		float preHeightRatio = 1.0f;
		if (!a_true && This) {
			if (REX::FModule::IsRuntimeOG()) {
				const auto base = reinterpret_cast<std::uintptr_t>(This);
				preWidthRatio = *reinterpret_cast<const float*>(base + 0xF88);
				preHeightRatio = *reinterpret_cast<const float*>(base + 0xF8C);
			} else {
				preWidthRatio = This->dynamicWidthRatio;
				preHeightRatio = This->dynamicHeightRatio;
			}
		}

		{
			const gtt::Scope game(gtt::Cat::kGame);
			func(This, a_true);
		}

		if (!a_true)
			gtt::At(gtt::Point::kImagespaceDone);
		if (!a_true) {
			// Imagespace just completed — capture HUDLess (pre-UI scene)
			upscaling->imagespaceComplete = true;
			upscaling->PostDisplay(preWidthRatio, preHeightRatio);
		} else {
			upscaling->imagespaceComplete = false;
		}
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

bool reticleFix = false;

struct DrawWorld_Forward
{
	static void thunk(void* a1)
	{
		gtt::At(gtt::Point::kWorld);
		const gtt::Scope timing(gtt::Cat::kWorldHooks);
		{
			const gtt::Scope game(gtt::Cat::kGame);
			func(a1);
		}

		if (!reticleFix)
			Upscaling::GetSingleton()->CopyBuffersToSharedResources();

		reticleFix = false;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct DrawWorld_Reticle
{
	static void thunk(void* a1)
	{
		gtt::At(gtt::Point::kWorld);
		const gtt::Scope timing(gtt::Cat::kWorldHooks);
		auto upscaling = Upscaling::GetSingleton();
		upscaling->PreAlpha();
		{
			const gtt::Scope game(gtt::Cat::kGame);
			func(a1);
		}
		reticleFix = true;
		upscaling->PostAlpha();
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

void Upscaling::InstallHooks()
{
	auto runtimeIdx = static_cast<std::uint8_t>(REX::FModule::GetRuntimeIndex());

	// Fix game initialising twice
	stl::detour_thunk<WindowSizeChanged>(REL::ID({ 212827, 2276824, 2276824 }));

	// Watch frame presentation
	constexpr std::ptrdiff_t dynResOffsets[] = { 0xE1, 0xC5, 0xC5 };
	stl::write_thunk_call<SetUseDynamicResolutionViewportAsDefaultViewport>(
		REL::ID({ 587723, 2318322, 2318322 }).address() + dynResOffsets[runtimeIdx]);

	// Fix reticles on motion vectors and depth
	stl::detour_thunk<DrawWorld_Forward>(REL::ID({ 656535, 2318315, 2318315 }));

	constexpr std::ptrdiff_t reticleOffsets[] = { 0x253, 0x53D, 0x53D };
	stl::write_thunk_call<DrawWorld_Reticle>(
		REL::ID({ 338205, 2318315, 2318315 }).address() + reticleOffsets[runtimeIdx]);

	REX::INFO("[Upscaling] Installed hooks");
}
