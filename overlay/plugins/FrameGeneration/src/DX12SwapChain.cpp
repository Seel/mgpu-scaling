#include "DX12SwapChain.h"

#include <dxgi1_6.h>

#include <algorithm>
#include <format>

#include "CrossAdapterBridge.h"
#include "FidelityFX.h"
#include "GameThreadTime.h"
#include "SecondaryUpscale.h"
#include "Streamline.h"
#include "SystemCheck.h"
#include "UICompositor.h"
#include "UITiles.h"
#include "Upscaling.h"
#include "XeSSFG.h"

extern bool enbLoaded;

[[nodiscard]] static RE::BSGraphics::State* State_GetSingleton()
{
	REL::Relocation<RE::BSGraphics::State*> singleton{ REL::ID({ 600795, 2704621, 2704621 }) };
	return singleton.get();
}

[[nodiscard]] static RE::BSGraphics::RenderTargetManager* RenderTargetManager_GetSingleton()
{
	REL::Relocation<RE::BSGraphics::RenderTargetManager*> singleton{ REL::ID({ 1508457, 2666735, 2666735 }) };
	return singleton.get();
}

void DX12SwapChain::CreateD3D12Device(IDXGIAdapter* a_adapter)
{
	DX::ThrowIfFailed(D3D12CreateDevice(a_adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d3d12Device)));
	REX::INFO("[FG] D3D12 device created");
}

void DX12SwapChain::CreateD3D12DevicesSecondaryGPU(IDXGIAdapter* a_gameAdapter, HWND a_window)
{
	auto upscaling = Upscaling::GetSingleton();
	auto bridge = CrossAdapterBridge::GetSingleton();

	const auto fallBack = [&](const char* a_reason) {
		REX::ERROR("[FG-GPU1] {}; running frame generation on the game's GPU instead", a_reason);
		bridge->Shutdown();
		interopDevice = nullptr;
		d3d12Device = nullptr;
		secondaryGPU = false;
		CreateD3D12Device(a_gameAdapter);
	};

	REX::INFO("[FG-GPU1] game renders on \"{}\"", CrossAdapterBridge::AdapterName(a_gameAdapter));

	auto secondary = CrossAdapterBridge::SelectSecondaryAdapter(a_gameAdapter, a_window, upscaling->settings.secondaryGPUName);
	if (!secondary)
		return fallBack("no secondary GPU selected");

	HRESULT hr = D3D12CreateDevice(a_gameAdapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(interopDevice.put()));
	if (FAILED(hr))
		return fallBack("D3D12CreateDevice on the game's GPU failed");

	hr = D3D12CreateDevice(secondary.get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(d3d12Device.put()));
	if (FAILED(hr))
		return fallBack("D3D12CreateDevice on the secondary GPU failed");

	if (!bridge->Initialize(interopDevice.get(), d3d12Device.get(), d3d11Device.get(), d3d11Context.get(),
			upscaling->settings.asyncUnpack, frameSlots, upscaling->settings.directGpuCopy,
			upscaling->settings.directGpuCopyRoute == 1))
		return fallBack("cross-adapter bridge initialisation failed");

	secondaryGPU = true;
	REX::INFO("[FG-GPU1] interop device on \"{}\", frame generation + present on \"{}\"",
		CrossAdapterBridge::AdapterName(a_gameAdapter), CrossAdapterBridge::AdapterName(secondary.get()));
}

void DX12SwapChain::CreateD3D12CommandQueues()
{
	D3D12_COMMAND_QUEUE_DESC queueDesc = {};
	queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
	queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
	queueDesc.NodeMask = 0;

	DX::ThrowIfFailed(d3d12Device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&commandQueue)));

	for (UINT i = 0; i < frameSlots; i++) {
		DX::ThrowIfFailed(d3d12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&commandAllocators[i])));
		DX::ThrowIfFailed(d3d12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, commandAllocators[i].get(), nullptr, IID_PPV_ARGS(&commandLists[i])));
		commandLists[i]->Close();
	}
	if (secondaryGPU)
		CrossAdapterBridge::GetSingleton()->SetDisplayQueue(commandQueue.get());
	REX::INFO("[FG] D3D12 command queues created");
}

void DX12SwapChain::TransferEarlyLanes(CrossAdapterBridge::LaneTiming a_timing)
{
	auto upscaling = Upscaling::GetSingleton();
	auto bridge = CrossAdapterBridge::GetSingleton();
	if (!secondaryGPU || bridge->Exiting() || !bridge->IsActive() || !upscaling->settings.earlyTransfer)
		return;
	if (!d3d11Context || !d3d11Fence || !d3d12Fence || !bridge->HasLanes(a_timing))
		return;
	// The render size of this frame's render-resolution lanes, before the frame's first transfer fixes it.
	upscaling->LatchLaneExtent();

	if (transferThread.Running()) {
		// D3D11 signal stays on the game thread; the D3D12 copy-queue submissions run on TransferThread.
		if (FAILED(d3d11Context->Signal(d3d11Fence.get(), ++fenceValue)))
			return;
		TransferThread::Work work;
		work.kind = TransferThread::Kind::kGroup;
		work.slot = frameIndex;
		work.producerValue = fenceValue;
		work.timing = a_timing;
		work.extentWidth = upscaling->extentWidth;
		work.extentHeight = upscaling->extentHeight;
		work.earlyUnpack = upscaling->settings.earlyUnpack;
		transferThread.Push(work);
		return;
	}

	const auto bridgeLock = bridge->LockFrame();  // OnProcessExit waits for this
	if (!bridge->IsActive())
		return;
	bridge->SetFrameExtent(upscaling->extentWidth, upscaling->extentHeight);

	// The D3D11 signal orders the copy after the game's work that produced these lanes.
	if (FAILED(d3d11Context->Signal(d3d11Fence.get(), ++fenceValue)))
		return;
	if (FAILED(bridge->TransferGroup(d3d12Fence.get(), fenceValue, frameIndex, a_timing)))
		return;

	// bEarlyUnpack: queue the display GPU's read of these lanes now too, so it starts as soon as
	// they land instead of when Present is called. Present then reads only the finished frame.
	// With the display thread it queues the read, in turn with everything else for the display GPU.
	if (upscaling->settings.earlyUnpack && bridge->IsAsyncUnpack()) {
		const UINT64 frame = bridge->SlotFrame(frameIndex);
		if (displayThread.Running()) {
			DisplayThread::Work work;
			work.kind = DisplayThread::Kind::kEarlyUnpack;
			work.slot = frameIndex;
			work.bridgeFrame = frame;
			work.timing = a_timing;
			displayThread.Push(work);
		} else {
			bridge->UnpackGroup(frameIndex, frame, a_timing);
		}
	}
}

void DX12SwapChain::StartUpscale(UINT a_slot)
{
	if (CrossAdapterBridge::GetSingleton()->Exiting())
		return;
	if (transferThread.Running()) {
		// Forward through TransferThread so kUpscale stays strictly ordered after kGroup's kEarlyUnpack.
		TransferThread::Work work;
		work.kind = TransferThread::Kind::kUpscale;
		work.slot = a_slot;
		transferThread.Push(work);
	} else if (displayThread.Running()) {
		DisplayThread::Work work;
		work.kind = DisplayThread::Kind::kUpscale;
		work.slot = a_slot;
		displayThread.Push(work);
	} else {
		SecondaryUpscale::GetSingleton()->Submit(a_slot);
	}
}

void DX12SwapChain::RunTransferWork(TransferThread::Work& a_work)
{
	auto bridge = CrossAdapterBridge::GetSingleton();
	switch (a_work.kind) {
	case TransferThread::Kind::kGroup:
		{
			bool ok = false;
			UINT64 frame = 0;
			{
				const auto bridgeLock = bridge->LockFrame();  // OnProcessExit waits for this
				if (bridge->IsActive()) {
					bridge->SetFrameExtent(a_work.extentWidth, a_work.extentHeight);
					ok = SUCCEEDED(bridge->TransferGroup(d3d12Fence.get(), a_work.producerValue, a_work.slot, a_work.timing));
					if (ok)
						frame = bridge->SlotFrame(a_work.slot);
				}
			}
			if (ok && a_work.earlyUnpack && bridge->IsAsyncUnpack()) {
				DisplayThread::Work dw;
				dw.kind = DisplayThread::Kind::kEarlyUnpack;
				dw.slot = a_work.slot;
				dw.bridgeFrame = frame;
				dw.timing = a_work.timing;
				displayThread.Push(dw);
			}
			break;
		}
	case TransferThread::Kind::kUpscale:
		{
			DisplayThread::Work dw;
			dw.kind = DisplayThread::Kind::kUpscale;
			dw.slot = a_work.slot;
			displayThread.Push(dw);
			break;
		}
	case TransferThread::Kind::kFrame:
		{
			if (a_work.packet.crossAdapter) {
				const auto bridgeLock = bridge->LockFrame();  // OnProcessExit waits for this
				if (bridge->IsActive()) {
					bridge->SetFrameExtent(a_work.packet.extentWidth, a_work.packet.extentHeight);
					a_work.packet.transferred = SUCCEEDED(bridge->Transfer(
						d3d12Fence.get(), a_work.packet.d3d11FenceValue, a_work.packet.slot, a_work.packet.presentQpc,
						a_work.packet.skipLaneMask));
					a_work.packet.bridgeFrame = bridge->SlotFrame(a_work.packet.slot);
				}
			}
			displayThread.EnqueueAcquiredFrame(a_work.packet);
			// LogStats after handing the frame to DisplayThread so the 10 s log formatting stays off the frame's critical path.
			if (a_work.packet.crossAdapter)
				bridge->LogStats();
			break;
		}
	}
}

void DX12SwapChain::RunDisplayWork(DisplayThread::Work& a_work)
{
	auto bridge = CrossAdapterBridge::GetSingleton();
	switch (a_work.kind) {
	case DisplayThread::Kind::kEarlyUnpack:
		{
			const auto bridgeLock = bridge->LockFrame();  // OnProcessExit waits for this
			bridge->UnpackGroup(a_work.slot, a_work.bridgeFrame, a_work.timing);
			break;
		}
	case DisplayThread::Kind::kUpscale:
		// Reads only the lanes' mirrors, which stay until the process ends: no lock.
		SecondaryUpscale::GetSingleton()->Submit(a_work.slot);
		break;
	case DisplayThread::Kind::kFrame:
		PresentDisplaySide(a_work.packet);
		break;
	}
}

namespace
{
	// CrossAdapterBridge's exit callback: stop TransferThread first (so nothing pushes new work to
	// DisplayThread), then DisplayThread (drops unstarted frames; an in-progress FFX Present gets up to 2 s).
	CrossAdapterBridge::ExitWorkers StopDisplayThreadForExit() noexcept
	{
		auto* sc = DX12SwapChain::GetSingleton();
		CrossAdapterBridge::ExitWorkers workers;
		workers.transferStopped = sc->transferThread.Stop(2000, true);
		workers.displayStopped = sc->displayThread.Stop(2000, true);
		return workers;
	}
}

