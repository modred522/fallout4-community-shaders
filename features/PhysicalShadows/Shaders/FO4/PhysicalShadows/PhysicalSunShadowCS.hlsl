// Physical sun/moon CSM shadow pass executed at PostSunShadowRender (after SunShadowLights::Publish,
// before Focus Shadows reuse the cascade array and before deferred DFLight draws).
//
// References:
// - Receiver-Plane Depth Bias (RPDB): Isidoro (GDC 2006) & UE 5.6 ShadowPercentageCloserFiltering.ush (lines 124-130, 205, 428)
// - GatherRed 2x2 manual bilinear PCF: UE 5.6 ShadowFilteringCommon.ush (lines 244-260, 334-349) & LightLimitFix.hlsli
// - Physical solar/lunar angular radius: 0.533 deg diameter -> 0.00465 rad half-angle (overridden live by AtmosphereData)
// - Vogel disk low-discrepancy sampling + Interleaved Gradient Noise (Jimenez, SIGGRAPH 2014)
// - 8x8 Tile classification & LDS early-out for downstream tile-culled bilateral denoising

#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "FO4/Atmosphere/Rows.hlsli"
#include "FO4/Depth.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/GBuffer.hlsli"

cbuffer SunShadowCB : register(b0)
{
	// Engine row-vector matrices: (absolute world position, 1) -> (full-texture U, V, forward Z).
	column_major float4x4 WorldToShadow[3];
	// xy = uvPerWorldUnit (u, v), z = worldUnitsPerDepth, w = worldUnitsPerTexel.
	float4 CascadeMetrics[3];
	// Sub-rect in [0, 1] UV inset by 1 texel: x = minU, y = maxU, z = minV, w = maxV.
	float4 CascadeViewportUV[3];
	// xyz = splitEnd[0..2] (view-axis FO4 units), w = engine overlap (fBlendSplitDirShadow).
	float4 SplitDistances;
	// xyz = unit vector toward shadow-casting light (derived from cascade 0 Z axis), w = 1 / mapSize.
	float4 LightDirAndMap;
	// x = penumbraScale, y = cloudSoftening, z = maxPenumbraMeters, w = normalBiasTexels.
	float4 FilterParams;
	// x = receiverPlaneBias, y = cascadeBlendFraction, z = mapSize, w = qualityPreset.
	float4 BiasAndBlend;
	// x = renderW, y = renderH, z = cascadeCount, w = debugView.
	uint4 RenderDims;
};

Texture2DArray<float> SunCascadeArray : register(t0);
Texture2D<float2> GBufferNormal : register(t1);
Texture2D<float4> GBufferMaterial : register(t2);
Texture2D<float> RawMainDepth : register(t3);

SamplerState PointClampSampler : register(s0);
SamplerComparisonState ShadowCmpSampler : register(s1);

// .x = shadow visibility [0..1], .y = normalized physical penumbra width [0..1].
RWTexture2D<unorm float2> OutputShadowMask : register(u0);
// Per 8x8 tile flag: 0 = pure lit/sky/far, 1 = pure umbra, 2 = sharp contact edge, 3 = wide penumbra (bilateral denoise).
RWTexture2D<uint> OutputTileFlags : register(u1);

static const float kUnitsPerMeter = 70.0;
static const float kMetersPerUnit = 1.0 / 70.0;
// Astronomical sun (0.533 deg) / moon (0.52 deg) angular half-angle in radians.
static const float kDefaultCelestialHalfAngleRad = 0.00465;
static const float kGoldenAngle = 2.39996323;

// Concentric 4-tap Vogel ring offsets around center (plus center = 5 GatherRed calls = 20 depth taps on C0/C1;
// C2 uses 4 ring GatherRed calls = 16 depths since its search window is ~2 texels).
static const float2 kBlockerRingOffsets[4] = {
	float2(0.420, 0.000),
	float2(-0.457, 0.419),
	float2(0.069, -0.797),
	float2(0.680, 0.678)
};

groupshared uint s_tileClassMask;
groupshared float s_tanHalfAngle;
// Shared world-relative position (.xyz) and canonical depth (.w, 1.0 = sky/far/OOB) for zero-fetch LDS RPDB.
groupshared float4 s_posRelAndDepth[8][8];

