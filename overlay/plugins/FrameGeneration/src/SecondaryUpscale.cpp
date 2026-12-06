#include "SecondaryUpscale.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <iterator>
#include <string>

#include "CrossAdapterBridge.h"
#include "DisplayThread.h"
#include "FidelityFX.h"
#include "MGPUScaling.h"
#include "Upscaling.h"

namespace
{
	constexpr const wchar_t* kShaderPath = MGPU_SHADER(L"SecondaryUpscaleCS.hlsl");
	constexpr const wchar_t* kPostProcessShaderPath = MGPU_SHADER(L"PostProcessCS.hlsl");

	D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* a_resource, D3D12_RESOURCE_STATES a_before,
		D3D12_RESOURCE_STATES a_after)
	{
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition.pResource = a_resource;
		barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		barrier.Transition.StateBefore = a_before;
		barrier.Transition.StateAfter = a_after;
		return barrier;
	}


	// FSR's quality modes, the ratios ffxFsr3GetUpscaleRatioFromQualityMode returns in the upscaler.
	constexpr float kUpscaleRatio[] = { 1.0f, 1.5f, 1.7f, 2.0f, 3.0f };
	constexpr const char* kQualityName[] = { "Native AA", "Quality", "Balanced", "Performance", "Ultra Performance" };

	float EncodePqNits(float a_nits) noexcept
	{
		if (!std::isfinite(a_nits) || a_nits <= 0.0f)
			return 0.0f;
		const double lum = std::clamp(static_cast<double>(a_nits), 0.0, 10000.0) * 0.0001;
		const double p = std::pow(lum, 2610.0 / 16384.0);
		const double r = (3424.0 / 4096.0 + p * (2413.0 / 128.0)) / (1.0 + p * (2392.0 / 128.0));
		return static_cast<float>(std::clamp(std::pow((std::max)(r, 0.0), 2523.0 / 32.0), 0.0, 1.0));
	}
}

const char* SecondaryUpscale::FormatName(DXGI_FORMAT a_format)
{
	switch (a_format) {
	case DXGI_FORMAT_R8G8B8A8_UNORM:
		return "R8G8B8A8_UNORM";
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		return "R8G8B8A8_UNORM_SRGB";
	case DXGI_FORMAT_B8G8R8A8_UNORM:
		return "B8G8R8A8_UNORM";
	case DXGI_FORMAT_R10G10B10A2_UNORM:
		return "R10G10B10A2_UNORM (HDR10)";
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
		return "R16G16B16A16_FLOAT (scRGB)";
	default:
		return "another format";
	}
}

bool SecondaryUpscale::Initialize(ID3D12Device* a_device, ID3D12CommandQueue* a_queue, UINT a_displayWidth,
	UINT a_displayHeight, DXGI_FORMAT a_displayFormat, DXGI_FORMAT a_sourceFormat)
{
	if (planned || converting || !a_device || !a_queue)
		return planned;

	displayWidth = a_displayWidth;
	displayHeight = a_displayHeight;
	displayFormat = a_displayFormat;
	sourceFormat = a_sourceFormat;
	sceneFormat = a_sourceFormat;
	device.copy_from(a_device);
	queue = a_queue;

	// If the swap chain has a different format than the game renders (e.g. an HDR add-on promoted
	// it while FFX created it), copies cannot convert, so every frame goes through a shader pass.
	// With native HDR (e.g. FO4Isotope), both formats already match (e.g. R10G10B10A2_UNORM).
	const bool convert = a_displayFormat != a_sourceFormat;
	if (convert) {
		if (!Storable(a_device, a_displayFormat)) {
			REX::CRITICAL("[FG-GPU1] the swap chain is format {} ({}), which the display GPU cannot write from a shader; "
						  "frames cannot be shown. Disable the add-on that changes it (e.g. ReShade's AutoHDR)",
				static_cast<int>(a_displayFormat), FormatName(a_displayFormat));
			return false;
		}
		REX::INFO("[FG-GPU1] the swap chain is {} (format {}), the game renders {} (format {}): every frame is converted "
				  "on the display GPU",
			FormatName(a_displayFormat), static_cast<int>(a_displayFormat), FormatName(a_sourceFormat),
			static_cast<int>(a_sourceFormat));
	}

	if (PlanUpscale()) {
		if (!Storable(a_device, a_displayFormat) || !Storable(a_device, a_sourceFormat)) {
			REX::ERROR("[FSR4] the display GPU cannot write format {} or {} from a shader; upscaling on the display GPU is off",
				static_cast<int>(a_sourceFormat), static_cast<int>(a_displayFormat));
		} else if (FidelityFX::GetSingleton()->CreateUpscaler(a_device, renderWidth, renderHeight, displayWidth,
					   displayHeight, a_sourceFormat, Upscaling::GetSingleton()->settings.debugLogging) &&
				   CreatePipeline(true)) {
			planned = true;
			converting = convert;
			QueryPerformanceCounter(&statLastLog);
			const std::string formatNote =
				convert ? std::format(", composited in {}", FormatName(a_displayFormat)) :
				a_sourceFormat != DXGI_FORMAT_R8G8B8A8_UNORM ?
				          std::format(", native {}", FormatName(a_sourceFormat)) :
				          std::string{};
			REX::INFO("[FSR4] upscaling on the display GPU: FSR {} upscales to {}x{}, the game renders at most {}x{} ({}); "
					  "the quality mode can be changed in game up to that{}",
				FidelityFX::GetSingleton()->upscalerProvider, displayWidth, displayHeight, renderWidth, renderHeight,
				kQualityName[maxQualityMode], formatNote);
			return true;
		}
	}

	// Not upscaling: with a non-RGBA8 swap chain the finished frame still needs the conversion pass.
	if (convert) {
		renderWidth = displayWidth;
		renderHeight = displayHeight;
		if (CreatePipeline(false)) {
			converting = true;
			REX::INFO("[FG-GPU1] frames reach the {} back buffer through a conversion pass on the display GPU",
				FormatName(a_displayFormat));
		} else {
			REX::CRITICAL("[FG-GPU1] the conversion pass for the {} swap chain could not be set up; frames cannot be shown. "
						  "Disable the add-on that changes the format (e.g. ReShade's AutoHDR)",
				FormatName(a_displayFormat));
		}
	}
	return false;
}

