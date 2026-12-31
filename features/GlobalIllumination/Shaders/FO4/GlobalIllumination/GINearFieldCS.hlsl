// SPDX-License-Identifier: GPL-3.0-only
// Phase 4A Real-Time GI: Lumen-Style Near-Field Screen-Space First-Hit Diffuse Trace (0.12 m - 2.5 m)
// with seamless energy-conserving fallback to 3-cascade World-Space DDGI.
//
// Strictly uses current-frame deferred diffuse radiance (3.0 * Albedo * (Diffuse + DiffuseTiled) + Emissive)
// at PostDeferredLights so there is zero 1-frame lag, zero SSR dependency, and zero feedback loops.
// All ray lengths, biases, and thickness thresholds are defined in physical meters (1 m = 70 FO4 units).

#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "FO4/Depth.hlsli"
#include "FO4/FO4SharedData.hlsli"
#include "FO4/GBuffer.hlsli"
#include "FO4/GlobalIllumination/GIDDGICommon.hlsli"

static const float kNfUnitsPerMeter = 70.0;
static const float kNfMetersPerUnit = 1.0 / 70.0;
static const float kNfSkySentinelM = 60000.0;

cbuffer NearFieldCB : register(b0)
{
	uint4 Dims;      // xy = nfDim, zw = renderDim
	float4 InvDims;  // xy = 1 / nfDim, zw = 1 / renderDim
	float4 Params;   // x = rangeMeters, y = temporalWeight, z = scale (uint as float), w = frameIndex (uint as float)
	uint4 Flags;     // x = flags (bit0=hasTiled, bit1=historyValid, bit2=hasSharedHalfDepth), y = scaleInt, z = frameIdx, w = sharedMipLevel
};

// Duff et al. 2017 (JCGT) pole-free orthonormal basis.
void BuildONB(float3 a_n, out float3 o_t, out float3 o_b)
{
	float s = (a_n.z >= 0.0) ? 1.0 : -1.0;
	float a = -rcp(s + a_n.z);
	float k = a_n.x * a_n.y * a;
	o_t = float3(1.0 + s * a_n.x * a_n.x * a, s * k, -s * a_n.x);
	o_b = float3(k, s + a_n.y * a_n.y * a, -a_n.y);
}

// Reconstructs view-space position (FO4 units) from canonical depth and active-viewport UV [0, 1].
float3 ReconstructViewPos(float2 a_uv, float a_depth)
{
	float4 clip = float4(a_uv.x * 2.0 - 1.0, 1.0 - a_uv.y * 2.0, a_depth, 1.0);
	float4 viewH = mul(FrameBuffer::CameraProjInverse, clip);
	return viewH.xyz / max(abs(viewH.w), 1e-6);
}

uint2 NfToFullPixel(uint2 a_nfPx)
{
	uint scale = max(Flags.y, 1u);
	return min(a_nfPx * scale + (scale >> 1u), Dims.zw - 1u);
}

#ifdef CS_NF_PREPARE

Texture2D<float> CanonicalDepth : register(t0);
Texture2D<float> RawDepth : register(t1);
Texture2D<float4> GBufferAlbedo : register(t2);
Texture2D<float3> DeferredDiffuse : register(t3);
Texture2D<float3> DeferredDiffuseTiled : register(t4);
Texture2D<float4> GBufferEmissive : register(t5);
Texture2D<float4> GBufferNormal : register(t6);
Texture2D<float3> GIBounceAtlas : register(t7);
Texture2D<float2> GIVisibilityAtlas : register(t8);
Texture2D<float4> GIProbeState : register(t9);
Texture2D<float> SharedHalfDepth : register(t10);

SamplerState LinearClamp : register(s0);

RWTexture2D<float> OutNFDepth : register(u0);
RWTexture2D<float3> OutNFRadiance : register(u1);

