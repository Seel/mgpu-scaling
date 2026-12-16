# Plan: Out-of-Process P2P Bridge Helper (`mgpu-bridge.exe`)

Status: **parked / preserved research** (2026-12-16). Implement **only** if the in-process crash hardening (Option 2: `UnhandledExceptionFilter` + `NtTerminateProcess` + emergency teardown thread + `UINT64_MAX` fence TDR watch + split Side-A/B `OnProcessExit` with unflushed-fence unblocking) still leaves PC freezes on hard Fallout 4 crashes (e.g. `__fastfail` / `int 29h`, heap corruption, external kills, or crashes that corrupt bridge state).

---

## 1. Problem & Root Cause

With `bDirectGPUCopy = 1`, the render GPU (RTX 3090, `deviceA`) opens the display GPU's (RX 9060 XT, `deviceB`) Resizable BAR VRAM mapping through `ID3D12Device3::OpenExistingHeapFromAddress(mapped)`.

- WDDM treats `mapped` as external user-mode memory (`ExistingSysMem`), **not** as a kernel-refcounted cross-adapter allocation linked to AMD's `blockHeapB`.
- There is no kernel-level teardown order dependency between NVIDIA's `peerHeapA` and AMD's `blockHeapB`.
- If `Fallout4.exe` dies abruptly without draining both copy queues and releasing `peerHeapA` **before** `blockHeapB` (for example on `__fastfail`, stack/heap corruption, or an external `TerminateProcess` from WER / Task Manager), `MmCleanProcessAddressSpace` and `dxgkrnl!DXGPROCESS::Destroy` tear down `deviceB`'s BAR mapping / VRAM allocation while `deviceA` still holds locked pages or in-flight PCIe DMA writes into it. That locks up the 9060 XT (which drives the monitor) or deadlocks `dxgmms2`, producing a hard PC freeze (`Kernel-Power 41`, `BugcheckCode 0`, no dump, no WHEA).

In-process exception/exit hooks (Option 2) catch ordinary SEH crashes (Access Violations, Buffout 4, C++ `std::terminate`, `ExitProcess`/`TerminateProcess`, GPU TDRs), but **no user-mode hook inside `Fallout4.exe` can ever catch**:
- `__fastfail` (`int 29h`: `/GS` stack cookie, CFG, `STATUS_HEAP_CORRUPTION`, unhooked UCRT fast-fail),
- External `NtTerminateProcess` (Task Manager, MO2, Steam, WER),
- Crashes that corrupt the bridge's own heap/mutex state before teardown runs.

To make `bDirectGPUCopy = 1` **100% immune** to every possible Fallout 4 crash, the P2P resources must live in a separate, isolated helper process that outlives `Fallout4.exe`.

---

## 2. Key Windows / WDDM Constraints (Verified)

1. **You cannot put only the 9060 XT allocator in a helper process while keeping `OpenExistingHeapFromAddress` inside `Fallout4.exe`:**
   - `OpenExistingHeapFromAddress` takes a CPU virtual address in the **calling process's** address space.
   - Per the Microsoft DirectX-Specs (*D3D12 GPU Upload Heaps*), `D3D12_HEAP_TYPE_GPU_UPLOAD` is CPU-accessible and explicitly **disallows** `D3D12_HEAP_FLAG_SHARED`, `D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER`, and `D3D12_HEAP_FLAG_ALLOW_DISPLAY`.
   - AMD's Vulkan CPU-visible VRAM cannot be exported either (`tools/p2p-probe` Route 2 returned `VK_ERROR_OUT_OF_DEVICE_MEMORY` on every memory type).
   - **Therefore, `deviceA`'s `peerHeapA` and `deviceB`'s BAR block (`blockHeapB` / Vulkan block) must live in the same process.**

