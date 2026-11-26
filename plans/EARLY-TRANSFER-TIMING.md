# Early Transfer Timing Trade-Off: `kWorld` vs Merged `kHudless` (FSR 4.1 Second-GPU Mode)

Date: 2026-11-23  
Context: Follow-up to Pass 1 & Pass 2 in [gemini-optimizations.md](../gemini-optimizations.md).

## Summary

In second-GPU FSR 4.1 mode (`secondaryUpscaleLanes == true`), three render-resolution lanes cross PCIe before `Present`:
- `depth (render res)` — 14.7 MB (at 2560×1440), final at `PostAlpha`
- `motion vectors (render res)` — 14.7 MB, final at `PostAlpha`
- `scene (render res, UI-free)` — 14.7 MB, final at `PostDisplay`

Followed at `Present` by:
- `final frame` — 33.2 MB (3840×2160), final at `Present`

There is a direct trade-off between **signaling twice** (`kWorld` at `PostAlpha`, then `kHudless` at `PostDisplay`) vs **signaling once** (all three lanes under `kHudless` at `PostDisplay`):

- **Merged `kHudless` (Pass 2):** saves **~0.10 ms/frame on Fallout 4's game thread** (drops `world hooks` to `0.00 ms`), at the cost of **~2 ms less PCIe overlap on the 3090**, **+1.3 ms longer `9060 unpack`**, **~1.5–2 ms later `9060 list`**, slightly higher `DisplayThread` / `AMD ML Interpolation Thread` CPU usage, and noticeably louder **9060 XT coil whine**. With `bExtraFrameInFlight = 0` (2 frames in flight, 2026-11-24 log), heavy scenes also pushed `9060 list` to `+11.7..+13.7 ms` after `Present` and caused game-thread stalls (`game thread waited for this thread` up to `26/694` frames, max `9.03 ms`; `D3D11 gate pending` up to `15/646`).
- **Separate `kWorld` + `kHudless` + reordered `PostDisplay` (current code — Pass 3, 2026-11-24):** restores the **~2 ms of 3090 PCIe overlap** (`depth` + `motion vectors` on `kWorld`, `scene` on `kHudless`) and adds the **~0.3–0.5 ms free `PostDisplay()` overlap** by firing `TransferEarlyLanes(kHudless)` + `BeginFrame` + `StartUpscale` immediately after `CopySubresourceRegion` and *before* `FillFrameBufferFromScene()` (which only reads `HUDLessBufferShared[fi]` via SRV). Keeps the zero-downside Pass 2 wins (`GateD3D11()` fast-path skip, skipping `Upscaling::Reset()` clears in FSR 4.1 mode, gating `RenderGpuTimer` behind `bEnableDebugLogging`).

Note: the other three Pass 2 optimizations (`GateD3D11()` fast-path skip, skipping `Upscaling::Reset()` clears in FSR 4.1 mode, and gating `RenderGpuTimer` behind `bEnableDebugLogging`) have **zero downside** and are completely independent of this choice.

---

## Measured A/B Data (`MGPUScaling.log`, 2026-11-23)

Both runs: RTX 3090 (render) + RX 9060 XT (display), 2560×1440 -> 3840×2160 FSR 4.1.2 + FSR 4.0.2 ML FG, D3D12 GPU upload heaps (`bDirectGPUCopy = 1`), 3 frames in flight (`bExtraFrameInFlight = 1`), HighFPSPhysicsFix capped at ~71 -> 142 fps, `bEnableDebugLogging = 1` in both runs.

| Metric | Pass 1 (`kWorld` + `kHudless`) | Pass 2 (merged `kHudless`) | Delta |
|---|---|---|---|
| **Game thread `MGPU Scaling work`** | 0.42–0.49 ms | **0.32–0.33 ms** | **−0.10 to −0.16 ms** *(incl. GateD3D11 + Reset)* |
| — `world hooks` | 0.12–0.18 ms | **0.00 ms** | **−0.12 to −0.18 ms** |
| — `PostDisplay` | 0.09–0.10 ms | 0.14–0.16 ms | +0.05 ms |
| — `Present` | 0.18–0.20 ms | **0.14–0.15 ms** | **−0.04 to −0.05 ms** *(from GateD3D11 + Reset)* |
| — `upscaler hooks` | 0.02 ms | 0.02 ms | 0 |
| **Game thread waited for display thread** | 0.00 ms | 0.00 ms | 0 |
| **`3090 copy` timeline (ms vs Present)** | **−2.4 to +5.3 ms** (even −3.9..+3.8) | −0.4 to +7.3 ms (best −1.2..+6.5) | **~2.0 ms later** |
| **`9060 unpack` (copy queue avg)** | **2.15–2.23 ms** | 3.47–3.50 ms | **+1.3 ms** |
| **`9060 unpack` timeline (ms vs Present)** | **−0.8 to +5.8 ms** | +0.4 to +8.0 ms | ~1.5–2.0 ms later |
| **`9060 list` timeline (ms vs Present)** | **6.2–7.0 ms** (best 4.7–5.5) | 7.4–9.4 ms | **+1.5–2.2 ms later** |
| **`FSR 4.1.2` GPU avg** | **3.77–3.85 ms** | 3.86–3.98 ms | +0.10 ms |
| **`DisplayThread` work / frame** | **0.62–0.95 ms** (`FFX 0.32–0.47`, `rest 0.30–0.48`) | 1.37–2.19 ms (`FFX 0.64–1.14`, `rest 0.73–1.27`) | +0.8–1.2 ms |
| **`AMD ML Interpolation Thread` CPU** | **63–73%** | 76–80% | +7–10% |
| **9060 XT coil whine** | Quieter | Noticeably louder | Louder under tighter burst/contention |

