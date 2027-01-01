// SPDX-License-Identifier: GPL-3.0-only
// Phase 3 Real-Time GI: Shared 3-cascade 24x24x10 toroidal DDGI probe volume helpers
// (Majercik et al., JCGT 2019 "Dynamic Diffuse Global Illumination with Ray-Traced Irradiance Fields"
//  & JCGT 2021 "Scaling Probe-Based Real-Time Dynamic Global Illumination for Production").
// Single authoritative probe sampling & octahedral math shared by DFComposite, GISurfaceRelightCS, and GIVoxelDebugPS.

#ifndef FO4_GI_DDGI_COMMON_HLSLI
#define FO4_GI_DDGI_COMMON_HLSLI

static const uint kGiProbeCascadeCount = 3u;
static const uint kGiProbeDimX = 24u;
static const uint kGiProbeDimY = 24u;
static const uint kGiProbeDimZ = 10u;
static const uint kGiProbesPerCascade = 5760u;  // 24 * 24 * 10
static const uint kGiTotalProbes = 17280u;      // 3 * 5760
static const uint kGiAtlasCols = 240u;          // 24 * 10 (physX + physZ * 24)
static const uint kGiAtlasRows = 72u;           // 3 * 24  (cascade * 24 + physY)

static const uint kGiBounceInner = 6u;
static const uint kGiBounceTile = 8u;  // 6x6 + 1px border -> 1920 x 576 R11G11B10_FLOAT (4.42 MB)
static const uint kGiVisInner = 14u;
static const uint kGiVisTile = 16u;  // 14x14 + 1px border -> 3840 x 1152 RG16_FLOAT (17.69 MB)

static const uint kGiMaxRaysPerProbe = 128u;
static const uint kGiProbeBatchStride = 4u;
static const uint kGiProbeBatchCount = 4320u;  // kGiTotalProbes / 4 updated per frame

static const float kGiProbeStateUninit = 0.0;
static const float kGiProbeStateActive = 1.0;
static const float kGiProbeStateInactive = 2.0;

// Chebyshev visibility distances are stored normalized by cascade probe spacing in [0, 1.5]
// so meanDistSq <= 2.25 never overflows RG16_FLOAT even at 12 m cascade spacing.
static const float kGiVisMaxNormDist = 1.5;

// Pluggable ray-trace backend contract (16 B/ray):
//   hitDist < 0.0  -> probe started inside solid geometry (backface exit dist = -hitDist)
//   hitDist >= 0.0 -> front-facing surface hit distance (FO4 units) or maxRayDist for open sky miss
struct GIRayHit
{
	float3 radiance;
	float hitDist;
};

float2 GiSignNotZero(float2 a_v)
{
	return float2((a_v.x >= 0.0) ? 1.0 : -1.0, (a_v.y >= 0.0) ? 1.0 : -1.0);
}

// Cigolle et al. (JCGT 2014) octahedral mapping: unit 3D direction <-> [-1, 1]^2.
float2 GiOctEncode(float3 a_dir)
{
	float l1 = abs(a_dir.x) + abs(a_dir.y) + abs(a_dir.z);
	float2 p = a_dir.xy / max(l1, 1e-6);
	if (a_dir.z < 0.0)
		p = (1.0 - abs(p.yx)) * GiSignNotZero(p);
	return p;
}

float3 GiOctDecode(float2 a_oct)
{
	float3 v = float3(a_oct.x, a_oct.y, 1.0 - abs(a_oct.x) - abs(a_oct.y));
	if (v.z < 0.0)
		v.xy = (1.0 - abs(v.yx)) * GiSignNotZero(v.xy);
	return normalize(v);
}