void DX12SwapChain::StartDisplayThread()
{
	auto upscaling = Upscaling::GetSingleton();
	if (displayThreadChecked || !upscaling->setupBuffers)
		return;  // after setup: the lanes and FSR 4.1's bindings are created by then, never again
	displayThreadChecked = true;
	// Single-GPU mode presents from the game thread (its display side shares the game's GPU and the D3D12
	// device with the interop), and so do DLSS-G and XeSS-FG.
	if (!secondaryGPU)
		return;
	if (!upscaling->settings.displayThread) {
		REX::INFO("[FG-GPU1] no display thread: bDisplayThread = 0 in MGPUScaling.ini (test switch); FFX's Present runs on "
				  "the game thread");
		return;
	}

	auto bridge = CrossAdapterBridge::GetSingleton();
	const char* why = nullptr;
	if (!bridge->IsActive())
		why = "the cross-adapter transport is down";
	else if (upscaling->activeFrameGenType != Upscaling::FrameGenType::kFSR3)
		why = "it needs FSR3 frame generation (iFrameGenType = 0)";
	else if (frameSlots < 2 || !swapChain)
		why = "the swap chain is not set up";
	if (why) {
		REX::WARN("[FG-GPU1] no display thread: {}; frames are presented from the game thread", why);
		return;
	}

	// Frames in flight on the display side: one less than the slots, so a slot is free again before
	// the game thread starts the frame that reuses it.
	if (!displayThread.Start(frameSlots - 1))
		return;
	transferThread.Start();
	bridge->SetDisplayThread(true);
	// At process exit the worker threads finish and end before Windows stops the other threads (and,
	// with bDirectGPUCopy, before the VRAM blocks are released).
	bridge->SetExitCallback(&StopDisplayThreadForExit);
	if (!bridge->HookProcessExit())
		REX::INFO("[FG-GPU1] display thread: no process-exit hook on this Windows build; Windows ends it with the game");
}

void DX12SwapChain::CreateSwapChain(IDXGIFactory5* a_dxgiFactory, DXGI_SWAP_CHAIN_DESC a_swapChainDesc)
{
	swapChainWindowed = (a_swapChainDesc.Windowed != FALSE);
	swapChainDesc = {};
	swapChainDesc.BufferCount = frameSlots;
	swapChainDesc.Width = a_swapChainDesc.BufferDesc.Width;
	swapChainDesc.Height = a_swapChainDesc.BufferDesc.Height;
	swapChainDesc.Format = a_swapChainDesc.BufferDesc.Format;
	swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	swapChainDesc.SampleDesc.Count = 1;

	BOOL allowTearing = FALSE;
	DX::ThrowIfFailed(a_dxgiFactory->CheckFeatureSupport(
		DXGI_FEATURE_PRESENT_ALLOW_TEARING,
		&allowTearing,
		sizeof(allowTearing)
	));

	swapChainDesc.Flags = allowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

	auto upscaling = Upscaling::GetSingleton();

	if (upscaling->activeFrameGenType == Upscaling::FrameGenType::kDLSSG) {
		CreateSwapChainDLSSG(a_dxgiFactory, a_swapChainDesc);
	} else if (upscaling->activeFrameGenType == Upscaling::FrameGenType::kXeSSFG) {
		if (!CreateSwapChainXeSS(a_dxgiFactory, a_swapChainDesc)) {
			REX::WARN("[FG] XeSS-FG swap chain failed, falling back to FSR3");
			upscaling->activeFrameGenType = Upscaling::FrameGenType::kFSR3;
			CreateSwapChainFSR3(a_dxgiFactory, a_swapChainDesc);
		}
	} else {
		CreateSwapChainFSR3(a_dxgiFactory, a_swapChainDesc);
	}

	for (UINT slot = 0; slot < frameSlots; ++slot)
		DX::ThrowIfFailed(swapChain->GetBuffer(slot, IID_PPV_ARGS(&swapChainBuffers[slot])));

	frameIndex = swapChain->GetCurrentBackBufferIndex();

	// What this plugin copies into is the back buffers, so their format decides. (GetDesc1 cannot
	// tell: ReShade reports the format the game asked for when an add-on such as AutoHDR changed it.)
	const DXGI_FORMAT bufferFormat = swapChainBuffers[0]->GetDesc().Format;
	if (displayFormat != DXGI_FORMAT_UNKNOWN && displayFormat != bufferFormat)
		REX::CRITICAL("[FG] frame generation was set up for format {}, but the back buffers are format {}; generated frames "
					  "may be wrong",
			static_cast<int>(displayFormat), static_cast<int>(bufferFormat));
	displayFormat = bufferFormat;
	if (displayFormat != swapChainDesc.Format)
		REX::INFO("[FG] back buffers: format {}, the game renders format {}", static_cast<int>(displayFormat),
			static_cast<int>(swapChainDesc.Format));
	// Single-GPU mode: the game's finished frame cannot be copied into back buffers of another format
	// (an HDR add-on changed them); the conversion pass second-GPU mode uses runs on this GPU instead.
	// Its frames are bound in CreateInterop. Without it the plain copy stays, and the picture is wrong.
	if (displayFormat != swapChainDesc.Format && !secondaryGPU && swapChain) {
		const bool converting = SecondaryUpscale::GetSingleton()->InitializeLocalConversion(d3d12Device.get(),
			swapChainDesc.Width, swapChainDesc.Height, displayFormat, swapChainDesc.Format, frameSlots);
		if (converting && upscaling->activeFrameGenType != Upscaling::FrameGenType::kFSR3)
			REX::WARN("[FG] {} frame generation is not told that its UI-free frame stays format {} under the format {} "
					  "back buffers; generated frames may be wrong. Use iFrameGenType = 0 (FSR3) with HDR add-ons",
				upscaling->activeFrameGenType == Upscaling::FrameGenType::kDLSSG ? "DLSS-G" : "XeSS",
				static_cast<int>(swapChainDesc.Format), static_cast<int>(displayFormat));
	}

	// FG-GPU1: FSR 4.1 upscaling on this GPU when the upscaler is set to it, and/or the conversion
	// into back buffers whose format an HDR add-on changed. Decided here, before the lanes exist,
	// because they are sized for it.
	if (upscaling->activeFrameGenType == Upscaling::FrameGenType::kFSR3 && secondaryGPU && swapChain &&
		CrossAdapterBridge::GetSingleton()->IsActive())
		SecondaryUpscale::GetSingleton()->Initialize(d3d12Device.get(), commandQueue.get(), swapChainDesc.Width,
			swapChainDesc.Height, displayFormat, swapChainDesc.Format);

	swapChainProxy = new DXGISwapChainProxy(swapChain);

	// The two GPUs whose VRAM the 10 s "system:" line reports (the same one in single-GPU mode).
	syscheck::SetDevices(GetInteropDevice(), d3d12Device.get(), a_swapChainDesc.OutputWindow);
}

void DX12SwapChain::CreateSwapChainFSR3(IDXGIFactory5* a_dxgiFactory, DXGI_SWAP_CHAIN_DESC a_swapChainDesc)
{
	auto fidelityFX = FidelityFX::GetSingleton();
	REX::INFO("[FG] Creating FSR3 swap chain via FFX ({})", fidelityFX->RuntimeName());

	// Swap chain context + frame generation context; with iFSRRuntime = 1 this logs the providers
	// offered/selected and falls back to SDK 1.1.4 if the 2.4 runtime cannot create them.
	fidelityFX->CreateSwapChain(a_dxgiFactory, &swapChainDesc, a_swapChainDesc.OutputWindow, commandQueue.get(), &swapChain);
	REX::INFO("[FG] FSR3 swap chain created: {}x{} ({})", swapChainDesc.Width, swapChainDesc.Height, fidelityFX->RuntimeName());
	// The format frame generation was created for; CreateSwapChain checks it against the buffers.
	if (fidelityFX->displayFormat != DXGI_FORMAT_UNKNOWN)
		displayFormat = fidelityFX->displayFormat;
}

void DX12SwapChain::CreateSwapChainDLSSG(IDXGIFactory5* a_dxgiFactory, DXGI_SWAP_CHAIN_DESC a_swapChainDesc)
{
	REX::INFO("[DLSSG] Creating standard D3D12 swap chain for Streamline interception");

	winrt::com_ptr<IDXGISwapChain1> swapChain1;
	DX::ThrowIfFailed(a_dxgiFactory->CreateSwapChainForHwnd(
		commandQueue.get(),
		a_swapChainDesc.OutputWindow,
		&swapChainDesc,
		nullptr,
		nullptr,
		swapChain1.put()
	));

	DX::ThrowIfFailed(swapChain1->QueryInterface(IID_PPV_ARGS(&swapChain)));

	REX::INFO("[DLSSG] D3D12 swap chain created: {}x{}", swapChainDesc.Width, swapChainDesc.Height);
}

bool DX12SwapChain::CreateSwapChainXeSS(IDXGIFactory5* a_dxgiFactory, DXGI_SWAP_CHAIN_DESC a_swapChainDesc)
{
	REX::INFO("[XeSS-FG] Creating XeSS-FG proxy swap chain");

	auto xess = XeSSFG::GetSingleton();
	if (!xess->InitSwapChain(commandQueue.get(), a_dxgiFactory, swapChainDesc, a_swapChainDesc.OutputWindow, &swapChain)) {
		return false;
	}

	REX::INFO("[XeSS-FG] Swap chain created: {}x{}", swapChainDesc.Width, swapChainDesc.Height);
	return true;
}

