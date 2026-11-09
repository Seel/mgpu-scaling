# Plan: give Fallout 4's game thread its time back

Status (2026-11-09): **phase 1 done** (built, run in game three ways, results below); phase 0 is the
user's (power plan still Balanced in all three runs); **phase 2, the display thread, is done**: at the
measured spot the game now runs at the 71 cap (66 before) with ~4.9 ms of slack on the game thread
(DISPLAY-THREAD.md, "Result"). It is always on in second-GPU mode; phase 3 is next if needed. Open since: some sessions run slow
after a load screen ([SLOW-SESSIONS.md](SLOW-SESSIONS.md)), which comes first.
Supersedes the order in [UI-TILES.md](UI-TILES.md) and [DISPLAY-THREAD.md](DISPLAY-THREAD.md): the display
thread comes first now.

In one line: at the measured spot the game itself needs ~9-10 ms of CPU per frame, well inside the
71 fps cap's 14.1 ms, and with frame generation on the game thread also spins ~3.2 ms inside FFX's
Present (8.7 ms on a single GPU). That spin is what holds it at ~66 fps. Moving FFX's Present off the
game thread (phase 2) is the fix; the mod's own ~1 ms of work is next (phase 3).

## Does the mod run on the game's thread? Yes

Fallout 4 simulates and records its D3D11 frame on one thread, the process's main thread. Every
per-frame call of MGPU Scaling runs there too: the render hooks, `DX12SwapChain::Present` (both
GPUs' submissions, the FSR 4.1 composite, FFX's prepare dispatch) and FFX's swap-chain `Present`.
Evidence: in the 2026-11-09 00:47 log, 220 of 224 lines (all stats and Present lines) come from
thread 19744, which `f4se_loader.log` names as the game's main thread. The code says the same
("Everything runs on the game's render thread", CrossAdapterBridge.h, PeerCopy.h).

What that thread spent per frame in the steady part of that run (FSR 4.1 Quality, D3D12 direct
copy, 3 frames in flight, AutoHDR, CS on), from the logs that existed before phase 1. **Superseded by
the phase 1 results below**, which measured every part (FFX's Present is a spin of ~3.2 ms, not a
1.4-2.6 ms sleep; the mod's own work is ~1.0 ms; the game's own CPU time ~9-10 ms):

| 10 s window | game fps | frame (ms) | FFX Present blocked | bridge submit | 3090 idle between frames |
|---|---|---|---|---|---|
| 00:48:12 | 69.4 | 14.4 | 2.39 | 0.32 | 3.19 (79% of frames) |
| 00:48:22 | 66.2 | 15.1 | 2.55 | 0.31 | 3.15 (74%) |
| 00:48:32 | 65.7 | 15.2 | 1.38 | 0.31 | 2.89 (85%) |

- The 3090 waits ~3 ms every frame, and its frame spans 11-12 ms from first to last command because
  the game thread feeds it draw by draw: the game thread is the limit, not the GPU.
- Of a ~15 ms game-thread frame, the mod's measured share is ~1.7-2.9 ms: 0.31 ms of submissions and
  1.4-2.6 ms waiting inside FFX's Present (it waits for FFX's presenter thread to finish compositing
  the previous real frame: `FrameInterpolationSwapchainDX12.cpp:2188`, see DISPLAY-THREAD.md). Not
  measured yet: the PostDisplay hook (FSR 4.1 dispatch, `WaitDisplayListDone`), the early-transfer
  hooks, the upscaler hooks, the UI-tiles measurement pass, the rest of our Present.
- ~12 ms is the game itself plus the other plugins (Community Shaders, HighFPSPhysicsFix, ...) and
  the NVIDIA D3D11 driver's submission work.

PresentMon cannot measure this thread here: the game never presents to a real swap chain (it
presents to our proxy), and the only real one is FFX's, presented from FFX's presenter thread. Its
CPUBusy/CPUWait columns describe that thread, not the game's.

## Phase 0: the PC (user; no code)