// Golden-angle spherical Fibonacci direction for ray index a_idx in [0, a_count - 1] (Majercik 2019 §4.1).
float3 GiSphericalFibonacci(uint a_idx, uint a_count)
{
	const float kPhi = 1.61803398875;
	float z = 1.0 - (2.0 * float(a_idx) + 1.0) / float(a_count);
	float r = sqrt(saturate(1.0 - z * z));
	float theta = 6.28318530718 * frac(float(a_idx) / kPhi);
	return float3(cos(theta) * r, sin(theta) * r, z);
}

// Positive modulo for arbitrary signed world probe coordinates into [0..23, 0..23, 0..9].
uint3 GiWorldProbeToPhys(int3 a_worldProbe)
{
	int3 d = int3(kGiProbeDimX, kGiProbeDimY, kGiProbeDimZ);
	int3 m = a_worldProbe % d;
	m += int3(m.x < 0 ? d.x : 0, m.y < 0 ? d.y : 0, m.z < 0 ? d.z : 0);
	return uint3(m);
}

uint2 GiProbeAtlasCoord(uint3 a_physProbe, uint a_cascade)
{
	return uint2(a_physProbe.x + a_physProbe.z * kGiProbeDimX, a_cascade * kGiProbeDimY + a_physProbe.y);
}

float2 GiProbeOctUV(uint2 a_atlasCoord, float3 a_dir, uint a_innerSize, uint a_tileSize, float2 a_invAtlasDims)
{
	float2 oct01 = GiOctEncode(a_dir) * 0.5 + 0.5;
	float2 tileOriginPx = float2(a_atlasCoord) * float(a_tileSize);
	return (tileOriginPx + 1.0 + oct01 * float(a_innerSize)) * a_invAtlasDims;
}

float GiCascadeSpacing(uint a_cascade, float3 a_spacings)
{
	if (a_cascade == 0u)
		return a_spacings.x;
	if (a_cascade == 1u)
		return a_spacings.y;
	return a_spacings.z;
}

