// SPDX-License-Identifier: GPL-3.0-only
// Native FO4 32-bit Visibility Bitmask GTAO + Bent Normal + Shared Half-Res Linear Depth Pyramid.
//
// References:
// - Therrien & Levesque (2023), "Screen Space Indirect Lighting with Visibility Bitmask" (cosine-mapped 32-bit sectors + finite thickness)
// - Jimenez et al. (SIGGRAPH 2016), "Practical Realtime Strategies for Accurate Indirect Occlusion" (slice projection weighting + MultiBounceAO)
// - Salvi (GDC 2016), Temporal neighborhood variance clamping (zero-extra-pass TGSM implementation)
// - UE 5.6 Engine/Shaders/Private/Lumen/LumenScreenSpaceBentNormal.{usf,ush} (Bent Normal packing & cone-cone specular occlusion)
//
// FO4 native contracts enforced (fo4-skyrim-shared-pitfalls):
// - Reads native RT::kGBufferNormal via FO4GBuffer::DecodeViewNormal (+ FO4Hair::AmbientNormal for hair pixels)
// - Reconstructs Upscaling Custom / Dynamic Resolution UV via FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition
// - Excludes FO4 first-person segmented depth (FO4Depth::IsFirstPerson) from world depth pyramid to prevent weapon halos
// - All radii, thickness, biases, and bilateral depth stops are expressed in physical meters (1 m = 70 FO4 units).

#include "Common/FastMath.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "FO4/Depth.hlsli"
#include "FO4/FO4SharedData.hlsli"
#include "FO4/GBuffer.hlsli"
#include "FO4/HairSpecular/Lighting.hlsli"

static const float kVbaoUnitsPerMeter = 70.0;
static const float kVbaoMetersPerUnit = 1.0 / 70.0;
static const float kVbaoSkySentinelM = 60000.0;

cbuffer VBAOCB : register(b0)
{
	uint4 RenderAndHalfDim;           // xy = renderDim, zw = halfDim
	uint4 WorkDimAndFlags;            // xy = workDim, z = frameIndex, w = flags (b0=histValid, b1=halfRes, b2=temporal, b3=spatial)
	float4 InvRenderAndWorkDim;       // xy = 1/renderDim, zw = 1/workDim
	float4 RadiusThicknessPowerBent;  // x = radiusM, y = thicknessM, z = aoPower, w = bentStrength
	float4 SampleTemporalFade;        // x = numSlices, y = numStepsPerSide, z = temporalWeight, w = fadeFarM
	float4 DisocclusionParams;        // x = fadeNearM, y = depthDisoccRel, z = normalDisoccCos, w = reserved
};

float2 PixelToViewportUV(uint2 a_fullPx)
{
	return FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition((float2(a_fullPx) + 0.5) * SharedData::BufferDim.zw);
}

float3 ReconstructViewPosUnits(float2 a_uv, float a_canonicalDepth)
{
	float2 ndc = a_uv * float2(2.0, -2.0) + float2(-1.0, 1.0);
	float4 viewH = mul(FrameBuffer::CameraProjInverse, float4(ndc, a_canonicalDepth, 1.0));
	return viewH.xyz / max(abs(viewH.w), 1e-6);
}

float LoadLinearDepthM(Texture2D<float> a_canonicalDepth, Texture2D<float> a_rawDepth, uint2 a_fullPx)
{
	a_fullPx = min(a_fullPx, RenderAndHalfDim.xy - 1u);
	float rawD = a_rawDepth.Load(int3(a_fullPx, 0));
	float canD = a_canonicalDepth.Load(int3(a_fullPx, 0));
	if (canD >= 0.999995 || FO4Depth::IsFirstPerson(rawD))
		return kVbaoSkySentinelM;
	float viewZ = abs(SharedData::GetScreenDepth(canD));
	return clamp(viewZ * kVbaoMetersPerUnit, 0.05, 50000.0);
}

// Robust 2x2 trimmed-mean depth filter: drops sky sentinels, then trims min & max when 3-4 taps are valid.
// Prevents thin railings/foliage from inflating into dark halos at higher mips while preserving solid edges.
float FilterDepth2x2(float d0, float d1, float d2, float d3)
{
	float vals[4] = { d0, d1, d2, d3 };
	float sum = 0.0;
	float minV = kVbaoSkySentinelM;
	float maxV = 0.0;
	uint count = 0u;
	[unroll] for (uint i = 0u; i < 4u; ++i)
	{
		if (vals[i] < 50000.0) {
			sum += vals[i];
			minV = min(minV, vals[i]);
			maxV = max(maxV, vals[i]);
			++count;
		}
	}
	if (count == 0u)
		return kVbaoSkySentinelM;
	if (count == 1u)
		return sum;
	if (count == 2u)
		return sum * 0.5;
	if (count == 3u)
		return sum - minV - maxV;
	return (sum - minV - maxV) * 0.5;
}

