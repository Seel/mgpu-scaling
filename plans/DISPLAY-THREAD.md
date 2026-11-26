# Plan: run the display GPU's side of each frame on its own thread

Status: planned 2026-11-07. **Moved ahead of UI tiles on 2026-11-09**: the limit is the
game thread, and this is the step that gives it time back; it is Phase 2 of [CPU-BOUND.md](CPU-BOUND.md),
after the game-thread accounting (Phase 1). (Originally: do both parts of [UI-TILES.md](UI-TILES.md)
first and measure again.)
**Built and working 2026-11-09**: see "As built" and "Result" at the end. No setting: it is on in
second-GPU mode with FSR3 frame generation (`bDisplayThread` existed for one test round and was removed
after it, at the user's call). It differs from the design below in three places: early work is queued
too, side B reads per-slot records instead of taking a lock, and the back-pressure sits at the hand-over.

## Why

The game's render thread calls our `DX12SwapChain::Present`, which today does everything for the
frame, both GPUs, in one go, and ends in FFX's `Present`. FFX's Present for frame N first waits
(`FrameInterpolationSwapchainDX12.cpp:2188`, `compositionFenceCPU`) until FFX's presenter thread
has composited frame N-1's real frame, which it does only after pacing out N-1's generated frame.
While the render thread sits there, the game cannot simulate or record frame N+1, so the 3090 runs
dry:

```
2026-11-07, CS on, 2 frames in flight:  62.9 game fps, FFX Present block 6.9 ms, 3090 idle ~3.2 ms/frame
                    3 frames in flight: 66.6-68.5 fps, FFX Present block 3.6-5.6 ms, 3090 idle 2.2-2.6 ms
3090 from a frame's first command to its end: 12.0-12.8 ms (71 fps needs 14.1)
```

Measured with the game-thread accounting (2026-11-09, [CPU-BOUND.md](CPU-BOUND.md) phase 1 results):
FFX's Present takes 3.24 ms of a 15.1 ms game-thread frame with frame generation on (0.26 ms off),
and the thread is busy for 3.16 ms of it: FFX spins on the fence by default
(`allowWaitForSingleObjectOnFence = false`). That is the gap between 66 fps and the 71 cap.

`bExtraFrameInFlight` removed the back-buffer wait at the end of FFX's Present; the wait at its
start stays, whatever the buffer count. A thread of our own that calls FFX's Present lets the game
thread hand the frame over and return at once; the game then waits only if it gets more than the
slots allow ahead of the display GPU.

## What changed since this was written (reviewed 2026-11-09)

- **FFX's Present spins, it does not sleep** (game-thread accounting, CPU-BOUND.md phase 1: busy 3.16
  of 3.24 ms). FFX's frame-pacing tuning defaults to `allowWaitForSingleObjectOnFence = false`. On the
  display thread that spin keeps one core busy ~3 ms per frame: acceptable on 14 cores; setting the
  flag through `FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING` is the option if it competes.
- **Game-thread accounting exists now** (`GameThreadTime.h/.cpp`, one thread only). `FrameBoundary`
  and the `kPresent` scope stay on the game thread; the `kFfxPresent` scope and the display list's
  recording move with the work, where they would be counted as "calls off the game thread". Needed:
  a `waiting for the display thread` share on the game thread (the back-pressure wait below), and a
  second instance (or a display-thread variant) that logs the display thread's own frame: time per
  packet, FFX Present and its busy part, queue depth.
- **Direct GPU copy has two routes.** The D3D12 route (Windows 11, default) adds nothing on the B
  side beyond the normal unpack. The Vulkan route (Windows 10) still queues `QueueDirectCopy` (a
  Vulkan submission plus fence Signal/Wait) on B's copy queue inside `SubmitUnpackLanes`: it belongs
  to the B side and goes under the same lock.
- **Present starts with game-thread-only work**: `gtt::FrameBoundary`, the UI-tiles measurement pass
  and `renderGpuTimer` (all D3D11). They stay on the game thread (step 0 below).
