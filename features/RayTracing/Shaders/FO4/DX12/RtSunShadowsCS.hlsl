// SPDX-License-Identifier: GPL-3.0-only
// Phase D2a SM6.6 DXR 1.1 Physical Sun/Moon Soft Shadow Ray Trace.
// Traces 1-spp blue-noise-jittered sun cone ray against the 5-layer TLAS (incl. 2 km .snan skyline & alpha cutouts),
// outputting raw (visibility [0..1], physical penumbra radius in FO4 units) for RtShadowDenoiseCS.

#include "RtCommon.hlsli"

struct SunShadowRootConstants
{
	uint width;
	uint height;
	uint outRawUav;  // RG16F: x = vis (0 or 1), y = penumbraRadiusUnits (0 when unoccluded or backfacing)
	uint flags;      // bit 0 = halfRes
	uint pad[12];
};

ConstantBuffer<SunShadowRootConstants> g_rc : register(b0, space0);
ConstantBuffer<RtFrameCB> g_cam : register(b1, space0);
RaytracingAccelerationStructure g_sceneTlas : register(t0, space0);

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID) {
	if (a_dtid.x >= g_rc.width || a_dtid.y >= g_rc.height)
		return;

	RWTexture2D<float2> outRaw = ResourceDescriptorHeap[g_rc.outRawUav];

	// Skip in closed interiors or when sun radiance is negligible (ShowSky interiors with sun stay active!)
	if (!HasActiveSun(g_cam) || g_cam.SceneSrvs.w == kInvalidDescriptor) {
		outRaw[a_dtid.xy] = float2(1.0, 0.0);
		return;
	}

	uint scale = ((g_rc.flags & 1u) != 0u) ? 2u : 1u;
	int2 fullPx = min(int2(a_dtid.xy * scale), max(int2(g_cam.RenderAndPrevDims.xy) - 1, int2(0, 0)));

	Texture2D<float> depthTex = ResourceDescriptorHeap[g_cam.SceneSrvs.w];
	float hwDepth = depthTex.Load(int3(fullPx, 0));
	if (!IsValidWorldDepth(hwDepth)) {
		outRaw[a_dtid.xy] = float2(1.0, 0.0);
		return;
	}

	float3 sunDir = normalize(g_cam.SunDirAndTanRadius.xyz);
	float sunTanR = clamp(g_cam.SunDirAndTanRadius.w, 0.001, 0.06);
	float maxDist = max(g_cam.SunColorAndMaxDist.w, 10000.0);

	float3 viewPos = ReconstructViewPos(g_cam, float2(fullPx) + 0.5, hwDepth);
	float3 worldPos = ViewPosToAbsWorld(g_cam, viewPos);
	float3 shadingN = LoadShadingNormalWS(g_cam, fullPx);
	float3 geoN = ReconstructGeoNormalWS(g_cam, depthTex, fullPx, hwDepth, viewPos, shadingN);

	// Back-facing pixels are strictly shadowed with 0 penumbra (zero wasted rays!)
	if (dot(geoN, sunDir) <= 0.002 && dot(shadingN, sunDir) <= 0.002) {
		outRaw[a_dtid.xy] = float2(0.0, 0.0);
		return;
	}

	uint rng = InitPixelRng(a_dtid.xy, g_cam.FrameAndCounts.x, 17u);
	float2 u = float2(NextFloat01(rng), NextFloat01(rng));
	float2 disk = VogelDiskSample(0u, 1u, u.y * kTwoPi) * sqrt(u.x);
	float3 sunT, sunB;
	BuildOrthonormalBasis(sunDir, sunT, sunB);
	float3 rayDir = normalize(sunDir + (sunT * disk.x + sunB * disk.y) * sunTanR);

	float3 rayOrigin = OffsetRayOrigin(worldPos, geoN, abs(viewPos.z));
	uint shadowMask = GetShadowInstanceMask(g_cam);

	StructuredBuffer<RtInstanceMeta> instances = ResourceDescriptorHeap[g_cam.SceneSrvs.x];
	StructuredBuffer<RtMaterialSummary> materials = ResourceDescriptorHeap[g_cam.SceneSrvs.y];

	// Single RayQuery local finding nearest occluder distance for physically accurate distance-dependent penumbra!
	RayQuery<RAY_FLAG_NONE> q;
	float tMin = ComputeRayTMin(abs(viewPos.z));
	float hitT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
		rayOrigin, rayDir, tMin, maxDist, shadowMask, /*anyHitFast=*/false);

	float vis = (hitT < 0.0) ? 1.0 : 0.0;
	float penumbraUnits = (hitT > 0.0) ? (hitT * sunTanR) : 0.0;
	outRaw[a_dtid.xy] = float2(vis, penumbraUnits);
}
