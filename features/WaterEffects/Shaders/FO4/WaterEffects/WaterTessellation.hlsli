// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_WATER_TESSELLATION_HLSLI
#define FO4_WATER_EFFECTS_WATER_TESSELLATION_HLSLI

// Stage W2.4 + W3A + W4B: D3D11 Hardware Tessellation with 2x2 Binary Barycentric Sub-Patch Instancing
// + Full-Pass Synchronized 512x512 Full-Spectrum 3D FFT Ocean Wave Displacement (WPO).
//
// Design invariants:
// 1. Each 58.5 m stock water-cell triangle is partitioned by SV_InstanceID (4 instances:
//    3 upright + 1 inverted positive-winding sub-triangles) into 29.25 m sub-patches,
//    reaching 0.457 m near-camera vertex spacing at D3D11 maxtessfactor(64).
// 2. Hull edge tessellation factors depend strictly symmetrically on (pA, pB) closest-point-on-segment
//    distance and edge length -> adjacent sub-patches and adjacent 58.5 m cells share bit-identical
//    edge subdivision with fractional_odd partitioning (zero cracks, zero T-junctions).
// 3. Domain Shader samples 512x512 full-spectrum WaterWaveDisplacement Slice 0 (t67, L = 64.0 m,
//    0.125 m/texel) at exact undisplaced Lagrangian world XY and damps cleanly in shallow water /
//    shorelines using view-independent TESObjectLAND depth from WaterHydroInput (t115.r, shared 1:1
//    with PS), falling back to CanonicalSceneDepth (t17) outside the loaded 5x5 grid.

#include "FO4/FO4ShaderData.hlsli"
#include "FO4/WaterEffects/WaterShoreline.hlsli"
#include "FO4/WaterEffects/WaterWaves.hlsli"

namespace WaterTessellation
{
	static const float kUnitsToMeters = WaterFlags::kUnitsToMeters;
	static const float kMetersToUnits = WaterFlags::kMetersToUnits;

	// Exact uniform 2x2 binary barycentric partition (0.0, 0.5, 1.0 — zero IEEE-754 rounding error)
	// of each 58.5 m triangle into 4 equal-area (+1/4) positive-winding sub-triangles (3 upright + 1 inverted):
	// 29.25 m sub-patches reach 0.457 m near-camera vertex spacing at D3D11 maxtessfactor(64) while cutting
	// base sub-patch draws & HS invocations by 4x vs 4x4 across STENCIL, SSLR_RAY, and SURFACE passes.
	static const float3 kSubPatchBary[4][3] = {
		// Row 0 (1 upright)
		{ float3(1.0, 0.0, 0.0), float3(0.5, 0.5, 0.0), float3(0.5, 0.0, 0.5) },
		// Row 1 (2 upright + 1 inverted)
		{ float3(0.5, 0.5, 0.0), float3(0.0, 1.0, 0.0), float3(0.0, 0.5, 0.5) },
		{ float3(0.5, 0.0, 0.5), float3(0.0, 0.5, 0.5), float3(0.0, 0.0, 1.0) },
		{ float3(0.5, 0.5, 0.0), float3(0.0, 0.5, 0.5), float3(0.5, 0.0, 0.5) }
	};

	// Smooth bilinear lookup of the 5x5 camera-centered WaterCellOceanMask bitfield (C0-continuous across
	// cell boundaries, avoiding hard binary step cliffs when sampling outside the loaded 5x5 WaterHydroMap).
	float SampleCellOceanMaskSmooth(float2 a_relWorldXY, float2 a_posAdjustXY)
	{
		if (SharedData::InInterior)
			return 0.0;
		const float2 absPos = a_relWorldXY + a_posAdjustXY;
		const float2 relCell = absPos / 4096.0 - floor(a_posAdjustXY / 4096.0) + 2.0;
		const float2 g = relCell - 0.5;
		if (any(g < -0.5) || any(g > 4.5))
			return saturate(FO4SharedData::WaterOpenSeaFetch);
		const float2 gc = clamp(g, 0.0, 4.0);
		const int2 c0 = int2(floor(gc));
		const int2 c1 = min(c0 + 1, int2(4, 4));
		const float2 f = gc - float2(c0);
		const uint mask = FO4SharedData::WaterCellOceanMask;
		const float b00 = ((mask & (1u << uint(c0.x + c0.y * 5))) != 0u) ? 1.0 : 0.0;
		const float b10 = ((mask & (1u << uint(c1.x + c0.y * 5))) != 0u) ? 1.0 : 0.0;
		const float b01 = ((mask & (1u << uint(c0.x + c1.y * 5))) != 0u) ? 1.0 : 0.0;
		const float b11 = ((mask & (1u << uint(c1.x + c1.y * 5))) != 0u) ? 1.0 : 0.0;
		return lerp(lerp(b00, b10, f.x), lerp(b01, b11, f.x), f.y);
	}