The Windows 11 reinstall reset things a single-thread-bound game is sensitive to:
1. **Power plan is "Balanced"** (2026-11-09). "Khorvie's PowerPlan", "CoreVeeAir's", "High
   performance" and "Ultimate Performance" are installed but not active. Balanced parks cores and ramps
   clocks slowly on the i9-7940X. Pick the plan used on Windows 10.
2. **Turbo Boost Max 3.0** (favoured cores, ~4.4 GHz on two cores of the 7940X): no Turbo Boost Max
   device or service is present on the new install. Check the BIOS option and whether Windows places
   the game thread on a favoured core (Task Manager / HWiNFO per-core clocks while the game runs).
3. **NVIDIA "Threaded optimization"** for Fallout4.exe: On or Auto (the driver moves D3D11 submission
   work to its own threads; the game renders on the 3090 in D3D11).
4. Hyper-Threading is off (14 cores / 14 threads): fine for Fallout 4, noted for comparisons.

Re-run the same spot after each change, frame generation on and off (it switches within a second):
the `game thread:` line shows the change directly in "the rest, busy" (all three phase 1 runs were on
Balanced, so they are the before).

## Phase 1: measure the game thread (code, small)

Status 2026-11-09: done. Steps 1 and 4 built (`GameThreadTime.h/.cpp`, the D3D11 flags line) and
run in game (runs 1-3 below); step 2 done as runs 2 and 3; step 3 (the trace) not done, optional.

1. **Game-thread accounting in the mod.** Done as `gtt::FrameBoundary` (top of
   `DX12SwapChain::Present`) and `gtt::Scope` (exclusive: a scope pauses while a nested one runs) on
   every game-thread entry point: our Present, FFX's Present, the end-of-imagespace hook
   (PostDisplay), the world-pass hooks, the upscaler's 14 hooks; each hook's call into the game's
   original function is a `kGame` scope, so that time counts as the game's. Our CPU waits
   (`CrossAdapterBridge::WaitCpu`, the frame-latency wait, our frame limiter) are `kWait`. Once per
   frame and around FFX's Present and the waits, `QueryThreadCycleTime` splits wall time into busy and
   waiting (calibrated against the TSC). Every 10 s:
   `[FG-GPU1] game thread: 15.12 ms/frame (max ..), busy 12.4 | MGPU Scaling work 0.62 ms: Present ..,
   PostDisplay .., world hooks .., upscaler hooks .. | MGPU Scaling waiting 2.51 ms: FFX Present 2.40
   (busy 0.2), fence/latency/limiter waits 0.11 | the rest 12.0 ms (busy 11.6, waiting 0.4): the game,
   other plugins, the D3D11 driver | N frames, H hook calls/frame`. Scopes on any other thread are
   counted (`calls off the game thread`) and not timed.
   Checked with a known workload outside the game (nested spins and sleeps): every share within
   0.2 ms; busy reads ~5% low (4.74 of 5.0 ms spun), so "waiting" in the rest is slightly
   overstated. Cost: two QPC reads per scope, two cycle-time reads per frame and per wait.
2. **Baselines** at the same spot: frame generation off in the same session (run 2), and
   `bFrameGenOnSecondaryGPU = 0` with FSR 3.1 on the 3090 at the same render resolution, frame
   generation on and off (run 3). FSR 4.1 cannot be used there: it needs the second GPU, and the game
   would render native 4K and turn GPU-bound. A run with the mod disabled would give fps only (no line);
   not done, and not needed now that the game's own share is measured.
3. **Optional: where the rest goes.** A CPU-sampling trace (`wpr -start CPU` ... `wpr -stop`, wpr.exe
   ships with Windows) of the game thread, grouped by module: Fallout4.exe, nvwgf2umx.dll (NVIDIA
   D3D11), d3d11.dll, FO4CommunityShaders.dll, HighFPSPhysicsFix.dll, our DLL, ... Reading the trace
   needs WPA from the Windows ADK, not installed (the one new tool this needs). Fallout4.exe has no
   symbols, so this gives modules, not functions; enough to tell driver from game from plugins.
