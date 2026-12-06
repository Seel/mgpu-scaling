#pragma once

#include <Windows.Foundation.h>
#include <stdio.h>
#include <winrt/base.h>
#include <wrl\client.h>
#include <wrl\wrappers\corewrappers.h>

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_5.h>

#include <array>
#include <atomic>
#include <string>

#include "Buffer.h"
#include "CrossAdapterBridge.h"
#include "DisplayThread.h"

class WrappedResource
{
public:
	WrappedResource(D3D11_TEXTURE2D_DESC a_texDesc, ID3D11Device5* a_d3d11Device, ID3D12Device* a_d3d12Device);

	ID3D11Texture2D* resource11 = nullptr;
	ID3D11ShaderResourceView* srv = nullptr;
	ID3D11UnorderedAccessView* uav = nullptr;
	ID3D11RenderTargetView* rtv = nullptr;
	winrt::com_ptr<ID3D12Resource> resource;
};

struct DXGISwapChainProxy : IDXGISwapChain4
{
public:
	DXGISwapChainProxy(IDXGISwapChain4* a_swapChain);

	IDXGISwapChain4* swapChain;

	/****IUnknown****/
	virtual HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObj) override;
	virtual ULONG STDMETHODCALLTYPE AddRef() override;
	virtual ULONG STDMETHODCALLTYPE Release() override;

	/****IDXGIObject****/
	virtual HRESULT STDMETHODCALLTYPE SetPrivateData(_In_ REFGUID Name, UINT DataSize, _In_reads_bytes_(DataSize) const void* pData) override;
	virtual HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(_In_ REFGUID Name, _In_opt_ const IUnknown* pUnknown) override;
	virtual HRESULT STDMETHODCALLTYPE GetPrivateData(_In_ REFGUID Name, _Inout_ UINT* pDataSize, _Out_writes_bytes_(*pDataSize) void* pData) override;
	virtual HRESULT STDMETHODCALLTYPE GetParent(_In_ REFIID riid, _COM_Outptr_ void** ppParent) override;

	/****IDXGIDeviceSubObject****/
	virtual HRESULT STDMETHODCALLTYPE GetDevice(_In_ REFIID riid, _COM_Outptr_ void** ppDevice) override;

	/****IDXGISwapChain****/
	virtual HRESULT STDMETHODCALLTYPE Present(UINT SyncInterval, UINT Flags) override;
	virtual HRESULT STDMETHODCALLTYPE GetBuffer(UINT Buffer, _In_ REFIID riid, _COM_Outptr_ void** ppSurface) override;
	virtual HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL Fullscreen, _In_opt_ IDXGIOutput* pTarget) override;
	virtual HRESULT STDMETHODCALLTYPE GetFullscreenState(_Out_opt_ BOOL* pFullscreen, _COM_Outptr_opt_result_maybenull_ IDXGIOutput** ppTarget) override;
	virtual HRESULT STDMETHODCALLTYPE GetDesc(_Out_ DXGI_SWAP_CHAIN_DESC* pDesc) override;
	virtual HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags) override;
	virtual HRESULT STDMETHODCALLTYPE ResizeTarget(_In_ const DXGI_MODE_DESC* pNewTargetParameters) override;
	virtual HRESULT STDMETHODCALLTYPE GetContainingOutput(_COM_Outptr_ IDXGIOutput** ppOutput) override;
	virtual HRESULT STDMETHODCALLTYPE GetFrameStatistics(_Out_ DXGI_FRAME_STATISTICS* pStats) override;
	virtual HRESULT STDMETHODCALLTYPE GetLastPresentCount(_Out_ UINT* pLastPresentCount) override;

	/****IDXGISwapChain1****/
	virtual HRESULT STDMETHODCALLTYPE GetDesc1(_Out_ DXGI_SWAP_CHAIN_DESC1* pDesc) override;
	virtual HRESULT STDMETHODCALLTYPE GetFullscreenDesc(_Out_ DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc) override;
	virtual HRESULT STDMETHODCALLTYPE GetHwnd(_Out_ HWND* pHwnd) override;
	virtual HRESULT STDMETHODCALLTYPE GetCoreWindow(_In_ REFIID refiid, _COM_Outptr_ void** ppUnk) override;
	virtual HRESULT STDMETHODCALLTYPE Present1(UINT SyncInterval, UINT PresentFlags, _In_ const DXGI_PRESENT_PARAMETERS* pPresentParameters) override;
	virtual BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override;
	virtual HRESULT STDMETHODCALLTYPE GetRestrictToOutput(_COM_Outptr_ IDXGIOutput** ppRestrictToOutput) override;
	virtual HRESULT STDMETHODCALLTYPE SetBackgroundColor(_In_ const DXGI_RGBA* pColor) override;
	virtual HRESULT STDMETHODCALLTYPE GetBackgroundColor(_Out_ DXGI_RGBA* pColor) override;
	virtual HRESULT STDMETHODCALLTYPE SetRotation(_In_ DXGI_MODE_ROTATION Rotation) override;
	virtual HRESULT STDMETHODCALLTYPE GetRotation(_Out_ DXGI_MODE_ROTATION* pRotation) override;

	/****IDXGISwapChain2****/
	virtual HRESULT STDMETHODCALLTYPE SetSourceSize(UINT Width, UINT Height) override;
	virtual HRESULT STDMETHODCALLTYPE GetSourceSize(_Out_ UINT* pWidth, _Out_ UINT* pHeight) override;
	virtual HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT MaxLatency) override;
	virtual HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(_Out_ UINT* pMaxLatency) override;
	virtual HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override;
	virtual HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix) override;
	virtual HRESULT STDMETHODCALLTYPE GetMatrixTransform(_Out_ DXGI_MATRIX_3X2_F* pMatrix) override;

	/****IDXGISwapChain3****/
	virtual UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override;
	virtual HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(_In_ DXGI_COLOR_SPACE_TYPE ColorSpace, _Out_ UINT* pColorSpaceSupport) override;
	virtual HRESULT STDMETHODCALLTYPE SetColorSpace1(_In_ DXGI_COLOR_SPACE_TYPE ColorSpace) override;
	virtual HRESULT STDMETHODCALLTYPE ResizeBuffers1(_In_ UINT BufferCount, _In_ UINT Width, _In_ UINT Height, _In_ DXGI_FORMAT Format, _In_ UINT SwapChainFlags, _In_reads_(BufferCount) const UINT* pCreationNodeMask, _In_reads_(BufferCount) IUnknown* const* ppPresentQueue) override;

	/****IDXGISwapChain4****/
	virtual HRESULT STDMETHODCALLTYPE SetHDRMetaData(_In_ DXGI_HDR_METADATA_TYPE Type, _In_ UINT Size, _In_reads_opt_(Size) void* pMetaData) override;
};

