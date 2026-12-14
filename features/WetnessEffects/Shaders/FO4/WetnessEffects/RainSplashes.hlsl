// Physically based GPU-instanced Easy Rain ground, roof & water impact splashes (Stage B2):
//   - World-locked coarse screen-grid compute builder (CS_BuildSplashes, 320x180 UV-uniform grid -> resolution-
//     independent density at both 1080p and 4K) reconstructing exact world position & surface normal from SceneDepth
//     and GBufferNormal (covering terrain, roads, roofs, car hoods, stairs, props and water surfaces, since FO4's
//     stock kRainOcclusion skips single-sided landscape terrain).
//   - 3 overlapping world-space LOD bands (0.20 m near, 0.333 m mid, 0.50 m far) using double-precision CPU integer
//     camera cell base + fractional offset so splashes stay 100% world-locked with zero swimming under camera motion,
//     and deterministic tile ownership guarantees zero duplicate stacking without atomic contention.
//   - Exact kRainOcclusion 512x512 depth-map culling per landed splash: zero splashes ever leak under roofs, eaves,
//     porches, bridges or canopies.
//   - Easy Rain 5.6 source-verified assets & materials (D:\Unreal Project\Easy Rain 5.6\EasyRain):
//       * Splashes_Large (M_niagara_splashLarge): T_animDroplets_A_01_Mask (512x256, 4x2=8 SubUV frames, RGB 3-channel
//         packed variations selected by MaterialExpressionIf_2: R>0.65 jets, G 0.15..0.65 bursts, B<0.15 crowns),
//         PivotInUVSpace=(0.5, 0.75) (V=0 airborne tips UP, V=1 crown base DOWN), MipBias=-2.0, T_splashScale_01_Mask
//         world-space scale variation, and MF_EasyRain_SplashOffset camera-toward depth lift.
//       * Splashes_Small (M_niagara_splashSmall): T_squareGradient_01 velocity-aligned ballistic micro-droplets
//         (initial cone speed 0.55..1.85 m/s, drag 1.0, gravity -3.8 m/s^2, lifetime 0.14..0.38 s, ScaleSpriteSizeBySpeed
//         stretching, MF_WF_AlphaOverDistance fade over 12 m).
//   - Unified physical lighting & Easy Rain BLEND_Translucent (SRC_ALPHA / INV_SRC_ALPHA) composition: reuses Stage B1
//     1/4-res SceneBacklight (MF_EasyRain_Backlighting + Contrast_Preserve_Color + Desaturation 0.30), glimmer_32.uvol
//     (gust wave & MF_EasyRain_Glimmer), Atmosphere::SkyLight, sun/moon DeckShadow + water Mie phase, W6.1 lightning,
//     LightLimitFix 3D clustered local lights, and Atmosphere::Aerial / SkyFogTo extinction.

#include "FO4/Depth.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/ForwardPosition.hlsli"
#include "FO4/GBuffer.hlsli"
#include "FO4/LinearSampler.hlsli"
#ifdef RAIN_SPLASH_PS
#	include "FO4/Atmosphere/Fog.hlsli"
#	include "FO4/LightLimitFixForward.hlsli"
#endif

struct SplashInstance
{
	float4 PosAndAge;      // xyz camera-relative impact pos (m), w age01 [0..1]
	float4 NormalAndSize;  // xyz world surface normal, w splash physical size (m)
	float4 Meta;           // x type (0=Large, 1=Small), y variantRand [0..1], z alphaWeight, w seedHash [0..1]
};

cbuffer RainSplashesCB : register(b0)
{
	float4 Viewport;       // xy main viewport (px), zw 1 / main viewport (px)
	float4 GridDims;       // xy spawn grid (320x180), zw 1 / gridDims
	int4 CamCellBase;      // xyz floor(camWorldM), w maxInstances
	float4 CamCellFrac;    // xyz frac(camWorldM) [0..1), w unitsToM (1/70)
	float4 CamPosMod100;   // xyz camWorldM mod 100 m, w hasRainOcclusion (0/1)
	float4 RainVel;        // xyz raindrop world velocity (m/s), w rainIntensity [0..1]
	float4 SplashParams;   // x spawnProb [0..1], y opacityScale, z splashScale, w gustBreakup [0..1]
	float4 OpticalParams;  // x backlightScale, y glimmerScale, z simTimeSec, w hasLocalLights (0/1)
	float4 AtmoFlags;      // x hasAtmosphere (0/1), y hasAtmosphereFog (0/1), z hasGBufferNormal (0/1), w hasSceneStencil (0/1)
	float4 OccRow0;        // RE::Precipitation::GetOcclusionMatrix() row 0
	float4 OccRow1;        // row 1
	float4 OccRow2;        // row 2
	float4 SplashRanges;   // x nearMaxM, y midMaxM, z farMaxM, w smallMaxM
	float4 SplashTuning;   // x densityScale, y hasGBufferAmbient (0/1), zw unused
};

uint SplashHash(uint a_x)
{
	a_x = (a_x ^ 61u) ^ (a_x >> 16u);
	a_x *= 9u;
	a_x = a_x ^ (a_x >> 4u);
	a_x *= 0x27d4eb2du;
	a_x = a_x ^ (a_x >> 15u);
	return a_x;
}

uint HashCellCycle(int3 a_cell, uint a_cycle, uint a_salt)
{
	uint h = SplashHash(asuint(a_cell.x) ^ 0x9E3779B9u);
	h = SplashHash(h ^ asuint(a_cell.y) ^ 0x85EBCA6Bu);
	h = SplashHash(h ^ asuint(a_cell.z) ^ 0xC2B2AE35u);
	h = SplashHash(h ^ (a_cycle * 0x27D4EB2Du) ^ a_salt);
	return h;
}

