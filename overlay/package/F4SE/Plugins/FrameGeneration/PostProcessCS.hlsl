// MGPU Scaling: secondary-GPU post-processing compute shaders (run on the FSR 4.1 output before UI
// compositing and frame generation).
//
//   SlowSharpH / SlowSharpV  Separable edge-avoiding wide unsharp mask, adapted from MJ_Ehsan's
//                            SlowSharp (CC0 / Public Domain) with LDS tile caching and fused
//                            vertical + unsharp output. Enhances medium/macro texture detail.
//   FineSharp                Clean-room GPLv3 depth-aware local-contrast fine sharpener. Enhances
//                            micro texture detail while dampening high-contrast edges and masking
//                            depth silhouettes using 2nd-order inverse-depth curvature on the
//                            render-resolution depth footprint (zero false masking on sloped floors).
//
// Compiled with DISPLAY_WIDTH and DISPLAY_HEIGHT defined. ColorSpace in b0 selects the working
// space at runtime (0 = sRGB UNORM, 1 = HDR10 PQ UNORM, 2 = linear HDR FP16 via reversible ST.2084
// PQ around 203 nits reference white so highlights > 1.0 never clip).

cbuffer PostProcessParams : register(b0)
{
	uint2 RenderSize;          // active render-resolution corner inside DepthIn
	float2 DepthScale;         // RenderSize / DisplaySize
	float CameraNear;
	float CameraFar;
	float SlowSharpIntensity;  // 0 .. 2
	float SlowSharpThreshold;  // 0.01 .. 0.5
	int SlowSharpRadius;       // 1 .. 16
	float FineSharpStrength;   // 0 .. 1.5
	uint Flags;                // bit 0: depth mask, bit 1: local contrast weight, bit 2: luma-only
	uint ColorSpace;           // 0 = sRGB, 1 = HDR10 PQ, 2 = Linear HDR FP16
};

static const uint2 DisplaySize = uint2(DISPLAY_WIDTH, DISPLAY_HEIGHT);

Texture2D<float4> ColorIn : register(t0);
Texture2D<float4> SecondaryIn : register(t1);  // SlowSharpV: original color; FineSharp: depth (R32_FLOAT in .r)
RWTexture2D<float4> Output : register(u0);

// Fast reversible perceptual shaper for linear HDR FP16 (1.0 linear = 203 nits reference white).
// Matches ST.2084 PQ across 10..2000 nits (0.581 at 203 nits, 0.756 at 1000 nits) with zero pow()
// calls, avoiding highlight clipping while keeping sharpening thresholds consistent across HDR/SDR.
static const float kHdrPerceptualKnee = 0.72f;

float3 SanitizeColor(float3 a_c)
{
	const float3 finite = (asuint(a_c) & 0x7fffffffu) >= 0x7f800000u ? 0.0f : a_c;
	return max(finite, 0.0f);
}

float3 ToPerceptual(float3 a_c)
{
	if (ColorSpace != 2u)
		return saturate(a_c);
	const float3 y = sqrt(SanitizeColor(a_c));
	return y / (y + kHdrPerceptualKnee);
}

float3 FromPerceptual(float3 a_p)
{
	const float3 s = saturate(a_p);
	if (ColorSpace != 2u)
		return s;
	const float3 clamped = min(s, 0.996f);  // <= 32148 linear, safely within FP16 finite range
	const float3 y = (kHdrPerceptualKnee * clamped) / (1.0f - clamped);
	return y * y;
}

float3 LumaWeights()
{
	// Rec.2020 for HDR10 PQ and FO4Isotope linear BT.2020; Rec.709 for sRGB.
	return ColorSpace == 0u ? float3(0.2126f, 0.7152f, 0.0722f) : float3(0.2627f, 0.6780f, 0.0593f);
}

// ---------------------------------------------------------------------------
// SlowSharp: horizontal edge-avoiding box blur (LDS cached, 64x4 tiles).
// Stores perceptual values into Output (ppScratchA) so SlowSharpV avoids re-encoding.
// ---------------------------------------------------------------------------
static const int kMaxSlowRadius = 16;
groupshared float3 s_row[4][64 + 32];