// The render GPU's slack: D3D11 timestamps on the game's context at the end of each frame (top of
// Present), at the first command recorded after Present returned (the GPU only reaches it once the
// next frame's work is submitted), and at the end of the next frame. The gap between the first two
// is time the render GPU had nothing to execute: it finished the frame before the game had sent
// any of the next one (the game was waiting in Present, simulating, or held by the frame limiter).
// Read back a few frames later without waiting; reported every 10 s.
class RenderGpuTimer
{
public:
	void FrameEnd(ID3D11Device* a_device, ID3D11DeviceContext* a_context);  // top of Present
	void NextFrameStart(ID3D11DeviceContext* a_context);                     // last thing before Present returns
	void Collect(ID3D11DeviceContext* a_context);
	void DiscardOpen(ID3D11DeviceContext* a_context);
	// "idle between frames ..." for the 10 s line; empty when nothing was measured.
	std::string TakeSummary();

private:
	static constexpr UINT kRecords = 8;
	struct Record
	{
		winrt::com_ptr<ID3D11Query> disjoint;
		winrt::com_ptr<ID3D11Query> end;
		winrt::com_ptr<ID3D11Query> start;
		winrt::com_ptr<ID3D11Query> nextEnd;
		bool open = false;     // end issued, start/nextEnd still to come
		bool started = false;  // start issued
		bool pending = false;  // closed, waiting for its data
	};
	bool Create(ID3D11Device* a_device);