---

## Why This Happens (CPU Gap vs GPU Gap)

1. **Why the game thread got ~0.10 ms faster:**
   On NVIDIA's threaded D3D11 driver, ordinary draws/dispatches/copies enqueue into the user-mode driver buffer in nanoseconds, whereas `d3d11Context->Signal(d3d11Fence, ...)` forces a driver-thread flush + WDDM kernel fence submission (`D3DKMTSignalSynchronizationObjectFromGpu2`). Dropping the `PostAlpha` signal removed one kernel sync/frame from the game thread.

2. **Why the 3090 -> 9060 XT pipeline slipped by ~2 ms (not 0.5 ms):**
   Although the **CPU** gap between `PostAlpha` and `PostDisplay` is only `0.41–0.48 ms` (just recording D3D11 commands), the **3090 GPU** takes **~2.0 ms** to execute Fallout 4's imagespace post-processing (SSR, AO, bloom, DoF, color grading) plus `FillFrameBufferFromScene()` (4K compute blit + 4K `CopyResource`).
   - With `kWorld`, the 3090's async copy engine transfers `depth` + `MV` (~29.5 MB) **in parallel while the 3090's shader cores run imagespace**, and the 9060 XT unpacks them before the `Present` crunch.
   - With merged `kHudless`, the 3090 copy engine sits idle during imagespace, then transfers all 73.8 MB (`depth` + `MV` + `scene` + `final frame`) back-to-back starting right around `Present`. On the 9060 XT, `copyQueueB` (`unpack`) now overlaps heavily with `FSR 4.1` and `FSR 4 ML` frame generation, stretching `unpack` from `2.2 ms` -> `3.5 ms`, shifting `9060 list` ~2 ms later, raising `AMD ML Interpolation Thread` CPU from ~70% -> ~80%, and creating sharper/heavier concurrent VRM load (louder coil whine).

---

## When to Prefer Each Setting

- **Revert to `kWorld` + `kHudless` if:**
  - You want **quieter 9060 XT coils**.
  - You want **~1.5–2 ms lower end-to-end latency** (`9060 list` finishes earlier after `Present`).
  - You plan to **raise the base FPS cap** (e.g. 85–120 base fps -> 170–240 presented fps), where the extra 9060 XT overlap and headroom matter much more than 0.10 ms on the game thread.
  - Note: with `GateD3D11` skip + `Reset()` skip + `bEnableDebugLogging = 0`, reverting `worldTiming` back to `kWorld` should still put game-thread `MGPU Scaling work` around **~0.38–0.42 ms** (down from the original ~0.72 ms baseline!).

- **Keep merged `kHudless` if:**
  - You are strictly CPU-limited on Fallout 4's game thread (e.g. heavily modded downtown Boston) and want every last 0.10 ms off the game thread while staying capped at ~60–75 base fps where the 9060 XT has plenty of slack (`game thread waited for this thread: 0.00 ms`).

---

## Applied Changes (Pass 3 — 2026-11-24)

Both changes below are now **implemented** in `overlay/plugins/FrameGeneration/src/Upscaling.cpp` and verified with `build-local.ps1` (exit 0, 0 warnings under `/W4 /WX`):

### 1. Reverted *only* the `kWorld -> kHudless` merge
File: `overlay/plugins/FrameGeneration/src/Upscaling.cpp` (`Upscaling::CreateFrameGenerationResources`, lines 465–490).

`depthLane` and `motionLane` are back on `CrossAdapterBridge::LaneTiming::kWorld` while `sceneLane` stays on `CrossAdapterBridge::LaneTiming::kHudless`. `GateD3D11()`, `Upscaling::Reset()`, and `RenderGpuTimer` remain as optimized in Pass 2.

### 2. Reordered `PostDisplay()` for Extra GPU/PCIe Overlap
File: `overlay/plugins/FrameGeneration/src/Upscaling.cpp` (`Upscaling::PostDisplay`, lines 1064–1094).

`TransferEarlyLanes(kHudless)`, `SecondaryUpscale::BeginFrame()`, and `StartUpscale(fi)` now execute right after `CopySubresourceRegion(HUDLessBufferShared[fi], ...)` and **before** `FillFrameBufferFromScene()` (which only reads `HUDLessBufferShared[fi]->srv` read-only). This lets the 3090 copy engine transfer `scene` across PCIe in parallel while the 3090 runs the 4K `Blit` compute shader + 4K `CopyResource` back into `kFrameBuffer`, recovering ~0.3–0.5 ms of GPU overlap for zero extra CPU cost.