[numthreads(8, 8, 1)] void CS_NFPrepare(uint2 a_dtid : SV_DispatchThreadID) {
	if (any(a_dtid >= Dims.xy))
		return;

	uint2 fullPx = NfToFullPixel(a_dtid);
	float depthM = kNfSkySentinelM;
	float canD = 1.0;
	if ((Flags.x & 4u) != 0u) {
		// Reuse native VB-GTAO's shared half-res linear depth pyramid (mip0 = 1/2, mip1 = 1/4, meters).
		depthM = SharedHalfDepth.Load(int3(a_dtid, int(Flags.w)));
		if (depthM >= 50000.0) {
			OutNFDepth[a_dtid] = kNfSkySentinelM;
			OutNFRadiance[a_dtid] = float3(0.0, 0.0, 0.0);
			return;
		}
		canD = CanonicalDepth.Load(int3(fullPx, 0));
		if (canD >= 0.999995) {
			OutNFDepth[a_dtid] = kNfSkySentinelM;
			OutNFRadiance[a_dtid] = float3(0.0, 0.0, 0.0);
			return;
		}
	} else {
		float rawD = RawDepth.Load(int3(fullPx, 0));
		canD = CanonicalDepth.Load(int3(fullPx, 0));
		if (canD >= 0.999995 || FO4Depth::IsFirstPerson(rawD)) {
			OutNFDepth[a_dtid] = kNfSkySentinelM;
			OutNFRadiance[a_dtid] = float3(0.0, 0.0, 0.0);
			return;
		}
	}

	float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition((float2(fullPx) + 0.5) * SharedData::BufferDim.zw);
	float3 viewPos = ReconstructViewPos(uv, canD);
	if ((Flags.x & 4u) == 0u)
		depthM = clamp(abs(viewPos.z) * kNfMetersPerUnit, 0.05, 50000.0);

	// CS_NFTrace skips origins >= 160 m with max 5 m rays, so distant geometry >= 170 m can never be hit;
	// preserve exact NFDepth for edge tests while skipping 5 GBuffer/Deferred loads + 8-probe DDGI lookup.
	if (depthM >= 170.0) {
		OutNFDepth[a_dtid] = depthM;
		OutNFRadiance[a_dtid] = float3(0.0, 0.0, 0.0);
		return;
	}

	float3 diff = max(0.0, DeferredDiffuse.Load(int3(fullPx, 0)));
	if ((Flags.x & 1u) != 0u)
		diff += max(0.0, DeferredDiffuseTiled.Load(int3(fullPx, 0)));
	float3 alb = max(0.0, GBufferAlbedo.Load(int3(fullPx, 0)).rgb);
	float3 emi = max(0.0, GBufferEmissive.Load(int3(fullPx, 0)).rgb);

	// Include converged world-space DDGI multi-bounce on shaded near-field hit surfaces (matching UE 5.6 Lumen
	// screen-probe multi-bounce radiance cache) so shadowed porch walls/floors/vines carry true indirect light
	// instead of 0-bounce black when hit by short-range screen rays.
	float3 normalVS = FO4GBuffer::DecodeViewNormal(GBufferNormal.Load(int3(fullPx, 0)).xy);
	float3 normalWS = normalize(FrameBuffer::ViewToWorld(normalVS, false));
	float3 worldAbs = FrameBuffer::ViewToWorld(viewPos, true) + FrameBuffer::CameraPosAdjust.xyz;
	float3 viewDirWS = normalize(FrameBuffer::ViewToWorld(viewPos, false));
	uint cascadeUnused;
	float3 ddgiBounce = GiSampleDDGIBounceFromTextures(
							worldAbs,
							normalWS,
							viewDirWS,
							FO4SharedData::GIProbeOrigin,
							FO4SharedData::GIProbeSpacingAndIntensity.xyz,
							FO4SharedData::GIParams.x,
							FO4SharedData::GIParams.y,
							FO4SharedData::GIParams.z,
							GIBounceAtlas,
							GIVisibilityAtlas,
							GIProbeState,
							LinearClamp,
							cascadeUnused) *
	                    FO4SharedData::GIProbeSpacingAndIntensity.w;

	// Exact FO4 deferred diffuse convention: DFLight divides diffuse by 3.0 (fo4-skyrim-shared-pitfalls #2).
	float3 rad = max(0.0, 3.0 * alb * diff + alb * ddgiBounce + emi);

	// Soft firefly shoulder (max 12.0 linear) keeps bright sunlit walls & neon vivid without single-texel spikes.
	float luma = dot(rad, float3(0.2126, 0.7152, 0.0722));
	if (luma > 8.0) {
		float compressed = 8.0 + 4.0 * ((luma - 8.0) / (luma - 8.0 + 4.0));
		rad *= compressed / max(luma, 1e-5);
	}
	rad = (any(isnan(rad)) || any(isinf(rad))) ? float3(0.0, 0.0, 0.0) : rad;

	OutNFDepth[a_dtid] = depthM;
	OutNFRadiance[a_dtid] = rad;
}