float3 DecodeNativeViewNormal(Texture2D<float2> a_gbufNormal, Texture2D<float4> a_gbufMaterial, uint2 a_fullPx, float3 a_viewPosUnits)
{
	float3 normalVS = FO4GBuffer::DecodeViewNormal(a_gbufNormal.Load(int3(a_fullPx, 0)));
	float4 material = a_gbufMaterial.Load(int3(a_fullPx, 0));
	[branch] if (FO4Hair::IsPixel(material.w))
	{
		normalVS = FO4Hair::AmbientNormal(FO4Hair::Tangent(material), a_viewPosUnits);
	}
	float lenSq = dot(normalVS, normalVS);
	return (lenSq > 1e-6) ? (normalVS * rsqrt(lenSq)) : float3(0.0, 0.0, -1.0);
}

//=============================================================================
// Pass 1: Single-Pass 5-Mip Half-Resolution Linear Depth Pyramid (in meters)
// Shared by VB-GTAO (Pass 2) and GlobalIllumination::GINearFieldCS (mip0/mip1).
//=============================================================================
#ifdef CS_VBAO_DEPTH_PYRAMID

Texture2D<float> CanonicalDepth : register(t0);
Texture2D<float> RawDepth : register(t1);

RWTexture2D<float> OutDepthMip0 : register(u0);
RWTexture2D<float> OutDepthMip1 : register(u1);
RWTexture2D<float> OutDepthMip2 : register(u2);
RWTexture2D<float> OutDepthMip3 : register(u3);
RWTexture2D<float> OutDepthMip4 : register(u4);

groupshared float gsDepth[16][16];

[numthreads(16, 16, 1)] void CS_VBAODepthPyramid(uint2 a_dtid : SV_DispatchThreadID, uint2 a_gtid : SV_GroupThreadID, uint2 a_gid : SV_GroupID) {
	uint2 halfDim = RenderAndHalfDim.zw;
	float dMip0 = kVbaoSkySentinelM;

	if (all(a_dtid < halfDim)) {
		uint2 basePx = a_dtid * 2u;
		float d00 = LoadLinearDepthM(CanonicalDepth, RawDepth, basePx + uint2(0u, 0u));
		float d10 = LoadLinearDepthM(CanonicalDepth, RawDepth, basePx + uint2(1u, 0u));
		float d01 = LoadLinearDepthM(CanonicalDepth, RawDepth, basePx + uint2(0u, 1u));
		float d11 = LoadLinearDepthM(CanonicalDepth, RawDepth, basePx + uint2(1u, 1u));
		dMip0 = FilterDepth2x2(d00, d10, d01, d11);
		OutDepthMip0[a_dtid] = dMip0;
	}

	gsDepth[a_gtid.y][a_gtid.x] = dMip0;
	GroupMemoryBarrierWithGroupSync();

	// Mip 1 (1/4 render res)
	if (((a_gtid.x | a_gtid.y) & 1u) == 0u) {
		float v = FilterDepth2x2(
			gsDepth[a_gtid.y][a_gtid.x],
			gsDepth[a_gtid.y][a_gtid.x + 1u],
			gsDepth[a_gtid.y + 1u][a_gtid.x],
			gsDepth[a_gtid.y + 1u][a_gtid.x + 1u]);
		gsDepth[a_gtid.y][a_gtid.x] = v;
		uint2 p = a_dtid >> 1u;
		uint2 dim1 = max(uint2(1u, 1u), halfDim >> 1u);
		if (all(p < dim1))
			OutDepthMip1[p] = v;
	}
	GroupMemoryBarrierWithGroupSync();

	// Mip 2 (1/8 render res)
	if (((a_gtid.x | a_gtid.y) & 3u) == 0u) {
		float v = FilterDepth2x2(
			gsDepth[a_gtid.y][a_gtid.x],
			gsDepth[a_gtid.y][a_gtid.x + 2u],
			gsDepth[a_gtid.y + 2u][a_gtid.x],
			gsDepth[a_gtid.y + 2u][a_gtid.x + 2u]);
		gsDepth[a_gtid.y][a_gtid.x] = v;
		uint2 p = a_dtid >> 2u;
		uint2 dim2 = max(uint2(1u, 1u), halfDim >> 2u);
		if (all(p < dim2))
			OutDepthMip2[p] = v;
	}
	GroupMemoryBarrierWithGroupSync();

	// Mip 3 (1/16 render res)
	if (((a_gtid.x | a_gtid.y) & 7u) == 0u) {
		float v = FilterDepth2x2(
			gsDepth[a_gtid.y][a_gtid.x],
			gsDepth[a_gtid.y][a_gtid.x + 4u],
			gsDepth[a_gtid.y + 4u][a_gtid.x],
			gsDepth[a_gtid.y + 4u][a_gtid.x + 4u]);
		gsDepth[a_gtid.y][a_gtid.x] = v;
		uint2 p = a_dtid >> 3u;
		uint2 dim3 = max(uint2(1u, 1u), halfDim >> 3u);
		if (all(p < dim3))
			OutDepthMip3[p] = v;
	}
	GroupMemoryBarrierWithGroupSync();

	// Mip 4 (1/32 render res)
	if (a_gtid.x == 0u && a_gtid.y == 0u) {
		float v = FilterDepth2x2(
			gsDepth[0][0],
			gsDepth[0][8],
			gsDepth[8][0],
			gsDepth[8][8]);
		uint2 p = a_gid;
		uint2 dim4 = max(uint2(1u, 1u), halfDim >> 4u);
		if (all(p < dim4))
			OutDepthMip4[p] = v;
	}
}

