// Pass 3 (PreDeferredComposite): Dual-Path Temporal Reprojection (Surface + Mirror Virtual Hit Point)
// with Salvi 2016 YCoCg Variance Clipping & Karis 2014 Reversible Reinhard Tone Compression.
// Reference: AMD FidelityFX FFX_DNSR_Reflections & Stachowiak 2015.

#include "FO4/ScreenSpaceReflections/SSRCommon.hlsli"

Texture2D<float4> CurrTraceRaw : register(t0);
Texture2D<float2> CurrHitData : register(t1);
Texture2D<float4> PrevHistory : register(t2);
Texture2D<float2> PrevMeta : register(t3);
Texture2D<float4> MotionVectors : register(t4);
Texture2D<float> HiZDepth : register(t5);
Texture2D<float> PrevLinearDepth : register(t6);

SamplerState LinearClamp : register(s0);

RWTexture2D<float4> OutHistory : register(u0);
RWTexture2D<float2> OutMeta : register(u1);

float4 SamplePremultCompressed(float4 premult)
{
	float a = saturate(premult.a);
	float3 straight = (a > 1e-4) ? (premult.rgb / a) : 0.0;
	return float4(SSR::ToneCompress(straight), a);
}

float4 UncompressToPremult(float4 comp)
{
	float a = saturate(comp.a);
	float3 hdr = SSR::SanitizeHDR(SSR::ToneDecompress(comp.rgb));
	return float4(hdr * a, a);
}