// Evaluates one DDGI cascade at worldPosAbs with Majercik 2019 Chebyshev visibility,
// smooth backface weighting, crush threshold, and perceptual gamma decode.
// Returns xyz = bounce irradiance/PI (exact FO4 radiance unit), w = total normalized weight (>0 if valid).
float4 GiSampleCascadeBounce(
	uint a_cascade,
	float3 a_worldPosAbs,
	float3 a_normalWS,
	float3 a_viewDirWS,
	int3 a_probeOrigin,
	float a_spacing,
	float a_normalBiasFrac,
	float a_viewBiasFrac,
	float a_irradianceGamma,
	Texture2D<float3> a_bounceAtlas,
	Texture2D<float2> a_visAtlas,
	Texture2D<float4> a_probeState,
	SamplerState a_linearClamp)
{
	float invSpacing = 1.0 / max(a_spacing, 1.0);
	// Majercik 2019 §4.2 surface bias along outward normal + surface-to-camera (-viewDirWS).
	float3 biasedPos = a_worldPosAbs + (a_normalWS * a_normalBiasFrac - a_viewDirWS * a_viewBiasFrac) * a_spacing;

	float3 gridCoord = biasedPos * invSpacing - float3(a_probeOrigin) - 0.5;
	int3 baseLocal = int3(floor(gridCoord));
	float3 alpha = saturate(gridCoord - float3(baseLocal));

	if (any(baseLocal < 0) || baseLocal.x >= int(kGiProbeDimX - 1u) ||
		baseLocal.y >= int(kGiProbeDimY - 1u) || baseLocal.z >= int(kGiProbeDimZ - 1u)) {
		return float4(0.0, 0.0, 0.0, 0.0);
	}

	const float2 kInvBounceDims = float2(1.0 / float(kGiAtlasCols * kGiBounceTile), 1.0 / float(kGiAtlasRows * kGiBounceTile));
	const float2 kInvVisDims = float2(1.0 / float(kGiAtlasCols * kGiVisTile), 1.0 / float(kGiAtlasRows * kGiVisTile));

	float3 sumIrradiance = 0.0;
	float sumWeight = 0.0;

	[loop] for (uint i = 0u; i < 8u; ++i)
	{
		int3 offset = int3(i & 1u, (i >> 1u) & 1u, (i >> 2u) & 1u);
		int3 worldProbe = a_probeOrigin + baseLocal + offset;
		uint3 physProbe = GiWorldProbeToPhys(worldProbe);
		uint2 atlasCoord = GiProbeAtlasCoord(physProbe, a_cascade);

		float4 state = a_probeState.Load(int3(atlasCoord, 0));
		// Skip uninitialized (0) and inactive/sleeping (2) probes.
		if (state.w < 0.5 || state.w > 1.5)
			continue;

		float3 probePos = (float3(worldProbe) + 0.5) * a_spacing + state.xyz;

		// Trilinear weight from cage alpha (applied AFTER occlusion crush per Majercik 2019 Listing 4 / RTXGI SDK).
		float3 tri = lerp(1.0 - alpha, alpha, float3(offset));
		float trilinear = max(tri.x * tri.y * tri.z, 1e-4);

		// Smooth backface weight (Majercik 2019 Eq. 4) using un-biased shading point.
		float3 toProbeUnbiased = probePos - a_worldPosAbs;
		float distUnbiased = max(length(toProbeUnbiased), 1e-4);
		float wrapDot = dot(toProbeUnbiased / distUnbiased, a_normalWS) * 0.5 + 0.5;
		float occWeight = wrapDot * wrapDot + 0.2;

		// Chebyshev visibility test (Majercik 2019 Eq. 5) in spacing-normalized units.
		float3 biasedToProbe = biasedPos - probePos;
		float distUnits = max(length(biasedToProbe), 1e-4);
		float distNorm = distUnits * invSpacing;
		float3 dirFromProbe = biasedToProbe / distUnits;

		float2 visUV = GiProbeOctUV(atlasCoord, dirFromProbe, kGiVisInner, kGiVisTile, kInvVisDims);
		float2 moments = a_visAtlas.SampleLevel(a_linearClamp, visUV, 0.0);
		float mean = moments.x;
		float variance = max(moments.y - mean * mean, 0.0);

		float chebyshev = 1.0;
		if (distNorm > mean) {
			float diff = distNorm - mean;
			chebyshev = variance / (variance + diff * diff + 1e-4);
			chebyshev = max(chebyshev * chebyshev * chebyshev, 0.0);
		}
		occWeight *= chebyshev;

		// Majercik 2019 §4.5 tiny-weight crush on visibility/backface ONLY (never crushing valid low-trilinear probes!).
		const float kCrushThreshold = 0.2;
		if (occWeight < kCrushThreshold) {
			occWeight *= (occWeight * occWeight) * (1.0 / (kCrushThreshold * kCrushThreshold));
		}

		float weight = max(trilinear * occWeight, 1e-6);

		float2 bounceUV = GiProbeOctUV(atlasCoord, a_normalWS, kGiBounceInner, kGiBounceTile, kInvBounceDims);
		float3 encodedIrr = max(0.0, a_bounceAtlas.SampleLevel(a_linearClamp, bounceUV, 0.0));
		float3 linearIrr = pow(encodedIrr, a_irradianceGamma * 0.5);
		sumIrradiance += linearIrr * weight;
		sumWeight += weight;
	}

	if (sumWeight <= 1e-5)
		return float4(0.0, 0.0, 0.0, 0.0);

	// Complete perceptual gamma decoding (half applied before weighted average, square after -> exact Majercik 2019 §4.4).
	float3 blended = sumIrradiance / sumWeight;
	return float4(blended * blended, sumWeight);
}