bool SecondaryUpscale::Storable(ID3D12Device* a_device, DXGI_FORMAT a_format)
{
	D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
	support.Format = a_format;
	return SUCCEEDED(a_device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
	       (support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) &&
	       (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
}

bool SecondaryUpscale::InitializeLocalConversion(ID3D12Device* a_device, UINT a_width, UINT a_height,
	DXGI_FORMAT a_displayFormat, DXGI_FORMAT a_sourceFormat, UINT a_slots)
{
	if (planned || converting || !a_device)
		return false;

	// Single-GPU mode: no upscaling here, only the pass second-GPU mode uses for frames it does not
	// upscale. The game's frame is read as it is (t1) and stored in the swap chain's format; the
	// copy engine moves the result into the back buffer.
	if (!Storable(a_device, a_displayFormat)) {
		REX::ERROR("[FG] the swap chain is format {} ({}), which this GPU cannot write from a shader; frames are copied "
				   "into it unconverted, so the picture will be wrong. Disable the add-on that changes it (e.g. ReShade's "
				   "AutoHDR)",
			static_cast<int>(a_displayFormat), FormatName(a_displayFormat));
		return false;
	}

	displayWidth = renderWidth = a_width;
	displayHeight = renderHeight = a_height;
	displayFormat = a_displayFormat;
	sourceFormat = a_sourceFormat;
	localSlots = std::clamp(a_slots, 1u, kSlots);
	device.copy_from(a_device);
	if (!CreatePipeline(false)) {
		REX::ERROR("[FG] the conversion pass for the {} swap chain could not be set up; frames are copied into it "
				   "unconverted, so the picture will be wrong. Disable the add-on that changes the format (e.g. ReShade's "
				   "AutoHDR)",
			FormatName(a_displayFormat));
		return false;
	}
	local = true;
	converting = true;
	REX::INFO("[FG] the swap chain is {} (format {}), the game renders {} (format {}): every frame is converted on the "
			  "game's GPU on its way into the back buffer (single-GPU mode)",
		FormatName(a_displayFormat), static_cast<int>(a_displayFormat), FormatName(a_sourceFormat),
		static_cast<int>(a_sourceFormat));
	return true;
}

bool SecondaryUpscale::SetLocalFrames(const std::array<ID3D12Resource*, kSlots>& a_frames)
{
	if (!local || !converting)
		return false;
	const auto refuse = [this](const char* a_reason) {
		REX::ERROR("[FG] {}; frames are copied into the {} swap chain unconverted, so the picture will be wrong", a_reason,
			FormatName(displayFormat));
		return false;
	};
	for (UINT slot = 0; slot < localSlots; ++slot) {
		if (!a_frames[slot])
			return refuse("a finished-frame buffer is missing");
		const auto desc = a_frames[slot]->GetDesc();
		if (desc.Width != displayWidth || desc.Height != displayHeight || desc.Format != sourceFormat)
			return refuse("the finished-frame buffers do not match the swap chain's size or the game's format");
		if (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)
			return refuse("the finished-frame buffers cannot be read by a shader");
	}
	localFrames = a_frames;
	if (!WriteCopyDescriptors(localFrames, sourceFormat))
		return refuse("the conversion pass's descriptors could not be written");
	localBound = true;
	return true;
}

void SecondaryUpscale::RecordLocalConversion(ID3D12GraphicsCommandList* a_list, UINT a_slot, ID3D12Resource* a_backBuffer)
{
	if (!ConvertsLocally() || !a_list || !a_backBuffer || a_slot >= localSlots)
		return;
	RecordCopyThroughComposite(a_list, a_slot, localFrames[a_slot], a_backBuffer, ColorGradeConstants{});
	if (!loggedLocalFrame) {
		REX::INFO("[FG] first frame converted into the {} back buffer on the game's GPU (frame slot {})",
			FormatName(displayFormat), a_slot);
		loggedLocalFrame = true;
	}
}

bool SecondaryUpscale::PlanUpscale()
{
	// The upscaler's own settings decide, read the way it reads them (shipped defaults, then the
	// user's MCM file), so both parts agree on the render size before the game renders a frame.
	CSimpleIniA ini;
	ini.SetUnicode();
	mgpu::LoadSettings(ini);
	const long method = ini.GetLongValue(mgpu::kUpscalingSection, "iUpscaleMethodPreference", 2);
	if (method != 3) {
		REX::INFO("[FSR4] [Upscaling] iUpscaleMethodPreference = {} (3 = FSR 4.1 on the display GPU): not upscaling here",
			method);
		return false;
	}
	qualityMode = std::clamp(static_cast<int>(ini.GetLongValue(mgpu::kUpscalingSection, "iQualityMode", 1)), 0, 4);
	// Everything is sized for the largest render size the quality mode can be switched to in game: Quality's,
	// or the full display size when the game starts in Native AA (that one would make every lane and VRAM
	// block display-sized, 2.25 times Quality's, for a mode that only anti-aliases). Smaller modes use the
	// top-left corner of the same buffers, so Quality, Balanced, Performance and Ultra Performance switch live.
	constexpr int kLargestLiveMode = 1;  // Quality
	maxQualityMode = (std::min)(qualityMode, kLargestLiveMode);

	// The upscaler renders the frames this upscales; it is off when another Upscaling.dll is loaded.
	if (!mgpu::UpscalerActive()) {
		REX::ERROR("[FSR4] iUpscaleMethodPreference = 3, but the upscaler is off (another Upscaling.dll is loaded, see the "
				   "[INIT] line); the game renders at full resolution");
		return false;
	}

	auto bridge = CrossAdapterBridge::GetSingleton();
	if (!bridge->IsActive() || !bridge->IsAsyncUnpack()) {
		REX::ERROR("[FSR4] upscaling on the display GPU needs the cross-adapter transport with bAsyncUnpack = 1");
		return false;
	}

	// The arithmetic Upscaling.dll uses for its render targets and jitter.
	const float scale = 1.0f / kUpscaleRatio[maxQualityMode];
	renderWidth = static_cast<UINT>(static_cast<float>(displayWidth) * scale);
	renderHeight = static_cast<UINT>(static_cast<float>(displayHeight) * scale);
	return true;
}

bool SecondaryUpscale::CreateComputePipeline(const char* a_entry, winrt::com_ptr<ID3D12PipelineState>& a_pipeline)
{
	// The render size changes with the quality mode: it comes per frame in b0 (BlitConstants).
	// BACKGROUND_QUANTIZE_INT matches the render GPU's Blit target precision (8-bit, 10-bit, or float).
	const std::string displayW = std::to_string(displayWidth);
	const std::string displayH = std::to_string(displayHeight);
	const char* quantize = sourceFormat == DXGI_FORMAT_R10G10B10A2_UNORM   ? "1023" :
	                       sourceFormat == DXGI_FORMAT_R16G16B16A16_FLOAT ? "0" :
	                                                                        "255";
	const D3D_SHADER_MACRO defines[] = { { "DISPLAY_WIDTH", displayW.c_str() }, { "DISPLAY_HEIGHT", displayH.c_str() },
		{ "BACKGROUND_QUANTIZE_INT", quantize }, { nullptr, nullptr } };

	winrt::com_ptr<ID3DBlob> shader;
	winrt::com_ptr<ID3DBlob> errors;
	HRESULT hr = D3DCompileFromFile(kShaderPath, defines, D3D_COMPILE_STANDARD_FILE_INCLUDE, a_entry, "cs_5_0",
		D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, shader.put(), errors.put());
	if (FAILED(hr)) {
		if (errors)
			REX::ERROR("[FSR4] {}", static_cast<const char*>(errors->GetBufferPointer()));
		REX::ERROR("[FSR4] compiling SecondaryUpscaleCS.hlsl ({}) failed (hr={:#010x})", a_entry, static_cast<std::uint32_t>(hr));
		return false;
	}

	D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
	pipelineDesc.pRootSignature = rootSignature.get();
	pipelineDesc.CS = { shader->GetBufferPointer(), shader->GetBufferSize() };
	hr = device->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(a_pipeline.put()));
	if (FAILED(hr)) {
		REX::ERROR("[FSR4] CreateComputePipelineState ({}) failed (hr={:#010x})", a_entry, static_cast<std::uint32_t>(hr));
		return false;
	}
	return true;
}

bool SecondaryUpscale::CreatePipeline(bool a_upscale)
{
	const auto fail = [a_upscale](const char* a_what, HRESULT a_hr) {
		REX::ERROR("[FSR4] {} failed (hr={:#010x}); {}", a_what, static_cast<std::uint32_t>(a_hr),
			a_upscale ? "upscaling on the display GPU is off" : "the format conversion is off");
		return false;
	};

	HRESULT hr = S_OK;

	// A failed upscaling setup is followed by the conversion-only one: start from nothing.
	rootSignature = nullptr;
	pipeline = nullptr;
	mappedPipeline = nullptr;
	tilesPipeline = nullptr;
	mappedTilesPipeline = nullptr;
	copyPipeline = nullptr;
	tileMapLane = -1;
	tileAtlasLane = -1;
	uiTilesBound = false;
	descriptors = nullptr;
	composite = nullptr;
	for (auto& output : outputs)
		output = nullptr;
	for (auto& hudlessOut : hudlessOutputs)
		hudlessOut = nullptr;
	useHudlessOutput = {};
	ppReady = false;
	ppRootSignature = nullptr;
	ppSlowSharpH = nullptr;
	ppSlowSharpV = nullptr;
	ppFineSharp = nullptr;
	ppDescriptors = nullptr;
	ppScratchA = nullptr;
	for (auto& ppOut : ppOutputs)
		ppOut = nullptr;
	slotPostProcessed = {};

	// One table per slot (two tables per slot: outputs vs ppOutputs): t0-t4, u0-u1.
	D3D12_DESCRIPTOR_RANGE ranges[2]{};
	ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	ranges[0].NumDescriptors = 5;
	ranges[0].OffsetInDescriptorsFromTableStart = 0;
	ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	ranges[1].NumDescriptors = 2;
	ranges[1].OffsetInDescriptorsFromTableStart = 5;

	D3D12_ROOT_PARAMETER parameters[4]{};
	parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[0].DescriptorTable.NumDescriptorRanges = 2;
	parameters[0].DescriptorTable.pDescriptorRanges = ranges;
	parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	// b0: the frame's render size and the background scale (BlitConstants); Composite / CompositeMapped.
	parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	parameters[1].Constants.ShaderRegister = 0;
	parameters[1].Constants.Num32BitValues = sizeof(BlitConstants) / sizeof(UINT);
	parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	// b1: FO4Isotope per-frame presentation mapping (IsotopePresentationMapping); CompositeMapped only.
	parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	parameters[2].Constants.ShaderRegister = 1;
	parameters[2].Constants.Num32BitValues = sizeof(IsotopePresentationMapping) / sizeof(UINT);
	parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	// b2: final color grading (vibrance / saturation); Composite / CompositeMapped / Copy.
	parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	parameters[3].Constants.ShaderRegister = 2;
	parameters[3].Constants.Num32BitValues = sizeof(ColorGradeConstants) / sizeof(UINT);
	parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

	D3D12_ROOT_SIGNATURE_DESC rootDesc{};
	rootDesc.NumParameters = 4;
	rootDesc.pParameters = parameters;

	winrt::com_ptr<ID3DBlob> serialized;
	winrt::com_ptr<ID3DBlob> rootErrors;
	hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), rootErrors.put());
	if (FAILED(hr))
		return fail("D3D12SerializeRootSignature", hr);
	hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
		IID_PPV_ARGS(rootSignature.put()));
	if (FAILED(hr))
		return fail("CreateRootSignature", hr);

	if (a_upscale && !CreateComputePipeline("Composite", pipeline))
		return false;
	if (a_upscale)
		CreateComputePipeline("CompositeTiles", tilesPipeline);  // optional (bSendUITilesOnly)
	// Native frames into a non-matching back buffer (HDR add-on) or with final color grading active.
	if ((a_upscale || displayFormat != sourceFormat) && !CreateComputePipeline("Copy", copyPipeline))
		return false;

	D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	heapDesc.NumDescriptors = kSlots * kDescriptorsPerSlot;
	heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	hr = device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(descriptors.put()));
	if (FAILED(hr))
		return fail("CreateDescriptorHeap", hr);
	descriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

	// FSR 4.1 outputs (one per slot: frame generation reads a frame's while the next is upscaled)
	// and the composite. COMMON between uses, like the bridge's mirrors. The outputs keep the
	// game's sourceFormat (frame generation is told so); the composite has the swap chain's
	// format because it is copied into the back buffer.
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = displayWidth;
	desc.Height = displayHeight;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = sourceFormat;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	D3D12_HEAP_PROPERTIES defaultHeap{};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
	if (a_upscale) {
		for (UINT slot = 0; slot < Slots(); ++slot) {
			auto& output = outputs[slot];
			hr = device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
				IID_PPV_ARGS(output.put()));
			if (FAILED(hr))
				return fail("CreateCommittedResource(FSR 4.1 output)", hr);
			output->SetName(L"FG-GPU1 FSR 4.1 output");

			auto& hudlessOut = hudlessOutputs[slot];
			hr = device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
				IID_PPV_ARGS(hudlessOut.put()));
			if (FAILED(hr))
				return fail("CreateCommittedResource(FSR 4.1 HUD-less output)", hr);
			hudlessOut->SetName(L"FG-GPU1 FSR 4.1 HUD-less output");
		}
	}
	desc.Format = displayFormat;
	hr = device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
		IID_PPV_ARGS(composite.put()));
	if (FAILED(hr))
		return fail("CreateCommittedResource(composite)", hr);
	composite->SetName(L"FG-GPU1 composite (display format)");

	// The upscale list and timestamps belong to upscaling; the conversion pass records on the
	// frame's own list.
	if (!a_upscale)
		return true;

	// Post-process sharpening pipelines (non-fatal if missing/failed: FSR 4.1 keeps running).
	ppReady = CreatePostProcessPipeline();

	for (auto& allocator : allocators) {
		hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.put()));
		if (FAILED(hr))
			return fail("CreateCommandAllocator", hr);
	}
	hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0].get(), nullptr, IID_PPV_ARGS(list.put()));
	if (SUCCEEDED(hr))
		hr = list->Close();
	if (FAILED(hr))
		return fail("CreateCommandList", hr);

	// Timestamps are optional.
	if (SUCCEEDED(queue->GetTimestampFrequency(&timestampFrequency)) && timestampFrequency) {
		D3D12_QUERY_HEAP_DESC queryDesc{};
		queryDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
		queryDesc.Count = kSlots * kMarks;
		D3D12_RESOURCE_DESC bufferDesc{};
		bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bufferDesc.Width = sizeof(UINT64) * kSlots * kMarks;
		bufferDesc.Height = 1;
		bufferDesc.DepthOrArraySize = 1;
		bufferDesc.MipLevels = 1;
		bufferDesc.SampleDesc.Count = 1;
		bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		D3D12_HEAP_PROPERTIES readbackHeap{};
		readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
		if (FAILED(device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(queryHeap.put()))) ||
			FAILED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(readback.put())))) {
			queryHeap = nullptr;
			readback = nullptr;
			REX::INFO("[FSR4] timestamps unavailable; upscale time will not be reported");
		} else {
			const D3D12_RANGE fullRange{ 0, static_cast<SIZE_T>(bufferDesc.Width) };
			void* ptr = nullptr;
			if (SUCCEEDED(readback->Map(0, &fullRange, &ptr)) && ptr) {
				readbackMapped = static_cast<const UINT64*>(ptr);
				timestampToMs = 1000.0 / static_cast<double>(timestampFrequency);
			} else {
				queryHeap = nullptr;
				readback = nullptr;
				readbackMapped = nullptr;
				REX::INFO("[FSR4] timestamps unavailable (readback Map failed); upscale time will not be reported");
			}
		}
	}
	return true;
}