#endif

//=============================================================================
// Pass 2: 32-bit Visibility Bitmask GTAO + Analytic Bent Normal + TGSM Temporal
// Outputs World-Space unit Bent Normal (.xyz) + Scalar Visibility (.w).
//=============================================================================
#ifdef CS_VBAO_TRACE

Texture2D<float> DepthPyramid : register(t0);
Texture2D<float> CanonicalDepth : register(t1);
Texture2D<float> RawDepth : register(t2);
Texture2D<float2> GBufferNormal : register(t3);
Texture2D<float4> GBufferMaterial : register(t4);
Texture2D<float4> MotionVectors : register(t5);
Texture2D<float4> HistoryPrev : register(t6);
Texture2D<float> PrevDepth : register(t7);

SamplerState PointClamp : register(s0);
SamplerState LinearClamp : register(s1);

RWTexture2D<float4> OutHistory : register(u0);

groupshared float4 gsUVToView;     // xy = uvMul, zw = uvAdd
groupshared float4 gsRaw[16][16];  // xyz = rawBentNormalWS, w = rawVisibility
groupshared float gsDepthM[16][16];

// Safe 32-bit range mask avoiding HLSL undefined (1u << 32u) wrap.
uint MakeSectorBitmask(uint a_firstBit, uint a_bitCount)
{
	if (a_bitCount == 0u || a_firstBit >= 32u)
		return 0u;
	uint count = min(a_bitCount, 32u - a_firstBit);
	uint bits = (count >= 32u) ? 0xFFFFFFFFu : ((1u << count) - 1u);
	return bits << a_firstBit;
}

// 8-chunk cosine-weighted Bent Normal integration directly from 32-bit unoccluded bitmask.
// Because bits are mapped via inverse-CDF u = 0.5 + 0.5 * sin(theta_local), each bit carries equal
// cosine-weighted solid angle; 8x 4-bit chunks yield exact unoccluded mean direction in ~16 ALU ops.
void AccumulateBentFromBitmask(uint a_unoccMask, out float o_wN, out float o_wT)
{
	static const float kSin[8] = { -0.875, -0.625, -0.375, -0.125, 0.125, 0.375, 0.625, 0.875 };
	static const float kCos[8] = { 0.4841229, 0.7806247, 0.9270248, 0.9921567, 0.9921567, 0.9270248, 0.7806247, 0.4841229 };

	o_wN = 0.0;
	o_wT = 0.0;
	[unroll] for (uint g = 0u; g < 8u; ++g)
	{
		float c = float(countbits((a_unoccMask >> (g * 4u)) & 0xFu));
		o_wN += c * kCos[g];
		o_wT += c * kSin[g];
	}
}

