// FG-GPU1: FSR 4.1 upscaling on the second GPU.
//
// The render GPU draws the scene at render resolution into the top-left corner of the full-size
// frame buffer. The UI then needs a full-size background to blend over, and the second GPU needs
// the UI without that background:
//
//   Blit       (render GPU, D3D11) fills the frame buffer from the render-resolution scene, so the
//              UI is drawn over it at full resolution. It is never shown as it is.
//   Composite  (display GPU, D3D12) puts the UI on top of the FSR 4.1 result. It rebuilds the same
//              background from the same scene with the same arithmetic and keeps what the UI changed:
//                  out = final + (upscaled - background) * (1 - alpha)
//              with alpha the smallest UI coverage that explains final - background. Where there is
//              no UI, final == background and out == upscaled; under opaque UI, out == final.
//
//   Copy       (display GPU, D3D12) the finished frame unchanged into the composite, for a swap chain
//              in another format than the game's RGBA8 (an HDR add-on promoted it): copies cannot
//              convert, a shader store can. Native frames, and every frame without upscaling.
//
// Compiled with DISPLAY_WIDTH, DISPLAY_HEIGHT defined. The render size changes with the quality mode
// (the game draws a smaller corner of the same buffers), so it comes per frame in b0, with the scale
// computed once on the CPU for both GPUs (SecondaryUpscale::MakeBlitConstants). All entry points use the
// same registers; Blit only reads t0, Copy only t1 (and no b0), and all write u0.

cbuffer Frame : register(b0)
{
	uint2 RenderSize;  // the scene's corner of t0
	float2 Scale;      // RenderSize / DisplaySize
};
cbuffer IsotopeMap : register(b1)
{
	uint2 IsoFrameSize;
	uint IsoFrameMode;
	float IsoMenuWhite;
	float IsoReferenceWhite;
	float IsoPeakWhite;
	uint IsoSceneDomain;  // FO4Isotope LinearColorDomain at PostDisplay (3=linearBt2020UiRelative, 2=linearBt709Relative, etc.)
	uint IsoReserved1;
	uint IsoReserved2;
	uint IsoSharedUiEncoded;
	uint IsoAssumedContent;
	float IsoArmorPeakUiRelative;
};
cbuffer ColorGrade : register(b2)
{
	float GradeVibrance;    // -1 .. 1 (0 = off)
	float GradeSaturation;  // -1 .. 1 (0 = off)
	uint GradeFlags;        // bit 0: write graded upscaled to HudlessOutput (Composite)
	                        // bit 1: BT.2020 luma weights (HDR10 PQ)
	                        // bit 2: linear HDR (scRGB FP16: scale-invariant sat, no upper clamp)
	float GradeUiMaxPq;     // CompositeMapped: precomputed PQ ceiling for UI paper/reference white
};
cbuffer TilePack : register(b3)
{
	uint TileBudget;        // max 32x32 tiles that fit in TileAtlas
	uint TilePackFlags;     // bit 0: FO4Isotope FP16 scene -> PQ finished mapping
	float TileTolerance;    // per-channel diff threshold for marking a 32x32 tile dirty
	uint TilePackReserved;
};
static const uint2 DisplaySize = uint2(DISPLAY_WIDTH, DISPLAY_HEIGHT);

float3 ApplyColorGrade(float3 a_color)
{
	if (GradeVibrance == 0.0f && GradeSaturation == 0.0f)
		return a_color;

	const float3 lumaW = (GradeFlags & 2u) != 0u ? float3(0.2627f, 0.6780f, 0.0593f) : float3(0.2126f, 0.7152f, 0.0722f);
	const float luma = dot(a_color, lumaW);
	const float maxC = max(a_color.r, max(a_color.g, a_color.b));
	const float minC = min(a_color.r, min(a_color.g, a_color.b));

	const bool linearHdr = (GradeFlags & 4u) != 0u;
	const float sat = linearHdr ? saturate((maxC - minC) / max(maxC, 1.0e-5f)) : saturate(maxC - minC);

	const float vibFactor = 1.0f + GradeVibrance * (1.0f - sat);
	const float satFactor = 1.0f + GradeSaturation;
	const float3 graded = lerp(luma.xxx, a_color, max(vibFactor * satFactor, 0.0f));
	return linearHdr ? max(graded, 0.0f) : saturate(graded);
}