- **Single-GPU mode spins 8.7 ms per frame** in FFX's Present (run 3). The same split would help it
  more, but its display side (`RecordLocalConversion`, FFX on the game's GPU) shares the GPU and the
  D3D12 device with the game's interop: second-GPU mode first, single GPU as a later step.

## Today's per-frame work in `DX12SwapChain::Present` (game thread)

0. `gtt::FrameBoundary` and the `kPresent` scope; the UI-tiles measurement pass; `renderGpuTimer`
   (collect, frame end). All D3D11 or game-thread bookkeeping.
1. D3D11: copy the finished frame into the slot's shared texture; `Signal(d3d11Fence)`.
2. Bridge A side: `Transfer` (render GPU copy queue).
3. Bridge B side: `Unpack` (display GPU copy queue) or the serialised path.
4. Display GPU direct list: reset, `MarkDisplayList`, `SecondaryUpscale::FinishSubmit` and
   `RecordPresent` (composite / conversion), FFX configure + `PrepareV2` dispatch
   (`FidelityFX::Present`), close, `ExecuteCommandLists`, `SignalDisplayListDone`.
5. `swapChain->Present` (FFX) — the blocking call.
6. Stats (`GetLastPresentCount`, the 10 s lines), `frameIndex = GetCurrentBackBufferIndex()`,
   `GateD3D11(next slot)`, `upscaling->Reset()`, frame limiters, `renderGpuTimer.NextFrameStart`.

At frame hooks, also on the game thread: `TransferEarlyLanes` → bridge `TransferGroup` (A) and
`UnpackGroup` (B, `bEarlyUnpack`); PostDisplay → `SecondaryUpscale::BeginFrame` (FSR 4.1 dispatch
on the display GPU's direct queue, after `WaitForLaneReads` and a CPU `WaitDisplayListDone`).

## Design

### Split

- **Game thread** keeps 0, 1, 2, the hooks, and 6 minus the FFX/stats parts. At the end of Present it
  fills a `FramePacket` and pushes it to a bounded queue, then does `GateD3D11`, `Reset`, the
  limiters, and returns.
- **Display thread** (new, created with the FFX swap chain): pops packets in order and does 3, 4, 5
  and the display-side stats for that packet.

`FramePacket` holds everything the display side reads from live game state today, captured on the
game thread at Present:
- slot (frame index), frame number, `SyncInterval`, `Flags`;
- `frameUpscaled[slot]` and `externalFrame` (render size, jitter, sharpness) — today reset right
  after use;
- the frame-generation decision (`frameGenerationMode`, `main->gameActive`, menu mode, the UI
  movement check) and `halfResMode`;
- what `FidelityFX::Present` reads: `screenWidth/Height`, `offsetX/offsetY` (jitter),
  `dynamicWidthRatio/HeightRatio`, camera near/far (the two `REL::ID` floats), `cameraState.posAdjust`,
  `camViewData.viewUp/viewRight/viewDir`, `FidelityFX::VerticalFov()`, frame time delta;
- `upscaling->ReloadSettingsIfNeeded()` stays on the game thread; the packet carries the values.

`FidelityFX::Present` takes the packet instead of reading globals; its function statics
(`frameID`, `lastFrameTime`, `wasGenerating`, report timers) become display-thread state.

### Slot index without asking FFX

The game thread needs the next frame's slot before the display thread has presented the current
one. FFX sets `replacementSwapBufferIndex = presentCount % gameBufferCount`, so the slot is the
frame counter modulo `frameSlots`. The game thread keeps its own `gameFrameIndex`
(used by the hooks instead of `frameIndex`); the display thread checks
`swapChain->GetCurrentBackBufferIndex() == packet.slot` before recording and logs a CRITICAL once
if they ever differ.

### Back-pressure

Queue capacity `frameSlots - 1` packets (1 with 2 slots, 2 with 3): a slot is reused only after
its previous frame left the display thread. The game thread blocks on a condition variable when
the queue is full and times the wait (new stat: `game thread waited for the display thread avg/max
ms`); this replaces `render thread blocked: FFX Present`. The GPU-side guards stay as they are
(`GateD3D11`, the bridge's consumed fences).

### Shared state and locking

- **Bridge B side** (`Unpack`, `UnpackGroup`, `WaitForLaneReads`, `RecordUnpack*`,
  `SignalConsumed`, `SignalDisplayListDone`, `WaitDisplayListDone`/`DisplayListDone`,
  `MarkDisplayList`, the display-side timers and stats, and on the Vulkan route `QueueDirectCopy` /
  `PeerCopy::SubmitCopy`): called from both threads (hooks: game; Present: display). One `std::mutex`
  around the B-side entry points. Never hold it across FFX Present or a CPU wait that the other thread
  could need to finish.
- **Direct copy's frame lock** (`LockFrame`, a recursive timed mutex held for the whole Present and in
  `TransferEarlyLanes` today, and taken by `ReleaseDirectCopyForExit` (now `OnProcessExit`) at process exit): the exit path
  must wait for both threads' bridge work.
  Either both threads take it around their bridge calls, or the exit path stops the display thread
  first (it already waits up to 2 s for the GPUs).
- **Game-thread accounting** (`GameThreadTime`): single-threaded by design (no locks; it times the
  first thread that calls `FrameBoundary`). The display thread gets its own instance, never the game
  thread's.
- **Bridge A side** (`Transfer`, `TransferGroup`, `GateD3D11`, the A-side stats): game thread only.
- **`SecondaryUpscale`**: `BeginFrame`/`TrySubmit` (game thread, PostDisplay) and
  `FinishSubmit`/`RecordPresent`/`EndFrame`/`LogStats` (display thread) share `list`,
  `allocators`, `pending`/`submitted`/`params`, timestamps. One mutex, or per-slot command lists so
  the two threads never touch the same slot.
- **D3D11 immediate context**: game thread only. The display thread must never touch it (it is
  not thread-safe); everything D3D11 in Present stays on the game thread.
- **FFX**: the frame-generation context and the swap chain only from the display thread; the FSR
  4.1 upscale context only from wherever `TrySubmit` runs (under the `SecondaryUpscale` lock).
  The game's own calls on our `DXGISwapChainProxy` (`GetDesc`, `GetBuffer`, ...) stay on the game
  thread; FFX/DXGI getters are safe to call concurrently with Present.
- Errors: no exception may leave the display thread (`DX::ThrowIfFailed` sites there catch, log
  CRITICAL and mark the transport down); the game thread then skips pushing packets.
- Shutdown: stop flag + notify + join with a timeout before the FFX contexts are destroyed; the
  game thread must not wait forever on a full queue during exit (timeout and drop).

### What stays the same

FFX's own presenter thread, pacing and ReShade (which runs there); the frame limiters and
HighFPSPhysicsFix on the game thread; `bExtraFrameInFlight` (works with both; with 2 slots the
queue holds one frame, i.e. the game may run one frame ahead of the display thread).

## Steps

1. Introduce `FramePacket` and make `FidelityFX::Present`, `SecondaryUpscale::RecordPresent`
   and the display half of `DX12SwapChain::Present` read from it, still called inline on the game
   thread (no threads yet). Behaviour must be identical: one test run, compare the 10 s lines.
2. `gameFrameIndex` for the game thread; check against FFX's index each frame (still inline).
3. Locks for the bridge B side and `SecondaryUpscale` (still inline: they must be uncontended).
4. The display thread, the bounded queue, back-pressure, shutdown, error path; behind
   `bDisplayThread`.
5. Stats: the game-thread line gets a `waiting for the display thread` share (the back-pressure
   wait, a `gtt` wait category); a display-thread line (time per packet, FFX Present and its busy
   part, queue depth); keep the existing lines.
6. Tests below; PresentMon A/B `bDisplayThread` 0/1 (with and without `bExtraFrameInFlight`,
   with the UI tiles if they shipped).

## Tests and acceptance

- On the game-thread line (same spot as CPU-BOUND.md's runs 1-2, FG on): no FFX Present on the game
  thread, `waiting for the display thread` near 0 below the cap, frame ~11.9 ms or the 71 cap
  (was 15.1 ms, 66.2 fps).
- `render GPU: idle between frames` close to 0 below the cap, base fps up to the cap with CS on.
- Frame pacing: PresentMon on-screen frame-time sd and p99 not worse than now; generated still 50%.
- Input latency: feels no worse than `bExtraFrameInFlight = 1` (the queue adds at most one frame).
- Robustness: menus, loading screens, Pip-Boy, alt-tab, quitting to desktop and to the main menu,
  loading another save — no hangs, no CRITICAL lines; `bDisplayThread = 0` exactly as before.
- No D3D11 call from the display thread (add a debug assert on the thread id in the D3D11 paths).

## Risks / open questions

- Ordering across the two threads on the display GPU's queues: early unpacks of frame N+1 (game
  thread) can now be submitted before frame N's direct list (display thread). They use another
  slot and wait on their own fences, so this should be fine, but verify the bridge's fence values
  stay monotonic per queue under the lock.
- `WaitDisplayListDone` in `SecondaryUpscale::TrySubmit` is a CPU wait on the game thread for the
  slot's previous direct list (submitted by the display thread): with the queue bounded by the
  slot count this should return immediately; log if it ever waits.
- FFX may expect Present to be called from the thread that created the swap chain; if anything
  misbehaves, create the FFX swap chain context from the display thread too.
- More latency than now when the game runs ahead; acceptable only if fps and pacing improve.
- The display thread spins in FFX's Present (~3 ms per frame, a busy core). If that ever costs the
  game thread clock speed (turbo bins on the 7940X drop with active cores), try
  `allowWaitForSingleObjectOnFence = true` on the display thread and compare.

## As built (2026-11-09)

Files: `DisplayThread.h/.cpp` (new), `DX12SwapChain` (`Present` = the game half, `PresentDisplaySide` = the
display half, `RunDisplayWork`, `StartUpscale`, `StartDisplayThreadIfWanted`), `CrossAdapterBridge`,
`SecondaryUpscale`, `FidelityFX`, `GameThreadTime`, `Upscaling` (setting, PostDisplay), MCM.

**One FIFO, three kinds of work.** The game thread queues, in the order they happen in its frame:
`kEarlyUnpack` (a hook's `TransferGroup` was submitted: B's copy queue reads those lanes),
`kUpscale` (PostDisplay of an upscaled frame: `SecondaryUpscale::Submit`, FSR 4.1 on B's direct queue)
and `kFrame` (Present: a `FramePacket`). The display thread runs them in that order. So every
submission to the display GPU's queues comes from one thread in frame order, exactly the order the
single thread used, and nothing B-side has to be locked against the game thread. Without the
early items, FSR 4.1 and the early reads would start only at Present; with them they start as soon as
the display thread is free, which with frame generation is right after FFX's Present of the previous
frame, the same moment as before.

**Side B reads per-slot records, not A's "current frame".** The plan's step 3 (a mutex around B's
entry points) does not fix the real problem: B's code read A's live state (`transferValue`,
`laneFrame`, `laneValue`, `frameDirect`, `nextLaneValue`, `currentSlot`), which A moves on to the next
frame while B is still a frame behind. A now records per slot what it sent (`slotTransfer`,
`slotLaneFrame`, `slotLaneValue`, `slotDirect`, `slotLastLaneValue`) and B's functions take the slot
(and the frame number, as a check): `Unpack(slot, frame, ...)`, `UnpackGroup(slot, frame, timing)`,
`WaitForLaneReads(queue, slot, ...)`, `WaitTransfer(queue, slot)`, `SignalConsumed(queue, slot)`,
`SignalDisplayListDone(queue, slot)`. B's own state (`unpackStarted`, `laneUnpackFrame`, `readValue`,
`slotDisplayDone`, ...) is touched by one thread at a time. Flags both threads read are atomics
(`active`, `directCopy`, `directCopyTripped`, `SecondaryUpscale::failed`); the stats both add to are
under `statsMutex`; `WaitCpu` has one event per thread. Side effect, also without the thread:
`WaitForLaneReads` no longer accepts the previous frame's reads when the current frame's lanes were
not sent early (`bEarlyTransfer = 0` could have upscaled stale mirrors).

**Back-pressure at the hand-over.** `PushFrame` waits while `frameSlots - 1` frames are pushed and not
finished. Then, when the game thread starts frame h+1 (its hooks write slot (h+1) mod slots), the
frame that used that slot last, h+1-slots, has left the display thread: every per-slot record, mirror,
allocator and timestamp of that slot is the game thread's again. That is also why A's
`CollectTimings` may still read B's timestamps of the slot. 2 slots: the game runs one frame ahead of
the display thread; 3 (`bExtraFrameInFlight`): two.

**Slot index.** The game thread counts slots itself (`frameIndex = (frameIndex + 1) % frameSlots`);
FFX's swap chain does the same (`FrameInterpolationSwapchainDX12.cpp:2232`, `replacementSwapBufferIndex =
presentCount % gameBufferCount`). `PresentDisplaySide` checks `GetCurrentBackBufferIndex() == slot`
every frame and always writes the back buffer FFX hands out; on a mismatch: CRITICAL once and back to
the game thread.

**FFX.** Configure, prepare dispatch and `Present` for a frame stay together on the display thread:
FFX applies the configured frame-generation settings at the start of its `Present`
(`setFrameGenerationConfig(nextFrameGenerationConfig)`), so a configure for frame N+1 must never come
before the Present of frame N. Everything `FidelityFX::Present` read live (camera, jitter, dynamic
resolution, near/far, FOV, `bSendHudlessFrame`, the moment of the frame) is captured on the game thread
(`FidelityFX::CaptureGameState`, `FrameInputs`); the frame time is measured between the game's
Presents, FSR 4.1's between the frames' PostDisplay.

**Other details.**
- Starts at the first Present after `CreateFrameGenerationResources` (lanes, FSR 4.1 bindings), once,
  in second-GPU mode. A WARN if second-GPU mode cannot use it (transport down, not FSR3 frame generation).
- With the thread on, the game thread `Flush`es D3D11 after the Present signal (it no longer sits in
  FFX's Present while the driver submits).
- `frameMutex` (exit safety): the game thread holds it only around side A; the display thread around
  side B, released before FFX's Present. With `bDirectGPUCopy`, the exit hook stops the display thread
  (up to 1 s) before releasing the VRAM blocks.
- An exception on the display thread is logged (CRITICAL) and the game thread presents by itself
  from its next frame (it lets the display thread finish what it has first).
- The display thread ignores the game-thread timing (`gtt::IgnoreThisThread`); the game-thread line
  gets `waiting for the display thread`, the display thread its own line (README, "What to look for").
- Independent review (2026-11-09, after the first in-game run): no race, deadlock or queue-order problem
  in normal play. Fixed from it (build 17:31):
  - The game thread never presents while the display thread is still alive. `Stop` reports whether
    the thread ended. The fallback waits until it has. At process exit, a frame the stopping thread
    refuses is dropped rather than presented alongside it.
  - `DXGI_PRESENT_TEST` returns S_OK at once. FFX does not count test presents, so handling one as a
    frame would put the slot count out of step with FFX.
  - The display side waits for the slot's previous direct list before resetting its allocator. This
    matters if the slot and FFX's buffer ever differ.
  - `frameMutex` now covers only the bridge calls that touch the direct copy's VRAM blocks: the game
    thread's `Transfer` and the display thread's `Unpack`/`UnpackGroup` (not the FSR 4.1 submission).
    Before, it covered each thread's whole share of the frame.
  - The process-exit hooks are installed whenever the display thread runs, so it is stopped cleanly
    at exit, not only with `bDirectGPUCopy`.

  Checked and not a problem: the getters the game calls on the proxy (`GetDesc`,
  `GetFrameStatistics`, `GetLastPresentCount`, ...) do not take FFX's lock, which its Present holds
  while it spins.
- Not done: the debug assert against D3D11 calls from the display thread (by construction the second-
  GPU path of `PresentDisplaySide` has none); single-GPU mode; DLSS-G / XeSS (inline only).

## Result (2026-11-09 17:20-17:21, `D:\fgb\runs\20261109-172021-direct1-hdr`)

Same spot as CPU-BOUND.md runs 1-2 (FSR 4.1 Quality, D3D12 direct copy, 3 frames in flight, AutoHDR,
CS on, power plan Balanced), display thread on:

| per frame (ms) | FFX Present on the game thread (01:17, run 1) | display thread (17:21:11) |
|---|---|---|
| game fps (presented) | 66.2 (132.4) | **71.0, the cap (142.0)**, generated 50% |
| game thread frame | 15.11 | 14.09 (max 14.5) |
| game thread busy | 13.00 | 9.15 |
| MGPU Scaling work on the game thread | 1.03 | 0.72 (PostDisplay 0.29 -> 0.14: FSR 4.1 and early reads moved) |
| FFX Present on the game thread | 3.24 (busy 3.16) | 0.00; waiting for the display thread 0.00 |
| the rest (game, plugins, driver) | 10.83: busy 8.81, waiting 2.02 | 13.36: busy 8.43, waiting 4.93 (slack at the cap) |
| display thread | - | 1.94 ms of work per frame (FFX Present 1.63, busy 1.61), idle 12.1 |
| game's Present -> FFX's Present | - | avg 0.12 ms, max 0.4 |
| render GPU idle between frames | 2.92 | 2.04 (at the cap) |

The game reaches the cap at the spot where it ran 66 fps, with ~4.9 ms of slack per frame on the game
thread. FFX's Present itself got shorter (1.6 vs 3.2 ms): the display thread calls it right when the
previous composition is done. The display thread never fell behind (`frames waiting` 0, the game
thread never waited). Exit clean (`display thread 16780 ended`, then the direct copy's exit lines).

Not tested yet: menus/Pip-Boy/loading another save/alt-tab beyond this one session, 2 frames in flight,
pacing with PresentMon.

**Moved:** the slow-session investigation continues in [SLOW-SESSIONS.md](SLOW-SESSIONS.md) (the
updates below are its history).

**Update 18:15: load screens, and the game's helper work collapsed onto one core.** The user: it flips at
load screens (fine -> load another location -> half fps -> load again -> fine), and their load screens
render nothing (HighFPSPhysicsFix `DisableBlackLoadingScreens`, `DisableAnimationOnLoadingScreens`,
`LoadingScreenFPS=999`, `OneThreadWhileLoading=true`). Run `D:\fgb\runs\20261109-181146-direct1-hdr`, phases
line (build 18:09), per frame:

| ms | good (18:12:30, 18:13:26) | slow (18:12:53-18:13:16) |
|---|---|---|
| our Present returns -> first world-pass hook | 5.4-7.7 (busy 4.4-5.1) | 22.5-28.4 (busy 11.7-14.9) |
| -> end of imagespace | 0.9-2.1 | 0.7-1.9 |
| -> next Present (UI, HighFPSPhysicsFix's limiter) | 4.5-7.5 (busy 0.7-0.8) | 0.3-0.5 |

The slow state is the game's own update: ~10 ms more busy and ~13 ms of waiting before the world pass;
the limiter just has nothing left to wait for. Per-core load: in good windows the game's helper work is
spread (several cores 15-40%), in slow windows it sits on one core (CPU 7 at 69-80%, the rest 5-22%)
and the game thread bounces between cores (~250 moves per 10 s instead of ~100). That looks like the
game's worker threads squeezed onto one core after a load, which is what `OneThreadWhileLoading` does
on purpose during loading; if HighFPSPhysicsFix sometimes fails to undo it (fast, render-less loads),
the session stays that way until the next load. Not proven: build 18:17 logs a `threads:` line (the
busiest threads with CPU share, allowed cores, priority, name), and the user's quick test is
`OneThreadWhileLoading=false` in HighFPSPhysicsFix.ini.

**Update 18:05: the slow state flips at menu transitions, and the "heavy location" was probably the same
thing.** Two runs at the old spot, both with the display thread (`D:\fgb\runs\20261109-175358-direct1-hdr`,
`...-175930-...`). The first ran at the 71 cap for two minutes, then went slow right after the pause
menu closed (17:55:50), recovered after another close (17:56:26) and went slow again (17:56:51/17:57:00),
staying at a rock-steady 35.3-35.8 fps (half the cap) with the game thread 28.1 ms/frame: busy 15, idle
13. Every run's first menu close is the save loading, which is where the slow-from-the-start runs went
bad. The 17:45 run had a pause-menu close at 17:45:53 right before its 48-64 fps. In the slow state the
`system:` line rules out the suspects: speed test 4.69-4.71 GHz, Sleep(1) 1-1.5 ms, window in front,
VRAM far below budget. The display thread is idle 27 ms per frame and the game thread never waits for it.
The upscaler's settings reload on the pause menu's close changes nothing (no `[RES]` line). Next
(build 18:09): a `game thread phases:` line that splits the frame at the hooks (Present returns, first
world-pass hook, end of imagespace, next Present) with busy time per phase, to see where the 13 ms
wait sits: the game's update, the driver/3090, or before Present (HighFPSPhysicsFix's limiter, "pre"
mode, 71 fps).

**Open: frame pacing where the 3090 is the limit** (17:45, `D:\fgb\runs\20261109-174504-direct1-hdr`, a
heavier location; the user: "frame pacing seemed bad, though fps wasn't particularly low"). 58-64 game
fps / 116-128 presented, 50% generated; the 3090 busy ~15 ms per frame with ~1.6 ms idle (GPU-bound);
game thread ~16 ms/frame but only ~7 ms busy (waits ~9 ms on the GPU outside our code), frames up to
28-36 ms in every window. The display thread kept up: idle ~13 ms/frame, game's Present -> FFX's
0.1-0.8 ms avg, frames waiting ~0, the game thread waited for it on 8-14 of ~620 frames (max 18 ms).
No before/after at that spot. Mechanism to check: without FFX's Present blocking it, the game thread's
frame starts are no longer held to the display's rhythm. A/B (build 17:51): a hidden ini switch
`bDisplayThread = 0` (not in MCM) and `tools/presentmon-capture.ps1` (records which way it ran);
60 s each way at that spot, compare on-screen frame times and jitter. If the old path paces better:
limit the run-ahead to one frame (the game waits at Present for the previous frame's FFX Present)
and measure again.

**Update 17:33: not the inline path.** A start with the display thread on was slow the same way (~20 fps,
game thread 50.8 ms/frame: the rest busy 23.3 + waiting 26.7, MGPU Scaling 0.79 ms; FSR 4.1 on the 9060
5.4 instead of 4.2 ms, both GPUs fed slowly); the next start without any change was fine again. So it is
the intermittent slow start; `SystemCheck` (build 17:42) opts the game out of Windows power throttling
and logs the `system:` line to tell the causes apart (README, "What to look for").

**Open: two slow starts with the thread off** (17:16 and 17:19, same build, `bDisplayThread = 0`): 12-20
game fps in game, the 3090 spreading each frame over 50-80 ms, the game thread's own part ("the rest")
at 30-50 ms busy + 20-45 ms waiting, while MGPU Scaling's Present took 0.2-0.4 ms and FFX's Present
0.3 ms and the display GPU's timeline was normal (list done ~10 ms after Present). The inline path
issues the same D3D11/D3D12 calls in the same order as before, so this looks like the intermittent slow
start seen at 01:51 (SESSION-NOTES) rather than the change; not proven. It matters for single-GPU mode,
DLSS-G/XeSS and the fallback, which still present from the game thread: if a single-GPU run shows it,
compare with the phase 1 build.