	bool IsEnabled()
	{
		return SharedData::InInterior == 0 && WaterFlags::HasFlag(WaterFlags::kFlagOceanDisplacement);
	}

	// Symmetric edge tessellation factor: identical for (a, b) and (b, a) so shared boundaries
	// between sub-patches and adjacent 58.5 m water cells remain strictly watertight.
	float ComputeEdgeFactor(float3 a_p0, float3 a_p1, SamplerState a_clampSampler)
	{
		if (FO4SharedData::WaterOpenSeaFetch <= 1e-3)
			return 1.0;

		const float3 mid = 0.5 * (a_p0 + a_p1);
		const float3 ab = a_p1 - a_p0;
		const float abLenSq = dot(ab, ab);
		const float edgeLen = sqrt(abLenSq);
		// Bit-exact symmetric closest point on edge segment (a_p0, a_p1) to camera origin (0,0,0):
		// swapping (a_p0, a_p1) flips the sign of both ab and s, so (mid + ab * s) is IEEE-754 identical.
		// Prevents long ocean edges passing near the camera from under-tessellating due to a distant midpoint.
		const float s = clamp(-dot(mid, ab) / max(abLenSq, 1e-4), -0.5, 0.5);
		const float3 closestPt = mid + ab * s;
		const float dist = max(length(closestPt), kMetersToUnits);
		const float distM = dist * kUnitsToMeters;
#ifdef BSWATER_TESS_HALF_RES
		const float maxDistM = 120.0;
#else
		const float maxDistM = 152.0;
#endif
		if (distM >= maxDistM || edgeLen < 1e-2)
			return 1.0;

		// Symmetric hydro fetch gate: skip tessellating inland river/marsh edges inside mixed coastal views
		// while preserving bit-identical edge factors across shared boundaries (zero cracks / T-junctions).
		if (WaterWaves::HasHydroMap()) {
			const float f0 = WaterWaves::SampleHydroMap(a_clampSampler, a_p0.xy, PosAdjust.xy).a;
			const float f1 = WaterWaves::SampleHydroMap(a_clampSampler, a_p1.xy, PosAdjust.xy).a;
			const float fm = WaterWaves::SampleHydroMap(a_clampSampler, mid.xy, PosAdjust.xy).a;
			if (max(max(f0, f1), fm) <= 1e-3)
				return 1.0;
		}

		// Adaptive FOV-aware screen-space triangle spacing: WorldToClip[1].xyz norm equals cot(vFov / 2)
		// (~2.12 at standard 80 deg hFov 16:9, ~5.12 at 38.2 deg telephoto). Normalizing by fovZoom keeps
		// projected edge width constant across wide and narrow FOVs, preventing grazing telephoto sub-patch
		// silhouette saw-teeth while preserving fast wide-angle tessellation costs.
		const float projScaleY = max(length(WorldToClip[1].xyz), 1.0);
		const float fovZoom = clamp(projScaleY / 2.12, 0.75, 3.5);
#ifdef BSWATER_TESS_HALF_RES
		const float targetEdgeUnits = max(18.0, (dist * 0.030) / fovZoom);
		const float rawFactor = clamp(edgeLen / targetEdgeUnits, 1.0, 48.0);
		const float lodFade = 1.0 - smoothstep(68.0, 120.0, distM);
#else
		const float targetEdgeUnits = max(10.0, (dist * 0.016) / fovZoom);
		const float rawFactor = clamp(edgeLen / targetEdgeUnits, 1.0, 64.0);
		const float lodFade = 1.0 - smoothstep(88.0, 152.0, distM);
#endif
		return lerp(1.0, rawFactor, lodFade);
	}