bool SecondaryUpscale::ReadyFor(uint32_t a_width, uint32_t a_height)
{
	// Lanes are bound at the first frame hook, which comes after this question for that frame.
	if (!planned || failed || !CrossAdapterBridge::GetSingleton()->IsActive())
		return false;
	// Any render size up to the one everything was sized for: the lanes carry its top-left corner.
	if (a_width && a_height && a_width <= renderWidth && a_height <= renderHeight) {
		loggedSizeMismatch = false;
		return true;
	}
	if (!loggedSizeMismatch) {
		REX::WARN("[FSR4] Upscaling.dll now renders {}x{}, but this session's buffers and FSR 4.1 context hold at most "
				  "{}x{} ({}); native resolution with TAA while that mode is set. Native AA is only upscaled on the "
				  "display GPU when the game starts in it",
			a_width, a_height, renderWidth, renderHeight, kQualityName[maxQualityMode]);
		loggedSizeMismatch = true;
	}
	return false;
}

UINT SecondaryUpscale::Slots() const noexcept
{
	return local ? localSlots : CrossAdapterBridge::GetSingleton()->SlotCount();
}

bool SecondaryUpscale::HasFinalMirror() const noexcept
{
	return hasFinalMirror && OwnsPresent();
}

void SecondaryUpscale::SetFinalLane(int a_lane)
{
	finalLane = a_lane;
	auto bridge = CrossAdapterBridge::GetSingleton();
	hasFinalMirror = OwnsPresent() && finalLane >= 0;
	for (UINT slot = 0; hasFinalMirror && slot < Slots(); ++slot)
		hasFinalMirror = bridge->Mirror(finalLane, slot) != nullptr;
	// Initialize the finished-frame copy descriptors immediately so Copy works on the main menu
	// and loading screens before BindLanes runs (format conversion and final color grading).
	if (hasFinalMirror && !WriteFinishedDescriptors()) {
		if (converting && !planned) {
			converting = false;
			hasFinalMirror = false;
			REX::CRITICAL("[FG-GPU1] the finished frame has no mirror on the display GPU; the {} swap chain gets no frames",
				FormatName(displayFormat));
		}
	}
}

bool SecondaryUpscale::WriteFinishedDescriptors()
{
	auto bridge = CrossAdapterBridge::GetSingleton();
	if (!HasFinalMirror())
		return false;
	std::array<ID3D12Resource*, kSlots> finished{};
	for (UINT slot = 0; slot < Slots(); ++slot)
		finished[slot] = bridge->Mirror(finalLane, slot);
	return WriteCopyDescriptors(finished, sourceFormat);
}

bool SecondaryUpscale::WriteCopyDescriptors(const std::array<ID3D12Resource*, kSlots>& a_finished, DXGI_FORMAT a_format)
{
	if (!descriptors || !composite)
		return false;
	for (UINT slot = 0; slot < Slots(); ++slot) {
		if (!a_finished[slot])
			return false;
		D3D12_CPU_DESCRIPTOR_HANDLE handle = descriptors->GetCPUDescriptorHandleForHeapStart();
		handle.ptr += static_cast<SIZE_T>(slot * kDescriptorsPerSlot) * descriptorSize;
		// t0, t2, t3, t4 are not read by Copy; null descriptors keep the table fully initialised.
		ID3D12Resource* sources[5] = { nullptr, a_finished[slot], nullptr, nullptr, nullptr };
		const DXGI_FORMAT fallbackFormats[5] = { a_format, a_format, a_format, DXGI_FORMAT_R16_UINT, a_format };
		for (int i = 0; i < 5; ++i) {
			D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = fallbackFormats[i];
			srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv.Texture2D.MipLevels = 1;
			device->CreateShaderResourceView(sources[i], &srv, handle);
			handle.ptr += descriptorSize;
		}
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = displayFormat;
		uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device->CreateUnorderedAccessView(composite.get(), nullptr, &uav, handle);
		handle.ptr += descriptorSize;
		device->CreateUnorderedAccessView(nullptr, nullptr, &uav, handle);
	}
	return true;
}

bool SecondaryUpscale::BindLanes(int a_sceneLane, int a_depthLane, int a_motionLane)
{
	if (!planned || failed)
		return false;
	auto bridge = CrossAdapterBridge::GetSingleton();
	if (!HasFinalMirror()) {
		Fail("the finished frame has no mirror on the display GPU");
		return false;
	}

	sceneLane = a_sceneLane;
	depthLane = a_depthLane;
	motionLane = a_motionLane;

	ID3D12Resource* firstScene = bridge->Mirror(sceneLane, 0);
	if (!firstScene) {
		Fail("a lane has no mirror on the display GPU");
		return false;
	}
	const DXGI_FORMAT actualSceneFormat = firstScene->GetDesc().Format;
	if (actualSceneFormat != sceneFormat) {
		if (!Storable(device.get(), actualSceneFormat)) {
			Fail("the display GPU cannot write the scene lane's format from a shader");
			return false;
		}
		sceneFormat = actualSceneFormat;
		isotopeMapped = (sceneFormat == DXGI_FORMAT_R16G16B16A16_FLOAT && displayFormat == DXGI_FORMAT_R10G10B10A2_UNORM);

		D3D12_HEAP_PROPERTIES defaultHeap{};
		defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC outDesc{};
		outDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		outDesc.Width = displayWidth;
		outDesc.Height = displayHeight;
		outDesc.DepthOrArraySize = 1;
		outDesc.MipLevels = 1;
		outDesc.Format = sceneFormat;
		outDesc.SampleDesc.Count = 1;
		outDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		outDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

		for (UINT slot = 0; slot < Slots(); ++slot) {
			outputs[slot] = nullptr;
			const HRESULT hr = device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &outDesc,
				D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(outputs[slot].put()));
			if (FAILED(hr)) {
				Fail("recreating FSR 4.1 output for the scene lane's format");
				return false;
			}
			outputs[slot]->SetName(L"FG-GPU1 FSR 4.1 output (scene format)");
		}

		if (isotopeMapped) {
			outDesc.Format = displayFormat;
			for (UINT slot = 0; slot < Slots(); ++slot) {
				hudlessOutputs[slot] = nullptr;
				const HRESULT hr = device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &outDesc,
					D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(hudlessOutputs[slot].put()));
				if (FAILED(hr)) {
					Fail("creating HDR10 PQ HUD-less output for frame generation");
					return false;
				}
				hudlessOutputs[slot]->SetName(L"FG-GPU1 FSR 4.1 HUD-less output (display format)");
			}
			if (!CreateComputePipeline("CompositeMapped", mappedPipeline)) {
				Fail("compiling SecondaryUpscaleCS.hlsl (CompositeMapped)");
				return false;
			}
			CreateComputePipeline("CompositeMappedTiles", mappedTilesPipeline);  // optional (bSendUITilesOnly)
		}

		if (ppReady && !CreatePostProcessScratch()) {
			ppReady = false;
			REX::ERROR("[PostProcess] recreating scratch textures for {} failed; sharpening is off for this session",
				FormatName(sceneFormat));
		}

		// Recreate the FSR 4.1 upscaler context for the scene lane's true color space (e.g. FP16 linear HDR).
		auto ffx = FidelityFX::GetSingleton();
		ffx->DestroyUpscaler();
		if (!ffx->CreateUpscaler(device.get(), renderWidth, renderHeight, displayWidth, displayHeight, sceneFormat,
				Upscaling::GetSingleton()->settings.debugLogging)) {
			Fail("recreating FSR 4.1 upscaler for the scene lane's format");
			return false;
		}
		REX::INFO("[FSR4] scene lane is {} (format {}) while swap chain is {} (format {}): FSR 4.1 upscales in {}{}",
			FormatName(sceneFormat), static_cast<int>(sceneFormat), FormatName(displayFormat),
			static_cast<int>(displayFormat), FormatName(sceneFormat),
			isotopeMapped ? "; CompositeMapped applies FO4Isotope's presentation mapping into HDR10 PQ" : "");
	}

	if (!WriteCompositeDescriptors()) {
		Fail("a lane has no mirror on the display GPU or the scene lane is not at the render resolution");
		return false;
	}
	if (ppReady && !WritePostProcessDescriptors()) {
		ppReady = false;
		REX::ERROR("[PostProcess] writing descriptors failed; sharpening is off for this session");
	}
	bound = true;
	REX::INFO("[FSR4] lanes bound: scene, depth and motion vectors {}x{} -> FSR 4.1 {}x{}; the UI is composited over it",
		renderWidth, renderHeight, displayWidth, displayHeight);
	return true;
}

