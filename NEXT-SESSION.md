# Next session: start here

## Open: Fallout 4 1.10.163 (OG, `D:\games\Fallout 4 GOTY`, F4SE 0.6.23) crashed on starting/loading a game (2026-11-26)

Buffout: `AAAMGPUScaling.dll` -> `RE::UI::GetMenu` -> `Fallout4.exe+1333030` (address-library ID 0) -> null
read, on the first world frame (`up::Upscaling::CheckNativeMenuOpen`). CommonLibF4 at the pinned revision
(2026-04-26) takes `BSReadWriteLock::lock_read` inline in `UI::GetMenu`, and that ID is `{ 0, 2267897 }`:
no OG address, so the call jumped into an unrelated function. Not F4SE. Fixed: the six native-render
menus are tracked from `MenuOpenCloseEvent` (`Upscaling::nativeMenusOpen`), no per-frame menu-map lookup
or lock on any runtime. Every other address the plugin uses has an OG ID and OG offsets.

**Test** on OG: start and load a game; open the Pip-Boy, a container, a terminal, barter, examine (the
`[UPSCALE] <menu> open: rendering natively` / `closed` lines, picture native in each), a load screen,
then quit. Both A/B packages (`D:\fgb\MGPU-Scaling-EarlyWorld.zip`, `...-MergedHudless.zip`) carry the
fix. This was the first fault on OG; others may hide behind it.

## Open: quality mode switches in game with FSR 4.1 on the second GPU (2026-11-17, not run yet)

Before: any quality mode other than the start one made the game render natively until a restart
(`ReadyFor` wanted the exact size). Now everything is sized once for Quality's render size (or 4K when
the game starts in Native AA), and each frame uses the top-left corner it was rendered at:
`Upscaling::LatchLaneExtent` (once per frame, from the upscaler's per-frame size) ->
`CrossAdapterBridge::SetFrameExtent` (recorded per slot; both GPUs copy that box of the render-resolution
lanes) -> `SecondaryUpscale::BeginFrame` (per-slot render size: FSR 4.1's `renderSize` and motion-vector
scale, frame generation's `frameOverride`, the composite) -> `SecondaryUpscaleCS.hlsl` takes the render
size and scale in b0 instead of compile-time defines (one `MakeBlitConstants` for both GPUs, so the
background stays bit-identical). FSR 4.1's history resets on a size change. The PCIe stat line counts
what was really copied. User-visible cost: a session started below Quality now sizes for Quality.
Not set: `FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION` (sizes only change on a mode switch, with a reset).

**Test**: start in Quality; switch to Balanced, Performance, Ultra Performance and back in MCM, with
frame generation on. Look at: picture sharp and in place after each switch (no offset or stretched
corner), the UI composite (HUD text clean, no ghost of the old size), generated frames (50%), the
`[FSR4] render size ... ->` lines, the 10 s `[FSR4] WxH ->` line, and `MB/frame` dropping with the mode.
Native AA in game should log the WARN and render natively. Then quit (exit lines as below).

## Open: PC hangs after quitting / changing upscaling settings (2026-11-17)

The user reports that the game, and sometimes the whole PC, crashes after closing the game or after
changing the upscaling quality in MCM. They saw it before the display thread too, "when one GPU is
removed while the other still talks to it". Evidence (Event Log):
- **Four hard hangs**: Nov 10 at 05:15, 06:08 and 06:18, and Nov 11 at 02:57, all with the 11-09
  19:21 build. Kernel-Power 41, BugcheckCode 0, power-button timestamp, no dump, no WHEA: the same
  signature as the Nov 8 Alt+F4 hang. None of these runs' logs were kept (the log is overwritten at
  every start). The 9060 drives the monitor, so a hung 9060 looks like a dead PC even if Windows
  still runs.
- `nvlddmkm` event 153 at 11-17 02:36 (a 3090 driver reset); unknown whether the game was running.
- Fallout4 dump 11-10 06:47: Community Shaders aborts in a static destructor at DLL detach
  (`UnifiedWater` singleton). That one is not ours, but it shows the game sometimes ends through
  `ExitProcess`, which runs every DLL's destructors after the drivers have detached.

No mechanism in the code is proven; the quality change only switches the upscaler to native
(`ReadyFor` size mismatch) and found no cross-GPU path. Fixed what can let one GPU touch the other
after it is gone (build of 2026-11-17, `CrossAdapterBridge::OnProcessExit`, README "At exit" and
"A lost GPU"):
1. At exit the bridge first refuses all work and the game thread's Present returns at once (before:
   an exit on another thread let the game thread keep transferring, and present on its own thread
   next to a still-running display thread).