float4 Hash4FromSeed(uint a_seed)
{
	const uint h0 = SplashHash(a_seed * 4u + 1u);
	const uint h1 = SplashHash(a_seed * 4u + 2u);
	const uint h2 = SplashHash(a_seed * 4u + 3u);
	const uint h3 = SplashHash(a_seed * 4u + 4u);
	return float4(h0 >> 8u, h1 >> 8u, h2 >> 8u, h3 >> 8u) * (1.0 / 16777216.0);
}

#ifdef RAIN_SPLASH_STENCIL_CS
Texture2D<uint2> RawMainStencil : register(t0);
RWTexture2D<uint> PrepassStencilOut : register(u0);

// 1/2-res 2x2 bitwise-OR snapshot of post-DeferredPrePass kMain stencil (captured before DeferredLights clears it).
[numthreads(8, 8, 1)] void CS_CopyPrepassStencil(uint3 a_id : SV_DispatchThreadID)
{
	uint dstW = 0u, dstH = 0u;
	PrepassStencilOut.GetDimensions(dstW, dstH);
	if (a_id.x >= dstW || a_id.y >= dstH)
		return;
	uint srcW = 0u, srcH = 0u;
	RawMainStencil.GetDimensions(srcW, srcH);
	const int2 maxPx = int2(max(srcW, 1u) - 1u, max(srcH, 1u) - 1u);
	const int2 p0 = min(int2(a_id.xy * 2u), maxPx);
	const int2 p1 = min(p0 + int2(1, 0), maxPx);
	const int2 p2 = min(p0 + int2(0, 1), maxPx);
	const int2 p3 = min(p0 + int2(1, 1), maxPx);
	const uint s = RawMainStencil.Load(int3(p0, 0)).y | RawMainStencil.Load(int3(p1, 0)).y |
	               RawMainStencil.Load(int3(p2, 0)).y | RawMainStencil.Load(int3(p3, 0)).y;
	PrepassStencilOut[a_id.xy] = s & 0xFFu;
}
#endif

#ifdef RAIN_SPLASH_BUILD_CS
Texture2D<float> SceneDepth : register(t0);
Texture2D<float4> GBufferNormal : register(t1);
Texture2D<float> RainOcclusionDepth : register(t2);
Texture2D<float> SplashScaleTex : register(t3);
Texture3D<float> GlimmerVolumeTex : register(t4);
Texture2D<uint> PrepassStencil : register(t5);
Texture2D<float4> GBufferAmbient : register(t6);
SamplerState LinearWrapSamp : register(s0);
SamplerState PointClampSamp : register(s1);
AppendStructuredBuffer<SplashInstance> OutSplashes : register(u0);

bool IsDynamicCharacterPixel(int2 a_px)
{
	// FO4 DeferredPrePass writes stencil bit 7 (0x80) on all dynamic actor/character meshes (player, NPCs, creatures,
	// robots: skin, hair, clothing, armor, Pip-Boy) even when EnableCharacterLighting is off; snapshotted at
	// PostDeferredPrePass into 1/2-res R8_UINT before DeferredLights clears kMain stencil.
	if (AtmoFlags.w > 0.5) {
		if ((PrepassStencil.Load(int3(a_px >> 1, 0)) & 0x80u) != 0u)
			return true;
	}
	if (SplashTuning.y > 0.5) {
		const uint matClass = (uint)round(GBufferAmbient.Load(int3(a_px, 0)).w * 255.0);
		// FO4 DFPrePass.hlsl fallback: 1 = hair, 4 = Pip-Boy screen, 5 = skin/face.
		if (matClass == 1u || matClass == 4u || matClass == 5u)
			return true;
	}
	return false;
}

bool IsSplashOccludedByRoof(float3 a_relM)
{
	if (CamPosMod100.w < 0.5)
		return false;
	const float3 relUnits = a_relM / max(CamCellFrac.w, 1e-6);
	const float4 p = float4(relUnits, 1.0);
	const float occU = dot(OccRow0, p) * 0.5 + 0.5;
	const float occV = -dot(OccRow1, p) * 0.5 + 0.5;
	const float occZ = dot(OccRow2, p);
	if (occU < 0.0 || occU > 1.0 || occV < 0.0 || occV > 1.0)
		return false;
	const float occDepth = RainOcclusionDepth.SampleLevel(PointClampSamp, float2(occU, occV), 0).x;
	// 0.0025 bias (~10 cm in occlusion ortho range) keeps splashes resting ON exposed roofs/bridges/cars unoccluded
	// by their own depth texel while cleanly culling everything under roofs, eaves, porches and canopies.
	return occZ > occDepth + 0.0025;
}