Texture2D<float4> Scene : register(t0);     // the render-resolution scene (the lane both GPUs have)
Texture2D<float4> Final : register(t1);     // Composite: the finished frame from the render GPU
Texture2D<float4> Upscaled : register(t2);  // Composite: the FSR 4.1 output
Texture2D<uint> TileMap : register(t3);     // CompositeTiles: 32x32 tile index (0xFFFF=clean, 0xFFFE=overflow)
Texture2D<float4> TileAtlas : register(t4); // CompositeTiles: packed 32x32 dirty tiles (128 tiles per row)
RWTexture2D<float4> Output : register(u0);
RWTexture2D<float4> HudlessOutput : register(u1);  // CompositeMapped: PQ-mapped FSR 4.1 output for FFX FG
RWTexture2D<uint> TileMapOut : register(u2);       // PackUITiles: per-32x32-tile atlas slot
RWByteAddressBuffer TileCounterOut : register(u3); // PackUITiles: [0]=dirty tiles, [4]=overflow tiles

// Bilinear from render to display resolution with plain loads and precise arithmetic (no fused
// or reordered operations), so both GPUs get the same background from the same scene. Pixel
// centres map onto pixel centres.
float4 SceneBilinear(uint2 a_pixel)
{
	precise float2 position = (float2(a_pixel) + 0.5) * Scale - 0.5;
	position = clamp(position, 0.0, float2(RenderSize - 1));

	uint2 i0 = uint2(position);  // position >= 0, so truncation is floor
	uint2 i1 = min(i0 + 1, RenderSize - 1);
	precise float2 f = position - float2(i0);

	float4 c00 = Scene.Load(int3(i0.x, i0.y, 0));
	float4 c10 = Scene.Load(int3(i1.x, i0.y, 0));
	float4 c01 = Scene.Load(int3(i0.x, i1.y, 0));
	float4 c11 = Scene.Load(int3(i1.x, i1.y, 0));

	precise float4 top = c00 + (c10 - c00) * f.x;
	precise float4 bottom = c01 + (c11 - c01) * f.x;
	precise float4 result = top + (bottom - top) * f.y;
	return result;
}

[numthreads(8, 8, 1)] void Blit(uint3 a_id : SV_DispatchThreadID)
{
	if (any(a_id.xy >= DisplaySize))
		return;
	Output[a_id.xy] = SceneBilinear(a_id.xy);
}

#ifndef BACKGROUND_QUANTIZE_INT
#define BACKGROUND_QUANTIZE_INT 255
#endif

groupshared float3 s_tileBg[8][8];
groupshared float3 s_tileFinal[8][8];
groupshared uint s_tileHasUi[8][8];
groupshared uint s_anyUi;

float EstimateUiTransmission(uint2 a_gtid, float3 a_bg, float3 a_final, float a_alphaDir)
{
	// In alpha-blended UI, final = (1 - a) * bg + a * c, so across a scene edge df = (1 - a) * dbg.
	// Under opaque UI (even mid-tone Pip-Boy green where c ~= bg), df ~= 0 while dbg != 0, so
	// dot(df, dbg) / dot(dbg, dbg) -> 0 and no object outline shines through. Under translucent UI,
	// the ratio recovers (1 - a).
	float transmission = 1.0f - a_alphaDir;
	float num = 0.0f;
	float den = 0.0f;
	uint uiNeighbors = 0u;
	uint totalNeighbors = 0u;

	[unroll] for (int k = 0; k < 8; ++k) {
		int2 offset = (k == 0) ? int2(-1, 0) :
		              (k == 1) ? int2(1, 0) :
		              (k == 2) ? int2(0, -1) :
		              (k == 3) ? int2(0, 1) :
		              (k == 4) ? int2(-2, 0) :
		              (k == 5) ? int2(2, 0) :
		              (k == 6) ? int2(0, -2) :
		                         int2(0, 2);
		int2 n = int2(a_gtid) + offset;
		if (n.x >= 0 && n.x < 8 && n.y >= 0 && n.y < 8) {
			if (k < 4) {
				++totalNeighbors;
				uiNeighbors += s_tileHasUi[n.y][n.x];
			}
			float3 dbg = s_tileBg[n.y][n.x] - a_bg;
			float3 df = s_tileFinal[n.y][n.x] - a_final;
			float bgE = dot(dbg, dbg);
			float fE = dot(df, df);
			// Ignore neighbors across sharp UI text/icon edges so they do not contaminate the estimate.
			if (fE <= bgE * 1.5f + 1.0e-5f) {
				num += dot(df, dbg);
				den += bgE;
			}
		}
	}

	const bool inUi = (a_alphaDir > 0.0f) || (totalNeighbors > 0u && uiNeighbors == totalNeighbors);
	if (inUi && den > 9.0e-6f) {
		const float edgeT = saturate(num / den);
		const float edgeWeight = saturate((den - 9.0e-6f) / 3.6e-5f);
		transmission = min(transmission, lerp(transmission, edgeT, edgeWeight));
	}
	return transmission;
}