	// Conservative clip-space frustum test accounting for full 3D wave displacement (3.2 m vertical crest
	// + 2.5 m horizontal chop -> 310 units ~ 4.43 m bounding sphere) scaled by WorldToClip row norms.
	bool IsPatchFrustumCulled(float3 a_p0, float3 a_p1, float3 a_p2)
	{
		const float4 c0 = mul(WorldToClip, float4(a_p0, 1.0));
		const float4 c1 = mul(WorldToClip, float4(a_p1, 1.0));
		const float4 c2 = mul(WorldToClip, float4(a_p2, 1.0));

		const float maxDispUnits = 310.0;
		const float padW = maxDispUnits * max(length(WorldToClip[3].xyz), 1.0);
		const float padX = maxDispUnits * max(length(WorldToClip[0].xyz), 1.0) + padW;
		const float padY = maxDispUnits * max(length(WorldToClip[1].xyz), 1.0) + padW;

		if (c0.w < -padW && c1.w < -padW && c2.w < -padW)
			return true;

		if (c0.w > 1.0 && c1.w > 1.0 && c2.w > 1.0) {
			if (c0.x < -c0.w - padX && c1.x < -c1.w - padX && c2.x < -c2.w - padX)
				return true;
			if (c0.x > c0.w + padX && c1.x > c1.w + padX && c2.x > c2.w + padX)
				return true;
			if (c0.y < -c0.w - padY && c1.y < -c1.w - padY && c2.y < -c2.w - padY)
				return true;
			if (c0.y > c0.w + padY && c1.y > c1.w + padY && c2.y > c2.w + padY)
				return true;
		}
		return false;
	}

	// Estimate physical water depth (meters) beneath a camera-relative world point
	// using the already-rendered opaque CanonicalSceneDepth buffer (t17).
	// Protects against foreground occluders (piers, masts, cliff overhangs) that sit
	// well above the water surface so deep waves behind them do not collapse.
	float EstimateLocalWaterDepthM(float3 a_baseWorld)
	{
		float localDepthM = 8.0;
		const float4 baseClip = mul(WorldToClip, float4(a_baseWorld, 1.0));
		if (baseClip.w <= 1e-3)
			return localDepthM;

		const float2 ndc = baseClip.xy / baseClip.w;
		const float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
		if (any(uv < 0.0) || any(uv > 1.0))
			return localDepthM;

		uint2 depthDim;
		SharedData::DepthTexture.GetDimensions(depthDim.x, depthDim.y);
		if (any(depthDim == 0u))
			return localDepthM;

		const float2 depthUv = uv * FrameBuffer::DynamicResolutionParams1.xy;
		const int2 px = clamp(int2(depthUv * float2(depthDim)), int2(0, 0), int2(depthDim) - 1);
		const float clipDepth = SharedData::DepthTexture.Load(int3(px, 0)).x;
		if (clipDepth <= 1e-5 || clipDepth >= 0.9999)
			return localDepthM;

		float4 bedView = mul(ClipToView, float4(ndc, clipDepth, 1.0));
		if (abs(bedView.w) < 1e-5)
			return localDepthM;
		bedView.xyz /= bedView.w;

		const float3 bedWorld = mul(
			float3x4(ViewToWorld[0], ViewToWorld[1], ViewToWorld[2]),
			float4(bedView.xyz, 1.0));
		// Guard against distant horizon hills / shoreline terrain projecting behind a near-camera water vertex:
		// only accept screen-space depth when the sampled scene hit is genuinely near the water surface.
		const float baseDist = length(a_baseWorld);
		const float bedDist = length(bedWorld);
		if (bedDist < baseDist - 12.0 || (bedDist - baseDist) > 350.0)
			return localDepthM;
		const float bedBelowWaterM = (a_baseWorld.z - bedWorld.z) * kUnitsToMeters;

		if (bedBelowWaterM > -1.5) {
			localDepthM = max(0.0, bedBelowWaterM);
		}
		return localDepthM;
	}
}

struct HS_CONSTANT_DATA_OUTPUT
{
	float Edges[3] : SV_TessFactor;
	float Inside: SV_InsideTessFactor;
};

#ifdef BSWATER_HULL_SHADER
SamplerState WaterTessHsClampSampler : register(s1);
#	ifdef BSWATER_SUBPATCH_INSTANCING
#		ifndef SUBPATCH_ID_OFFSET
#			define SUBPATCH_ID_OFFSET 0u
#		endif
typedef VS_HS_OUTPUT HS_INPUT;
#	else
typedef VS_OUTPUT HS_INPUT;
#	endif

