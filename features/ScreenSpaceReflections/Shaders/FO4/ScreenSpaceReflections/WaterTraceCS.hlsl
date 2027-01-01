// Pass 5 (PostForwardSky): Unified Conservative Hi-Z Forward Water Reflections.
// Runs after Atmosphere (volumetric clouds + 3D lightning) and before Forward BSWATER_SURFACE, so hits sample
// current-frame linear HDR kMain with 0-frame lag and full sky/cloud/lightning fidelity.
// Reads BSWATER_SSLR_RAY targets (kSSRPrepass + kSSRDepth) directly, making forward water SSR completely
// independent of ISSSLRRaytracing (immune when standalone Upscaling.dll overrides ISSSLRRaytracing).
// Eliminates vanilla Water SSR's 64-step linear banding, fixed 0.001 NDC thickness holes/streaks,
// 25% Y-axis curtain cutoff, and 0.05*normal.xy shoreline bleed.

#include "FO4/ScreenSpaceReflections/RayCast.hlsli"
#include "FO4/WaterEffects/WaterFlags.hlsli"

Texture2D<float4> WaterNormalTex : register(t0);
Texture2D<float4> WaterDepthTex : register(t1);
Texture2D<float> HiZDepth : register(t2);
Texture2D<float4> CurrMainColor : register(t3);
Texture2D<unorm float2> STBNNoise : register(t4);
Texture2D<float4> PrevWaterHistory : register(t5);

SamplerState LinearClamp : register(s0);

RWTexture2D<float4> OutWater : register(u0);

static const float kWaterLinearDepthScale = 32768.0;

// Reconstruct exact 3D view-space position & full-FP32 canonical NDC depth from FP16-safe linear view-space depth
// written by BSWATER_SSLR_RAY (eliminates 0.5-3.8 m FP16 NDC quantization jumps on ocean waves!).
float3 ReconstructWaterViewPos(float2 screenUV, float linearViewZ, out float outNdcDepth)
{
	float3 farRay = SSR::ReconstructViewPos(screenUV, 0.5);
	float3 originVS = farRay * (linearViewZ / max(farRay.z, 1e-4));
	float4 clip = mul(FrameBuffer::CameraProj, float4(originVS, 1.0));
	outNdcDepth = saturate(clip.z / max(clip.w, 1e-5));
	return originVS;
}

int2 WaterMarkerPixel(Texture2D<float4> tex, float2 screenUV, out uint2 alloc)
{
	tex.GetDimensions(alloc.x, alloc.y);
	if (any(alloc == 0u))
		return int2(0, 0);
	float2 active = max(float2(alloc) * FrameBuffer::DynamicResolutionParams1.xy, float2(1.0, 1.0));
	return clamp(int2(screenUV * active), int2(0, 0), int2(alloc) - 1);
}

float LoadWaterNegDepth(float2 screenUV)
{
	uint2 alloc;
	int2 px = WaterMarkerPixel(WaterDepthTex, screenUV, alloc);
	if (any(alloc == 0u))
		return 0.0;
	return WaterDepthTex.Load(int3(px, 0)).x;
}

float2 LoadWaterNormalXY(float2 screenUV)
{
	uint2 alloc;
	int2 px = WaterMarkerPixel(WaterNormalTex, screenUV, alloc);
	if (any(alloc == 0u))
		return float2(0.5, 0.5);
	return WaterNormalTex.Load(int3(px, 0)).xy;
}

