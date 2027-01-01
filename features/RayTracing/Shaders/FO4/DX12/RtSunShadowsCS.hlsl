// SPDX-License-Identifier: GPL-3.0-only
// Phase D2a SM6.6 DXR 1.1 Physical Sun/Moon Soft Shadow Ray Trace.
// Traces 1-spp blue-noise-jittered sun cone ray against the 5-layer TLAS (incl. 2 km .snan skyline & alpha cutouts),
// outputting raw (visibility [0..1], physical penumbra radius in FO4 units) for RtShadowDenoiseCS.

#include "RtCommon.hlsli"

struct SunShadowRootConstants
{
	uint width;
	uint height;
	uint outRawUav;        // RG16F: x = vis (0 or 1), y = penumbraRadiusUnits (0 when unoccluded or backfacing)
	uint flags;            // bit 0 = halfRes
	uint prevTileMaskSrv;  // R8_UINT (groupsX x groupsY): 0 = lit, 1 = deep umbra, 2 = active penumbra/edge
	uint prevSunHistSrv;   // RGBA8_UNORM: .y = prevPenumbra / (2*70)
	uint terraShadowSrv;   // RG16_UNORM TerrainShadows heightmap (world Z in [ZRange.x, ZRange.y])
	uint pad0;
	float4 terraScaleOffset;  // xy = Scale, zw = Offset
	float4 terraZRangeBlur;   // x = ZRange.x, y = ZRange.y, z = min(ZBlur, 256.0), w = 0
};