[numthreads(8, 8, 1)] void Composite(uint3 a_id : SV_DispatchThreadID, uint3 a_gtid : SV_GroupThreadID)
{
	const bool inBounds = all(a_id.xy < DisplaySize);
	const uint2 px = min(a_id.xy, DisplaySize - 1u);

#if BACKGROUND_QUANTIZE_INT > 0
	if (a_gtid.x == 0u && a_gtid.y == 0u)
		s_anyUi = 0u;
	GroupMemoryBarrierWithGroupSync();
#endif

	float3 background = SceneBilinear(px).rgb;
	float3 final = Final.Load(int3(px, 0)).rgb;
	float3 upscaled = Upscaled.Load(int3(px, 0)).rgb;

#if BACKGROUND_QUANTIZE_INT > 0
	// The render GPU stored its background in an N-bit UNORM target (8-bit RGBA8 or 10-bit HDR10)
	// before drawing the UI over it: match that quantization exactly so UI-free pixels cancel to 0.
	static const float kQuantize = float(BACKGROUND_QUANTIZE_INT);
	background = round(saturate(background) * kQuantize) / kQuantize;

	// Directional minimum UI coverage: brightening UI can move at most (1 - background), darkening
	// UI at most background. Refine with local gradient transmission across the 8x8 tile so opaque
	// mid-tone UI never lets sharp object outlines shine through.
	float3 delta = final - background;
	float3 change = abs(delta);
	float3 room = delta >= 0.0f ? max(1.0f - background, 1.0f / kQuantize) : max(background, 1.0f / kQuantize);
	float3 coverage = change / room;
	float alpha = saturate(max(coverage.r, max(coverage.g, coverage.b)));

	const uint hasUi = alpha > 0.0f ? 1u : 0u;
	if (hasUi != 0u)
		InterlockedOr(s_anyUi, 1u);
	s_tileBg[a_gtid.y][a_gtid.x] = background;
	s_tileFinal[a_gtid.y][a_gtid.x] = final;
	s_tileHasUi[a_gtid.y][a_gtid.x] = hasUi;
	GroupMemoryBarrierWithGroupSync();

	if (!inBounds)
		return;
	if (s_anyUi == 0u) {
		const float3 gradedUp = ApplyColorGrade(upscaled);
		Output[a_id.xy] = float4(gradedUp, 1.0);
		if ((GradeFlags & 1u) != 0u)
			HudlessOutput[a_id.xy] = float4(gradedUp, 1.0);
		return;
	}
	const float transmission = EstimateUiTransmission(a_gtid.xy, background, final, alpha);
	const float3 composited = saturate(final + (upscaled - background) * transmission);
	Output[a_id.xy] = float4(ApplyColorGrade(composited), 1.0);
	if ((GradeFlags & 1u) != 0u)
		HudlessOutput[a_id.xy] = float4(ApplyColorGrade(upscaled), 1.0);
#else
	if (!inBounds)
		return;
	// Float (scRGB) frame buffer: no UNORM quantization or [0, 1] clamping.
	float3 change = abs(final - background);
	float3 room = max(max(abs(background), abs(1.0 - background)), 1.0 / 1023.0);
	float3 coverage = change / room;
	float alpha = saturate(max(coverage.r, max(coverage.g, coverage.b)));

	const float3 composited = final + (upscaled - background) * (1.0 - alpha);
	Output[a_id.xy] = float4(ApplyColorGrade(composited), 1.0);
	if ((GradeFlags & 1u) != 0u)
		HudlessOutput[a_id.xy] = float4(ApplyColorGrade(upscaled), 1.0);
#endif
}