bool SecondaryUpscale::WriteCompositeDescriptors()
{
	if (!descriptors || !composite)
		return false;
	auto bridge = CrossAdapterBridge::GetSingleton();
	for (UINT slot = 0; slot < Slots(); ++slot) {
		ID3D12Resource* scene = bridge->Mirror(sceneLane, slot);
		ID3D12Resource* finished = bridge->Mirror(finalLane, slot);
		if (!scene || !finished || !bridge->Mirror(depthLane, slot) || !bridge->Mirror(motionLane, slot))
			return false;
		const auto sceneDesc = scene->GetDesc();
		if (sceneDesc.Width != renderWidth || sceneDesc.Height != renderHeight)
			return false;

		ID3D12Resource* tileMap = tileMapLane >= 0 ? bridge->Mirror(tileMapLane, slot) : nullptr;
		ID3D12Resource* tileAtlas = tileAtlasLane >= 0 ? bridge->Mirror(tileAtlasLane, slot) : nullptr;

		const auto writeCompositeTable = [&](UINT a_tableIndex, ID3D12Resource* a_upscaled) {
			D3D12_CPU_DESCRIPTOR_HANDLE handle = descriptors->GetCPUDescriptorHandleForHeapStart();
			handle.ptr += static_cast<SIZE_T>(slot * kDescriptorsPerSlot + a_tableIndex * kDescriptorsPerTable) * descriptorSize;
			ID3D12Resource* sources[5] = { scene, finished, a_upscaled, tileMap, tileAtlas };
			const DXGI_FORMAT fallbackFormats[5] = { sceneFormat, sourceFormat, sceneFormat, DXGI_FORMAT_R16_UINT, sourceFormat };
			for (int i = 0; i < 5; ++i) {
				D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
				srv.Format = sources[i] ? sources[i]->GetDesc().Format : fallbackFormats[i];
				srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				srv.Texture2D.MipLevels = 1;
				device->CreateShaderResourceView(sources[i], &srv, handle);
				handle.ptr += descriptorSize;
			}
			D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = displayFormat;
			uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			device->CreateUnorderedAccessView(composite.get(), nullptr, &uav, handle);
			handle.ptr += descriptorSize;
			D3D12_UNORDERED_ACCESS_VIEW_DESC hudlessUav{};
			hudlessUav.Format = hudlessOutputs[slot] ? hudlessOutputs[slot]->GetDesc().Format : sourceFormat;
			hudlessUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			device->CreateUnorderedAccessView(hudlessOutputs[slot].get(), nullptr, &hudlessUav, handle);
		};
		writeCompositeTable(0, outputs[slot].get());
		writeCompositeTable(1, ppOutputs[slot] ? ppOutputs[slot].get() : outputs[slot].get());
	}
	return true;
}

bool SecondaryUpscale::BindUITileLanes(int a_tileMapLane, int a_tileAtlasLane)
{
	if (!bound || failed || a_tileMapLane < 0 || a_tileAtlasLane < 0)
		return false;
	if (isotopeMapped ? !mappedTilesPipeline : !tilesPipeline) {
		REX::WARN("[UI-TILES] CompositeTiles pipeline unavailable; sending full finished frames");
		return false;
	}
	auto bridge = CrossAdapterBridge::GetSingleton();
	for (UINT slot = 0; slot < Slots(); ++slot) {
		if (!bridge->Mirror(a_tileMapLane, slot) || !bridge->Mirror(a_tileAtlasLane, slot)) {
			REX::WARN("[UI-TILES] tile map or atlas lane has no mirror on the display GPU; sending full finished frames");
			return false;
		}
	}
	tileMapLane = a_tileMapLane;
	tileAtlasLane = a_tileAtlasLane;
	if (!WriteCompositeDescriptors()) {
		tileMapLane = -1;
		tileAtlasLane = -1;
		return false;
	}
	uiTilesBound = true;
	REX::INFO("[UI-TILES] display GPU bound tile map (lane {}) and tile atlas (lane {}); clean tiles skip SceneBilinear and UI composite",
		tileMapLane, tileAtlasLane);
	return true;
}

void SecondaryUpscale::Fail(const char* a_reason)
{
	// Once failed, nothing reads pending/submitted any more (Ready() is false); they are left alone, since
	// with the display thread the game thread may be writing its own slot's entries right now.
	if (!failed.exchange(true))
		REX::CRITICAL("[FSR4] {}; upscaling on the display GPU is off for this session (frames are shown at the render "
					  "resolution until a restart, without frame generation)",
			a_reason);
}

void SecondaryUpscale::BeginFrame(UINT a_slot, UINT a_renderWidth, UINT a_renderHeight, float a_jitterX, float a_jitterY,
	float a_sharpness)
{
	if (!Ready() || a_slot >= kSlots)
		return;

	auto& p = params[a_slot];
	p.renderWidth = (std::clamp)(a_renderWidth, 1u, renderWidth);
	p.renderHeight = (std::clamp)(a_renderHeight, 1u, renderHeight);
	p.jitterX = a_jitterX;
	p.jitterY = a_jitterY;
	p.sharpness = std::clamp(a_sharpness, 0.0f, 1.0f);
	static const auto* cameraNear = reinterpret_cast<const float*>(REL::ID({ 57985, 2712882, 2712882 }).address());
	static const auto* cameraFar = reinterpret_cast<const float*>(REL::ID({ 958877, 2712883, 2712883 }).address());
	p.cameraNear = *cameraNear;
	p.cameraFar = *cameraFar;
	p.fovY = FidelityFX::VerticalFov();  // latched in the world pass
	p.postProcess = Upscaling::GetSingleton()->settings.postProcess;
	QueryPerformanceCounter(&p.qpc);

	pending[a_slot] = true;
	submitted[a_slot] = false;
}

void SecondaryUpscale::Submit(UINT a_slot)
{
	if (!Ready() || a_slot >= kSlots || !pending[a_slot])
		return;
	TrySubmit(a_slot);
}

bool SecondaryUpscale::FinishSubmit(UINT a_slot)
{
	if (!Ready() || a_slot >= kSlots)
		return false;
	if (pending[a_slot] && !TrySubmit(a_slot) && pending[a_slot]) {
		// Unpack queued every read of the frame, so this only happens if a lane was not sent.
		REX::WARN("[FSR4] the scene, depth or motion-vector lane did not reach the display GPU this frame; shown without upscaling");
		pending[a_slot] = false;
	}
	return submitted[a_slot];
}

