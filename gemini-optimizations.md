# Gemini Optimizations & Review Notes (`feat/game-thread-timing`)

Date: 2026-11-23  
Build verified: `pwsh -ExecutionPolicy Bypass -File D:\projects\mgpu-scaling\build-local.ps1` -> **exit code 0, 0 warnings (`/W4 /WX`)**, packaged to `D:\fgb\MGPU-Scaling.zip`.

---

## 0. Context & Scope

Before this pass, the working tree on `feat/game-thread-timing` already had uncommitted changes (live quality-mode switching, Nov 17 exit-safety fixes, `CheckDevices()`). Those pre-existing changes were preserved.

**Pre-existing uncommitted files NOT touched in this pass:**
- `NEXT-SESSION.md`
- `README.md`
- `plans/DISPLAY-THREAD.md`
- `overlay/package/F4SE/Plugins/FrameGeneration/SecondaryUpscaleCS.hlsl`
- `overlay/package/MCM/Config/MGPUScaling/config.json`
- `overlay/plugins/FrameGeneration/src/FidelityFX.h`
- `overlay/plugins/FrameGeneration/src/UITiles.h`

**Files modified in this pass (15 files):**
- `overlay/plugins/FrameGeneration/src/CrossAdapterBridge.h` / `.cpp`
- `overlay/plugins/FrameGeneration/src/DisplayThread.h` / `.cpp`
- `overlay/plugins/FrameGeneration/src/DX12SwapChain.h` / `.cpp`
- `overlay/plugins/FrameGeneration/src/FidelityFX.cpp`
- `overlay/plugins/FrameGeneration/src/SecondaryUpscale.h` / `.cpp`
- `overlay/plugins/FrameGeneration/src/SystemCheck.cpp`
- `overlay/plugins/FrameGeneration/src/Upscaling.h` / `.cpp`
- `overlay/plugins/MGPUScaling/src/upscaler/FidelityFX.cpp`
- `overlay/plugins/MGPUScaling/src/upscaler/Upscaling.h` / `.cpp`

Goals of this pass:
1. Comment out the per-frame `CheckDevices()` GPU-presence polling while preserving exit/TDR safety.
2. Cut Fallout 4 game-thread (CPU render thread) overhead and periodic hitches (Phase 3 of `plans/CPU-BOUND.md` plus hot-path cleanup across both the frame-generation and upscaler halves of `AAAMGPUScaling.dll`).
3. Reduce avoidable render-GPU VRAM/bandwidth work where risk is minimal.

---

## 1. Per-Frame `CheckDevices()` Polling Commented Out

**Files:** `CrossAdapterBridge.h`, `CrossAdapterBridge.cpp`

- Commented out `if (!CheckDevices()) return DXGI_ERROR_DEVICE_REMOVED;` at the top of:
  - `CrossAdapterBridge::PrepareFrame()` (`CrossAdapterBridge.cpp`)
  - `CrossAdapterBridge::BeginUnpack()` (`CrossAdapterBridge.cpp`)
- Eliminates **12 cross-driver `GetDeviceRemovedReason()` calls/frame** (2 devices × 3 phases on Side A + 2 devices × 3 phases on Side B).
- **Still active** in `Fail()`, `OnProcessExit()`, and `Shutdown()`, so TDR/device-removed handling on any D3D12 error and safe VRAM block teardown at process exit remain intact.

---

## 2. Bridge Side A Moved Off the Game Thread (`TransferThread`)

**Files:** `DisplayThread.h`, `DisplayThread.cpp`, `DX12SwapChain.h`, `DX12SwapChain.cpp`, `CrossAdapterBridge.h`, `CrossAdapterBridge.cpp`, `Upscaling.cpp`

Previously, even with `DisplayThread` enabled, Fallout 4's game thread still ran all of bridge Side A (`PrepareFrame`, `CheckDirectCopy` uncached PCIe BAR reads, `CollectTimings`, `SubmitLane`, `TransferGroup`, `Transfer`, 13 D3D12 copy-queue `ExecuteCommandLists`/`Wait`/`Signal` calls/frame, `CalibrateTimers`, and 10 s `LogStats` formatting).