bool ReconstructSurface(float2 a_uv, out float3 o_relM, out float3 o_worldNormal, out float o_distM)
{
	o_relM = 0.0;
	o_worldNormal = float3(0.0, 0.0, 1.0);
	o_distM = 0.0;

	const int2 px = clamp(int2(a_uv * Viewport.xy), int2(0, 0), int2(Viewport.xy) - 1);
	const float rawDepth = SceneDepth.Load(int3(px, 0));
	if (FO4Depth::IsFirstPerson(rawDepth) || rawDepth >= 1.0 - 64.0 / 16777215.0)
		return false;
	if (IsDynamicCharacterPixel(px))
		return false;

	const float3 viewPos = FO4Forward::Unproject(a_uv, FO4Depth::ProjectionDepth(rawDepth, false));
	const float3 relUnits = FrameBuffer::ViewToWorld(viewPos, true);
	o_relM = relUnits * CamCellFrac.w;
	o_distM = length(o_relM);
	if (o_distM < 0.65 || o_distM > SplashRanges.z)
		return false;

	// Decode GBuffer normal (view space -> world space) and also cross-check a local depth-tangent normal so water
	// surfaces (drawn forward after deferred prepass) still report their true horizontal surface normal.
	float3 gbNormalWS = float3(0.0, 0.0, 0.0);
	if (AtmoFlags.z > 0.5) {
		const float2 enc = GBufferNormal.Load(int3(px, 0)).xy;
		const float3 viewN = FO4GBuffer::DecodeViewNormal(enc);
		gbNormalWS = normalize(FrameBuffer::ViewToWorld(viewN, false));
	}

	float3 depthNormalWS = gbNormalWS;
	const int2 pxR = min(px + int2(2, 0), int2(Viewport.xy) - 1);
	const int2 pxD = min(px + int2(0, 2), int2(Viewport.xy) - 1);
	const float dR = SceneDepth.Load(int3(pxR, 0));
	const float dD = SceneDepth.Load(int3(pxD, 0));
	if (!FO4Depth::IsFirstPerson(dR) && !FO4Depth::IsFirstPerson(dD) && dR < 1.0 - 64.0 / 16777215.0 &&
		dD < 1.0 - 64.0 / 16777215.0) {
		const float3 pR = FrameBuffer::ViewToWorld(FO4Forward::Unproject((float2(pxR) + 0.5) * Viewport.zw, FO4Depth::ProjectionDepth(dR, false)), true) * CamCellFrac.w;
		const float3 pD = FrameBuffer::ViewToWorld(FO4Forward::Unproject((float2(pxD) + 0.5) * Viewport.zw, FO4Depth::ProjectionDepth(dD, false)), true) * CamCellFrac.w;
		const float3 dX = pR - o_relM;
		const float3 dY = pD - o_relM;
		if (dot(dX, dX) < 0.16 && dot(dY, dY) < 0.16) {
			const float3 c = cross(dY, dX);
			const float lenSq = dot(c, c);
			if (lenSq > 1e-10) {
				depthNormalWS = c * rsqrt(lenSq);
				if (dot(depthNormalWS, -o_relM) < 0.0)
					depthNormalWS = -depthNormalWS;
			}
		}
	}

	// Pick the better upward-facing normal (protects flat water surfaces while keeping walls strictly rejected).
	o_worldNormal = (depthNormalWS.z > 0.90 && gbNormalWS.z < 0.90) ? depthNormalWS :
	                (AtmoFlags.z > 0.5 ? gbNormalWS : depthNormalWS);
	return true;
}