// Samples the 3-cascade DDGI volume with smooth outer-border cascade cross-fading (zero cascade seams).
// Selects cascade index via scalar math first so FXC compiles at most 2 compact [loop] evaluations instead of 48 unrolled copies.
float3 GiSampleDDGIBounceFromTextures(
	float3 a_worldPosAbs,
	float3 a_normalWS,
	float3 a_viewDirWS,
	int4 a_probeOrigins[3],
	float3 a_spacings,
	float a_normalBiasFrac,
	float a_viewBiasFrac,
	float a_irradianceGamma,
	Texture2D<float3> a_bounceAtlas,
	Texture2D<float2> a_visAtlas,
	Texture2D<float4> a_probeState,
	SamplerState a_linearClamp,
	out uint o_selectedCascade)
{
	o_selectedCascade = 3u;
	const float3 kMaxLocal = float3(float(kGiProbeDimX - 1u), float(kGiProbeDimY - 1u), float(kGiProbeDimZ - 1u));
	// Inner cascades (C0, C1) keep a 1.10-probe guard band from their outer boundary so newly scrolled
	// 1-probe uninitialized slabs stay seamlessly covered by the converged coarser cascade during warmup.
	const float kInnerMinEdge = 1.10;
	const float kInnerBlendEnd = 2.75;
	const float kOuterFadeEnd = 3.05;

	uint c0 = 3u;
	float edge0 = 0.0;
	[unroll] for (uint c = 0u; c < kGiProbeCascadeCount; ++c)
	{
		float spacing = GiCascadeSpacing(c, a_spacings);
		float3 local = a_worldPosAbs / spacing - float3(a_probeOrigins[c].xyz) - 0.5;
		float3 dMin = local;
		float3 dMax = kMaxLocal - local;
		float edge = min(min(dMin.x, min(dMin.y, dMin.z)), min(dMax.x, min(dMax.y, dMax.z)));
		float minEdge = (c + 1u < kGiProbeCascadeCount) ? kInnerMinEdge : 0.05;
		if (edge > minEdge && c0 == 3u) {
			c0 = c;
			edge0 = edge;
		}
	}

	if (c0 >= kGiProbeCascadeCount)
		return float3(0.0, 0.0, 0.0);

	float s0 = GiCascadeSpacing(c0, a_spacings);
	int3 orig0 = (c0 == 0u) ? a_probeOrigins[0].xyz : ((c0 == 1u) ? a_probeOrigins[1].xyz : a_probeOrigins[2].xyz);
	float4 primary = GiSampleCascadeBounce(
		c0, a_worldPosAbs, a_normalWS, a_viewDirWS,
		orig0, s0, a_normalBiasFrac, a_viewBiasFrac, a_irradianceGamma,
		a_bounceAtlas, a_visAtlas, a_probeState, a_linearClamp);

	if (primary.w > 1e-5)
		o_selectedCascade = c0;

	bool needFallback = (primary.w <= 1e-5 || edge0 < kInnerBlendEnd) && (c0 + 1u < kGiProbeCascadeCount);
	[branch] if (needFallback)
	{
		uint c1 = c0 + 1u;
		float s1 = GiCascadeSpacing(c1, a_spacings);
		int3 orig1 = (c1 == 1u) ? a_probeOrigins[1].xyz : a_probeOrigins[2].xyz;
		float4 fallback = GiSampleCascadeBounce(
			c1, a_worldPosAbs, a_normalWS, a_viewDirWS,
			orig1, s1, a_normalBiasFrac, a_viewBiasFrac, a_irradianceGamma,
			a_bounceAtlas, a_visAtlas, a_probeState, a_linearClamp);
		if (primary.w <= 1e-5) {
			if (fallback.w > 1e-5) {
				o_selectedCascade = c1;
				return fallback.xyz;
			}
			return float3(0.0, 0.0, 0.0);
		}
		if (fallback.w > 1e-5) {
			float t = smoothstep(kInnerMinEdge, kInnerBlendEnd, edge0);
			return lerp(fallback.xyz, primary.xyz, t);
		}
	}

	if (primary.w <= 1e-5)
		return float3(0.0, 0.0, 0.0);

	// Smoothly fade outermost Cascade 2 over its outer 3 probe cells (~162..216 m) instead of clipping hard.
	float outerFade = (c0 == kGiProbeCascadeCount - 1u) ? smoothstep(0.05, kOuterFadeEnd, edge0) : 1.0;
	return primary.xyz * outerFade;
}