2. The display thread drops the frames it has not started (before: it presented them all, with only
   1 s to do it).
3. If the GPUs are not idle after 2 s, nothing is released, not even the 3090's views (before: the
   views were closed while the 3090's copies through them might still be queued).
4. The six singletons are never destroyed: no D3D12 release at DLL detach on the `ExitProcess` path.
5. Lost GPU: `GetDeviceRemovedReason` on both devices before every transfer/unpack. After a reset no
   more P2P copies and no CPU reads of the 9060's VRAM blocks (the 3090 used to keep writing into
   the reset 9060 every frame until the game died).

**Test**: quit ~10 times (Alt+F4, main menu, quit from the pause menu), and change Quality Mode in
MCM a few times, then quit. Keep each log (`tools/save-runs.ps1`). The last lines should be
`display thread N ended` (maybe after `... item(s) not started yet dropped`) and `direct GPU copy:
... both GPUs idle, closed the render GPU's views ..., then freed the blocks`. Look for
`nothing released` (says why) and `GPU was lost`. If a hang still happens: note the time and what
was done just before; the next start's log is gone, so save the previous one first. A further step
if it does: `bDirectGPUCopy = 0` for a few sessions, to tell the direct copy apart from the rest.

## Current focus: slow sessions after load screens -> [plans/SLOW-SESSIONS.md](plans/SLOW-SESSIONS.md)

Some load screens leave the game at half the frame cap (or somewhat lower) until the next load; the user
never saw it without MGPU Scaling. The plan lists what the logs show, five hypotheses with tests (NVIDIA
threaded optimization first), three small diagnostics to build first, and a 10-loads-per-configuration
test protocol. Latest build: `D:\fgb\MGPU-Scaling.zip` 18:17 (display thread always on in second-GPU
mode, hidden `bDisplayThread = 0` ini switch for A/B, power-throttling opt-out, `system:`, `game thread
phases:` and `threads:` lines). The user's HighFPSPhysicsFix ini now has `OneThreadWhileLoading=false`
(18:20); they may want it back on for a new game. Newer build: 19:21, with test switches that keep frame
generation on through menus, and through load screens as far as the loading-screen hook allows (next
section).


## Open: frame generation through menus; the workbench weapon model (2026-11-09 night)

Build `D:\fgb\MGPU-Scaling.zip` 19:21. Made to test whether frame generation switching off and on at
menu and load-screen transitions has anything to do with the slow state above. **Not run against the
slow state yet**: with both switches below at 0, do the 10-load protocol of SLOW-SESSIONS.md.

- `bDisableInMenus = 0` (`[FrameGeneration]`, MCM) now really keeps frame generation on in menus. It used
  to cover only `Main::inMenuMode`; `Main::gameActive` (false while paused: pause menu, Pip-Boy, map) and
  `UI::movementToDirectionalCount` (menus that take the movement keys) turned it off regardless
  (DX12SwapChain.cpp, the game-thread FG decision). New line on every change of the three flags:
  `[FG-GPU1] menu state: inMenuMode=.. paused=.. movementToDirectional=.., bDisableInMenus=.. -> ...`.