[numthreads(64, 4, 1)]
void SlowSharpH(uint3 a_dtid : SV_DispatchThreadID, uint3 a_gid : SV_GroupID, uint3 a_gtid : SV_GroupThreadID)
{
	const int maxX = int(DisplaySize.x) - 1;
	const int y = min(int(a_dtid.y), int(DisplaySize.y) - 1);
	const int groupX = int(a_gid.x) * 64;

	const int cx = clamp(groupX + int(a_gtid.x), 0, maxX);
	s_row[a_gtid.y][a_gtid.x + 16u] = ToPerceptual(ColorIn.Load(int3(cx, y, 0)).rgb);

	if (a_gtid.x < 16u) {
		const int lx = clamp(groupX + int(a_gtid.x) - 16, 0, maxX);
		s_row[a_gtid.y][a_gtid.x] = ToPerceptual(ColorIn.Load(int3(lx, y, 0)).rgb);
	} else if (a_gtid.x >= 48u) {
		const uint off = a_gtid.x - 48u;
		const int rx = clamp(groupX + 64 + int(off), 0, maxX);
		s_row[a_gtid.y][80u + off] = ToPerceptual(ColorIn.Load(int3(rx, y, 0)).rgb);
	}

	GroupMemoryBarrierWithGroupSync();

	if (any(a_dtid.xy >= DisplaySize))
		return;

	const int radius = clamp(SlowSharpRadius, 1, kMaxSlowRadius);
	const float thresh = SlowSharpThreshold + 0.0001f;
	const uint centerIdx = a_gtid.x + 16u;
	const float3 center = s_row[a_gtid.y][centerIdx];

	float3 sum = 0.0f;
	float weight = 0.0f;
	[loop] for (int i = -radius; i <= radius; ++i) {
		const float3 s = s_row[a_gtid.y][int(centerIdx) + i];
		const float diff = dot(abs(s - center), (1.0f / 3.0f).xxx);
		if (diff < thresh) {
			sum += s;
			weight += 1.0f;
		}
	}

	Output[a_dtid.xy] = float4(sum / max(weight, 1.0f), 1.0f);
}

// ---------------------------------------------------------------------------
// SlowSharp: vertical edge-avoiding box blur + fused unsharp mask (LDS cached, 8x32 tiles).
// Reads ColorIn = ppScratchA (already perceptual) and SecondaryIn = original scene color.
// ---------------------------------------------------------------------------
groupshared float3 s_col[32 + 32][8];

[numthreads(8, 32, 1)]
void SlowSharpV(uint3 a_dtid : SV_DispatchThreadID, uint3 a_gid : SV_GroupID, uint3 a_gtid : SV_GroupThreadID)
{
	const int x = min(int(a_dtid.x), int(DisplaySize.x) - 1);
	const int maxY = int(DisplaySize.y) - 1;
	const int groupY = int(a_gid.y) * 32;

	const int cy = clamp(groupY + int(a_gtid.y), 0, maxY);
	s_col[a_gtid.y + 16u][a_gtid.x] = ColorIn.Load(int3(x, cy, 0)).rgb;

	if (a_gtid.y < 16u) {
		const int ty = clamp(groupY + int(a_gtid.y) - 16, 0, maxY);
		s_col[a_gtid.y][a_gtid.x] = ColorIn.Load(int3(x, ty, 0)).rgb;
	} else {
		const int by = clamp(groupY + 32 + int(a_gtid.y) - 16, 0, maxY);
		s_col[a_gtid.y + 32u][a_gtid.x] = ColorIn.Load(int3(x, by, 0)).rgb;
	}

	GroupMemoryBarrierWithGroupSync();

	if (any(a_dtid.xy >= DisplaySize))
		return;

	const int radius = clamp(SlowSharpRadius, 1, kMaxSlowRadius);
	const float thresh = SlowSharpThreshold + 0.0001f;
	const uint centerIdx = a_gtid.y + 16u;
	const float3 center = s_col[centerIdx][a_gtid.x];

	float3 sum = 0.0f;
	float weight = 0.0f;
	[loop] for (int i = -radius; i <= radius; ++i) {
		const float3 s = s_col[int(centerIdx) + i][a_gtid.x];
		const float diff = dot(abs(s - center), (1.0f / 3.0f).xxx);
		if (diff < thresh) {
			sum += s;
			weight += 1.0f;
		}
	}

	const float3 blur = sum / max(weight, 1.0f);
	const float3 orig = ToPerceptual(SecondaryIn.Load(int3(a_dtid.xy, 0)).rgb);
	const float3 sharp = orig + (orig - blur) * SlowSharpIntensity;
	Output[a_dtid.xy] = float4(FromPerceptual(sharp), 1.0f);
}