// Phase 5 Interior Volumetric Air Irradiance: evaluates low-frequency indirect room light at an arbitrary air point
// (no surface normal offset, no backface wrap bias) while retaining Chebyshev visibility so probes behind thin walls
// never leak cross-room glow into adjacent dark rooms. Sampling along +viewDirWS captures forward-scattered room glow.
float4 GiSampleCascadeAir(
	uint a_cascade,
	float3 a_worldPosAbs,
	float3 a_sampleDirWS,
	int3 a_probeOrigin,
	float a_spacing,
	float a_irradianceGamma,
	Texture2D<float3> a_bounceAtlas,
	Texture2D<float2> a_visAtlas,
	Texture2D<float4> a_probeState,
	SamplerState a_linearClamp)
{
	float invSpacing = 1.0 / max(a_spacing, 1.0);
	float3 gridCoord = a_worldPosAbs * invSpacing - float3(a_probeOrigin) - 0.5;
	int3 baseLocal = int3(floor(gridCoord));
	float3 alpha = saturate(gridCoord - float3(baseLocal));

	if (any(baseLocal < 0) || baseLocal.x >= int(kGiProbeDimX - 1u) ||
		baseLocal.y >= int(kGiProbeDimY - 1u) || baseLocal.z >= int(kGiProbeDimZ - 1u)) {
		return float4(0.0, 0.0, 0.0, 0.0);
	}

	const float2 kInvBounceDims = float2(1.0 / float(kGiAtlasCols * kGiBounceTile), 1.0 / float(kGiAtlasRows * kGiBounceTile));
	const float2 kInvVisDims = float2(1.0 / float(kGiAtlasCols * kGiVisTile), 1.0 / float(kGiAtlasRows * kGiVisTile));

	float3 sumIrradiance = 0.0;
	float sumWeight = 0.0;
	float sumVis = 0.0;
	float sumTri = 0.0;

	[loop] for (uint i = 0u; i < 8u; ++i)
	{
		int3 offset = int3(i & 1u, (i >> 1u) & 1u, (i >> 2u) & 1u);
		int3 worldProbe = a_probeOrigin + baseLocal + offset;
		uint3 physProbe = GiWorldProbeToPhys(worldProbe);
		uint2 atlasCoord = GiProbeAtlasCoord(physProbe, a_cascade);

		float4 state = a_probeState.Load(int3(atlasCoord, 0));
		if (state.w < 0.5 || state.w > 1.5)
			continue;

		float3 probePos = (float3(worldProbe) + 0.5) * a_spacing + state.xyz;
		float3 tri = lerp(1.0 - alpha, alpha, float3(offset));
		float trilinear = max(tri.x * tri.y * tri.z, 1e-4);

		float3 fromProbe = a_worldPosAbs - probePos;
		float distUnits = max(length(fromProbe), 1e-4);
		float distNorm = distUnits * invSpacing;
		float3 dirFromProbe = fromProbe / distUnits;

		float2 visUV = GiProbeOctUV(atlasCoord, dirFromProbe, kGiVisInner, kGiVisTile, kInvVisDims);
		float2 moments = a_visAtlas.SampleLevel(a_linearClamp, visUV, 0.0);
		float mean = moments.x;
		float variance = max(moments.y - mean * mean, 0.0);

		float chebyshev = 1.0;
		if (distNorm > mean) {
			float diff = distNorm - mean;
			chebyshev = variance / (variance + diff * diff + 1e-4);
			chebyshev = max(chebyshev * chebyshev * chebyshev, 0.0);
		}
		// Majercik 2019 crush threshold: drive wall-occluded probes toward 0 instead of letting 1e-6/1e-6 cancel out.
		const float kCrushThreshold = 0.2;
		if (chebyshev < kCrushThreshold) {
			chebyshev *= (chebyshev * chebyshev) / (kCrushThreshold * kCrushThreshold);
		}

		sumVis += trilinear * chebyshev;
		sumTri += trilinear;

		float weight = max(trilinear * chebyshev, 1e-6);
		float2 bounceUV = GiProbeOctUV(atlasCoord, a_sampleDirWS, kGiBounceInner, kGiBounceTile, kInvBounceDims);
		float3 encodedIrr = max(0.0, a_bounceAtlas.SampleLevel(a_linearClamp, bounceUV, 0.0));
		float3 linearIrr = pow(encodedIrr, a_irradianceGamma * 0.5);
		sumIrradiance += linearIrr * weight;
		sumWeight += weight;
	}

	if (sumWeight <= 1e-5 || sumTri <= 1e-5)
		return float4(0.0, 0.0, 0.0, 0.0);

	// Attenuate by mean Chebyshev visibility so fully wall-occluded dark corners do not inherit adjacent hall radiance.
	float visAtten = smoothstep(0.02, 0.35, saturate(sumVis / sumTri));
	float3 blended = sumIrradiance / sumWeight;
	return float4((blended * blended) * visAtten, sumWeight);
}