### Pipeline Architecture
With `bDisplayThread = 1` in second-GPU FSR3 mode, a second event-driven worker (`TransferThread`, `THREAD_PRIORITY_ABOVE_NORMAL`, `gtt::IgnoreThisThread()`, zero busy-spinning) runs strictly ahead of `DisplayThread` in FIFO order:

```
Game Thread (D3D11 only)
  ├─ PostAlpha / PostDisplay: d3d11Context->Signal(d3d11Fence, ++fenceValue)
  │   └─ TransferThread::Push(kGroup { slot, producerValue, timing, extentW, extentH, earlyUnpack })
  ├─ PostDisplay (FSR 4.1): SecondaryUpscale::BeginFrame(slot, ...)
  │   └─ TransferThread::Push(kUpscale { slot })
  └─ Present: CopyResource -> d3d11Context->Signal + Flush -> CaptureGameState
      ├─ DisplayThread::AcquireFrameSlot()   [blocks while framesPushed - framesFinished >= frameSlots - 1]
      ├─ TransferThread::Push(kFrame { slot, packet })
      └─ GateD3D11(nextSlot) -> upscaling->Reset() -> return S_OK

TransferThread (Bridge Side A, D3D12 render GPU copy queue)
  ├─ kGroup   -> LockFrame -> SetFrameExtent -> TransferGroup -> DisplayThread::Push(kEarlyUnpack)
  ├─ kUpscale -> DisplayThread::Push(kUpscale)  [preserves ordering after kGroup's kEarlyUnpack]
  └─ kFrame   -> LockFrame -> SetFrameExtent -> Transfer(..., packet.presentQpc)
              -> DisplayThread::EnqueueAcquiredFrame(packet)
              -> bridge->LogStats()             [after handoff, off frame critical path]

DisplayThread (Bridge Side B + FSR 4.1 + FFX Present, D3D12 display GPU)
  ├─ kEarlyUnpack -> LockFrame -> UnpackGroup
  ├─ kUpscale     -> SecondaryUpscale::Submit
  └─ kFrame       -> PresentDisplaySide -> ++framesFinished -> workDone.notify_all()
```

### Synchronization & Invariants (for Reviewer Verification)
1. **Slot-reuse / `GateD3D11` ordering:**
   - `AcquireFrameSlot()` enforces `framesPushed - framesFinished < frameSlots - 1` on `DisplayThread`.
   - `DisplayThread` increments `framesFinished` only *after* finishing `kFrame` for slot `S`, which only enters `DisplayThread` *after* `TransferThread` has finished `Transfer()` (and written `slotTransfer[S]`) for slot `S`.
   - Therefore, when the game thread advances `frameIndex = (frameIndex + 1) % frameSlots` and calls `GateD3D11(nextSlot)` and `upscaling->Reset()`, `nextSlot` is strictly idle on both `TransferThread` and `DisplayThread`, and `slotTransfer[nextSlot]` is synchronized-with the game thread through `DisplayThread::mutex`.
2. **Variable lane extents (`extentWidth` / `extentHeight`):**
   - Removed the direct `CrossAdapterBridge::GetSingleton()->SetFrameExtent(...)` call from `Upscaling::LatchLaneExtent()` (game thread) so the game thread never races with `TransferThread` on `bridge->extentWidth`/`extentHeight`.
   - Extents are captured into `TransferThread::Work` (`kGroup`) and `FramePacket` (`kFrame`) and passed to `bridge->SetFrameExtent(...)` on Side A's thread under `LockFrame()`.
3. **First-frame startup transition (`StartDisplayThread()`):**
   - Frame 0's `TransferEarlyLanes` / `StartUpscale` run inline on the game thread before `StartDisplayThread()` is called in Frame 0's `Present()`.
   - When `StartDisplayThread()` spawns both workers in Frame 0's `Present()`, all inline early work for Frame 0 has already returned before thread creation, so Frame 0's `kFrame` on `TransferThread` and `DisplayThread` observes consistent `slotFrame` / `submitted[slot]` state.
