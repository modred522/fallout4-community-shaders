// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_WATER_TESSELLATION_HLSLI
#define FO4_WATER_EFFECTS_WATER_TESSELLATION_HLSLI

// Stage W2.4: D3D11 Hardware Tessellation (Distance-Adaptive LOD Hull/Domain Shaders)
// + Full-Pass Synchronized 3D FFT Ocean Wave Displacement (WPO).
//
// Design invariants:
// 1. Shares the exact VS_OUTPUT struct and permutation defines of Water.hlsl so
//    STENCIL / STENCIL_DISPLACEMENT / BSWATER_SURFACE / UNDERWATER / SPECULAR
//    stay 100% register-aligned and geometrically identical across passes.
// 2. Hull edge tessellation factors depend symmetrically on (pA, pB) world midpoint
//    distance and edge length -> adjacent 58 m water cells share bit-identical
//    edge subdivision with fractional_odd partitioning (zero T-junction cracks).
// 3. Domain Shader samples WaterWaveDisplacement (t67, Cascade 0 173 m swell +
//    Cascade 1 37 m chop) at exact absolute world XY and damps displacement
//    smoothly to zero in shallow water / shorelines using CanonicalSceneDepth
//    (t17, McCowan 1894 breaking limit) with foreground-occluder protection so
//    creeks, beaches, piers, and ships never clip or sag.

#include "FO4/FO4ShaderData.hlsli"
#include "FO4/WaterEffects/WaterWaves.hlsli"

namespace WaterTessellation
{
	static const uint kFlagOceanDisplacement = 1u << 3;
	static const float kUnitsToMeters = 0.0142857;
	static const float kMetersToUnits = 70.0;

	bool IsEnabled()
	{
		return SharedData::InInterior == 0 &&
		       (FO4SharedData::WaterEffectsFlags & kFlagOceanDisplacement) != 0u;
	}

	// Symmetric edge tessellation factor: identical for (a, b) and (b, a) so shared
	// boundaries between adjacent 58 m water cells remain strictly watertight.
	float ComputeEdgeFactor(float3 a_p0, float3 a_p1)
	{
		const float3 mid = 0.5 * (a_p0 + a_p1);
		const float edgeLen = length(a_p1 - a_p0);
		const float dist = max(length(mid), kMetersToUnits);
		const float distM = dist * kUnitsToMeters;
		if (distM >= 195.0 || edgeLen < 1e-2)
			return 1.0;

		// Target triangle edge grows linearly with camera distance (~0.45 m near camera -> full 64x on 58 m
		// water cells across 0-60 m for crisp 3D crests; decays cleanly to 1.0 before the far LOD transition).
		const float targetEdgeUnits = max(32.0, dist * 0.015);
		const float rawFactor = clamp(edgeLen / targetEdgeUnits, 1.0, 64.0);
		const float lodFade = 1.0 - smoothstep(120.0, 195.0, distM);
		return lerp(1.0, rawFactor, lodFade);
	}