void DX12SwapChain::CreateInterop()
{
	// The D3D11 producer fence and every D3D11 shared texture live on the game's adapter,
	// so they are opened on the interop device (== d3d12Device in single-GPU mode).
	auto interop = GetInteropDevice();

	HANDLE sharedFenceHandle;
	DX::ThrowIfFailed(interop->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&d3d12Fence)));
	DX::ThrowIfFailed(interop->CreateSharedHandle(d3d12Fence.get(), nullptr, GENERIC_ALL, nullptr, &sharedFenceHandle));
	DX::ThrowIfFailed(d3d11Device->OpenSharedFence(sharedFenceHandle, IID_PPV_ARGS(&d3d11Fence)));
	CloseHandle(sharedFenceHandle);

	D3D11_TEXTURE2D_DESC texDesc11{};
	texDesc11.Width = swapChainDesc.Width;
	texDesc11.Height = swapChainDesc.Height;
	texDesc11.MipLevels = 1;
	texDesc11.ArraySize = 1;
	texDesc11.Format = swapChainDesc.Format;
	texDesc11.SampleDesc.Count = 1;
	texDesc11.SampleDesc.Quality = 0;
	texDesc11.Usage = D3D11_USAGE_DEFAULT;
	texDesc11.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	texDesc11.CPUAccessFlags = 0;
	texDesc11.MiscFlags = 0;

	// Create interop textures
	if (enbLoaded) {
		swapChainBufferProxyENB = new WrappedResource(texDesc11, d3d11Device.get(), interop);
	} else {
		// Allow direct compute-shader UAV writes into kFrameBuffer (e.g. FillFrameBufferFromScene)
		// when the format supports typed UAV stores and FO4Isotope is not managing kFrameBuffer.
		UINT formatSupport = 0;
		if (GetModuleHandleA("FO4Isotope.dll") == nullptr &&
			SUCCEEDED(d3d11Device->CheckFormatSupport(texDesc11.Format, &formatSupport)) &&
			(formatSupport & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW)) {
			texDesc11.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
		}
		swapChainBufferProxy = new Texture2D(texDesc11);

		// Create SRV for the proxy backbuffer — needed by GenerateUIBuffer compute shader
		D3D11_SHADER_RESOURCE_VIEW_DESC proxySrvDesc{};
		proxySrvDesc.Format = texDesc11.Format;
		proxySrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		proxySrvDesc.Texture2D.MostDetailedMip = 0;
		proxySrvDesc.Texture2D.MipLevels = 1;
		swapChainBufferProxy->CreateSRV(proxySrvDesc);
		texDesc11.BindFlags &= ~D3D11_BIND_UNORDERED_ACCESS;
	}

	for (UINT slot = 0; slot < frameSlots; ++slot)
		swapChainBufferWrapped[slot] = new WrappedResource(texDesc11, d3d11Device.get(), interop);

	if (secondaryGPU) {
		// The finished frame crosses to the secondary GPU and is unpacked straight into its back buffer.
		// With FSR 4.1 upscaling there it goes to a mirror instead: the UI is composited from it. So
		// it does when the back buffer has another format (HDR add-on): a shader converts it.
		auto secondaryUpscale = SecondaryUpscale::GetSingleton();
		std::array<ID3D12Resource*, CrossAdapterBridge::kSlots> sources{};
		for (UINT slot = 0; slot < frameSlots; ++slot)
			sources[slot] = swapChainBufferWrapped[slot]->resource.get();
		finalFrameLane = CrossAdapterBridge::GetSingleton()->AddLane("final frame", sources, secondaryUpscale->OwnsPresent());
		if (finalFrameLane < 0)
			REX::CRITICAL("[FG-GPU1] the finished frame cannot be transported; the screen will stay black. Set bFrameGenOnSecondaryGPU=0");
		else if (secondaryUpscale->OwnsPresent())
			secondaryUpscale->SetFinalLane(finalFrameLane);
	} else if (SecondaryUpscale::GetSingleton()->Converting()) {
		// Single GPU, back buffers in another format (HDR add-on): Present converts the finished frame
		// from these into the back buffer instead of copying it.
		std::array<ID3D12Resource*, SecondaryUpscale::kSlots> frames{};
		for (UINT slot = 0; slot < frameSlots; ++slot)
			frames[slot] = swapChainBufferWrapped[slot]->resource.get();
		SecondaryUpscale::GetSingleton()->SetLocalFrames(frames);
	}

	if (Upscaling::GetSingleton()->settings.renderGPUPresent)
		CreateRenderGPUPresentSwapChain();
}

void DX12SwapChain::CreateRenderGPUPresentSwapChain()
{
	if (renderPresentSwapChain || !d3d11Device)
		return;
	if (!swapChainWindowed) {
		REX::INFO("[FG] bRenderGPUPresent: exclusive fullscreen detected; skipping hidden D3D11 frame-boundary swap chain "
				  "(use borderless windowed to enable)");
		return;
	}

	WNDCLASSEXW wc{};
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = DefWindowProcW;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.lpszClassName = L"MGPUScalingRenderPresentWnd";
	RegisterClassExW(&wc);

	renderPresentHwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"", WS_POPUP,
		0, 0, 16, 16, nullptr, nullptr, wc.hInstance, nullptr);
	if (!renderPresentHwnd) {
		REX::WARN("[FG] bRenderGPUPresent: failed to create hidden window (err={})", GetLastError());
		return;
	}

	winrt::com_ptr<IDXGIDevice> dxgiDevice;
	winrt::com_ptr<IDXGIAdapter> adapter;
	winrt::com_ptr<IDXGIFactory2> factory;
	if (FAILED(d3d11Device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put()))) ||
		FAILED(dxgiDevice->GetAdapter(adapter.put())) ||
		FAILED(adapter->GetParent(IID_PPV_ARGS(factory.put())))) {
		REX::WARN("[FG] bRenderGPUPresent: could not obtain DXGI factory from render D3D11 device");
		return;
	}

	renderPresentAllowTearing = false;
	winrt::com_ptr<IDXGIFactory5> factory5;
	if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(factory5.put())))) {
		BOOL tearing = FALSE;
		if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))) && tearing)
			renderPresentAllowTearing = true;
	}

	DXGI_SWAP_CHAIN_DESC1 desc{};
	desc.Width = 16;
	desc.Height = 16;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	desc.BufferCount = 2;
	desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	desc.Flags = renderPresentAllowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;

	const char* effectName = "FLIP_DISCARD";
	HRESULT hr = factory->CreateSwapChainForHwnd(d3d11Device.get(), renderPresentHwnd, &desc, nullptr, nullptr,
		renderPresentSwapChain.put());
	if (FAILED(hr)) {
		renderPresentAllowTearing = false;
		desc.BufferCount = 1;
		desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
		desc.Flags = 0u;
		effectName = "DISCARD";
		hr = factory->CreateSwapChainForHwnd(d3d11Device.get(), renderPresentHwnd, &desc, nullptr, nullptr,
			renderPresentSwapChain.put());
	}
	if (FAILED(hr)) {
		REX::WARN("[FG] bRenderGPUPresent: CreateSwapChainForHwnd failed (hr={:#010x}); render GPU will run without a D3D11 Present",
			static_cast<std::uint32_t>(hr));
		return;
	}

	REX::INFO("[FG] D3D11 frame-boundary swap chain ready (16x16 hidden window, {}{}): gives the render GPU driver a real Present every frame",
		effectName, renderPresentAllowTearing ? ", ALLOW_TEARING" : "");
}

ID3D12Resource* DX12SwapChain::HudlessStandInFor(UINT a_slot)
{
	if (a_slot >= frameSlots || !d3d12Device || !swapChainBuffers[a_slot])
		return nullptr;

	if (!hudlessStandIn[a_slot]) {
		D3D12_RESOURCE_DESC desc = swapChainBuffers[a_slot]->GetDesc();
		// A plain texture: only ever a copy destination and a shader-read source.
		desc.Flags = D3D12_RESOURCE_FLAG_NONE;
		desc.Alignment = 0;
		desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

		const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);
		const HRESULT hr = d3d12Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(hudlessStandIn[a_slot].put()));
		if (FAILED(hr)) {
			REX::CRITICAL("[FG-GPU1] bSendHudlessFrame=0: the stand-in colour texture could not be created (hr={:#010x})",
				static_cast<std::uint32_t>(hr));
			return nullptr;
		}
		REX::INFO("[FG-GPU1] bSendHudlessFrame=0: slot {} gets a {}x{} stand-in copy of the composed frame for FFX",
			a_slot, desc.Width, desc.Height);
	}
	return hudlessStandIn[a_slot].get();
}

DXGISwapChainProxy* DX12SwapChain::GetSwapChainProxy()
{
	return swapChainProxy;
}

void DX12SwapChain::SetD3D11Device(ID3D11Device* a_d3d11Device)
{
	DX::ThrowIfFailed(a_d3d11Device->QueryInterface(IID_PPV_ARGS(&d3d11Device)));
}

void DX12SwapChain::SetD3D11DeviceContext(ID3D11DeviceContext* a_d3d11Context)
{
	DX::ThrowIfFailed(a_d3d11Context->QueryInterface(IID_PPV_ARGS(&d3d11Context)));
}

HRESULT DX12SwapChain::GetBuffer(REFIID riid, void** ppSurface)
{
	if (!ppSurface)
		return E_POINTER;
	ID3D11Texture2D* tex = enbLoaded ?
	                           (swapChainBufferProxyENB ? swapChainBufferProxyENB->resource11 : nullptr) :
	                           (swapChainBufferProxy ? swapChainBufferProxy->resource.get() : nullptr);
	if (!tex) {
		*ppSurface = nullptr;
		return E_FAIL;
	}
	return tex->QueryInterface(riid, ppSurface);
}

