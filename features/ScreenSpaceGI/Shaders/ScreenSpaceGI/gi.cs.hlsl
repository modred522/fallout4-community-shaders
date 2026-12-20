///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Copyright (C) 2016-2021, Intel Corporation
//
// SPDX-License-Identifier: MIT
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// XeGTAO is based on GTAO/GTSO "Jimenez et al. / Practical Real-Time Strategies for Accurate Indirect Occlusion",
// https://www.activision.com/cdn/research/Practical_Real_Time_Strategies_for_Accurate_Indirect_Occlusion_NEW%20VERSION_COLOR.pdf
//
// Implementation:  Filip Strugar (filip.strugar@intel.com), Steve Mccalla <stephen.mccalla@intel.com>         (\_/)
// Version:         (see XeGTAO.h)                                                                            (='.'=)
// Details:         https://github.com/GameTechDev/XeGTAO                                                     (")_(")
//
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// with additional edits by FiveLimbedCat/ProfJack
//
// More references:
//
// Screen Space Indirect Lighting with Visibility Bitmask
//  https://arxiv.org/abs/2301.11376
//
// Exploring Raytraced Future in Metro Exodus
//  https://developer.download.nvidia.com/video/gputechconf/gtc/2019/presentation/s9985-exploring-ray-traced-future-in-metro-exodus.pdf
//
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#include "Common/Color.hlsli"
#include "Common/FastMath.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
#include "ScreenSpaceGI/common.hlsli"

Texture2D<float> srcWorkingDepth : register(t0);
Texture2D<float4> srcNormalRoughness : register(t1);
Texture2D<float3> srcRadiance : register(t2);  // maybe half-res
Texture2D<unorm float2> srcNoise : register(t3);
Texture2D<unorm float> srcAccumFrames : register(t4);  // maybe half-res
Texture2D<float4> srcPrevY : register(t5);             // maybe half-res
Texture2D<float2> srcPrevCoCg : register(t6);          // maybe half-res
Texture2D<float4> srcPrevGISpecular : register(t7);    // maybe half-res
Texture2D<float2> srcNormal : register(t8);
Texture2D<unorm float> srcPrevAo : register(t9);  // maybe half-res

RWTexture2D<unorm float> outAo : register(u0);
RWTexture2D<float4> outY : register(u1);
RWTexture2D<float2> outCoCg : register(u2);
RWTexture2D<float4> outGISpecular : register(u3);
RWTexture2D<half3> outPrevGeo : register(u4);
RWTexture2D<unorm float> outAoResolved : register(u5);

#ifdef TEMPORAL_DENOISER
// On-chip 8x8 TGSM cache (~3 KB total) for current-frame depth-aware neighborhood variance clipping
// (Salvi 2016 / Schied et al. 2017 SVGF): eliminates stale-history self-clamping and ghosting trails
// across AO, diffuse GI, and experimental specular GI with zero extra VRAM bandwidth.
groupshared float gs_depth[8][8];
groupshared float gs_ao[8][8];
#	ifdef GI
groupshared float4 gs_y[8][8];
groupshared float2 gs_cocg[8][8];
#	endif
#	ifdef GI_SPECULAR
groupshared float4 gs_spec[8][8];
#	endif
#endif

float GetDepthFade(float depth)
{
	return saturate((depth - DepthFadeRange.x) * DepthFadeScaleConst);
}

// Engine-specific screen & temporal noise loader
float2 SpatioTemporalNoise(uint2 pixCoord, uint temporalIndex)  // without TAA, temporalIndex is always 0
{
	// noise texture from https://github.com/electronicarts/fastnoise
	// 128x128x64
	uint2 noiseCoord = (pixCoord % 128) + uint2(0, (temporalIndex % 64) * 128);
	return srcNoise.Load(uint3(noiseCoord, 0));
}

uint HorizonBitmask(float2 angleRange)
{
	uint2 bitsRange = uint2(round(angleRange.x * 32u), round((angleRange.y - angleRange.x) * 32u));
	return (bitsRange.y >= 32u ? 0xFFFFFFFFu : ((1u << bitsRange.y) - 1u)) << bitsRange.x;
}