[numthreads(8, 8, 1)] void Copy(uint3 a_id : SV_DispatchThreadID)
{
	if (any(a_id.xy >= DisplaySize))
		return;
	Output[a_id.xy] = float4(ApplyColorGrade(Final.Load(int3(a_id.xy, 0)).rgb), 1.0);
}

// --- FO4Isotope presentation mapping (matches PresentPixels.ps.hlsl / DisplayMath.hlsli) ---
float3 IsoExpandPrimaries(float3 a_light)
{
	const float3x3 m = {
		0.627403895934699f, 0.329283038377884f, 0.043313065687417f,
		0.069097289358232f, 0.919540395075459f, 0.011362315566309f,
		0.016391438875150f, 0.088013307877226f, 0.895595253247624f
	};
	return mul(m, a_light);
}

float3 IsoReducePrimaries(float3 a_light)
{
	const float3x3 m = {
		1.660491002108435f, -0.587641138788550f, -0.072849863319884f,
		-0.124550474521591f, 1.132899897125960f, -0.008349422604369f,
		-0.018150763354905f, -0.100578898008007f, 1.118729661362912f
	};
	return mul(m, a_light);
}

float3 IsoBoundLight(float3 a_light, float a_ceiling)
{
	if ((asuint(a_ceiling) & 0x7fffffffu) >= 0x7f800000u || a_ceiling <= 0.0f || a_ceiling > 10000.0f)
		return 0.0f;
	const float3 finite = (asuint(a_light) & 0x7fffffffu) > 0x7f800000u ? 0.0f : a_light;
	return clamp(finite, 0.0f, a_ceiling);
}

float3 IsoBoundSdrSource(float3 a_light)
{
	const float3 finite = (asuint(a_light) & 0x7fffffffu) > 0x7f800000u ? 0.0f : a_light;
	return clamp(finite, -65504.0f, 65504.0f);
}

float3 IsoEncodeSignedSrgb(float3 a_value)
{
	const float3 mag = abs(a_value);
	const float3 enc = mag <= 0.0031308f ? 12.92f * mag : 1.055f * pow(max(mag, 0.0f), 1.0f / 2.4f) - 0.055f;
	return a_value < 0.0f ? -enc : enc;
}

float3 IsoDecodeSignedSrgb(float3 a_value)
{
	const float3 mag = abs(a_value);
	const float3 dec = mag <= 0.04045f ? mag / 12.92f : pow(max((mag + 0.055f) / 1.055f, 0.0f), 2.4f);
	return a_value < 0.0f ? -dec : dec;
}

float3 IsoEncodeSdrLight(float3 a_nits, float a_white)
{
	if ((asuint(a_white) & 0x7fffffffu) >= 0x7f800000u || a_white <= 0.0f)
		return 0.0f;
	return pow(max(IsoBoundLight(IsoReducePrimaries(a_nits / a_white), 1.0f), 0.0f), 1.0f / 2.2f);
}

float3 IsoEncodeAbsoluteLight(float3 a_nits)
{
	const float3 lum = IsoBoundLight(a_nits, 10000.0f) * 0.0001f;
	const float3 p = pow(max(lum, 0.0f), 2610.0f / 16384.0f);
	const float3 r = (3424.0f / 4096.0f + p * (2413.0f / 128.0f)) / (1.0f + p * (2392.0f / 128.0f));
	return saturate(pow(max(r, 0.0f), 2523.0f / 32.0f));
}