4. Log the D3D11 device creation flags the game passes (the mod passes them through unchanged): if
   `D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS` were set, the driver could not
   thread its work (Phase 4). Done: `[FG] D3D11 device flags from the game: 0x.. (...)`.

### Phase 1 results (2026-11-09 01:16-01:18, runs 1 and 2; log in `D:\fgb\runs\20261109-runs1-2-fg-on-off`)

One busy spot, second GPU, FSR 4.1 Quality, D3D12 direct copy, 3 frames in flight, AutoHDR, CS on,
power plan Balanced. Frame generation on, then switched off in MCM (same session):

| per frame (ms) | FG on (01:17:27) | FG off (01:17:57) |
|---|---|---|
| game fps | 66.2 | 71.0 (the cap) |
| frame | 15.11 | 14.08 |
| thread busy | 13.00 | 10.71 |
| MGPU Scaling work | 1.03 (Present 0.28, PostDisplay 0.29, world hooks 0.41, upscaler hooks 0.05) | 0.96 |
| inside FFX's Present | **3.24, busy 3.16** | 0.26, busy 0.24 |
| the rest (game, plugins, driver) | 10.83: busy 8.81, waiting 2.02 | 12.86: busy 9.51, waiting 3.35 (the limiter at the cap) |
| 3090 idle between frames | 2.92 | 1.42 |

- **Frame generation costs the game thread ~3 ms per frame, all inside FFX's Present, and it is
  spinning, not sleeping** (busy 3.16 of 3.24 ms). FFX's swap chain waits for its presenter thread's
  composition of the previous frame there (DISPLAY-THREAD.md) and, by default, spins on the fence:
  `FfxApiSwapchainFramePacingTuning::allowWaitForSingleObjectOnFence` is "Default is false", and the
  mod never sets `FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING`. That 3 ms is the whole gap
  between 66 fps and the cap: without it the frame would be ~11.9 ms.
- Spinning or sleeping, the game thread is blocked either way; only Phase 2 gives the time back.
  Setting `allowWaitForSingleObjectOnFence` would only stop it burning a core (power and turbo headroom
  for the other threads; FFX's presenter thread also spins for pacing unless `allowHybridSpin`).
  Worth an A/B setting later, not a fix.
- The game itself needs ~9-9.5 ms of CPU per frame at this spot; with FG off it had 3.35 ms of slack
  at the cap.
- MGPU Scaling's own work is ~1.0 ms (world hooks 0.4: depth/motion-vector copies and early lanes;
  PostDisplay 0.3; Present 0.3): Phase 3's target.
- D3D11 flags from the game: `0x0` (none), so nothing stops the NVIDIA driver from threading its work.
- Open: the rest waits ~2 ms per frame below the cap with FG on (busy reads ~5% low, so ~0.5 ms of that
  is the measurement). Phase 1.3's trace would say where.
- Aside: while loading, the upscaler's hooks took ~4.6 s in total (318 frames at 14.5 ms in the second
  10 s window), probably first-use setup and runtime shader compilation; a loading-time cost to look at
  separately.

Run 3 (01:27-01:29, `D:\fgb\runs\20261109-run3-single-gpu`): `bFrameGenOnSecondaryGPU = 0`,
`iUpscaleMethodPreference = 1` (FSR 3.1 Quality on the 3090, 2560x1440 like runs 1-2), same spot. FSR SDK
2.4 offered only swap chain 3.1.7 + FG 3.1.6 (NVIDIA); 2 frames in flight (`bExtraFrameInFlight` is
second-GPU only); the 3090 presents to the 9060's monitor through Windows' cross-adapter copy.

