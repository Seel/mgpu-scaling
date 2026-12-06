# Performance Optimization Todo

Concrete optimization backlog for MGPU Scaling (RTX 3090 render GPU + RX 9060 XT display GPU, FSR 4.1.2 + FSR 4.0.2 ML FG, FO4Isotope native HDR10 / SDR).

## Display GPU (RX 9060 XT)

- [x] **Speed up `FineSharp` (`PostProcessCS.hlsl` + `SecondaryUpscale.cpp`)** — target `1.16 ms` → `~0.3–0.4 ms`
  - [x] Remove the 66 MB 4K FP16 `CopyResource(outputs[slot], ppScratchB)` when only `FineSharp` (or only `SlowSharp`) is active by reading the active output texture directly in `Composite` / `CompositeMapped` (per-slot `ppOutputs[kSlots]` + 2 composite descriptor tables per slot).
  - [x] Cache the render-resolution depth tile in `groupshared` memory (LDS `s_depth[11][11]`) inside `FineSharp` so 8×8 display threads share a small depth patch instead of issuing 12 uncached `SecondaryIn.Load` calls per display pixel (~9.5× fewer depth fetches at Quality).
  - [x] Replace the heavy ST.2084 PQ (`pow` × 2 per channel) perceptual shaper in `FineSharp` (`ColorSpace == 2`, linear FP16 HDR) with a fast reversible sqrt-rational shaper (`sqrt(c) / (sqrt(c) + 0.72)`) — zero `pow()` calls.
- [x] **Speed up `Composite` / `CompositeMapped` (`SecondaryUpscaleCS.hlsl` + `SecondaryUpscale.cpp`)** — target `1.17 ms` → `~0.6 ms`
  - [x] Precompute `uiMaxPq` once on the CPU (in `ColorGradeConstants::uiMaxPq`) instead of calling `IsoEncodeAbsoluteLight` (2 `pow()`s) on every one of the 8.3M display pixels.
  - [x] Early-out UI-free 8×8 tiles (`groupshared uint s_anyUi` / `InterlockedOr`) so tiles where all 64 pixels have `alpha == 0` skip `EstimateUiTransmission` and the second `ApplyColorGrade` (~85–90% of the screen).
  - [x] When UI-tiles mode is active (`CompositeTiles` / `CompositeMappedTiles`), skip `SceneBilinear` + `TileAtlas.Load` + `IsoEncodeSignedSrgb` + UI diff completely on UI-free 32×32 tiles (only map/grade `Upscaled`).

## Render GPU (RTX 3090)

- [x] **Eliminate the 4K `Blit` → `sceneBlitTarget` → `CopyResource(kFrameBuffer)` double-write (`FrameGeneration/src/Upscaling.cpp`)**
  - [x] Write the compute `Blit` directly into `kFrameBuffer`'s UAV (`directBlitUAV`) whenever `kFrameBuffer` supports UAV and either `FO4Isotope.dll` is absent or exports `FO4Isotope_SupportsDirectUavSceneWrite` (patched in `d:\projects\fo4-isotope` `ContextHooks.cpp` so pre-seed compute dispatches with an input SRV pass `SeedablePublicCopy` and keep `sharedUiEncoded = 1`). Older `FO4Isotope.dll` builds automatically fall back to `sceneBlitTarget` + `CopyResource`.
- [x] **Skip `ZeroHudMotionVectors` when HUD-less is active (`FrameGeneration/src/Upscaling.cpp`)**
  - [x] Skipped `ZeroHudMotionVectors` when `hudlessActive && settings.sendHudlessFrame` (saves 2 `CopySubresourceRegion` calls/frame into the motion-vector lane).
- [ ] **Audit the 16 per-frame `OverrideRenderTargets` / `ResetRenderTargets` copies in `up::Upscaling` (`MGPUScaling/src/upscaler/Upscaling.cpp`)**
  - [x] Lazily allocate `upscalingTexture` only for local DLSS/FSR (`kSecondaryGPU` skips the unused 4K FP16 ~66 MB VRAM allocation on the render GPU).
  - [ ] Profile which of the 12 RTs in `DrawWorld_DeferredComposite_RenderPassImmediately` (`{20, 25, 57, 24, 23, 58, 59, 3, 9, 60, 61, 28}`) and 4 RTs in `RenderEffectRange` (`{1, 4, 29, 16}`) actually require `CopySubresourceRegion` in practice.