// FastMath::ACos(1 + e) returns ~-1e35: fastSqrtNR0 of a negative.
float ACosClamped(float x)
{
	return FastMath::ACos(clamp(x, -1, 1));
}

// Back-side horizon for the thickness offset; expanding |d - v*T|^2 cancels.
float HorizonCosBack(float3 sampleDelta, float3 viewVec, float thickness)
{
	float3 back = sampleDelta - viewVec * thickness;
	return dot(back, viewVec) * rsqrt(max(dot(back, back), EPSILON_LENGTH_SQ));
}

void CalculateGI(
	uint2 dtid, float2 uv, float viewspaceZ, float3 viewspaceNormal,
	out float o_ao, out sh2 o_currY, out float2 o_currCoCg, out float4 o_currGIAOSpecular)
{
	const float2 frameScale = FrameDim * RcpTexDim;

	float2 normalizedScreenPos = uv;

	const float rcpNumSlices = rcp((float)NumSlices);
	const float rcpNumSteps = rcp((float)NumSteps);

	// if the offset is under approx pixel size (pixelTooCloseThreshold), push it out to the minimum distance
	const float pixelTooCloseThreshold = 1.3;
	// approx viewspace pixel size at pixCoord; approximation of NDCToViewspace( uv.xy + ViewportSize.xy, pixCenterPos.z ).xy - pixCenterPos.xy;
	const float2 pixelDirRBViewspaceSizeAtCenterZ = viewspaceZ.xx * NDCToViewMul.xy * RCP_OUT_FRAME_DIM;

	float screenspaceRadius = EffectRadius / pixelDirRBViewspaceSizeAtCenterZ.x;
	screenspaceRadius = max(MinScreenRadius, screenspaceRadius);
	// this is the min distance to start sampling from to avoid sampling from the center pixel (no useful data obtained from sampling center pixel)
	const float minS = pixelTooCloseThreshold / screenspaceRadius;

	//////////////////////////////////////////////////////////////////

	// Use screen-space position for noise indexing.
	uint2 noiseCoord = uint2(normalizedScreenPos * OUT_FRAME_DIM);
	const float2 localNoise = SpatioTemporalNoise(noiseCoord, SharedData::FrameCount);
	const float noiseSlice = localNoise.x;
	const float noiseStep = localNoise.y;

	//////////////////////////////////////////////////////////////////

	const float3 pixCenterPos = ScreenToViewPosition(normalizedScreenPos, viewspaceZ);
	const float3 viewVec = normalize(-pixCenterPos);

	// flip foliage normal
	if (dot(viewVec, pixCenterPos) > 0)
		viewspaceNormal = -viewspaceNormal;

	float visibility = 0;
	float visibilitySpecular = 0;
	float4 radianceY = 0;
	float2 radianceCoCg = 0;
	// SH, YCoCg and the rotation are linear: sum hits raw, convert once.
	float3 radianceSum = 0;
	float3 radianceDirY = 0;
	float3 radianceSpecular = 0;

#ifdef GI_SPECULAR
	const float roughness = max(0.2, saturate(1 - FULLRES_LOAD(srcNormalRoughness, dtid, uv * frameScale, samplerLinearClamp).z));  // can't handle low roughness
	const float coneHalfAngles = max(5e-2, specularLobeHalfAngle(roughness));                                                       // not too small
	const float rcpTwoConeHalfAngles = 0.5 / coneHalfAngles;
#endif

	for (uint slice = 0; slice < NumSlices; slice++) {
		float phi = (Math::PI * rcpNumSlices) * (slice + noiseSlice);
		float3 directionVec = 0;
		sincos(phi, directionVec.y, directionVec.x);

		// convert to px units for later use
		float2 omega = float2(directionVec.x, -directionVec.y) * screenspaceRadius;

		// Per-slice constant for per-step mip selection: log2(length(s * omega)) decomposes
		// to log2(s) + logLenOmega for s >= 0. 0.5 * log2(dot) folds length() into a single log2.
		const float logLenOmega = 0.5 * log2(max(dot(omega, omega), EPSILON_LENGTH_SQ));

		const float3 orthoDirectionVec = directionVec - (dot(directionVec, viewVec) * viewVec);
		const float3 axisVec = normalize(cross(orthoDirectionVec, viewVec));

		float3 projectedNormalVec = viewspaceNormal - axisVec * dot(viewspaceNormal, axisVec);
		// 1/length(v) == rsqrt(dot(v,v)). max() guards against a zero-length projection.
		float rcpProjectedNormalVecLength = rsqrt(max(dot(projectedNormalVec, projectedNormalVec), EPSILON_LENGTH_SQ));
		float signNorm = sign(dot(orthoDirectionVec, projectedNormalVec));
		float cosNorm = saturate(dot(projectedNormalVec, viewVec) * rcpProjectedNormalVecLength);

		float n = signNorm * FastMath::ACos(cosNorm);

		uint bitmask = 0;
#ifdef GI
		uint bitmaskGI = 0;
#	ifdef GI_SPECULAR
		uint bitmaskGISpecular = 0;
		float3 domVec = getSpecularDominantDirection(viewspaceNormal, viewVec, roughness);
		float3 projectedDomVec = normalize(domVec - axisVec * dot(domVec, axisVec));
		float nDom = sign(dot(orthoDirectionVec, projectedDomVec)) * FastMath::ACos(saturate(dot(projectedDomVec, viewVec)));
#	endif
#endif

		// R1 sequence (http://extremelearning.com.au/unreasonable-effectiveness-of-quasirandom-sequences/)
		float stepNoise = frac(noiseStep + slice * 0.6180339887498948482);

		[unroll] for (int sideSign = -1; sideSign <= 1; sideSign += 2)
		{
			[loop] for (uint step = 0; step < NumSteps; step++)
			{
				float s = (step + stepNoise) * rcpNumSteps;
				s *= s;     // default 2 is fine
				s += minS;  // avoid sampling center pixel

				float2 sampleOffset = s * omega;

				float2 samplePxCoord = dtid + .5 + sampleOffset * sideSign;
				float2 sampleUV = samplePxCoord * RCP_OUT_FRAME_DIM;

				float2 sampleScreenPos = sampleUV;
				[branch] if (any(sampleScreenPos > 1.0) || any(sampleScreenPos < 0.0)) continue;

				// Mip level grows with pixel-space distance from the centre.
				// logLenOmega is the per-slice log2 of |omega|. s > 0 since s += minS > 0.
				float mipLevel = clamp(log2(s) + logLenOmega - 3.3, 0, 5);
				float mipLevelRadiance = mipLevel;
#if defined(HALF_RES)
				mipLevel = max(mipLevel, 1);
				mipLevelRadiance = max(mipLevelRadiance, 2);
#elif defined(QUARTER_RES)
				mipLevel = max(mipLevel, 2);
				mipLevelRadiance = max(mipLevelRadiance, 3);
#else
				mipLevelRadiance = max(mipLevelRadiance, 1);
#endif

				float SZ = srcWorkingDepth.SampleLevel(samplerPointClamp, sampleUV * frameScale, mipLevel);

				// Reconstruct sample viewspace position for correct horizon angles.
				float3 samplePos = ScreenToViewPosition(sampleScreenPos, SZ);
				// Reject if the depth differs too much from the center pixel.
				float3 sampleDelta = samplePos - pixCenterPos;

				float dd = dot(sampleDelta, sampleDelta);
				float dv = dot(sampleDelta, viewVec);
				float rcpDist = rsqrt(max(dd, EPSILON_LENGTH_SQ));
				float angleFront = ACosClamped(dv * rcpDist);
				float angleBack = ACosClamped(HorizonCosBack(sampleDelta, viewVec, Thickness));
				float2 angleRange = -sideSign * (sideSign == -1 ? float2(angleFront, angleBack) : float2(angleBack, angleFront));
				// The math: https://www.desmos.com/calculator/je4y5ved2j
				// Using smoothstep for cos: https://discord.com/channels/586242553746030596/586245736413528082/1102228968247144570
				angleRange = smoothstep(0, 1, (angleRange + n) * Math::INV_PI + .5);

				uint maskedBits = s < AORadius ? HorizonBitmask(angleRange) : 0;

#ifdef GI
				// Back-side horizon for GI-radius sampling depth (~300 units).
				float angleBackGI = ACosClamped(HorizonCosBack(sampleDelta, viewVec, 300));
				float2 angleRangeGI = -sideSign * (sideSign == -1 ? float2(angleFront, angleBackGI) : float2(angleBackGI, angleFront));

#	ifdef GI_SPECULAR
				float2 angleRangeSpecular = clamp((angleRangeGI + nDom) * rcpTwoConeHalfAngles, -1, 1) * 0.5 + 0.5;

				uint maskedBitsGISpecular = s < GIRadius ? HorizonBitmask(angleRangeSpecular) : 0;
#	endif

				// The math: https://www.desmos.com/calculator/je4y5ved2j
				// Using smoothstep for cos: https://discord.com/channels/586242553746030596/586245736413528082/1102228968247144570
				angleRangeGI = smoothstep(0, 1, (angleRangeGI + n) * Math::INV_PI + .5);

				uint maskedBitsGI = s < GIRadius ? HorizonBitmask(angleRangeGI) : 0;

				uint validBits = maskedBitsGI & ~bitmaskGI;
				bool checkGI = validBits;

#	ifdef GI_SPECULAR
				uint overlappedBitsSpecular = maskedBitsGISpecular & ~bitmaskGISpecular;
				checkGI = checkGI || overlappedBitsSpecular;
#	endif

				if (checkGI) {
					// 4 * PI / 32 is folded out of the loop; this factor can be negative.
					float giBoost = 1 + GIDistanceCompensation * smoothstep(0, GICompensationMaxDist, s * EffectRadius);

					// IL
					float3 normalSample = GBuffer::DecodeNormal(srcNormal.SampleLevel(samplerPointClamp, sampleUV * OUT_FRAME_SCALE, mipLevelRadiance));
					if (dot(samplePos, normalSample) > 0)
						normalSample = -normalSample;
					float3 sampleHorizonVec = sampleDelta * rcpDist;
					float frontBackMult = -dot(normalSample, sampleHorizonVec);
					frontBackMult = frontBackMult < 0 ? 0.0 : frontBackMult;  // backface

					if (frontBackMult > 0.f) {
						float3 sampleRadiance = srcRadiance.SampleLevel(samplerPointClamp, sampleUV * OUT_FRAME_SCALE, mipLevelRadiance).rgb * frontBackMult * giBoost;
						float3 diffuseRadiance = max(sampleRadiance * countbits(validBits), 0);

						radianceSum += diffuseRadiance;
						radianceDirY += Color::RGBToYCoCg(diffuseRadiance).r * sampleHorizonVec;

#	ifdef GI_SPECULAR
						radianceSpecular += max(sampleRadiance * countbits(overlappedBitsSpecular), 0);
#	endif
					}
				}
#endif  // GI

				bitmask |= maskedBits;
#ifdef GI
				bitmaskGI |= maskedBitsGI;
#	ifdef GI_SPECULAR
				bitmaskGISpecular |= maskedBitsGISpecular;
#	endif
#endif
			}
		}

		visibility += countbits(bitmask) * 0.03125;

#if defined(GI) && defined(GI_SPECULAR)
		visibilitySpecular += countbits(bitmaskGISpecular) * 0.03125;
#endif
	}

	float depthFade = GetDepthFade(viewspaceZ);

	visibility *= rcpNumSlices;
	visibility = lerp(saturate(visibility), 0, depthFade);

#ifdef GI
	const float radianceScale = 4.0 * Math::PI * 0.03125 * rcpNumSlices;

	float3 radianceDirWS = ViewToWorldVector(radianceDirY, FrameBuffer::CameraViewInverse);
	radianceY = SphericalHarmonics::Evaluate(radianceDirWS);
	radianceY.x *= Color::RGBToYCoCg(radianceSum).r;  // band 0 does not depend on direction
	radianceY *= radianceScale;
	radianceY = lerp(radianceY, 0, depthFade);

	radianceCoCg = Color::RGBToYCoCg(radianceSum).gb * (radianceScale * GISaturation);

#	ifdef GI_SPECULAR
	// Same estimator as visibilitySpecular; reflectance applies the BRDF.
	radianceSpecular *= 0.03125 * rcpNumSlices;
	radianceSpecular = lerp(radianceSpecular, 0, depthFade);

	visibilitySpecular *= rcpNumSlices;
	visibilitySpecular = lerp(saturate(visibilitySpecular), 0, depthFade);
#	endif
#endif

	o_ao = visibility;
	o_currY = radianceY;
	o_currCoCg = radianceCoCg;
	o_currGIAOSpecular = float4(radianceSpecular, visibilitySpecular);
}