float3 ApplyIsotopePresentation(float3 a_light, uint a_sourceDomain)
{
	float3 light = a_light;
	if (IsoFrameMode == 4u || IsoFrameMode == 5u)
		light = IsoBoundSdrSource(light);

	// At PostDisplay, kFrameBuffer is still in linearBt2020UiRelative (3) or linearBt709Relative (2)
	// because FO4Isotope's SharedUiSeed runs later when the HUD opens. Do not double-decode linear
	// scene data as signed sRGB/gamma2.2.
	const bool sourceAlreadyLinear = (a_sourceDomain == 2u || a_sourceDomain == 3u);
	if (!sourceAlreadyLinear) {
		if (IsoSharedUiEncoded == 1u) {
			light = IsoExpandPrimaries(IsoDecodeSignedSrgb(light));
		} else if (IsoSharedUiEncoded == 2u) {
			const float3 decoded = asfloat((asuint(pow(abs(light), 2.2f)) & 0x7fffffffu) | (asuint(light) & 0x80000000u));
			light = IsoExpandPrimaries(decoded);
			if (IsoArmorPeakUiRelative > 0.0f) {
				const float maximum = max(max(light.r, light.g), light.b);
				light *= IsoArmorPeakUiRelative / max(IsoArmorPeakUiRelative, maximum);
			}
		}
	} else if (IsoSharedUiEncoded == 2u && IsoArmorPeakUiRelative > 0.0f) {
		const float maximum = max(max(light.r, light.g), light.b);
		light *= IsoArmorPeakUiRelative / max(IsoArmorPeakUiRelative, maximum);
	}

	if (IsoFrameMode == 1u)
		light = IsoExpandPrimaries(light);
	else if (IsoFrameMode == 3u || IsoFrameMode == 4u)
		light *= IsoMenuWhite;
	else if (IsoFrameMode == 5u)
		light = IsoExpandPrimaries(light) * IsoMenuWhite;

	if (IsoFrameMode == 0u)
		return saturate(light);
	if (IsoFrameMode == 4u || IsoFrameMode == 5u)
		return IsoEncodeSdrLight(light, IsoMenuWhite);
	if (IsoFrameMode == 1u || IsoFrameMode == 2u)
		light *= IsoReferenceWhite;
	if (IsoAssumedContent != 0u)
		light = IsoBoundLight(light, IsoPeakWhite);
	return IsoEncodeAbsoluteLight(light);
}

[numthreads(8, 8, 1)] void CompositeMapped(uint3 a_id : SV_DispatchThreadID, uint3 a_gtid : SV_GroupThreadID)
{
	const bool inBounds = all(a_id.xy < DisplaySize);
	const uint2 px = min(a_id.xy, DisplaySize - 1u);

	if (a_gtid.x == 0u && a_gtid.y == 0u)
		s_anyUi = 0u;
	GroupMemoryBarrierWithGroupSync();

	// Blit on the render GPU wrote SceneBilinear into an FP16 texture (kFrameBuffer) at PostDisplay
	// while it was still linearBt2020UiRelative. FO4Isotope's SharedUiSeed then encoded kFrameBuffer
	// in-place to FP16 signed sRGB BT.709 before the HUD drew, and PresentPixels decoded it back to
	// linear BT.2020 and encoded HDR10 PQ into Final.
	float3 bgRaw = f16tof32(f32tof16(SceneBilinear(px).rgb));
	float3 upRaw = Upscaled.Load(int3(px, 0)).rgb;

	float3 background;
	if (IsoSceneDomain == 3u && IsoSharedUiEncoded == 1u) {
		// Mirror SharedUiSeed's FP16 round-trip so UI-free pixels cancel identically against Final.
		float3 bgSeeded = f16tof32(f32tof16(IsoEncodeSignedSrgb(IsoReducePrimaries(bgRaw))));
		background = round(saturate(ApplyIsotopePresentation(bgSeeded, 4u)) * 1023.0f) / 1023.0f;
	} else {
		background = round(saturate(ApplyIsotopePresentation(bgRaw, IsoSceneDomain)) * 1023.0f) / 1023.0f;
	}
	// Map FSR 4.1's linear output directly to HDR10 PQ without an unnecessary BT.709 round-trip.
	float3 upscaled = saturate(ApplyIsotopePresentation(upRaw, IsoSceneDomain));
	float3 final = Final.Load(int3(px, 0)).rgb;

	// In HDR10 PQ, UI paper white lives at ~IsoMenuWhite nits (e.g. 0.597 PQ for 250 nits), not
	// 1.0 (10,000 nits). GradeUiMaxPq is precomputed once per frame on the CPU.
	const float uiMaxPq = GradeUiMaxPq;

	float3 delta = final - background;
	// Allow 1.5 codes of cross-vendor (NVIDIA vs AMD) pow() rounding tolerance so UI-free pixels
	// cancel cleanly to alpha=0 without bleeding the jittered bilinear background into FSR 4.1.
	float3 change = max(abs(delta) - (1.5f / 1023.0f), 0.0f);
	float3 room = delta >= 0.0f ? max(uiMaxPq - background, 1.0f / 1023.0f) : max(background, 1.0f / 1023.0f);
	float3 coverage = change / room;
	float alpha = saturate(max(coverage.r, max(coverage.g, coverage.b)));

	const uint hasUi = alpha > 0.0f ? 1u : 0u;
	if (hasUi != 0u)
		InterlockedOr(s_anyUi, 1u);
	s_tileBg[a_gtid.y][a_gtid.x] = background;
	s_tileFinal[a_gtid.y][a_gtid.x] = final;
	s_tileHasUi[a_gtid.y][a_gtid.x] = hasUi;
	GroupMemoryBarrierWithGroupSync();

	if (!inBounds)
		return;
	if (s_anyUi == 0u) {
		const float3 gradedUp = ApplyColorGrade(upscaled);
		Output[a_id.xy] = float4(gradedUp, 1.0f);
		HudlessOutput[a_id.xy] = float4(gradedUp, 1.0f);
		return;
	}
	const float transmission = EstimateUiTransmission(a_gtid.xy, background, final, alpha);
	const float3 composited = saturate(final + (upscaled - background) * transmission);
	Output[a_id.xy] = float4(ApplyColorGrade(composited), 1.0f);
	HudlessOutput[a_id.xy] = float4(ApplyColorGrade(upscaled), 1.0f);
}