[numthreads(16, 16, 1)] void CS_VBAOTrace(uint2 a_dtid : SV_DispatchThreadID, uint2 a_gtid : SV_GroupThreadID) {
	// Compute exact jitter-inclusive UV -> ViewRay linear transform once per threadgroup.
	if (a_gtid.x == 0u && a_gtid.y == 0u) {
		float4 vTL = mul(FrameBuffer::CameraProjInverse, float4(-1.0, 1.0, 0.5, 1.0));
		float4 vBR = mul(FrameBuffer::CameraProjInverse, float4(1.0, -1.0, 0.5, 1.0));
		float2 rayTL = vTL.xy / max(abs(vTL.z), 1e-6);
		float2 rayBR = vBR.xy / max(abs(vBR.z), 1e-6);
		gsUVToView = float4(rayBR - rayTL, rayTL);
	}
	GroupMemoryBarrierWithGroupSync();

	const uint2 renderDim = RenderAndHalfDim.xy;
	const uint2 workDim = WorkDimAndFlags.xy;
	const uint frameIdx = WorkDimAndFlags.z;
	const uint flags = WorkDimAndFlags.w;
	const bool halfRes = (flags & 2u) != 0u;
	const bool inBounds = all(a_dtid < workDim);

	float4 rawOut = float4(0.0, 0.0, 1.0, 1.0);
	float centerDepthM = kVbaoSkySentinelM;
	uint2 fullPx = uint2(0u, 0u);
	float2 centerUV = float2(0.0, 0.0);
	float3 centerViewUnits = float3(0.0, 0.0, 1.0);
	float3 normalWS = float3(0.0, 0.0, 1.0);
	bool validPixel = false;

	if (inBounds) {
		// Exact alignment: work pixel w maps to full-res pixel w*2 (when halfRes) or w (when fullRes).
		fullPx = halfRes ? min(a_dtid * 2u, renderDim - 1u) : a_dtid;
		float rawD = RawDepth.Load(int3(fullPx, 0));
		float canD = CanonicalDepth.Load(int3(fullPx, 0));

		if (canD < 0.999995 && !FO4Depth::IsFirstPerson(rawD)) {
			centerUV = PixelToViewportUV(fullPx);
			centerViewUnits = ReconstructViewPosUnits(centerUV, canD);
			centerDepthM = clamp(abs(centerViewUnits.z) * kVbaoMetersPerUnit, 0.05, 50000.0);

			float3 normalVS = DecodeNativeViewNormal(GBufferNormal, GBufferMaterial, fullPx, centerViewUnits);
			float3 viewPosM = centerViewUnits * kVbaoMetersPerUnit;
			float3 V = normalize(-viewPosM);
			// Ensure normal faces camera hemisphere so bitmask slice projection stays well-posed at silhouettes.
			if (dot(normalVS, V) < 0.0)
				normalVS = normalize(normalVS - V * (dot(normalVS, V) - 0.02));
			normalWS = normalize(FrameBuffer::ViewToWorld(normalVS, false));
			validPixel = true;

			float fadeNearM = DisocclusionParams.x;
			float fadeFarM = SampleTemporalFade.w;
			float depthFade = 1.0 - smoothstep(fadeNearM, max(fadeFarM, fadeNearM + 1.0), centerDepthM);

			if (depthFade > 1e-3) {
				float2 uvMul = gsUVToView.xy;
				float2 uvAdd = gsUVToView.zw;

				float radiusM = max(RadiusThicknessPowerBent.x, 0.10);
				float baseThicknessM = max(RadiusThicknessPowerBent.y, 0.03);
				float effThicknessM = min(baseThicknessM * (1.0 + 0.05 * centerDepthM), radiusM * 0.85);
				float aoPower = max(RadiusThicknessPowerBent.z, 0.10);
				float bentStrength = saturate(RadiusThicknessPowerBent.w);

				uint numSlices = clamp(uint(SampleTemporalFade.x + 0.5), 1u, 8u);
				uint numSteps = clamp(uint(SampleTemporalFade.y + 0.5), 2u, 16u);

				// Physical-meter radius projected to normalized viewport UV & work pixels (resolution-invariant!).
				float screenRadiusUV = radiusM / max(centerDepthM * abs(uvMul.x), 1e-4);
				float maxRadiusPx = clamp(screenRadiusUV * float(workDim.x), 2.5, min(float(workDim.x) * 0.12, 220.0));
				float2 pxToUV = float2(1.0, 1.0) / float2(workDim);
				float halfResMipBias = halfRes ? 0.0 : -1.0;

				// Tiny physical normal bias (8 mm + 0.15% depth) prevents planar depth-quantization self-occlusion.
				float3 P = viewPosM + normalVS * (0.008 + 0.0015 * centerDepthM);
				float radiusSq = radiusM * radiusM;
				float invFalloffSpan = rcp(0.40 * radiusM);

				float ign = Random::InterleavedGradientNoise(float2(a_dtid), frameIdx & 63u);
				float2 r2 = Random::R2Sequence(float(frameIdx & 63u), float2(ign, frac(ign * 1.61803398875)));

				float visSum = 0.0;
				float weightSum = 0.0;
				float3 bentSumVS = float3(0.0, 0.0, 0.0);

				[loop] for (uint s = 0u; s < numSlices; ++s)
				{
					float phi = (Math::PI / float(numSlices)) * (float(s) + r2.x);
					float sPhi, cPhi;
					sincos(phi, sPhi, cPhi);

					// Screen +Y points downward -> View Space -Y.
					float2 screenDir = float2(cPhi, sPhi);
					float3 sliceDirVS = float3(cPhi, -sPhi, 0.0);
					float3 orthoDir = cross(sliceDirVS, V);
					float orthoLenSq = dot(orthoDir, orthoDir);
					if (orthoLenSq < 1e-6)
						continue;
					float3 planeNormal = orthoDir * rsqrt(orthoLenSq);
					float3 sliceT = normalize(cross(V, planeNormal));

					// Project surface normal onto slice plane (T, V).
					float3 projN = normalVS - planeNormal * dot(normalVS, planeNormal);
					float projLen = length(projN);
					if (projLen < 1e-4)
						continue;
					float3 projNUnit = projN / projLen;

					float cosGamma = clamp(dot(projNUnit, V), 0.0, 1.0);
					float sinGamma = dot(projNUnit, sliceT);
					float gamma = ((sinGamma >= 0.0) ? 1.0 : -1.0) * FastMath::ACos(cosGamma);
					float3 Tproj = cross(projNUnit, planeNormal);

					uint bitmask = 0u;
					float stepNoise = frac(r2.y + float(s) * 0.61803398875);

					[unroll] for (int sideIdx = 0; sideIdx < 2; ++sideIdx)
					{
						float side = (sideIdx == 0) ? 1.0 : -1.0;
						float2 stepDirUV = screenDir * side * pxToUV;

						[loop] for (uint k = 0u; k < numSteps; ++k)
						{
							float fracStep = (float(k) + stepNoise) / float(numSteps);
							float stepPx = max(1.0, fracStep * fracStep * maxRadiusPx);
							float2 sampleUV = centerUV + stepDirUV * stepPx;
							if (any(sampleUV <= 0.0) || any(sampleUV >= 1.0))
								break;

							float mipLevel = clamp(floor(log2(max(stepPx, 1.0)) - 1.25 + halfResMipBias), 0.0, 4.0);
							float sampleDepthM = DepthPyramid.SampleLevel(PointClamp, sampleUV, mipLevel);
							if (sampleDepthM >= 50000.0)
								continue;

							float3 Sfront = float3((sampleUV * uvMul + uvAdd) * sampleDepthM, sampleDepthM);
							float3 dFront = Sfront - P;
							float distSq = dot(dFront, dFront);
							if (distSq < 1e-6 || distSq >= radiusSq)
								continue;

							float dist = sqrt(distSq);
							float falloff = saturate((radiusM - dist) * invFalloffSpan);

							// Finite-thickness back point along -V (away from camera) eliminates foreground halos.
							float3 Sback = Sfront - V * effThicknessM;
							float3 dBack = Sback - P;
							float backInvLen = rsqrt(max(dot(dBack, dBack), 1e-6));

							float thetaF = side * FastMath::ACos(clamp(dot(dFront / dist, V), -1.0, 1.0));
							float thetaB = side * FastMath::ACos(clamp(dot(dBack * backInvLen, V), -1.0, 1.0));

							float localF = clamp(thetaF - gamma, -Math::HALF_PI, Math::HALF_PI);
							float localB = clamp(thetaB - gamma, -Math::HALF_PI, Math::HALF_PI);

							// Cosine importance mapping u(theta) = 0.5 + 0.5 * sin(theta): each bit = equal cosine solid angle.
							float uF = 0.5 + 0.5 * sin(localF);
							float uB = 0.5 + 0.5 * sin(localB);
							float uLow = min(uF, uB);
							float uHigh = max(uF, uB);

							// Smooth physical distance attenuation toward the outer horizon edge.
							if (side > 0.0)
								uLow = lerp(uHigh, uLow, falloff);
							else
								uHigh = lerp(uLow, uHigh, falloff);

							uint firstBit = uint(clamp(floor(uLow * 32.0 + 0.5), 0.0, 32.0));
							uint lastBit = uint(clamp(floor(uHigh * 32.0 + 0.5), 0.0, 32.0));
							if (lastBit > firstBit)
								bitmask |= MakeSectorBitmask(firstBit, lastBit - firstBit);
						}
					}

					float sliceVis = 1.0 - float(countbits(bitmask)) * (1.0 / 32.0);
					float wN, wT;
					AccumulateBentFromBitmask(~bitmask, wN, wT);

					visSum += projLen * sliceVis;
					weightSum += projLen;
					// Keep normal component along full 3D normalVS so flat unoccluded surfaces stay bias-free.
					bentSumVS += projLen * (wN * normalVS + wT * Tproj);
				}

				float rawVis = (weightSum > 1e-4) ? saturate(visSum / weightSum) : 1.0;
				rawVis = lerp(1.0, pow(rawVis, aoPower), depthFade);

				float bentLenSq = dot(bentSumVS, bentSumVS);
				float3 rawBentVS = (bentLenSq > 1e-6) ? (bentSumVS * rsqrt(bentLenSq)) : normalVS;
				rawBentVS = normalize(lerp(normalVS, rawBentVS, bentStrength * depthFade));
				float3 rawBentWS = normalize(FrameBuffer::ViewToWorld(rawBentVS, false));
				rawOut = float4(rawBentWS, rawVis);
			} else {
				rawOut = float4(normalWS, 1.0);
			}
		}
	}

	// Store raw trace result in TGSM for zero-extra-pass 3x3 depth-aware neighborhood variance clamping.
	gsRaw[a_gtid.y][a_gtid.x] = rawOut;
	gsDepthM[a_gtid.y][a_gtid.x] = centerDepthM;
	GroupMemoryBarrierWithGroupSync();

	if (!inBounds)
		return;

	float4 finalOut = rawOut;
	const bool historyValid = (flags & 1u) != 0u;
	const bool enableTemporal = (flags & 4u) != 0u;

	if (validPixel && historyValid && enableTemporal) {
		float4 m1 = rawOut;
		float4 m2 = rawOut * rawOut;
		float wSum = 1.0;
		float depthTol = max(DisocclusionParams.y, 0.04);

		[unroll] for (int oy = -1; oy <= 1; ++oy)
		{
			[unroll] for (int ox = -1; ox <= 1; ++ox)
			{
				if (ox == 0 && oy == 0)
					continue;
				int2 nIdx = clamp(int2(a_gtid) + int2(ox, oy), int2(0, 0), int2(15, 15));
				float nd = gsDepthM[nIdx.y][nIdx.x];
				if (nd < 50000.0 && abs(nd - centerDepthM) / max(centerDepthM, 0.5) < depthTol) {
					float4 nv = gsRaw[nIdx.y][nIdx.x];
					m1 += nv;
					m2 += nv * nv;
					wSum += 1.0;
				}
			}
		}

		float4 mean = m1 / wSum;
		float4 sigma = sqrt(max(0.0, m2 / wSum - mean * mean));
		float4 clampMin = mean - 1.5 * sigma;
		float4 clampMax = mean + 1.5 * sigma;

		float2 mv = MotionVectors.Load(int3(fullPx, 0)).xy;
		float2 prevUV = centerUV + mv;

		if (all(prevUV >= 0.0) && all(prevUV <= 1.0)) {
			// Exact motion-reprojected previous-frame view depth via PerFrame::CameraPreviousViewProjUnjittered.w.
			float3 worldRelCurr = mul(FrameBuffer::CameraViewInverse, float4(centerViewUnits, 1.0)).xyz;
			float3 worldRelPrev = worldRelCurr + (FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz);
			float4 prevClip = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(worldRelPrev, 1.0));
			float expectedPrevDepthM = abs(prevClip.w) * kVbaoMetersPerUnit;

			float prevDepthM = PrevDepth.SampleLevel(LinearClamp, prevUV, 0.0);
			float relDiff = abs(prevDepthM - expectedPrevDepthM) / max(expectedPrevDepthM, 0.5);
			float disocc = 1.0 - smoothstep(depthTol * 0.45, depthTol * 1.25, relDiff);

			if (disocc > 1e-3) {
				float4 prevHist = HistoryPrev.SampleLevel(LinearClamp, prevUV, 0.0);
				// Reject history bent normals that disagree strongly with current surface hemisphere.
				float nDot = dot(prevHist.xyz, normalWS);
				float normalAccept = smoothstep(-0.15, max(DisocclusionParams.z, 0.15), nDot);
				float blend = clamp(SampleTemporalFade.z, 0.0, 0.92) * disocc * normalAccept;

				prevHist = clamp(prevHist, clampMin, clampMax);
				finalOut = lerp(rawOut, prevHist, blend);
				float bLenSq = dot(finalOut.xyz, finalOut.xyz);
				finalOut.xyz = (bLenSq > 1e-6) ? (finalOut.xyz * rsqrt(bLenSq)) : normalWS;
				finalOut.w = saturate(finalOut.w);
			}
		}
	}

	if (any(isnan(finalOut)) || any(isinf(finalOut)))
		finalOut = float4(normalWS, 1.0);

	OutHistory[a_dtid] = finalOut;
}