[numthreads(8, 8, 1)] void CS_WaterTrace(uint2 dtid : SV_DispatchThreadID) {
	uint2 traceDim = uint2(TraceDim.xy);
	if (any(dtid >= traceDim))
		return;

	float2 screenUV = (float2(dtid) + 0.5) * TraceDim.zw;
	float negDepth = LoadWaterNegDepth(screenUV);
	// BSWATER_SSLR_RAY marks water pixels with negative canonical NDC depth (-surfaceClip.z / surfaceClip.w).
	// Early out on all non-water pixels (~99% of frames without water cost < 0.02 ms).
	if (negDepth >= -1e-5) {
		OutWater[dtid] = 0.0;
		return;
	}

	float linearViewZ = saturate(-negDepth) * kWaterLinearDepthScale;
	if (linearViewZ <= 1.0) {
		OutWater[dtid] = 0.0;
		return;
	}

	// Reconstruct exact 3D view-space water surface position & full-FP32 NDC depth from linear view Z.
	float waterNDC = 1.0;
	float3 originVS = ReconstructWaterViewPos(screenUV, linearViewZ, waterNDC);
	if (waterNDC >= SSR::kSkyDepth) {
		OutWater[dtid] = 0.0;
		return;
	}

	// Unpack damped wave world normal written by BSWATER_SSLR_RAY (fallback cleanly to flat +Z if zero).
	float2 packedN = LoadWaterNormalXY(screenUV);
	float2 nXY = (packedN.x + packedN.y > 1e-4) ? clamp(packedN * 2.0 - 1.0, -0.85, 0.85) : float2(0.0, 0.0);
	float3 normalWS = normalize(float3(nXY.x, nXY.y, sqrt(max(1.0 - dot(nXY, nXY), 1e-4))));
	float3 normalVS = normalize(FrameBuffer::WorldToView(normalWS, false));

	float3 viewDirVS = normalize(-originVS);
	if (dot(normalVS, viewDirVS) <= 1e-4) {
		OutWater[dtid] = 0.0;
		return;
	}

	float3 rayDirVS = normalize(reflect(-viewDirVS, normalVS));
	bool physWater = WaterFlags::IsPhysicalWaterEnabled();

	// When temporal water denoise is active, cycle STBN across frames so 1-spp canopy/wave gaps converge smoothly
	// without frozen dark/gold speckle dots; when temporal is disabled, keep static blue noise (frame = 0).
	uint stbnFrame = (Control.w != 0u) ? Control.z : 0u;
	float2 noise = SSR::SampleSTBN(STBNNoise, dtid, stbnFrame);
	float startJitter = frac(noise.x + noise.y * 1.61803398875);

	SSR::RayHit hit = SSR::TraceHiZRay(HiZDepth, originVS, normalVS, rayDirVS, 0.02, startJitter, true);
	if (!hit.found) {
		OutWater[dtid] = 0.0;
		return;
	}

	float conf = hit.confidence;
	if (physWater) {
		// Reject submerged seabed hits in opaque HiZDepth while preserving shoreline rocks/hulls right at waterline
		// (incoming wave slopes can legitimately reflect low rocks slightly below crest height without hitting seabed!).
		float3 hitVS = SSR::ReconstructViewPos(hit.hitUV, hit.hitDepth);
		float hitDeltaZ = FrameBuffer::ViewToWorld(hitVS - originVS, false).z;
		conf *= smoothstep(-3.0, 3.0, hitDeltaZ);
		if (conf <= 1e-4) {
			OutWater[dtid] = 0.0;
			return;
		}
	}

	// Sample current-frame linear HDR kMain (includes sky, volumetric clouds & 3D lightning, zero lag).
	uint2 mainAlloc;
	CurrMainColor.GetDimensions(mainAlloc.x, mainAlloc.y);
	float2 mainPx = clamp(hit.hitUV * RenderDim.xy, float2(0.5, 0.5), max(RenderDim.xy, float2(1.0, 1.0)) - 0.5);
	float2 mainUV = mainPx / max(float2(mainAlloc), float2(1.0, 1.0));
	float3 radiance = SSR::SanitizeHDR(CurrMainColor.SampleLevel(LinearClamp, mainUV, 0.0).rgb);

	// Premultiplied HDR output (rgb * conf, conf).
	OutWater[dtid] = float4(radiance * conf, conf);
}

	[numthreads(8, 8, 1)] void CS_WaterDenoise(uint2 dtid : SV_DispatchThreadID)
{
	// t1 = WaterDepthTex (kSSRDepth), t3 = WaterRaw (CurrMainColor register reused cleanly),
	// t5 = PrevWaterHistory (ping-pong Frame N-1 water SSR output when Control.w != 0).
	uint2 traceDim = uint2(TraceDim.xy);
	if (any(dtid >= traceDim))
		return;

	float2 screenUV = (float2(dtid) + 0.5) * TraceDim.zw;
	float centerNegDepth = LoadWaterNegDepth(screenUV);
	if (centerNegDepth >= -1e-5) {
		OutWater[dtid] = 0.0;
		return;
	}

	float centerLinearZ = saturate(-centerNegDepth) * kWaterLinearDepthScale;
	float centerDepthM = centerLinearZ * CameraDelta.w;
	// Depth-aware bilateral Gaussian kernel (0.22 / 0.56 / 0.22) + simultaneous 3x3 Karis-compressed YCoCg/alpha
	// neighborhood moment collection for ghost-free camera-reprojected temporal stabilization (Salvi 2016 / Karis 2014).
	static const float kKernel1D[3] = { 0.22, 0.56, 0.22 };

	float3 sumColor = 0.0;
	float sumAlpha = 0.0;
	float sumWeight = 0.0;
	float3 m1 = 0.0;
	float3 m2 = 0.0;
	float mWeight = 0.0;
	float aMin = 1.0;
	float aMax = 0.0;
	bool hasAnyAlpha = false;

	[unroll] for (int dy = -1; dy <= 1; ++dy)
	{
		[unroll] for (int dx = -1; dx <= 1; ++dx)
		{
			int2 tapPx = clamp(int2(dtid) + int2(dx, dy), int2(0, 0), int2(traceDim) - 1);
			float2 tapUV = (float2(tapPx) + 0.5) * TraceDim.zw;
			float tapNegDepth = LoadWaterNegDepth(tapUV);
			// Strictly reject non-water shore pixels so filtering never bleeds shorelines.
			if (tapNegDepth >= -1e-5)
				continue;

			float tapDepthM = saturate(-tapNegDepth) * kWaterLinearDepthScale * CameraDelta.w;
			float wKernel = kKernel1D[dx + 1] * kKernel1D[dy + 1];
			float wDepth = exp(-abs(tapDepthM - centerDepthM) / max(0.05 * centerDepthM, 0.15));
			float w = (dx == 0 && dy == 0) ? wKernel : (wKernel * wDepth);

			float4 tapRaw = CurrMainColor.Load(int3(tapPx, 0));
			float tapA = saturate(tapRaw.a);
			float3 tapStraight = (tapA > 1e-4) ? (tapRaw.rgb / tapA) : 0.0;
			float3 tapComp = SSR::ToneCompress(tapStraight);

			sumColor += tapComp * (tapA * w);
			sumAlpha += tapA * w;
			sumWeight += w;

			if (wDepth > 0.35 || (dx == 0 && dy == 0)) {
				aMin = min(aMin, tapA);
				aMax = max(aMax, tapA);
				hasAnyAlpha = true;
				if (tapA > 1e-4) {
					float3 ycocg = SSR::RGBToYCoCg(tapComp);
					float mw = (dx == 0 && dy == 0) ? 1.0 : wDepth;
					m1 += ycocg * mw;
					m2 += ycocg * ycocg * mw;
					mWeight += mw;
				}
			}
		}
	}

	float avgA = (sumWeight > 1e-5) ? (sumAlpha / sumWeight) : 0.0;
	float3 avgComp = (sumAlpha > 1e-5) ? (sumColor / sumAlpha) : 0.0;

	// Ghost-free camera-reprojected temporal stabilization (Salvi 2016 YCoCg variance clipping + alpha bounds):
	// damps single-frame foliage/ripple hit-miss shimmer while tight gamma = 1.25 prevents wave/lightning trailing.
	if (Control.w != 0u && hasAnyAlpha && centerLinearZ > 1.0) {
		float waterNDC = 1.0;
		float3 originVS = ReconstructWaterViewPos(screenUV, centerLinearZ, waterNDC);
		if (waterNDC < SSR::kSkyDepth) {
			float3 originWSPrev = FrameBuffer::ViewToWorld(originVS, true) + CameraDelta.xyz;
			float4 prevClip = mul(PrevViewProj, float4(originWSPrev, 1.0));
			if (prevClip.w > 1e-5) {
				float2 prevUV = (prevClip.xy / prevClip.w) * float2(0.5, -0.5) + 0.5;
				if (all(prevUV >= 0.0) && all(prevUV <= 1.0)) {
					uint2 histAlloc;
					PrevWaterHistory.GetDimensions(histAlloc.x, histAlloc.y);
					if (all(histAlloc > 0u)) {
						float scale = max(HiZInfo.w, 1.0);
						float2 prevTraceActive = max(ceil(PrevColorInfo.zw / scale), float2(1.0, 1.0));
						float2 histUV = clamp(prevUV * prevTraceActive, float2(0.5, 0.5), prevTraceActive - 0.5) / float2(histAlloc);
						float4 prevPremult = PrevWaterHistory.SampleLevel(LinearClamp, histUV, 0.0);
						float prevA = saturate(prevPremult.a);
						float3 prevStraight = (prevA > 1e-4) ? (prevPremult.rgb / prevA) : 0.0;
						float3 prevComp = SSR::ToneCompress(prevStraight);

						float clippedA = clamp(prevA, aMin, aMax);
						float3 clippedComp = avgComp;
						if (mWeight > 1e-4) {
							float invM = rcp(mWeight);
							float3 mean = m1 * invM;
							float3 sigma = sqrt(max(0.0, m2 * invM - mean * mean));
							float3 boxMin = mean - 1.25 * sigma;
							float3 boxMax = mean + 1.25 * sigma;
							float3 prevYCoCg = clamp(SSR::RGBToYCoCg(prevComp), boxMin, boxMax);
							clippedComp = max(0.0, SSR::YCoCgToRGB(prevYCoCg));
						}

						// Responsive ~3-frame effective blend (estimate: 0.28..0.55 driven by TemporalStability).
						float currW = lerp(0.55, 0.28, saturate(FilterParams.w));
						float blendedA = lerp(clippedA, avgA, currW);
						float3 blendedPremultComp = lerp(clippedComp * clippedA, avgComp * avgA, currW);
						avgA = blendedA;
						avgComp = (blendedA > 1e-4) ? (blendedPremultComp / blendedA) : 0.0;
					}
				}
			}
		}
	}

	float3 hdr = SSR::SanitizeHDR(SSR::ToneDecompress(avgComp));
	OutWater[dtid] = float4(hdr * avgA, avgA);
}
