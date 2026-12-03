# Native HDR (`FO4Isotope`) Crash & Multi-GPU Upscaling Plan

Date: 2026-12-03  
Mod tested: `FO4Isotope.dll` v1.3.5 (Fallout 4 OG 1.10.163, native HDR10 `R10G10B10A2_UNORM` + PQ `G2084/P2020`, ReShade AutoHDR disabled).

## 1. Root Cause of the Startup Crash

From Windows Application Error (`16:44:44`), `FO4Isotope.pdb`, `MGPUScaling.log`, and `ReShade.log`:

- **Faulting symbol:** `FO4Isotope.dll+0x5e3e2` -> `fo4hdr::ClassifyCreatedHdrCandidate + 0x172` (`DeviceHooks.cpp:691`), `0xC0000005` access violation.
- **Exact sequence:**
  1. `FO4Isotope` promotes `pSwapChainDesc->BufferDesc.Format` to `DXGI_FORMAT_R10G10B10A2_UNORM` (24) before `MGPUScaling`'s `hk_D3D11CreateDeviceAndSwapChain` creates the D3D12 FFX swap chain and returns `DXGISwapChainProxy*`.
  2. Immediately after `D3D11CreateDeviceAndSwapChain` returns, `FO4Isotope` runs `fo4hdr::ClassifyCreatedHdrCandidate` on `*ppSwapChain`:
     - Calls `swapChain->QueryInterface(IID_IDXGISwapChain3, &sc3)` (`0x5e3c4`).
     - Calls `sc3->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &support)` at vtable offset `+0x128` (slot 37, `0x5e3e2`).
  3. `DXGISwapChainProxy` (`overlay/plugins/FrameGeneration/src/DX12SwapChain.h`) only inherits from `IDXGISwapChain` (18 vtable slots, `0..17`).
  4. `DXGISwapChainProxy::QueryInterface` (`DX12SwapChain.cpp:1430-1436`) forwards any `riid` to the underlying `IDXGISwapChain4*` and, when that returns `S_OK`, overwrites `*ppvObj = this` — handing back an 18-slot vtable as an `IDXGISwapChain3*`.
  5. Calling slot 37 reads past the end of the vtable -> instant `0xC0000005` crash.
- **Why plain single-GPU mode didn't crash:** Plain mode leaves Fallout 4's real D3D11 `IDXGISwapChain` (which is a real `IDXGISwapChain4`) in place instead of returning `DXGISwapChainProxy`.

## 2. Secondary Breakages Under Native HDR10 (`R10G10B10A2_UNORM`)

Previously, HDR only came from ReShade AutoHDR *after* Fallout 4 rendered SDR `R8G8B8A8_UNORM`. With `FO4Isotope`, the game's own frame buffer (`swapChainDesc.Format`) is already `DXGI_FORMAT_R10G10B10A2_UNORM` (PQ HDR10), so every place that hardcodes `R8G8B8A8_UNORM` or sRGB breaks:

1. **`DXGISwapChainProxy` (`DX12SwapChain.h`, `DX12SwapChain.cpp`):**
   - Must inherit from `IDXGISwapChain4` so `IDXGISwapChain1/2/3/4` vtable calls are valid.
   - `QueryInterface` must only return `this` for `IUnknown`, `IDXGIObject`, `IDXGIDeviceSubObject`, `IDXGISwapChain`, `IDXGISwapChain1`, `IDXGISwapChain2`, `IDXGISwapChain3`, `IDXGISwapChain4` (and `E_NOINTERFACE` with `*ppvObj = nullptr` otherwise).
   - Forward `CheckColorSpaceSupport`, `SetColorSpace1` (also logging and recording the active color space), `SetHDRMetaData`, `GetDesc1` (reporting `swapChainDesc.Format` like `GetDesc`), `Present1` (routing through `DX12SwapChain::Present`), `GetCurrentBackBufferIndex` (returning `frameIndex` to avoid racing `DisplayThread`), `ResizeBuffers1` (no-op `S_OK` like `ResizeBuffers`), and the remaining `IDXGISwapChain1/2` getters/setters.
