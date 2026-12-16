// Diagnostic visualization pass (only dispatched when Settings::DebugView != 0).
// Modes:
//   1 = Final denoised reflection (Reinhard preview)
//   2 = Raw 1-spp trace output
//   3 = Hit confidence heatmap (black -> cyan -> yellow)
//   4 = Conservative Hi-Z mip 3 depth
//   5 = Temporal accumulation weight (red = rejected/reset, green = converged)
//   6 = Surface roughness (R), envmap/water mask (G), eligible trace mask (B)

#include "FO4/ScreenSpaceReflections/SSRCommon.hlsli"

Texture2D<float4> FinalSSR : register(t0);
Texture2D<float4> RawTrace : register(t1);
Texture2D<float2> HitData : register(t2);
Texture2D<float2> TemporalMeta : register(t3);
Texture2D<float> HiZDepth : register(t4);
Texture2D<float4> GBufferEnvironment : register(t5);
Texture2D<float4> GBufferAmbient : register(t6);

RWTexture2D<float4> OutDebug : register(u0);

float3 Heatmap(float v)
{
	v = saturate(v);
	float3 a = lerp(float3(0.02, 0.04, 0.12), float3(0.0, 0.85, 0.95), saturate(v * 2.0));
	return lerp(a, float3(1.0, 0.92, 0.25), saturate(v * 2.0 - 1.0));
}

[numthreads(8, 8, 1)]
void main(uint2 dtid : SV_DispatchThreadID)
{
	uint2 traceDim = uint2(TraceDim.xy);
	if (any(dtid >= traceDim))
		return;

	uint mode = Control.z;
	float3 color = 0.0;

	if (mode == 1u) {
		float4 s = FinalSSR.Load(int3(dtid, 0));
		color = SSR::ToneCompress(max(0.0, s.rgb));
	} else if (mode == 2u) {
		float4 s = RawTrace.Load(int3(dtid, 0));
		color = SSR::ToneCompress(max(0.0, s.rgb));
	} else if (mode == 3u) {
		float conf = FinalSSR.Load(int3(dtid, 0)).a;
		color = Heatmap(conf);
	} else if (mode == 4u) {
		uint2 fullPx = SSR::TraceToFullPixel(dtid);
		float dMip3 = HiZDepth.Load(int3(fullPx >> 3u, 3));
		float linM = SSR::LinearDepthMeters(dMip3);
		color = saturate(1.0 - log2(1.0 + linM * 0.1) * 0.18).xxx;
	} else if (mode == 5u) {
		float accum = TemporalMeta.Load(int3(dtid, 0)).x;
		float f = saturate((accum - 1.0) / 16.0);
		color = lerp(float3(0.9, 0.15, 0.1), float3(0.15, 0.9, 0.3), f);
	} else if (mode == 6u) {
		uint2 fullPx = SSR::TraceToFullPixel(dtid);
		float4 envMat = GBufferEnvironment.Load(int3(fullPx, 0));
		float4 ambMat = GBufferAmbient.Load(int3(fullPx, 0));
		float roughness = HitData.Load(int3(dtid, 0)).y;
		float isMarked = (envMat.y > 0.5 / 255.0 || envMat.x > 0.01) ? 1.0 : 0.0;
		float eligible = (roughness < RayParams.y) ? 1.0 : 0.0;
		color = float3(saturate(roughness), isMarked * 0.75, eligible * 0.65);
	}

	OutDebug[dtid] = float4(color, 1.0);
}