// ---------------------------------------------------------------------------
// UI-tiles-only final-frame transfer (plans/UI-TILES.md part 2):
//   PackUITiles           (render GPU, D3D11) compares Final against reconstructed SceneBilinear
//                         background per 32x32 tile (works for both SDR/HDR10 and FO4Isotope FP16->PQ),
//                         writes tile slot into TileMapOut and packs dirty 32x32 blocks into Output (atlas).
//   CompositeTiles        (display GPU, D3D12) skips SceneBilinear, Final and EstimateUiTransmission
//                         completely on clean tiles; composites dirty tiles from TileAtlas.
//   CompositeMappedTiles  (display GPU, D3D12) same for FO4Isotope FP16 scene -> HDR10 PQ back buffer.
// ---------------------------------------------------------------------------
groupshared uint s_packDirty;
groupshared uint s_packSlot;

[numthreads(16, 16, 1)] void PackUITiles(uint3 a_gid : SV_GroupID, uint3 a_gtid : SV_GroupThreadID, uint a_gi : SV_GroupIndex)
{
	if (a_gi == 0u) {
		s_packDirty = 0u;
		s_packSlot = 0xFFFFu;
	}
	GroupMemoryBarrierWithGroupSync();

	const uint2 tileOrigin = a_gid.xy * 32u;
	const uint2 subOrigin = tileOrigin + a_gtid.xy * 2u;
	const bool isotopePack = (TilePackFlags & 1u) != 0u;
	float4 finPx[4];
	bool localDirty = false;

	[unroll] for (uint dy = 0u; dy < 2u; ++dy) {
		[unroll] for (uint dx = 0u; dx < 2u; ++dx) {
			const uint idx = dy * 2u + dx;
			const uint2 p = subOrigin + uint2(dx, dy);
			if (all(p < DisplaySize)) {
				const float4 fin = Final.Load(int3(p, 0));
				finPx[idx] = fin;
				float3 bg;
				if (isotopePack) {
					const float3 bgRaw = f16tof32(f32tof16(SceneBilinear(p).rgb));
					if (IsoSceneDomain == 3u && IsoSharedUiEncoded == 1u) {
						const float3 bgSeeded = f16tof32(f32tof16(IsoEncodeSignedSrgb(IsoReducePrimaries(bgRaw))));
						bg = round(saturate(ApplyIsotopePresentation(bgSeeded, 4u)) * 1023.0f) / 1023.0f;
					} else {
						bg = round(saturate(ApplyIsotopePresentation(bgRaw, IsoSceneDomain)) * 1023.0f) / 1023.0f;
					}
				} else {
					bg = SceneBilinear(p).rgb;
#if BACKGROUND_QUANTIZE_INT > 0
					static const float kQuantize = float(BACKGROUND_QUANTIZE_INT);
					bg = round(saturate(bg) * kQuantize) / kQuantize;
#endif
				}
				if (any(abs(fin.rgb - bg) > TileTolerance))
					localDirty = true;
			} else {
				finPx[idx] = 0.0f;
			}
		}
	}

	if (localDirty)
		InterlockedOr(s_packDirty, 1u);
	GroupMemoryBarrierWithGroupSync();

	if (a_gi == 0u) {
		if (s_packDirty != 0u) {
			uint slot = 0u;
			TileCounterOut.InterlockedAdd(0u, 1u, slot);
			if (slot < TileBudget) {
				s_packSlot = slot;
				TileMapOut[a_gid.xy] = slot;
			} else {
				TileCounterOut.InterlockedAdd(4u, 1u);
				s_packSlot = 0xFFFEu;
				TileMapOut[a_gid.xy] = 0xFFFEu;
			}
		} else {
			TileMapOut[a_gid.xy] = 0xFFFFu;
		}
	}
	GroupMemoryBarrierWithGroupSync();

	const uint slot = s_packSlot;
	if (slot < TileBudget) {
		const uint2 atlasOrigin = uint2((slot & 127u) * 32u, (slot >> 7u) * 32u) + a_gtid.xy * 2u;
		[unroll] for (uint dy = 0u; dy < 2u; ++dy) {
			[unroll] for (uint dx = 0u; dx < 2u; ++dx) {
				Output[atlasOrigin + uint2(dx, dy)] = finPx[dy * 2u + dx];
			}
		}
	}
}