	std::array<Record, kRecords> records;
	UINT current = kRecords;  // the open record, kRecords if none
	UINT next = 0;
	bool created = false;
	bool failed = false;

	double idleSum = 0.0, idleMax = 0.0, spanSum = 0.0, spanMax = 0.0;
	UINT64 samples = 0, idleFrames = 0, skipped = 0;
};

class DX12SwapChain
{
public:
	static DX12SwapChain* GetSingleton()
	{
		// Never destroyed: at DLL_PROCESS_DETACH of an ending process the GPU drivers are already gone, and a
		// destructor would release D3D12 objects into them (CrossAdapterBridge::OnProcessExit).
		static DX12SwapChain* singleton = new DX12SwapChain();
		return singleton;
	}

	winrt::com_ptr<ID3D12Device> d3d12Device;
	winrt::com_ptr<ID3D12CommandQueue> commandQueue;
	// Frames in flight: the FFX swap chain's buffer count and the number of every per-frame
	// resource (FrameSlots.h). 3 with bExtraFrameInFlight in second-GPU mode, else 2.
	UINT frameSlots = 2;

	winrt::com_ptr<ID3D12CommandAllocator> commandAllocators[kMaxFrameSlots];
	winrt::com_ptr<ID3D12GraphicsCommandList4> commandLists[kMaxFrameSlots];

	IDXGISwapChain4* swapChain;

	// The swap chain as the game asked for it: its format is the one the game renders (RGBA8) and
	// the D3D11 side (interop textures, lanes) uses.
	DXGI_SWAP_CHAIN_DESC1 swapChainDesc;
	// The format the back buffers really have (read from the buffers: ReShade's GetDesc1 reports the
	// requested one). An HDR add-on (ReShade's AutoHDR) can make it R10G10B10A2 or
	// R16G16B16A16_FLOAT; everything that writes the back buffer follows it.
	DXGI_FORMAT displayFormat = DXGI_FORMAT_UNKNOWN;
	// Color space set through SetColorSpace1 on the proxy (e.g. G2084/P2020 from native HDR mods such as FO4Isotope).
	DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;

	Texture2D* swapChainBufferProxy;
	WrappedResource* swapChainBufferProxyENB;

	WrappedResource* swapChainBufferWrapped[kMaxFrameSlots]{};

	winrt::com_ptr<ID3D11Device5> d3d11Device;
	winrt::com_ptr<ID3D11DeviceContext4> d3d11Context;

	winrt::com_ptr<ID3D11Fence> d3d11Fence;
	winrt::com_ptr<ID3D12Fence> d3d12Fence;

	winrt::com_ptr<ID3D12Resource> swapChainBuffers[kMaxFrameSlots];

	// Test branch: with bSendHudlessFrame = 0 in second-GPU mode, FFX still gets a colour resource
	// to interpolate: a copy of the composited back buffer (so the UI difference is zero and the
	// HUD ends up inside the interpolation, as it is on one GPU). Created on first use.
	winrt::com_ptr<ID3D12Resource> hudlessStandIn[kMaxFrameSlots];
	ID3D12Resource* HudlessStandInFor(UINT a_slot);

	// The slot the game thread's frame uses (its D3D11 work, the hooks, the bridge's side A). Without the
	// display thread it is FFX's back-buffer index after each Present; with it the game thread counts on
	// by itself (FFX hands out its buffers in turn), and the display side checks the two agree.
	UINT frameIndex = 0;
	UINT64 fenceValue = 0;

	// Diagnostics: game frames rendered vs frames actually presented (the game's own plus
	// FSR3-generated ones), reported every 10 s by Present(). The presented count is added by whichever
	// thread calls FFX's Present.
	UINT lastPresentCount = 0;
	UINT64 statGameFrames = 0;
	std::atomic<UINT64> statPresentedFrames{ 0 };
	LARGE_INTEGER statPresentStart{};
	RenderGpuTimer renderGpuTimer;

	// Second-GPU mode (DisplayThread.h): the render GPU's cross-adapter copies (TransferThread) and
	// the display GPU's half of each frame + FFX's Present (DisplayThread).
	TransferThread transferThread;
	DisplayThread displayThread;
	bool displayThreadChecked = false;  // the setting was looked at (once, after setup)