| per frame (ms) | single GPU, FG on (01:28:2x-01:28:5x) | single GPU, FG off (01:29:0x) | second GPU, FG on (run 1) |
|---|---|---|---|
| game fps (presented) | 51.8 (103.6) | 71.0, the cap | 66.2 (132.4) |
| frame | 19.31 | 14.08 | 15.11 |
| thread busy | 17.9 | 10.53 | 13.00 |
| MGPU Scaling work | 0.54 (Present 0.39, upscaler hooks 0.14) | 0.48 | 1.03 |
| inside FFX's Present | **8.7, busy 8.4** | 0.42 | 3.24, busy 3.16 |
| the rest | 10.0: busy 8.9, waiting 1.2 | 13.19: busy 9.65, waiting 3.54 (limiter) | 10.83: busy 8.81, waiting 2.02 |
| 3090 idle between frames | 2.45 | 0.78 | 2.92 |

- **The second GPU earns its keep on the game thread**: single-GPU frame generation spins 8.7 ms per
  frame in FFX's Present (2 frames in flight, and the 3090 also runs the interpolation), the second GPU
  3.2 ms. 52 vs 66 game fps, 104 vs 132 presented.
- The game's own CPU time is the same in every run (busy 8.8-9.7 ms per frame): the measurement is
  stable, and the game itself fits in the 14.1 ms of the cap with room to spare.
- MGPU Scaling's own work: 0.5 ms single-GPU vs 1.0 ms with the second GPU. The bridge's hooks (world
  hooks 0.4, PostDisplay 0.3) are the difference: Phase 3.
- Single GPU with FG off reaches the cap, but the 3090 has only 0.8 ms of idle left there.
- First in-game run of single-GPU mode under AutoHDR (HDR10): `every frame is converted on the game's
  GPU ... (single-GPU mode)` and `first frame converted into the R10G10B10A2_UNORM (HDR10) back
  buffer`; the user saw a correct picture. (ReShade reported three unused effects failing to compile in
  this start only; they compiled in earlier starts, and none is in the preset.)

**Conclusion of phase 1:** at this spot the only thing between frame generation and the 71 cap is the
~3.2 ms the game thread spins in FFX's Present. Phase 2 next.

## Phase 2: the display thread ([DISPLAY-THREAD.md](DISPLAY-THREAD.md))

**Done 2026-11-09**, always on in second-GPU mode with FSR3 frame generation (no setting). Result at
the measured spot: 71.0 game fps (the cap; was 66.2), game thread 14.09 ms/frame with 0.00 ms waiting
for the display thread, MGPU Scaling's work on it 0.72 ms (was 1.03). It also moves two items listed under phase 3 below: B's early unpack submissions (world
hooks, PostDisplay) and the FSR 4.1 dispatch (PostDisplay) are queued to the display thread, so those
hooks keep only the D3D11 work and side A's copies.

Moves the display GPU's half of each frame (unpack submission, the direct list with the FSR 4.1
composite and FFX's prepare, and FFX's `Present`) to a thread of its own. The game thread hands over a
`FramePacket` and returns; it waits only when it runs more frames ahead than the slots allow.
The design there is complete; prerequisites that changed since it was written:
- The D3D12 direct-copy route (2026-11-09) has no Vulkan submission on the B side any more: one
  thing less to lock.
- Its "do UI tiles first" condition no longer holds: the tiles shorten the PCIe chain, but on the
  game thread they save nothing while FFX's Present still blocks it.

- FFX's Present spins rather than sleeps (phase 1): on its own thread it will keep a core busy ~3 ms
  per frame. Fine on 14 cores; `allowWaitForSingleObjectOnFence` is the knob if it ever matters.
