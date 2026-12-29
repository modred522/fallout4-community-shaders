// SPDX-License-Identifier: GPL-3.0-only
// Phase 3 Real-Time GI: DDGI Bounce Irradiance (8x8 oct + 1px border) & Chebyshev Visibility (16x16 oct + 1px border)
// atlas update compute shaders with groupshared ray caching and single-pass octahedral gutter mirroring.

#include "FO4/GlobalIllumination/GIDDGICommon.hlsli"

cbuffer UpdateProbesCB : register(b0)
{
	int4 ProbeOrigin[3];
	float4 ProbeSpacings;  // xyz = spacing in FO4 units, w = irradianceGamma
	float4 RayRotRow0;
	float4 RayRotRow1;
	float4 RayRotRow2;
	float4 BlendParams;  // x = hysteresis, y = visExponent, z = changeThreshold, w = unused
	uint4 UpdateParams;  // x = raysPerProbe, y = sliceIndex [0..3], z = frameIndex, w = flags (bit1=forceWake)
};

StructuredBuffer<GIRayHit> InRayHits : register(t0);
Texture2D<float4> GIProbeState : register(t1);

bool DecodeProbeAndCheckActive(uint a_batchSlot, out uint2 o_atlasCoord, out uint o_cascade, out float o_stateFlag)
{
	uint probeLinear = a_batchSlot * kGiProbeBatchStride + UpdateParams.y;
	o_cascade = probeLinear / kGiProbesPerCascade;
	uint rem = probeLinear - o_cascade * kGiProbesPerCascade;
	uint localZ = rem / (kGiProbeDimX * kGiProbeDimY);
	uint remXY = rem - localZ * (kGiProbeDimX * kGiProbeDimY);
	uint localY = remXY / kGiProbeDimX;
	uint localX = remXY - localY * kGiProbeDimX;

	int3 worldProbe = ProbeOrigin[o_cascade].xyz + int3(localX, localY, localZ);
	uint3 physProbe = GiWorldProbeToPhys(worldProbe);
	o_atlasCoord = GiProbeAtlasCoord(physProbe, o_cascade);

	float4 state = GIProbeState.Load(int3(o_atlasCoord, 0));
	o_stateFlag = state.w;

	bool isInactive = (state.w > 1.5);
	bool forceWake = (UpdateParams.w & 2u) != 0u;
	bool periodicWake = (((UpdateParams.z >> 2u) & 7u) == (a_batchSlot & 7u));
	return !(isInactive && !forceWake && !periodicWake);
}

#ifdef CS_UPDATE_BOUNCE

RWTexture2D<float3> GIBounceAtlasUAV : register(u0);

groupshared float4 gs_rayRadDist[kGiMaxRaysPerProbe];
groupshared float3 gs_rayDir[kGiMaxRaysPerProbe];
groupshared float3 gs_tileOut[kGiBounceTile][kGiBounceTile];