[numthreads(8, 8, 1)] void CompositeTiles(uint3 a_id : SV_DispatchThreadID, uint3 a_gid : SV_GroupID, uint3 a_gtid : SV_GroupThreadID)
{
	const bool inBounds = all(a_id.xy < DisplaySize);
	const uint2 px = min(a_id.xy, DisplaySize - 1u);
	const uint tileSlot = TileMap.Load(int3(a_gid.xy >> 2u, 0));
	const bool dirty = tileSlot < 0xFFFEu;

	const float3 upscaled = Upscaled.Load(int3(px, 0)).rgb;

#if BACKGROUND_QUANTIZE_INT > 0
	float3 background = 0.0f;
	float3 final = 0.0f;
	float alpha = 0.0f;
	if (dirty) {
		static const float kQuantize = float(BACKGROUND_QUANTIZE_INT);
		background = round(saturate(SceneBilinear(px).rgb) * kQuantize) / kQuantize;
		const uint2 atlasPx = uint2((tileSlot & 127u) * 32u, (tileSlot >> 7u) * 32u) + (px & 31u);
		final = TileAtlas.Load(int3(atlasPx, 0)).rgb;
		float3 delta = final - background;
		float3 change = abs(delta);
		float3 room = delta >= 0.0f ? max(1.0f - background, 1.0f / kQuantize) : max(background, 1.0f / kQuantize);
		float3 coverage = change / room;
		alpha = saturate(max(coverage.r, max(coverage.g, coverage.b)));
		s_tileBg[a_gtid.y][a_gtid.x] = background;
		s_tileFinal[a_gtid.y][a_gtid.x] = final;
		s_tileHasUi[a_gtid.y][a_gtid.x] = alpha > 0.0f ? 1u : 0u;
	}
	GroupMemoryBarrierWithGroupSync();

	if (!inBounds)
		return;
	if (!dirty) {
		const float3 gradedUp = ApplyColorGrade(upscaled);
		Output[a_id.xy] = float4(gradedUp, 1.0);
		if ((GradeFlags & 1u) != 0u)
			HudlessOutput[a_id.xy] = float4(gradedUp, 1.0);
		return;
	}
	const float transmission = EstimateUiTransmission(a_gtid.xy, background, final, alpha);
	const float3 composited = saturate(final + (upscaled - background) * transmission);
	Output[a_id.xy] = float4(ApplyColorGrade(composited), 1.0);
	if ((GradeFlags & 1u) != 0u)
		HudlessOutput[a_id.xy] = float4(ApplyColorGrade(upscaled), 1.0);
#else
	if (!inBounds)
		return;
	if (!dirty) {
		const float3 gradedUp = ApplyColorGrade(upscaled);
		Output[a_id.xy] = float4(gradedUp, 1.0);
		if ((GradeFlags & 1u) != 0u)
			HudlessOutput[a_id.xy] = float4(gradedUp, 1.0);
		return;
	}
	float3 background = SceneBilinear(px).rgb;
	const uint2 atlasPx = uint2((tileSlot & 127u) * 32u, (tileSlot >> 7u) * 32u) + (px & 31u);
	float3 final = TileAtlas.Load(int3(atlasPx, 0)).rgb;
	float3 change = abs(final - background);
	float3 room = max(max(abs(background), abs(1.0 - background)), 1.0 / 1023.0);
	float3 coverage = change / room;
	float alpha = saturate(max(coverage.r, max(coverage.g, coverage.b)));
	const float3 composited = final + (upscaled - background) * (1.0 - alpha);
	Output[a_id.xy] = float4(ApplyColorGrade(composited), 1.0);
	if ((GradeFlags & 1u) != 0u)
		HudlessOutput[a_id.xy] = float4(ApplyColorGrade(upscaled), 1.0);
#endif
}

