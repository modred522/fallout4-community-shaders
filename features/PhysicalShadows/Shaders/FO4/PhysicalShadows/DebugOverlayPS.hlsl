// Fullscreen debug visualization overlay for PhysicalShadows (drawn only when DebugView != 0).
// Modes:
//   1 = Physical Shadow Visibility (grayscale)
//   2 = Cascade Index & Blend Band (Red=C0, Green=C1, Blue=C2, Yellow/Cyan=Blend, Dark=Out-of-range)
//   3 = Physical Penumbra Width heatmap (Blue=0m sharp contact -> Green -> Yellow -> Red=MaxPenumbraMeters)
//   4 = 8x8 Tile Classification (Dark Gray=Lit Early-Out, Dark Blue=Umbra Early-Out, Bright Cyan=Active Penumbra PCF Tile)

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"

cbuffer DebugOverlayCB : register(b0)
{
	float4 SplitDistances;
	float4 Params;  // x = maxPenumbraMeters, y = cascadeBlendFraction, z = cascadeCount, w = debugView
	uint4 RenderDims;
};

Texture2D<unorm float2> ShadowMask : register(t0);
Texture2D<uint> TileFlags : register(t1);
Texture2D<float> CanonicalDepth : register(t2);

float3 HeatmapColor(float t)
{
	t = saturate(t);
	float3 c0 = float3(0.05, 0.10, 0.35);
	float3 c1 = float3(0.05, 0.70, 0.45);
	float3 c2 = float3(0.95, 0.85, 0.15);
	float3 c3 = float3(0.95, 0.15, 0.10);
	if (t < 0.333)
		return lerp(c0, c1, t * 3.0);
	if (t < 0.666)
		return lerp(c1, c2, (t - 0.333) * 3.0);
	return lerp(c2, c3, (t - 0.666) * 3.0);
}

float4 main(float4 position : SV_POSITION) : SV_TARGET
{
	int2 pixel = clamp(int2(position.xy), int2(0, 0), int2(RenderDims.xy) - 1);
	uint mode = (uint)Params.w;

	float2 mask = ShadowMask.Load(int3(pixel, 0));
	float depth = CanonicalDepth.Load(int3(pixel, 0));
	float3 color = float3(0.0, 0.0, 0.0);

	if (mode == 1u) {
		color = mask.xxx;
	} else if (mode == 2u) {
		if (depth >= 0.999999) {
			color = float3(0.05, 0.05, 0.08);
		} else {
			float linearDepth = SharedData::GetScreenDepth(depth);
			uint cascadeCount = (uint)Params.z;
			float s0 = SplitDistances.x;
			float s1 = SplitDistances.y;
			float s2 = SplitDistances.z;
			float ov = SplitDistances.w;
			float bf = Params.y;

			if (linearDepth < s0) {
				float bw = max(ov, s0 * bf);
				float t = (cascadeCount > 1u && bw > 1e-3) ? smoothstep(max(s0 - bw, 0.0), s0, linearDepth) : 0.0;
				color = lerp(float3(0.85, 0.18, 0.15), float3(0.95, 0.85, 0.15), t);
			} else if (cascadeCount > 1u && linearDepth < s1) {
				float bw = max(ov, s1 * bf);
				float t = (cascadeCount > 2u && bw > 1e-3) ? smoothstep(max(s1 - bw, 0.0), s1, linearDepth) : 0.0;
				color = lerp(float3(0.15, 0.80, 0.25), float3(0.15, 0.85, 0.90), t);
			} else if (cascadeCount > 2u && linearDepth < s2) {
				color = float3(0.18, 0.35, 0.90);
			} else {
				color = float3(0.12, 0.12, 0.12);
			}
			color *= (0.35 + 0.65 * mask.x);
		}
	} else if (mode == 3u) {
		if (depth >= 0.999999) {
			color = float3(0.02, 0.02, 0.03);
		} else {
			color = (mask.y > 0.004) ? HeatmapColor(mask.y) : lerp(float3(0.08, 0.08, 0.10), float3(0.25, 0.25, 0.28), mask.x);
		}
	} else if (mode == 4u) {
		uint tileFlag = TileFlags.Load(int3(pixel >> 3, 0));
		bool border = ((pixel.x & 7) == 0) || ((pixel.y & 7) == 0);
		if (tileFlag == 3u) {
			// Bright cyan: wide penumbra tile (runs bilateral denoiser).
			color = float3(0.05, 0.85, 0.95) * (0.45 + 0.55 * mask.x);
		} else if (tileFlag == 2u) {
			// Emerald green: sharp contact edge tile (bilateral skipped to keep crisp contact).
			color = float3(0.15, 0.72, 0.30) * (0.45 + 0.55 * mask.x);
		} else if (tileFlag == 1u) {
			color = float3(0.08, 0.14, 0.35);
		} else {
			color = float3(0.18, 0.18, 0.20);
		}
		if (border)
			color *= 0.72;
	}

	return float4(color, 1.0);
}