[numthreads(8, 8, 1)] void main(const uint2 dtid : SV_DispatchThreadID, const uint2 gtid : SV_GroupThreadID) {
	const float2 frameScale = FrameDim * RcpTexDim;

	uint2 pxCoord = dtid;

	float2 uv = (pxCoord + .5) * RCP_OUT_FRAME_DIM;

	float viewspaceZ = READ_DEPTH(srcWorkingDepth, pxCoord);

	float2 normalSample = FULLRES_LOAD(srcNormal, pxCoord, uv * OUT_FRAME_SCALE, samplerLinearClamp);
	float3 viewspaceNormal = GBuffer::DecodeNormal(normalSample);

	half2 encodedWorldNormal = GBuffer::EncodeNormal(ViewToWorldVector(viewspaceNormal, FrameBuffer::CameraViewInverse));
	outPrevGeo[pxCoord] = half3(viewspaceZ, encodedWorldNormal);

	// Move center pixel slightly towards camera to avoid imprecision artifacts due to depth buffer imprecision; offset depends on depth texture format used
	viewspaceZ *= 0.99920h;  // this is good for FP16 depth buffer

	float currAo = 0;
	float4 currY = 0;
	float2 currCoCg = 0;
	float4 currGIAOSpecular = float4(0, 0, 0, 0);

	bool needGI = viewspaceZ > FP_Z && viewspaceZ < DepthFadeRange.y;
	if (needGI) {
		CalculateGI(
			pxCoord, uv, viewspaceZ, viewspaceNormal,
			currAo, currY, currCoCg, currGIAOSpecular);
	}

#ifdef TEMPORAL_DENOISER
	// Publish unblended current-frame estimates into 8x8 TGSM before barrier (all lanes participate).
	gs_depth[gtid.y][gtid.x] = needGI ? viewspaceZ : -1.0;
	gs_ao[gtid.y][gtid.x] = currAo;
#	ifdef GI
	gs_y[gtid.y][gtid.x] = currY;
	gs_cocg[gtid.y][gtid.x] = currCoCg;
#	endif
#	ifdef GI_SPECULAR
	gs_spec[gtid.y][gtid.x] = currGIAOSpecular;
#	endif
	GroupMemoryBarrierWithGroupSync();

	if (needGI) {
		float lerpFactor = saturate(rcp(max(srcAccumFrames[pxCoord] * 255.0, 1.0)));

		float prevAo = srcPrevAo[pxCoord];
		float4 prevY = srcPrevY[pxCoord];
		float2 prevCoCg = srcPrevCoCg[pxCoord];
#	ifdef GI_SPECULAR
		float4 prevSpec = srcPrevGISpecular[pxCoord];
#	endif

		// Depth-aware current-frame 3x3 neighborhood variance clipping (Salvi 2016 / Schied 2017 SVGF).
		// Runs unconditionally on every frame (including saturated history where lerpFactor < 0.15) and
		// covers AO, diffuse GI, and experimental specular GI so moving occluders/shadows cannot ghost.
		float m1Ao = 0.0, m2Ao = 0.0;
#	ifdef GI
		float4 m1Y = 0.0, m2Y = 0.0;
		float2 m1C = 0.0, m2C = 0.0;
#	endif
#	ifdef GI_SPECULAR
		float4 m1S = 0.0, m2S = 0.0;
#	endif
		float wSum = 0.0;
		float w2Sum = 0.0;
		const float invDepthSigma = rcp(max(viewspaceZ * DepthDisocclusion, 1e-3));

		// Skip out-of-group neighbors instead of clamping to tile borders (eliminates 8x8 tile-border
		// duplicate-sample variance bias, P2-13), using reliability-weighted unbiased variance below.
		[unroll] for (int dy = -1; dy <= 1; ++dy)
		{
			[unroll] for (int dx = -1; dx <= 1; ++dx)
			{
				const int2 nPos = int2(gtid) + int2(dx, dy);
				if (any(nPos < 0) || any(nPos > 7))
					continue;
				const float nZ = gs_depth[nPos.y][nPos.x];
				if (nZ <= 0.0)
					continue;
				const float w = (dx == 0 && dy == 0) ? 1.0 : exp(-abs(nZ - viewspaceZ) * invDepthSigma);

				const float nAo = gs_ao[nPos.y][nPos.x];
				m1Ao += nAo * w;
				m2Ao += (nAo * nAo) * w;
#	ifdef GI
				const float4 nY = gs_y[nPos.y][nPos.x];
				const float2 nC = gs_cocg[nPos.y][nPos.x];
				m1Y += nY * w;
				m2Y += (nY * nY) * w;
				m1C += nC * w;
				m2C += (nC * nC) * w;
#	endif
#	ifdef GI_SPECULAR
				const float4 nS = gs_spec[nPos.y][nPos.x];
				m1S += nS * w;
				m2S += (nS * nS) * w;
#	endif
				wSum += w;
				w2Sum += w * w;
			}
		}

		if (wSum > 1e-4) {
			const float invW = rcp(wSum);
			// Unbiased weighted variance denominator W1 - W2/W1 (floored at 0.25*W1 for 1-sample isolation)
			// keeps 4-sample corners, 6-sample edges, and 9-sample interiors statistically unbiased.
			const float invVarDenom = rcp(max(wSum - w2Sum * invW, 0.25 * wSum));

			// Clipping widths (1.5 / 1.75 sigma, 0.025 AO floor): empirical estimates tuned on Salvi (2016) / SVGF bounds.
			const float meanAo = m1Ao * invW;
			const float sigmaAo = sqrt(max(0.0, (m2Ao - wSum * meanAo * meanAo) * invVarDenom));
			const float aoMargin = max(1.5 * sigmaAo, 0.025);
			prevAo = clamp(prevAo, saturate(meanAo - aoMargin), saturate(meanAo + aoMargin));
#	ifdef GI
			const float4 meanY = m1Y * invW;
			const float4 sigmaY = sqrt(max(0.0, (m2Y - wSum * meanY * meanY) * invVarDenom));
			const float4 yMargin = 1.75 * sigmaY + 1e-4;
			prevY = clamp(prevY, meanY - yMargin, meanY + yMargin);

			const float2 meanC = m1C * invW;
			const float2 sigmaC = sqrt(max(0.0, (m2C - wSum * meanC * meanC) * invVarDenom));
			const float2 cMargin = 1.75 * sigmaC + 1e-4;
			prevCoCg = clamp(prevCoCg, meanC - cMargin, meanC + cMargin);
#	endif
#	ifdef GI_SPECULAR
			const float4 meanS = m1S * invW;
			const float4 sigmaS = sqrt(max(0.0, (m2S - wSum * meanS * meanS) * invVarDenom));
			const float4 sMargin = float4(1.5 * sigmaS.rgb + 1e-4, max(1.5 * sigmaS.a, 0.025));
			prevSpec = clamp(prevSpec, max(0.0, meanS - sMargin), meanS + sMargin);
#	endif
		}

		currAo = lerp(prevAo, currAo, lerpFactor);
		currY = lerp(prevY, currY, lerpFactor);
		currCoCg = lerp(prevCoCg, currCoCg, lerpFactor);
#	ifdef GI_SPECULAR
		currGIAOSpecular = lerp(prevSpec, currGIAOSpecular, lerpFactor);
#	endif
	}
#endif
	currY = filterNaN(currY);
	currCoCg = filterNaN(currCoCg);
	currGIAOSpecular = filterNaN(currGIAOSpecular);

	outAo[pxCoord] = currAo;
#if !defined(HALF_RES) && !defined(QUARTER_RES)
	outAoResolved[pxCoord] = ResolveAO(currAo);
#endif
	outY[pxCoord] = currY;
	outCoCg[pxCoord] = currCoCg;
#ifdef GI_SPECULAR
	outGISpecular[pxCoord] = currGIAOSpecular;
#endif
}