4. **Exception & fallback handling:**
   - `TransferThread::RunItem()` catches all exceptions, calls `displayThread.RequestFallback()`, and on `kFrame` still calls `displayThread.EnqueueAcquiredFrame(packet)` with `transferred = false` so `framesFinished` never stalls `AcquireFrameSlot()`.
   - `DX12SwapChain::Present()`'s fallback shutdown loops check `&& !bridge->Exiting()` so an exit racing with fallback cannot hang.
   - If `transferThread.Push(tw)` returns `false` after `AcquireFrameSlot()` succeeded, `displayThread.CancelAcquiredFrame()` rolls back `framesPushed` and notifies `workDone`.
5. **Process exit safety:**
   - `CrossAdapterBridge::ExitCallback` now returns `bool` (`workersStopped`).
   - `StopDisplayThreadForExit()` stops `transferThread.Stop(2000, true)` **first** (so nothing enqueues more items onto `displayThread`), then `displayThread.Stop(2000, true)`, returning `transferStopped && displayStopped`.
   - `CrossAdapterBridge::OnProcessExit()` checks `if (!workersStopped)` and refuses to release direct-copy VRAM blocks if either worker failed to stop in time.
   - **Latent bug fixed in `DisplayThread::Stop()`:** added `workDone.notify_all()` right after setting `stopping = true` so a game thread sleeping in `AcquireFrameSlot()`'s 2 s `workDone.wait_for` wakes immediately on exit.
6. **Thread-safe bridge fields:**
   - Made `CrossAdapterBridge::displayThread`, `statGateCalls`, and `statGatePending` atomic (game thread writes `statGateCalls`/`statGatePending` in `GateD3D11()`, while `TransferThread` reads/resets them in `LogStats()`).
   - Added optional `LARGE_INTEGER a_presentQpc` parameter to `CrossAdapterBridge::Transfer()` so `slotPresentQpc` stays anchored to the game thread's `Present()` QPC rather than `TransferThread`'s dequeue time.

---

## 3. Eliminating Game-Thread Stalls, Disk I/O, and Unnecessary Work

### `SystemCheck.cpp` — Background Monitor & Leak-on-Exit State
- Replaced `SleepProbe` with `BackgroundWorker` (`MGPU Scaling background monitor`, `gtt::IgnoreThisThread()`).
- Moved the heavy 10 s diagnostics **off the game thread** onto `BackgroundWorker`:
  - `CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0)` + per-thread `OpenThread`/`GetThreadTimes`/`NtQueryInformationThread`/`GetThreadDescription` (previously caused multi-ms hitches every 10 s on the game thread).
  - `QueryVideoMemoryInfo()` (up to 4 DXGI calls, now also guarded by `!CrossAdapterBridge::GetSingleton()->Exiting()`).
  - `ReadCores()`, `ProcessCpu()`, string formatting, and `REX::INFO`.
  - Baseline `Threads(s, 0.0)` / `ReadCores(s)` call on startup also runs on `BackgroundWorker` instead of frame 1 on the game thread.
- Game thread's `syscheck::Frame()` now only tracks `GetCurrentProcessorNumber()`, samples `GetForegroundWindow()` every 16 frames instead of every frame, runs a shortened `SpeedTestGHz()` (2 × 15k iterations ≈ 0.025 ms vs 3 × 50k ≈ 0.13 ms) once every 10 s, and hands a small `ReportRequest` struct to `BackgroundWorker` via CV.
- Changed `State& S()` from function-local `static State state;` to `static State* state = new State();` so `IDXGIAdapter3` COM pointers and sync primitives are never destroyed at `DLL_PROCESS_DETACH` while `BackgroundWorker` is detached.
- Ordering invariant: `syscheck::SetDevices()` is called once during swap-chain creation (`DX12SwapChain.cpp:377`) before the first `Present()` calls `syscheck::Frame()` (`DX12SwapChain.cpp:557`), so `s.render`, `s.display`, and `s.window` are initialized before `BackgroundWorker` starts.