ConstantBuffer<SunShadowRootConstants> g_rc : register(b0, space0);
ConstantBuffer<RtFrameCB> g_cam : register(b1, space0);
RaytracingAccelerationStructure g_sceneTlas : register(t0, space0);

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID) {
	if (a_dtid.x >= g_rc.width || a_dtid.y >= g_rc.height)
		return;

	RWTexture2D<float2> outRaw = ResourceDescriptorHeap[g_rc.outRawUav];

	// Skip in closed interiors, when sun radiance is negligible, or under solid screen-wide overcast/storm clouds
	// where Atmosphere cloud deck & 3D volumetric cloud occlusion cube attenuate the beam < 1.5% across the 5x5 solar patch.
	bool solidOvercast = (g_cam.SkyZenithAndInInt.w < 0.5) && (g_cam.CloudTransmittance.w < 0.015);
	if (!HasActiveSun(g_cam) || solidOvercast || g_cam.SceneSrvs.w == kInvalidDescriptor) {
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

	// Phase FL2-2: Detect kMaterialClassFoliage (253/255) from bound GBufferMaterial (ExtraSrvs.x).
	// Back-facing solid pixels skip rays (0.0); thin translucent foliage MUST trace toward the sun so
	// UE 5.7 backlit leaf/grass transmission is never killed to 0.0!
	bool isFoliage = false;
	if ((g_cam.FrameAndCounts.w & 4u) != 0u && g_cam.ExtraSrvs.x != kInvalidDescriptor) {
		Texture2D<float4> matTex = ResourceDescriptorHeap[g_cam.ExtraSrvs.x];
		float cls = matTex.Load(int3(fullPx, 0)).w * 255.0;
		isFoliage = abs(cls - 253.0) < 0.5;
	}

	// Back-facing opaque pixels are strictly shadowed with 0 penumbra (zero wasted rays!)
	if (!isFoliage && dot(geoN, sunDir) <= 0.002 && dot(shadingN, sunDir) <= 0.002) {
		outRaw[a_dtid.xy] = float2(0.0, 0.0);
		return;
	}

	// Phase P5-A (C-1): Zero-ray early-out for solid pixels deep inside TerrainShadows mountain umbra
	// (matches TerrainShadows.hlsli SelfShadowBias=256.0 + lowerHeight = shadowHeight.y - zBlur, plus 32 u safety margin).
	if (!isFoliage && g_rc.terraShadowSrv != kInvalidDescriptor) {
		float2 terraUV = worldPos.xy * g_rc.terraScaleOffset.xy + g_rc.terraScaleOffset.zw;
		if (all(terraUV >= 0.0) && all(terraUV <= 1.0)) {
			Texture2D<float2> terraTex = ResourceDescriptorHeap[g_rc.terraShadowSrv];
			SamplerState linearClamp = SamplerDescriptorHeap[kLinearClampSampler];
			float2 normZ = terraTex.SampleLevel(linearClamp, terraUV, 0.0);
			float lowerHeight = lerp(g_rc.terraZRangeBlur.x, g_rc.terraZRangeBlur.y, normZ.y) - 256.0 - g_rc.terraZRangeBlur.z;
			if (worldPos.z < lowerHeight - 32.0) {
				outRaw[a_dtid.xy] = float2(0.0, 0.0);
				return;
			}
		}
	}

	// Phase P5-A (C-1): Motion-compensated previous deep-umbra tile check (prevTileMask == 1 means all 64 pixels in
	// that 8x8 tile had vis < 0.005 and penumbra <= 0.05). We still trace the exact ray (zero lag if uncovered!),
	// but enable RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH to terminate TLAS traversal on the first occluder!
	bool anyHitFast = false;
	if (!isFoliage && g_rc.prevTileMaskSrv != kInvalidDescriptor && (g_cam.FrameAndCounts.w & 8u) != 0u &&
		g_cam.GBufferSrvs.w != kInvalidDescriptor) {
		Texture2D<float2> mvTex = ResourceDescriptorHeap[g_cam.GBufferSrvs.w];
		float2 mv = mvTex.Load(int3(fullPx, 0));
		float2 curUV = (float2(fullPx) + 0.5) / max(float2(g_cam.RenderAndPrevDims.xy), float2(1.0, 1.0));
		float2 prevUV = curUV + mv;
		if (all(prevUV >= 0.0) && all(prevUV < 1.0)) {
			Texture2D<uint> prevTileMaskTex = ResourceDescriptorHeap[g_rc.prevTileMaskSrv];
			uint2 tileDim;
			prevTileMaskTex.GetDimensions(tileDim.x, tileDim.y);
			if (tileDim.x > 0u && tileDim.y > 0u) {
				int2 prevPx = PrevRenderUVToTexCoord(prevUV, g_cam.RenderAndPrevDims.zw, scale, uint2(g_rc.width, g_rc.height));
				int2 prevTile = clamp(prevPx >> 3, int2(0, 0), int2(tileDim) - 1);
				anyHitFast = (prevTileMaskTex.Load(int3(prevTile, 0)) == 1u);
			}
		}
	}

	uint rng = InitPixelRng(a_dtid.xy, g_cam.FrameAndCounts.x, 17u);
	float2 u = float2(NextFloat01(rng), NextFloat01(rng));
	float2 disk = VogelDiskSample(0u, 1u, u.y * kTwoPi) * sqrt(u.x);
	float3 sunT, sunB;
	BuildOrthonormalBasis(sunDir, sunT, sunB);
	float3 rayDir = normalize(sunDir + (sunT * disk.x + sunB * disk.y) * sunTanR);

	float viewZ = abs(viewPos.z);
	float3 rayOrigin;
	if (isFoliage) {
		// Orient offset toward the sun-facing side of the thin leaf card so backlit leaves never self-intersect!
		float3 sunSideN = (dot(geoN, sunDir) >= 0.0) ? geoN : -geoN;
		rayOrigin = worldPos + sunSideN * clamp(viewZ * 0.0020, 0.35, 32.0) + sunDir * clamp(viewZ * 0.0028, 1.5, 40.0);
	} else {
		rayOrigin = OffsetRayOrigin(worldPos, geoN, viewZ);
	}
	uint shadowMask = GetShadowInstanceMask(g_cam);

	StructuredBuffer<RtInstanceMeta> instances = ResourceDescriptorHeap[g_cam.SceneSrvs.x];
	StructuredBuffer<RtMaterialSummary> materials = ResourceDescriptorHeap[g_cam.SceneSrvs.y];

	// Single RayQuery local finding nearest occluder distance for physically accurate distance-dependent penumbra!
	RayQuery<RAY_FLAG_NONE> q;
	float tMin = ComputeRayTMin(viewZ);
	float vis = 1.0;
	float hitT = -1.0;
	if (isFoliage) {
		vis = TraceFoliageSunVisibility(q, g_sceneTlas, g_cam, instances, materials,
			rayOrigin, rayDir, tMin, maxDist, shadowMask, hitT);
	} else {
		hitT = TraceVisibilityDist(q, g_sceneTlas, g_cam, instances, materials,
			rayOrigin, rayDir, tMin, maxDist, shadowMask, anyHitFast);
		vis = (hitT < 0.0) ? 1.0 : 0.0;
	}

	float penumbraUnits = (hitT > 0.0 && !anyHitFast) ? (hitT * sunTanR) : 0.0;
	outRaw[a_dtid.xy] = float2(vis, penumbraUnits);
}
