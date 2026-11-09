# FO4 FG-GPU1 — session notes, 2026-11-06

Handoff for a fresh session. Read this first; it assumes no memory of the previous conversation.

> **Repository move (2026-11-08):** these notes were written in `Seel/mgpu-dlss`, where the project
> lived in `fo4-fg-gpu1/`. It is now `Seel/mgpu-scaling`, with the same files at the root. Absolute
> paths below (`D:\fgb`, `D:\fgh`, old `fo4-fg-gpu1\...` references) are kept as written.

## 2026-11-09 (night): frame generation kept on through menus, for the slow-state test

Before tackling the slow state, the user wanted to rule out frame generation switching off and on at
menu closes. `bDisableInMenus = 0` did not keep it on: the game-thread decision also required
`Main::gameActive` (false while paused) and `UI::movementToDirectionalCount == 0`, whatever the setting
said. Now the setting covers all three. In second-GPU mode FSR 4.1 frames are the only ones frame
generation can use, and the upscaler went native in six menus (Examine, Pip-Boy, Loading, Terminal,
Container, Barter); hidden `bNativeInMenus = 0` keeps it upscaling there. Both log their transitions.
Build 19:21. First look: fine except the workbench weapon model (fuzzy, the world bleeds into it; the
upscaler, says the user). Details, likely cause (the composite treats the model as translucent UI) and
the plan in NEXT-SESSION.md, "Open: frame generation through menus". The slow-state test with both at 0
is still to do.

## 2026-11-09 (late evening): OneThreadWhileLoading=false run; plan for the next session

18:21 (`D:\fgb\runs\20261109-182047-direct1-hdr`), `OneThreadWhileLoading=false`: no halving in a short run,
no pinned thread ("on any" everywhere), but 58-65 game fps instead of the cap at the usual spot. The
update phase was 10-13 ms (5.4 when good) with 4-7 ms of waiting. One unnamed above-normal thread
(15380) ran at 46-60%, and FFX's "AMD ML Interpolation Thread" at 92% in the one window with
uninterrupted frame generation; one speed test read 3.08 GHz. The user notes the halving never happened
without MGPU Scaling, so it is an interaction. Next session: `plans/SLOW-SESSIONS.md` (diagnostics
first: thread start modules, load-screen events; then NVIDIA threaded optimization On/Off, HFPF,
spinning threads, our work during uncapped load screens, CPU clocks).

## 2026-11-09 (evening): slow state = the game's update after a load; suspect OneThreadWhileLoading