2. **`Upscaling::CreateFrameGenerationResources()` (`FrameGeneration/src/Upscaling.cpp:308`):**
   - `HUDLessBufferShared` is hardcoded to `DXGI_FORMAT_R8G8B8A8_UNORM`. In D3D11, `CopySubresourceRegion` from an `R10G10B10A2_UNORM` `kFrameBuffer` into `R8G8B8A8_UNORM` is silently dropped (incompatible format families) -> black scene lane.
   - Fix: use `dx12SwapChain->swapChainDesc.Format`.
3. **`Upscaling::CreateSceneBlit()` (`FrameGeneration/src/Upscaling.cpp:1149, 1180`):**
   - Rejects any `swapChainDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM` (which disables secondary-GPU FSR 4.1!) and creates `sceneBlitTarget` as `R8G8B8A8_UNORM`.
   - Fix: allow `R8G8B8A8_UNORM`, `R10G10B10A2_UNORM`, and `R16G16B16A16_FLOAT` (checking D3D11 typed UAV support if needed) and create `sceneBlitTarget` in `swapChainDesc.Format`.
4. **`UITiles::Initialize()` (`FrameGeneration/src/UITiles.cpp:72`):**
   - Hardcodes `srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM` when viewing `sceneBlitTarget`.
   - Fix: read format from `a_background->GetDesc()`.
