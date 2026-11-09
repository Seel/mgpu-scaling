#pragma once

// GameThreadTime - where Fallout 4's game thread spends each frame (plans/CPU-BOUND.md, phase 1).
//
// Fallout 4 simulates and records its D3D11 frame on its main thread, and every per-frame call of
// this plugin runs there too. This splits that thread's frame (Present to Present) into
//   - MGPU Scaling's work, by entry point (our Present, the end-of-imagespace hook, the world-pass
//     hooks, the upscaler's hooks),
//   - MGPU Scaling's waits (inside FFX's Present; CPU fence waits, the frame-latency wait, our own
//     frame limiter),
//   - the rest: the game itself, the other plugins and the D3D11 driver.
// Times are exclusive: a scope pauses while a nested one runs, and the game functions our hooks call
// are wrapped in kGame scopes, so the time spent in them is the game's, not ours. Wall time comes from
// QPC. Once per frame, and around FFX's Present and our waits, the thread's CPU cycles
// (QueryThreadCycleTime) split the time into busy and waiting, which wall time alone cannot do
// (HighFPSPhysicsFix's limiter, for example, sleeps outside our code).
//
// PresentMon cannot see this thread here: the game presents to our proxy, and the only real swap
// chain is FFX's, presented from FFX's own thread.
//
// Only the game thread is timed: the first thread that calls FrameBoundary (the game's Present).
// Scopes on any other thread are counted and otherwise ignored, except on a thread that called
// IgnoreThisThread (the display thread, which logs its own line). One log line every 10 s.
// Cost: two QPC reads per scope; two cycle-time reads per frame and per wait.

#include <cstdint>

namespace gtt
{
	enum class Cat : std::uint8_t
	{
		kGame,           // the game's own functions, called from inside one of our hooks
		kPresent,        // DX12SwapChain::Present, minus everything nested in it
		kPostDisplay,    // frame generation's end-of-imagespace hook: UI-free capture, FSR 4.1 dispatch, early lanes
		kWorldHooks,     // frame generation's world-pass hooks: depth / motion-vector copies, early lanes
		kUpscalerHooks,  // the upscaler's hooks: jitter, dynamic resolution, sampler and target overrides
		kFfxPresent,     // inside FFX's swap-chain Present (mostly waiting for FFX's presenter thread)
		kWait,           // our other CPU waits: fence waits, the frame-latency wait, our frame limiter
		kDisplayWait,    // second-GPU mode: waiting for the display thread to take the frame (back-pressure)
		kCount
	};

	// At the start of every game frame: the top of DX12SwapChain::Present, outside any scope.
	void FrameBoundary() noexcept;

	// Scopes on the calling thread are neither timed nor counted as "off the game thread" from now on.
	void IgnoreThisThread() noexcept;

	// Points in the game thread's frame, for a second line that splits the time between our Presents into
	// phases (where the thread works, and where it waits): our Present returning to the game (the last thing
	// in DX12SwapChain::Present), the first world-pass hook, the end of imagespace. The next FrameBoundary
	// closes the frame. Each point counts once per frame and only after the one before it.
	enum class Point : std::uint8_t
	{
		kWorld = 1,           // the first world-pass hook of the frame
		kImagespaceDone = 2,  // imagespace finished (the PostDisplay hook), the UI comes next
	};
	void PresentReturns() noexcept;
	void At(Point a_point) noexcept;

	class Scope
	{
	public:
		explicit Scope(Cat a_cat) noexcept;
		~Scope();
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		bool counted;
	};
}