- The game-thread line must follow the work: `FrameBoundary` and the game thread's scopes stay; FFX's
  Present and the display list move to the new thread (they would show as "calls off the game
  thread"), so the display thread needs its own line and the game thread a "waiting for the display
  thread" share (details in DISPLAY-THREAD.md).
- Single-GPU mode spins 8.7 ms per frame in FFX's Present (run 3): the same split would help it more.
  First version: second-GPU mode; single GPU as a later step.

Expected (measured in phase 1): the 3.2 ms spin and most of our Present (0.3 ms) leave the game
thread: 15.1 ms → ~11.9 ms per frame at the measured spot, i.e. the 71 cap with ~2 ms to spare. Accept
on the game-thread line: no FFX Present on the game thread, "waiting for the display thread" near 0
below the cap, the cap reached at the same spot with frame generation on; pacing (PresentMon on the
real swap chain is valid for that) and latency as in DISPLAY-THREAD.md.

## Phase 3: the rest of the mod's game-thread work

Measured in phase 1: ~1.0 ms per frame with the second GPU (world hooks 0.41, PostDisplay 0.29,
Present 0.28, upscaler hooks 0.05), ~0.5 ms on a single GPU: the second GPU's transport hooks are the
difference. Worth doing after phase 2 if the game thread is still the limit (busier spots, CS
features); it would be ~7% of a 14 ms frame.
- World hooks (0.41): the depth / motion-vector copies into the shared textures are D3D11 and stay;
  the early lanes' A-side copy-queue submissions and fence calls (`TransferGroup`) can be queued to
  the display thread.
- PostDisplay (0.29): `SecondaryUpscale::BeginFrame` (FSR 4.1 dispatch on the display GPU, after a CPU
  `WaitDisplayListDone`) and the B-side early unpack are display-GPU work: into the packet too. The
  UI-free capture itself is D3D11 and stays.
- Present (0.28): the A-side `Transfer` submission (copy queue, fences) can follow; the D3D11 copy into
  the slot's shared texture and its fence signal must stay (the D3D11 immediate context is not
  thread-safe).
- The UI-tiles measurement pass (step 1 of UI-TILES.md, at the top of Present, D3D11): off unless
  measuring.

## Phase 4: the game's own load (~9-10 ms busy at the measured spot), guided by Phase 1

The mod cannot multithread the engine's renderer. At the measured spot the game already fits in the
cap; this matters for busier places (downtown Boston, big settlements, heavy CS presets) and for
going above 71. Also open from phase 1: the game thread waits ~1-2 ms per frame below the cap outside
the mod (step 1.3's trace would show where). What the mod can do is measure every lever A/B with the
accounting line:
- Driver: NVIDIA threaded optimization (Phase 0), the creation flags (Phase 1.4).
- Plugins: Community Shaders features with CPU passes; DrawCallsReducer (installed);
  HighFPSPhysicsFix's settings.
- Game settings known to cost draw calls on the game thread: directional shadow distance and splits
  (`fShadowDistance`, `iDirShadowSplits`), object/actor fade; precombines/previs intact (PRP).
These are the user's choices; the plan only provides the numbers.

## Phase 5 (optional): more frames out of each game frame

FFX 2.4's frame-generation dispatch has `numGeneratedFrames` with up to 4 outputs; the mod never sets
it (`iFrameGenFrames` only applies to DLSS-G). If the 9060's 4.0.2 provider and FFX's swap chain
accept 2-3 generated frames, a 48 fps dip would still fill the 144 Hz display. It does not raise the
base frame rate or lower input latency; it only helps where the game thread dips far below 72. First
a probe: does the provider accept `numGeneratedFrames = 2`?

## Order

| step | who | effort | status | effect on the game thread (FG on, measured spot) |
|---|---|---|---|---|
| Phase 0 | user | minutes | open (Balanced in all runs) | unknown; shows in "the rest, busy" |
| Phase 1 | code | small | **done** | none (measurement) |
| Phase 2 | code | large (DISPLAY-THREAD.md) | **done: 66 -> 71 fps (the cap)** | -3.2 ms/frame (the FFX spin) + part of our Present: ~66 fps → the 71 cap |
| Phase 3 | code | medium | after 2 | up to ~-0.7 ms/frame |
| Phase 4 | user + numbers | varies | as needed | the game's own 9-10 ms; matters in busier places |
| Phase 5 | probe, then code | medium | optional | none on the game thread; smoother output in dips |