float3 ReconstructViewPos(int2 pixel, float canonicalDepth)
{
	// Dynamic-resolution texels occupy the top-left [0, renderSize) sub-rect of SharedData::BufferDim.xy (output size).
	// Dividing by output BufferDim produces DR UV in [0, ratio], which GetDynamicResolutionUnadjustedScreenPosition maps to [0, 1].
	float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition((float2(pixel) + 0.5) * SharedData::BufferDim.zw);
	float2 ndc = uv * float2(2.0, -2.0) + float2(-1.0, 1.0);
	float4 viewH = mul(FrameBuffer::CameraProjInverse, float4(ndc, canonicalDepth, 1.0));
	return viewH.xyz / viewH.w;
}

float ComputeEffectiveTanHalfAngle(float3 lightDirWS)
{
	float halfAngleRad = kDefaultCelestialHalfAngleRad;
	float cloudSoftening = FilterParams.y;

	// Unidirectional read from Atmosphere substrate (FO4/Atmosphere/Rows.hlsli).
	bool atmosphereValid = abs(FO4SharedData::AtmosphereData[ATMOSPHERE_ROW_MOON].w - 1234.5) < 1.0;
	if (atmosphereValid) {
		float sunDiscHalfAngle = FO4SharedData::AtmosphereData[ATMOSPHERE_ROW_SUN_DISC].w;
		if (sunDiscHalfAngle > 0.0005 && sunDiscHalfAngle < 0.15)
			halfAngleRad = sunDiscHalfAngle;

		// Select daytime sun vs nighttime moon cloud-deck unscattered/scattered transmission.
		float4 deckLight = FO4SharedData::AtmosphereData[ATMOSPHERE_ROW_DECK_LIGHT];
		float deckCover = saturate(FO4SharedData::AtmosphereData[ATMOSPHERE_ROW_DECK].x);
		float3 skySunDir = FO4SharedData::AtmosphereData[ATMOSPHERE_ROW_SKY_SUN].xyz;
		bool isSunLight = dot(lightDirWS, skySunDir) >= 0.0;
		float unscattered = isSunLight ? max(deckLight.x, 0.0) : max(deckLight.z, 0.0);
		float scattered = isSunLight ? max(deckLight.y, 0.0) : max(deckLight.w, 0.0);
		float totalBeam = unscattered + scattered;
		if (deckCover > 0.001 && totalBeam > 1e-4) {
			float scatteredShare = saturate(scattered / totalBeam) * deckCover;
			// Physical cloud forward-scattering widens effective angular radius smoothly up to ~4.5x on thick overcast (estimate).
			halfAngleRad *= (1.0 + cloudSoftening * 3.5 * scatteredShare);
		}
	}

	halfAngleRad = clamp(halfAngleRad * FilterParams.x, 0.001, 0.12);
	return tan(halfAngleRad);
}