	// Conservative clip-space frustum test with generous wave-amplitude margin (120 units ~ 1.7 m).
	bool IsPatchFrustumCulled(float3 a_p0, float3 a_p1, float3 a_p2)
	{
		const float4 c0 = mul(WorldToClip, float4(a_p0, 1.0));
		const float4 c1 = mul(WorldToClip, float4(a_p1, 1.0));
		const float4 c2 = mul(WorldToClip, float4(a_p2, 1.0));

		const float pad = 120.0;
		// Entire patch behind camera near plane.
		if (c0.w < -pad && c1.w < -pad && c2.w < -pad)
			return true;

		// Only test lateral/vertical planes when all vertices have positive w.
		if (c0.w > 1.0 && c1.w > 1.0 && c2.w > 1.0) {
			if (c0.x < -c0.w - pad && c1.x < -c1.w - pad && c2.x < -c2.w - pad)
				return true;
			if (c0.x > c0.w + pad && c1.x > c1.w + pad && c2.x > c2.w + pad)
				return true;
			if (c0.y < -c0.w - pad && c1.y < -c1.w - pad && c2.y < -c2.w - pad)
				return true;
			if (c0.y > c0.w + pad && c1.y > c1.w + pad && c2.y > c2.w + pad)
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
		// SharedData::DepthTexture (CanonicalSceneDepth) is already canonical projection depth [0, 1].
		// Ignore invalid near/zero depth and far sky/void (>= 0.9999).
		if (clipDepth <= 1e-5 || clipDepth >= 0.9999)
			return localDepthM;

		float4 bedView = mul(ClipToView, float4(ndc, clipDepth, 1.0));
		if (abs(bedView.w) < 1e-5)
			return localDepthM;
		bedView.xyz /= bedView.w;

		const float3 bedWorld = mul(
			float3x4(ViewToWorld[0], ViewToWorld[1], ViewToWorld[2]),
			float4(bedView.xyz, 1.0));
		const float bedBelowWaterM = (a_baseWorld.z - bedWorld.z) * kUnitsToMeters;

		// bedBelowWaterM >= 0: true seabed below water surface.
		// bedBelowWaterM in (-1.5, 0): gentle beach/bank emerging right at shoreline -> damp to 0.
		// bedBelowWaterM <= -1.5: tall foreground obstacle (pier/hull/rock) -> keep open-water depth.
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
HS_CONSTANT_DATA_OUTPUT HS_PatchConstants(
	InputPatch<VS_OUTPUT, 3> patch,
	uint patchId : SV_PrimitiveID)
{
	HS_CONSTANT_DATA_OUTPUT output;
	const float3 p0 = patch[0].TexCoord0.xyz;
	const float3 p1 = patch[1].TexCoord0.xyz;
	const float3 p2 = patch[2].TexCoord0.xyz;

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
	output.Edges[0] = WaterTessellation::ComputeEdgeFactor(p1, p2);
	output.Edges[1] = WaterTessellation::ComputeEdgeFactor(p2, p0);
	output.Edges[2] = WaterTessellation::ComputeEdgeFactor(p0, p1);
	output.Inside = (output.Edges[0] + output.Edges[1] + output.Edges[2]) * (1.0 / 3.0);
	return output;
}

[domain("tri")]
	[partitioning("fractional_odd")]
	[outputtopology("triangle_cw")]
	[outputcontrolpoints(3)]
	[patchconstantfunc("HS_PatchConstants")]
	[maxtessfactor(64.0)] VS_OUTPUT
	HS_Main(
		InputPatch<VS_OUTPUT, 3> patch,
		uint i : SV_OutputControlPointID,
		uint patchId : SV_PrimitiveID) {
		return patch[i];
	}
#endif

#ifdef BSWATER_DOMAIN_SHADER
SamplerState WaterTessWrapSampler : register(s0);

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
#	ifdef CLIP_VOLUME
	dsout.ClipDistance = BARY_LERP(ClipDistance);
#	endif

	const float3 baseWorld = dsout.TexCoord0.xyz;
	const float distM = length(baseWorld) * WaterTessellation::kUnitsToMeters;
	const float distFade = 1.0 - smoothstep(115.0, 190.0, distM);

	float3 displacedWorld = baseWorld;
	if (WaterTessellation::IsEnabled() && distFade > 1e-4) {
		const float localDepthM = WaterTessellation::EstimateLocalWaterDepthM(baseWorld);
		// McCowan (1894) physical shallow-water wave damping:
		// 0 at shoreline (< 0.35 m), gentle micro-swell in 0.8 m creeks, full 3D swells in > 3.0 m harbor/ocean.
		const float depthWeight = smoothstep(0.35, 3.0, localDepthM);
		const float totalW = depthWeight * distFade;
		if (totalW > 1e-4) {
			const float2 worldM = (baseWorld.xy + PosAdjust.xy) * WaterTessellation::kUnitsToMeters;
			const float swellEnv = WaterWaves::SwellGroupEnvelope(worldM, SharedData::Timer);

			const float2 uv1 = WaterWaves::WorldWaveUv(baseWorld.xy, PosAdjust.xy, WaterWaves::kInvDomainUnits.y);

			// Distance-matched mip level avoids vertex-level spatial aliasing on far triangles.
			const float mip0 = clamp(log2(max(distM * 0.022, 1.0)), 0.0, 4.0);
			const float mip1 = clamp(log2(max(distM * 0.055, 1.0)), 0.0, 5.0);

			// Synchronized EasyWaterscape Voronoi Cell Bombing on Cascade 0 matches PS normals 1:1.
			const float3 d0 = WaterWaves::SampleCellBombedDisplacementC0(
								  WaterTessWrapSampler, baseWorld.xy, PosAdjust.xy, distM, mip0) *
			                  swellEnv;
			const float c1Weight = 0.95 * (1.0 - smoothstep(65.0, 155.0, distM));
			const float3 d1 = WaterWaves::WaterWaveDisplacement.SampleLevel(
																   WaterTessWrapSampler, float3(uv1, 1.0), mip1)
			                      .xyz *
			                  c1Weight;

			float3 dispM = d0 + d1;
			// Horizontal Gerstner chop pinches crests sharply inward (1:1 synced with WaterWaveCS Jacobian) and tapers near shores.
			dispM.xy *= (totalW * depthWeight);
			// Vertical wave amplitude capped below McCowan breaking limit (0.55 * depth, up to 3.0 m storm swells).
			const float maxSafeZ = min(3.0, localDepthM * 0.55);
			dispM.z = clamp(dispM.z * totalW, -maxSafeZ, maxSafeZ);

			displacedWorld = baseWorld + dispM * WaterTessellation::kMetersToUnits;
		}
	}

	// Recompute all world-position-dependent interpolants identically across STENCIL/SSLR/SURFACE/UNDERWATER.
	dsout.TexCoord0 = float4(displacedWorld, length(displacedWorld));
#	if !defined(OG)
	// Preserve exact undisplaced Lagrangian grid position in WPosition so Pixel Shader samples
	// FFT slopes and wave heights at the exact pre-displacement UV (matches EasyWaterscape
	// WPT_ExcludeAllShaderOffsets; eliminates 1-2 m Gerstner crest/normal smear).
	dsout.WPosition = float4(baseWorld, 1.0);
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