#endif

//=============================================================================
// Pass 3: Depth + Normal Bilateral Joint Upsample -> Full-Res BentNormal + AO
// Output format R8G8B8A8_UNORM: .rgb = unitBentNormalWS * 0.5 + 0.5, .a = visibility.
//=============================================================================
#ifdef CS_VBAO_UPSAMPLE

Texture2D<float4> WorkHistory : register(t0);
Texture2D<float> DepthPyramid : register(t1);
Texture2D<float> CanonicalDepth : register(t2);
Texture2D<float> RawDepth : register(t3);
Texture2D<float2> GBufferNormal : register(t4);
Texture2D<float4> GBufferMaterial : register(t5);

RWTexture2D<unorm float4> OutBentNormalAO : register(u0);

// Phase P5-D (C-8): 5x5 half-res cooperative TGSM tile cache (800 B).
// Each 8x8 full-res threadgroup touches only a 5x5 = 25 half-res work footprint,
// cutting 1,024 global loads + 256 DecodeViewNormal ops per tile down to 100 loads + 25 decodes (10.2x!).
groupshared float4 gsWorkVal[25];
groupshared float gsWorkDepthM[25];
groupshared float3 gsWorkNormalVS[25];

[numthreads(8, 8, 1)] void CS_VBAOUpsample(uint2 a_dtid : SV_DispatchThreadID, uint2 a_gtid : SV_GroupThreadID, uint2 a_gid : SV_GroupID, uint a_gidx : SV_GroupIndex) {
	const uint2 renderDim = RenderAndHalfDim.xy;
	const uint flags = WorkDimAndFlags.w;
	const bool halfRes = (flags & 2u) != 0u;
	const bool enableSpatial = (flags & 8u) != 0u;
	const int2 maxWork = int2(WorkDimAndFlags.xy) - 1;

	if (halfRes) {
		if (a_gidx < 25u) {
			int2 lxy = int2(a_gidx % 5u, a_gidx / 5u);
			int2 wp = clamp(int2(a_gid * 4u) + lxy, int2(0, 0), maxWork);
			uint2 sampleFullPx = min(uint2(wp) * 2u, renderDim - 1u);

			gsWorkVal[a_gidx] = WorkHistory.Load(int3(wp, 0));
			float sRawD = RawDepth.Load(int3(sampleFullPx, 0));
			float sCanD = CanonicalDepth.Load(int3(sampleFullPx, 0));
			if (sCanD >= 0.999995 || FO4Depth::IsFirstPerson(sRawD)) {
				gsWorkDepthM[a_gidx] = -1.0;
				gsWorkNormalVS[a_gidx] = float3(0.0, 0.0, -1.0);
			} else {
				gsWorkDepthM[a_gidx] = clamp(abs(SharedData::GetScreenDepth(sCanD)) * kVbaoMetersPerUnit, 0.05, 50000.0);
				gsWorkNormalVS[a_gidx] = FO4GBuffer::DecodeViewNormal(GBufferNormal.Load(int3(sampleFullPx, 0)));
			}
		}
		GroupMemoryBarrierWithGroupSync();
	}

	if (any(a_dtid >= renderDim))
		return;

	float canD = CanonicalDepth.Load(int3(a_dtid, 0));
	// Pure sky early-out before ReconstructViewPosUnits / GBufferNormal / GBufferMaterial loads.
	if (canD >= 0.999995) {
		OutBentNormalAO[a_dtid] = float4(0.5, 0.5, 1.0, 1.0);
		return;
	}

	float rawD = RawDepth.Load(int3(a_dtid, 0));
	float2 uv = PixelToViewportUV(a_dtid);
	float3 viewPosUnits = ReconstructViewPosUnits(uv, canD);
	float3 normalVS = DecodeNativeViewNormal(GBufferNormal, GBufferMaterial, a_dtid, viewPosUnits);
	float3 normalWS = normalize(FrameBuffer::ViewToWorld(normalVS, false));

	// First-person weapon/hands remain completely unoccluded (prevents weapon black shadows/halos).
	if (FO4Depth::IsFirstPerson(rawD)) {
		OutBentNormalAO[a_dtid] = float4(normalWS * 0.5 + 0.5, 1.0);
		return;
	}

	float currDepthM = clamp(abs(SharedData::GetScreenDepth(canD)) * kVbaoMetersPerUnit, 0.05, 50000.0);
	float invDepthSigma = rcp(max(0.05 * currDepthM, 0.06));

	float3 sumBent = float3(0.0, 0.0, 0.0);
	float sumVis = 0.0;
	float sumW = 0.0;

	if (halfRes) {
		uint2 localBase = a_gtid >> 1u;
		float2 fracW = frac(float2(a_dtid) * 0.5);
		// Tight 2x2 bilinear footprint or slightly softer spatial kernel (100% from 5x5 TGSM!).
		float wX[2] = { enableSpatial ? lerp(1.0 - fracW.x, 0.5, 0.35) : (1.0 - fracW.x),
			enableSpatial ? lerp(fracW.x, 0.5, 0.35) : fracW.x };
		float wY[2] = { enableSpatial ? lerp(1.0 - fracW.y, 0.5, 0.35) : (1.0 - fracW.y),
			enableSpatial ? lerp(fracW.y, 0.5, 0.35) : fracW.y };

		[unroll] for (uint oy = 0u; oy <= 1u; ++oy)
		{
			uint rowBase = (localBase.y + oy) * 5u;
			[unroll] for (uint ox = 0u; ox <= 1u; ++ox)
			{
				uint lidx = rowBase + (localBase.x + ox);
				float sDepthM = gsWorkDepthM[lidx];
				if (sDepthM < 0.0)
					continue;

				float3 sNormalVS = gsWorkNormalVS[lidx];
				float wSpatial = wX[ox] * wY[oy];
				float wDepth = exp(-abs(sDepthM - currDepthM) * invDepthSigma);
				float wNorm = pow(saturate(dot(normalVS, sNormalVS)), 8.0);
				float w = wSpatial * wDepth * wNorm;

				if (w > 1e-5) {
					float4 sampleVal = gsWorkVal[lidx];
					sumBent += sampleVal.xyz * w;
					sumVis += sampleVal.w * w;
					sumW += w;
				}
			}
		}
	} else {
		float4 centerVal = WorkHistory.Load(int3(a_dtid, 0));
		sumBent = centerVal.xyz;
		sumVis = centerVal.w;
		sumW = 1.0;

		if (enableSpatial) {
			static const int2 kCross[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
			[unroll] for (uint i = 0u; i < 4u; ++i)
			{
				int2 sp = clamp(int2(a_dtid) + kCross[i], int2(0, 0), maxWork);
				float sRawD = RawDepth.Load(int3(sp, 0));
				float sCanD = CanonicalDepth.Load(int3(sp, 0));
				if (sCanD >= 0.999995 || FO4Depth::IsFirstPerson(sRawD))
					continue;

				float sDepthM = clamp(abs(SharedData::GetScreenDepth(sCanD)) * kVbaoMetersPerUnit, 0.05, 50000.0);
				float3 sNormalVS = FO4GBuffer::DecodeViewNormal(GBufferNormal.Load(int3(sp, 0)));

				float wDepth = exp(-abs(sDepthM - currDepthM) * invDepthSigma);
				float wNorm = pow(saturate(dot(normalVS, sNormalVS)), 8.0);
				float w = 0.5 * wDepth * wNorm;
				if (w > 1e-5) {
					float4 sampleVal = WorkHistory.Load(int3(sp, 0));
					sumBent += sampleVal.xyz * w;
					sumVis += sampleVal.w * w;
					sumW += w;
				}
			}
		}
	}

	float3 outBentWS = normalWS;
	float outVis = 1.0;
	if (sumW > 1e-4) {
		float bLenSq = dot(sumBent, sumBent);
		outBentWS = (bLenSq > 1e-6) ? (sumBent * rsqrt(bLenSq)) : normalWS;
		outVis = saturate(sumVis / sumW);
	} else {
		// Graceful fallback to nearest work pixel when bilateral weights vanish on 1px edges.
		float4 fallback = halfRes ?
		                      gsWorkVal[(a_gtid.y >> 1u) * 5u + (a_gtid.x >> 1u)] :
		                      WorkHistory.Load(int3(clamp(int2(a_dtid), int2(0, 0), maxWork), 0));
		float bLenSq = dot(fallback.xyz, fallback.xyz);
		outBentWS = (bLenSq > 1e-6) ? (fallback.xyz * rsqrt(bLenSq)) : normalWS;
		outVis = saturate(fallback.w);
	}

	OutBentNormalAO[a_dtid] = float4(outBentWS * 0.5 + 0.5, outVis);
}

#endif