### Event-Driven Settings Reload (Zero Periodic Disk I/O on Game Thread)
**Files:** `SystemCheck.cpp`, `FrameGeneration/src/Upscaling.h`/`.cpp`, `SecondaryUpscale.cpp`, `MGPUScaling/src/upscaler/Upscaling.cpp`

- Previously, `Upscaling::ReloadSettingsIfNeeded()` parsed both `MGPUScaling.ini` and `settings.ini` from disk via `CSimpleIniA` on the game thread every 60 frames (~once per second).
- Now `ReloadSettingsIfNeeded()` checks a single `std::atomic<bool> settingsReloadRequested` (`relaxed` load fast path, `exchange(false)` only when dirty).
- Dirtied from two places:
  1. `SystemCheck.cpp`'s `BackgroundWorker` checks `GetFileAttributesExA` (mtime + size) on both INI files once per second and calls `Upscaling::GetSingleton()->RequestSettingsReload()` only on change.
  2. `up::Upscaling::ProcessEvent()` calls `extern "C" void FGGPU1_RequestSettingsReload()` immediately when `PauseMenu` closes (for instant MCM changes).

### `UITiles` Measurement Pass Gated Behind `bMeasureUITiles`
**Files:** `DX12SwapChain.cpp`, `FrameGeneration/src/Upscaling.h`/`.cpp`

- `UITiles::Frame()` was an unconditional measurement-only pass (`plans/UI-TILES.md` step 1) running every frame in `Present()`: ~14 D3D11 calls, a 4K compute dispatch (~66 MB read on RTX 3090), staging buffer `Map`/`Unmap`, and 3 query `GetData` readbacks.
- Gated behind hidden INI switch `[Settings] bMeasureUITiles` (default `false`). Setting `bMeasureUITiles = 1` restores the measurement pass unchanged.

### Render-GPU VRAM & Bandwidth Savings (`FrameGeneration/src/Upscaling.cpp`)
- **Skip `UIColorAlphaShared` when not using DLSS-G:** Previously allocated 3 × 4K RGBA8 textures (~100 MB VRAM), compiled `GenerateUIBufferCS.hlsl`, and cleared `UIColorAlphaShared[fi]` every frame in `Reset()` even in FSR3 / XeSS modes. Now allocated, compiled, and cleared only when `activeFrameGenType == FrameGenType::kDLSSG` (guarded by null checks).
- **Skip unused `HUDLessBufferShared` clear:** In `Reset()`, skip clearing `HUDLessBufferShared[fi]` when `!hudlessActive`.
- **Corner-only `PreAlpha()` copy:** When `setupBuffers && secondaryUpscaleLanes && externalFrame.valid && externalFrame.active`, `PreAlpha()` uses `CopySubresourceRegion` for just `[0..extentWidth, 0..extentHeight]` instead of `CopyResource` over the full 4K RGBA16F `kMainTemp -> kMain` texture (saves ~56–75% of a 66 MB copy on upscaled frames; native 4K frames still copy the full texture).
- **Cached `ZeroHudMotionVectors()` geometry:** Cached `mvDesc` (`Format`, `Width`, `Height`) and precomputed `D3D11_BOX` / `(dstX, dstY)` entries keyed on `(imageWidth, imageHeight, sc.Width, sc.Height)` instead of calling `GetDesc()` and `floor`/`ceil` per rect every frame.

---

## 4. Hot-Path Micro-Optimizations