- Hidden test switch `bNativeInMenus = 0` (`[Upscaling]`, not in MCM or the shipped ini; read again when
  the pause menu closes) keeps upscaling on in the six menus FO4Upscaling renders natively: ExamineMenu,
  PipboyMenu, LoadingMenu, TerminalMenu, ContainerMenu, BarterMenu (upscaler `GetUpscaleMethod`). In
  second-GPU mode frame generation runs only on upscaled frames, so this is what keeps it on there.
  `[UPSCALE] <menu> open: ...` / `closed` lines; the `[SETTINGS] Loaded:` line shows `nativeInMenus=`.
  Default 1 = before. Why FO4Upscaling went native there is not written down anywhere (its repo is one
  squashed commit); most likely because these menus draw their own 3D (Interface3D) during the UI pass,
  with the jitter and render scale the upscaler set for the world still in place. community-shaders' FO4
  upscaler draws those after the upscale at ratio 1 instead
  (`research/repos/fo4-community-shaders/docs/deviations/Upscaling.md`, "Menus and offscreen cameras").

**User's first look with both at 0: "doesn't seem so bad"**. One defect so far: the weapon models
in the workbench (ExamineMenu) are a little fuzzy and **the world bleeds into them slightly**. The user is
sure it is the upscaler, not frame generation. Not yet looked at: Pip-Boy screen, terminals, the
container/barter item preview, the LoadingMenu hook (`LoadingMenu_Render_UpdateTemporalData` forces render
scale 1 on every loading-screen frame, which now fights the upscaler there).

Likely cause of the bleed (not confirmed): the examine model is drawn in the UI pass, after `PostDisplay`
captured the scene and the blit filled the frame buffer with the stretched render-resolution scene. To the
display GPU's `Composite` (`SecondaryUpscaleCS.hlsl`) it is therefore UI:
`out = final + (upscaled - background) * (1 - alpha)`, with alpha the smallest coverage that explains
`final - background`. An opaque model pixel whose colour is close to the stretched world behind it gets
alpha < 1, so FSR 4.1's world detail is added into the weapon. Fuzziness: probably the model drawn with the
world's jitter (per-frame sub-pixel shake), maybe also the bleed changing every frame.

What to do:
1. Confirm: a test build whose `Composite` treats any change as opaque (alpha = 1 where `final` differs
   from `background`). If the bleed goes, it is the composite; if the weapon is still soft, look at jitter.
2. Bleed: tell the composite where menu 3D is opaque, e.g. hook the Interface3D draw in the UI pass
   (community-shaders hooks `DrawWorld::Render_UI`, `src/Render/TemporalRenderHooks.cpp`) and mark its
   pixels (a coverage lane or stencil) so alpha = 1 there.
3. Jitter: zero `BSGraphics::State` `offsetX/offsetY` around that draw and restore them after, the way the
   LoadingMenu hook forces ratio 1.
4. Then the other five menus; and once menus are proven good in game, drop `bNativeInMenus` (and the native
   path) per the "drop superseded options" rule.


## Phase 2 done: the display thread (2026-11-09 afternoon)

FFX's Present and the display GPU's half of each frame run on their own thread, always in second-GPU
mode (no setting any more). At the measured spot: 71 fps (the cap) instead of 66, the game thread
never waits for it ([plans/DISPLAY-THREAD.md](plans/DISPLAY-THREAD.md), "Result"). Build
`D:\fgb\MGPU-Scaling.zip` 17:31: the build the user tested at 17:20, minus the setting, plus the fixes
from an independent review (exit and error paths, test presents; DISPLAY-THREAD.md "As built").
Open:
- Not tested yet: menus/Pip-Boy/loading another save/alt-tab over a longer session, 2 frames in flight,
  PresentMon pacing.
- **Slow state after some load screens**: the game's update gets slow and its helper work sits on one
  core (DISPLAY-THREAD.md "Update 18:15"). Suspect HighFPSPhysicsFix `OneThreadWhileLoading=true`; the
  user tests `false`. Build 18:17's `threads:` line shows whether threads are pinned in a slow window.
- **The slow state flips at menu closes** (pause menu, loading a save) and then sits at a fraction of
  the cap (35.5 = half of 71) with the game thread idle half the time; DISPLAY-THREAD.md "Update 18:05".
  Build 18:09 logs `game thread phases:`. When it happens again, compare the phases line of a slow
  window with a good one: the phase that gains the ~13 ms of non-busy time says who waits.