5. **`SecondaryUpscale` (`SecondaryUpscale.h`, `SecondaryUpscale.cpp`):**
   - Pass `a_sourceFormat` (`swapChainDesc.Format`) into `Initialize()`.
   - `convert = (a_displayFormat != a_sourceFormat)` (with `FO4Isotope` alone, both are `R10G10B10A2_UNORM`, so `convert == false` and native/menu frames use a direct copy without an extra `Copy` pass; ReShade AutoHDR still has `sourceFormat == RGBA8 != displayFormat` so `convert == true` is preserved).
   - `outputs[slot]` (FSR 4.1 output) uses `sourceFormat` instead of hardcoded `R8G8B8A8_UNORM`.
   - `BindLanes()` and `WriteFinishedDescriptors()` create SRVs with `sourceFormat` (or each resource's own format) instead of hardcoded `R8G8B8A8_UNORM`.
   - `TrySubmit()` sets `dispatch.flags`:
     - `R10G10B10A2_UNORM` -> `FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_PQ`
     - `R16G16B16A16_FLOAT` -> `0` (linear scRGB HDR)
     - `R8G8B8A8_UNORM` -> `FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB`
6. **`SecondaryUpscaleCS.hlsl` (`overlay/package/F4SE/Plugins/FrameGeneration/SecondaryUpscaleCS.hlsl:72`):**
   - `Composite` hardcodes 8-bit quantization (`round(saturate(...) * 255.0) / 255.0`) to match the 3090's `Blit` target.
   - Fix: pass `BACKGROUND_QUANTIZE` compile define (`255.0` for 8-bit UNORM, `1023.0` for `R10G10B10A2_UNORM`, `0.0` for float/scRGB where no UNORM quantization/saturate is applied).
7. **`FidelityFX` (`FidelityFX.h`, `FidelityFX.cpp`):**
   - `CreateUpscaler()` takes `DXGI_FORMAT a_sourceFormat`: sets `FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE` for linear float HDR (`R16G16B16A16_FLOAT`) and `FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE` for UNORM sRGB / PQ (`R8G8B8A8_UNORM` / `R10G10B10A2_UNORM`).
   - `CreateContexts()`: tracks `sourceFormat = a_desc->Format`, sets `hudless.hudlessBackBufferFormat = ffxApiGetSurfaceFormatDX12(sourceFormat)`, sets `hudlessFormatKnown = sdk24 || displayFormat == sourceFormat`, and sets `FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE` when `sourceFormat` is native HDR (`R10G10B10A2_UNORM` or `R16G16B16A16_FLOAT`).
   - `Present()` (`bSendHudlessFrame == 0` stand-in check): compares `displayFormat != swapChainDesc.Format` instead of `!= R8G8B8A8_UNORM`.
   - `FrameGenerationCallback`: logs once on first dispatch the transfer function FFX received (for diagnostics).

## 3. Execution Steps & Status

- [x] Diagnose crash from Event Log, `FO4Isotope.pdb`, `MGPUScaling.log`, `ReShade.log`
- [x] Audit all `R8G8B8A8_UNORM` / sRGB / HDR touchpoints across the codebase
- [x] Upgrade `DXGISwapChainProxy` to `IDXGISwapChain4`
- [x] Propagate `sourceFormat` & HDR10 PQ flags across `DX12SwapChain`, `FidelityFX`, `SecondaryUpscale`, `SecondaryUpscaleCS.hlsl`, `Upscaling`, `UITiles`
- [x] Build with `build-local.ps1` (0 warnings under `/W4 /WX`) and verify shader compilation (`fxc`)

## 4. Phase 1 In-Game Result (2026-12-03 17:54)

- **Startup crash fixed!** `SetColorSpace1(12)` succeeded, `FO4Isotope` + `MGPUScaling` ran without crashing, FFX FG received `transferFunction=1 (PQ), luminance=[0.2, 1107.2]`, 135 fps presented / 50% generated.
- **Why the top-left 2560x1440 jittered corner appeared:**
  - `FO4Isotope` wraps our `DXGISwapChainProxy` (`R10G10B10A2_UNORM`, format 24) inside its own `fo4hdr::PresentationSwapChain`, whose `GetBuffer(0)` returns an **`R16G16B16A16_FLOAT` (format 10)** proxy texture (`kFrameBuffer`).
  - At `PostDisplay()`, `MGPUScaling` created `HUDLessBufferShared` and `sceneBlitTarget` as `format 24` (`swapChainDesc.Format`) instead of `kFrameBuffer`'s actual `format 10` (`R16G16B16A16_FLOAT`).
  - D3D11 silently dropped both `CopySubresourceRegion(HUDLess [fmt 24], kFrameBuffer [fmt 10])` (leaving `scene` all black) and `CopyResource(kFrameBuffer [fmt 10], sceneBlitTarget [fmt 24])` (leaving the raw 2560x1440 jittered corner untouched in `kFrameBuffer`).
  - At `Present()`, `FO4Isotope`'s `DrawPresentation` (`PresentPixels.ps.hlsl`) encoded `kFrameBuffer` (raw 2560x1440 corner + 4K UI) into `swapChainBufferProxy` (`R10G10B10A2_UNORM` PQ). On the 9060 XT, `Composite` saw `background = 0, upscaled = 0`, so `out = final` (raw top-left 2560x1440 corner).
- **Secondary observation:** FSR 4.1.2 on `R10G10B10A2_UNORM` + `FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_PQ` took **13.47 ms** (vs ~3.8 ms in SDR). Switching FSR 4.1.2 to `kFrameBuffer`'s native `R16G16B16A16_FLOAT` (`FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE`) will immediately show whether FP16 HDR restores ~4 ms upscaling.

## 5. Phase 2 Plan: FP16 Proxy Scene + `FO4Isotope` Presentation Mapping Bridge

Chosen over `HostedPresentation = 1` because Standalone Isotope keeps `RenderPrecision = High` (16-bit lighting targets), keeps Community Shaders' conflicting HDR/Upscaling/FG disabled, keeps Isotope's DearModdingUI live HDR settings (`DisplayPeakNits`, `UiPaperWhiteNits`, `OpenDRT`/`GT7`/`AgX`/`ACES2`), and keeps the 4K `final frame` PCIe lane at 31.6 MB (`R10G10B10A2_UNORM`) instead of 63.3 MB.

1. **`D:\projects\fo4-isotope` (`src/graphics/passes/PresentationPass.cpp`):**
   - Save the 48-byte `CompositionConstants` passed to `DrawPresentation(...)` and export:
     `extern "C" __declspec(dllexport) bool FO4Isotope_GetLastPresentationMapping(void* outConstants, uint32_t byteSize) noexcept`
   - Build `FO4Isotope.dll` (`scripts/build.ps1 -Mode releasedbg`).
2. **`D:\projects\mgpu-scaling`:**
   - **`Upscaling.cpp` (`CreateFrameGenerationResources`, `CreateSceneBlit`):** inspect `kFrameBuffer`'s actual texture format (`fbFormat`, e.g. `R16G16B16A16_FLOAT` under Isotope) rather than `swapChainDesc.Format`, and create `HUDLessBufferShared` and `sceneBlitTarget` in `fbFormat`.
   - **`DisplayThread.h` / `DX12SwapChain.cpp`:** add `IsotopeMapping` (the 48-byte `CompositionConstants` + `bool hasIsotopeMapping`) to `FramePacket`, populated once per frame in `Present()` via `FO4Isotope_GetLastPresentationMapping` (zero GPU sync, ~5 ns memcpy).
   - **`FidelityFX.h/.cpp`:** add `DestroyUpscaler()` so `SecondaryUpscale::BindLanes()` can recreate FSR 4.1 for `sceneFormat` (`R16G16B16A16_FLOAT` with `FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE`) when `sceneFormat != swapChainDesc.Format`.
   - **`SecondaryUpscale.h/.cpp` & `SecondaryUpscaleCS.hlsl`:**
     - When `sceneFormat != displayFormat` and `sceneFormat == R16G16B16A16_FLOAT` (Isotope FP16 scene -> HDR10 PQ swap chain):
       - Recreate FSR 4.1 and `outputs[slot]` in `R16G16B16A16_FLOAT`, and allocate `hudlessOutputs[slot]` in `displayFormat` (`R10G10B10A2_UNORM`, UAV) for FFX FG's `HUDLessColor`.
       - Add `CompositeMapped` compute shader entry point (root constants: 4 DWORD `BlitConstants` + 12 DWORD `IsotopeMapping` = 16 DWORDs; UAVs: `u0` = `composite`, `u1` = `hudlessOutputs[slot]`) implementing Isotope's exact `PresentPixels` + `SceneLayers` + `DisplayMath` + `SharedUiTransfer` math on both `f16tof32(f32tof16(SceneBilinear(scene)))` (for exact 10-bit PQ UI diff against `final`) and `upscaled` (written to `u1` for FFX FG and composited into `u0` for the swap chain).
     - `SecondaryUpscale::Output(slot)` returns `hudlessOutputs[slot]` when mapped, else `outputs[slot]`.
   - Build `MGPUScaling` with `build-local.ps1` (0 warnings) and verify all HLSL entry points with `fxc /WX`.

## 6. Phase 3 Diagnosis & Fixes (2026-12-03 18:30 Run: Low FPS + Residual Jitter)

Phase 2 produced full-screen 4K HDR10 output with FSR 4.1.2 active, but the 18:30–18:33 run showed two issues:

### A. Low FPS (~59–60 game / ~118–120 presented) — NOT PCIe Bandwidth
- Total PCIe grew from 73.8 MB/frame to 87.9 MB/frame (+14.1 MB for FP16 1440p `scene`), taking `9.00 ms` (`~9.53 GB/s`), still well inside the 14.1 ms (71 fps) budget with `D3D11 gate pending 0/604`.
- Comparing FG OFF vs FG ON in the **same** run proved the real culprit:
  - **FG OFF (menu open, still upscaling 552/552 frames in FP16 + `CompositeMapped`):** `FSR 4.1.2 = 4.42 ms`, `UI composite + copy = 0.79 ms`, `game thread waited = 0.00 ms`.
  - **FG ON (gameplay, 50% generated):** `FSR 4.1.2` tripled to **`13.59 ms`**, `UI composite + copy` jumped to **`2.05 ms`**, `FFX Present` blocked **`16.35 ms/frame`** (DisplayThread 100% busy), and `game thread waited = 8.0–9.0 ms/frame` on 100% of frames -> capping the game at ~60.2 fps (~120.3 presented).
- This also occurred in Phase 1 (17:54, when `scene` was `R10G10B10A2_UNORM` and `73.8 MB/frame` — `FSR 4.1.2` was already `13.47 ms`).
- **Root cause:** `FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE` + `backbufferTransferFunction = 1 (PQ)` on FSR 4.0.2 ML FG caused severe GPU contention on the RX 9060 XT (whereas ReShade AutoHDR ran FSR 4.0.2 ML FG on `R10G10B10A2_UNORM` PQ *without* the HDR flag and with `transferFunction = 0 (sRGB)` at 71/142 fps and `FSR 4.1.2 = 3.85 ms`).
- **Fix (`FidelityFX.cpp`):** Only set `FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE` for linear floating-point `R16G16B16A16_FLOAT` back buffers, not `R10G10B10A2_UNORM` PQ (which is already a `[0, 1]` perceptual UNORM curve); in `FrameGenerationCallback`, override `PQ -> SRGB` for `R10G10B10A2_UNORM` to match the fast ReShade AutoHDR dispatch path.

### B. Residual Jitter Despite FSR 4.1 Running — `SharedUiSeed` Double-Decode Bug
- At `PostDisplay` (end of `DrawWorld::Imagespace`), `kFrameBuffer` (`presentationProxy`, FP16) holds **`LinearColorDomain::linearBt2020UiRelative`** (linear BT.2020 HDR light). `MGPUScaling` captures `scene` and runs `Blit` in that linear BT.2020 space (`FO4Isotope`'s `SeedablePublicCopy` explicitly allows the upscaler's copy-back).
- **After** `PostDisplay`, when Fallout 4 enters the HUD scope, `FO4Isotope`'s `BeginSharedUi` runs `SharedUiSeed.cs.hlsl` in-place on `kFrameBuffer`, converting it from `linearBt2020UiRelative` into `encodedSrgbBt709UiRelative` (signed sRGB BT.709) so the HUD can blend in gamma space.
- At `Present`, `FO4Isotope`'s `PresentPixels.ps.hlsl` runs with `sharedUiEncoded = 1`, decoding `encodedSrgbBt709UiRelative` back to `linearBt2020UiRelative`, scaling by `MenuWhite`, clamping to `PeakWhite`, and encoding PQ.
- **Root cause:** `CompositeMapped` ran `ApplyIsotopePresentation` with `IsoSharedUiEncoded = 1` directly on `bgRaw` and `upRaw` (which were captured at `PostDisplay` *before* `SharedUiSeed`, so they were still `linearBt2020UiRelative`!). Double-decoding linear BT.2020 as signed sRGB BT.709 made `background` wildly different from `final` on every pixel, driving `alpha` high everywhere and bleeding the jittered bilinear `final` frame straight through on top of FSR 4.1 (and distorting FSR 4.1 + FG HUD-less colors).
- **Fix:**
  - `FO4Isotope` (`PresentationPass.cpp`): export `FO4Isotope_GetProxyColorDomain()` returning `g_presentation.presentationProxyDomain`.
  - `MGPUScaling` (`Upscaling.h/.cpp`, `DX12SwapChain.cpp`): capture `frameSceneDomain[fi]` at `PostDisplay`, pass it in `IsotopePresentationMapping::reserved0` (`IsoSceneDomain`), and log mapping transitions (plus first `Present` `SyncInterval`/`Flags`).
  - `SecondaryUpscaleCS.hlsl` (`CompositeMapped`): skip `IsoSharedUiEncoded` decode when `IsoSceneDomain` is already linear (`2` or `3`); for `background` when `IsoSceneDomain == 3 && IsoSharedUiEncoded == 1`, mirror `SharedUiSeed`'s FP16 round-trip (`f16(IsoEncodeSignedSrgb(IsoReducePrimaries(bgRaw)))`) before `ApplyIsotopePresentation` so UI-free pixels cancel identically against `Final`; subtract a `1.5/1023` cross-vendor `pow()` rounding tolerance from `change` so `alpha = 0` cleanly on UI-free pixels.

## 7. Final Verified Result (2026-12-03 19:08 Run)

- **Root cause of the 10.8–16.3 ms `FFX Present` spin & 13.3 ms `FSR 4.1.2` slowdown:** **AMD Fluid Motion Frames (AFMF)** had been enabled in Adrenalin on the RX 9060 XT (plus ReShade `dxgi.dll` was removed since AutoHDR is no longer needed). AFMF added ~300 MB VRAM, intercepted `Present` even on the main menu (`10.8–14.25 ms` spin), and contended heavily with FSR 4.1.2 + FSR 4.0.2 ML FG (`AMD ML Presenter Thread 80%`).
- **Measured numbers with AFMF off + Phase 3 builds (`MGPUScaling.log`, 19:08:39–19:09:29):**
  - **FPS:** locked **`70.9–71.0 game fps / 141.8–141.9 presented fps`** (`50%` generated, 4 consecutive 10 s windows, jitter completely fixed).
  - **Main menu `FFX Present`:** `0.07 ms` (was `14.25 ms`).
  - **Gameplay `FFX Present`:** `1.14–2.02 ms` (was `16.35 ms`); DisplayThread `11.4–12.3 ms/frame` idle.
  - **`FSR 4.1.2` (FP16 linear BT.2020 HDR):** `4.73–4.79 ms` (was `13.36 ms`).
  - **`CompositeMapped` (`UI composite + copy`):** `0.98–1.00 ms` (was `2.41 ms`).
  - **`game thread waited for this thread`:** `0.00 ms` on `0 / 2831` frames; `D3D11 gate pending`: `0 / 710`.
  - **Timeline ms after Present:** `3090 copy -3.3..+5.9` | `9060 unpack -1.7..+6.5` | `9060 list 8.1..9.4`.
  - **RX 9060 XT VRAM:** `1.6 GB` (down from `1.9 GB` with AFMF).
- **Note on `FidelityFX.cpp` FG PQ override (verified 19:50 run):** Re-enabling `FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE` and native `transferFunction = 1 (PQ)` with AFMF off had **zero** performance cost: locked `71.0 / 142.0 fps`, `FSR 4.1.2 = 4.67–4.79 ms`, `FFX Present = 0.87–1.94 ms` (`11.4–12.8 ms` display-thread idle), `CompositeMapped` (±2 px tightened) `= 1.11–1.14 ms`, `game thread waited = 0.00 ms`, `D3D11 gate pending = 0/710`, and Pip-Boy with `bNativeInMenus=0` jumped from `32.9` -> `65.8–68.7 fps`. Kept true native HDR+PQ enabled.

## 8. Phase 4: Fixing UI Object-Outline Bleed-Through (`SecondaryUpscaleCS.hlsl`)

- **Symptom:** Sharp scene object outlines appeared as a jittery halo shining through opaque UI (HUD and, with `bNativeInMenus=0`, the Pip-Boy).
- **Root cause:**
  1. `Composite` / `CompositeMapped` computed `alpha` as the *minimum* opacity using symmetric `room = max(background, 1 - background)`.
  2. In HDR10 PQ, `1.0` is **10,000 nits** while Fallout 4's UI paper white (`250 nits`) is only **`~0.597` PQ**, so even pure-white opaque HUD over a `0.15` background only got `alpha = 0.53` (letting 47% of the jittered `(upscaled - background)` edge diff shine through).
  3. Even with tighter bounds, mid-tone opaque UI (like dark green Pip-Boy or colored HUD bars) whose value sits near `background` still had low `alpha`, leaking 50–90% of `(upscaled - background)` at scene edges.
- **Fix (`SecondaryUpscaleCS.hlsl` — both `Composite` and `CompositeMapped`):**
  1. **Directional PQ-bounded `room`:** Use `max(uiMaxPq - background, eps)` when `final > background` (with `uiMaxPq = IsoEncodeAbsoluteLight(IsoMenuWhite)` in HDR10 PQ) and `max(background, eps)` when `final < background`.
  2. **Local gradient transmission (`EstimateUiTransmission`, 8×8 `groupshared` tile, ~1.5 KB LDS):** For pixels inside UI (`final = (1 - a) * bg + a * c`), measure how much of `background`'s local scene edge gradient survives in `final` via `dot(df, dbg) / dot(dbg, dbg)` across in-group `±1` and `±2` px cardinal neighbors (excluding neighbors across sharp UI text/icon edges where `|df|^2 > 1.5 |dbg|^2`, with a smooth ramp over `den` `[9e-6, 4.5e-5]`). Under opaque UI, `df ≈ 0` while `dbg != 0` at a scene outline -> transmission clamps to `0.0` (zero bleed-through even when `c ≈ bg`), while translucent UI preserves `(1 - a)` and UI-free scene pixels outside UI borders are untouched (`transmission = 1.0`).