### `CrossAdapterBridge` & `SecondaryUpscale`
- **Persistently mapped timestamp readback buffers** (`CrossAdapterBridge::GpuTimer` and `SecondaryUpscale::readback`): mapped once at creation, unmapped on `Reset()`, with precomputed `qpcPerTick` / `timestampToMs` — eliminates 4 D3D12 `Map`/`Unmap` pairs + `QueryPerformanceFrequency` calls per frame.
- **Cached `RecordLaneCopy()` destination checks** (`CrossAdapterBridge.cpp`): mirrors (`a_dest == a_lane.mirrorB[a_slot]`) skip `GetDesc()` + `GetCopyableFootprints()` (already verified at `AddLane()`), and non-mirror destinations (swap-chain back buffers) cache `verifiedDest[slot]` / `verifiedDestFormat[slot]`.
- **Reduced `CalibrateTimers()` frequency:** changed from every 64 frames to every 512 frames (`(statFrames & 511) == 0`).
- **Cached `SecondaryUpscale::hasFinalMirror`:** computed once in `SetFinalLane()` so `HasFinalMirror()` is an O(1) bool check instead of looping over all slots 3× per frame.
- **Cached QPC constants** in `SecondaryUpscale::TrySubmit()` / `LogStats()`, and reused `packet.presentQpc` in `DX12SwapChain::Present()`'s 10 s FPS counter instead of an extra `QueryPerformanceCounter`.

### `up::Upscaling` Hooks (`overlay/plugins/MGPUScaling/src/upscaler/Upscaling.h`/`.cpp`)
- Replaced `const std::vector<int>&` with `std::initializer_list<int>` and a stack `bool copyMask[101]` in `OverrideRenderTargets()` / `ResetRenderTargets()` — eliminates 6 heap allocs/deallocs and ~150 `std::find` scans/frame.
- Cached `proxyRenderTargetSizes[101]` in `UpdateRenderTarget()` — removes ~36 `ID3D11Texture2D::GetDesc()` COM calls/frame (half of which were unused).
- Hoisted `Util::GetGameDynamicWidthRatio` / `HeightRatio` outside the 100-RT metadata loop and used `std::memcpy` for save/restore (removes 600 calls/frame).
- Batched `PSSetShaderResources` replacements in `OverrideRenderTargets()` / `ResetRenderTargets()` into a single ranged call `[firstChanged..lastChanged]` instead of one call per changed slot.
- Cached `static const std::pair<RE::BSFixedString, const char*> kNativeMenus[]` in `CheckNativeMenuOpen()` — removes 6 Fallout 4 `BSStringPool` locks/hashes per frame.
- Avoided calling `SecondaryGPUReady()` twice per frame in `UpdateUpscaling()` by computing `upscaleMethodNoMenu = GetUpscaleMethod(false)` first and deriving `upscaleMethod = CheckNativeMenuOpen() ? kDisabled : upscaleMethodNoMenu`.
- Dirty-checked `UpscalingCB` in `UpdateAndBindUpscalingCB()` (`std::memcmp` on zero-initialized 32-byte `UpscalingCB`) to skip redundant `Update()` uploads when sizes and camera near/far haven't changed.
- Removed redundant second `CSSetShaderResources(0, 1, &depthSRV)` bind in `CopyDepth()`.

### Address Library & Math Hot Paths (`FidelityFX.cpp` ×2, `SecondaryUpscale.cpp`, `DX12SwapChain.cpp`)
- Cached `REL::ID` `cameraNear` / `cameraFar` pointers as `static` (avoids per-frame `IDDB::offset()` binary searches in `FrameGeneration/FidelityFX.cpp`, `upscaler/FidelityFX.cpp`, `SecondaryUpscale.cpp`, and `DX12SwapChain.cpp` DLSS-G path).
- Replaced stack `_mm_store_ps` in `Component()` (`FrameGeneration/FidelityFX.cpp`) with `_mm_cvtss_f32` / `_mm_shuffle_ps`, and moved `std::atan` out of the per-camera loop in `SampleWorldCameraFov()` (find minimum `p11` first, compute `2 * atan(1 / minP11)` once).

---

## 5. Review Focus Areas & Intentionally Untouched Items