void TryEmitBand(int2 a_tile, float3 a_tileRelM, float3 a_tileNormal, float a_tileDistM, int a_subDiv,
	float a_bandFade, uint a_bandSalt, float a_distScaleMult)
{
	if (a_bandFade <= 1e-3)
		return;

	const float cellSize = 1.0 / float(a_subDiv);
	const float3 localM = CamCellFrac.xyz + a_tileRelM;
	const int2 cellXY = CamCellBase.xy * a_subDiv + int2(floor(localM.xy * float(a_subDiv)));
	// 0.8 m vertical quantization lets roofs & roads beneath them have distinct cells without splitting sloped roads.
	const int cellZ = int(floor((float(CamCellBase.z) + localM.z) * 1.25));
	const int3 cellId = int3(cellXY, cellZ);

	// Cell-static base timing hash (Easy Rain Splashes_Large lifetime 0.20..0.40 s).
	const uint baseSeed = HashCellCycle(cellId, 0u, a_bandSalt);
	const float4 baseH = Hash4FromSeed(baseSeed);
	const float period = lerp(0.24, 0.42, baseH.x);
	const float phase = OpticalParams.z / period + baseH.y;
	const uint cycleIdx = (uint)max(floor(phase), 0.0);
	const float age01 = frac(phase);

	// Per-cycle splash hash: re-randomizes landing spot, variation and size each drop impact while staying
	// 100% locked to the exact world spot for the full duration of this splash!
	const uint cycleSeed = HashCellCycle(cellId, cycleIdx, a_bandSalt ^ 0x517CC1B7u);
	const float4 cycH = Hash4FromSeed(cycleSeed);

	// Compute exact world-space splash XY offset inside the cell (relative to camera).
	const float2 cellOriginLocalXY = floor(localM.xy * float(a_subDiv)) * cellSize;
	const float2 splashLocalXY = cellOriginLocalXY + lerp(0.08, 0.92, cycH.xy) * cellSize;
	const float2 splashRelXY = splashLocalXY - CamCellFrac.xy;
	const float2 deltaXY = splashRelXY - a_tileRelM.xy;
	const float estRelZ = a_tileRelM.z - dot(deltaXY, a_tileNormal.xy) / max(a_tileNormal.z, 0.35);
	const float3 estRelM = float3(splashRelXY, estRelZ);

	// Project splash point into screen UV and enforce strict single-tile ownership (zero duplicate stacking).
	const float4 clip = mul(FrameBuffer::CameraViewProj, float4(estRelM / max(CamCellFrac.w, 1e-6), 1.0));
	if (clip.w <= 1e-3)
		return;
	const float2 ndc = clip.xy / clip.w;
	const float2 splashUv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
	if (any(splashUv < 0.0) || any(splashUv >= 1.0))
		return;
	const int2 ownerTile = int2(floor(splashUv * GridDims.xy));
	if (ownerTile.x != a_tile.x || ownerTile.y != a_tile.y)
		return;

	// Snap splash point to the exact pixel surface depth & normal at splashUv (cleanly hugs curbs, cars, roofs & stairs).
	float3 snapRelM;
	float3 snapNormal;
	float snapDistM;
	if (!ReconstructSurface(splashUv, snapRelM, snapNormal, snapDistM))
		return;
	if (abs(snapRelM.z - estRelM.z) > 0.45)
		return;
	// Only rain-exposed upward/sloped surfaces (reject walls, undersides, steep cliffs).
	if (snapNormal.z < 0.62)
		return;
	// Exact kRainOcclusion depth test: zero splashes under roofs, porches, bridges or overhangs!
	if (IsSplashOccludedByRoof(snapRelM))
		return;

	// Synced wind-gust density wave (exact same glimmer_32.uvol gust scroll as RainStreaks.hlsl) + T_splashScale_01_Mask.
	const float3 worldMod = CamPosMod100.xyz + snapRelM;
	const float3 gustUvw = worldMod * 0.10 - RainVel.xyz * (OpticalParams.z * 0.05);
	const float gustSample = GlimmerVolumeTex.SampleLevel(LinearWrapSamp, gustUvw, 0).r;
	const float gustMask = saturate(gustSample + (1.0 - SplashParams.w));

	const float spawnChance = saturate(SplashParams.x * lerp(0.55, 1.25, gustMask));
	if (cycH.z > spawnChance)
		return;

	// Easy Rain T_splashScale_01_Mask world-space patch modulation (organic larger vs finer splash clusters).
	const float2 scaleUv = worldMod.xy * 0.08 + float2(OpticalParams.z * 0.015, -OpticalParams.z * 0.011);
	const float patchScale = lerp(0.74, 1.24, SplashScaleTex.SampleLevel(LinearWrapSamp, scaleUv, 0).r);
	// Refined physical splash crown height (~5.6..10.0 cm near, scaling gently to 1.35x by 22 m):
	// readable liquid crowns on wet planks and asphalt without overpowering dark surfaces.
	const float distGrowth = lerp(1.0, 1.35, saturate(snapDistM / 22.0)) * a_distScaleMult;
	const float largeHeightM = lerp(0.056, 0.100, cycH.w) * patchScale * distGrowth * SplashParams.z;
	const float4 varH = Hash4FromSeed(cycleSeed ^ 0x6C8E9CF5u);

	SplashInstance inst;
	inst.PosAndAge = float4(snapRelM, age01);
	inst.NormalAndSize = float4(snapNormal, largeHeightM);
	inst.Meta = float4(0.0, varH.x, a_bandFade * gustMask, varH.y);
	OutSplashes.Append(inst);

	// Easy Rain Splashes_Small: in close range (< smallMaxM), spawn 1-2 ballistic bouncing micro-droplets scaled by rain intensity.
	if (snapDistM < SplashRanges.w) {
		const float smallDistFade = 1.0 - smoothstep(SplashRanges.w * 0.55, SplashRanges.w, snapDistM);
		const uint smallCount = (RainVel.w >= 0.45) ? 2u : 1u;
		[unroll] for (uint s = 0u; s < 2u; ++s)
		{
			if (s >= smallCount)
				break;
			const uint subSeed = SplashHash(cycleSeed ^ (0xA341316Cu * (s + 1u)));
			const float4 subH = Hash4FromSeed(subSeed);
			// Staggered micro-droplet age (slight offset relative to crown eruption).
			const float subAge = saturate((age01 - 0.03 * float(s)) / 0.92);
			if (subAge <= 0.0 || subAge >= 1.0)
				continue;
			SplashInstance smallInst;
			smallInst.PosAndAge = float4(snapRelM, subAge);
			// Easy Rain Splashes_Small Uniform Sprite Size 0.65..1.10 cm subtle glistening beads.
			smallInst.NormalAndSize = float4(snapNormal, lerp(0.0065, 0.0110, subH.x) * SplashParams.z);
			smallInst.Meta = float4(1.0, subH.y, a_bandFade * smallDistFade * gustMask, subH.z);
			OutSplashes.Append(smallInst);
		}
	}
}

[numthreads(8, 8, 1)] void CS_BuildSplashes(uint3 a_id : SV_DispatchThreadID)
{
	if (a_id.x >= (uint)GridDims.x || a_id.y >= (uint)GridDims.y)
		return;

	const float2 tileUv = (float2(a_id.xy) + 0.5) * GridDims.zw;
	float3 relM;
	float3 worldNormal;
	float distM;
	if (!ReconstructSurface(tileUv, relM, worldNormal, distM))
		return;
	if (worldNormal.z < 0.52)
		return;

	const int2 tile = int2(a_id.xy);
	const float nearFade = smoothstep(0.65, 1.15, distM) * (1.0 - smoothstep(SplashRanges.x * 0.72, SplashRanges.x, distM));
	const float midFade = smoothstep(SplashRanges.x * 0.62, SplashRanges.x * 0.92, distM) *
	                      (1.0 - smoothstep(SplashRanges.y * 0.76, SplashRanges.y, distM));
	const float farFade = smoothstep(SplashRanges.y * 0.70, SplashRanges.y * 0.95, distM) *
	                      (1.0 - smoothstep(SplashRanges.z * 0.78, SplashRanges.z, distM));

	// 3 overlapping world-space bands (cell sizes: 0.20 m near [25/m^2], 0.333 m mid [9/m^2], 0.50 m far [4/m^2]).
	if (nearFade > 1e-3)
		TryEmitBand(tile, relM, worldNormal, distM, 5, nearFade, 0x11111111u, 1.00);
	if (midFade > 1e-3)
		TryEmitBand(tile, relM, worldNormal, distM, 3, midFade, 0x22222222u, 1.12);
	if (farFade > 1e-3)
		TryEmitBand(tile, relM, worldNormal, distM, 2, farFade, 0x33333333u, 1.25);
}
#endif

