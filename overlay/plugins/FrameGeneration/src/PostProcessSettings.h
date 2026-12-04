#pragma once

#include <cmath>

// Secondary-GPU post-processing settings ([PostProcess] in MGPUScaling.ini).
// Trivially copyable so the game thread can snapshot them per frame into FrameParams and
// FramePacket for the display thread with no locking.
struct PostProcessSettings
{
	bool enabled = true;  // bEnablePostProcess: master toggle

	// Wide-detail edge-avoiding sharpen (SlowSharp, CC0)
	bool slowSharpEnable = false;     // bSlowSharpEnable
	float slowSharpIntensity = 0.5f;  // fSlowSharpIntensity (0.0 .. 2.0)
	float slowSharpThreshold = 0.1f;  // fSlowSharpThreshold (0.01 .. 0.5)
	int slowSharpRadius = 8;          // iSlowSharpRadius (1 .. 16)

	// Fine-detail depth-aware local-contrast sharpen (clean-room GPLv3)
	bool fineSharpEnable = false;        // bFineSharpEnable
	float fineSharpStrength = 0.7f;      // fFineSharpStrength (0.0 .. 1.5)
	bool fineSharpDepthMask = true;      // bFineSharpDepthMask
	bool fineSharpLocalContrast = true;  // bFineSharpLocalContrast
	bool fineSharpLumaOnly = true;       // bFineSharpLumaOnly (1 = Luma, 0 = Chroma)

	// Final color grading (applied after UI composite so HUD/menus match the scene)
	float vibrance = 0.0f;    // fVibrance (-1.0 .. 1.0)
	float saturation = 0.0f;  // fSaturation (-1.0 .. 1.0)

	[[nodiscard]] bool SlowSharpActive() const noexcept
	{
		return enabled && slowSharpEnable && slowSharpIntensity > 0.0001f;
	}

	[[nodiscard]] bool FineSharpActive() const noexcept
	{
		return enabled && fineSharpEnable && fineSharpStrength > 0.0001f;
	}

	[[nodiscard]] bool AnySharpenActive() const noexcept
	{
		return SlowSharpActive() || FineSharpActive();
	}

	[[nodiscard]] bool AnyColorActive() const noexcept
	{
		return enabled && (std::fabs(vibrance) > 0.0001f || std::fabs(saturation) > 0.0001f);
	}
};
