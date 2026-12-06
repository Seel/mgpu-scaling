# Plan: sessions that run slow after a load screen

Status: **ROOT CAUSE CONFIRMED (2026-12-06 — H1.3).**
- Adding `[module.dll+0xoffset]` to `threads:` identified the `prio 1` 74–86% CPU thread as `nvwgf2umx.dll+0xfd668c` (NVIDIA's D3D11 driver worker thread).
- Toggling NVIDIA Profile Inspector `Threaded optimization` (`On` / `Off`) did not fix it (NVIDIA's D3D11 driver worker thread is always active).
- Setting `cetweaks`'s `iRenderer_D3D11FramePresent = 2` (which gives the render GPU's D3D11 driver a real frame-boundary `Present` when borderless windowed — its `1 = auto` did not detect `AAAMGPUScaling.dll`) immediately dropped `nvwgf2umx.dll+0xfd668c` from **74–86% → 21–25% CPU** and restored a locked **70.8 game fps / 141.6 presented fps** with `5.97 ms` limiter slack.
- Fixed directly in `AAAMGPUScaling.dll`: `DX12SwapChain::CreateRenderGPUPresentSwapChain()` (`bRenderGPUPresent = 1` default, borderless windowed) presents a hidden 16×16 D3D11 swap chain on the render GPU once per frame so users get the fix automatically without needing `cetweaks`.

*(Original investigation notes below, written 2026-11-09 ~18:30:)*

## The two symptoms

**A. Half (or a third) of the frame rate for a whole session, after a load screen.** The game holds
the 71 cap, a load screen (or, less often, closing the pause menu) flips it to a rock-steady 35.5 fps
(or ~20-24 with mixtures), and the next load flips it back: "fine -> loaded a different location ->
fps halved -> loaded again -> fine again" (user, 18:15). The user's load screens render nothing
(HighFPSPhysicsFix `DisableBlackLoadingScreens`, `DisableAnimationOnLoadingScreens`,
`LoadingScreenFPS=999`). **The user never saw this without MGPU Scaling**: an interaction, not the game
or HighFPSPhysicsFix alone.

**B. Somewhat lower, not halved** (18:21, `D:\fgb\runs\20261109-182047-direct1-hdr`, with
`OneThreadWhileLoading=false`): 58-65 game fps instead of the cap at the usual spot, frame generation
below 50% in windows with pause-menu visits (frame generation is off in menus: expected). Possibly a
milder form of A.

## What the logs show (runs in `D:\fgb\runs`, 2026-11-09)

| | good (e.g. 18:12:30, 18:13:26) | A, slow (17:57-17:58, 18:12:53-18:13:16) | B (18:21:40-18:22:20) |
|---|---|---|---|
| game fps | 71 (cap) | 35.3-35.8 / 29-36 | 50-65 |
| Present -> first world-pass hook (game update + opaque world) | 5.4-7.7 ms, busy 4.4-5.1 | 22.5-28.4, busy 11.7-14.9 | 10.1-12.8, busy 5.2-8.7 |
| world-pass hook -> end of imagespace | 0.9-2.1 | 0.7-1.9 | 0.7-1.7 |
| -> next Present (UI, HighFPSPhysicsFix's limiter) | 4.5-7.5 (limiter slack) | 0.3-0.5 | 2.5-4.4 |
| helper work across cores | spread (several cores 15-40%) | on one core (69-80%), the rest 5-22% | one unnamed thread at 46-60% (id 15380, priority above normal) |
| game thread core moves / 10 s | ~40-110 | ~250 | ~160-230 |

Ruled out by the `system:` line in slow windows: CPU clock of the game thread's core (speed test
4.69-4.71 GHz; one exception, 3.08 GHz at 18:21:29, see H5), Windows power throttling (opted out since
17:40, still happened), timer resolution (Sleep(1) 1-2 ms), window focus (100%), VRAM (far below
budget). The display thread is idle 13-27 ms per frame and the game thread never waits for it. The
upscaler's settings reload on pause-menu close changes nothing. Our own work on the game thread is the
same in good and slow windows (0.6-0.8 ms).

## Hypotheses, most likely first, each with its test

**H1. The NVIDIA D3D11 driver's threaded optimization switches mode at a load screen.** With threaded
optimization the driver hands D3D11 submission to its own worker thread; on "Auto" the driver decides
by itself, and (unverified) may change its mind at run time. MGPU Scaling gives the game a proxy swap chain, so the D3D11 driver never sees a
Present (no frame boundaries), and during the user's render-less, uncapped load screens it sees an
unusual submission pattern. If the driver leaves threaded mode (or crams its worker work), the game
thread does the driver's work itself (more busy in the update phase, where most D3D11 calls are) and
waits on the driver (more waiting). "Never without the mod" fits: without it the driver sees normal
Presents. Tests:
1. Identify thread 15380 and the one busy core in symptom A: log each busy thread's start module
   (see "Build first"). An `nvwgf2umx.dll` thread doing the helper work points here.
2. NVIDIA Control Panel, Fallout4.exe: Threaded optimization **On** (not Auto), then 10 loads; then
   **Off**, 10 loads. If On never flips and Off is always slow-ish, this is it.
3. If confirmed and "On" is not an acceptable answer for users, give the driver the frame boundary it
   is missing: present a tiny hidden D3D11 swap chain on the render GPU once per game frame (the
   driver's heuristics key on Presents; whether they do here is exactly what test 2 shows).

**H2. HighFPSPhysicsFix's `OneThreadWhileLoading` is not undone after a fast load.** It restricts the
game to one CPU thread while loading (the ini says "when starting a new game", but the plugin cannot
tell a new game from a load, so it runs at every load). Symptom A's "helper work on one core" matches.
18:21 with `false`: no halving in that short run, but B. Test: 10+ loads with `false` (count them from
the log, see "Build first"); the `threads:` line shows whether any thread is pinned ("on CPU n").
Why only with MGPU Scaling: unknown; maybe its load-screen frame timing or the extra threads it starts
(display thread, FFX's threads) during the loading window.

**H3. Spinning threads.** FFX's "AMD ML Interpolation Thread" (FSR 4 frame generation 4.0.2) used 92%
of a core in the one B window with uninterrupted frame generation; FFX's presenter thread spins for
pacing; our display thread spins ~1-3 ms per frame inside FFX's Present (FFX spins on fences by
default). Three spinning threads plus the game's own may cost the game thread turbo headroom or a core.
Tests: `iFSRFrameGenProvider = 1` (FSR 3.1.6, no ML thread) at the same spot; FFX frame-pacing tuning
(`FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING`: `allowWaitForSingleObjectOnFence = true`,
`allowHybridSpin` off) as an MCM switch for A/B.

**H4. Our per-frame work at uncapped load screens.** During `LoadingScreenFPS=999` the game presents as
fast as it can and every Present runs our full path (D3D11 copy, the bridge's copies, the display
thread, FFX). A different state at the end of the load (queues backed up, fences far ahead, the
display thread's queue full) could leave the next frames in a bad rhythm. Test: log the load screen's
frame count and rate and our queue depths at its end; try skipping the bridge's transfer while the
LoadingMenu is open (the screen is black anyway).

**H5. CPU clock dips.** One B window measured the game thread's core at 3.08 GHz. Watch whether low
speed-test values line up with slow windows; if so, check package power/thermals (HWiNFO) and the power
plan ("Khorvie's PowerPlan" since ~17:40; Balanced before).

## Build first (small, diagnostics only)

1. `threads:` line: each busy thread's start module (`NtQueryInformationThread`
   `ThreadQuerySetWin32StartAddress` -> `GetModuleHandleExW(FROM_ADDRESS)` -> file name), so
   `nvwgf2umx.dll`, `Fallout4.exe`, `amd_fidelityfx_*`, `AAAMGPUScaling.dll` are told apart.
2. Load screens in the log: `LoadingMenu` open/close (MenuOpenCloseEvent, which the upscaler already
   sinks), with the number of frames presented during it, its duration, and one `threads:` snapshot
   right after it closes (affinities at that moment).
3. Per 10 s window: the share of frames with frame generation on, so menu windows are recognisable
   in the "generated %" column.

## Test protocol (user)

Same save and spot as today's runs, `tools/save-runs.ps1` after every session. Per configuration: load
10 different locations (fast travel or the load menu), stand 20 s after each, note which loads came out
slow. Configurations, one per session:
1. Current settings (baseline count of slow loads).
2. NVIDIA threaded optimization On (H1).
3. NVIDIA threaded optimization Off (H1).
4. `OneThreadWhileLoading=false` (H2; the 18:21 run was the first).
5. If still open: `iFSRFrameGenProvider = 1` (H3).
6. Without MGPU Scaling (to confirm "never without it" with the same count of loads; fps only).

## Done when

10 loads in a row at the 71 cap with frame generation at 50%, under the configuration that fixes it,
and the cause named in SESSION-NOTES.md. If the fix is a setting outside the mod (NVCP, HFPF), the
README says so under "Known risks / first things to check"; if it is in the mod, it ships as default.