HS_CONSTANT_DATA_OUTPUT HS_PatchConstants(
	InputPatch<HS_INPUT, 3> patch,
	uint patchId : SV_PrimitiveID)
{
	HS_CONSTANT_DATA_OUTPUT output;
	const float3 rawP0 = patch[0].TexCoord0.xyz;
	const float3 rawP1 = patch[1].TexCoord0.xyz;
	const float3 rawP2 = patch[2].TexCoord0.xyz;

#	ifdef BSWATER_SUBPATCH_INSTANCING
	const uint subId = min(patch[0].SubPatchId + uint(SUBPATCH_ID_OFFSET), 3u);
	const float3 b0 = WaterTessellation::kSubPatchBary[subId][0];
	const float3 b1 = WaterTessellation::kSubPatchBary[subId][1];
	const float3 b2 = WaterTessellation::kSubPatchBary[subId][2];
	const float3 p0 = b0.x * rawP0 + b0.y * rawP1 + b0.z * rawP2;
	const float3 p1 = b1.x * rawP0 + b1.y * rawP1 + b1.z * rawP2;
	const float3 p2 = b2.x * rawP0 + b2.y * rawP1 + b2.z * rawP2;
#	else
	const float3 p0 = rawP0;
	const float3 p1 = rawP1;
	const float3 p2 = rawP2;
#	endif

	if (!WaterTessellation::IsEnabled()) {
		output.Edges[0] = 1.0;
		output.Edges[1] = 1.0;
		output.Edges[2] = 1.0;
		output.Inside = 1.0;
		return output;
	}

	if (WaterTessellation::IsPatchFrustumCulled(p0, p1, p2)) {
		output.Edges[0] = 0.0;
		output.Edges[1] = 0.0;
		output.Edges[2] = 0.0;
		output.Inside = 0.0;
		return output;
	}

	// D3D11 convention: Edges[i] is opposite control point i.
	// Use max(Edges) for Inside so interior rings adjacent to a highly tessellated edge remain isotropic
	// rather than fanning coarse diagonal triangles along shared 2x2 sub-patch boundaries.
	output.Edges[0] = WaterTessellation::ComputeEdgeFactor(p1, p2, WaterTessHsClampSampler);
	output.Edges[1] = WaterTessellation::ComputeEdgeFactor(p2, p0, WaterTessHsClampSampler);
	output.Edges[2] = WaterTessellation::ComputeEdgeFactor(p0, p1, WaterTessHsClampSampler);
	output.Inside = max(output.Edges[0], max(output.Edges[1], output.Edges[2]));
	return output;
}

#	define HS_BARY_LERP(field) (b.x * patch[0].field + b.y * patch[1].field + b.z * patch[2].field)

[domain("tri")]
	[partitioning("fractional_even")]
	[outputtopology("triangle_cw")]
	[outputcontrolpoints(3)]
	[patchconstantfunc("HS_PatchConstants")]
	[maxtessfactor(64.0)] VS_OUTPUT
	HS_Main(
		InputPatch<HS_INPUT, 3> patch,
		uint i : SV_OutputControlPointID,
		uint patchId : SV_PrimitiveID) {
#	ifdef BSWATER_SUBPATCH_INSTANCING
		const uint subId = min(patch[0].SubPatchId + uint(SUBPATCH_ID_OFFSET), 3u);
		const float3 b = WaterTessellation::kSubPatchBary[subId][i];
		VS_OUTPUT hsout;
		hsout.HPosition = HS_BARY_LERP(HPosition);
		hsout.TexCoord0 = HS_BARY_LERP(TexCoord0);
#		if !defined(OG)
		hsout.WPosition = HS_BARY_LERP(WPosition);
#		endif
#		ifdef HAS_OBJECT_POSITION
		hsout.TexCoord4 = HS_BARY_LERP(TexCoord4);
#		endif
#		ifdef HAS_SURFACE
		hsout.TexCoord1 = HS_BARY_LERP(TexCoord1);
#			ifndef LOD
		hsout.TexCoord2 = HS_BARY_LERP(TexCoord2);
#			endif
#		endif
#		ifdef HAS_VERTEX_DEPTH
		hsout.TexCoord3 = HS_BARY_LERP(TexCoord3);
#		endif
#		ifdef HAS_SURFACE
		hsout.TexCoord5 = HS_BARY_LERP(TexCoord5);
#		endif
#		ifdef WATER_PARALLAX
		hsout.NormalsScale = HS_BARY_LERP(NormalsScale);
#		endif
#		ifdef WATER_OG_LAGRANGIAN_POS
		hsout.BaseWorldPosition = HS_BARY_LERP(BaseWorldPosition);
#		endif
#		ifdef CLIP_VOLUME
		hsout.ClipDistance = HS_BARY_LERP(ClipDistance);
#		endif
		return hsout;
#	else
		return patch[i];
#	endif
	}