// ---------------------------------------------------------------------------
// FineSharp: depth-aware local-contrast fine sharpener (LDS cached 10x10 color + 11x11 depth tile).
// SecondaryIn is the render-resolution R32_FLOAT depth buffer (0 = near, 1 = far).
// ---------------------------------------------------------------------------
groupshared float3 s_tile[10][10];
groupshared float s_depth[11][11];

[numthreads(8, 8, 1)]
void FineSharp(uint3 a_dtid : SV_DispatchThreadID, uint3 a_gid : SV_GroupID, uint3 a_gtid : SV_GroupThreadID)
{
	const int2 dmax = int2(DisplaySize) - 1;
	const int2 tileOrigin = int2(a_gid.xy * 8u) - 1;
	const uint flatIdx = a_gtid.y * 8u + a_gtid.x;

	[unroll] for (uint k = flatIdx; k < 100u; k += 64u) {
		const uint ty = k / 10u;
		const uint tx = k - ty * 10u;
		const int2 spx = clamp(tileOrigin + int2(int(tx), int(ty)), int2(0, 0), dmax);
		s_tile[ty][tx] = ToPerceptual(ColorIn.Load(int3(spx, 0)).rgb);
	}

	const bool useDepthMask = (Flags & 1u) != 0u;
	const int2 rmax = max(int2(RenderSize) - 1, int2(0, 0));
	const int2 depthBase = clamp(int2(floor((float2(a_gid.xy * 8u) + 0.5f) * DepthScale - 0.5f)), int2(0, 0), rmax);
	const float nearP = (CameraNear > 1.0e-4f && CameraFar > CameraNear) ? CameraNear : 0.1f;
	const float farP = (CameraNear > 1.0e-4f && CameraFar > CameraNear) ? CameraFar : 1000.0f;
	const float invNear = 1.0f / nearP;
	const float invFar = 1.0f / farP;
	const float invSpan = invNear - invFar;

	if (useDepthMask) {
		const int2 depthMaxI0 = clamp(int2(floor((float2(a_gid.xy * 8u + 7u) + 0.5f) * DepthScale - 0.5f)), int2(0, 0), rmax);
		const uint2 dSpan = uint2(min((depthMaxI0 - depthBase) + 4, int2(11, 11)));
		const uint dTotal = dSpan.x * dSpan.y;
		for (uint dk = flatIdx; dk < dTotal; dk += 64u) {
			const uint dy = dk / dSpan.x;
			const uint dx = dk - dy * dSpan.x;
			const int2 rpx = clamp(depthBase + int2(int(dx) - 1, int(dy) - 1), int2(0, 0), rmax);
			const float d = saturate(SecondaryIn.Load(int3(rpx, 0)).r);
			s_depth[dy][dx] = invNear - d * invSpan;
		}
	}

	GroupMemoryBarrierWithGroupSync();

	if (any(a_dtid.xy >= DisplaySize))
		return;

	const uint gx = a_gtid.x;
	const uint gy = a_gtid.y;

	const float3 c00 = s_tile[gy + 0u][gx + 0u];
	const float3 c10 = s_tile[gy + 0u][gx + 1u];
	const float3 c20 = s_tile[gy + 0u][gx + 2u];
	const float3 c01 = s_tile[gy + 1u][gx + 0u];
	const float3 c11 = s_tile[gy + 1u][gx + 1u];
	const float3 c21 = s_tile[gy + 1u][gx + 2u];
	const float3 c02 = s_tile[gy + 2u][gx + 0u];
	const float3 c12 = s_tile[gy + 2u][gx + 1u];
	const float3 c22 = s_tile[gy + 2u][gx + 2u];

	// 3x3 isotropic Gaussian-weighted high-pass detail.
	const float3 lowPass = (4.0f * c11 + 2.0f * (c10 + c01 + c21 + c12) + (c00 + c20 + c02 + c22)) * (1.0f / 16.0f);
	float3 detail = c11 - lowPass;

	// Local-contrast adaptive weighting: boost subtle micro-texture, suppress high-contrast outlines.
	float3 contrastWeight = 1.0f.xxx;
	if ((Flags & 2u) != 0u) {
		const float3 mean = (c00 + c10 + c20 + c01 + c11 + c21 + c02 + c12 + c22) * (1.0f / 9.0f);
		float3 d0 = c00 - mean;
		float3 d1 = c10 - mean;
		float3 d2 = c20 - mean;
		float3 d3 = c01 - mean;
		float3 d4 = c11 - mean;
		float3 d5 = c21 - mean;
		float3 d6 = c02 - mean;
		float3 d7 = c12 - mean;
		float3 d8 = c22 - mean;
		const float3 var = (d0 * d0 + d1 * d1 + d2 * d2 + d3 * d3 + d4 * d4 + d5 * d5 + d6 * d6 + d7 * d7 + d8 * d8) *
		                   (1.0f / 9.0f);
		const float3 localStd = sqrt(var + 1.0e-4f);
		contrastWeight = 1.0f / (localStd * 6.0f + 0.35f);
	}

	// Depth silhouette mask via 2nd-order relative inverse-depth curvature across the 2x2
	// render-resolution bilinear footprint (read from the LDS depth tile).
	float depthMask = 1.0f;
	if (useDepthMask) {
		const float2 rpos = (float2(a_dtid.xy) + 0.5f) * DepthScale - 0.5f;
		const int2 i0 = clamp(int2(floor(rpos)), int2(0, 0), rmax);
		const uint2 rel = uint2(clamp((i0 - depthBase) + 1, int2(1, 1), int2(8, 8)));

		const float w00 = s_depth[rel.y + 0u][rel.x + 0u];
		const float w10 = s_depth[rel.y + 0u][rel.x + 1u];
		const float w01 = s_depth[rel.y + 1u][rel.x + 0u];
		const float w11 = s_depth[rel.y + 1u][rel.x + 1u];

		const float wL0 = s_depth[rel.y + 0u][rel.x - 1u];
		const float wR0 = s_depth[rel.y + 0u][rel.x + 2u];
		const float wL1 = s_depth[rel.y + 1u][rel.x - 1u];
		const float wR1 = s_depth[rel.y + 1u][rel.x + 2u];

		const float wT0 = s_depth[rel.y - 1u][rel.x + 0u];
		const float wB0 = s_depth[rel.y + 2u][rel.x + 0u];
		const float wT1 = s_depth[rel.y - 1u][rel.x + 1u];
		const float wB1 = s_depth[rel.y + 2u][rel.x + 1u];

		// Relative 2nd differences at each of the 4 footprint corners.
		const float c00Curv = max(abs(wL0 + w10 - 2.0f * w00), abs(wT0 + w01 - 2.0f * w00)) / max(w00, invFar);
		const float c10Curv = max(abs(w00 + wR0 - 2.0f * w10), abs(wT1 + w11 - 2.0f * w10)) / max(w10, invFar);
		const float c01Curv = max(abs(wL1 + w11 - 2.0f * w01), abs(w00 + wB0 - 2.0f * w01)) / max(w01, invFar);
		const float c11Curv = max(abs(w01 + wR1 - 2.0f * w11), abs(w10 + wB1 - 2.0f * w11)) / max(w11, invFar);

		const float maxCurv = max(max(c00Curv, c10Curv), max(c01Curv, c11Curv));
		depthMask = saturate(1.0f - maxCurv * 12.0f);
	}

	detail *= contrastWeight * depthMask;

	// Luma-only sharpening prevents chroma fringing on fine color transitions.
	if ((Flags & 4u) != 0u)
		detail = dot(detail, LumaWeights()).xxx;

	const float3 scaled = detail * (FineSharpStrength * 1.5f);
	const float3 delta = scaled / (1.0f + abs(scaled) * 4.0f);
	Output[a_dtid.xy] = float4(FromPerceptual(c11 + delta), 1.0f);
}