#ifdef RAIN_SPLASH_ARGS_CS
ByteAddressBuffer RawCountIn : register(t0);
RWByteAddressBuffer DrawArgsOut : register(u0);

[numthreads(1, 1, 1)] void CS_FinalizeSplashArgs(uint3 a_id : SV_DispatchThreadID)
{
	const uint rawCount = RawCountIn.Load(0);
	const uint clampedCount = min(rawCount, (uint)CamCellBase.w);
	// D3D11_DRAW_INSTANCED_INDIRECT_ARGS: VertexCountPerInstance=6, InstanceCount, StartVertex=0, StartInstance=0
	DrawArgsOut.Store4(0, uint4(6u, clampedCount, 0u, 0u));
}
#endif

#if defined(RAIN_SPLASH_VS) || defined(RAIN_SPLASH_PS)
struct VSOutput
{
	float4 Position : SV_Position;
	float2 UV : TEXCOORD0;
	float3 RelM : TEXCOORD1;
	float4 Params : TEXCOORD2;           // x distM, y alphaWeight * aaScale, z age01, w type (0=Large, 1=Small)
	float4 VariantAndOffset : TEXCOORD3; // x variantRand, y seedHash, zw BacklightOffset
};
#endif

#ifdef RAIN_SPLASH_VS
StructuredBuffer<SplashInstance> SplashInstances : register(t0);