float3 GiSampleAirIrradiance(
	float3 a_worldPosAbs,
	float3 a_sampleDirWS,
	int4 a_probeOrigins[3],
	float3 a_spacings,
	float a_irradianceGamma,
	Texture2D<float3> a_bounceAtlas,
	Texture2D<float2> a_visAtlas,
	Texture2D<float4> a_probeState,
	SamplerState a_linearClamp)
{
	const float3 kMaxLocal = float3(float(kGiProbeDimX - 1u), float(kGiProbeDimY - 1u), float(kGiProbeDimZ - 1u));
	uint c0 = 3u;
	float edge0 = 0.0;
	[unroll] for (uint c = 0u; c < kGiProbeCascadeCount; ++c)
	{
		float spacing = GiCascadeSpacing(c, a_spacings);
		float3 local = a_worldPosAbs / spacing - float3(a_probeOrigins[c].xyz) - 0.5;
		float3 dMin = local;
		float3 dMax = kMaxLocal - local;
		float edge = min(min(dMin.x, min(dMin.y, dMin.z)), min(dMax.x, min(dMax.y, dMax.z)));
		if (edge > 0.05 && c0 == 3u) {
			c0 = c;
			edge0 = edge;
		}
	}
	if (c0 >= kGiProbeCascadeCount)
		return float3(0.0, 0.0, 0.0);

	float s0 = GiCascadeSpacing(c0, a_spacings);
	int3 orig0 = (c0 == 0u) ? a_probeOrigins[0].xyz : ((c0 == 1u) ? a_probeOrigins[1].xyz : a_probeOrigins[2].xyz);
	float4 primary = GiSampleCascadeAir(c0, a_worldPosAbs, a_sampleDirWS, orig0, s0, a_irradianceGamma,
		a_bounceAtlas, a_visAtlas, a_probeState, a_linearClamp);
	if (primary.w <= 1e-5 && c0 + 1u < kGiProbeCascadeCount) {
		uint c1 = c0 + 1u;
		float s1 = GiCascadeSpacing(c1, a_spacings);
		int3 orig1 = (c1 == 1u) ? a_probeOrigins[1].xyz : a_probeOrigins[2].xyz;
		float4 fallback = GiSampleCascadeAir(c1, a_worldPosAbs, a_sampleDirWS, orig1, s1, a_irradianceGamma,
			a_bounceAtlas, a_visAtlas, a_probeState, a_linearClamp);
		return (fallback.w > 1e-5) ? fallback.xyz : float3(0.0, 0.0, 0.0);
	}
	return (primary.w > 1e-5) ? primary.xyz : float3(0.0, 0.0, 0.0);
}

#endif