2. **Moving both halves of the P2P bridge into `mgpu-bridge.exe` adds ZERO extra copies on the 9060 XT (no Vulkan needed on Win11):**
   - Every input texture from Fallout 4 (`final frame`, `scene`/`HUDLess`, `depth`, `motion vectors`, `UI tile map`, `UI tile atlas`) and the D3D11/D3D12 fences (`d3d11Fence`, `copyDoneFence11`) are **already** created with `D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE` / `CreateSharedHandle` — native cross-process NT handles.
   - On Windows 11 (`iDirectGPUCopyRoute = 0`), `CrossAdapterBridge` **already** unpacks linear row-major `blockB` (`GPU_UPLOAD`) -> tiled `mirrorB[slot]` (`D3D12_HEAP_TYPE_DEFAULT` Texture2D) on the 9060 XT's copy queue.
   - `D3D12_HEAP_TYPE_DEFAULT` committed `Texture2D` resources **do** support `D3D12_HEAP_FLAG_SHARED` + `CreateSharedHandle` for same-adapter cross-process sharing on the 9060 XT (none of our lanes use `ALLOW_DEPTH_STENCIL` or MSAA; depth is plain `DXGI_FORMAT_R32_FLOAT`), and `mirrorB[slot]` is already kept in `D3D12_RESOURCE_STATE_COMMON` across queue boundaries.
   - Therefore `mgpu-bridge.exe` unpacks straight into shared `mirrorB[slot]` textures that `Fallout4.exe`'s FSR 4.1 / Composite / PostProcess / FFX FG read directly — **0 extra GPU copies, 0 extra VRAM**, and the swap chain + ReShade + FO4Isotope + VRR/MPO + PresentMon stay untouched inside `Fallout4.exe`.
   - On Windows 10 (where GPU upload heaps do not exist), `PeerCopy` (Vulkan) also lives cleanly inside `mgpu-bridge.exe`, completely isolated from ReShade or Fallout 4 overlays.

---

## 3. Process Split & Architecture

```text
+------------------------------------------+        +--------------------------------------------------+
| Fallout4.exe (AAAMGPUScaling.dll)        |        | mgpu-bridge.exe (tiny headless helper process)   |
|                                          |        |                                                  |
| ZERO OpenExistingHeapFromAddress         |        | Owns ALL cross-GPU P2P & fallback heaps:         |
| ZERO 9060 XT BAR mappings                |        |  - deviceA (3090 D3D12): copyQueueA, peerHeapA   |
| ZERO TransferThread, ZERO Vulkan         |        |  - deviceB (9060 D3D12): copyQueueB, blockHeapB  |
|                                          |        |    (D3D12_HEAP_TYPE_GPU_UPLOAD; or PeerCopy Vk)  |
| 1. Game Thread (D3D11 on 3090):          |        |  - Fallback cross-adapter heaps (system RAM)     |
|    - Renders into SHARED_NTHANDLE        |        |  - Opens sourceA[slot], d3d12Fence,              |
|      sourceA[slot]                       |        |    copyDoneFenceA via duplicated NT handles      |
|    - d3d11Context->Signal(d3d11Fence)    |        |  - Creates/opens shared DEFAULT mirrorB[slot],   |
|    - Writes 48 B slot to lock-free SHM   |--SHM-->|    readFenceB, unpackFenceB, displayDoneFenceB   |
|      ring + SetEvent(hBridgeWake)        |        |                                                  |
|    - GateD3D11: checks local             |        | Runs:                                            |
|      copyDoneFence11->GetCompletedValue()|        |  - Side A: Wait(d3d12Fence) -> copy sourceA to   |
|                                          |        |    peerStagingA (9060 BAR) -> Signal(transferA)  |
| 2. DisplayThread (D3D12 on 9060):        |<--SHM--|  - Side B: Wait(displayDoneB) -> Wait(transferB) |
|    - Wait(readFenceB / unpackFenceB)     | +fence |    -> unpack blockB -> shared mirrorB[slot]      |
|    - FSR 4.1, Composite, PostProcess     |        |    -> Signal(readFenceB, unpackFenceB, consumedB)|
|    - FFX FG, SwapChain Present, ReShade  |        |  - CheckDirectCopy guard + UINT64_MAX TDR watch  |
|    - Signal(displayDoneFenceB)           |        |  - Waits on hFallout4Process for clean teardown  |
+------------------------------------------+        +--------------------------------------------------+
```

### Why NOT move the SwapChain / FSR 4.1 / FFX into the helper ("Full Display Host")?
Moving the swap chain out of `Fallout4.exe` breaks in-process ReShade / AutoHDR hooks on the D3D12 swap chain and introduces cross-process `HWND` / Flip Model / MPO / FreeSync / Alt-Tab / PresentMon complications. Keeping the display device & swap chain in `Fallout4.exe` avoids all of those while providing the exact same 100% P2P crash isolation.