[numthreads(8, 8, 1)] void CompositeMappedTiles(uint3 a_id : SV_DispatchThreadID, uint3 a_gid : SV_GroupID, uint3 a_gtid : SV_GroupThreadID)
{
	const bool inBounds = all(a_id.xy < DisplaySize);
	const uint2 px = min(a_id.xy, DisplaySize - 1u);
	const uint tileSlot = TileMap.Load(int3(a_gid.xy >> 2u, 0));
	const bool dirty = tileSlot < 0xFFFEu;

	const float3 upRaw = Upscaled.Load(int3(px, 0)).rgb;
	const float3 upscaled = saturate(ApplyIsotopePresentation(upRaw, IsoSceneDomain));

	float3 background = 0.0f;
	float3 final = 0.0f;
	float alpha = 0.0f;
	if (dirty) {
		const float3 bgRaw = f16tof32(f32tof16(SceneBilinear(px).rgb));
		if (IsoSceneDomain == 3u && IsoSharedUiEncoded == 1u) {
			const float3 bgSeeded = f16tof32(f32tof16(IsoEncodeSignedSrgb(IsoReducePrimaries(bgRaw))));
			background = round(saturate(ApplyIsotopePresentation(bgSeeded, 4u)) * 1023.0f) / 1023.0f;
		} else {
			background = round(saturate(ApplyIsotopePresentation(bgRaw, IsoSceneDomain)) * 1023.0f) / 1023.0f;
		}
		const uint2 atlasPx = uint2((tileSlot & 127u) * 32u, (tileSlot >> 7u) * 32u) + (px & 31u);
		final = TileAtlas.Load(int3(atlasPx, 0)).rgb;

		const float3 delta = final - background;
		const float3 change = max(abs(delta) - (1.5f / 1023.0f), 0.0f);
		const float3 room = delta >= 0.0f ? max(GradeUiMaxPq - background, 1.0f / 1023.0f) : max(background, 1.0f / 1023.0f);
		const float3 coverage = change / room;
		alpha = saturate(max(coverage.r, max(coverage.g, coverage.b)));

		s_tileBg[a_gtid.y][a_gtid.x] = background;
		s_tileFinal[a_gtid.y][a_gtid.x] = final;
		s_tileHasUi[a_gtid.y][a_gtid.x] = alpha > 0.0f ? 1u : 0u;
	}
	GroupMemoryBarrierWithGroupSync();

	if (!inBounds)
		return;
	if (!dirty) {
		const float3 gradedUp = ApplyColorGrade(upscaled);
		Output[a_id.xy] = float4(gradedUp, 1.0f);
		HudlessOutput[a_id.xy] = float4(gradedUp, 1.0f);
		return;
	}
	const float transmission = EstimateUiTransmission(a_gtid.xy, background, final, alpha);
	const float3 composited = saturate(final + (upscaled - background) * transmission);
	Output[a_id.xy] = float4(ApplyColorGrade(composited), 1.0f);
	HudlessOutput[a_id.xy] = float4(ApplyColorGrade(upscaled), 1.0f);
}