// Compute world-space receiver tangent deltas once per pixel directly from 8x8 LDS (zero extra depth fetches or 4x4 matrix muls).
// Uses minimum-depth-delta finite differences internally and inward differences on 8x8 tile borders to prevent silhouette spikes.
bool ComputeWorldTangentDeltasLDS(
	uint2 gtid,
	float centerDepth,
	float3 centerPosRelWS,
	float linearDepth,
	bool isFirstPerson,
	out float3 deltaWSX,
	out float3 deltaWSY)
{
	deltaWSX = float3(0.0, 0.0, 0.0);
	deltaWSY = float3(0.0, 0.0, 0.0);
	if (BiasAndBlend.x <= 0.001 || isFirstPerson)
		return false;

	float4 nbL = (gtid.x > 0u) ? s_posRelAndDepth[gtid.y][gtid.x - 1u] : float4(0.0, 0.0, 0.0, 1.0);
	float4 nbR = (gtid.x < 7u) ? s_posRelAndDepth[gtid.y][gtid.x + 1u] : float4(0.0, 0.0, 0.0, 1.0);
	float4 nbU = (gtid.y > 0u) ? s_posRelAndDepth[gtid.y - 1u][gtid.x] : float4(0.0, 0.0, 0.0, 1.0);
	float4 nbD = (gtid.y < 7u) ? s_posRelAndDepth[gtid.y + 1u][gtid.x] : float4(0.0, 0.0, 0.0, 1.0);

	float diffL = (nbL.w < 0.999999) ? abs(nbL.w - centerDepth) : 1e6;
	float diffR = (nbR.w < 0.999999) ? abs(nbR.w - centerDepth) : 1e6;
	float diffU = (nbU.w < 0.999999) ? abs(nbU.w - centerDepth) : 1e6;
	float diffD = (nbD.w < 0.999999) ? abs(nbD.w - centerDepth) : 1e6;

	bool useRight = diffR <= diffL;
	bool useDown = diffD <= diffU;
	float bestDX = useRight ? diffR : diffL;
	float bestDY = useDown ? diffD : diffU;
	if (bestDX > 1e5 || bestDY > 1e5)
		return false;

	deltaWSX = useRight ? (nbR.xyz - centerPosRelWS) : (centerPosRelWS - nbL.xyz);
	deltaWSY = useDown ? (nbD.xyz - centerPosRelWS) : (centerPosRelWS - nbU.xyz);

	// Reject steep depth discontinuities (> 2.5% of view distance, min 6 units ~ 8.5 cm).
	float maxStepUnits = max(linearDepth * 0.025, 6.0);
	float maxStepSq = maxStepUnits * maxStepUnits;
	if (dot(deltaWSX, deltaWSX) > maxStepSq || dot(deltaWSY, deltaWSY) > maxStepSq)
		return false;

	return true;
}

// Project precomputed world tangent deltas into cascade shadow space to obtain dz/dUV = (dz/du, dz/dv).
// Matches UE 5.6 ShadowPercentageCloserFiltering.ush:124-130 grazing clamp (sin(5 deg) = 0.0872665).
float2 ProjectReceiverPlaneBias(uint cascade, bool hasTangent, float3 deltaWSX, float3 deltaWSY)
{
	if (!hasTangent)
		return float2(0.0, 0.0);

	float3 dShadowX = mul((float3x3)WorldToShadow[cascade], deltaWSX);
	float3 dShadowY = mul((float3x3)WorldToShadow[cascade], deltaWSY);

	float3 planeNormal = cross(dShadowX, dShadowY);
	float normLen = length(planeNormal);
	if (normLen < 1e-12)
		return float2(0.0, 0.0);

	float signedDet = (planeNormal.z >= 0.0 ? 1.0 : -1.0) * max(abs(planeNormal.z), normLen * 0.0872665);
	float2 dz_dUV = (-planeNormal.xy / signedDet) * BiasAndBlend.x;

	// Cap depth slope to at most 4 texel-widths of world depth per texel of UV to prevent light leaking.
	float4 metrics = CascadeMetrics[cascade];
	float maxSlopePerUV = (4.0 * metrics.w / max(metrics.z, 1.0)) * BiasAndBlend.z;
	float slopeMag = length(dz_dUV);
	if (slopeMag > maxSlopePerUV)
		dz_dUV *= (maxSlopePerUV / slopeMag);

	return dz_dUV;
}

// Hardware-accelerated 2x2 bilinear comparison PCF via SamplerComparisonState (D3D11_COMPARISON_LESS_EQUAL:
// receiverZ <= shadowMapDepth -> 1.0 lit; cleared unwritten depth 1.0 > receiverZ is automatically unshadowed).
float SampleBilinearPCF(uint cascade, float2 uv, float receiverZ, float4 vpUV)
{
	float2 clampedUV = clamp(uv, vpUV.xz, vpUV.yw);
	return SunCascadeArray.SampleCmpLevelZero(ShadowCmpSampler, float3(clampedUV, float(cascade)), receiverZ);
}

uint GetPcfTapCount(uint cascade)
{
	uint preset = (uint)BiasAndBlend.w;
	if (preset == 0u) {
		return cascade == 0u ? 8u : (cascade == 1u ? 6u : 4u);
	}
	if (preset >= 2u) {
		return cascade == 0u ? 16u : (cascade == 1u ? 12u : 8u);
	}
	// Preset 1 (High, default): C0=12, C1=8, C2=6.
	return cascade == 0u ? 12u : (cascade == 1u ? 8u : 6u);
}