---

## 4. Handle & Resource Ownership

### Startup Handshake (once, during `CreateD3D12DevicesSecondaryGPU` / `CreateInterop` / `AddLane`)

1. `AAAMGPUScaling.dll` spawns `mgpu-bridge.exe` (next to `AAAMGPUScaling.dll`, `/SUBSYSTEM:WINDOWS` `wWinMain`, `CREATE_NO_WINDOW`) passing a startup session name / anonymous pipe handles.
   - **Important:** Do **NOT** attach `mgpu-bridge.exe` to a Job Object with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`. `mgpu-bridge.exe` must survive `Fallout4.exe`'s termination by ~10–50 ms to drain and tear down safely.
   - Pass a duplicated `SYNCHRONIZE` handle to `Fallout4.exe` (`hFallout4Process`) into `mgpu-bridge.exe`.
   - Under Mod Organizer 2 (USVFS), resolve the real module path via `GetModuleFileNameW(thisModule, ...)` so `CreateProcessW` finds `mgpu-bridge.exe` reliably even inside a virtualized `Data\F4SE\Plugins\MGPUScaling\` directory.
   - Set `VK_LOADER_LAYERS_DISABLE=~implicit~` and strip overlay env vars when spawning `mgpu-bridge.exe` so third-party overlays/hooks stay out of the bridge process.
2. **Init RPC** (over named/anonymous pipe, setup-only):
   - `Fallout4.exe` sends: render adapter LUID, display adapter LUID, `slotCount`, `directCopy`, `forceVulkan`, plus duplicated NT handles for `d3d11Fence` (created as D3D12/D3D11 shared fence) and `displayDoneFenceB` (created on `Fallout4.exe`'s `deviceB` with `D3D12_FENCE_FLAG_SHARED`).
   - `mgpu-bridge.exe` creates `deviceA`, `deviceB`, `copyQueueA`, `copyQueueB`, `transferFenceA/B`, `consumedFenceA/B`, `copyDoneFenceA` (`SHARED`), `readFenceB` (`SHARED`), `unpackFenceB` (`SHARED`), and `UINT64_MAX` device-removed fences on both devices.
   - `mgpu-bridge.exe` duplicates NT handles for `copyDoneFenceA`, `readFenceB`, and `unpackFenceB` back into `Fallout4.exe`.
   - `Fallout4.exe` opens `copyDoneFenceA` as `copyDoneFence11` on D3D11 (so `GateD3D11`'s `GetCompletedValue()` fast-path stays 100% local, zero IPC) and opens `readFenceB`/`unpackFenceB` on its `deviceB`.
3. **`AddLane` RPC** (once per lane at startup):
   - `Fallout4.exe` creates its `SHARED_NTHANDLE` D3D11 source textures (`slotCount` of them), exports their NT handles, and sends `{ name, timing, variableExtent, createMirror, handlesA[slotCount] }` to `mgpu-bridge.exe`.
   - `mgpu-bridge.exe` opens `sourceA[slot]` on `deviceA`, creates the fallback cross-adapter heap + the direct P2P `blockHeapB` (`GPU_UPLOAD` or Vulkan) + `peerHeapA` (`OpenExistingHeapFromAddress`), and creates `mirrorB[slot]` on `deviceB` with `D3D12_HEAP_TYPE_DEFAULT` + `D3D12_HEAP_FLAG_SHARED`.
   - `mgpu-bridge.exe` exports `mirrorB[slot]` NT handles back to `Fallout4.exe`, which opens them via `deviceB->OpenSharedHandle(...)`.
   - *(Note: when `!SecondaryUpscale::OwnsPresent()` — legacy non-FSR4 SDR without PostProcess — `finalFrameLane` also gets a shared `mirrorB[slot]`, and `Fallout4.exe`'s direct list does a single local VRAM `CopyResource(backBuffer, mirrorB[slot])` ~0.15 ms, since swap-chain back buffers cannot be NT-shared.)*

---

## 5. Per-Frame Hot Path & IPC Design

### Shared-Memory Control Block (`CreateFileMappingW`, 1 page = 4 KiB)

Two lock-free SPSC ring buffers (e.g. 64 entries each, power-of-2 mask, cache-line separated head/tail atomics):

1. **`Game -> Bridge` ring (`BridgeCmd`, 48 bytes/entry):**
   - `kind`: `kTransferGroup`, `kTransferFrame`, `kShutdown`
   - `slot`, `timing`, `extentWidth`, `extentHeight`, `skipLaneMask`
   - `producerValue` (the `d3d11Fence` value just signaled by the game thread)
   - `displayDoneValue` (for `slot` from its previous use, or `DisplayThread` updates an atomic `slotDisplayDone[slot]` array in SHM directly)
   - `presentQpc` (for timeline stats)
2. **`Bridge -> Display` status (atomic arrays in SHM + `hDisplayWake` event):**
   - `slotUnpackedFrame[kSlots]` / `slotLaneReadValue[kSlots][kMaxLanes]` (written with release semantics right after `copyQueueB->Signal(readFenceB/unpackFenceB)`).
   - `directCopyTripped` (atomic bool — read by `DisplayThread` to turn off FG if the guard trips).
   - `bridgeActive` / `gpuLost` (atomic bools).
   - `BridgeStatsSnapshot` (updated once every 10 s with a sequence counter so `Fallout4.exe` logs the same `[FG-GPU1]` lines into `MGPUScaling.log` without the helper touching the log file).

### Per-Frame Overhead

- **Fallout 4 Game Thread:**
  - Same `d3d11Context->Signal(d3d11Fence, ++fenceValue)` as today.
  - Lock-free 48-byte write into SHM ring + conditional `SetEvent(hBridgeWake)` (only if `bridgeSleeping.load() == 1` — ~0.05–1 µs, no mutex, no heap allocation, no D3D12 calls).
  - `GateD3D11`: reads local `copyDoneFence11->GetCompletedValue()` directly (0 IPC).
- **Bridge wake latency (off game thread):** ~5–15 µs (`WaitForMultipleObjects` wake on a separate core), identical to today's `TransferThread` wake.
- **9060 XT GPU work:** Identical `CopyTextureRegion(blockB -> mirrorB[slot])` as today (0 extra copies, 0 extra VRAM).

---

## 6. Crash-Survival & Teardown Sequence in `mgpu-bridge.exe`

`mgpu-bridge.exe`'s main wait uses:
```cpp
HANDLE handles[4] = { hBridgeWake, hFallout4Process, hDeviceARemoved, hDeviceBRemoved };
WaitForMultipleObjects(4, handles, FALSE, INFINITE);
```

### When `Fallout4.exe` crashes or exits (any cause whatsoever):
1. `hFallout4Process` signals immediately (or `kShutdown` arrives on clean exit).
2. `mgpu-bridge.exe` sets `bridgeActive = false`, stops consuming the SHM ring, and refuses any new submissions.
3. **Graceful GPU drain (~200 ms first wait):**
   - Wait up to 200 ms for `transferFenceA >= nextLaneValue` and `readFenceB >= readValue`.
4. **Mid-frame crash deadlock unblocking:**
   - If `transferFenceA < nextLaneValue` and `d3d12Fence->GetCompletedValue() < lastSubmittedProducerValue` (e.g. `Fallout4.exe` died between `PostAlpha` and `Present()`'s `Flush()`):
     - Call `d3d12Fence->Signal(lastSubmittedProducerValue)` from the CPU!
     - Because `sourceA[slot]` (kernel-refcounted), `peerStagingA`, and `blockHeapB` are all still alive and valid inside `mgpu-bridge.exe`, the queued copy executes safely to completion in ~2–5 ms and retires `transferFenceA`.
   - If `copyQueueA` was waiting on `consumedFenceA` or `copyQueueB` was waiting on `displayDoneFenceB` that `Fallout4.exe` died before signaling:
     - CPU-signal `consumedFenceB` / `displayDoneFenceB` to unblock `copyQueueA` / `copyQueueB` so they drain cleanly into the still-refcounted `mirrorB[slot]`.
   - Wait up to 2000 ms for `transferFenceA >= nextLaneValue` and `readFenceB >= readValue`.
5. **Strict safe teardown order (only once Side A is idle and not lost):**
   - **Step A:** If `transferFenceA` reached `nextLaneValue` (or `deviceA` was already reset by TDR so its queues are dead): release `peerStagingA` and `peerHeapA` **first**. This immediately unpins/closes the 3090's reference to the 9060 XT's BAR.
   - **Step B:** Wait for `readFenceB` (and Vulkan `vkDeviceWaitIdle` on Win10). Once Side B is idle, unmap and release `blockB`, `blockHeapB` (or `PeerCopy::Shutdown()`).
   - **Step C:** Release `sourceA`, `mirrorB`, fallback heaps, fences, `deviceA`, `deviceB`, close handles, and exit with code 0.
6. **If a GPU TDR fires (`hDeviceARemoved` or `hDeviceBRemoved` via `UINT64_MAX`):**
   - Immediately flips `gpuLost = true; bridgeActive = false;` in SHM.
   - Never submits another P2P copy and never reads `peerMapped` from CPU again.
   - If `deviceB` (9060) reset while `deviceA` (3090) is still alive, waits for in-flight `transferFenceA` and closes `peerHeapA` immediately, leaving `blockHeapB` alone until exit.

---

## 7. Known Caveats to Verify Before Implementing

1. **`D3D12_HEAP_FLAG_SHARED` layout / DCC cost on RX 9060 XT:**
   - Shared `Texture2D` heaps require a deterministic layout, which disables driver-private DCC compression on `mirrorB[slot]`.
   - Measure exact `copyQueueB` unpack time and FSR 4.1 / shader read time with shared vs non-shared `DEFAULT` textures on the 9060 XT first. Expected overhead: ~0.05–0.15 ms (negligible on the 9060 XT), but verify empirically.
2. **All lane formats with `D3D12_HEAP_FLAG_SHARED` on AMD D3D12:**
   - Verify `CreateCommittedResource(..., D3D12_HEAP_FLAG_SHARED)` + `CreateSharedHandle` + `OpenSharedHandle` in another process on the RX 9060 XT for all lane formats: `R8G8B8A8_UNORM`, `R10G10B10A2_UNORM`, `R16G16B16A16_FLOAT`, `R32_FLOAT`, `R16G16_FLOAT`, `R16_UINT`.
3. **Half-res depth upsampler (`iHalfResDepthMV = 1`):**
   - Stays in `Fallout4.exe` on `displayQueue`, waiting on shared `readFenceB` for the depth lane and reading shared `mirrorB[depthLane][slot]`.
4. **packaging / MO2 / CI:**
   - Add `mgpu-bridge` executable target to `overlay/CMakeLists.txt` (tiny standalone Win32/D3D12/Vulkan target with no CommonLibF4/F4SE dependency).
   - Copy `mgpu-bridge.exe` into `Data\F4SE\Plugins\MGPUScaling\mgpu-bridge.exe` in `build-local.ps1` and `.github/workflows/build.yml`.
   - Keep an INI fallback toggle (`bOutOfProcessBridge = 1`, falling back to in-process if `mgpu-bridge.exe` is missing or fails to launch).

---

## 8. First Step When Implementing: `tools/p2p-probe --cross-process`

Before modifying the mod, add a standalone test mode to `tools/p2p-probe`:
1. Probe spawns a child instance of itself acting as the "game" (`Fallout4.exe` stand-in): creates D3D11 textures (`SHARED_NTHANDLE`) on the 3090 + a D3D12 display device on the 9060 XT.
2. Parent acts as `mgpu-bridge.exe`: opens the child's D3D11 textures on `deviceA`, allocates `D3D12_HEAP_TYPE_GPU_UPLOAD` on `deviceB`, calls `OpenExistingHeapFromAddress`, unpacks into `D3D12_HEAP_FLAG_SHARED` `mirrorB` textures, and passes `mirrorB` + fences back to the child.
3. Run 300 frames verifying bit-exact data on all lane formats (`R8G8B8A8_UNORM`, `R10G10B10A2_UNORM`, `R16G16B16A16_FLOAT`, `R32_FLOAT`, `R16G16_FLOAT`, `R16_UINT`) and measure shared vs non-shared `mirrorB` unpack/read ms (DCC check).
4. **Hard-crash test:** While 40 × 33 MB P2P copies are actively in flight, kill the child process abruptly via `TerminateProcess(hChild, 0xC0000005)` (and test once with an unflushed `d3d11Fence`!). Verify the parent wakes on `hChild`, unblocks/drains both GPUs, closes `peerHeapA` before `blockHeapB`, and exits cleanly with zero hangs and zero WHEA/GPU events.