- **Pacing A/B at the heavier location** (probably the same problem, it followed a pause-menu close) (the 3090 is the limit there, ~60 fps): PresentMon, 60 s each,
  `bDisplayThread = 1` vs `= 0` (hidden ini switch, build 17:51), same spot and camera. Captures in
  `D:\fgb\presentmon\captures`; `tools/presentmon-summary.ps1` compares them. See DISPLAY-THREAD.md,
  "Open: frame pacing".
- **The intermittent slow start** (~20 fps for a whole session, a restart fixes it; 17:16, 17:19, 17:33,
  and 11-08 01:51): not the display thread or the inline path; the game thread itself runs slowly.
  Build 17:42 opts the game out of Windows power throttling (maybe that alone fixes it) and logs a
  `[FG-GPU1] system:` line every 10 s. When a slow start happens again: keep the log
  (`tools/save-runs.ps1`) and compare its `system:` lines with a good start's (README, "What to look
  for"). If no slow start appears over many starts, the opt-out probably fixed it.
- Next on the plan: phase 3 (the rest of the mod's ~0.7 ms on the game thread), or phase 0 (power plan),
  or back to UI tiles, since the game thread now has ~5 ms of slack at the cap.

## Current focus: the CPU-bound game thread (2026-11-09)

Plan: [plans/CPU-BOUND.md](plans/CPU-BOUND.md). The mod runs on Fallout 4's main thread and costs it
~1.7-2.9 ms of a ~15 ms frame (mostly waiting in FFX's Present); the 3090 idles ~3 ms/frame. Order:
Phase 0 the PC (power plan is Balanced after the reinstall; user), Phase 1 game-thread accounting
(code), Phase 2 the display thread ([plans/DISPLAY-THREAD.md](plans/DISPLAY-THREAD.md), now before UI tiles).

**Phase 1 is built** (`D:\fgb\MGPU-Scaling.zip`, 2026-11-09 01:07): the `[FG-GPU1] game thread: ...`
line every 10 s and `[FG] D3D11 device flags from the game: ...` at start (README, "What to look for").
Not run in game yet. Runs wanted, each ~60 s settled at one busy spot below the cap, logs kept with
`tools/save-runs.ps1`:
1. Current settings (second GPU, FSR 4.1, D3D12 direct copy, 3 frames in flight).
2. Same spot, `bFrameGenerationMode = 0` (applies within a second): what frame generation costs the
   game thread.
3. `bFrameGenOnSecondaryGPU = 0` (restart): single-GPU frame generation on the 3090.
4. Optional: the mod disabled, fps only (nothing to log).
Then read: MGPU Scaling work + waiting vs the rest, the rest's busy vs frame time, the D3D11 flags.
**Runs 1 and 2 done** (01:16-01:18, `D:\fgb\runs\20261109-runs1-2-fg-on-off`): FG costs the game thread
~3.2 ms/frame spinning inside FFX's Present (66 fps vs the 71 cap with FG off); table in CPU-BOUND.md.
**Run 3 done** (01:27-01:29, `D:\fgb\runs\20261109-run3-single-gpu`, FSR 3.1 on the 3090): single-GPU FG
spins 8.7 ms/frame in FFX's Present (52 game / 104 presented fps vs 66 / 132 with the second GPU); the
game's own CPU time is 8.8-9.7 ms in every run. Phase 1 is complete: **next is Phase 2, the display
thread** ([plans/DISPLAY-THREAD.md](plans/DISPLAY-THREAD.md)). The user's settings must be back at
`bFrameGenOnSecondaryGPU = 1`, `iUpscaleMethodPreference = 3` after run 3.
Phase 0 (power plan etc.) between runs if the user changes it: note which run had which plan.

## D3D12 direct-copy route: works in game (2026-11-09 00:47-00:49)

User's run with `iDirectGPUCopyRoute = 0`, 3090 preferred (log also shows the GPU-role fix's
3090-start path: `the game picked "NVIDIA GeForce RTX 3090", which drives no display; it renders
there`), FSR 4.1 Quality, 3 frames in flight, AutoHDR:
- `D3D12 GPU upload heaps on the display GPU ... No Vulkan`; four lanes as GPU upload heaps (95.1 MB
  final frame, 3 x 42.4 MB render-res lanes); no Vulkan device created.
- Every frame direct in every 10 s window (e.g. 694/694), check values late 0, no errors or guard.
- 61.3-70.8 game fps → 122.5-138.8 presented, 50% generated (one window 9% with a history reset:
  a camera cut, not the copy). Copy on 3090 7.56-7.84 ms; display GPU unpack (copy queue, now reading
  the upload heaps) avg 2.3 ms, ending 0.6-0.7 ms after the 3090's copy ends; submit 0.30-0.32 ms
  (Vulkan run 00:24: 0.40 ms).
- Clean exit: `the game is terminating itself; closed the render GPU's views ..., then freed the blocks`.
Not done: a same-spot A/B against `iDirectGPUCopyRoute = 1` (the 00:24 Vulkan run was elsewhere).

### The test plan as written before the run

`bDirectGPUCopy` has a second route now: on Windows 11 24H2+ the 9060's own D3D12 device owns the
VRAM blocks as **GPU upload heaps** and its copy queue unpacks straight out of them: no Vulkan device,
no landing heap, no per-frame Vulkan copy (1.5-1.6 ms avg on Win11 in the 00:24 run), half the extra
VRAM. `iDirectGPUCopyRoute` (`[FrameGeneration]`, MCM "Direct Copy Route"): 0 = automatic (D3D12 when
the 9060 offers GPU upload heaps, else Vulkan), 1 = Vulkan (kept for Windows 10 and for A/B). Proven
first in `tools/p2p-probe --upload-heap` (probe README, "Measured on Windows 11"). Build:
`D:\fgb\MGPU-Scaling.zip` (2026-11-09 ~00:5x). Not run in game yet.

Test (user's settings: bDirectGPUCopy=1, 3 frames in flight, FSR 4.1 Quality, AutoHDR):
1. `iDirectGPUCopyRoute = 0`: expect `direct GPU copy: D3D12 GPU upload heaps on the display GPU ...
   No Vulkan`, per lane `... GPU upload heap on the display GPU (VRAM, CPU-visible, mapped at ...), read
   in place`, every 10 s `N/N frames into the display GPU's VRAM (D3D12 GPU upload heaps, read in place)
   | check values found ... (late 0)`, and no `direct GPU copy: Vulkan ...` line. At quit: `closed the
   render GPU's views ..., then freed the blocks`. Compare game fps, `display GPU: unpack`, `timeline`
   and `submit` with the 00:24 Vulkan run (63.7-66.3 game fps, copy on 3090 7.75 ms, submit 0.40 ms).
2. `iDirectGPUCopyRoute = 1`: the Vulkan route as before, for the A/B at the same spot.
Keep both logs (`tools/save-runs.ps1`).

## Windows 11 GPU-role fix: works in game (2026-11-09)

On Windows 11 the game crashed at start because the Windows GPU preference (3090 preferred) makes
DXGI list the monitor under the 3090, and the plugin inverted the roles. Fixed by reading the display
configuration (`QueryDisplayConfig`) instead; details in the first section of
[SESSION-NOTES.md](SESSION-NOTES.md). Build: `D:\fgb\MGPU-Scaling.zip` (2026-11-09 00:19).

The user tested both ways and both work: game started on the 3090 (3090 preferred), and game started
on the 9060 (moved to the 3090). Only the last run's log was kept (00:23-00:24, the 9060 start):
`the game picked "AMD Radeon RX 9060 XT", which drives the display` → `rendering on "NVIDIA GeForce
RTX 3090" instead of the game's pick` → `SELECTED "AMD Radeon RX 9060 XT"`. First Win11 numbers, with
direct GPU copy, 3 frames in flight, FSR 4.1 Quality, AutoHDR (HDR10):
- **FSR 4 ML frame generation is now in use:** swap chain 4.0.0 (driver pacing capable) + frame
  generation 4.0.2, both offered for the first time (Win10 offered only 3.1.6). Image quality and
  pacing vs 3.1.6 (`iFSRFrameGenProvider = 1`) not compared yet.
- FSR 4.1.2 upscaler 2560x1440 → 3840x2160, avg 4.38 ms; UI composite 0.41 ms.
- 63.7 / 66.3 game fps → 127.5 / 132.6 presented, 50% generated (cap 71).
- Direct copy: every frame, check values never late; copy on the 3090 7.75 ms. Its Vulkan copy into
  the landing heaps is **1.5-1.6 ms avg** vs 0.48-0.57 ms on Win10: worth a look.
- Exit clean: `the game is terminating itself; closed the render GPU's views ..., then freed the blocks`.

The 3090-preferred start was not saved; next time keep its log with `tools/save-runs.ps1` to have the
`which drives no display; it renders there` line and the DXGI-overruled notes on record.

## Earlier (written 2026-11-08 ~01:50)

Branch `ui-tiles` (from main; local, not pushed) became this tree when the repository moved to
`mgpu-scaling` on 2026-11-08. Read [plans/UI-TILES.md](plans/UI-TILES.md) part 2
and the TODO at the top of [SESSION-NOTES.md](SESSION-NOTES.md).

## State

- `main` and `test/mv-freeze-hud-bars` are merged (incl. single-GPU AutoHDR) and pushed (bcb1b92).
- `ui-tiles` has UI tiles part 2 **step 1, measurement only** (831717a): `UITiles.h/.cpp`,
  `UITilesCS.hlsl`, called at the top of `DX12SwapChain::Present`. On frames upscaled with FSR 4.1
  on the 9060, it compares the finished frame with `Upscaling::sceneBlitTarget` (the stretch the UI
  is drawn over) and logs `[UI-TILES]` every 10 s: 32x32 / 16x16 tiles with UI (avg, p50, p95,
  max), frames without UI, MB per frame that tiles-only would send vs the whole frame, pass time on
  the 3090. Build: `D:\fgh\MGPU-Scaling.zip` (0 warnings, shader checked with fxc). The user has it
  installed (game DLL dated 01:43).

## First in-game run (01:45-01:47): nothing measured

- The build loads and runs fine: 58.8-63.6 game fps, direct copy on, no errors.
- **No `[UI-TILES]` line at all**, because the user's `Data\MCM\Settings\MGPUScaling.ini` has
  `iUpscaleMethodPreference =2` (FSR 3 on the 3090, log: "not upscaling here"). The measurement
  only runs with `= 3` (FSR 4.1 on the display GPU); no frame is `frameUpscaled` otherwise.
  Not a bug in the code, but there is also no log line saying the measurement is idle. Consider
  adding a one-time INFO when second-GPU mode runs without upscale lanes.

## Second run (01:51-01:52, `iUpscaleMethodPreference = 3`): measurement works, the HUD is tiny

Only ~20 s of play after loading, two full 10 s windows; `tm` was not tried. Raw lines:

```
01:52:03 [UI-TILES] 387 upscaled frames | 32x32 tiles with UI: avg 74 p50 66 p95 78 max 8160 of 8160 | 16x16: avg 260 p95 254
         | UI pixels avg 49040 (65% of the tiles' area) | frames without UI 0 | would send avg 0.30 MB, max 31.89, whole frame 31.64 MB
         | pass on render GPU avg 0.131 ms max 0.776 ms
01:52:13 [UI-TILES] 492 upscaled frames | 32x32: avg 589 p50 68 p95 3772 max 3809 of 8160 (46.7% max) | 16x16: avg 2182 p95 14238
         | UI pixels avg 493740 (82%) | frames without UI 0 | would send avg 2.32 MB, max 14.89 | pass avg 0.127 ms max 0.140 ms
```

- Normal HUD: **~66-68 tiles of 8160 (0.8%) = ~0.3 MB instead of 31.6 MB per frame.** Big win if exact.
- Some frames had ~3800 tiles (47%): a large UI element for part of the second window (ask the
  user what was on screen; dialogue, a message box or the Pip-Boy fade would fit). One frame had
  all 8160 (first window: fade-in after loading, or a full-screen change). The plan's 15% budget
  + fallback to full frames covers these.
- Frames without UI: 0 everywhere; the HUD is never empty (crosshair, compass). **Exactness is
  still unproven**: run `tm` and check the count drops to ~0.
- 16x16 tiles barely help (0.32 vs 0.30 MB at the HUD; the HUD's tiles are 65-82% filled):
  stay with 32x32.
- Pass cost on the 3090: 0.13 ms avg. Fine.
- **The user saw lower fps with `= 3`**: 38.8 and 49.2 game fps in these two windows vs 58.8-63.6
  with `= 2` in the 01:46 run. Both windows are right after loading (the first had 344 native frames
  before upscaling started), so not a fair comparison yet; FSR 4.1 on the 9060 avg 4.5 ms, UI
  composite 0.4 ms, copy on 3090 7.7-7.9 ms. Earlier FSR 4.1 runs (00:02) reached 62.7-70.9. Needs a
  settled 60 s A/B at one spot, `= 2` vs `= 3`, before blaming the measurement pass (0.13 ms
  cannot explain 10+ fps).

## Third run (01:56-01:57, same settings, "for fun"): fps fine again

The user changed nothing, and fps was good: 55.8 -> 67.4 -> 70.9 -> 69.3 game fps (cap 71), copy
on the 3090 7.6 ms. So the low fps in the second run was not the setting (or not only).
**Possibly the mod sometimes starts up in a bad state; investigate later** (diff the 01:51 log
against this one: lane setup, swap-chain format, which GPU/queue things landed on, first
FSR4/bridge lines). The user's logs are overwritten every start; use `tools/save-runs.ps1`.

UI tiles in this run: a constant **5234 tiles (64%)** for whole windows, dropping in the last
window after a settings reload at 01:57:07 (MCM closed?). Probably a menu was open over the
game the whole time. Ask the user; and check that a static menu really differs from the stretch
everywhere it says (a full-screen dim behind menus would do it, and would correctly need the
fallback to full frames).

## Do next

1. Have the user set `iUpscaleMethodPreference = 3`, then run again: ~1-2 min normal play (walking,
   combat, dialogue, subtitles), then `tm` (HUD hidden) and stand still ~20 s.
2. Read the `[UI-TILES]` lines (first one at startup: "measuring which tiles ..."). Look for:
   - with `tm`: tiles ~0 and "frames without UI" ~all. If not ~0, something other than the UI
     writes the frame buffer after PostDisplay (ReShade effects, Community Shaders); then the
     compare method saves nothing and the user's alternative (redirect UI draws into their own
     transparent layer via the game's UI renderer) becomes the route. See the trade-offs below.
   - normal play: p95 / max tiles vs the 8160 total (3840x2160) and the 15% budget in the plan;
     32x32 vs 16x16 MB; pass time (should be well under 0.2 ms).
3. If exact and small: step 2 of the plan (bridge `SetLaneActive`, no behaviour change), then step 3.

## The two ways to get the UI (discussed with the user 2026-11-08)

- **Compare (the plan, built now):** exact copy of the finished frame's pixels; no extra game
  hooks; works with every blend mode and mod UI. Depends on nothing else touching the frame after
  PostDisplay.
- **UI into its own layer (user's idea, F4SE):** redirect the UI draws after PostDisplay into a
  cleared transparent target, send its non-empty tiles. Normal and additive blending give a
  correct premultiplied layer; multiply/subtract blends, UI shaders that read the scene behind
  them (menu blur), Pip-Boy / 3D menus do not. Needs hooks on the game's UI renderer (more
  fragile). Bonus: a real UI layer with alpha could also stop HUD smear in generated frames.
- Agreed order: measure first (step 1); its numbers matter for either route.

## Parked

- Why a deleted `Data\MCM\Settings\FrameGeneration.ini` lowered fps (RAM was already fixed; restoring
  the file fixed it). `MGPUScaling.dll` only reads it in `mgpu::MigrateSettings`. Suspects: an old
  FG plugin / the leftover `Data\F4SE\Plugins\FrameGeneration` folder, or MCM. Details in
  SESSION-NOTES TODO item 2.
