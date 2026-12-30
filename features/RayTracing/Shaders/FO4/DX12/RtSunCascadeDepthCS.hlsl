// SPDX-License-Identifier: GPL-3.0-only
// Phase O3-4 SM6.6 DXR 1.1 Orthographic Sun Cascade Depth Tracer (384x384x3 R16_UNORM, staggered C1/C2).
// Traces 100% coherent parallel orthographic sun rays (alpha-cutout on near C0, HW-only RAY_FLAG_FORCE_OPAQUE
// on mid/far C1/C2) into a shared 3-slice Texture2DArray consumed directly by Water (t18), Atmosphere/FroxelCS (t18),
// EffectLighting (t18), Skylighting probes (t1), and SubsurfaceScattering skin shade — replacing 100% of vanilla
// BSShadowDirectionalLight::AccumulateGeometry + RenderShadowMaps + StaticSunShadowCache when RT Sun=ON!

#include "RtCommon.hlsli"

struct SunCascadeDepthRootConstants
{
	uint dimAndSlices;  // [0..15] = texDim (384), [16..27] = 3x 4-bit active slice IDs, [28..31] = activeCount (1..3)
	uint outDepthUav;   // RWTexture2DArray<unorm float> (R16_UNORM, 3 slices)
	float halfDepth;    // orthographic half-depth along lightFwd (FO4 units, e.g. 18000 = 257 m)
	float centerZ;      // dot(camAbs, lightFwd) for slices updated this frame
	float4 cascade0;    // x = snapped centerLS.x, y = snapped centerLS.y, z = halfExtent (R0), w = 0
	float4 cascade1;    // x = snapped centerLS.x, y = snapped centerLS.y, z = halfExtent (R1), w = 0
	float4 cascade2;    // x = snapped centerLS.x, y = snapped centerLS.y, z = halfExtent (R2), w = 0
};

ConstantBuffer<SunCascadeDepthRootConstants> g_rc : register(b0, space0);
ConstantBuffer<RtFrameCB> g_cam : register(b1, space0);
RaytracingAccelerationStructure g_sceneTlas : register(t0, space0);

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID) {
	uint texDim = g_rc.dimAndSlices & 0xFFFFu;
	uint activeCount = g_rc.dimAndSlices >> 28u;
	if (a_dtid.x >= texDim || a_dtid.y >= texDim || a_dtid.z >= activeCount)
		return;
	uint slice = (g_rc.dimAndSlices >> (16u + a_dtid.z * 4u)) & 0xFu;

	RWTexture2DArray<unorm float> outDepth = ResourceDescriptorHeap[g_rc.outDepthUav];
	if (!HasActiveSun(g_cam) || g_cam.SceneSrvs.x == kInvalidDescriptor || g_cam.SceneSrvs.y == kInvalidDescriptor) {
		outDepth[uint3(a_dtid.xy, slice)] = 1.0;
		return;
	}

	float3 casc = (slice == 0u) ? g_rc.cascade0.xyz : ((slice == 1u) ? g_rc.cascade1.xyz : g_rc.cascade2.xyz);
	float halfExtent = casc.z;
	float halfDepth = max(g_rc.halfDepth, 1000.0);
	float depthSpan = 2.0 * halfDepth;

	// Exact branchless Duff 2017 ONB matching CPU worldToShadow matrix construction in RtDenoiser.cpp!
	float3 sunDir = normalize(g_cam.SunDirAndTanRadius.xyz);
	float3 lightFwd = -sunDir;
	float3 lightRight, lightUp;
	BuildOrthonormalBasis(lightFwd, lightRight, lightUp);

	float invDim = 1.0 / float(texDim);
	float u = (float(a_dtid.x) + 0.5) * invDim;
	float v = (float(a_dtid.y) + 0.5) * invDim;
	float xLS = casc.x + (u * 2.0 - 1.0) * halfExtent;
	float yLS = casc.y + (1.0 - v * 2.0) * halfExtent;
	float zStart = g_rc.centerZ - halfDepth;

	float3 rayOrigin = lightRight * xLS + lightUp * yLS + lightFwd * zStart;
	uint shadowMask = GetShadowInstanceMask(g_cam);

	float hitT = -1.0;
	if (slice == 0u) {
		// Near cascade (0..25.7 m): preserve exact foliage alpha-cutout shadows on river water & SSS.
		StructuredBuffer<RtInstanceMeta> instances = ResourceDescriptorHeap[g_cam.SceneSrvs.x];
		StructuredBuffer<RtMaterialSummary> materials = ResourceDescriptorHeap[g_cam.SceneSrvs.y];
		RayQuery<RAY_FLAG_NONE> q;
		hitT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
			rayOrigin, lightFwd, 0.0, depthSpan, shadowMask, /*anyHitFast=*/false);
	} else {
		// Mid/Far cascades (100 m / 260 m, FroxelCS 1-2 m voxels & 32-frame Skylighting 4 m probes):
		// Pure hardware RT-core traversal (RAY_FLAG_FORCE_OPAQUE) avoids divergent foliage alpha-atlas stalls!
		RayDesc ray;
		ray.Origin = rayOrigin;
		ray.Direction = lightFwd;
		ray.TMin = 0.0;
		ray.TMax = depthSpan;
		RayQuery<RAY_FLAG_FORCE_OPAQUE> qOpaque;
		qOpaque.TraceRayInline(g_sceneTlas, RAY_FLAG_FORCE_OPAQUE, shadowMask, ray);
		qOpaque.Proceed();
		if (qOpaque.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
			hitT = qOpaque.CommittedRayT();
		}
	}

	outDepth[uint3(a_dtid.xy, slice)] = (hitT >= 0.0) ? saturate(hitT / depthSpan) : 1.0;
}