[numthreads(8, 8, 1)] void CS_UpdateDDGIBounce(
	uint3 a_groupId : SV_GroupID,
	uint3 a_gtid : SV_GroupThreadID,
	uint a_gidx : SV_GroupIndex) {
	uint batchSlot = a_groupId.x;
	if (batchSlot >= kGiProbeBatchCount)
		return;

	uint2 atlasCoord;
	uint cascade;
	float stateFlag;
	if (!DecodeProbeAndCheckActive(batchSlot, atlasCoord, cascade, stateFlag))
		return;

	uint raysPerProbe = min(UpdateParams.x, kGiMaxRaysPerProbe);
	uint rayBase = batchSlot * kGiMaxRaysPerProbe;

	// Coalesced cooperative load of all rays for this probe into groupshared memory.
	for (uint r = a_gidx; r < raysPerProbe; r += 64u) {
		GIRayHit h = InRayHits[rayBase + r];
		gs_rayRadDist[r] = float4(h.radiance, h.hitDist);
		float3 localDir = GiSphericalFibonacci(r, raysPerProbe);
		gs_rayDir[r] = normalize(float3(
			dot(RayRotRow0.xyz, localDir),
			dot(RayRotRow1.xyz, localDir),
			dot(RayRotRow2.xyz, localDir)));
	}
	GroupMemoryBarrierWithGroupSync();

	uint2 tilePixel = atlasCoord * kGiBounceTile + a_gtid.xy;
	bool isInterior = (a_gtid.x >= 1u && a_gtid.x <= kGiBounceInner && a_gtid.y >= 1u && a_gtid.y <= kGiBounceInner);

	if (isInterior) {
		float2 oct = ((float2(a_gtid.xy - 1u) + 0.5) / float(kGiBounceInner)) * 2.0 - 1.0;
		float3 texelDir = GiOctDecode(oct);

		float3 sumRad = float3(0.0, 0.0, 0.0);
		float sumW = 0.0;
		for (uint i = 0u; i < raysPerProbe; ++i) {
			float4 rd = gs_rayRadDist[i];
			// Skip inside-solid backface hits from bounce integration.
			if (rd.w < 0.0)
				continue;
			float w = max(0.0, dot(texelDir, gs_rayDir[i]));
			if (w > 1e-4) {
				// Denominator sums ALL non-backface rays (including sky misses with rd.rgb == 0),
				// keeping E_bounce strictly in FO4 Lambertian radiance/PI units and orthogonal to Skylighting.
				sumRad += rd.rgb * w;
				sumW += w;
			}
		}

		float3 newIrr = (sumW > 1e-5) ? (sumRad / sumW) : float3(0.0, 0.0, 0.0);
		newIrr = (any(isnan(newIrr)) || any(isinf(newIrr))) ? float3(0.0, 0.0, 0.0) : clamp(newIrr, 0.0, 64.0);

		float gamma = max(ProbeSpacings.w, 1.0);
		float invGamma = 1.0 / gamma;

		// Blend temporally in LINEAR space (unbiased Monte Carlo, avoiding Jensen darkening on x^(1/5)),
		// then store in perceptual gamma-5 space for smooth spatial bilinear interpolation (Majercik 2019 §4.4).
		float3 prevEncoded = max(0.0, GIBounceAtlasUAV[tilePixel]);
		float3 prevLinear = pow(prevEncoded, gamma);

		float h = (stateFlag < 0.5) ? 0.0 : BlendParams.x;
		// Gate adaptive hysteresis acceleration in LINEAR luminance space (never on gamma-5 pow(x, 0.2), which
		// amplifies dark-end Monte Carlo noise 0.000 <-> 0.007 into a 0.37 spike that strobes distant Cascade 2 probes).
		// True lighting cuts (time/weather/cell transitions) already trigger CPU coldStart -> stateFlag == 0.
		if (stateFlag >= 0.5) {
			float prevLum = dot(prevLinear, float3(0.2126, 0.7152, 0.0722));
			float newLum = dot(newIrr, float3(0.2126, 0.7152, 0.0722));
			float absDiff = abs(newLum - prevLum);
			float relDiff = absDiff / max(max(prevLum, newLum), 0.08);
			if (relDiff > 0.50 && absDiff > 0.04)
				h = max(0.75, h - 0.15);
		}

		float3 mergedLinear = lerp(newIrr, prevLinear, h);
		float3 merged = pow(max(0.0, mergedLinear), invGamma);
		gs_tileOut[a_gtid.y][a_gtid.x] = merged;
		GIBounceAtlasUAV[tilePixel] = merged;
	}
	GroupMemoryBarrierWithGroupSync();

	// Single-pass exact 1-pixel octahedral gutter border copy for seamless hardware bilinear sampling.
	if (!isInterior) {
		uint2 src = a_gtid.xy;
		if (a_gtid.x == 0u && a_gtid.y == 0u)
			src = uint2(kGiBounceInner, kGiBounceInner);
		else if (a_gtid.x == kGiBounceTile - 1u && a_gtid.y == 0u)
			src = uint2(1u, kGiBounceInner);
		else if (a_gtid.x == 0u && a_gtid.y == kGiBounceTile - 1u)
			src = uint2(kGiBounceInner, 1u);
		else if (a_gtid.x == kGiBounceTile - 1u && a_gtid.y == kGiBounceTile - 1u)
			src = uint2(1u, 1u);
		else if (a_gtid.y == 0u)
			src = uint2(kGiBounceInner + 1u - a_gtid.x, 1u);
		else if (a_gtid.y == kGiBounceTile - 1u)
			src = uint2(kGiBounceInner + 1u - a_gtid.x, kGiBounceInner);
		else if (a_gtid.x == 0u)
			src = uint2(1u, kGiBounceInner + 1u - a_gtid.y);
		else if (a_gtid.x == kGiBounceTile - 1u)
			src = uint2(kGiBounceInner, kGiBounceInner + 1u - a_gtid.y);

		GIBounceAtlasUAV[tilePixel] = gs_tileOut[src.y][src.x];
	}
}

#endif

#ifdef CS_UPDATE_VISIBILITY

RWTexture2D<float2> GIVisibilityAtlasUAV : register(u0);