#endif

#ifdef CS_NF_TRACE

Texture2D<float> NFDepth : register(t0);
Texture2D<float3> NFRadiance : register(t1);
Texture2D<float> CanonicalDepth : register(t2);
Texture2D<float4> GBufferNormal : register(t3);

RWTexture2D<float4> OutNFRaw : register(u0);

[numthreads(8, 8, 1)] void CS_NFTrace(uint2 a_dtid : SV_DispatchThreadID) {
	if (any(a_dtid >= Dims.xy))
		return;

	float depthM = NFDepth.Load(int3(a_dtid, 0));
	// Near-field screen trace only matters within ~160 m of camera (beyond that 2.5 m is sub-pixel).
	if (depthM >= 160.0) {
		OutNFRaw[a_dtid] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	uint2 fullPx = NfToFullPixel(a_dtid);
	float canD = CanonicalDepth.Load(int3(fullPx, 0));
	if (canD >= 0.999995) {
		OutNFRaw[a_dtid] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	float2 originUV = (float2(fullPx) + 0.5) * InvDims.zw;
	float3 originVS = ReconstructViewPos(originUV, canD);
	// FO4 native sphere-map normal decode (NEVER Skyrim GBuffer::DecodeNormal!).
	float3 normalVS = FO4GBuffer::DecodeViewNormal(GBufferNormal.Load(int3(fullPx, 0)).xy);
	float3 viewDirVS = normalize(-originVS);
	if (dot(normalVS, viewDirVS) < -0.1)
		normalVS = -normalVS;

	float3 T, B;
	BuildONB(normalVS, T, B);

	float rangeM = clamp(Params.x, 1.0, 5.0);
	float nearZUnits = max(SharedData::CameraData.y, 1.0);
	float biasM = 0.045 + 0.0025 * depthM;
	float3 startVS = originVS + normalVS * (biasM * kNfUnitsPerMeter);
	// Phase P5-D (C-8): Pre-project ray origin & ray directions in clip space (48 -> 7 matrix muls/pixel!).
	float4 startClip = mul(FrameBuffer::CameraProj, float4(startVS, 1.0));

	// 6 stratified cosine-weighted hemisphere rays with spatiotemporal IGN + R2 sequence.
	static const uint kNumRays = 6u;
	static const uint kNumSteps = 8u;
	float ign = Random::InterleavedGradientNoise(float2(a_dtid), Flags.z & 63u);
	float r2 = frac(ign * 1.61803398875 + float(Flags.z & 31u) * 0.38196601125);

	float3 sumRad = float3(0.0, 0.0, 0.0);
	float sumConf = 0.0;

	[loop] for (uint r = 0u; r < kNumRays; ++r)
	{
		float u1 = frac((float(r) + ign) / float(kNumRays));
		float u2 = frac(r2 + float(r) * 0.7548776662466927);
		// Cosine-weighted hemisphere sampling: pdf = cos(theta) / PI -> Monte Carlo average directly gives E / PI!
		float sinTheta = sqrt(saturate(u1));
		float cosTheta = sqrt(saturate(1.0 - u1));
		float phi = u2 * Math::TAU;
		float sPhi, cPhi;
		sincos(phi, sPhi, cPhi);
		float3 rayDirVS = normalize(T * (sinTheta * cPhi) + B * (sinTheta * sPhi) + normalVS * cosTheta);
		float4 dirClip = mul(FrameBuffer::CameraProj, float4(rayDirVS, 0.0));

		float stepJitter = frac(ign + float(r) * 0.41421356237);
		[loop] for (uint s = 0u; s < kNumSteps; ++s)
		{
			float fracStep = (float(s) + stepJitter) / float(kNumSteps);
			// Exponential spacing packs dense steps near 0.12-0.8 m contact while reaching rangeM cleanly.
			float distM = 0.10 + (rangeM - 0.10) * pow(fracStep, 1.55);
			float distUnits = distM * kNfUnitsPerMeter;
			float sampleZ = startVS.z + rayDirVS.z * distUnits;
			if (sampleZ <= nearZUnits * 1.05)
				break;

			float4 clip = startClip + dirClip * distUnits;
			if (clip.w <= 1e-5)
				break;
			float2 ndc = clip.xy / clip.w;
			float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
			if (any(uv < 0.0) || any(uv > 1.0))
				break;

			int2 hitNfPx = clamp(int2(uv * float2(Dims.xy)), int2(0, 0), int2(Dims.xy) - 1);
			// Skip self texel so a surface never bounces onto itself.
			if (all(hitNfPx == int2(a_dtid)))
				continue;

			float hitDepthM = NFDepth.Load(int3(hitNfPx, 0));
			if (hitDepthM >= 50000.0)
				continue;

			float rayDepthM = sampleZ * kNfMetersPerUnit;
			float deltaM = rayDepthM - hitDepthM;
			// Physical-meter depth thickness prevents thin foreground silhouettes from falsely trapping distant rays.
			float thicknessM = 0.22 + 0.14 * distM;
			if (deltaM > 0.025 && deltaM < thicknessM) {
				// Reject backfacing thin surfaces (front-face dot check on hit pixel normal).
				uint2 hitFullPx = NfToFullPixel(uint2(hitNfPx));
				float3 hitNormalVS = FO4GBuffer::DecodeViewNormal(GBufferNormal.Load(int3(hitFullPx, 0)).xy);
				if (dot(hitNormalVS, -rayDirVS) < -0.15)
					continue;

				float2 edgeDist = min(uv, 1.0 - uv);
				float edgeFade = saturate(min(edgeDist.x, edgeDist.y) / 0.06);
				// Smooth far-range handoff to DDGI over [60%..100%] of rangeM (zero spatial seam).
				float rangeFade = 1.0 - smoothstep(0.60 * rangeM, rangeM, distM);
				float w = edgeFade * rangeFade;
				if (w > 1e-4) {
					float3 hitRad = NFRadiance.Load(int3(hitNfPx, 0));
					sumRad += hitRad * w;
					sumConf += w;
				}
				break;
			}
		}
	}

	float invRays = 1.0 / float(kNumRays);
	float3 outRgb = sumRad * invRays;
	float outConf = saturate(sumConf * invRays);
	OutNFRaw[a_dtid] = float4(max(0.0, outRgb), outConf);
}

#endif

#ifdef CS_NF_TEMPORAL

Texture2D<float4> NFRaw : register(t0);
Texture2D<float4> NFHistoryPrev : register(t1);
Texture2D<float> NFDepth : register(t2);
Texture2D<float> NFPrevDepth : register(t3);
Texture2D<float4> MotionVectors : register(t4);

SamplerState LinearClamp : register(s0);

RWTexture2D<float4> OutNFHistory : register(u0);

[numthreads(8, 8, 1)] void CS_NFTemporal(uint2 a_dtid : SV_DispatchThreadID) {
	if (any(a_dtid >= Dims.xy))
		return;

	float curDepthM = NFDepth.Load(int3(a_dtid, 0));
	if (curDepthM >= 160.0) {
		OutNFHistory[a_dtid] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}
	float4 raw = NFRaw.Load(int3(a_dtid, 0));
	if ((Flags.x & 2u) == 0u) {
		OutNFHistory[a_dtid] = raw;
		return;
	}

	// Depth-aware 3x3 neighborhood mean & variance (Salvi 2016 / SVGF) eliminates ghosting on light/camera changes.
	float4 m1 = raw;
	float4 m2 = raw * raw;
	float wSum = 1.0;
	float invCurDepth = rcp(max(curDepthM, 0.5));
	int2 maxPx = int2(Dims.xy) - 1;
	[unroll] for (int oy = -1; oy <= 1; ++oy)
	{
		[unroll] for (int ox = -1; ox <= 1; ++ox)
		{
			if (ox == 0 && oy == 0)
				continue;
			int2 np = clamp(int2(a_dtid) + int2(ox, oy), int2(0, 0), maxPx);
			float nd = NFDepth.Load(int3(np, 0));
			float relD = abs(nd - curDepthM) * invCurDepth;
			if (relD < 0.12) {
				float4 v = NFRaw.Load(int3(np, 0));
				m1 += v;
				m2 += v * v;
				wSum += 1.0;
			}
		}
	}
	float4 mean = m1 / wSum;
	float4 sigma = sqrt(max(0.0, m2 / wSum - mean * mean));
	float4 clampMin = max(0.0, mean - 1.5 * sigma);
	float4 clampMax = mean + 1.5 * sigma;

	uint2 fullPx = NfToFullPixel(a_dtid);
	float2 curUV = (float2(fullPx) + 0.5) * InvDims.zw;
	float2 mv = MotionVectors.Load(int3(fullPx, 0)).xy;
	float2 prevUV = curUV + mv;

	float blend = 0.0;
	float4 prevSample = raw;
	if (all(prevUV >= 0.0) && all(prevUV <= 1.0)) {
		float prevDepthM = NFPrevDepth.SampleLevel(LinearClamp, prevUV, 0.0);
		float relDepthDiff = abs(prevDepthM - curDepthM) / max(curDepthM, 0.5);
		float disocc = 1.0 - smoothstep(0.04, 0.14, relDepthDiff);
		if (disocc > 1e-3) {
			prevSample = clamp(NFHistoryPrev.SampleLevel(LinearClamp, prevUV, 0.0), clampMin, clampMax);
			blend = clamp(Params.y, 0.0, 0.94) * disocc;
		}
	}

	float4 merged = lerp(raw, prevSample, blend);
	merged = (any(isnan(merged)) || any(isinf(merged))) ? float4(0.0, 0.0, 0.0, 0.0) : float4(max(0.0, merged.rgb), saturate(merged.a));
	OutNFHistory[a_dtid] = merged;
}

#endif

#ifdef CS_NF_BILATERAL

Texture2D<float4> NFHistoryIn : register(t0);
Texture2D<float> NFDepth : register(t1);
Texture2D<float4> GBufferNormal : register(t2);

RWTexture2D<float4> OutNFResolved : register(u0);

[numthreads(8, 8, 1)] void CS_NFBilateral(uint2 a_dtid : SV_DispatchThreadID) {
	if (any(a_dtid >= Dims.xy))
		return;

	float d0 = NFDepth.Load(int3(a_dtid, 0));
	if (d0 >= 160.0) {
		OutNFResolved[a_dtid] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}
	float4 c0 = NFHistoryIn.Load(int3(a_dtid, 0));

	float3 n0 = FO4GBuffer::DecodeViewNormal(GBufferNormal.Load(int3(NfToFullPixel(a_dtid), 0)).xy);
	float depthSigma = max(0.08 * d0, 0.14);  // Physical-meter depth stopping scale

	static const float kGauss[3] = { 0.25, 0.5, 0.25 };
	float4 sum = c0 * 0.25;
	float wSum = 0.25;
	int2 maxPx = int2(Dims.xy) - 1;

	// Edge-preserving 3x3 A-Trous (stride 2) bilateral filter for smooth noise-free near-field color bleed.
	[unroll] for (int oy = -1; oy <= 1; ++oy)
	{
		[unroll] for (int ox = -1; ox <= 1; ++ox)
		{
			if (ox == 0 && oy == 0)
				continue;
			int2 np = clamp(int2(a_dtid) + int2(ox * 2, oy * 2), int2(0, 0), maxPx);
			float d1 = NFDepth.Load(int3(np, 0));
			if (d1 >= 160.0)
				continue;
			float3 n1 = FO4GBuffer::DecodeViewNormal(GBufferNormal.Load(int3(NfToFullPixel(uint2(np)), 0)).xy);
			float wDepth = exp(-abs(d1 - d0) / depthSigma);
			float wNorm = pow(saturate(dot(n0, n1)), 12.0);
			float w = kGauss[ox + 1] * kGauss[oy + 1] * wDepth * wNorm;
			if (w > 1e-5) {
				sum += NFHistoryIn.Load(int3(np, 0)) * w;
				wSum += w;
			}
		}
	}

	float4 res = sum / max(wSum, 1e-5);
	OutNFResolved[a_dtid] = float4(max(0.0, res.rgb), saturate(res.a));
}

#endif