VSOutput VS_RainSplash(uint a_vertexId : SV_VertexID, uint a_instanceId : SV_InstanceID)
{
	VSOutput o = (VSOutput)0;
	o.Position = float4(0.0, 0.0, -2.0, 1.0);

	const SplashInstance inst = SplashInstances[a_instanceId];
	const float cornerU = (a_vertexId == 1u || a_vertexId == 4u || a_vertexId == 5u) ? 1.0 : 0.0;
	const float cornerV = (a_vertexId == 2u || a_vertexId == 3u || a_vertexId == 5u) ? 1.0 : 0.0;

	const float3 impactRelM = inst.PosAndAge.xyz;
	const float age01 = inst.PosAndAge.w;
	const float3 surfNormal = normalize(inst.NormalAndSize.xyz);
	const float baseSizeM = inst.NormalAndSize.w;
	const bool isSmall = inst.Meta.x > 0.5;
	const float variantRand = inst.Meta.y;
	const float alphaWeight = inst.Meta.z;
	const float seedHash = inst.Meta.w;

	const float invProjY = 1.0 / max(abs(FrameBuffer::CameraProj._22), 0.1);
	const float3 camUp = normalize(FrameBuffer::ViewToWorld(float3(0.0, 1.0, 0.0), false));
	const float3 camRight = normalize(FrameBuffer::ViewToWorld(float3(1.0, 0.0, 0.0), false));

	float3 worldM = impactRelM;
	float2 uv = float2(cornerU, cornerV);
	float aaScale = 1.0;

	if (!isSmall) {
		// ---- Easy Rain Splashes_Large (M_niagara_splashLarge) ----
		// 4x2 = 8 SubUV frames (T_animDroplets_A_01_Mask.png): V=0 airborne tips UP, V=1 crown base DOWN.
		// PivotInUVSpace = (0.5, 0.75) seats the liquid crown flush on the impact surface.
		const float distM = max(length(impactRelM), 0.1);
		const float3 viewDir = impactRelM / distM;
		const float3 upRef = normalize(lerp(surfNormal, float3(0.0, 0.0, 1.0), 0.35));

		// Smoothly tilt vertical axis slightly toward camera-up when looking nearly straight down (>45 deg).
		const float nadir = smoothstep(0.65, 0.96, abs(dot(viewDir, upRef)));
		const float3 quadUp = normalize(lerp(upRef, camUp, nadir * 0.60));
		float3 quadRight = cross(viewDir, quadUp);
		const float rLen = length(quadRight);
		quadRight = rLen > 1e-3 ? (quadRight / rLen) : camRight;

		// Subtle growth over lifetime (Easy Rain ScaleSpriteSize001) + horizontal mirror diversity.
		const float lifeScale = lerp(0.76, 1.18, smoothstep(0.0, 0.65, age01));
		const float h = baseSizeM * lifeScale;
		const float w = h * lerp(0.88, 1.18, seedHash);

		// MF_EasyRain_SplashOffset: gentle camera-toward lift (4.5 cm) + 1.2 cm normal lift prevents hard ground cut.
		const float camLift = min(0.045, distM * 0.12);
		const float3 centerM = impactRelM + upRef * 0.012 - viewDir * camLift;

		// V=0 -> +0.75 * h (UP), V=1 -> -0.25 * h (DOWN), V=0.75 -> 0 (impact surface contact).
		worldM = centerM + quadRight * ((cornerU - 0.5) * w) + quadUp * ((0.75 - cornerV) * h);

		// Step cleanly across the 7 active droplet frames (frames 0..6; frame 7 in T_animDroplets_A_01_Mask is near-empty).
		const uint frame = min((uint)(age01 * 7.0), 6u);
		const uint col = frame & 3u;
		const uint row = frame >> 2u;
		const float localU = (seedHash > 0.5) ? (1.0 - cornerU) : cornerU;
		// Inset by 1 texel (1/512, 1/256) so MipBias=-2.0 never bleeds across adjacent SubUV tiles.
		const float u0 = (float(col) + lerp(0.008, 0.992, localU)) * 0.25;
		const float v0 = (float(row) + lerp(0.008, 0.992, cornerV)) * 0.50;
		uv = float2(u0, v0);
	} else {
		// ---- Easy Rain Splashes_Small (M_niagara_splashSmall) ----
		// Ballistic bouncing micro-droplet: Easy Rain AddVelocity cone (0.55..1.85 m/s), Drag=1.0, Gravity=-3.8 m/s^2,
		// Lifetime 0.14..0.38 s, VelocityAligned stretched by ScaleSpriteSizeBySpeed.
		const float lifeSec = lerp(0.14, 0.38, variantRand);
		const float t = age01 * lifeSec;

		// Build orthonormal tangent frame around surface normal.
		const float3 upN = surfNormal;
		const float3 refAxis = abs(upN.z) < 0.9 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
		const float3 tanX = normalize(cross(refAxis, upN));
		const float3 tanY = cross(upN, tanX);

		const float az = seedHash * 6.28318530718;
		float sAz = 0.0, cAz = 1.0;
		sincos(az, sAz, cAz);
		const float coneRad = lerp(0.22, 1.05, frac(seedHash * 17.31 + variantRand * 5.7));
		float sCone = 0.0, cCone = 1.0;
		sincos(coneRad, sCone, cCone);
		const float speed0 = lerp(0.65, 1.85, frac(seedHash * 9.17 + variantRand * 13.7));
		const float3 launchDir = normalize(upN * cCone + (tanX * cAz + tanY * sAz) * sCone);
		const float3 v0 = launchDir * speed0;

		// Analytic damped projectile (drag k = 1.0, gravity = -3.8 m/s^2).
		const float expDrag = exp(-t);
		const float3 disp = v0 * (1.0 - expDrag) + float3(0.0, 0.0, -1.9 * t * t);
		const float3 vel = v0 * expDrag + float3(0.0, 0.0, -3.8 * t);
		// Prevent micro-droplets from sinking below the impact plane.
		const float3 posRelM = impactRelM + float3(disp.xy, max(disp.z, 0.005));

		const float distM = max(length(posRelM), 0.1);
		const float3 viewDir = posRelM / distM;
		const float speed = length(vel);
		const float3 streakDir = speed > 1e-3 ? (vel / speed) : upN;

		float3 sideDir = cross(viewDir, streakDir);
		const float sideLen = length(sideDir);
		sideDir = sideLen > 1e-3 ? (sideDir / sideLen) : camRight;

		const float mPerPx = (2.0 * distM * invProjY) * Viewport.w;
		const float baseHalfW = baseSizeM * 0.5;
		const float halfW = max(baseHalfW, mPerPx * 1.15);
		aaScale = saturate(baseHalfW / max(halfW, 1e-6));
		const float stretch = clamp(1.4 + speed * 2.2, 1.4, 5.5);
		const float halfL = max(baseHalfW * stretch, halfW * 1.15);

		const float camLift = min(0.025, distM * 0.08);
		const float3 centerM = posRelM - viewDir * camLift;
		worldM = centerM + sideDir * ((cornerU - 0.5) * 2.0 * halfW) + (-streakDir) * ((cornerV - 0.5) * 2.0 * halfL);
		uv = float2(cornerU, cornerV);
	}

	const float3 worldUnits = worldM / max(CamCellFrac.w, 1e-6);
	const float4 clip = mul(FrameBuffer::CameraViewProj, float4(worldUnits, 1.0));
	if (clip.w <= 1e-3)
		return o;

	// Easy Rain N_EasyRain_Niagara:backlighting deterministic per-splash 2D disk UV offset (spread=0.1 / 2.8).
	float bSin = 0.0, bCos = 1.0;
	sincos((seedHash * 3.7 + variantRand) * 6.28318530718, bSin, bCos);
	const float bRadius = frac(seedHash * 11.3) * (0.10 / 2.8);
	const float invAspect = Viewport.y * Viewport.z;

	o.Position = clip;
	o.UV = uv;
	o.RelM = worldM;
	o.Params = float4(length(worldM), alphaWeight * aaScale, age01, isSmall ? 1.0 : 0.0);
	o.VariantAndOffset = float4(variantRand, seedHash, bCos * invAspect * bRadius, bSin * bRadius);
	return o;
}
#endif

#ifdef RAIN_SPLASH_PS
Texture2D<float> SceneDepth : register(t0);
Texture2D<float4> SplashDropletsTex : register(t1);
Texture2D<float> SplashDotTex : register(t2);
Texture3D<float> GlimmerVolumeTex : register(t3);
Texture2D<float4> BacklightSceneTex : register(t4);
Texture2D<uint> PrepassStencil : register(t5);
Texture2D<float4> GBufferAmbient : register(t6);
SamplerState LinearWrapSamp : register(s0);

// UE 5.6 Contrast_Preserve_Color (same as RainStreaks.hlsl).
float3 ContrastPreserveColor(float3 a_color, float a_contrast)
{
	const float3 c = max(a_color, 0.0);
	const float lenSq = dot(c, c);
	if (lenSq <= 1e-10)
		return 0.0;
	const float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
	return (c * rsqrt(lenSq)) * pow(max(luma, 0.0), a_contrast);
}

// Normalized 3-component water droplet phase function (Garg & Nayar 2006 / Rousseau et al. 2006).
float WaterDropPhase(float a_cosTheta)
{
	return 0.28 / (4.0 * Atmosphere::PI) +
	       0.52 * Atmosphere::HenyeyGreenstein(0.72, a_cosTheta) +
	       0.20 * Atmosphere::HenyeyGreenstein(-0.35, a_cosTheta);
}