	LARGE_INTEGER qpf;

	DXGISwapChainProxy* swapChainProxy = nullptr;

	// Secondary-GPU mode (bFrameGenOnSecondaryGPU). d3d12Device is then the device on the
	// display GPU that runs FFX frame generation and owns the swap chain; interopDevice is
	// on the game's adapter and is the one that opens the D3D11 shared textures/fence.
	// In single-GPU mode interopDevice is null and GetInteropDevice() returns d3d12Device.
	winrt::com_ptr<ID3D12Device> interopDevice;
	bool secondaryGPU = false;
	int finalFrameLane = -1;

	// Render-GPU D3D11 frame-boundary swap chain (bRenderGPUPresent, plans/SLOW-SESSIONS.md H1.3):
	// gives the render GPU's D3D11 driver (e.g. nvwgf2umx.dll) a real Present every frame in borderless
	// windowed mode so per-frame driver heuristics/optimizations never stall.
	bool swapChainWindowed = true;
	HWND renderPresentHwnd = nullptr;
	winrt::com_ptr<IDXGISwapChain1> renderPresentSwapChain;
	bool renderPresentAllowTearing = false;
	bool renderPresentFailed = false;
	void CreateRenderGPUPresentSwapChain();

	ID3D12Device* GetInteropDevice() const { return interopDevice ? interopDevice.get() : d3d12Device.get(); }

	void CreateD3D12Device(IDXGIAdapter* a_adapter);
	// Tries the two-device setup; falls back to CreateD3D12Device(a_gameAdapter) on any failure.
	void CreateD3D12DevicesSecondaryGPU(IDXGIAdapter* a_gameAdapter, HWND a_window);
	void CreateD3D12CommandQueues();
	void CreateSwapChain(IDXGIFactory5* a_dxgiFactory, DXGI_SWAP_CHAIN_DESC swapChainDesc);
	void CreateSwapChainFSR3(IDXGIFactory5* a_dxgiFactory, DXGI_SWAP_CHAIN_DESC a_swapChainDesc);
	void CreateSwapChainDLSSG(IDXGIFactory5* a_dxgiFactory, DXGI_SWAP_CHAIN_DESC a_swapChainDesc);
	bool CreateSwapChainXeSS(IDXGIFactory5* a_dxgiFactory, DXGI_SWAP_CHAIN_DESC a_swapChainDesc);

	void CreateInterop();

	DXGISwapChainProxy* GetSwapChainProxy();
	void SetD3D11Device(ID3D11Device* a_d3d11Device);
	void SetD3D11DeviceContext(ID3D11DeviceContext* a_d3d11Context);

	HRESULT GetBuffer(REFIID riid, void** ppSurface);
	// Frame generation on a second GPU: called from the frame hook at which a group of lanes
	// becomes final (world pass, HUD-less capture), so their PCIe copy starts before Present.
	void TransferEarlyLanes(CrossAdapterBridge::LaneTiming a_timing);
	// PostDisplay of a frame upscaled on the display GPU, after SecondaryUpscale::BeginFrame: FSR 4.1 is
	// queued now, or by the display thread in turn.
	void StartUpscale(UINT a_slot);
	// The game's Present (game thread): its own half of the frame, then the display half, inline or by
	// handing the frame to the display thread.
	HRESULT Present(UINT SyncInterval, UINT Flags);
	// The display GPU's half of one frame: the rest of the unpack, the frame's direct list (composite,
	// frame generation's prepare), FFX's Present and the display-side statistics. On the game thread
	// (inline) or the display thread. Never touches D3D11 in second-GPU mode. Returns whether frame
	// generation ran for the frame.
	bool PresentDisplaySide(const FramePacket& a_packet);
	// The worker threads' work items (TransferThread::Run, DisplayThread::Run).
	void RunTransferWork(TransferThread::Work& a_work);
	void RunDisplayWork(DisplayThread::Work& a_work);
	HRESULT GetDevice(_In_ REFIID riid, _COM_Outptr_ void** ppDevice);

private:
	// Once, at the first Present after the frame-generation resources exist: starts the display thread
	// in second-GPU mode with FSR3 frame generation (everything else presents from the game thread).
	void StartDisplayThread();
};