groupshared float gs_rayDist[kGiMaxRaysPerProbe];
groupshared float3 gs_rayDirV[kGiMaxRaysPerProbe];
groupshared float2 gs_visTileOut[kGiVisTile][kGiVisTile];

[numthreads(16, 16, 1)] void CS_UpdateDDGIVisibility(
	uint3 a_groupId : SV_GroupID,
	uint3 a_gtid : SV_GroupThreadID,
	uint a_gidx : SV_GroupIndex) {
	uint batchSlot = a_groupId.x;
	if (batchSlot >= kGiProbeBatchCount)
		return;

	uint2 atlasCoord;
	uint cascade;
	float stateFlag;
	if (!DecodeProbeAndCheckActive(batchSlot, atlasCoord, cascade, stateFlag))
		return;

	uint raysPerProbe = min(UpdateParams.x, kGiMaxRaysPerProbe);
	uint rayBase = batchSlot * kGiMaxRaysPerProbe;
	float invSpacing = 1.0 / max(GiCascadeSpacing(cascade, ProbeSpacings.xyz), 1.0);

	if (a_gidx < raysPerProbe) {
		float rawDist = InRayHits[rayBase + a_gidx].hitDist;
		gs_rayDist[a_gidx] = (rawDist < 0.0) ? -1.0 : min(rawDist * invSpacing, kGiVisMaxNormDist);
		float3 localDir = GiSphericalFibonacci(a_gidx, raysPerProbe);
		gs_rayDirV[a_gidx] = normalize(float3(
			dot(RayRotRow0.xyz, localDir),
			dot(RayRotRow1.xyz, localDir),
			dot(RayRotRow2.xyz, localDir)));
	}
	GroupMemoryBarrierWithGroupSync();

	uint2 tilePixel = atlasCoord * kGiVisTile + a_gtid.xy;
	bool isInterior = (a_gtid.x >= 1u && a_gtid.x <= kGiVisInner && a_gtid.y >= 1u && a_gtid.y <= kGiVisInner);

	if (isInterior) {
		float2 oct = ((float2(a_gtid.xy - 1u) + 0.5) / float(kGiVisInner)) * 2.0 - 1.0;
		float3 texelDir = GiOctDecode(oct);

		float sumD = 0.0;
		float sumD2 = 0.0;
		float sumW = 0.0;
		float visExp = BlendParams.y;

		for (uint i = 0u; i < raysPerProbe; ++i) {
			float d = gs_rayDist[i];
			if (d < 0.0)
				continue;
			float dp = max(0.0, dot(texelDir, gs_rayDirV[i]));
			if (dp > 1e-4) {
				float w = pow(dp, visExp);
				sumD += d * w;
				sumD2 += (d * d) * w;
				sumW += w;
			}
		}

		float2 newMoments = (sumW > 1e-6) ? float2(sumD / sumW, sumD2 / sumW) : float2(kGiVisMaxNormDist, kGiVisMaxNormDist * kGiVisMaxNormDist);
		float2 prevMoments = GIVisibilityAtlasUAV[tilePixel];
		float h = (stateFlag < 0.5) ? 0.0 : BlendParams.x;
		float2 merged = lerp(newMoments, prevMoments, h);
		gs_visTileOut[a_gtid.y][a_gtid.x] = merged;
		GIVisibilityAtlasUAV[tilePixel] = merged;
	}
	GroupMemoryBarrierWithGroupSync();

	if (!isInterior) {
		uint2 src = a_gtid.xy;
		if (a_gtid.x == 0u && a_gtid.y == 0u)
			src = uint2(kGiVisInner, kGiVisInner);
		else if (a_gtid.x == kGiVisTile - 1u && a_gtid.y == 0u)
			src = uint2(1u, kGiVisInner);
		else if (a_gtid.x == 0u && a_gtid.y == kGiVisTile - 1u)
			src = uint2(kGiVisInner, 1u);
		else if (a_gtid.x == kGiVisTile - 1u && a_gtid.y == kGiVisTile - 1u)
			src = uint2(1u, 1u);
		else if (a_gtid.y == 0u)
			src = uint2(kGiVisInner + 1u - a_gtid.x, 1u);
		else if (a_gtid.y == kGiVisTile - 1u)
			src = uint2(kGiVisInner + 1u - a_gtid.x, kGiVisInner);
		else if (a_gtid.x == 0u)
			src = uint2(1u, kGiVisInner + 1u - a_gtid.y);
		else if (a_gtid.x == kGiVisTile - 1u)
			src = uint2(kGiVisInner, kGiVisInner + 1u - a_gtid.y);

		GIVisibilityAtlasUAV[tilePixel] = gs_visTileOut[src.y][src.x];
	}
}

#endif