float4 PS_RainSplash(VSOutput a_in) : SV_Target
{
	const float distM = max(a_in.Params.x, 0.05);
	const float2 uv = a_in.Position.xy * Viewport.zw;

	// 1. SceneDepth occlusion against foreground walls, characters, trees & first-person weapon, with soft ground bias
	//    matching MF_EasyRain_SplashOffset so the splash base seats flush on sloped roads without harsh clipping.
	const int2 screenPx = int2(a_in.Position.xy);
	const float rawDepth = SceneDepth.Load(int3(screenPx, 0));
	if (FO4Depth::IsFirstPerson(rawDepth))
		discard;
	float softVis = 1.0;
	[branch] if (rawDepth < 1.0 - 64.0 / 16777215.0)
	{
		const float3 viewPosSurf = FO4Forward::Unproject(uv, FO4Depth::ProjectionDepth(rawDepth, false));
		const float surfaceDistM = length(viewPosSurf) * max(CamCellFrac.w, 1e-6);
		// On static ground/roads allow 8 cm grazing ground tolerance; on foreground character silhouettes (stencil bit 7)
		// apply strict depth clipping so splashes on pavement behind the player never bleed onto clothing or hair.
		const bool isCharFg = (AtmoFlags.w > 0.5) && ((PrepassStencil.Load(int3(screenPx >> 1, 0)) & 0x80u) != 0u);
		const float depthBias = isCharFg ? -0.02 : 0.08;
		const float depthSpan = isCharFg ? 0.04 : 0.16;
		softVis = saturate((surfaceDistM + depthBias - distM) / depthSpan);
		if (softVis <= 1e-4)
			discard;
	}

	const float age01 = a_in.Params.z;
	const bool isSmall = a_in.Params.w > 0.5;
	const float variantRand = a_in.VariantAndOffset.x;

	// 2. Sample Easy Rain splash mask with crisp liquid edge response (pow 1.45 preserves delicate late-frame
	//    droplets in frames 4..6 while keeping G-channel halo skirts tightly sculpted into distinct water beads).
	float texAlpha = 0.0;
	float lifeEnv = 1.0;
	if (!isSmall) {
		// M_niagara_splashLarge: TMVM_MipBias = -2.0 on 3-channel packed T_animDroplets_A_01_Mask
		// (42% B concave water crown, 38% R sharp upward jets, 20% G tightened droplet burst).
		const float3 rgb = SplashDropletsTex.SampleBias(LinearSampler, a_in.UV, -2.0).rgb;
		float ch = 0.0;
		if (variantRand < 0.42) {
			ch = rgb.b;
		} else if (variantRand < 0.80) {
			ch = rgb.r;
		} else {
			ch = smoothstep(0.14, 0.88, rgb.g);
		}
		texAlpha = pow(max(ch, 0.0), 1.38);
		texAlpha = smoothstep(0.02, 0.92, texAlpha);
		lifeEnv = smoothstep(0.0, 0.07, age01) * (1.0 - smoothstep(0.72, 1.0, age01));
	} else {
		// M_niagara_splashSmall: T_squareGradient_01 subtle glistening water bead.
		const float dotRaw = SplashDotTex.Sample(LinearSampler, a_in.UV).r;
		texAlpha = smoothstep(0.05, 0.92, pow(max(dotRaw, 0.0), 1.50));
		lifeEnv = smoothstep(0.0, 0.09, age01) * (1.0 - smoothstep(0.60, 1.0, age01));
	}
	if (texAlpha <= 0.01)
		discard;

	// 3. Easy Rain 3D crystalline glimmer (MF_EasyRain_Glimmer, synced with RainStreaks.hlsl).
	const float3 worldM = CamPosMod100.xyz + a_in.RelM;
	const float simTime = OpticalParams.z;
	const float3 glimmerUvw = (1.0 - (worldM + float3(0.0, 0.0, simTime * 30.0))) * (0.10 * (0.35 + 0.65 * a_in.VariantAndOffset.y));
	const float glimmerRaw = GlimmerVolumeTex.Sample(LinearWrapSamp, glimmerUvw).r;
	const float glimmerSpark = saturate(glimmerRaw - 0.75) * 10.0 * OpticalParams.y;

	const float3 viewDir = a_in.RelM / distM;
	const float distKm = distM * 0.001;

	// 4. Unified physical lighting (zero authored TESWeather colors, single Atmosphere/Deck model):
	float3 skyAmbient = 0.0;
	float3 directLight = 0.0;
	[branch] if (AtmoFlags.x > 0.5)
	{
		const Atmosphere::Params p = Atmosphere::Current();
		const Atmosphere::Frame f = Atmosphere::CurrentFrame();
		const float r = Atmosphere::CameraRadius(p);
		skyAmbient = Atmosphere::SkyLight(f, AtmosphereAmbient, f.cameraZ, float3(0.0, 0.0, 1.0), 0.35) + f.airglow;
		if (any(f.sunIlluminance > 0.0) && f.skySun.z > -0.05) {
			const float3 sunTrans = Atmosphere::SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, f.skySun.z);
			const float deckShadow = Atmosphere::DeckShadow(f, f.cameraZ, f.deckSun.x);
			directLight += sunTrans * (f.sunIlluminance * deckShadow * WaterDropPhase(dot(viewDir, f.skySun)) * Atmosphere::PI);
		}
		if (any(f.moonIlluminance > 0.0) && f.moonDirection.z > 0.0) {
			const float3 moonTrans = Atmosphere::SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, f.moonDirection.z);
			const float deckShadow = Atmosphere::DeckShadow(f, f.cameraZ, f.deckMoon.x);
			directLight += moonTrans * (f.moonIlluminance * deckShadow * WaterDropPhase(dot(viewDir, f.moonDirection)) * Atmosphere::PI);
		}
	}
	else
	{
		skyAmbient = FO4SharedData::GetAmbientLinear(float3(0.0, 0.0, 1.0));
	}

	//    W6.1 3D thunderstorm lightning illuminates ground/roof splashes in sync with clouds, bolts & rain streaks.
	float3 lightningLight = 0.0;
	const float4 lPos = FO4SharedData::WeatherLightningPos;
	const float4 lCol = FO4SharedData::WeatherLightningLight;
	[branch] if (lCol.w > 0.0 && lPos.w > 0.0)
	{
		const float3 toBoltKm = lPos.xyz - a_in.RelM * 0.001;
		const float d2 = dot(toBoltKm, toBoltKm);
		const float3 boltDir = toBoltKm * rsqrt(max(d2, 1e-6));
		const float airRadius = max(lPos.w, 1.5);
		const float atten = 1.0 / (d2 + airRadius * airRadius);
		lightningLight = lCol.rgb * (atten * WaterDropPhase(dot(viewDir, boltDir)) * Atmosphere::PI);
	}

	//    LightLimitFix 3D clustered local lights (streetlamps, neon, fires, Pip-Boy flashlight).
	float3 localLight = 0.0;
	[branch] if (OpticalParams.w > 0.5)
	{
		const float3 worldUnits = a_in.RelM / max(CamCellFrac.w, 1e-6);
		const float3 viewPos = FrameBuffer::WorldToView(worldUnits, true);
		uint lightOffset = 0u, lightCount = 0u;
		if (FO4LightLimitFix::GetClusterLights(viewPos, lightOffset, lightCount)) {
			[loop] for (uint i = 0u; i < min(lightCount, 16u); ++i)
			{
				const uint idx = LightLimitFix::lightList[lightOffset + i];
				const LightLimitFix::Light lamp = LightLimitFix::lights[idx];
				if (LightLimitFix::IsLightIgnored(lamp))
					continue;
				const float3 toLight = normalize(lamp.positionWS.xyz - worldUnits);
				const float3 c = FO4LightLimitFix::GetEffectLightColor(idx, lamp, viewPos, worldUnits, a_in.Position.xy);
				localLight += max(c, 0.0) * (WaterDropPhase(dot(viewDir, toLight)) * Atmosphere::PI);
			}
		}
	}

	//    Easy Rain MF_EasyRain_effects + MF_EasyRain_Backlighting refractive background transmission (reusing Stage B1).
	const float3 sceneBg = BacklightSceneTex.SampleLevel(LinearSampler, uv, 0).rgb;
	const float bgLuma = dot(sceneBg, float3(0.2126, 0.7152, 0.0722));
	const float3 ambientRefract = lerp(sceneBg, bgLuma.xxx, 0.30);

	const float2 bOff = a_in.VariantAndOffset.zw;
	const float3 b1 = BacklightSceneTex.SampleLevel(LinearSampler, saturate(uv + bOff), 0).rgb;
	const float3 b2 = BacklightSceneTex.SampleLevel(LinearSampler, saturate(uv + bOff * 0.5), 0).rgb;
	const float3 b3 = BacklightSceneTex.SampleLevel(LinearSampler, saturate(uv + bOff * 2.0), 0).rgb;
	const float3 rawBacklight = lerp(lerp(b1, b2, 0.5), b3, 0.5);
	// Splashes sit on surfaces rather than near-lens bokeh, so use gentle backlighting (0.45x) to avoid milky glow.
	const float3 backlightGlow = ContrastPreserveColor(rawBacklight, 1.0) * (0.45 * OpticalParams.x);

	//    Beer-Lambert atmospheric & storm fog extinction.
	float mediumTrans = 1.0;
	[branch] if (AtmoFlags.y > 0.5)
	{
		mediumTrans *= Atmosphere::Aerial(uv, distKm).a;
		float fogTrans = 1.0;
		float3 unusedFog = 0.0;
		Atmosphere::SkyFogTo(viewDir, uv, true, distKm, fogTrans, unusedFog);
		mediumTrans *= fogTrans;
	}

	// 5. Easy Rain BLEND_Translucent (SRC_ALPHA / INV_SRC_ALPHA) composition: glassy translucent liquid film
	//    calibrated between v4 (0.66, chalky) and v5 (0.34, too faint) so dark wet planks/asphalt show cleanly
	//    through the body (>50% transmission even at core) while sky, streetlamps and lightning catch crisp rims.
	const float rainRamp = smoothstep(0.002, 0.18, RainVel.w);
	const float typeGain = isSmall ? 0.50 : 0.46;
	const float alpha = saturate(texAlpha * lifeEnv * softVis * a_in.Params.y * SplashParams.y * rainRamp * typeGain);
	if (alpha <= 1e-4)
		discard;

	const float localLuma = dot(localLight, float3(0.2126, 0.7152, 0.0722));
	const float3 softLocal = localLight * (1.35 / (1.0 + 0.38 * localLuma));
	const float3 physicalIrrad = (skyAmbient * 0.58 + directLight * 0.82 + lightningLight * 1.28 + softLocal) * mediumTrans;
	const float3 glimmer = max(physicalIrrad * 0.68, backlightGlow * 0.48) * glimmerSpark;
	const float3 outRgb = ambientRefract * 0.64 + backlightGlow * 0.95 + physicalIrrad + glimmer;
	return float4(outRgb, alpha);
}
#endif