// Evaluates physical meter PCSS on a single cascade.
// Returns float3(visibility, penumbraMeters, pixelClass: 0=lit, 1=umbra, 2=penumbra).
float3 EvaluateCascadePCSS(
	uint cascade,
	float3 posAbsWS,
	float3 normalWS,
	float NdotL,
	float materialBiasScale,
	bool hasTangent,
	float3 deltaWSX,
	float3 deltaWSY,
	float tanHalfAngle,
	float ignAngle,
	out float2 outShadowUV)
{
	float4 metrics = CascadeMetrics[cascade];  // xy = uvPerWorldUnit, z = worldUnitsPerDepth, w = worldUnitsPerTexel
	float4 vpUV = CascadeViewportUV[cascade];  // x = minU, y = maxU, z = minV, w = maxV

	// Cascade-independent physical Normal-Offset Bias (world units).
	float sinTheta = sqrt(saturate(1.0 - max(NdotL, 0.0) * max(NdotL, 0.0)));
	float normalOffsetUnits = FilterParams.w * metrics.w * (0.25 + 0.75 * sinTheta) * materialBiasScale;
	float3 biasedPosWS = posAbsWS + normalWS * normalOffsetUnits;

	float3 shadowCoord = mul(WorldToShadow[cascade], float4(biasedPosWS, 1.0)).xyz;
	outShadowUV = shadowCoord.xy;

	// Outside cascade bounds -> lit.
	if (shadowCoord.x <= vpUV.x || shadowCoord.x >= vpUV.y ||
		shadowCoord.y <= vpUV.z || shadowCoord.y >= vpUV.w ||
		shadowCoord.z >= 0.99998) {
		return float3(1.0, 0.0, 0.0);
	}

	// Minimal 16-bit quantization depth bias (~0.35 texel along light direction).
	float invDepthUnits = rcp(max(metrics.z, 1.0));
	float receiverZ = shadowCoord.z - (0.35 * metrics.w + 0.12) * invDepthUnits;

	float2 dz_dUV = ProjectReceiverPlaneBias(cascade, hasTangent, deltaWSX, deltaWSY);

	float invMapSize = LightDirAndMap.w;
	float mapSize = BiasAndBlend.z;
	float maxPenumbraMeters = FilterParams.z;

	// Physical blocker search window adapts to effective angular radius:
	// tight (~0.15 m) on clear sunny days (dense blocker coverage), wider (~0.55 m) under soft overcast.
	float searchMeters = clamp(0.02 + 28.0 * tanHalfAngle, 0.06, maxPenumbraMeters);
	float2 searchUV = clamp(searchMeters * kUnitsPerMeter * metrics.xy, (2.0 * invMapSize).xx, (0.032).xx);

	float sinA, cosA;
	sincos(ignAngle, sinA, cosA);
	float2x2 rotMat = float2x2(cosA, -sinA, sinA, cosA);

	// Step 1: Blocker Search via GatherRed (5 Gathers = 20 depths on C0/C1; 4 Gathers = 16 depths on C2).
	float blockerDepthSum = 0.0;
	uint blockerCount = 0u;
	uint blockerTotal = 16u;

	// Center 2x2 quad on C0/C1 guarantees thin occluders (railings, poles, grass) are never skipped.
	if (cascade < 2u) {
		blockerTotal = 20u;
		float2 centerUV = clamp(shadowCoord.xy, vpUV.xz, vpUV.yw);
		float2 texelPos = centerUV * mapSize - 0.5;
		float2 gatherUV = (floor(texelPos) + 1.0) * invMapSize;
		float4 d = SunCascadeArray.GatherRed(PointClampSampler, float3(gatherUV, float(cascade)));
		float centerSafety = abs(dz_dUV.x) * invMapSize + abs(dz_dUV.y) * invMapSize;
		float refZ = receiverZ - min(centerSafety, 2.0 * metrics.w * invDepthUnits);
		[unroll] for (uint q = 0u; q < 4u; ++q)
		{
			float tapD = d[q];
			if (tapD < refZ && tapD < 0.99998) {
				blockerDepthSum += tapD;
				blockerCount += 1u;
			}
		}
	}

	[unroll] for (uint b = 0u; b < 4u; ++b)
	{
		float2 offsetUV = mul(rotMat, kBlockerRingOffsets[b]) * searchUV;
		float2 tapUV = clamp(shadowCoord.xy + offsetUV, vpUV.xz, vpUV.yw);
		float2 actualOffset = tapUV - shadowCoord.xy;
		// UE 5.6 ShadowPercentageCloserFiltering.ush:205: only bias downward (anti-acne), never push deeper (anti-leak).
		float rpdbShift = min(dot(dz_dUV, actualOffset), 0.0);
		float refZ = receiverZ + rpdbShift;

		float2 texelPos = tapUV * mapSize - 0.5;
		float2 gatherUV = (floor(texelPos) + 1.0) * invMapSize;
		float4 d = SunCascadeArray.GatherRed(PointClampSampler, float3(gatherUV, float(cascade)));
		[unroll] for (uint q = 0u; q < 4u; ++q)
		{
			float tapD = d[q];
			if (tapD < refZ && tapD < 0.99998) {
				blockerDepthSum += tapD;
				blockerCount += 1u;
			}
		}
	}

	// Conservative exact early-outs: all samples lit or all samples occluded.
	if (blockerCount == 0u) {
		return float3(1.0, 0.0, 0.0);
	}
	if (blockerCount == blockerTotal) {
		return float3(0.0, 0.0, 1.0);
	}

	// Step 2: Physical world-meter penumbra calculation (resolution & cascade independent).
	float avgBlockerZ = blockerDepthSum / float(blockerCount);
	float occluderDistMeters = max(receiverZ - avgBlockerZ, 0.0) * metrics.z * kMetersPerUnit;
	float penumbraMeters = min(occluderDistMeters * tanHalfAngle, maxPenumbraMeters);

	// Convert physical penumbra meters to cascade UV with 1.15-texel AA floor.
	float2 filterRadiusUV = max(penumbraMeters * kUnitsPerMeter * metrics.xy, (1.15 * invMapSize).xx);
	filterRadiusUV = min(filterRadiusUV, (0.035).xx);

	// Step 3: Adaptive Vogel Disk PCF with hardware-equivalent 2x2 bilinear GatherRed taps.
	uint tapCount = GetPcfTapCount(cascade);
	float invTapCount = rcp(float(tapCount));
	float litSum = 0.0;

	[loop] for (uint i = 0u; i < tapCount; ++i)
	{
		float r = sqrt((float(i) + 0.5) * invTapCount);
		float theta = float(i) * kGoldenAngle + ignAngle;
		float s, c;
		sincos(theta, s, c);

		float2 offsetUV = float2(c, s) * r * filterRadiusUV;
		float2 tapUV = clamp(shadowCoord.xy + offsetUV, vpUV.xz, vpUV.yw);
		float2 actualOffset = tapUV - shadowCoord.xy;
		float rpdbShift = min(dot(dz_dUV, actualOffset), 0.0);

		litSum += SampleBilinearPCF(cascade, tapUV, receiverZ + rpdbShift, vpUV);
	}

	float visibility = litSum * invTapCount;
	// Classify sharp sub-texel contact edges (2) separately from wide multi-texel penumbras (3) needing bilateral denoising.
	float texelMeters = metrics.w * kMetersPerUnit;
	float pixelClass = (penumbraMeters > 1.25 * texelMeters) ? 3.0 : 2.0;
	return float3(visibility, penumbraMeters, pixelClass);
}

