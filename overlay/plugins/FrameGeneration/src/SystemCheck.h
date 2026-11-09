#pragma once

// SystemCheck - why some game starts run slow for the whole session.
//
// 2026-11-09: four starts (17:16, 17:19, 17:33, and 2026-11-08 01:51) ran at ~12-20 game fps instead
// of the 71 cap; a restart fixed it each time. In those sessions the game thread's own work (outside
// MGPU Scaling, which cost the same as in good starts) took 2.7x the CPU time and waited ~22 ms more per
// frame, and both GPUs, fed slowly, ran slower too. That fits the game's main thread itself running
// slowly from launch on, for example:
//   - Windows power throttling (EcoQoS / "efficiency mode") or ignored timer-resolution requests,
//     which Windows 11 applies to processes it considers in the background,
//   - core parking (the Balanced power plan) crowding the busy threads onto a few cores.
// This opts the process out of power throttling at load, and logs one line every 10 s that tells the
// cases apart: the game thread's core and a speed test on it, every core's load, how long Sleep(1)
// really takes, whether the game window is in front, and both GPUs' VRAM use against their budget.
// At start it logs the power plan, the priority class and the opt-out.

#include <d3d12.h>

namespace syscheck
{
	// F4SEPlugin_Load: ask Windows never to power-throttle this process (no EcoQoS, honour its timer
	// resolution requests), log the power plan and the priority class.
	void Start() noexcept;

	// Once the devices exist: the GPUs whose VRAM is reported (the same device twice in single-GPU mode)
	// and the game window.
	void SetDevices(ID3D12Device* a_render, ID3D12Device* a_display, HWND a_window) noexcept;

	// Every game frame, on the game thread (top of Present). One log line every 10 s; per frame it costs
	// a processor-number read and a foreground-window check.
	void Frame() noexcept;
}