bool SecondaryUpscale::TrySubmit(UINT a_slot)
{
	auto bridge = CrossAdapterBridge::GetSingleton();
	const int needed[] = { sceneLane, depthLane, motionLane };
	bool queued = false;
	HRESULT hr = bridge->WaitForLaneReads(queue, a_slot, needed, std::size(needed), queued);
	if (FAILED(hr)) {
		Fail("waiting for the lane reads");
		return false;
	}
	if (!queued)
		return false;  // not read yet this frame: Present tries again after Unpack

	// The slot's allocator and timestamps were last used two frames ago.
	if (FAILED(bridge->WaitDisplayListDone(a_slot))) {
		Fail("waiting for the slot's previous frame");
		return false;
	}
	CollectTimings(a_slot);

	auto* allocator = allocators[a_slot].get();
	hr = allocator->Reset();
	if (SUCCEEDED(hr))
		hr = list->Reset(allocator, nullptr);
	if (FAILED(hr)) {
		Fail("resetting the upscale list");
		return false;
	}

	ID3D12Resource* scene = bridge->Mirror(sceneLane, a_slot);
	ID3D12Resource* depth = bridge->Mirror(depthLane, a_slot);
	ID3D12Resource* motion = bridge->Mirror(motionLane, a_slot);
	ID3D12Resource* output = outputs[a_slot].get();

	if (queryHeap)
		list->EndQuery(queryHeap.get(), D3D12_QUERY_TYPE_TIMESTAMP, a_slot * kMarks + kMarkUpscaleBegin);

	const D3D12_RESOURCE_BARRIER before[4] = {
		Transition(scene, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
		Transition(depth, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
		Transition(motion, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
		Transition(output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
	};
	list->ResourceBarrier(4, before);

	// The frame time between the frames' PostDisplay on the game thread, not between these submissions:
	// on the display thread they can be queued later and in bursts.
	const auto& p = params[a_slot];
	static const double qpcToMs = [] {
		LARGE_INTEGER f{};
		QueryPerformanceFrequency(&f);
		return 1000.0 / static_cast<double>(f.QuadPart);
	}();
	const double deltaMs = lastDispatch.QuadPart ?
	                           static_cast<double>(p.qpc.QuadPart - lastDispatch.QuadPart) * qpcToMs :
	                           0.0;
	lastDispatch = p.qpc;
	// History is only valid across consecutive upscaled frames (menus and loading render natively), and
	// at one render size (the quality mode was changed in game).
	const bool resized = p.renderWidth != lastRenderWidth || p.renderHeight != lastRenderHeight;
	const bool reset = !lastFrameUpscaled || deltaMs <= 0.0 || deltaMs > 250.0 || resized;
	if (reset)
		++statResets;
	if (resized && lastRenderWidth)
		REX::INFO("[FSR4] render size {}x{} -> {}x{} (quality mode changed in game); FSR 4.1 history reset", lastRenderWidth,
			lastRenderHeight, p.renderWidth, p.renderHeight);
	lastRenderWidth = p.renderWidth;
	lastRenderHeight = p.renderHeight;

	ffx::DispatchDescUpscale dispatch{};
	dispatch.commandList = list.get();
	dispatch.color = ffxApiGetResourceDX12(scene, FFX_API_RESOURCE_STATE_COMPUTE_READ);
	dispatch.depth = ffxApiGetResourceDX12(depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
	dispatch.motionVectors = ffxApiGetResourceDX12(motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
	dispatch.output = ffxApiGetResourceDX12(output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
	// Upscaling.dll's conventions for FSR: jitter in render pixels, negated; motion vectors in UV
	// units, so their scale is the render size. The inputs are the lanes' mirrors, sized for the largest
	// render size: FSR reads the frame's top-left renderSize corner of them.
	dispatch.jitterOffset.x = -p.jitterX;
	dispatch.jitterOffset.y = -p.jitterY;
	dispatch.motionVectorScale.x = static_cast<float>(p.renderWidth);
	dispatch.motionVectorScale.y = static_cast<float>(p.renderHeight);
	dispatch.renderSize = { p.renderWidth, p.renderHeight };
	dispatch.upscaleSize = { displayWidth, displayHeight };
	dispatch.enableSharpening = p.sharpness > 0.0f;
	dispatch.sharpness = p.sharpness;
	dispatch.frameTimeDelta = static_cast<float>(reset ? 0.0 : deltaMs);
	dispatch.preExposure = 1.0f;
	dispatch.reset = reset;
	dispatch.cameraNear = p.cameraNear;
	dispatch.cameraFar = p.cameraFar;
	dispatch.cameraFovAngleVertical = p.fovY;
	dispatch.viewSpaceToMetersFactor = 0.01428222656f;
	dispatch.flags = sceneFormat == DXGI_FORMAT_R10G10B10A2_UNORM   ? FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_PQ :
	                 sceneFormat == DXGI_FORMAT_R16G16B16A16_FLOAT ? 0 :
	                                                                 FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;

	const auto rc = FidelityFX::GetSingleton()->DispatchUpscale(dispatch);

	if (queryHeap) {
		list->EndQuery(queryHeap.get(), D3D12_QUERY_TYPE_TIMESTAMP, a_slot * kMarks + kMarkUpscaleEnd);
		written[a_slot] |= (1u << kMarkUpscaleBegin) | (1u << kMarkUpscaleEnd);
	}

	slotPostProcessed[a_slot] = false;
	const bool runSlow = ppReady && p.postProcess.SlowSharpActive();
	const bool runFine = ppReady && p.postProcess.FineSharpActive();
	if (rc == ffx::ReturnCode::Ok && (runSlow || runFine)) {
		if (queryHeap)
			list->EndQuery(queryHeap.get(), D3D12_QUERY_TYPE_TIMESTAMP, a_slot * kMarks + kMarkPostProcessBegin);

		RecordPostProcess(a_slot, depth, output, runSlow, runFine);

		const D3D12_RESOURCE_BARRIER finishInputs[3] = {
			Transition(scene, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
			Transition(depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
			Transition(motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON)
		};
		list->ResourceBarrier(3, finishInputs);

		if (queryHeap) {
			list->EndQuery(queryHeap.get(), D3D12_QUERY_TYPE_TIMESTAMP, a_slot * kMarks + kMarkPostProcessEnd);
			written[a_slot] |= (1u << kMarkPostProcessBegin) | (1u << kMarkPostProcessEnd);
		}
	} else {
		const D3D12_RESOURCE_BARRIER after[4] = {
			Transition(scene, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
			Transition(depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
			Transition(motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
			Transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON)
		};
		list->ResourceBarrier(4, after);
	}

	hr = list->Close();
	if (FAILED(hr)) {
		Fail("closing the upscale list");
		return false;
	}
	if (rc != ffx::ReturnCode::Ok) {
		REX::ERROR("[FSR4] the upscale dispatch failed: {} ({})", ffxm::ReturnCodeName(static_cast<uint32_t>(rc)),
			static_cast<uint32_t>(rc));
		Fail("FSR 4.1 dispatch");
		return false;
	}

	ID3D12CommandList* lists[] = { list.get() };
	queue->ExecuteCommandLists(1, lists);

	if (!loggedFirstDispatch) {
		REX::INFO("[FSR4] first upscale: {}x{} -> {}x{}, jitter ({:.3f}, {:.3f}), sharpness {:.2f}, near {} far {} fovY {:.3f}",
			p.renderWidth, p.renderHeight, displayWidth, displayHeight, -p.jitterX, -p.jitterY, p.sharpness, p.cameraNear,
			p.cameraFar, p.fovY);
		loggedFirstDispatch = true;
	}

	pending[a_slot] = false;
	submitted[a_slot] = true;
	return true;
}

void SecondaryUpscale::RecordPresent(ID3D12GraphicsCommandList* a_list, UINT a_slot, bool a_upscaled,
	ID3D12Resource* a_backBuffer, const IsotopePresentationMapping* a_isotopeMapping,
	const PostProcessSettings* a_postProcess, bool a_useUITiles)
{
	if (!HasFinalMirror() || !a_list || !a_backBuffer || a_slot >= kSlots)
		return;
	auto bridge = CrossAdapterBridge::GetSingleton();
	ID3D12Resource* finished = bridge->Mirror(finalLane, a_slot);
	const bool compositeUi = a_upscaled && Ready();
	const bool useTiles = compositeUi && a_useUITiles && uiTilesBound &&
	                      (isotopeMapped ? mappedTilesPipeline != nullptr : tilesPipeline != nullptr);
	const bool colorActive = a_postProcess && a_postProcess->AnyColorActive();
	const bool displayIsPq = displayFormat == DXGI_FORMAT_R10G10B10A2_UNORM;
	const bool displayIsLinear = displayFormat == DXGI_FORMAT_R16G16B16A16_FLOAT;

	// A native frame does not pass TrySubmit, which collects the slot's previous timestamps; do it
	// here, and drop them if that frame is somehow still running, so two frames never mix.
	if (!a_upscaled) {
		CollectTimings(a_slot);
		written[a_slot] = 0;
	}

	if (queryHeap)
		a_list->EndQuery(queryHeap.get(), D3D12_QUERY_TYPE_TIMESTAMP, a_slot * kMarks + kMarkPresentBegin);

	if (compositeUi && isotopeMapped && mappedPipeline) {
		useHudlessOutput[a_slot] = true;
		const bool usePpOut = slotPostProcessed[a_slot] && ppOutputs[a_slot] != nullptr;
		ID3D12Resource* scene = bridge->Mirror(sceneLane, a_slot);
		ID3D12Resource* output = usePpOut ? ppOutputs[a_slot].get() : outputs[a_slot].get();
		ID3D12Resource* hudlessOut = hudlessOutputs[a_slot].get();
		ID3D12Resource* tileMap = useTiles ? bridge->Mirror(tileMapLane, a_slot) : nullptr;
		ID3D12Resource* tileAtlas = useTiles ? bridge->Mirror(tileAtlasLane, a_slot) : nullptr;

		D3D12_RESOURCE_BARRIER before[6]{};
		UINT beforeCount = 0;
		before[beforeCount++] = Transition(scene, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		if (useTiles) {
			before[beforeCount++] = Transition(tileMap, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			before[beforeCount++] = Transition(tileAtlas, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		} else {
			before[beforeCount++] = Transition(finished, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}
		before[beforeCount++] = Transition(output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		before[beforeCount++] = Transition(composite.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		before[beforeCount++] = Transition(hudlessOut, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		a_list->ResourceBarrier(beforeCount, before);

		ID3D12DescriptorHeap* heaps[] = { descriptors.get() };
		a_list->SetDescriptorHeaps(1, heaps);
		a_list->SetComputeRootSignature(rootSignature.get());
		a_list->SetPipelineState(useTiles ? mappedTilesPipeline.get() : mappedPipeline.get());
		D3D12_GPU_DESCRIPTOR_HANDLE table = descriptors->GetGPUDescriptorHandleForHeapStart();
		table.ptr += static_cast<UINT64>(a_slot * kDescriptorsPerSlot + (usePpOut ? kDescriptorsPerTable : 0u)) * descriptorSize;
		a_list->SetComputeRootDescriptorTable(0, table);
		const BlitConstants constants = MakeBlitConstants(params[a_slot].renderWidth, params[a_slot].renderHeight,
			displayWidth, displayHeight);
		a_list->SetComputeRoot32BitConstants(1, sizeof(BlitConstants) / sizeof(UINT), &constants, 0);
		IsotopePresentationMapping mapping{};
		if (a_isotopeMapping) {
			mapping = *a_isotopeMapping;
		} else {
			mapping.width = displayWidth;
			mapping.height = displayHeight;
			mapping.mode = 3;
			mapping.uiPaperWhiteNits = 250.0f;
			mapping.sceneReferenceWhiteNits = 203.0f;
			mapping.displayPeakNits = 1000.0f;
			mapping.sharedUiEncoded = 0;
			mapping.assumedContent = 1;
			mapping.armorPeakUiRelative = 0.0f;
		}
		a_list->SetComputeRoot32BitConstants(2, sizeof(IsotopePresentationMapping) / sizeof(UINT), &mapping, 0);
		const bool bt2020 = displayIsPq && mapping.mode != 0 && mapping.mode != 4 && mapping.mode != 5;
		float uiMaxPq = 1.0f;
		if (mapping.mode == 3)
			uiMaxPq = EncodePqNits(mapping.uiPaperWhiteNits);
		else if (mapping.mode == 1 || mapping.mode == 2)
			uiMaxPq = EncodePqNits(mapping.sceneReferenceWhiteNits);
		const ColorGradeConstants grade = MakeColorGradeConstants(a_postProcess, true, bt2020, false, uiMaxPq);
		a_list->SetComputeRoot32BitConstants(3, sizeof(ColorGradeConstants) / sizeof(UINT), &grade, 0);
		a_list->Dispatch((displayWidth + 7) / 8, (displayHeight + 7) / 8, 1);

		D3D12_RESOURCE_BARRIER after[7]{};
		UINT afterCount = 0;
		after[afterCount++] = Transition(scene, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
		if (useTiles) {
			after[afterCount++] = Transition(tileMap, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
			after[afterCount++] = Transition(tileAtlas, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
		} else {
			after[afterCount++] = Transition(finished, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
		}
		after[afterCount++] = Transition(output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
		after[afterCount++] = Transition(hudlessOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
		after[afterCount++] = Transition(composite.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		after[afterCount++] = Transition(a_backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
		a_list->ResourceBarrier(afterCount, after);
		a_list->CopyResource(a_backBuffer, composite.get());
		const D3D12_RESOURCE_BARRIER done[2] = {
			Transition(composite.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
			Transition(a_backBuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT)
		};
		a_list->ResourceBarrier(2, done);
	} else if (compositeUi) {
		const bool usePpOut = slotPostProcessed[a_slot] && ppOutputs[a_slot] != nullptr;
		ID3D12Resource* scene = bridge->Mirror(sceneLane, a_slot);
		ID3D12Resource* output = usePpOut ? ppOutputs[a_slot].get() : outputs[a_slot].get();
		ID3D12Resource* hudlessOut = hudlessOutputs[a_slot].get();
		ID3D12Resource* tileMap = useTiles ? bridge->Mirror(tileMapLane, a_slot) : nullptr;
		ID3D12Resource* tileAtlas = useTiles ? bridge->Mirror(tileAtlasLane, a_slot) : nullptr;
		const bool writeHudless = colorActive && hudlessOut != nullptr;
		useHudlessOutput[a_slot] = writeHudless;

		D3D12_RESOURCE_BARRIER before[6]{};
		UINT beforeCount = 0;
		before[beforeCount++] = Transition(scene, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		if (useTiles) {
			before[beforeCount++] = Transition(tileMap, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			before[beforeCount++] = Transition(tileAtlas, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		} else {
			before[beforeCount++] = Transition(finished, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}
		before[beforeCount++] = Transition(output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		before[beforeCount++] = Transition(composite.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		if (writeHudless)
			before[beforeCount++] = Transition(hudlessOut, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		a_list->ResourceBarrier(beforeCount, before);

		ID3D12DescriptorHeap* heaps[] = { descriptors.get() };
		a_list->SetDescriptorHeaps(1, heaps);
		a_list->SetComputeRootSignature(rootSignature.get());
		a_list->SetPipelineState(useTiles ? tilesPipeline.get() : pipeline.get());
		D3D12_GPU_DESCRIPTOR_HANDLE table = descriptors->GetGPUDescriptorHandleForHeapStart();
		table.ptr += static_cast<UINT64>(a_slot * kDescriptorsPerSlot + (usePpOut ? kDescriptorsPerTable : 0u)) * descriptorSize;
		a_list->SetComputeRootDescriptorTable(0, table);
		// The frame's render size, and the scale both GPUs' background is rebuilt with, computed here once
		// so the render GPU's Blit gets the same bits (Upscaling::FillFrameBufferFromScene does the same).
		const BlitConstants constants = MakeBlitConstants(params[a_slot].renderWidth, params[a_slot].renderHeight,
			displayWidth, displayHeight);
		a_list->SetComputeRoot32BitConstants(1, 4, &constants, 0);
		const ColorGradeConstants grade = MakeColorGradeConstants(a_postProcess, writeHudless, displayIsPq, displayIsLinear);
		a_list->SetComputeRoot32BitConstants(3, sizeof(ColorGradeConstants) / sizeof(UINT), &grade, 0);
		a_list->Dispatch((displayWidth + 7) / 8, (displayHeight + 7) / 8, 1);

		D3D12_RESOURCE_BARRIER after[7]{};
		UINT afterCount = 0;
		after[afterCount++] = Transition(scene, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
		if (useTiles) {
			after[afterCount++] = Transition(tileMap, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
			after[afterCount++] = Transition(tileAtlas, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
		} else {
			after[afterCount++] = Transition(finished, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
		}
		after[afterCount++] = Transition(output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
		after[afterCount++] = Transition(composite.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		after[afterCount++] = Transition(a_backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
		if (writeHudless)
			after[afterCount++] = Transition(hudlessOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
		a_list->ResourceBarrier(afterCount, after);
		a_list->CopyResource(a_backBuffer, composite.get());
		const D3D12_RESOURCE_BARRIER done[2] = {
			Transition(composite.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
			Transition(a_backBuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT)
		};
		a_list->ResourceBarrier(2, done);
	} else if (copyPipeline && (displayFormat != sourceFormat || colorActive)) {
		// Rendered natively (menus, loading), not upscalable, or not upscaling at all: convert
		// format and/or apply final color grading so menus/Pip-Boy match gameplay colors.
		useHudlessOutput[a_slot] = false;
		const ColorGradeConstants grade = MakeColorGradeConstants(a_postProcess, false, displayIsPq, displayIsLinear);
		RecordCopyThroughComposite(a_list, a_slot, finished, a_backBuffer, grade);
	} else {
		// Rendered natively (menus, loading) or not upscalable: shown as the render GPU finished it.
		useHudlessOutput[a_slot] = false;
		const D3D12_RESOURCE_BARRIER before[2] = {
			Transition(finished, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
			Transition(a_backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)
		};
		a_list->ResourceBarrier(2, before);
		a_list->CopyResource(a_backBuffer, finished);
		const D3D12_RESOURCE_BARRIER after[2] = {
			Transition(finished, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
			Transition(a_backBuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT)
		};
		a_list->ResourceBarrier(2, after);
	}

	if (queryHeap) {
		a_list->EndQuery(queryHeap.get(), D3D12_QUERY_TYPE_TIMESTAMP, a_slot * kMarks + kMarkPresentEnd);
		written[a_slot] |= (1u << kMarkPresentBegin) | (1u << kMarkPresentEnd);
		if (compositeUi)
			written[a_slot] |= 1u << 31;  // the present marks time a composite, not a plain copy
		a_list->ResolveQueryData(queryHeap.get(), D3D12_QUERY_TYPE_TIMESTAMP, a_slot * kMarks, kMarks, readback.get(),
			sizeof(UINT64) * a_slot * kMarks);
	}
}

void SecondaryUpscale::RecordCopyThroughComposite(ID3D12GraphicsCommandList* a_list, UINT a_slot,
	ID3D12Resource* a_finished, ID3D12Resource* a_backBuffer, const ColorGradeConstants& a_grade)
{
	// A swap-chain buffer is a render target, not a UAV, so the shader writes the composite and the
	// copy engine moves it (same format) into the back buffer.
	const D3D12_RESOURCE_BARRIER before[2] = {
		Transition(a_finished, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
		Transition(composite.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
	};
	a_list->ResourceBarrier(2, before);

	ID3D12DescriptorHeap* heaps[] = { descriptors.get() };
	a_list->SetDescriptorHeaps(1, heaps);
	a_list->SetComputeRootSignature(rootSignature.get());
	a_list->SetPipelineState(copyPipeline.get());
	D3D12_GPU_DESCRIPTOR_HANDLE table = descriptors->GetGPUDescriptorHandleForHeapStart();
	table.ptr += static_cast<UINT64>(a_slot * kDescriptorsPerSlot) * descriptorSize;
	a_list->SetComputeRootDescriptorTable(0, table);
	a_list->SetComputeRoot32BitConstants(3, sizeof(ColorGradeConstants) / sizeof(UINT), &a_grade, 0);
	a_list->Dispatch((displayWidth + 7) / 8, (displayHeight + 7) / 8, 1);

	const D3D12_RESOURCE_BARRIER after[3] = {
		Transition(a_finished, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
		Transition(composite.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
		Transition(a_backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)
	};
	a_list->ResourceBarrier(3, after);
	a_list->CopyResource(a_backBuffer, composite.get());
	const D3D12_RESOURCE_BARRIER done[2] = {
		Transition(composite.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
		Transition(a_backBuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT)
	};
	a_list->ResourceBarrier(2, done);
}

ID3D12Resource* SecondaryUpscale::Output(UINT a_slot) const noexcept
{
	if (a_slot >= kSlots)
		return nullptr;
	if (useHudlessOutput[a_slot] && hudlessOutputs[a_slot])
		return hudlessOutputs[a_slot].get();
	return (slotPostProcessed[a_slot] && ppOutputs[a_slot]) ? ppOutputs[a_slot].get() : outputs[a_slot].get();
}

void SecondaryUpscale::EndFrame(UINT a_slot, bool a_upscaled)
{
	if (a_slot >= kSlots)
		return;
	pending[a_slot] = false;
	submitted[a_slot] = false;
	lastFrameUpscaled = a_upscaled;
	if (!planned)
		return;
	if (a_upscaled)
		++statUpscaled;
	else
		++statNative;
}

void SecondaryUpscale::CollectTimings(UINT a_slot)
{
	if (!queryHeap || !readbackMapped || !written[a_slot])
		return;
	if (!CrossAdapterBridge::GetSingleton()->DisplayListDone(a_slot))
		return;  // keep the marks for the next try

	const UINT marks = written[a_slot];
	written[a_slot] = 0;
	const UINT64* ticks = readbackMapped + static_cast<size_t>(a_slot) * kMarks;

	const auto span = [&](UINT a_begin, UINT a_end, Average& a_stat) {
		if ((marks & (1u << a_begin)) && (marks & (1u << a_end)) && ticks[a_end] >= ticks[a_begin])
			a_stat.Add(static_cast<double>(ticks[a_end] - ticks[a_begin]) * timestampToMs);
	};
	span(kMarkUpscaleBegin, kMarkUpscaleEnd, statUpscale);
	span(kMarkPostProcessBegin, kMarkPostProcessEnd, statPostProcess);
	if (marks & (1u << 31))
		span(kMarkPresentBegin, kMarkPresentEnd, statComposite);
}

void SecondaryUpscale::LogStats()
{
	if (!planned)
		return;
	static const LONGLONG tenSeconds = [] {
		LARGE_INTEGER f{};
		QueryPerformanceFrequency(&f);
		return 10 * f.QuadPart;
	}();
	LARGE_INTEGER now{};
	QueryPerformanceCounter(&now);
	if (now.QuadPart - statLastLog.QuadPart < tenSeconds)
		return;
	statLastLog = now;

	const std::string ppNote = statPostProcess.count ?
	                               std::format(" | post-process avg {:.2f} ms max {:.2f} ms", statPostProcess.Mean(),
									   statPostProcess.max) :
	                               std::string{};
	REX::INFO("[FSR4] {}x{} -> {}x{}: {} frames upscaled, {} at full resolution, {} history resets | FSR {} on the display GPU "
			  "avg {:.2f} ms max {:.2f} ms{} | UI composite + copy avg {:.2f} ms max {:.2f} ms{}",
		lastRenderWidth ? lastRenderWidth : renderWidth, lastRenderWidth ? lastRenderHeight : renderHeight, displayWidth,
		displayHeight, statUpscaled, statNative, statResets,
		FidelityFX::GetSingleton()->upscalerProvider, statUpscale.Mean(), statUpscale.max, ppNote, statComposite.Mean(),
		statComposite.max, failed ? " | OFF (see the CRITICAL line above)" : "");
	statUpscale = {};
	statPostProcess = {};
	statComposite = {};
	statUpscaled = 0;
	statNative = 0;
	statResets = 0;
}

bool SecondaryUpscale::CreatePostProcessComputePipeline(const char* a_entry, winrt::com_ptr<ID3D12PipelineState>& a_pipeline)
{
	const std::string displayW = std::to_string(displayWidth);
	const std::string displayH = std::to_string(displayHeight);
	const D3D_SHADER_MACRO defines[] = { { "DISPLAY_WIDTH", displayW.c_str() }, { "DISPLAY_HEIGHT", displayH.c_str() },
		{ nullptr, nullptr } };

	winrt::com_ptr<ID3DBlob> shader;
	winrt::com_ptr<ID3DBlob> errors;
	HRESULT hr = D3DCompileFromFile(kPostProcessShaderPath, defines, D3D_COMPILE_STANDARD_FILE_INCLUDE, a_entry, "cs_5_0",
		D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, shader.put(), errors.put());
	if (FAILED(hr)) {
		if (errors)
			REX::ERROR("[PostProcess] {}", static_cast<const char*>(errors->GetBufferPointer()));
		REX::ERROR("[PostProcess] compiling PostProcessCS.hlsl ({}) failed (hr={:#010x})", a_entry, static_cast<std::uint32_t>(hr));
		return false;
	}

	D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
	pipelineDesc.pRootSignature = ppRootSignature.get();
	pipelineDesc.CS = { shader->GetBufferPointer(), shader->GetBufferSize() };
	hr = device->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(a_pipeline.put()));
	if (FAILED(hr)) {
		REX::ERROR("[PostProcess] CreateComputePipelineState ({}) failed (hr={:#010x})", a_entry, static_cast<std::uint32_t>(hr));
		return false;
	}
	return true;
}

bool SecondaryUpscale::CreatePostProcessScratch()
{
	ppScratchA = nullptr;
	for (auto& ppOut : ppOutputs)
		ppOut = nullptr;
	slotPostProcessed = {};

	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = displayWidth;
	desc.Height = displayHeight;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = sceneFormat;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	D3D12_HEAP_PROPERTIES defaultHeap{};
	defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

	HRESULT hr = device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
		nullptr, IID_PPV_ARGS(ppScratchA.put()));
	if (FAILED(hr)) {
		REX::ERROR("[PostProcess] CreateCommittedResource(scratch A) failed (hr={:#010x})", static_cast<std::uint32_t>(hr));
		return false;
	}
	ppScratchA->SetName(L"FG-GPU1 PostProcess scratch A");

	for (UINT slot = 0; slot < Slots(); ++slot) {
		hr = device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
			nullptr, IID_PPV_ARGS(ppOutputs[slot].put()));
		if (FAILED(hr)) {
			ppScratchA = nullptr;
			for (auto& ppOut : ppOutputs)
				ppOut = nullptr;
			REX::ERROR("[PostProcess] CreateCommittedResource(ppOutput slot {}) failed (hr={:#010x})", slot,
				static_cast<std::uint32_t>(hr));
			return false;
		}
		ppOutputs[slot]->SetName(L"FG-GPU1 PostProcess output");
	}
	return true;
}

bool SecondaryUpscale::CreatePostProcessPipeline()
{
	D3D12_DESCRIPTOR_RANGE ranges[2]{};
	ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	ranges[0].NumDescriptors = 2;  // t0, t1
	ranges[0].OffsetInDescriptorsFromTableStart = 0;
	ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	ranges[1].NumDescriptors = 1;  // u0
	ranges[1].OffsetInDescriptorsFromTableStart = 2;

	D3D12_ROOT_PARAMETER paramsDesc[2]{};
	paramsDesc[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	paramsDesc[0].DescriptorTable.NumDescriptorRanges = 2;
	paramsDesc[0].DescriptorTable.pDescriptorRanges = ranges;
	paramsDesc[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	paramsDesc[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	paramsDesc[1].Constants.ShaderRegister = 0;
	paramsDesc[1].Constants.Num32BitValues = sizeof(PostProcessConstants) / sizeof(UINT);
	paramsDesc[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

	D3D12_ROOT_SIGNATURE_DESC rootDesc{};
	rootDesc.NumParameters = 2;
	rootDesc.pParameters = paramsDesc;

	winrt::com_ptr<ID3DBlob> serialized;
	winrt::com_ptr<ID3DBlob> rootErrors;
	HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), rootErrors.put());
	if (FAILED(hr)) {
		REX::ERROR("[PostProcess] D3D12SerializeRootSignature failed (hr={:#010x})", static_cast<std::uint32_t>(hr));
		return false;
	}
	hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
		IID_PPV_ARGS(ppRootSignature.put()));
	if (FAILED(hr)) {
		REX::ERROR("[PostProcess] CreateRootSignature failed (hr={:#010x})", static_cast<std::uint32_t>(hr));
		return false;
	}

	if (!CreatePostProcessComputePipeline("SlowSharpH", ppSlowSharpH) ||
		!CreatePostProcessComputePipeline("SlowSharpV", ppSlowSharpV) ||
		!CreatePostProcessComputePipeline("FineSharp", ppFineSharp)) {
		return false;
	}

	D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	heapDesc.NumDescriptors = kSlots * kPpTablesPerSlot * kPpDescriptorsPerTable;
	heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	hr = device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(ppDescriptors.put()));
	if (FAILED(hr)) {
		REX::ERROR("[PostProcess] CreateDescriptorHeap failed (hr={:#010x})", static_cast<std::uint32_t>(hr));
		return false;
	}

	if (!CreatePostProcessScratch())
		return false;

	REX::INFO("[PostProcess] secondary-GPU sharpening pipelines ready (SlowSharp + FineSharp, {}x{})", displayWidth, displayHeight);
	return true;
}

bool SecondaryUpscale::WritePostProcessDescriptors()
{
	if (!ppDescriptors || !ppScratchA)
		return false;
	auto bridge = CrossAdapterBridge::GetSingleton();

	const auto writeTable = [&](UINT a_slot, UINT a_table, ID3D12Resource* a_t0, ID3D12Resource* a_t1, ID3D12Resource* a_u0) {
		D3D12_CPU_DESCRIPTOR_HANDLE handle = ppDescriptors->GetCPUDescriptorHandleForHeapStart();
		handle.ptr += static_cast<SIZE_T>((a_slot * kPpTablesPerSlot + a_table) * kPpDescriptorsPerTable) * descriptorSize;

		const auto writeSrv = [&](ID3D12Resource* a_res, DXGI_FORMAT a_fallbackFormat) {
			D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = a_res ? a_res->GetDesc().Format : a_fallbackFormat;
			srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv.Texture2D.MipLevels = 1;
			device->CreateShaderResourceView(a_res, &srv, handle);
			handle.ptr += descriptorSize;
		};

		writeSrv(a_t0, sceneFormat);
		writeSrv(a_t1, sceneFormat);

		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = a_u0->GetDesc().Format;
		uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device->CreateUnorderedAccessView(a_u0, nullptr, &uav, handle);
	};

	for (UINT slot = 0; slot < Slots(); ++slot) {
		ID3D12Resource* output = outputs[slot].get();
		ID3D12Resource* ppOut = ppOutputs[slot].get();
		ID3D12Resource* depth = bridge->Mirror(depthLane, slot);
		if (!output || !ppOut || !depth)
			return false;
		writeTable(slot, kPpTableSlowH, output, nullptr, ppScratchA.get());
		writeTable(slot, kPpTableSlowV, ppScratchA.get(), output, ppOut);
		writeTable(slot, kPpTableFineFromScratchB, ppOut, depth, output);
		writeTable(slot, kPpTableFineFromOutput, output, depth, ppOut);
	}
	return true;
}

SecondaryUpscale::ColorGradeConstants SecondaryUpscale::MakeColorGradeConstants(const PostProcessSettings* a_postProcess,
	bool a_writeHudless, bool a_bt2020, bool a_linearHdr, float a_uiMaxPq) const noexcept
{
	ColorGradeConstants grade{};
	if (a_postProcess && a_postProcess->enabled) {
		grade.vibrance = std::clamp(a_postProcess->vibrance, -1.0f, 1.0f);
		grade.saturation = std::clamp(a_postProcess->saturation, -1.0f, 1.0f);
	}
	if (a_writeHudless)
		grade.flags |= 1u;
	if (a_bt2020)
		grade.flags |= 2u;
	if (a_linearHdr)
		grade.flags |= 4u;
	grade.uiMaxPq = a_uiMaxPq;
	return grade;
}

void SecondaryUpscale::RecordPostProcess(UINT a_slot, ID3D12Resource* /*a_depth*/, ID3D12Resource* a_output,
	bool a_runSlow, bool a_runFine)
{
	const auto& p = params[a_slot];
	const auto& pp = p.postProcess;

	PostProcessConstants constants{};
	constants.renderWidth = p.renderWidth;
	constants.renderHeight = p.renderHeight;
	constants.depthScaleX = static_cast<float>(p.renderWidth) / static_cast<float>(displayWidth);
	constants.depthScaleY = static_cast<float>(p.renderHeight) / static_cast<float>(displayHeight);
	constants.cameraNear = p.cameraNear;
	constants.cameraFar = p.cameraFar;
	constants.slowSharpIntensity = std::clamp(pp.slowSharpIntensity, 0.0f, 2.0f);
	constants.slowSharpThreshold = std::clamp(pp.slowSharpThreshold, 0.01f, 0.5f);
	constants.slowSharpRadius = std::clamp(pp.slowSharpRadius, 1, 16);
	constants.fineSharpStrength = std::clamp(pp.fineSharpStrength, 0.0f, 1.5f);
	constants.flags = (pp.fineSharpDepthMask ? 1u : 0u) | (pp.fineSharpLocalContrast ? 2u : 0u) |
	                  (pp.fineSharpLumaOnly ? 4u : 0u);
	constants.colorSpace = sceneFormat == DXGI_FORMAT_R16G16B16A16_FLOAT ? 2u :
	                       sceneFormat == DXGI_FORMAT_R10G10B10A2_UNORM  ? 1u :
	                                                                       0u;

	const auto tableHandle = [&](UINT a_table) {
		D3D12_GPU_DESCRIPTOR_HANDLE h = ppDescriptors->GetGPUDescriptorHandleForHeapStart();
		h.ptr += static_cast<UINT64>((a_slot * kPpTablesPerSlot + a_table) * kPpDescriptorsPerTable) * descriptorSize;
		return h;
	};

	ID3D12DescriptorHeap* heaps[] = { ppDescriptors.get() };
	list->SetDescriptorHeaps(1, heaps);
	list->SetComputeRootSignature(ppRootSignature.get());
	list->SetComputeRoot32BitConstants(1, sizeof(PostProcessConstants) / sizeof(UINT), &constants, 0);

	ID3D12Resource* ppOut = ppOutputs[a_slot].get();

	if (a_runSlow && a_runFine) {
		// SlowSharp (outputs -> ppScratchA -> ppOutputs[slot]) -> FineSharp (ppOutputs[slot] + depth -> outputs).
		const D3D12_RESOURCE_BARRIER b1[2] = {
			Transition(a_output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			Transition(ppScratchA.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
		};
		list->ResourceBarrier(2, b1);

		list->SetPipelineState(ppSlowSharpH.get());
		list->SetComputeRootDescriptorTable(0, tableHandle(kPpTableSlowH));
		list->Dispatch((displayWidth + 63) / 64, (displayHeight + 3) / 4, 1);

		const D3D12_RESOURCE_BARRIER b2[2] = {
			Transition(ppScratchA.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			Transition(ppOut, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
		};
		list->ResourceBarrier(2, b2);

		list->SetPipelineState(ppSlowSharpV.get());
		list->SetComputeRootDescriptorTable(0, tableHandle(kPpTableSlowV));
		list->Dispatch((displayWidth + 7) / 8, (displayHeight + 31) / 32, 1);

		const D3D12_RESOURCE_BARRIER b3[3] = {
			Transition(ppScratchA.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
			Transition(ppOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			Transition(a_output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
		};
		list->ResourceBarrier(3, b3);

		list->SetPipelineState(ppFineSharp.get());
		list->SetComputeRootDescriptorTable(0, tableHandle(kPpTableFineFromScratchB));
		list->Dispatch((displayWidth + 7) / 8, (displayHeight + 7) / 8, 1);

		const D3D12_RESOURCE_BARRIER b4[2] = {
			Transition(ppOut, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
			Transition(a_output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON)
		};
		list->ResourceBarrier(2, b4);
		slotPostProcessed[a_slot] = false;
	} else if (a_runSlow) {
		// SlowSharp only: outputs -> ppScratchA -> ppOutputs[slot]. Composite/FG reads ppOutputs[slot] directly (no 66 MB copy).
		const D3D12_RESOURCE_BARRIER b1[2] = {
			Transition(a_output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			Transition(ppScratchA.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
		};
		list->ResourceBarrier(2, b1);

		list->SetPipelineState(ppSlowSharpH.get());
		list->SetComputeRootDescriptorTable(0, tableHandle(kPpTableSlowH));
		list->Dispatch((displayWidth + 63) / 64, (displayHeight + 3) / 4, 1);

		const D3D12_RESOURCE_BARRIER b2[2] = {
			Transition(ppScratchA.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			Transition(ppOut, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
		};
		list->ResourceBarrier(2, b2);

		list->SetPipelineState(ppSlowSharpV.get());
		list->SetComputeRootDescriptorTable(0, tableHandle(kPpTableSlowV));
		list->Dispatch((displayWidth + 7) / 8, (displayHeight + 31) / 32, 1);

		const D3D12_RESOURCE_BARRIER b3[3] = {
			Transition(ppScratchA.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
			Transition(ppOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
			Transition(a_output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON)
		};
		list->ResourceBarrier(3, b3);
		slotPostProcessed[a_slot] = true;
	} else if (a_runFine) {
		// FineSharp only: outputs + depth -> ppOutputs[slot]. Composite/FG reads ppOutputs[slot] directly (no 66 MB copy).
		const D3D12_RESOURCE_BARRIER b1[2] = {
			Transition(a_output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			Transition(ppOut, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
		};
		list->ResourceBarrier(2, b1);

		list->SetPipelineState(ppFineSharp.get());
		list->SetComputeRootDescriptorTable(0, tableHandle(kPpTableFineFromOutput));
		list->Dispatch((displayWidth + 7) / 8, (displayHeight + 7) / 8, 1);

		const D3D12_RESOURCE_BARRIER b2[2] = {
			Transition(ppOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
			Transition(a_output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON)
		};
		list->ResourceBarrier(2, b2);
		slotPostProcessed[a_slot] = true;
	}
}

// ---------------------------------------------------------------------------------------
// The upscaler calls these every frame; see up::Upscaling::SecondaryGPU. (They were
// AAAFrameGeneration.dll's exports for Upscaling.dll; now both are in one DLL.)

extern "C" bool FGGPU1_SecondaryUpscalerReady(uint32_t a_renderWidth, uint32_t a_renderHeight)
{
	return SecondaryUpscale::GetSingleton()->ReadyFor(a_renderWidth, a_renderHeight);
}

extern "C" void FGGPU1_SetSecondaryUpscale(bool a_active, uint32_t a_renderWidth,
	uint32_t a_renderHeight, float a_jitterX, float a_jitterY, float a_sharpness)
{
	auto& frame = Upscaling::GetSingleton()->externalFrame;
	frame.valid = true;
	frame.active = a_active;
	frame.width = a_renderWidth;
	frame.height = a_renderHeight;
	frame.jitterX = a_jitterX;
	frame.jitterY = a_jitterY;
	frame.sharpness = a_sharpness;
	frame.captured = false;
}

extern "C" void FGGPU1_RequestSettingsReload() noexcept
{
	Upscaling::GetSingleton()->RequestSettingsReload();
}