[numthreads(8, 8, 1)]
void main(uint2 dtid : SV_DispatchThreadID)
{
	uint2 traceDim = uint2(TraceDim.xy);
	if (any(dtid >= traceDim))
		return;

	uint2 fullPx = SSR::TraceToFullPixel(dtid);
	float canonicalDepth = HiZDepth.Load(int3(fullPx, 0));
	float currDepthM = (canonicalDepth < SSR::kSkyDepth) ? SSR::LinearDepthMeters(canonicalDepth) : 65000.0;

	float4 currRaw = CurrTraceRaw.Load(int3(dtid, 0));
	float2 hitData = CurrHitData.Load(int3(dtid, 0));
	float hitDistM = hitData.x;
	float roughness = hitData.y;

	// Bypass temporal accumulation on sky, cut/reset frames, or when TemporalStability == 0 (Phase 1 A/B mode).
	if (canonicalDepth >= SSR::kSkyDepth || FilterParams.w <= 0.001 || (Control.y & SSR_CTRL_HISTORY_VALID) == 0u) {
		OutHistory[dtid] = currRaw;
		OutMeta[dtid] = float2(1.0, currDepthM);
		return;
	}

	float2 screenUV = (float2(fullPx) + 0.5) * RenderDim.zw;
	float3 originVS = SSR::ReconstructViewPos(screenUV, canonicalDepth);
	float3 originWS = FrameBuffer::ViewToWorld(originVS, true);
	float3 originWSPrev = originWS + CameraDelta.xyz;
	float3 expectedPrevSurfaceVS = mul(PrevView, float4(originWSPrev, 1.0)).xyz;
	float expectedPrevDepthM = expectedPrevSurfaceVS.z * CameraDelta.w;

	// 1. Surface motion-vector reprojection (always accurate for diffuse/curved/rough & moving surfaces).
	float2 mv = MotionVectors.Load(int3(fullPx, 0)).xy;
	float2 uvSurface = screenUV + mv;

	// 2. Mirror virtual reflection-point reprojection (Stachowiak 2015 / FidelityFX DNSR):
	//    Eliminates mirror lag when translating/pitching past glossy floors or standing puddles.
	float2 prevUV = uvSurface;
	if (roughness < 0.25 && hitDistM > 0.05) {
		float3 viewUnit = normalize(originVS);
		float3 virtualVS = originVS + viewUnit * (hitDistM / max(CameraDelta.w, 1e-6));
		float3 virtualWSPrev = FrameBuffer::ViewToWorld(virtualVS, true) + CameraDelta.xyz;
		float4 virtualClip = mul(PrevViewProj, float4(virtualWSPrev, 1.0));
		if (virtualClip.w > 1e-5) {
			float2 uvVirtual = (virtualClip.xy / virtualClip.w) * float2(0.5, -0.5) + 0.5;
			if (all(uvVirtual >= 0.0) && all(uvVirtual <= 1.0)) {
				float2 virtDepthUV = SSR::PrevScreenToTextureUV(uvVirtual);
				float virtSurfaceDepthM = PrevLinearDepth.SampleLevel(LinearClamp, virtDepthUV, 0.0);
				// Use virtual UV only when the reprojected pixel still lies on the same coplanar reflector.
				if (abs(virtSurfaceDepthM - expectedPrevDepthM) / max(expectedPrevDepthM, 0.5) < 0.08)
					prevUV = uvVirtual;
			}
		}
	}

	if (any(prevUV < 0.0) || any(prevUV > 1.0)) {
		OutHistory[dtid] = currRaw;
		OutMeta[dtid] = float2(1.0, currDepthM);
		return;
	}

	// Disocclusion check against Frame N-1 full-res linear depth.
	float2 prevDepthUV = SSR::PrevScreenToTextureUV(prevUV);
	float prevSurfaceDepthM = PrevLinearDepth.SampleLevel(LinearClamp, prevDepthUV, 0.0);
	float relDepthDiff = abs(prevSurfaceDepthM - expectedPrevDepthM) / max(expectedPrevDepthM, 0.5);
	if (relDepthDiff > 0.08) {
		OutHistory[dtid] = currRaw;
		OutMeta[dtid] = float2(1.0, currDepthM);
		return;
	}

	// Map prevUV into PrevHistory / PrevMeta texture coordinates (handles half-res allocation vs active extent).
	uint2 histAlloc;
	PrevHistory.GetDimensions(histAlloc.x, histAlloc.y);
	float scale = max(HiZInfo.w, 1.0);
	float2 prevTraceActive = max(ceil(PrevColorInfo.zw / scale), float2(1.0, 1.0));
	float2 histUV = clamp(prevUV * prevTraceActive, float2(0.5, 0.5), prevTraceActive - 0.5) / float2(histAlloc);

	float4 prevRaw = PrevHistory.SampleLevel(LinearClamp, histUV, 0.0);
	float prevAccum = PrevMeta.SampleLevel(LinearClamp, histUV, 0.0).x;

	// Build 3x3 neighborhood moments in Karis-compressed YCoCg space (Salvi 2016 Variance Clipping).
	float4 currComp = SamplePremultCompressed(currRaw);
	float3 m1 = 0.0;
	float3 m2 = 0.0;
	float aMin = currComp.a;
	float aMax = currComp.a;
	float wSum = 0.0;

	[unroll] for (int dy = -1; dy <= 1; ++dy)
	{
		[unroll] for (int dx = -1; dx <= 1; ++dx)
		{
			int2 nPx = clamp(int2(dtid) + int2(dx, dy), int2(0, 0), int2(traceDim) - 1);
			uint2 nFullPx = SSR::TraceToFullPixel(uint2(nPx));
			float nZ = HiZDepth.Load(int3(nFullPx, 0));
			float nDepthM = (nZ < SSR::kSkyDepth) ? SSR::LinearDepthMeters(nZ) : 65000.0;
			float depthW = exp(-abs(nDepthM - currDepthM) / max(0.06 * currDepthM, 0.1));
			if (dx == 0 && dy == 0)
				depthW = 1.0;

			float4 nComp = SamplePremultCompressed(CurrTraceRaw.Load(int3(nPx, 0)));
			float3 ycocg = SSR::RGBToYCoCg(nComp.rgb);
			m1 += ycocg * depthW;
			m2 += ycocg * ycocg * depthW;
			if (depthW > 0.35) {
				aMin = min(aMin, nComp.a);
				aMax = max(aMax, nComp.a);
			}
			wSum += depthW;
		}
	}

	float invW = rcp(max(wSum, 1e-5));
	float3 mean = m1 * invW;
	float3 sigma = sqrt(max(0.0, m2 * invW - mean * mean));

	// Slightly wider variance gamma on rough stochastic surfaces (1.25 mirror -> 1.75 rough; Salvi 2016 / FFX DNSR).
	float gamma = lerp(1.25, 1.75, saturate(roughness * 2.0));
	float3 boxMin = mean - gamma * sigma;
	float3 boxMax = mean + gamma * sigma;

	float4 prevComp = SamplePremultCompressed(prevRaw);
	float3 prevYCoCg = clamp(SSR::RGBToYCoCg(prevComp.rgb), boxMin, boxMax);
	float3 clippedPrevRGB = max(0.0, SSR::YCoCgToRGB(prevYCoCg));
	float clippedPrevA = clamp(prevComp.a, aMin, aMax);

	float accum = min(max(prevAccum, 0.0) + 1.0, 24.0);
	float historyWeight = min(FilterParams.w, (accum - 1.0) / accum);
	// Faster response on sharp mirror surfaces so reflections never smear during rapid camera sweeps.
	if (roughness < 0.08)
		historyWeight = min(historyWeight, 0.72);

	float4 blendedComp = lerp(currComp, float4(clippedPrevRGB, clippedPrevA), historyWeight);
	OutHistory[dtid] = UncompressToPremult(blendedComp);
	OutMeta[dtid] = float2(accum, currDepthM);
}