### Worth Double-Checking in Review
- **`CrossAdapterBridge::CalibrateTimers()` concurrency:** Called every 512 frames from `Transfer()` (now on `TransferThread`), calling `GetClockCalibration()` on `copyQueueB` and `displayQueue` while `DisplayThread` submits to them. This was already cross-thread vs `DisplayThread` before this pass (when `Transfer()` ran on the game thread), and `calibrationGpu`/`calibrationQpc` are only read on `TransferThread` (`CollectTimings`), while `GetClockCalibration` is a free-threaded D3D12 queue query.
- **Process exit with both workers:** Verify in-game quit logs (`Alt+F4`, console `qqq`, main-menu exit) show `transfer thread ... ended`, `display thread ... ended`, and `direct GPU copy: ...; both GPUs idle, closed the render GPU's views of the display GPU's VRAM, then freed the blocks` with zero hang/crash.
- **`PreAlpha()` corner copy:** Guarded by `setupBuffers && secondaryUpscaleLanes && externalFrame.valid && externalFrame.active` — verify no visual glitches on weapon sights/reticles or transitions into/out of Pip-Boy/menus.
- **MCM live reload:** Change a setting in MCM (`MGPUScaling`), close the pause menu, and verify it takes effect immediately; also edit `MGPUScaling.ini` externally and verify reload within ~1 s.