HRESULT DX12SwapChain::Present(UINT SyncInterval, UINT Flags)
{
	// A test present shows nothing and is not a frame: FFX's swap chain does not count it either, so
	// handling it as one would put the display thread's slot count out of step with FFX's buffers. The
	// game was never told about occlusion through this proxy (it always got S_OK).
	if (Flags & DXGI_PRESENT_TEST)
		return S_OK;

	// The process is ending (CrossAdapterBridge::OnProcessExit, started on another thread): nothing may reach
	// either GPU any more, and the display thread may still be inside FFX's Present.
	if (secondaryGPU && CrossAdapterBridge::GetSingleton()->Exiting())
		return S_OK;

	// The game thread's frame ends here (plans/CPU-BOUND.md): time it, then this call as our work.
	gtt::FrameBoundary();
	syscheck::Frame();
	const gtt::Scope presentTiming(gtt::Cat::kPresent);

	// Second-GPU mode: the display thread takes over from the first frame after setup on.
	StartDisplayThread();
	const bool threaded = displayThread.Running();
	const bool asyncTransfer = threaded && transferThread.Running();

	auto bridge = CrossAdapterBridge::GetSingleton();
	auto upscaling = Upscaling::GetSingleton();

	// The frame's use of the bridge: OnProcessExit (process exit, any thread) waits for it.
	// With asyncTransfer, TransferThread and DisplayThread take it around their own bridge calls, so
	// the game thread never touches frameMutex.
	std::unique_lock<std::recursive_timed_mutex> bridgeLock;
	if (!threaded)
		bridgeLock = bridge->LockFrame();

	// UI tiles, measurement only (plans/UI-TILES.md part 2 step 1): on frames upscaled on the display
	// GPU, count the tiles where the UI changed the stretched scene. Off by default (bMeasureUITiles).
	if (secondaryGPU && !enbLoaded && swapChainBufferProxy && upscaling->settings.measureUITiles) {
		UITiles::GetSingleton()->Frame(d3d11Device.get(), d3d11Context.get(), upscaling->frameUpscaled[frameIndex],
			swapChainBufferProxy->srv.get(), upscaling->sceneBlitTarget ? upscaling->sceneBlitTarget->resource.get() : nullptr,
			swapChainDesc.Width, swapChainDesc.Height);
	}

	// The game's work for this frame is all recorded: timestamp its end on the render GPU
	// (diagnostic timer, gated behind bEnableDebugLogging to avoid 7 D3D11 query calls/frame).
	if (upscaling->settings.debugLogging) {
		renderGpuTimer.Collect(d3d11Context.get());
		renderGpuTimer.FrameEnd(d3d11Device.get(), d3d11Context.get());
	} else {
		renderGpuTimer.DiscardOpen(d3d11Context.get());
	}

	// If FO4Isotope is active and exports its last presentation mapping, capture it before the UI-tile
	// packer and display GPU's CompositeMapped pass (zero GPU sync; Isotope just ran DrawPresentation
	// right before our Present).
	bool hasIsotopeMapping = false;
	IsotopePresentationMapping isotopeMapping{};
	{
		using PFN_GetIsotopeMapping = bool (*)(void*, std::uint32_t) noexcept;
		static const PFN_GetIsotopeMapping getIsotopeMapping = []() -> PFN_GetIsotopeMapping {
			HMODULE mod = GetModuleHandleA("FO4Isotope.dll");
			if (!mod)
				return nullptr;
			auto fn = reinterpret_cast<PFN_GetIsotopeMapping>(GetProcAddress(mod, "FO4Isotope_GetLastPresentationMapping"));
			if (fn)
				REX::INFO("[FG] FO4Isotope_GetLastPresentationMapping resolved: per-frame HDR mapping active");
			else
				REX::WARN("[FG] FO4Isotope.dll loaded without FO4Isotope_GetLastPresentationMapping export; update FO4Isotope.dll for exact HDR10 multi-GPU upscaling");
			return fn;
		}();
		if (getIsotopeMapping && getIsotopeMapping(&isotopeMapping, sizeof(isotopeMapping))) {
			hasIsotopeMapping = true;
			isotopeMapping.reserved0 = upscaling->frameSceneDomain[frameIndex];
			static uint32_t lastMode = 0xFFFFFFFFu;
			static uint32_t lastEncoded = 0xFFFFFFFFu;
			static uint32_t lastSceneDomain = 0xFFFFFFFFu;
			static uint32_t lastAssumed = 0xFFFFFFFFu;
			static float lastMenuWhite = -1.0f;
			static float lastPeakWhite = -1.0f;
			static int mappingLogs = 0;
			const auto& m = isotopeMapping;
			if (mappingLogs < 20 &&
				(m.mode != lastMode || m.sharedUiEncoded != lastEncoded || m.reserved0 != lastSceneDomain ||
					m.assumedContent != lastAssumed || m.uiPaperWhiteNits != lastMenuWhite || m.displayPeakNits != lastPeakWhite)) {
				lastMode = m.mode;
				lastEncoded = m.sharedUiEncoded;
				lastSceneDomain = m.reserved0;
				lastAssumed = m.assumedContent;
				lastMenuWhite = m.uiPaperWhiteNits;
				lastPeakWhite = m.displayPeakNits;
				++mappingLogs;
				REX::INFO("[FG] FO4Isotope presentation mapping: {}x{} mode={} sharedUiEncoded={} sceneDomain={} assumedContent={} menuWhite={:.1f} refWhite={:.1f} peakWhite={:.1f}",
					m.width, m.height, m.mode, m.sharedUiEncoded, m.reserved0, m.assumedContent, m.uiPaperWhiteNits,
					m.sceneReferenceWhiteNits, m.displayPeakNits);
			}
		}
	}

	// For DLSS-G: generate UI extraction buffer, then present the HUDLess (clean scene)
	// to the swap chain instead of the full frame. DLSS-G warps whatever is in the swap chain,
	// so presenting HUDLess prevents UI from being warped. UIColorAndAlpha tells DLSS-G
	// to composite UI on top of both real and interpolated frames.
	bool useUITiles = false;
	if (upscaling->activeFrameGenType == Upscaling::FrameGenType::kDLSSG &&
		upscaling->setupBuffers && upscaling->imagespaceComplete)
	{
		upscaling->GenerateUIBuffer();

		// Copy HUDLess (clean scene, no UI) to the D3D12 swap chain — NOT the proxy backbuffer
		d3d11Context->CopyResource(swapChainBufferWrapped[frameIndex]->resource11,
			upscaling->HUDLessBufferShared[frameIndex]->resource.get());

		static bool loggedOnce = false;
		if (!loggedOnce) {
			REX::INFO("[FG] DLSS-G: presenting HUDLess to swap chain, UI composited via D3D12 compositor");
			loggedOnce = true;
		}
	}
	else
	{
		// bSendUITilesOnly: pack only dirty 32x32 UI tiles on the render GPU and skip the 31.6 MB full-frame copy.
		if (secondaryGPU && !enbLoaded && swapChainBufferProxy && upscaling->uiTilesActive) {
			useUITiles = upscaling->PrepareUITilesFrame(d3d11Context.get(), frameIndex,
				upscaling->frameUpscaled[frameIndex], swapChainBufferProxy->srv.get(),
				&isotopeMapping, hasIsotopeMapping);
		}
		if (!useUITiles) {
			// FSR3 / XeSS / fallback: copy proxy backbuffer (full frame with UI) as before
			if (enbLoaded)
				d3d11Context->CopyResource(swapChainBufferWrapped[frameIndex]->resource11, swapChainBufferProxyENB->resource11);
			else
				d3d11Context->CopyResource(swapChainBufferWrapped[frameIndex]->resource11, swapChainBufferProxy->resource.get());
		}
	}

	const bool crossAdapter = secondaryGPU && bridge->IsActive();
	if (secondaryGPU && !crossAdapter) {
		static bool loggedOnce = false;
		if (!loggedOnce) {
			REX::CRITICAL("[FG-GPU1] transport is down (see earlier errors); nothing new reaches the screen");
			loggedOnce = true;
		}
	}

	// The frame as the display side gets it: everything it reads of the game's state is taken now.
	FramePacket packet{};
	packet.slot = frameIndex;
	packet.crossAdapter = crossAdapter;
	packet.useUITiles = useUITiles;
	if (crossAdapter) {
		const uint32_t tileLanesMask =
			(upscaling->uiTileMapLane >= 0 ? (1u << upscaling->uiTileMapLane) : 0u) |
			(upscaling->uiTileAtlasLane >= 0 ? (1u << upscaling->uiTileAtlasLane) : 0u);
		if (useUITiles && finalFrameLane >= 0) {
			packet.skipLaneMask = 1u << finalFrameLane;
		} else {
			packet.skipLaneMask = tileLanesMask;
		}
		// In second-GPU FSR 4.1 mode, non-upscaled frames (main menu, loading screens, Pip-Boy, etc.)
		// never run FSR 4.1 or frame generation: skip transferring the unused scene/depth/MV lanes
		// (cuts loading-screen and menu PCIe traffic from 87.9 MB -> 31.6 MB/frame).
		if (SecondaryUpscale::GetSingleton()->Planned() && !upscaling->frameUpscaled[frameIndex]) {
			if (upscaling->sceneLane >= 0)
				packet.skipLaneMask |= (1u << upscaling->sceneLane);
			if (upscaling->depthLane >= 0)
				packet.skipLaneMask |= (1u << upscaling->depthLane);
			if (upscaling->motionLane >= 0)
				packet.skipLaneMask |= (1u << upscaling->motionLane);
		}
	}

	// Wait for D3D11 to finish
	DX::ThrowIfFailed(d3d11Context->Signal(d3d11Fence.get(), ++fenceValue));
	packet.d3d11FenceValue = fenceValue;
	// With the display thread the game thread goes straight on to record the next frame: hand this one's
	// commands (and the signal the render GPU's copy waits for) to the GPU now.
	if (threaded)
		d3d11Context->Flush();
	// Give the render GPU's D3D11 driver (e.g. nvwgf2umx.dll) a real frame-boundary Present so per-frame
	// driver heuristics/optimizations stay active (plans/SLOW-SESSIONS.md H1.3).
	if (renderPresentSwapChain && !renderPresentFailed && upscaling->settings.renderGPUPresent) {
		const HRESULT hrPresent = renderPresentSwapChain->Present(0, renderPresentAllowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0u);
		if (FAILED(hrPresent)) {
			renderPresentFailed = true;
			REX::WARN("[FG] bRenderGPUPresent: hidden D3D11 Present failed (hr={:#010x}); disabling for the rest of this session",
				static_cast<std::uint32_t>(hrPresent));
		}
	}
	if (crossAdapter) {
		// A frame whose hooks did not run sends all its lanes here: at this frame's render size too.
		upscaling->LatchLaneExtent();
		packet.extentWidth = upscaling->extentWidth;
		packet.extentHeight = upscaling->extentHeight;
		if (!asyncTransfer) {
			// Render-GPU copy queue waits for D3D11 and copies every lane into the cross-adapter
			// heap, lane by lane. The display side then unpacks them (PresentDisplaySide).
			if (threaded)
				bridgeLock = bridge->LockFrame();
			bridge->SetFrameExtent(packet.extentWidth, packet.extentHeight);
			packet.transferred = SUCCEEDED(bridge->Transfer(d3d12Fence.get(), fenceValue, frameIndex, {}, packet.skipLaneMask));
			packet.bridgeFrame = bridge->SlotFrame(frameIndex);
			if (threaded)
				bridgeLock.unlock();
		}
	}

	upscaling->ReloadSettingsIfNeeded();

	bool useFrameGenerationThisFrame = false;
	if (auto main = RE::Main::GetSingleton()) {
		if (auto ui = RE::UI::GetSingleton()) {
			// The game's three menu states: a menu in menu mode, the game paused (gameActive false: pause
			// menu, Pip-Boy, map), a menu that turns movement keys into menu navigation. bDisableInMenus
			// covers all three, so 0 keeps frame generation on through them. In second-GPU FSR 4.1 mode the
			// frames the upscaler renders natively (Pip-Boy, containers, loading...) still skip it below.
			const bool inMenuMode = main->inMenuMode;
			const bool paused = !main->gameActive;
			const bool directional = ui->movementToDirectionalCount != 0;
			const bool menuBlock = upscaling->settings.disableInMenus && (inMenuMode || paused || directional);
			useFrameGenerationThisFrame = upscaling->settings.frameGenerationMode && !menuBlock;

			static int lastMenuState = -1;
			static int menuStateLines = 0;
			const int menuState = (inMenuMode ? 1 : 0) | (paused ? 2 : 0) | (directional ? 4 : 0) |
			                      (upscaling->settings.disableInMenus ? 8 : 0);
			if (menuState != lastMenuState && menuStateLines < 500) {
				REX::INFO("[FG-GPU1] menu state: inMenuMode={} paused={} movementToDirectional={}, bDisableInMenus={} -> {}",
					inMenuMode, paused, directional, upscaling->settings.disableInMenus,
					menuBlock ? "frame generation off" : "frame generation allowed");
				lastMenuState = menuState;
				if (++menuStateLines == 500)
					REX::INFO("[FG-GPU1] menu state: 500 changes logged, no more this session");
			}
		}
	}
	packet.wantFrameGeneration = useFrameGenerationThisFrame;
	packet.frameUpscaled = upscaling->frameUpscaled[frameIndex];
	packet.upscaleJitterX = upscaling->externalFrame.jitterX;
	packet.upscaleJitterY = upscaling->externalFrame.jitterY;
	packet.postProcess = upscaling->settings.postProcess;
	packet.ffx.sendHudlessFrame = upscaling->settings.sendHudlessFrame;
	if (upscaling->activeFrameGenType == Upscaling::FrameGenType::kFSR3)
		FidelityFX::CaptureGameState(packet.ffx);
	packet.hasIsotopeMapping = hasIsotopeMapping;
	if (hasIsotopeMapping)
		packet.isotopeMapping = isotopeMapping;
	packet.presentQpc = packet.ffx.qpc;
	if (!packet.presentQpc.QuadPart)
		QueryPerformanceCounter(&packet.presentQpc);

	// Fix FPS cap being e.g. 55 instead of 60
	if (!upscaling->highFPSPhysicsFixLoaded && SyncInterval > 0)
		SyncInterval = 1;
	packet.syncInterval = SyncInterval;
	packet.flags = Flags;
	{
		static bool loggedPresentFlags = false;
		if (!loggedPresentFlags) {
			loggedPresentFlags = true;
			REX::INFO("[FG] first Present call: SyncInterval={}, Flags={:#x} (ALLOW_TEARING={})",
				SyncInterval, Flags, (Flags & DXGI_PRESENT_ALLOW_TEARING) ? 1 : 0);
		}
	}

	// The upscaler reports the next frame before it renders it.
	upscaling->frameUpscaled[frameIndex] = false;
	upscaling->frameSceneDomain[frameIndex] = 0;
	upscaling->externalFrame.valid = false;
	upscaling->externalFrame.captured = false;

	bool handedOver = false;
	if (threaded) {
		// What the frame limiter below needs to know, as the display side will decide it.
		auto secondaryUpscale = SecondaryUpscale::GetSingleton();
		const bool upscaleLanes = crossAdapter && secondaryUpscale->HasFinalMirror() && secondaryUpscale->Planned();
		useFrameGenerationThisFrame = useFrameGenerationThisFrame && (!upscaleLanes || packet.frameUpscaled) &&
		                              !bridge->DirectCopyTripped() && FidelityFX::GetSingleton()->hudlessFormatKnown;

		if (asyncTransfer) {
			{
				const gtt::Scope waitTiming(gtt::Cat::kDisplayWait);
				handedOver = displayThread.AcquireFrameSlot();
			}
			if (handedOver) {
				TransferThread::Work tw;
				tw.kind = TransferThread::Kind::kFrame;
				tw.slot = packet.slot;
				tw.packet = packet;
				if (!transferThread.Push(tw)) {
					displayThread.CancelAcquiredFrame();
					handedOver = false;
				}
			}
		} else {
			const gtt::Scope waitTiming(gtt::Cat::kDisplayWait);
			handedOver = displayThread.PushFrame(packet);
		}
	}
	// Refused by a worker thread that is stopping but not gone yet (process exit from another thread,
	// with the thread stuck): it may still be inside FFX's Present or Transfer, so this thread must not
	// present too. Also never once the process is ending, even after the workers have gone: nothing may
	// reach the GPUs then. The frame is dropped; the process is ending.
	bool dropped = false;
	if (!handedOver && secondaryGPU &&
		(bridge->Exiting() || (displayThreadChecked && (displayThread.Alive() || transferThread.Alive())))) {
		dropped = true;
		static bool loggedOnce = false;
		if (!loggedOnce && !bridge->Exiting()) {
			REX::WARN("[FG-GPU1] display thread: stopping but still busy; frames are dropped until it has ended");
			loggedOnce = true;
		}
	}
	if (!handedOver && !dropped)
		useFrameGenerationThisFrame = PresentDisplaySide(packet);

	// Diagnostics: the swap chain counts every Present, including the frames FSR3 inserts,
	// so this is the only place that shows whether frame generation actually doubles.
	{
		++statGameFrames;

		static LARGE_INTEGER frequency = []() {
			LARGE_INTEGER f;
			QueryPerformanceFrequency(&f);
			return f;
		}();

		const LARGE_INTEGER now = packet.presentQpc;
		if (!statPresentStart.QuadPart)
			statPresentStart = now;

		const double elapsedMs = static_cast<double>(now.QuadPart - statPresentStart.QuadPart) * 1000.0 /
		                         static_cast<double>(frequency.QuadPart);
		if (elapsedMs >= 10000.0) {
			const double gameFps = static_cast<double>(statGameFrames) * 1000.0 / elapsedMs;
			const double presentedFps = static_cast<double>(statPresentedFrames.exchange(0)) * 1000.0 / elapsedMs;
			REX::INFO("[FG-GPU1] presented {:.1f} fps | game {:.1f} fps | generated {:.0f}%", presentedFps, gameFps,
				presentedFps > 0.0 ? (presentedFps - gameFps) / presentedFps * 100.0 : 0.0);
			if (const auto gpu = renderGpuTimer.TakeSummary(); !gpu.empty())
				REX::INFO("[FG-GPU1] render GPU: {}", gpu);
			statGameFrames = 0;
			statPresentStart = now;
		}
	}

	// Update the frame index. Handed to the display thread: the next slot in turn (FFX's Present for this
	// frame may not have run yet; the display side checks the two agree).
	if (handedOver || dropped)
		frameIndex = (frameIndex + 1) % frameSlots;
	else
		frameIndex = swapChain->GetCurrentBackBufferIndex();

	// The display side asked to be done here again (an error, or FFX's buffers out of turn): let the
	// worker threads finish what they have, then present from this thread, in FFX's buffer order. Only
	// once both have ended: until then DisplayThread may be inside FFX's Present.
	if (threaded && displayThread.FallbackRequested() && !bridge->Exiting()) {
		while (!transferThread.Stop(2000, false) && !bridge->Exiting()) {
		}
		while (!displayThread.Stop(2000, false) && !bridge->Exiting()) {
		}
		if (!bridge->Exiting()) {
			bridge->SetDisplayThread(false);
			frameIndex = swapChain->GetCurrentBackBufferIndex();
			REX::CRITICAL("[FG-GPU1] display thread off for the rest of the session (see above); frames are presented from the "
						  "game thread");
		}
	}

	// Before the game's D3D11 work writes the next slot (Reset() below clears it): make the
	// D3D11 context wait, on the GPU, for the render-GPU copy that last read that slot.
	if (crossAdapter) {
		bridge->GateD3D11(frameIndex);
		if (!asyncTransfer)
			bridge->LogStats();
	}

	// Clear resources
	upscaling->Reset();

	// Fix game running too fast
	if (!upscaling->highFPSPhysicsFixLoaded) {
		const gtt::Scope limiterTiming(gtt::Cat::kWait);
		upscaling->GameFrameLimiter();
	}

	// If VSync is disabled and HighFPSPhysicsFix isn't handling pacing, use our limiter.
	// Skip when HFPF is loaded — it handles pacing correctly including loading screens.
	if (SyncInterval == 0 && !upscaling->highFPSPhysicsFixLoaded) {
		const gtt::Scope limiterTiming(gtt::Cat::kWait);
		upscaling->FrameLimiter(useFrameGenerationThisFrame);
	}

	// Everything the game records from here on is the next frame.
	if (upscaling->settings.debugLogging)
		renderGpuTimer.NextFrameStart(d3d11Context.get());

	gtt::PresentReturns();
	return S_OK;
}