## PCIe & End-to-End Pipeline Latency

- [x] **Implement UI-tiles-only final-frame transfer (`plans/UI-TILES.md` part 2, `bSendUITilesOnly` + `iUITileBudgetPercent`)**
  - [x] Detect dirty 32×32 UI tiles on the render GPU at `Present` (`PackUITiles` in `SecondaryUpscaleCS.hlsl`, supporting SDR, HDR10, and FO4Isotope FP16→PQ), pack dirty tiles into a compact `4096×(32*rows)` atlas + `R16_UINT` tile map, and skip the 31.6 MB full `final frame` lane transfer via `CrossAdapterBridge::Transfer(..., skipLaneMask)` (~5 MB at 15% budget vs ~31.6 MB at 4K).
  - [x] On the display GPU, `CompositeTiles` / `CompositeMappedTiles` checks the tile map: clean tiles skip `SceneBilinear` + `TileAtlas` + `EstimateUiTransmission` and only map/grade `Upscaled`; dirty tiles read their packed 32×32 tile and run the existing UI composite.
  - [x] Seamless fallback to full-frame transfer with hysteresis (async 4-deep counter readback ring, fallback on overflow or >75% budget, resume on <50% budget, periodic probe every 15 frames) plus automatic full-frame path for menus/loading/native frames.
- [x] **Skip unused cross-adapter lanes on non-upscaled frames (main menu, loading screens, Pip-Boy, etc.)**
  - [x] In second-GPU FSR 4.1 mode, skip transferring/unpacking the unread `scene`, `depth`, and `motion vectors` lanes whenever `!frameUpscaled` (cuts loading-screen & menu PCIe traffic by 64%: `87.9 MB/frame` → `31.6 MB/frame` even during `LoadingScreenFPS=999`, with zero visual impact on animated loading screens).

## CPU / Game Thread & System Diagnostics

- [x] **Log start module (`[module.dll+0xoffset]`) for busy threads in `SystemCheck.cpp`**
  - [x] Added `ThreadQuerySetWin32StartAddress` + `GetModuleHandleExW(FROM_ADDRESS)` to `Threads()` (built clean, 0 warnings). Identified the slow-session `prio 1` culprit as `nvwgf2umx.dll+0xfd668c` (NVIDIA D3D11 driver worker thread).
- [x] **Built-in D3D11 render-GPU frame-boundary `Present` (`DX12SwapChain.cpp`, `bRenderGPUPresent = 1`, `plans/SLOW-SESSIONS.md` H1.3)**
  - [x] Added a hidden 16×16 D3D11 swap chain on the render GPU (borderless windowed only, `FLIP_DISCARD` + `ALLOW_TEARING` with `DISCARD` fallback) that calls `Present(0, flags)` once per frame so `nvwgf2umx.dll` always receives real frame boundaries out of the box without needing `cetweaks`.
- [x] **Expose FFX background CPU-spin reduction (`FidelityFX.cpp`, `bFSRReduceCpuSpin`, `plans/SLOW-SESSIONS.md` H3)**
  - [x] Exposed FSR SDK 2.4 `FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING` (`allowWaitForSingleObjectOnFence` + `allowHybridSpin`) as a live-toggleable setting (`bFSRReduceCpuSpin`, now default `1`) in INI and MCM. Verified in-game: dropped `AMD ML Interpolation Thread` (`prio 2`) from **90% CPU → <15% CPU** (~1 full core freed, noticeably smoother pacing).
  - [ ] Benchmark `iFSRFrameGenProvider = 1` (FSR 3.1.6 analytical) vs `0` (FSR 4.0.2 ML) in CPU-bound areas.
- [ ] **External Fallout 4 CPU tuning (game-side)**
  - [x] Tested NVIDIA Profile Inspector `Threaded optimization = On` / `Off` — did not affect D3D11 `nvwgf2umx.dll+0xfd668c`; resolved instead by the D3D11 frame-boundary `Present`.
  - [ ] Keep `fDirShadowDistance` reasonable and check for broken precombines in CPU-heavy areas.