### Intentionally Untouched (Future A/B Lead)
- `FfxApiSwapchainFramePacingTuning::allowWaitForSingleObjectOnFence` (`overlay/include/ffx2/framegeneration/include/ffx_framegeneration_api_types.h:71`) defaults to `false`. Per `research/repos/ffx-sdk-2.4-src/FrameInterpolationSwapchainDX12.cpp` (lines 849–855, 2236), `allowWaitForSingleObjectOnFence` controls the `interpolationThread` (`AMD ML Interpolation Thread`) wait on `interpolationFence`, while `Present()` on `DisplayThread` waits on `replacementBufferFence` via `waitCallback` (`FFX_FI_SWAPCHAIN_CONFIGURE_KEY_WAITCALLBACK`). Both run on separate background cores (off Fallout 4's game thread), and overriding `FfxApiSwapchainFramePacingTuning` on the 4.0.0 driver-assisted swap chain risks altering pacing jitter, so both are left untouched.

---

## 6. Pass 1 In-Game Results & Pass 2 Optimizations

### Measured In-Game Results After Pass 1 (`MGPUScaling.log`, 71 fps cap -> 142 fps FSR 4.0.2 FG, FSR 4.1.2 1440p->4K, RTX 3090 + RX 9060 XT)
- `MGPU Scaling work` on the game thread dropped from ~0.72 ms to **0.42–0.49 ms** (`Present` 0.18–0.20, `PostDisplay` 0.09–0.10, `world hooks` 0.12–0.18, `upscaler hooks` 0.02–0.03), with **0.00 ms** waiting (`the game thread waited for this thread 0.00 ms/frame (on 0 of 710 frames)`).
- `TransferThread` (`submit`) absorbed **0.26–0.27 ms/frame** off the game thread.
- `SystemCheck` logged from background thread without stalling the game thread (max frame time **14.4 ms** on a 14.08 ms target across 711 frames).
- Clean process exit in **8 ms**: `transfer thread ended` -> `display thread ended` -> `both GPUs idle, closed the render GPU's views of the display GPU's VRAM, then freed the blocks`.
- `D3D11 gate pending` was **0/710** on every 10 s window, and the gap between `PostAlpha` (`kWorld`) and `PostDisplay` (`kHudless`) was **0.47–0.62 ms**.

### Pass 2 Changes (Driven by Pass 1 Log)
1. **Fast-path skip in `CrossAdapterBridge::GateD3D11()`** (`CrossAdapterBridge.cpp`):
   - When `copyDoneFenceA->GetCompletedValue() >= slotTransfer[a_nextSlot]`, the render GPU's copy of `a_nextSlot` is already retired on hardware. Returning `S_OK` before `context11->Wait(copyDoneFence11, target)` eliminates 1 WDDM kernel fence wait + NVIDIA threaded-D3D11 driver sync per frame on 100% of frames where `D3D11 gate pending` is 0.
2. **Merged `kWorld` + `kHudless` early transfer into one `Signal()` at `PostDisplay` in FSR 4.1 mode** (`FrameGeneration/src/Upscaling.cpp`):
   - When `secondaryUpscaleLanes` is active, `depth` and `motion vectors` now register with `LaneTiming::kHudless` alongside `scene` (non-FSR4 modes keep `LaneTiming::kWorld` unchanged so `iHalfResDepthMV` depth rebuild still overlaps imagespace).
   - `PostAlpha()`'s `TransferEarlyLanes(kWorld)` becomes a fast no-op (`!bridge->HasLanes(kWorld)`), eliminating 1 D3D11 `Signal()` + driver flush on the game thread and 1 `TransferThread`/`DisplayThread` wakeup per frame. All 3 lanes still cross early at `PostDisplay` (~0.5 ms later on CPU, ~2 ms later on GPU).
   - **Measured trade-off & revert notes:** See [plans/EARLY-TRANSFER-TIMING.md](plans/EARLY-TRANSFER-TIMING.md) for the Pass 1 vs Pass 2 A/B numbers (saved ~0.10 ms game-thread CPU, shifted `3090 copy`/`9060 list` ~2 ms later, increased `9060 unpack` from 2.2 to 3.5 ms and made 9060 XT coil whine louder).
3. **Skip redundant `ClearRenderTargetView` in `Upscaling::Reset()` for FSR 4.1 mode** (`FrameGeneration/src/Upscaling.cpp`):
   - In `secondaryUpscaleLanes` mode, upscaled frames overwrite the active `[0..extentW, 0..extentH]` extent of all three lanes every frame, and non-upscaled frames (menus/loading) skip both FSR 4.1 and FG so the lanes are never read. Skipping `Reset()`'s 3 clears removes 3 D3D11 calls/frame and saves ~44 MB/frame of 3090 VRAM writes.
4. **Gate `RenderGpuTimer` behind `bEnableDebugLogging`** (`DX12SwapChain.h`, `DX12SwapChain.cpp`):
   - `RenderGpuTimer::Collect()`, `FrameEnd()`, and `NextFrameStart()` (7 D3D11 query calls/frame) now run only when `upscaling->settings.debugLogging` (`bEnableDebugLogging = 1`) is enabled. Added `RenderGpuTimer::DiscardOpen()` so toggling `bEnableDebugLogging` off mid-session cleanly closes any in-progress disjoint query.

---

## 7. What to Look For in `MGPUScaling.log`

1. Startup:
   - `[FG-GPU1] display thread <id> started: ...`
   - `[FG-GPU1] transfer thread <id> started: render-GPU cross-adapter copies run here`
   - `lane[1]` (`depth`), `lane[2]` (`motion vectors`), `lane[3]` (`scene`) all show `timing=hudless` in FSR 4.1 mode.
2. Steady-state 10 s `game thread:` line:
   - `world hooks` should drop further (no D3D11 `Signal()` in `PostAlpha`), and `Present` should drop further (no redundant `context11->Wait()` in `GateD3D11`, no `Reset()` clears, and no `RenderGpuTimer` queries when `bEnableDebugLogging = 0`).
   - No 10 s frame-time spikes from `SystemCheck` (`CreateToolhelp32Snapshot` runs on `MGPU Scaling background monitor`).
3. Clean exit:
   - Both `transfer thread <id> ended` and `display thread <id> ended` before the direct-copy release log line.

---

## 8. Pass 3: Freeze-Frame Menu Fix & Early-Transfer Overlap (2026-11-24)

Build verified: `pwsh -ExecutionPolicy Bypass -File D:\projects\mgpu-scaling\build-local.ps1` -> **exit code 0, 0 warnings (`/W4 /WX`)**, packaged to `D:\fgb\MGPU-Scaling.zip`.

### 1. Notes (`BookMenu`) & Lockpicking (`LockpickingMenu`) Top-Left Scaling Bug Fix
- **Root cause:** Both `BookMenu` and `LockpickingMenu` set `UI_MENU_FLAGS::kFreezeFrameBackground` (`RE::UI::freezeFrameMenuBG > 0`) and draw their 3D models (`Interface3D::RenderAll`) with `postAA = false` inside `DrawWorld::Imagespace` while dynamic resolution is active. `Main::Draw` freezes RT 15 (`kMenuBackground`) on Frame 1 and **skips `DrawWorld::Render_PreUI` on Frame 2..N**. Because `Render_PreUI` never ran on Frame 2+, `UpdateUpscaling()` and `FGGPU1_SetSecondaryUpscale()` never ran, `externalFrame.valid` stayed `false` (cleared at `Present`), yet `DrawWorld_Imagespace` had left `RenderTargetManager`'s dynamic resolution ratio at `0.6667`. `PostDisplay()` saw `scaled == false` and skipped stretching/upscaling, presenting the 2560×1440 scene + 3D note/lock smaller in the top-left corner of the 4K back buffer.
- **Layer 1 (`overlay/plugins/MGPUScaling/src/upscaler/Upscaling.cpp`):** `up::Upscaling::CheckNativeMenuOpen()` now checks `ui->freezeFrameMenuBG > 0` before the `kNativeMenus` check and forces `UpscaleMethod::kDisabled` regardless of `bNativeInMenus` (keeping `upscaleMethodNoMenu` intact so no RT/sampler rebuild occurs). Frame 1 freezes RT 15 at native 4K and Frame 2..N draw 3D notes/locks at full native 4K.
- **Layer 2 (`overlay/plugins/FrameGeneration/src/Upscaling.h` / `.cpp`):** `SetUseDynamicResolutionViewportAsDefaultViewport::thunk` snapshots `dynamicWidthRatio`/`dynamicHeightRatio` (OG offsets `0xF88`/`0xF8C` on OG runtime) before chaining into `up::`'s hook and passes them to `PostDisplay()`. If any unscaled frame ever reaches `PostDisplay()` with a sub-1.0 dynamic resolution ratio, it blits that corner to full display size for the UI without enabling FSR 4.1 or FG (avoiding stale depth/MV artifacts).

### 2. Early-Transfer Timing Improvements (`overlay/plugins/FrameGeneration/src/Upscaling.cpp`)
- **Reverted `kWorld -> kHudless` merge in FSR 4.1 mode** (`CreateFrameGenerationResources`): `depth` and `motion vectors` are back on `LaneTiming::kWorld` (`PostAlpha`), while `scene` stays on `LaneTiming::kHudless` (`PostDisplay`). Morning 2026-11-24 log with `bExtraFrameInFlight = 0` showed merged `kHudless` pushing `9060 list` to `+11.7..+13.7 ms` and causing `game thread waited for this thread` stalls (up to 26/694 frames, max 9.03 ms) and `D3D11 gate pending` (up to 15/646), plus louder 9060 XT coil whine. All zero-downside Pass 2 wins (`GateD3D11` fast-path skip, skipping `Reset()` clears in FSR 4.1 mode, gating `RenderGpuTimer` behind `bEnableDebugLogging`) remain intact.
- **Reordered `PostDisplay()`** (`Upscaling::PostDisplay`): On scaled frames, `TransferEarlyLanes(kHudless)` + `SecondaryUpscale::BeginFrame()` + `StartUpscale(fi)` now run right after `CopySubresourceRegion` and **before** `FillFrameBufferFromScene()`, letting the 3090 copy engine transfer `scene` across PCIe in parallel with the 4K stretch blit + copy back to `kFrameBuffer` (~0.3–0.5 ms extra GPU overlap, zero CPU cost).