The user narrowed it down: it flips at load screens (their loads render nothing). The phases line
(build 18:09, run 18:11) puts all of it in the game's own update before the world pass (+10 ms busy,
+13 ms waiting); per-core load shows the game's helper work on one core in slow windows. Suspect:
HighFPSPhysicsFix `OneThreadWhileLoading=true` not always undone after a fast load. Build 18:17 adds a
`threads:` line (busiest threads, their allowed cores), checked outside the game with a pinned and a free
busy thread. Asked the user to try `OneThreadWhileLoading=false`. Table in DISPLAY-THREAD.md ("Update
18:15").

## 2026-11-09 (evening): the slow state flips at menu closes; frame phases logged

Two runs at the old spot (17:53, 17:59), both with the display thread (the user had not switched it off
for the second). The 17:53 run turned slow mid-session at pause-menu closes, back and forth, and settled
at exactly half the 71 cap. So it is not decided at launch, and the `system:` line rules out CPU clock,
timer, focus and VRAM. Details in DISPLAY-THREAD.md ("Update 18:05"). Build 18:09 adds a
`game thread phases:` line every 10 s that splits the frame at the hooks with busy time per phase. It was
checked outside the game with a known workload (3.00 / 6.31 / 5.29 ms against 3 / ~6.3 / ~5.3, busy
2.81 / 1.88 / 0.00 against 3 / 2 / 0). The heavy-location pacing complaint (17:45) followed a pause-menu
close too; the user could not reproduce it there later.

## 2026-11-09 (evening): pacing at a GPU-bound spot, A/B prepared

At a heavier location (17:45) the user found the frame pacing poor at 58-64 game fps. The logs show the
3090 as the limit and the display thread keeping up (details and numbers in DISPLAY-THREAD.md, "Open:
frame pacing"); no before/after there. For a PresentMon A/B the display thread got a hidden ini switch
again, `bDisplayThread` (default 1, not in MCM or the shipped ini; build 17:51), and
`tools/presentmon-capture.ps1` now writes "display thread: on/off/fell back" into each capture's
`.config.txt`. The 17:45 run had no slow start (speed test 4.69-4.71 GHz, Sleep(1) 1-2 ms, window in
front 100%): the `system:` line works in game.

## 2026-11-09 (evening): the intermittent slow start, instrumented

Some starts run at ~20 game fps for the whole session and a restart fixes it: 2026-11-08 01:51, and
2026-11-09 17:16, 17:19 (thread off) and 17:33 (thread on, `D:\fgb\runs\20261109-173337-direct1-hdr`); the
start after 17:33, unchanged, was fine. In a slow start the game thread's own work ("the rest") takes
~23 ms busy + ~27 ms waiting per frame (good: ~8.5 + ~5), MGPU Scaling's share is unchanged (0.79 ms),
setup and ReShade logs are identical, and both GPUs run slower because they are fed slowly. So the game
thread itself runs slowly from launch on. Suspects: Windows power throttling / ignored timer resolution
(EcoQoS), core parking, VRAM pressure. New `SystemCheck.h/.cpp` (build 17:42, `/W4 /WX`, 0 warnings):
opts the process (and the game thread) out of power throttling at load, logs the power plan and priority
class, and every 10 s a `[FG-GPU1] system:` line (game thread's core and moves, a speed test on it,
per-core load, process vs all CPU, Sleep(1) and the system timer, window in front, both GPUs' VRAM vs
budget). Checked outside the game (power plan read, speed test 4.71 GHz, per-core numbers sane). The PC's
power plan is now "Khorvie's PowerPlan" (it was Balanced in the earlier runs). Next slow start: save its
log and compare its `system:` lines with a good start's.

## 2026-11-09 (afternoon): CPU-bound plan, phase 2 (the display thread) done

The display GPU's half of each frame and FFX's Present run on a thread of their own
(`DisplayThread.h/.cpp`), always in second-GPU mode with FSR3 frame generation. The game thread keeps
the D3D11 work and the bridge's render-GPU side, queues the display side's work in frame order (early
unpacks, the FSR 4.1 dispatch, the frame as a `FramePacket`) and only waits when it is `frameSlots - 1`
frames ahead. The bridge's display side reads per-slot records of what the render side sent instead of
its live "current frame" state. Verified in FFX 2.4's source that its swap chain hands out back buffers
in turn (`presentCount % gameBufferCount`) and applies the frame-generation config at the start of its
Present (so configure, prepare and Present stay together on one thread). Details:
`plans/DISPLAY-THREAD.md`, "As built" and "Result".

**In game (17:20-17:21, `D:\fgb\runs\20261109-172021-direct1-hdr`): 71.0 game fps (the cap) / 142
presented at the spot that ran 66 fps**, game thread 14.09 ms/frame, 0.00 ms waiting for the display
thread, FFX Present 1.63 ms on the display thread. It was first built behind `bDisplayThread` (default
off); after this run the user dropped the option ("no reason to keep single thread option"), so it is
unconditional now (build 17:31 with the fixes from an independent review of the exit and error paths, `/W4 /WX`, 0 warnings). The two runs with it off (17:16, 17:19) were
slow (12-20 fps, the 3090 at 50-80 ms per frame, MGPU Scaling's own share normal): probably the
intermittent slow start from 01:51, not proven; single-GPU mode and DLSS-G/XeSS still present from the
game thread, so watch for it there.

## 2026-11-09: CPU-bound plan, phase 1 (game-thread accounting) built

The user asked whether the mod runs on Fallout 4's single busy thread: yes (log thread id = the
game's main thread per `f4se_loader.log`; all per-frame work, including FFX's Present). Plan in
`plans/CPU-BOUND.md`; display thread moved ahead of UI tiles. Phase 0 findings on the PC: power plan
Balanced (custom plans installed but not active), no Turbo Boost Max 3.0 device, HT off (14/14).
Phase 1: `GameThreadTime.h/.cpp` (exclusive scope stack on the game thread, `QueryThreadCycleTime`
for busy vs waiting), scopes in `DX12SwapChain::Present` (+ FFX Present, latency wait, our limiter),
`CrossAdapterBridge::WaitCpu`, frame generation's PostDisplay and world hooks, the upscaler's 14 hooks
(`InGame` wraps their calls into the game); D3D11 creation flags logged. Built `/W4 /WX`, 0 warnings;
checked outside the game with a known workload (shares within 0.2 ms, busy ~5% low). PresentMon
cannot measure this thread here (the game presents to our proxy; FFX's thread presents for real).
Runs 1-3 done the same night (tables in `plans/CPU-BOUND.md`): with the second GPU, frame generation
costs the game thread 3.2 ms/frame spinning in FFX's Present (FFX spins on fences by default), the
gap between 66 fps and the 71 cap; single-GPU FG spins 8.7 ms (52 fps); the game's own CPU time is
8.8-9.7 ms in every run; MGPU Scaling's own work 1.0 ms (second GPU) / 0.5 ms (single). Next: phase 2.

## Windows 11 (2026-11-09): bDirectGPUCopy without Vulkan (D3D12 GPU upload heaps)

Planned since 2026-11-07 (see "bDirectGPUCopy built" below: "D3D12 GPU upload heaps need Win11 24H2,
and the user is on Win10 19045"; PeerCopy.h and the probe README said the same). On Win11 the user
asked to implement it, keeping Vulkan for Windows 10 users.

- `tools/p2p-probe --upload-heap` (new, D3D12 only): both GPUs `GPUUploadHeapSupported = 1`; the
  9060's GPU upload heap mapped, the 3090 opens the mapping; 4 rounds correct on the 9060's copy and
  direct queues and the CPU; 3090 writes 10.2 GB/s (same as the Vulkan block), the 9060 reads 33.2 MB
  in 0.41 ms (copy queue) / 0.25 ms (direct queue); 300 frames with the 9060's read queued before the
  3090 wrote, alternating queues: 0 wrong, check value never late; `--evict`: heap kept its address
  under 19.5 GiB at default and maximum residency priority.
- Mod: `iDirectGPUCopyRoute` (0 auto, 1 Vulkan). `CrossAdapterBridge::Initialize` checks
  `D3D12_OPTIONS16.GPUUploadHeapSupported` on B; `CreateUploadHeapBlock` makes each lane's block a
  `D3D12_HEAP_TYPE_GPU_UPLOAD` heap on B (`SetResidencyPriority` MAXIMUM, placed buffer, persistent
  Map); A opens it as before; the unpack reads `DirectSourceB(lane)` (the block, or the Vulkan landing
  heap) and only the Vulkan route queues `QueueDirectCopy`. Guard and exit hooks unchanged (both
  routes). `ReleaseDirectLanes` releases A's views first, then B's heaps; at exit with the GPUs still
  busy after 2 s it leaks B's heaps to Windows instead of freeing them (D3D12 does not defer that).
  Lane fields ordered so a destructor run also closes A's view before the block.
- Built `/W4 /WX`, 0 warnings. **Works in game** (user, 2026-11-09 00:47-00:49): every frame direct,
  check values never late, 61-71 game fps → 122-139 presented, submit 0.31 ms (0.40 on the Vulkan
  route), clean exit. Numbers in NEXT-SESSION.md; no same-spot A/B vs the Vulkan route yet.