#	undef HS_BARY_LERP
#endif

#ifdef BSWATER_DOMAIN_SHADER
SamplerState WaterTessWrapSampler : register(s0);
SamplerState WaterTessClampSampler : register(s1);

#	define BARY_LERP(field) (bary.x * patch[0].field + bary.y * patch[1].field + bary.z * patch[2].field)

[domain("tri")] VS_OUTPUT DS_Main(
	HS_CONSTANT_DATA_OUTPUT input,
	float3 bary : SV_DomainLocation,
	const OutputPatch<VS_OUTPUT, 3> patch) {
	VS_OUTPUT dsout;

	dsout.HPosition = BARY_LERP(HPosition);
	dsout.TexCoord0 = BARY_LERP(TexCoord0);
#	if !defined(OG)
	dsout.WPosition = BARY_LERP(WPosition);
#	endif
#	ifdef HAS_OBJECT_POSITION
	dsout.TexCoord4 = BARY_LERP(TexCoord4);
#	endif
#	ifdef HAS_SURFACE
	dsout.TexCoord1 = BARY_LERP(TexCoord1);
#		ifndef LOD
	dsout.TexCoord2 = BARY_LERP(TexCoord2);
#		endif
#	endif
#	ifdef HAS_VERTEX_DEPTH
	dsout.TexCoord3 = BARY_LERP(TexCoord3);
#	endif
#	ifdef HAS_SURFACE
	dsout.TexCoord5 = BARY_LERP(TexCoord5);
#	endif
#	ifdef WATER_PARALLAX
	dsout.NormalsScale = BARY_LERP(NormalsScale);
#	endif
#	ifdef WATER_OG_LAGRANGIAN_POS
	dsout.BaseWorldPosition = BARY_LERP(BaseWorldPosition);
#	endif
#	ifdef CLIP_VOLUME
	dsout.ClipDistance = BARY_LERP(ClipDistance);
#	endif

	const float3 baseWorld = dsout.TexCoord0.xyz;
	const float distM = length(baseWorld) * WaterTessellation::kUnitsToMeters;
	const float distFade = 1.0 - smoothstep(85.0, 148.0, distM);

	float3 displacedWorld = baseWorld;
	if (WaterTessellation::IsEnabled() && distFade > 1e-4) {
		// Stage W3B: pixel-exact 512x512 world-space open-sea fetch inside WaterHydroMap, falling back
		// smoothly to bilinearly-filtered 5x5 WaterCellOceanMask outside the loaded grid (zero binary
		// cell-boundary step cliffs at harbor mouths or during long-range freecam).
		const float2 absWorldXY = baseWorld.xy + PosAdjust.xy;
		const bool hasHydro = WaterWaves::HasHydroMap();
		const float2 huv = hasHydro ?
		                       (absWorldXY - FO4SharedData::WaterHydroOriginAndExtent.xy) *
		                           FO4SharedData::WaterHydroOriginAndExtent.z :
		                       float2(-1.0, -1.0);
		const bool inHydro = hasHydro && all(huv >= 0.0) && all(huv <= 1.0);
		const float4 hydro = inHydro ?
		                         WaterHydroMap.SampleLevel(WaterTessClampSampler, clamp(huv, 0.004, 0.996), 0.0) :
		                         float4(50.0, 0.0, 1.0, WaterTessellation::SampleCellOceanMaskSmooth(baseWorld.xy, PosAdjust.xy));
		const float openFetch = saturate(hydro.a);
		if (openFetch > 1e-3) {
			// View-independent world-space TESObjectLAND water depth from dedicated WaterHydroInput slot (t115.r),
			// shared 1:1 with Pixel Shader wave/shoreline/foam depth gates (falls back to screen depth outside 5x5 grid).
			float localDepthM = 8.0;
			if (!WaterUnderwater::TrySampleWorldLandDepthM(WaterTessClampSampler, baseWorld.xy, PosAdjust.xy, localDepthM)) {
				localDepthM = WaterTessellation::EstimateLocalWaterDepthM(baseWorld);
			}
			// Unified CoastlineCalm handoff (14..46 m offshore): offshore 512x512 swells remain 100% full beyond 46 m
			// and smoothly calm to 8% across 14..46 m as 3D Cnoidal breaking rollers take over.
			const float coastCalm = (WaterShoreline::IsEnabled() && WaterWaves::HasHydroMap()) ?
			                            WaterShoreline::ComputeCoastlineCalm(hydro.r) :
			                            1.0;
			const float depthW0 = WaterWaves::ComputeOceanSwellDepthWeight(localDepthM) * openFetch * coastCalm;
			const float totalW0 = depthW0 * distFade;
			float3 dispM = 0.0;
			if (totalW0 > 1e-4) {
				const float2 worldM = (baseWorld.xy + PosAdjust.xy) * WaterTessellation::kUnitsToMeters;
				const float swellEnv = WaterWaves::SwellGroupEnvelope(worldM, SharedData::Timer);

				// Distance-matched mip level avoids vertex-level spatial aliasing on far triangles.
				const float mip0 = clamp(log2(max(distM * 0.018, 1.0)), 0.0, 4.0);

				// Synchronized Voronoi Cell Bombing on Slice 0 matches PS normals 1:1.
				// Modulate vertical wave-set height by full SwellGroupEnvelope (0.78..1.22), while capping horizontal
				// chop envelope at <= 1.0 so wave-set peaks never push Jacobian below 0 (eliminating crest backface holes).
				const float3 rawDisp = WaterWaves::SampleCellBombedDisplacementC0(
					WaterTessWrapSampler, baseWorld.xy, PosAdjust.xy, distM, mip0);
				dispM.xy = rawDisp.xy * (min(swellEnv, 1.0) * totalW0 * WaterWaves::ComputeOceanChopDepthWeight(localDepthM));
				dispM.z = rawDisp.z * (swellEnv * totalW0);
			}
			// Stage W3C: Full 3D Cnoidal shoreline breaking waves (XY forward curling + Z crest lift + swash runup)
			// driven by WaterHydroMap (t113) across the 0..50 m open-ocean coastal surf zone.
			if (WaterShoreline::IsEnabled() && WaterWaves::HasHydroMap()) {
				dispM += WaterShoreline::ComputeDisplacement3D(
					WaterTessWrapSampler, hydro, baseWorld.xy, PosAdjust.xy, localDepthM, distM);
			}
			// Vertical wave amplitude capped below McCowan breaking limit (0.55 * depth, up to 3.2 m storm swells).
			const float maxSafeZ = min(3.2, localDepthM * 0.55);
			dispM.z = clamp(dispM.z, -maxSafeZ, maxSafeZ);
			displacedWorld = baseWorld + dispM * WaterTessellation::kMetersToUnits;
		}
	}

	// Recompute all world-position-dependent interpolants identically across STENCIL/SSLR/SURFACE/UNDERWATER.
	dsout.TexCoord0 = float4(displacedWorld, length(displacedWorld));
#	if !defined(OG)
	// Preserve exact undisplaced Lagrangian grid position in WPosition so Pixel Shader samples
	// FFT slopes and wave heights at the exact pre-displacement UV (matches undisplaced Lagrangian grid
	// WPT_ExcludeAllShaderOffsets; eliminates 1-2 m Gerstner crest/normal smear).
	dsout.WPosition = float4(baseWorld, 1.0);
#	elif defined(WATER_OG_LAGRANGIAN_POS)
	dsout.BaseWorldPosition = baseWorld;
#	endif
	dsout.HPosition = mul(WorldToClip, float4(displacedWorld, 1.0));
#	ifdef HAS_SURFACE
	dsout.TexCoord5 = mul(
		float3x4(WorldToView[0], WorldToView[1], WorldToView[2]),
		float4(displacedWorld, 1.0));
#		ifndef LOD
	dsout.TexCoord2.z = dsout.HPosition.w;
#		endif
#	endif

	return dsout;
}

#	undef BARY_LERP
#endif

#endif
