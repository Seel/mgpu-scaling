# FO4 FG-GPU1 — session notes, 2026-11-06

Handoff for a fresh session. Read this first; it assumes no memory of the previous conversation.

> **Repository move (2026-11-08):** these notes were written in `Seel/mgpu-dlss`, where the project
> lived in `fo4-fg-gpu1/`. It is now `Seel/mgpu-scaling`, with the same files at the root. Absolute
> paths below (`D:\fgb`, `D:\fgh`, old `fo4-fg-gpu1\...` references) are kept as written.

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