[numthreads(8, 8, 1)] void main(
	uint3 dispatchID : SV_DispatchThreadID,
	uint3 groupID : SV_GroupID,
	uint3 groupThreadID : SV_GroupThreadID,
	uint groupIndex : SV_GroupIndex) {
	if (groupIndex == 0u) {
		s_tileClassMask = 0u;
		s_tanHalfAngle = ComputeEffectiveTanHalfAngle(LightDirAndMap.xyz);
	}

	const int2 pixel = int2(dispatchID.xy);
	const uint2 gtid = groupThreadID.xy;
	const int2 renderSize = int2(RenderDims.xy);
	const bool inBounds = all(pixel < renderSize);

	const uint cascadeCount = min(RenderDims.z, 3u);
	const float maxSplit = (cascadeCount == 1u) ? SplitDistances.x :
	                       (cascadeCount == 2u) ? SplitDistances.y :
	                                              SplitDistances.z;

	float canonicalDepth = 1.0;
	float linearDepth = 1e9;
	float3 posRelWS = float3(0.0, 0.0, 0.0);
	bool activePixel = false;

	if (inBounds && cascadeCount > 0u) {
		canonicalDepth = SharedData::DepthTexture.Load(int3(pixel, 0)).x;
		if (canonicalDepth < 0.999999) {
			linearDepth = SharedData::GetScreenDepth(canonicalDepth);
			if (linearDepth < maxSplit) {
				const float3 posView = ReconstructViewPos(pixel, canonicalDepth);
				posRelWS = FrameBuffer::ViewToWorld(posView, true);
				activePixel = true;
			}
		}
	}

	// Publish per-thread world-relative position into 8x8 LDS for zero-fetch receiver-plane derivatives.
	s_posRelAndDepth[gtid.y][gtid.x] = activePixel ? float4(posRelWS, canonicalDepth) : float4(0.0, 0.0, 0.0, 1.0);
	GroupMemoryBarrierWithGroupSync();

	uint pixelClass = 0u;  // 0 = lit/sky/far, 1 = umbra, 2 = penumbra
	float shadowVis = 1.0;
	float penumbraMeters = 0.0;

	if (activePixel) {
		const float3 posAbsWS = posRelWS + FrameBuffer::CameraPosAdjust.xyz;
		// First-person weapon/arms live within ~2.1 m of camera; skip RawMainDepth fetch for >98% of scene pixels.
		const bool isFirstPerson = (linearDepth < 150.0) ? FO4Depth::IsFirstPerson(RawMainDepth.Load(int3(pixel, 0)).x) : false;

		float3 deltaWSX, deltaWSY;
		const bool hasTangent = ComputeWorldTangentDeltasLDS(
			gtid, canonicalDepth, posRelWS, linearDepth, isFirstPerson, deltaWSX, deltaWSY);

		const float3 normalView = FO4GBuffer::DecodeViewNormal(GBufferNormal.Load(int3(pixel, 0)).xy);
		const float3 normalWS = normalize(FrameBuffer::ViewToWorld(normalView, false));

		const float matClassCode = GBufferMaterial.Load(int3(pixel, 0)).w * 255.0;
		const bool isHair = abs(matClassCode - 1.0) < 0.25;
		const bool isFoliage = abs(matClassCode - 253.0) < 0.25;
		const bool isSkin = abs(matClassCode - 5.0) < 0.25;
		const bool isPbrSubsurface = abs(matClassCode - 243.0) < 0.25;
		const float materialBiasScale = (isHair || isFoliage) ? 0.35 : (isSkin ? 0.65 : 1.0);

		const float3 lightDirWS = LightDirAndMap.xyz;
		const float NdotL = dot(normalWS, lightDirWS);
		const float tanHalfAngle = s_tanHalfAngle;

		// Phase P5-A (C-5): Strictly back-facing opaque non-SSS/non-foliage/non-hair/non-skin pixels receive zero
		// direct sunlight in DFLight (saturate(NdotL) == 0) -> skip all 36 PCSS blocker/PCF taps and cascade blends!
		if (!isFoliage && !isHair && !isSkin && !isPbrSubsurface && NdotL <= -0.02) {
			shadowVis = 0.0;
			penumbraMeters = 0.0;
			pixelClass = 1u;
		} else {
			// Static per-pixel IGN rotation (zero temporal shimmer without temporal denoiser).
			const float ignAngle = Random::InterleavedGradientNoise(float2(pixel), 0u) * Math::TAU;

			// Select primary cascade.
			uint primaryCascade = 0u;
			if (cascadeCount > 1u && linearDepth >= SplitDistances.x)
				primaryCascade = 1u;
			if (cascadeCount > 2u && linearDepth >= SplitDistances.y)
				primaryCascade = 2u;

			float2 primaryUV;
			float3 primaryResult = EvaluateCascadePCSS(
				primaryCascade, posAbsWS, normalWS, NdotL, materialBiasScale,
				hasTangent, deltaWSX, deltaWSY, tanHalfAngle, ignAngle, primaryUV);

			shadowVis = primaryResult.x;
			penumbraMeters = primaryResult.y;
			pixelClass = (uint)primaryResult.z;

			// Smooth cross-cascade blend within valid next-cascade bounds (eliminates 0.68 m pop).
			if (primaryCascade + 1u < cascadeCount) {
				float splitEnd = (primaryCascade == 0u) ? SplitDistances.x : SplitDistances.y;
				float blendWidth = max(SplitDistances.w, splitEnd * BiasAndBlend.y);
				float blendStart = max(splitEnd - blendWidth, 0.0);

				float4 vpPrimary = CascadeViewportUV[primaryCascade];
				float edgeDist = min(
					min(primaryUV.x - vpPrimary.x, vpPrimary.y - primaryUV.x),
					min(primaryUV.y - vpPrimary.z, vpPrimary.w - primaryUV.y));
				float edgeBlend = 1.0 - smoothstep(0.002, 0.025, edgeDist);
				float depthBlend = (blendWidth > 1e-3) ? smoothstep(blendStart, splitEnd, linearDepth) : 0.0;
				float blendT = max(depthBlend, edgeBlend);

				if (blendT > 0.001) {
					uint nextCascade = primaryCascade + 1u;
					float3 nextCheck = mul(WorldToShadow[nextCascade], float4(posAbsWS, 1.0)).xyz;
					float4 vpNext = CascadeViewportUV[nextCascade];
					if (nextCheck.x > vpNext.x && nextCheck.x < vpNext.y &&
						nextCheck.y > vpNext.z && nextCheck.y < vpNext.w) {
						float2 nextUV;
						float3 nextResult = EvaluateCascadePCSS(
							nextCascade, posAbsWS, normalWS, NdotL, materialBiasScale,
							hasTangent, deltaWSX, deltaWSY, tanHalfAngle, ignAngle, nextUV);

						shadowVis = lerp(shadowVis, nextResult.x, blendT);
						penumbraMeters = lerp(penumbraMeters, nextResult.y, blendT);
						pixelClass = max(pixelClass, (uint)nextResult.z);
					}
				}
			}

			// Phase FL2-2: Thin porous foliage canopy self-transmittance (RT=OFF parity with DXR Beer-Lambert transmission).
			// Converts penumbraMeters back into physical blocker distance (independent of sun angular radius & resolution):
			// shallow intra-crown leaf-on-leaf self-occlusion (< 4.5 m) transmits dappled sunlight; distant solid buildings/hills keep 0.0 umbra!
			if (isFoliage && shadowVis < 0.40) {
				float blockerMeters = penumbraMeters / max(tanHalfAngle, 0.002);
				float canopyTrans = 0.36 * (1.0 - smoothstep(0.3, 4.5, blockerMeters));
				shadowVis = max(shadowVis, canopyTrans);
			}
		}
	}

	if (inBounds) {
		float penumbraNorm = saturate(penumbraMeters / max(FilterParams.z, 0.01));
		OutputShadowMask[pixel] = float2(shadowVis, penumbraNorm);
	}

	InterlockedOr(s_tileClassMask, 1u << pixelClass);
	GroupMemoryBarrierWithGroupSync();

	if (groupIndex == 0u) {
		uint tileFlag = 0u;
		if ((s_tileClassMask & 8u) != 0u) {
			// Wide multi-texel penumbra present -> active tile for spatial bilateral denoising.
			tileFlag = 3u;
		} else if ((s_tileClassMask & 4u) != 0u || (s_tileClassMask == 3u)) {
			// Sharp contact edge / mixed lit+umbra only -> razor-sharp PCF preserved, bilateral skipped.
			tileFlag = 2u;
		} else if (s_tileClassMask == 2u) {
			tileFlag = 1u;  // Pure umbra early-out tile.
		} else {
			tileFlag = 0u;  // Pure lit/sky/far early-out tile.
		}
		OutputTileFlags[groupID.xy] = tileFlag;
	}
}