bool DX12SwapChain::PresentDisplaySide(const FramePacket& a_packet)
{
	auto upscaling = Upscaling::GetSingleton();
	auto bridge = CrossAdapterBridge::GetSingleton();
	const UINT slot = a_packet.slot;
	const bool crossAdapter = a_packet.crossAdapter;
	const bool onDisplayThread = displayThread.OnThisThread();

	// The back buffer FFX hands out now. The game thread put this frame's lanes into `slot`; with the
	// display thread it counts the slots itself, so check that FFX is where it expects.
	const UINT bufferIndex = swapChain->GetCurrentBackBufferIndex();
	ID3D12Resource* backBuffer = swapChainBuffers[bufferIndex < frameSlots ? bufferIndex : slot].get();
	if (bufferIndex != slot) {
		static bool loggedOnce = false;
		if (!loggedOnce) {
			REX::CRITICAL("[FG-GPU1] the frame in slot {} meets FFX's back buffer {}: FFX did not hand out its buffers in "
						  "turn{}",
				slot, bufferIndex, onDisplayThread ? "; the display thread hands back to the game thread" : "");
			loggedOnce = true;
		}
		if (onDisplayThread)
			displayThread.RequestFallback();
	}

	if (crossAdapter && a_packet.transferred) {
		// Either our copy queue unpacks each lane as it lands and the direct queue waits for that (async),
		// or the direct queue waits for the whole transfer and unpacks itself below (serialised).
		if (bridge->IsAsyncUnpack()) {
			// The unpack reads the direct copy's VRAM blocks: OnProcessExit waits for it. (Inline,
			// the game thread holds the lock for its whole Present anyway.)
			const auto bridgeLock = bridge->LockFrame();
			bridge->Unpack(slot, a_packet.bridgeFrame, finalFrameLane, backBuffer, commandQueue.get());
		} else {
			bridge->WaitTransfer(commandQueue.get(), slot);
		}
	} else if (!secondaryGPU) {
		DX::ThrowIfFailed(commandQueue->Wait(d3d12Fence.get(), a_packet.d3d11FenceValue));
	}

	// New frame, reset. The slot's previous list has normally finished long ago (FFX's wait for a free
	// back buffer covers it while FFX's buffer and the slot agree); this makes sure even when they do not.
	if (crossAdapter)
		bridge->WaitDisplayListDone(slot);
	DX::ThrowIfFailed(commandAllocators[slot]->Reset());
	DX::ThrowIfFailed(commandLists[slot]->Reset(commandAllocators[slot].get(), nullptr));

	if (crossAdapter) {
		bridge->MarkDisplayList(commandLists[slot].get(), slot, CrossAdapterBridge::kMarkListBegin);
		if (!bridge->IsAsyncUnpack()) {
			// HUD-less colour, depth and motion vectors into their mirrors on this GPU,
			// the finished frame into the back buffer.
			bridge->RecordUnpack(commandLists[slot].get(), slot);
			// A mirrored finished frame (upscaling, or a converted swap-chain format) was read by
			// RecordUnpack; RecordPresent below puts it into the back buffer.
			if (!bridge->Mirror(finalFrameLane, slot))
				bridge->RecordUnpackTo(commandLists[slot].get(), finalFrameLane, slot, backBuffer, D3D12_RESOURCE_STATE_PRESENT);
			// iHalfResDepthMV = 1: full-resolution depth for FSR3 from the half-resolution mirror.
			bridge->RecordDepthUpsample(commandLists[slot].get(), slot);
		}
		bridge->MarkDisplayList(commandLists[slot].get(), slot, CrossAdapterBridge::kMarkAfterUnpack);
	}

	// FG-GPU1 FSR 4.1 upscaling on this GPU: the finished frame was unpacked into a mirror. Put its
	// UI over the FSR 4.1 result, or show it as rendered (menus, loading), in the back buffer; with a
	// swap chain in another format (HDR add-on) both are converted on the way.
	auto secondaryUpscale = SecondaryUpscale::GetSingleton();
	const bool presentPass = crossAdapter && secondaryUpscale->HasFinalMirror();
	const bool upscaleLanes = presentPass && secondaryUpscale->Planned();
	bool upscaledFrame = false;
	if (presentPass) {
		upscaledFrame = upscaleLanes && a_packet.frameUpscaled && secondaryUpscale->FinishSubmit(slot);
		secondaryUpscale->RecordPresent(commandLists[slot].get(), slot, upscaledFrame, backBuffer,
			a_packet.hasIsotopeMapping ? &a_packet.isotopeMapping : nullptr, &a_packet.postProcess, a_packet.useUITiles);
	}

	// Transfer frame to swap chain buffer (single-GPU path). Back buffers in another format than the
	// game's (an HDR add-on such as ReShade's AutoHDR changed them) get it through the conversion
	// pass; the content stays SDR, frame generation reads its RGBA8 HUD-less copy as before.
	if (!secondaryGPU && secondaryUpscale->ConvertsLocally()) {
		secondaryUpscale->RecordLocalConversion(commandLists[slot].get(), slot, backBuffer);
	} else if (!secondaryGPU) {
		auto srcResource = swapChainBufferWrapped[slot]->resource.get();
		auto dstResource = backBuffer;

		D3D12_RESOURCE_BARRIER barriers[2] = {
			CD3DX12_RESOURCE_BARRIER::Transition(srcResource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
			CD3DX12_RESOURCE_BARRIER::Transition(dstResource, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)
		};
		commandLists[slot]->ResourceBarrier(2, barriers);

		commandLists[slot]->CopyResource(dstResource, srcResource);

		D3D12_RESOURCE_BARRIER postBarriers[2] = {
			CD3DX12_RESOURCE_BARRIER::Transition(srcResource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
			CD3DX12_RESOURCE_BARRIER::Transition(dstResource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT)
		};
		commandLists[slot]->ResourceBarrier(2, postBarriers);
	}

	bool useFrameGenerationThisFrame = a_packet.wantFrameGeneration;
	bool isDLSSGFrame = false;
	bool isXeSSFrame = false;
	static uint32_t xessFrameId = 0;

	// bDirectGPUCopy's guard tripped: the frames cross through system memory again, and frame generation
	// stays off for the rest of the session so the change is impossible to miss (the log says why).
	if (crossAdapter && bridge->DirectCopyTripped())
		useFrameGenerationThisFrame = false;
	// FSR SDK 1.1.4 under a back buffer an HDR add-on changed cannot be told the UI-free frame's
	// format (FidelityFX::CreateContexts logged it): no frame generation, frames shown as rendered.
	if (upscaling->activeFrameGenType == Upscaling::FrameGenType::kFSR3 && !FidelityFX::GetSingleton()->hudlessFormatKnown)
		useFrameGenerationThisFrame = false;

	// DLSS-G and XeSS-FG only run on the game thread (no display thread), so they read the game's state live.
	if (upscaling->activeFrameGenType == Upscaling::FrameGenType::kDLSSG) {
		auto dlssg = StreamlineFG::GetSingleton();

		// Toggle DLSS-G on/off only on state changes (matches XeSS pattern)
		static bool dlssgWasEnabled = false;
		if (useFrameGenerationThisFrame != dlssgWasEnabled) {
			dlssg->SetEnabled(useFrameGenerationThisFrame);
			dlssgWasEnabled = useFrameGenerationThisFrame;
		}

		// Per-frame sequence matching NVIDIA sample ordering:
		// 1. Frame token → 2. Sleep → 3. Sim markers → 4. Constants+tags → 5. Render markers → 6. Present markers
		dlssg->AcquireFrameToken();

		if (dlssg->slReflexSleep && dlssg->frameToken)
			dlssg->slReflexSleep(*dlssg->frameToken);

		dlssg->SetPCLMarker(sl::PCLMarker::eSimulationStart);
		dlssg->SetPCLMarker(sl::PCLMarker::eSimulationEnd);

		// Set constants and tag resources
		static auto gameViewport = State_GetSingleton();
		static auto renderTargetManager = RenderTargetManager_GetSingleton();

		auto screenSize = float2(float(gameViewport->screenWidth), float(gameViewport->screenHeight));

		float2 jitter;
		jitter.x = -gameViewport->offsetX * screenSize.x / 2.0f;
		jitter.y = gameViewport->offsetY * screenSize.y / 2.0f;

		static const auto* cameraNearPtr = reinterpret_cast<const float*>(REL::ID({ 57985, 2712882, 2712882 }).address());
		static const auto* cameraFarPtr = reinterpret_cast<const float*>(REL::ID({ 958877, 2712883, 2712883 }).address());
		float cameraNear = *cameraNearPtr;
		float cameraFar = *cameraFarPtr;

		auto& camView = gameViewport->cameraState.camViewData;
		auto& camState = gameViewport->cameraState;

		StreamlineFG::CameraData camera;
		camera.viewMat = camView.viewMat;
		camera.viewProjUnjittered = camView.viewProjUnjittered;
		camera.currentViewProjUnjittered = camView.currentViewProjUnjittered;
		camera.previousViewProjUnjittered = camView.previousViewProjUnjittered;
		camera.viewUp = &camView.viewUp;
		camera.viewRight = &camView.viewRight;
		camera.viewDir = &camView.viewDir;
		camera.posX = camState.posAdjust.x;
		camera.posY = camState.posAdjust.y;
		camera.posZ = camState.posAdjust.z;

		dlssg->Present(
			commandLists[slot].get(),
			upscaling->depthBufferShared12[slot].get(),
			upscaling->motionVectorBufferShared12[slot].get(),
			upscaling->HUDLessBufferShared12[slot].get(),
			upscaling->UIColorAlphaShared12[slot].get(),
			screenSize, jitter,
			cameraNear, cameraFar, camera);

		isDLSSGFrame = true;
	} else if (upscaling->activeFrameGenType == Upscaling::FrameGenType::kXeSSFG) {
		auto xess = XeSSFG::GetSingleton();
		if (xess->initialized) {
			// Toggle enable only on state changes
			static bool xessFGWasEnabled = false;
			if (useFrameGenerationThisFrame != xessFGWasEnabled) {
				xess->SetEnabled(useFrameGenerationThisFrame ? 1 : 0);
				xessFGWasEnabled = useFrameGenerationThisFrame;
			}

			xess->BeginFrame(xessFrameId);
			xess->SetMarker(XELL_SIMULATION_END, xessFrameId);

			isXeSSFrame = true;
			xessFrameId++;
		}
	} else {
		FidelityFX::FrameInputs inputs = a_packet.ffx;
		inputs.slot = slot;
		inputs.commandList = commandLists[slot].get();
		inputs.backBuffer = backBuffer;
		if (upscaleLanes) {
			// The depth and motion-vector lanes hold the render-resolution scene, so only upscaled
			// frames can be interpolated; their UI-free frame is the FSR 4.1 result.
			useFrameGenerationThisFrame = useFrameGenerationThisFrame && upscaledFrame;
			if (upscaledFrame) {
				inputs.hasOverride = true;
				inputs.frameOverride.hudless = secondaryUpscale->Output(slot);
				// This frame's render size: frame generation reads that corner of the depth and
				// motion-vector mirrors (the quality mode can change in game).
				inputs.frameOverride.renderWidth = secondaryUpscale->FrameWidth(slot);
				inputs.frameOverride.renderHeight = secondaryUpscale->FrameHeight(slot);
				inputs.frameOverride.jitterX = a_packet.upscaleJitterX;
				inputs.frameOverride.jitterY = a_packet.upscaleJitterY;
			}
		}
		inputs.useFrameGeneration = useFrameGenerationThisFrame;
		FidelityFX::GetSingleton()->Present(inputs);
	}

	if (crossAdapter)
		bridge->MarkDisplayList(commandLists[slot].get(), slot, CrossAdapterBridge::kMarkListEnd);

	DX::ThrowIfFailed(commandLists[slot]->Close());

	// Bracket GPU work submission with render markers
	if (isDLSSGFrame) StreamlineFG::GetSingleton()->SetPCLMarker(sl::PCLMarker::eRenderSubmitStart);
	if (isXeSSFrame) XeSSFG::GetSingleton()->SetMarker(XELL_RENDERSUBMIT_START, xessFrameId - 1);

	ID3D12CommandList* commandListsToExecute[] = { commandLists[slot].get() };
	commandQueue->ExecuteCommandLists(1, commandListsToExecute);

	if (crossAdapter) {
		// Serialised: the staging area of this slot has been unpacked by this list; the
		// render GPU may overwrite it. (Async: the unpack queue already signalled that.)
		if (!bridge->IsAsyncUnpack())
			bridge->SignalConsumed(commandQueue.get(), slot);
		bridge->SignalDisplayListDone(commandQueue.get(), slot);
	}
	if (presentPass) {
		secondaryUpscale->EndFrame(slot, upscaledFrame);
		secondaryUpscale->LogStats();
	}

	// XeSS-FG: tag resources AFTER main command list execute (matching sample flow)
	// Uses the other command list slot for tagging, submitted before Present
	if (isXeSSFrame && useFrameGenerationThisFrame) {
		auto xess = XeSSFG::GetSingleton();
		int tagListIdx = (slot + 1) % 2;

		// NOTE: Resetting commandAllocators[tagListIdx] here without an explicit GPU fence wait.
		// This is safe in practice because the tag list from the previous frame was submitted
		// before Present, and the frame latency waitable object + Present sync guarantee the GPU
		// has retired it by the time we reach this point in the next frame.
		DX::ThrowIfFailed(commandAllocators[tagListIdx]->Reset());
		DX::ThrowIfFailed(commandLists[tagListIdx]->Reset(commandAllocators[tagListIdx].get(), nullptr));

		static auto gameViewport = State_GetSingleton();
		auto screenSize = float2(float(gameViewport->screenWidth), float(gameViewport->screenHeight));

		float2 jitterNorm;
		jitterNorm.x = -gameViewport->offsetX / 2.0f;
		jitterNorm.y = gameViewport->offsetY / 2.0f;

		// Frame time delta
		static LARGE_INTEGER frequency = []() {
			LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f;
		}();
		static LARGE_INTEGER lastXeSSFrame = []() {
			LARGE_INTEGER t; QueryPerformanceCounter(&t); return t;
		}();
		LARGE_INTEGER currentTime;
		QueryPerformanceCounter(&currentTime);
		float deltaMs = static_cast<float>(currentTime.QuadPart - lastXeSSFrame.QuadPart) /
			static_cast<float>(frequency.QuadPart) * 1000.0f;
		lastXeSSFrame = currentTime;

		// Extract row-major view and projection matrices
		auto& camView = gameViewport->cameraState.camViewData;
		alignas(16) float viewMat[16];
		alignas(16) float projMat[16];
		for (int i = 0; i < 4; i++)
			_mm_store_ps(&viewMat[i * 4], camView.viewMat[i]);

		DirectX::XMMATRIX view = DirectX::XMLoadFloat4x4((DirectX::XMFLOAT4X4*)camView.viewMat);
		DirectX::XMMATRIX vpUnjittered = DirectX::XMLoadFloat4x4((DirectX::XMFLOAT4X4*)camView.viewProjUnjittered);
		DirectX::XMMATRIX invView = DirectX::XMMatrixInverse(nullptr, view);
		DirectX::XMMATRIX proj = DirectX::XMMatrixMultiply(invView, vpUnjittered);
		DirectX::XMStoreFloat4x4((DirectX::XMFLOAT4X4*)projMat, proj);

		xess->TagResources(xessFrameId - 1,
			commandLists[tagListIdx].get(),
			upscaling->depthBufferShared12[slot].get(),
			upscaling->motionVectorBufferShared12[slot].get(),
			upscaling->HUDLessBufferShared12[slot].get(),
			screenSize, jitterNorm,
			deltaMs, viewMat, projMat, false);

		DX::ThrowIfFailed(commandLists[tagListIdx]->Close());

		ID3D12CommandList* tagCmdLists[] = { commandLists[tagListIdx].get() };
		commandQueue->ExecuteCommandLists(1, tagCmdLists);
	}

	if (isDLSSGFrame) StreamlineFG::GetSingleton()->SetPCLMarker(sl::PCLMarker::eRenderSubmitEnd);
	if (isXeSSFrame) XeSSFG::GetSingleton()->SetMarker(XELL_RENDERSUBMIT_END, xessFrameId - 1);

	const UINT SyncInterval = a_packet.syncInterval;

	// FSR SDK 2.4: the 4.0.0 swap chain's driver-assisted frame pacing switches itself off while
	// VSync is on, and nothing else reports that.
	if (SyncInterval > 0 && upscaling->activeFrameGenType == Upscaling::FrameGenType::kFSR3 &&
		FidelityFX::GetSingleton()->runtime == FidelityFX::Runtime::kSDK24) {
		static bool loggedVSync = false;
		if (!loggedVSync) {
			REX::INFO("[FSR] VSync is on (SyncInterval {}): driver-assisted frame pacing stays off. Set iPresentInterval=0 "
					  "in Fallout4Prefs.ini to allow it", SyncInterval);
			loggedVSync = true;
		}
	}

	// Latch UI frame index for the compositor before Streamline's Present
	// The real Present hook needs to know which UIColorAlpha buffer was last written
	if (isDLSSGFrame) UICompositor::GetSingleton()->SetUIFrameIndex(slot);

	// Bracket Present with markers
	if (isDLSSGFrame) StreamlineFG::GetSingleton()->SetPCLMarker(sl::PCLMarker::ePresentStart);
	if (isXeSSFrame) XeSSFG::GetSingleton()->SetMarker(XELL_PRESENT_START, xessFrameId - 1);

	// The FFX swap chain blocks here until the frame before this one has been presented
	// (two replacement back buffers). Timed, because while the thread waits here nothing
	// new reaches the display GPU (and, without the display thread, the 3090 gets no new work).
	LARGE_INTEGER presentStart{};
	QueryPerformanceCounter(&presentStart);
	ULONG64 cyclesStart = 0;
	if (onDisplayThread)
		QueryThreadCycleTime(GetCurrentThread(), &cyclesStart);
	{
		const gtt::Scope ffxTiming(gtt::Cat::kFfxPresent);
		DX::ThrowIfFailed(swapChain->Present(SyncInterval, a_packet.flags));
	}
	LARGE_INTEGER presentEnd{};
	QueryPerformanceCounter(&presentEnd);
	if (onDisplayThread) {
		ULONG64 cyclesEnd = 0;
		QueryThreadCycleTime(GetCurrentThread(), &cyclesEnd);
		displayThread.AddFfxPresent(presentEnd.QuadPart - presentStart.QuadPart, cyclesEnd - cyclesStart,
			a_packet.ffx.qpc.QuadPart ? presentStart.QuadPart - a_packet.ffx.qpc.QuadPart : 0);
	}

	// The swap chain counts every Present, including the frames FSR3 inserts (Present's 10 s line).
	{
		UINT presentCount = 0;
		if (SUCCEEDED(swapChain->GetLastPresentCount(&presentCount))) {
			if (lastPresentCount && presentCount > lastPresentCount)
				statPresentedFrames += presentCount - lastPresentCount;
			lastPresentCount = presentCount;
		}
	}

	if (isDLSSGFrame) StreamlineFG::GetSingleton()->SetPCLMarker(sl::PCLMarker::ePresentEnd);
	if (isXeSSFrame) XeSSFG::GetSingleton()->SetMarker(XELL_PRESENT_END, xessFrameId - 1);

	// Wait for previous frame to have finished (handle may be null if swap chain
	// was created without DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT —
	// FSR3/DLSS-G wrapped swap chains manage latency internally)
	auto frameLatencyWaitableObject = swapChain->GetFrameLatencyWaitableObject();
	if (frameLatencyWaitableObject) {
		{
			const gtt::Scope waitTiming(gtt::Cat::kWait);
			WaitForSingleObjectEx(frameLatencyWaitableObject, INFINITE, TRUE);
		}
		// FSR SDK 2.x swap chains return a fresh duplicate on every call, which the caller must
		// close (null here unless the swap chain is created with the waitable-object flag).
		if (upscaling->activeFrameGenType == Upscaling::FrameGenType::kFSR3 &&
			FidelityFX::GetSingleton()->runtime == FidelityFX::Runtime::kSDK24)
			CloseHandle(frameLatencyWaitableObject);
	}

	if (crossAdapter) {
		LARGE_INTEGER waitEnd{};
		QueryPerformanceCounter(&waitEnd);
		static const double qpcToMs = [] {
			LARGE_INTEGER f;
			QueryPerformanceFrequency(&f);
			return 1000.0 / static_cast<double>(f.QuadPart);
		}();
		bridge->AddPresentBlock(static_cast<double>(presentEnd.QuadPart - presentStart.QuadPart) * qpcToMs,
			static_cast<double>(waitEnd.QuadPart - presentEnd.QuadPart) * qpcToMs);
	}

	return useFrameGenerationThisFrame;
}

HRESULT DX12SwapChain::GetDevice(REFIID uuid, void** ppDevice)
{
	if (uuid == __uuidof(ID3D11Device) || uuid == __uuidof(ID3D11Device1) || uuid == __uuidof(ID3D11Device2) || uuid == __uuidof(ID3D11Device3) || uuid == __uuidof(ID3D11Device4) || uuid == __uuidof(ID3D11Device5)) {
		// A reference for the caller, as COM's GetDevice gives one: Streamline's swap-chain upgrade (DLSS with the
		// proxy) releases the device it gets here.
		d3d11Device->AddRef();
		*ppDevice = d3d11Device.get();
		return S_OK;
	}

	return swapChain->GetDevice(uuid, ppDevice);
}

// ---------------------------------------------------------------------------------------
// RenderGpuTimer

bool RenderGpuTimer::Create(ID3D11Device* a_device)
{
	D3D11_QUERY_DESC disjointDesc{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
	D3D11_QUERY_DESC timestampDesc{ D3D11_QUERY_TIMESTAMP, 0 };
	for (auto& record : records) {
		if (FAILED(a_device->CreateQuery(&disjointDesc, record.disjoint.put())) ||
			FAILED(a_device->CreateQuery(&timestampDesc, record.end.put())) ||
			FAILED(a_device->CreateQuery(&timestampDesc, record.start.put())) ||
			FAILED(a_device->CreateQuery(&timestampDesc, record.nextEnd.put()))) {
			REX::INFO("[FG-GPU1] render GPU timestamps unavailable; its idle time will not be reported");
			return false;
		}
	}
	return true;
}

void RenderGpuTimer::FrameEnd(ID3D11Device* a_device, ID3D11DeviceContext* a_context)
{
	if (failed || !a_device || !a_context)
		return;
	if (!created) {
		created = true;
		failed = !Create(a_device);
		if (failed)
			return;
	}

	// Close the record that has been waiting for this frame's end.
	if (current < kRecords) {
		auto& record = records[current];
		if (record.started) {
			a_context->End(record.nextEnd.get());
			a_context->End(record.disjoint.get());
			record.pending = true;
		} else {
			a_context->End(record.disjoint.get());  // never started: discard
		}
		record.open = false;
		record.started = false;
		current = kRecords;
	}

	// Open the next one, unless its previous use has not been read yet (skip this frame).
	auto& record = records[next];
	if (record.pending)
		return;
	a_context->Begin(record.disjoint.get());
	a_context->End(record.end.get());
	record.open = true;
	current = next;
	next = (next + 1) % kRecords;
}

void RenderGpuTimer::NextFrameStart(ID3D11DeviceContext* a_context)
{
	if (failed || current >= kRecords || !a_context)
		return;
	auto& record = records[current];
	if (!record.open || record.started)
		return;
	a_context->End(record.start.get());
	record.started = true;
}

void RenderGpuTimer::DiscardOpen(ID3D11DeviceContext* a_context)
{
	if (failed || current >= kRecords || !a_context)
		return;
	auto& record = records[current];
	if (record.open)
		a_context->End(record.disjoint.get());
	record.open = false;
	record.started = false;
	current = kRecords;
}

void RenderGpuTimer::Collect(ID3D11DeviceContext* a_context)
{
	if (failed || !a_context)
		return;
	for (auto& record : records) {
		if (!record.pending)
			continue;
		D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
		if (a_context->GetData(record.disjoint.get(), &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
			continue;  // not finished yet
		UINT64 end = 0, start = 0, nextEnd = 0;
		const bool ready = a_context->GetData(record.end.get(), &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
		                   a_context->GetData(record.start.get(), &start, sizeof(start), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
		                   a_context->GetData(record.nextEnd.get(), &nextEnd, sizeof(nextEnd), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
		if (!ready)
			continue;
		record.pending = false;
		if (disjoint.Disjoint || !disjoint.Frequency || start < end || nextEnd < start)
			continue;
		const double toMs = 1000.0 / static_cast<double>(disjoint.Frequency);
		const double idle = static_cast<double>(start - end) * toMs;
		const double span = static_cast<double>(nextEnd - start) * toMs;
		// Loading screens and the first frame after them take seconds; they would swamp the averages.
		if (idle > 100.0 || span > 100.0) {
			++skipped;
			continue;
		}
		idleSum += idle;
		idleMax = (std::max)(idleMax, idle);
		spanSum += span;
		spanMax = (std::max)(spanMax, span);
		++samples;
		if (idle >= 0.5)
			++idleFrames;
	}
}

std::string RenderGpuTimer::TakeSummary()
{
	if (!samples)
		return {};
	const double n = static_cast<double>(samples);
	std::string out = std::format("idle between frames avg {:.2f} ms max {:.2f} ms ({:.0f}% of frames idle >= 0.5 ms) | "
								  "frame from its first command to its end avg {:.2f} ms max {:.2f} ms ({} frames measured{})",
		idleSum / n, idleMax, 100.0 * static_cast<double>(idleFrames) / n, spanSum / n, spanMax, samples,
		skipped ? std::format(", {} over 100 ms left out", skipped) : std::string{});
	idleSum = idleMax = spanSum = spanMax = 0.0;
	samples = idleFrames = skipped = 0;
	return out;
}

WrappedResource::WrappedResource(D3D11_TEXTURE2D_DESC a_texDesc, ID3D11Device5* a_d3d11Device, ID3D12Device* a_d3d12Device)
{
	// Create D3D11 shared texture directly instead of wrapping D3D12 resource
	a_texDesc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
	DX::ThrowIfFailed(a_d3d11Device->CreateTexture2D(&a_texDesc, nullptr, &resource11));

	// Get shared handle from D3D11 texture to enable D3D12 access
	winrt::com_ptr<IDXGIResource1> dxgiResource;
	DX::ThrowIfFailed(resource11->QueryInterface(IID_PPV_ARGS(dxgiResource.put())));
	HANDLE sharedHandle = nullptr;
	DX::ThrowIfFailed(dxgiResource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &sharedHandle));

	// Open the shared D3D11 texture as D3D12 resource
	DX::ThrowIfFailed(a_d3d12Device->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(resource.put())));
	CloseHandle(sharedHandle);

	if (a_texDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) {
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		srvDesc.Format = a_texDesc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MostDetailedMip = 0;
		srvDesc.Texture2D.MipLevels = 1;

		DX::ThrowIfFailed(a_d3d11Device->CreateShaderResourceView(resource11, &srvDesc, &srv));
	}

	if (a_texDesc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
		if (a_texDesc.ArraySize > 1) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
			uavDesc.Format = a_texDesc.Format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
			uavDesc.Texture2DArray.FirstArraySlice = 0;
			uavDesc.Texture2DArray.ArraySize = a_texDesc.ArraySize;

			DX::ThrowIfFailed(a_d3d11Device->CreateUnorderedAccessView(resource11, &uavDesc, &uav));
		}
		else {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
			uavDesc.Format = a_texDesc.Format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			uavDesc.Texture2D.MipSlice = 0;

			DX::ThrowIfFailed(a_d3d11Device->CreateUnorderedAccessView(resource11, &uavDesc, &uav));
		}
	}

	if (a_texDesc.BindFlags & D3D11_BIND_RENDER_TARGET) {
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = {};
		rtvDesc.Format = a_texDesc.Format;
		rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		rtvDesc.Texture2D.MipSlice = 0;
		DX::ThrowIfFailed(a_d3d11Device->CreateRenderTargetView(resource11, &rtvDesc, &rtv));
	}
}

DXGISwapChainProxy::DXGISwapChainProxy(IDXGISwapChain4* a_swapChain)
{
	swapChain = a_swapChain;
}

/****IUnknown****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::QueryInterface(REFIID riid, void** ppvObj)
{
	if (!ppvObj)
		return E_POINTER;
	*ppvObj = nullptr;
	if (riid == __uuidof(IUnknown) ||
		riid == __uuidof(IDXGIObject) ||
		riid == __uuidof(IDXGIDeviceSubObject) ||
		riid == __uuidof(IDXGISwapChain) ||
		riid == __uuidof(IDXGISwapChain1) ||
		riid == __uuidof(IDXGISwapChain2) ||
		riid == __uuidof(IDXGISwapChain3) ||
		riid == __uuidof(IDXGISwapChain4)) {
		AddRef();
		*ppvObj = this;
		return S_OK;
	}
	return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE DXGISwapChainProxy::AddRef()
{
	return swapChain->AddRef();
}

ULONG STDMETHODCALLTYPE DXGISwapChainProxy::Release()
{
	return swapChain->Release();
}

/****IDXGIObject****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetPrivateData(_In_ REFGUID Name, UINT DataSize, _In_reads_bytes_(DataSize) const void* pData)
{
	return swapChain->SetPrivateData(Name, DataSize, pData);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetPrivateDataInterface(_In_ REFGUID Name, _In_opt_ const IUnknown* pUnknown)
{
	return swapChain->SetPrivateDataInterface(Name, pUnknown);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetPrivateData(_In_ REFGUID Name, _Inout_ UINT* pDataSize, _Out_writes_bytes_(*pDataSize) void* pData)
{
	return swapChain->GetPrivateData(Name, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetParent(_In_ REFIID riid, _COM_Outptr_ void** ppParent)
{
	return swapChain->GetParent(riid, ppParent);
}

/****IDXGIDeviceSubObject****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetDevice(_In_ REFIID riid, _COM_Outptr_ void** ppDevice)
{
	return DX12SwapChain::GetSingleton()->GetDevice(riid, ppDevice);
}

/****IDXGISwapChain****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::Present(UINT SyncInterval, UINT Flags)
{
	return DX12SwapChain::GetSingleton()->Present(SyncInterval, Flags);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetBuffer(UINT, _In_ REFIID riid, _COM_Outptr_ void** ppSurface)
{
	return DX12SwapChain::GetSingleton()->GetBuffer(riid, ppSurface);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetFullscreenState(BOOL, _In_opt_ IDXGIOutput*)
{
	return S_OK;
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetFullscreenState(_Out_opt_ BOOL* pFullscreen, _COM_Outptr_opt_result_maybenull_ IDXGIOutput** ppTarget)
{
	return swapChain->GetFullscreenState(pFullscreen, ppTarget);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetDesc(_Out_ DXGI_SWAP_CHAIN_DESC* pDesc)
{
	const HRESULT hr = swapChain->GetDesc(pDesc);
	// GetBuffer hands out the game-side texture, which keeps the game's format even when an HDR
	// add-on changed the real swap chain's; report that one, so D3D11 code (the game, overlays)
	// creates views that match the buffer it gets.
	if (SUCCEEDED(hr) && pDesc)
		pDesc->BufferDesc.Format = DX12SwapChain::GetSingleton()->swapChainDesc.Format;
	return hr;
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::ResizeBuffers(UINT , UINT , UINT , DXGI_FORMAT , UINT )
{
	return S_OK;
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::ResizeTarget(_In_ const DXGI_MODE_DESC*)
{
	return S_OK;
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetContainingOutput(_COM_Outptr_ IDXGIOutput** ppOutput)
{
	return swapChain->GetContainingOutput(ppOutput);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetFrameStatistics(_Out_ DXGI_FRAME_STATISTICS* pStats)
{
	return swapChain->GetFrameStatistics(pStats);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetLastPresentCount(_Out_ UINT* pLastPresentCount)
{
	return swapChain->GetLastPresentCount(pLastPresentCount);
}

/****IDXGISwapChain1****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetDesc1(_Out_ DXGI_SWAP_CHAIN_DESC1* pDesc)
{
	const HRESULT hr = swapChain->GetDesc1(pDesc);
	if (SUCCEEDED(hr) && pDesc)
		pDesc->Format = DX12SwapChain::GetSingleton()->swapChainDesc.Format;
	return hr;
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetFullscreenDesc(_Out_ DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc)
{
	return swapChain->GetFullscreenDesc(pDesc);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetHwnd(_Out_ HWND* pHwnd)
{
	return swapChain->GetHwnd(pHwnd);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetCoreWindow(_In_ REFIID refiid, _COM_Outptr_ void** ppUnk)
{
	return swapChain->GetCoreWindow(refiid, ppUnk);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::Present1(UINT SyncInterval, UINT PresentFlags, _In_ const DXGI_PRESENT_PARAMETERS*)
{
	return DX12SwapChain::GetSingleton()->Present(SyncInterval, PresentFlags);
}

BOOL STDMETHODCALLTYPE DXGISwapChainProxy::IsTemporaryMonoSupported()
{
	return swapChain->IsTemporaryMonoSupported();
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetRestrictToOutput(_COM_Outptr_ IDXGIOutput** ppRestrictToOutput)
{
	return swapChain->GetRestrictToOutput(ppRestrictToOutput);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetBackgroundColor(_In_ const DXGI_RGBA* pColor)
{
	return swapChain->SetBackgroundColor(pColor);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetBackgroundColor(_Out_ DXGI_RGBA* pColor)
{
	return swapChain->GetBackgroundColor(pColor);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetRotation(_In_ DXGI_MODE_ROTATION Rotation)
{
	return swapChain->SetRotation(Rotation);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetRotation(_Out_ DXGI_MODE_ROTATION* pRotation)
{
	return swapChain->GetRotation(pRotation);
}

/****IDXGISwapChain2****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetSourceSize(UINT Width, UINT Height)
{
	return swapChain->SetSourceSize(Width, Height);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetSourceSize(_Out_ UINT* pWidth, _Out_ UINT* pHeight)
{
	return swapChain->GetSourceSize(pWidth, pHeight);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetMaximumFrameLatency(UINT MaxLatency)
{
	return swapChain->SetMaximumFrameLatency(MaxLatency);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetMaximumFrameLatency(_Out_ UINT* pMaxLatency)
{
	return swapChain->GetMaximumFrameLatency(pMaxLatency);
}

HANDLE STDMETHODCALLTYPE DXGISwapChainProxy::GetFrameLatencyWaitableObject()
{
	return swapChain->GetFrameLatencyWaitableObject();
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix)
{
	return swapChain->SetMatrixTransform(pMatrix);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetMatrixTransform(_Out_ DXGI_MATRIX_3X2_F* pMatrix)
{
	return swapChain->GetMatrixTransform(pMatrix);
}

/****IDXGISwapChain3****/
UINT STDMETHODCALLTYPE DXGISwapChainProxy::GetCurrentBackBufferIndex()
{
	return DX12SwapChain::GetSingleton()->frameIndex;
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::CheckColorSpaceSupport(_In_ DXGI_COLOR_SPACE_TYPE ColorSpace, _Out_ UINT* pColorSpaceSupport)
{
	return swapChain->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetColorSpace1(_In_ DXGI_COLOR_SPACE_TYPE ColorSpace)
{
	const HRESULT hr = swapChain->SetColorSpace1(ColorSpace);
	if (SUCCEEDED(hr)) {
		DX12SwapChain::GetSingleton()->colorSpace = ColorSpace;
		REX::INFO("[FG] swap chain SetColorSpace1({}) succeeded", static_cast<int>(ColorSpace));
	} else {
		REX::WARN("[FG] swap chain SetColorSpace1({}) failed (hr={:#010x})", static_cast<int>(ColorSpace),
			static_cast<std::uint32_t>(hr));
	}
	return hr;
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::ResizeBuffers1(_In_ UINT, _In_ UINT, _In_ UINT, _In_ DXGI_FORMAT, _In_ UINT,
	_In_reads_(BufferCount) const UINT*, _In_reads_(BufferCount) IUnknown* const*)
{
	return S_OK;
}

/****IDXGISwapChain4****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetHDRMetaData(_In_ DXGI_HDR_METADATA_TYPE Type, _In_ UINT Size, _In_reads_opt_(Size) void* pMetaData)
{
	return swapChain->SetHDRMetaData(Type, Size, pMetaData);
}
