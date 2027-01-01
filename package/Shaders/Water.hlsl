// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 northaxosky
cbuffer PerFrame : register(b12)
{
	row_major float4x4 WorldToView;
	row_major float4x4 ViewToClip;
	row_major float4x4 WorldToClip;
	row_major float4x4 ViewToWorld;
	row_major float4x4 ClipToWorld;
	row_major float4x4 ClipToView;
	row_major float4x4 FirstPersonClipToView;
	float4 HairSpecularScaleAndPower;
	float4 HairSpecularShift;
	float4 WorldWetnessAndRainTransition;
	row_major float4x4 PreviousWorldToClip;
	float4 PosAdjust;
	float4 PreviousPosAdjust;
	row_major float4x4 UnjitteredWorldToClip;
	float4 FogDistanceAndLowHeightRamps;
	float4 FogColor0;
	float4 FogColor1;
	float4 FogColor2;
	float4 FogColor3;
	float4 FogHeightRamps;
};

#if defined(WATER_EFFECTS) && !defined(VC) && !defined(LOD) && !defined(STENCIL) && !defined(STENCIL_DISPLACEMENT) && !defined(FOG)
#	define WATER_PARALLAX
#endif
#if defined(OG) && defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE) && !defined(LOD) && !defined(STENCIL) && !defined(STENCIL_DISPLACEMENT) && !defined(FOG) && !defined(SPECULAR)
#	define WATER_OG_LAGRANGIAN_POS
#endif

#if defined(BSWATER_VERTEX_SHADER) || defined(BSWATER_HULL_SHADER) || defined(BSWATER_DOMAIN_SHADER)

#	if defined(NORMAL_TEXCOORD) || defined(WADING)
#		define HAS_TEXCOORD
#	endif
#	if !defined(FOG) && !defined(STENCIL) && !defined(STENCIL_DISPLACEMENT)
#		define HAS_SURFACE
#	endif
#	if !defined(STENCIL) && !defined(STENCIL_DISPLACEMENT)
#		if defined(VERTEX_ALPHA_DEPTH) || defined(WADING)
#			define HAS_VERTEX_DEPTH
#		endif
#	endif
#	if defined(WATER_PARALLAX) && defined(SPECULAR) && defined(HAS_VERTEX_DEPTH)
// FO4: specular PS never reads TEXCOORD3; keeps the pair's registers aligned.
#		undef HAS_VERTEX_DEPTH
#	endif
#	if !defined(LOD) && !defined(SPECULAR)
#		define HAS_OBJECT_POSITION
#	endif

#	ifdef BSWATER_VERTEX_SHADER
struct VS_INPUT
{
	float4 Position: POSITION0;
#		ifdef HAS_TEXCOORD
	float2 TexCoord: TEXCOORD0;
#		endif
#		ifdef VC
	float4 Color: COLOR0;
#		endif
#		ifdef BSWATER_SUBPATCH_INSTANCING
	uint InstanceId: SV_InstanceID;
#		endif
};
#	endif

struct VS_OUTPUT
{
	float4 HPosition: SV_POSITION;
	float4 TexCoord0: TEXCOORD0;
#	if !defined(OG)
	// OG 1.10.163 has no world-position interpolant; every later output is one register lower.
	float4 WPosition: POSITION0;
#	endif
#	ifdef HAS_OBJECT_POSITION
	float4 TexCoord4: TEXCOORD4;
#	endif
#	ifdef HAS_SURFACE
	float4 TexCoord1: TEXCOORD1;
#		ifndef LOD
	float4 TexCoord2: TEXCOORD2;
#		endif
#	endif
#	ifdef HAS_VERTEX_DEPTH
	float3 TexCoord3: TEXCOORD3;
#	endif
#	ifdef HAS_SURFACE
	float3 TexCoord5: TEXCOORD5;
#	endif
#	ifdef WATER_PARALLAX
	// FO4: PS has no NormalsScale; forwarded as upstream's TEXCOORD8.
	float3 NormalsScale: TEXCOORD8;
#	endif
#	ifdef WATER_OG_LAGRANGIAN_POS
	// OG lacks WPosition; carry undisplaced Lagrangian world position from VS/DS to PS (P2-7).
	float3 BaseWorldPosition: TEXCOORD7;
#	endif
#	ifdef CLIP_VOLUME
	float ClipDistance: SV_ClipDistance0;
#	endif
};

#	ifdef BSWATER_SUBPATCH_INSTANCING
// Stage W3A: carries hardware SV_InstanceID from sub-patch VS to Hull Shader only;
// HS_Main outputs standard VS_OUTPUT so DS -> PS stays 100% register-aligned with stock Water.hlsl.
struct VS_HS_OUTPUT
{
	float4 HPosition: SV_POSITION;
	float4 TexCoord0: TEXCOORD0;
#		if !defined(OG)
	float4 WPosition: POSITION0;
#		endif
#		ifdef HAS_OBJECT_POSITION
	float4 TexCoord4: TEXCOORD4;
#		endif
#		ifdef HAS_SURFACE
	float4 TexCoord1: TEXCOORD1;
#			ifndef LOD
	float4 TexCoord2: TEXCOORD2;
#			endif
#		endif
#		ifdef HAS_VERTEX_DEPTH
	float3 TexCoord3: TEXCOORD3;
#		endif
#		ifdef HAS_SURFACE
	float3 TexCoord5: TEXCOORD5;
#		endif
#		ifdef WATER_PARALLAX
	float3 NormalsScale: TEXCOORD8;
#		endif
#		ifdef WATER_OG_LAGRANGIAN_POS
	float3 BaseWorldPosition: TEXCOORD7;
#		endif
#		ifdef CLIP_VOLUME
	float ClipDistance: SV_ClipDistance0;
#		endif
	nointerpolation uint SubPatchId: TEXCOORD9;
};
#	endif

#	if defined(BSWATER_HULL_SHADER) || defined(BSWATER_DOMAIN_SHADER)
#		include "FO4/WaterEffects/WaterTessellation.hlsli"
#	endif

#	ifdef BSWATER_VERTEX_SHADER

#		ifdef CLIP_VOLUME
cbuffer PerTechnique : register(b0)
{
	float4 ClipVolume_row0;  // Clip-volume center.
	float4 ClipVolume_row1;  // Clip-volume radius.
};
#		endif

cbuffer PerMaterial : register(b1)
{
	float4 NormalsScroll0_row0;  // Scroll offsets for normal layers 0 and 1.
#		if defined(LOD)
	float4 NormalsScroll0_row1;
#		elif defined(STENCIL) || defined(FOG) || defined(STENCIL_DISPLACEMENT)
	float4 NormalsScroll2;
#		else
	float4 NormalsScroll1;
#		endif
	float3 NormalsScale;
};

cbuffer PerGeometry : register(b2)
{
	row_major float3x4 World;
	row_major float4x4 WorldViewProj;
#		if defined(STENCIL) || defined(FOG) || defined(STENCIL_DISPLACEMENT)
	float WorldViewProj_row4;
#		else
	float ObjectUV;
#		endif
};

#		ifdef BSWATER_SUBPATCH_INSTANCING
VS_HS_OUTPUT main(VS_INPUT input)
{
	VS_HS_OUTPUT vsout;
#		else
VS_OUTPUT main(VS_INPUT input)
{
	VS_OUTPUT vsout;
#		endif

	float4 inputPosition = float4(input.Position.xyz, 1.0);
	float4 hposition = mul(WorldViewProj, inputPosition);
	vsout.HPosition = hposition;

	float3 worldPosition = mul(World, inputPosition);
	vsout.TexCoord0 = float4(worldPosition, length(worldPosition));
#		if !defined(OG)
#			ifdef BSWATER_SUBPATCH_INSTANCING
	vsout.WPosition = float4(worldPosition, 1.0);
#			else
	vsout.WPosition.xyz = worldPosition;
#			endif
#		endif
#		ifdef HAS_OBJECT_POSITION
	vsout.TexCoord4 = inputPosition;
#		endif

#		ifdef HAS_SURFACE
#			ifdef NORMAL_TEXCOORD
	float3 vertexScale = NormalsScale * 0.001;
	float4 vertexUv01 = input.TexCoord.xyxy / vertexScale.xxyy;
	float2 vertexUv2 = input.TexCoord / vertexScale.z;
#			else
	float4 vertexUv01 = 0;
	float2 vertexUv2 = 0;
#			endif
	float2 worldUv = worldPosition.xy + PosAdjust.xy;
	float4 worldUv01 = worldUv.xyxy / NormalsScale.xxyy;
	float2 worldUv2 = worldUv / NormalsScale.z;
	float2 normalUv0 = ObjectUV ? vertexUv01.xy : worldUv01.xy;
	float4 normalUv12 = ObjectUV ? float4(vertexUv01.zw, vertexUv2) : float4(worldUv01.zw, worldUv2);
	vsout.TexCoord1.xy = normalUv0 + NormalsScroll0_row0.xy;
	vsout.TexCoord1.zw = normalUv12.xy + NormalsScroll0_row0.zw;
#			ifndef LOD
	vsout.TexCoord2.xy = normalUv12.zw + NormalsScroll1.xy;
	vsout.TexCoord2.z = hposition.w;
	vsout.TexCoord2.w = 0;
#			endif
#		endif

#		ifdef HAS_VERTEX_DEPTH
#			ifdef WADING
	vsout.TexCoord3.xy = input.TexCoord;
#			else
	vsout.TexCoord3.xy = 0;
#			endif
#			ifdef VERTEX_ALPHA_DEPTH
	vsout.TexCoord3.z = input.Color.w;
#			else
	vsout.TexCoord3.z = 0;
#			endif
#		endif

#		ifdef HAS_SURFACE
	vsout.TexCoord5 = mul(float3x4(WorldToView[0], WorldToView[1], WorldToView[2]), float4(worldPosition, 1.0));
#		endif
#		ifdef WATER_PARALLAX
	vsout.NormalsScale = NormalsScale;
#		endif
#		ifdef WATER_OG_LAGRANGIAN_POS
	vsout.BaseWorldPosition = worldPosition;
#		endif

#		ifdef CLIP_VOLUME
	vsout.ClipDistance = length((worldPosition - ClipVolume_row0.xyz) / ClipVolume_row1.xyz) - 1.0;
#		endif
#		ifdef BSWATER_SUBPATCH_INSTANCING
	vsout.SubPatchId = input.InstanceId;
#		endif

	return vsout;
}
#	endif
#endif

#ifdef BSWATER_PIXEL_SHADER
#	include "FO4/FO4ShaderData.hlsli"
#	include "FO4/ShaderFixes.hlsli"
#	include "FO4/FogConsumer.hlsli"
#	include "FO4/WorldShadowConsumer.hlsli"
#	ifdef PHYSICAL_SHADOWS
#		include "FO4/SunCascadeShadow.hlsli"
#	endif
#	if defined(PHYSICAL_SHADOWS) || defined(FO4_WORLD_SHADOW)
// FO4: direct 2-cascade PCF sun shadow on water, falling back to WorldShadow when PhysicalShadows is off.
float FO4WaterSunShadow(float3 worldPosition, float2 screenPosition)
{
#		ifdef PHYSICAL_SHADOWS
	[branch] if ((FO4SharedData::EnabledPhysicalShadows & 1u) != 0u) return FO4SunCascadeShadow::GetWaterSurfaceShadow(worldPosition, screenPosition);
#		endif
#		ifdef FO4_WORLD_SHADOW
	return WorldShadow::GetMultFromWorldPosition(worldPosition);
#		else
	return 1.0;
#		endif
}
#		define FO4_WATER_SUN_SHADOW(worldPosition, screenPosition) FO4WaterSunShadow(worldPosition, screenPosition)
#	endif
#	ifdef LIGHT_LIMIT_FIX
#		include "FO4/LightLimitFixForward.hlsli"
#	endif

#	ifdef DYNAMIC_CUBEMAPS
// FO4 water compiles without upstream's WATER permutation define.
#		ifndef WATER
#			define WATER
#		endif
#		ifdef SKYLIGHTING
// FO4: Dynamic Cubemaps includes Skylighting; set its registers first.
#			define SKYLIGHTING_PROBE_REGISTER t50
#			define SKYLIGHTING_COVERAGE_REGISTER t51
#			define SKYLIGHTING_ZENITH_REGISTER t52
#		endif
#		include "FO4/DynamicCubemaps/DynamicCubemaps.hlsli"
SamplerState sampler3 : register(s3);
// FO4: the host-rendered engine reflection cube, upstream's CubeMapTex.
TextureCube<float3> CubeMapTex : register(t32);
#	endif
#	if defined(SKYLIGHTING) && defined(DYNAMIC_CUBEMAPS)
#		include "Skylighting/Skylighting.hlsli"
#	endif
#	ifdef SCREEN_SPACE_REFLECTIONS
#		include "FO4/ScreenSpaceReflectionsConsumer.hlsli"
#	endif
#	if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
#		include "FO4/LinearSampler.hlsli"
#		include "FO4/WaterEffects/PhysicalWater.hlsli"
#		include "FO4/WaterEffects/WaterWaves.hlsli"
#		include "FO4/WaterEffects/WaterFoam.hlsli"
#		include "FO4/WaterEffects/WaterShoreline.hlsli"
#		include "FO4/WaterEffects/WaterRipples.hlsli"
#		if defined(FO4_ATMOSPHERE_FOG)
// Bound by Atmosphere for kBsWater (kAtmosphereCloudSlot t99); holds premultiplied 3D volumetric clouds & lightning
// with zero LOD buildings/trees/terrain cutouts.
TextureCube<float4> AtmosphereCloudCube : register(t99);

// Pure physical sky + overcast deck + analytic sky fog + mip-filtered & tangent-smoothed volumetric cloud cube
// along world reflectionDirection (single physical model shared with Atmosphere::Dome in Sky.hlsli).
// Roughness-driven mip selection + 5-tap isotropic tangent-plane Gaussian filtering eliminates both EnvReflections
// Mip 4.5 (16x16/8x8) soft blocks on distant ocean and bilinear texel grid seams at grazing horizon angles.
float3 evaluatePureAtmosphereSky(float3 reflectionDirection, float envRoughness, out float authoredShare)
{
	float3 skyDir = normalize(float3(reflectionDirection.xy, max(reflectionDirection.z, 0.01)));
	const Atmosphere::Frame atmoF = Atmosphere::CurrentFrame();
	authoredShare = atmoF.authoredShare;
	float3 atmoClear = Atmosphere::ClearSkyRadiance(skyDir);
	float3 atmoPhysical = atmoF.deckShare > 0.0 ? Atmosphere::DeckSky(AtmosphereTransmittance, LinearSampler, Atmosphere::Current(), atmoF, skyDir, atmoClear, Atmosphere::LoadDeckUnder(AtmosphereAmbient)) : atmoClear;
	float atmoFogT;
	float3 atmoFogInscatter;
	Atmosphere::SkyFogTo(skyDir, 0.0, false, 1e9, atmoFogT, atmoFogInscatter);
	float3 pureSky = atmoPhysical * atmoFogT + atmoFogInscatter;

	uint ccW = 0u, ccH = 0u, ccLevels = 1u;
	AtmosphereCloudCube.GetDimensions(0u, ccW, ccH, ccLevels);
	const float maxCloudMip = min(max(float(ccLevels) - 4.0, 0.0), 3.0);
	const float r = saturate(envRoughness);
	const float cloudMip = clamp(r * 4.8, 0.0, maxCloudMip);

	// 5-tap isotropic tangent-plane filter across bilinear cubemap texel boundaries (zero square artifacts at grazing angles).
	const float3 upRef = abs(skyDir.z) < 0.99 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
	const float3 tX = normalize(cross(upRef, skyDir));
	const float3 tY = cross(skyDir, tX);
	const float baseTexelRad = (ccW > 0u) ? (1.5707963 / float(ccW)) : 0.00614;
	const float grazingBoost = lerp(1.0, 1.65, saturate(1.0 - skyDir.z * 3.0));
	const float spread = max(baseTexelRad * exp2(cloudMip) * 0.85 * grazingBoost, r * 0.055);
	const float3 dA = normalize(skyDir + (tX * 0.7071068 + tY * 0.7071068) * spread);
	const float3 dB = normalize(skyDir + (-tX * 0.7071068 + tY * 0.7071068) * spread);
	const float3 dC = normalize(skyDir + (tX * 0.7071068 - tY * 0.7071068) * spread);
	const float3 dD = normalize(skyDir + (-tX * 0.7071068 - tY * 0.7071068) * spread);

	const float4 atmoCloud =
		AtmosphereCloudCube.SampleLevel(LinearSampler, skyDir, cloudMip) * 0.36 +
		AtmosphereCloudCube.SampleLevel(LinearSampler, dA, cloudMip) * 0.16 +
		AtmosphereCloudCube.SampleLevel(LinearSampler, dB, cloudMip) * 0.16 +
		AtmosphereCloudCube.SampleLevel(LinearSampler, dC, cloudMip) * 0.16 +
		AtmosphereCloudCube.SampleLevel(LinearSampler, dD, cloudMip) * 0.16;
	return pureSky * (1.0 - atmoCloud.a) + atmoCloud.rgb;
}
#		endif
#	endif

// FO4: live water-only bias tames ripple normal aliasing under TAA.
#	if defined(WATER_EFFECTS)
#		define SAMPLE_WATER_NORMAL(tex, samp, uv) tex.SampleBias(samp, uv, SharedData::MipBias + FO4SharedData::WaterNormalMipBias)
#	elif defined(FO4CS_SUBSTRATE)
#		define SAMPLE_WATER_NORMAL(tex, samp, uv) tex.SampleBias(samp, uv, SharedData::MipBias)
#	else
#		define SAMPLE_WATER_NORMAL(tex, samp, uv) tex.Sample(samp, uv)
#	endif

cbuffer PerGeometry : register(b0)
{
	float4 perGeometry[8];
};

// OG 1.10.163 predates the b0[1] DynamicResolutionParam clamp, so every later register is one lower.
#	if defined(OG)
#		define WATER_PER_GEOMETRY(index) perGeometry[(index) - 1]
#	else
#		define WATER_PER_GEOMETRY(index) perGeometry[index]
#	endif

cbuffer PerMaterial : register(b1)
{
	float4 perMaterial[14];
};

#	ifdef SPECULAR
cbuffer PerTechnique : register(b2)
{
	float4 perTechnique[NUM_SPECULAR_LIGHTS + 15];
};
#	else
cbuffer PerTechnique : register(b2)
{
	float4 perTechnique[5];
};
#	endif

SamplerState sampler1 : register(s1);
SamplerState sampler2 : register(s2);
SamplerState sampler4 : register(s4);
SamplerState sampler5 : register(s5);
SamplerState sampler6 : register(s6);
SamplerState sampler7 : register(s7);
SamplerState sampler9 : register(s9);
SamplerState sampler10 : register(s10);

Texture2D<float4> texture1 : register(t1);
Texture2D<float4> texture2 : register(t2);
Texture2D<float4> texture4 : register(t4);
Texture2D<float4> texture5 : register(t5);
Texture2D<float4> texture6 : register(t6);
Texture2D<float4> texture7 : register(t7);
Texture2D<float4> texture9 : register(t9);
Texture2D<float4> texture10 : register(t10);
Texture2D<float4> texture11 : register(t11);

#	if defined(STENCIL) || defined(STENCIL_DISPLACEMENT) || defined(FOG)
#		define BSWATER_FLAT_INPUT
#	endif

#	if defined(SSLR) && !defined(REFLECTIONS)
#		define BSWATER_SSLR_RAY
#	endif

#	if !defined(BSWATER_FLAT_INPUT) && !defined(LOD) && !defined(SPECULAR)
#		define BSWATER_SURFACE
#	endif

struct PS_INPUT
{
	float4 screenPosition: SV_POSITION;
	float4 eyeVector: TEXCOORD0;
#	if !defined(OG)
	// OG 1.10.163 has no world-position interpolant; every later input is one register lower.
	float4 worldPosition: POSITION0;
#	endif
#	if !defined(SPECULAR) && !defined(LOD)
	float4 texcoord4: TEXCOORD4;
#	endif
#	ifndef BSWATER_FLAT_INPUT
	float4 normalUv01: TEXCOORD1;
#		ifndef LOD
	float4 normalUv2: TEXCOORD2;
#			if defined(WADING) || defined(VERTEX_ALPHA_DEPTH)
#				ifndef SPECULAR
	float3 displacement: TEXCOORD3;
#				endif
#			endif
#		endif
	float3 eyeToPosition: TEXCOORD5;
#		ifdef WATER_PARALLAX
	float3 normalsScale: TEXCOORD8;
#		endif
#		ifdef WATER_OG_LAGRANGIAN_POS
	float3 baseWorldPosition: TEXCOORD7;
#		endif
#	endif
};

#	ifdef WATER_PARALLAX
#		include "FO4/WaterParallaxConsumer.hlsli"
#	endif

float3 sceneDepthPosition(float2 screenUv)
{
	float rawDepth = texture7.Sample(sampler7, screenUv).x;
	float4 row0;
	float4 row1;
	float4 row2;
	float4 row3;
	float clipDepth;
	if (0.01 >= rawDepth) {
		clipDepth = rawDepth * 100.0;
		row0 = FirstPersonClipToView[0];
		row1 = FirstPersonClipToView[1];
		row2 = FirstPersonClipToView[2];
		row3 = FirstPersonClipToView[3];
	} else {
		clipDepth = rawDepth * 1.01 - 0.01;
		row0 = ClipToView[0];
		row1 = ClipToView[1];
		row2 = ClipToView[2];
		row3 = ClipToView[3];
	}

	float2 clipUv = float2(screenUv.x * perGeometry[0].z, 1.0 - screenUv.y * perGeometry[0].w);
	float4 clipPosition = float4(clipUv * 2.0 - 1.0, clipDepth, 1.0);
	float4 projected;
	projected.x = dot(row0, clipPosition);
	projected.y = dot(row1, clipPosition);
	projected.z = dot(row2, clipPosition);
	projected.w = dot(row3, clipPosition);
	return projected.xyz / projected.w;
}

#	if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE) && defined(BSWATER_SURFACE) && defined(DEPTH) && !defined(VERTEX_ALPHA_DEPTH) && !defined(UNDERWATER) && !defined(BSWATER_SSLR_RAY)
float3 sceneDepthPositionLod0(float2 screenUv)
{
	float rawDepth = texture7.SampleLevel(sampler7, screenUv, 0.0).x;
	float4 row0;
	float4 row1;
	float4 row2;
	float4 row3;
	float clipDepth;
	if (0.01 >= rawDepth) {
		clipDepth = rawDepth * 100.0;
		row0 = FirstPersonClipToView[0];
		row1 = FirstPersonClipToView[1];
		row2 = FirstPersonClipToView[2];
		row3 = FirstPersonClipToView[3];
	} else {
		clipDepth = rawDepth * 1.01 - 0.01;
		row0 = ClipToView[0];
		row1 = ClipToView[1];
		row2 = ClipToView[2];
		row3 = ClipToView[3];
	}

	float2 clipUv = float2(screenUv.x * perGeometry[0].z, 1.0 - screenUv.y * perGeometry[0].w);
	float4 clipPosition = float4(clipUv * 2.0 - 1.0, clipDepth, 1.0);
	float4 projected;
	projected.x = dot(row0, clipPosition);
	projected.y = dot(row1, clipPosition);
	projected.z = dot(row2, clipPosition);
	projected.w = dot(row3, clipPosition);
	return projected.xyz / projected.w;
}

// UE 5.7 SingleLayerWater + DistortionCommon (REFRACTION_USE_PIXEL_NORMAL_OFFSET) 2x2 depth- and stencil-gated refraction:
// subtracts the undisplaced water plane normal so calm water has zero UV shift (eliminating shifted shoreline and
// foreground-silhouette bands), scales by projection matrix ViewToClip[0][0]/[1][1] for FOV/zoom invariance,
// Physical Snell's-law seabed refraction (UE 5.7 SingleLayerWaterShading.ush:114-138):
// smoothly fades to zero across shallow waterlines (0.06..0.36 m, eliminating double-exposure pipe/rock ghosting),
// continuously blends distortion weight across foreground-occluder boundaries (zero hard cutout mask halo),
// and fades smoothly by real Beer-Lambert seabed transmittance (no hard distance seam).
float3 physicalRefractedScene(
	float2 screenUv,
	float3 normal,
	float waterDist,
	float waterRawDepth,
	float unrefractedSceneDist,
	float unrefractedVertDepthM,
	float maxDepthUnits,
	float3 extinctionCoeff,
	out float outViewDist)
{
	float unrefractedPath = max(unrefractedSceneDist - waterDist, 0.0);
	// Exact UE 5.7 SingleLayerWaterShading.ush:114 shallow thickness attenuation (~30 cm):
	// guarantees zero offset inside the 0..0.16 m shoreWaterAlpha blend zone -> zero double-image ghosting on submerged pipes/rocks.
	float shallowRefractFade = smoothstep(0.06, 0.36, unrefractedVertDepthM);
	float minExt = min(extinctionCoeff.r, min(extinctionCoeff.g, extinctionCoeff.b));
	float maxSeabedTrans = exp(-minExt * (unrefractedPath * PhysicalWater::kUnitsToMeters));
	// Smoothly fade refraction offset to zero as true seabed transmittance drops from 4% -> 0.5% (no hard jump).
	float transFade = smoothstep(0.005, 0.04, maxSeabedTrans);
	if (shallowRefractFade <= 0.005 || transFade <= 1e-4) {
		outViewDist = unrefractedPath;
		return texture1.SampleLevel(sampler1, screenUv, 0.0).rgb;
	}

	float3 planeNormal = (dot(perTechnique[4].xyz, perTechnique[4].xyz) > 1e-4) ? normalize(perTechnique[4].xyz) : float3(0.0, 0.0, 1.0);
	float2 viewNormalXY = float2(dot(WorldToView[0].xyz, normal), dot(WorldToView[1].xyz, normal));
	float2 viewPlaneNormalXY = float2(dot(WorldToView[0].xyz, planeNormal), dot(WorldToView[1].xyz, planeNormal));
	float2 deltaViewNormal = viewNormalXY - viewPlaneNormalXY;
	if (dot(deltaViewNormal, deltaViewNormal) <= 1e-6) {
		outViewDist = unrefractedPath;
		return texture1.SampleLevel(sampler1, screenUv, 0.0).rgb;
	}

	float2 texSize;
	texture11.GetDimensions(texSize.x, texSize.y);
	texSize = max(texSize, float2(1.0, 1.0));
	float2 invTexSize = rcp(texSize);
#		if defined(OG)
	float2 maxUv = 1.0 - 0.5 * invTexSize;
#		else
	float2 maxUv = perGeometry[1].xy;
#		endif

	// Smoothly fade refraction offset near viewport edges so clamped UVs never stretch border pixels.
	float2 borderDist = min(screenUv, maxUv - screenUv);
	float edgeFade = saturate(min(borderDist.x, borderDist.y) * 20.0);
	// Snell's law (1 - 1/1.333 = 0.25) projected via 0.5 * |P00, P11| for exact FOV / zoom & aspect invariance,
	// scaled by maxUv for dynamic resolution / DLSS invariance and shallowRefractFade for clean waterlines.
	float pathOverDist = min(unrefractedPath / max(waterDist, 70.0), 0.22);
	float2 projScale = 0.5 * abs(float2(ViewToClip[0].x, ViewToClip[1].y));
	float2 viewportOffset = float2(-deltaViewNormal.x, deltaViewNormal.y) * projScale * (0.25 * pathOverDist * shallowRefractFade * edgeFade * transFade);
	float offsetLen = length(viewportOffset);
	if (offsetLen > 0.014)
		viewportOffset *= (0.014 / offsetLen);
	float2 refractOffset = viewportOffset * maxUv;
	float2 rawRefractUv = screenUv + refractOffset;
	bool inBounds = all(rawRefractUv >= 0.5 * invTexSize) && all(rawRefractUv <= maxUv);
	float2 refractUv = clamp(rawRefractUv, 0.5 * invTexSize, maxUv);

	float2 fTexel = refractUv * texSize - 0.5;
	int2 basePx = int2(floor(fTexel));
	float2 fracPx = saturate(fTexel - float2(basePx));
	int2 maxPx = max(int2(maxUv * texSize) - 1, int2(0, 0));

	// UE 5.7 SingleLayerWaterShading.ush:122-144 continuous bilinear refraction-mask weighting +
	// progressive step-back so emergent pipes/rocks/pillars never get a binary stepped halo mask.
	float validWeight = 0.0;
	bool allUnderwater = inBounds && (waterRawDepth > 0.01);
	[unroll] for (int dy = 0; dy <= 1; ++dy)
	{
		[unroll] for (int dx = 0; dx <= 1; ++dx)
		{
			int2 tapPx = clamp(basePx + int2(dx, dy), int2(0, 0), maxPx);
			float tapRawDepth = texture7.Load(int3(tapPx, 0)).x;
			float stencil = texture11.Load(int3(tapPx, 0)).w * 255.0;
			bool valid = (tapRawDepth > waterRawDepth) && (abs(stencil - 2.0) < 0.25 || abs(stencil - 3.0) < 0.25);
			float bw = ((dx == 1) ? fracPx.x : (1.0 - fracPx.x)) * ((dy == 1) ? fracPx.y : (1.0 - fracPx.y));
			validWeight += valid ? bw : 0.0;
			allUnderwater = allUnderwater && valid;
		}
	}

	if (allUnderwater) {
		float refractedDist = length(sceneDepthPositionLod0(refractUv));
		outViewDist = max(refractedDist - waterDist, 0.0);
		return texture1.SampleLevel(sampler1, refractUv, 0.0).rgb;
	}

	// Progressive half-step retreat when full refraction hits an above-water silhouette (eliminates hard binary boundary jump).
	if (inBounds && waterRawDepth > 0.01) {
		float2 halfUv = clamp(screenUv + refractOffset * (0.45 * saturate(validWeight + 0.35)), 0.5 * invTexSize, maxUv);
		int2 hPx = clamp(int2(floor(halfUv * texSize)), int2(0, 0), maxPx);
		float hRawDepth = texture7.Load(int3(hPx, 0)).x;
		float hStencil = texture11.Load(int3(hPx, 0)).w * 255.0;
		if ((hRawDepth > waterRawDepth) && (abs(hStencil - 2.0) < 0.25 || abs(hStencil - 3.0) < 0.25)) {
			float halfDist = length(sceneDepthPositionLod0(halfUv));
			outViewDist = max(halfDist - waterDist, 0.0);
			float3 halfCol = texture1.SampleLevel(sampler1, halfUv, 0.0).rgb;
			float3 directCol = texture1.SampleLevel(sampler1, screenUv, 0.0).rgb;
			return lerp(directCol, halfCol, saturate(validWeight * 0.85 + 0.15));
		}
	}

	outViewDist = unrefractedPath;
	return texture1.SampleLevel(sampler1, screenUv, 0.0).rgb;
}

// W2.2: Real-time world-space water-depth gradient (grad D) from 4-tap screen depth stencil.
// Emergent piers, rocks, boats, and banks read negative signed depth (-0.40 m clamp), creating a smooth
// outward gradient normal for potential-flow obstacle deflection without editing any .nif mesh.
void computeDepthGradientObstacle(
	float2 screenUv,
	float waterDist,
	float planeCos,
	float localVertDepthM,
	float2 ddxRelUnits,
	float2 ddyRelUnits,
	out float2 outGradWorld,
	out float outObsProx)
{
	outGradWorld = 0.0;
	outObsProx = 0.0;

	float2 texSize;
	texture11.GetDimensions(texSize.x, texSize.y);
	texSize = max(texSize, float2(1.0, 1.0));
	float2 invTexSize = rcp(texSize);
#		if defined(OG)
	float2 maxUv = 1.0 - 0.5 * invTexSize;
#		else
	float2 maxUv = perGeometry[1].xy;
#		endif

	// Choose ~0.45 m physical probe radius in screen pixels (clamped to 2..10 px).
	float worldPerPxM = max(max(length(ddxRelUnits), length(ddyRelUnits)) * WaterWaves::kUnitsToMeters, 0.01);
	float stepPx = clamp(0.45 / worldPerPxM, 2.0, 10.0);
	float2 du = float2(stepPx * invTexSize.x, 0.0);
	float2 dv = float2(0.0, stepPx * invTexSize.y);

	float2 uvL = clamp(screenUv - du, 0.5 * invTexSize, maxUv);
	float2 uvR = clamp(screenUv + du, 0.5 * invTexSize, maxUv);
	float2 uvU = clamp(screenUv - dv, 0.5 * invTexSize, maxUv);
	float2 uvD = clamp(screenUv + dv, 0.5 * invTexSize, maxUv);

	float rawL = (length(sceneDepthPositionLod0(uvL)) - waterDist) * planeCos * WaterWaves::kUnitsToMeters;
	float rawR = (length(sceneDepthPositionLod0(uvR)) - waterDist) * planeCos * WaterWaves::kUnitsToMeters;
	float rawU = (length(sceneDepthPositionLod0(uvU)) - waterDist) * planeCos * WaterWaves::kUnitsToMeters;
	float rawD = (length(sceneDepthPositionLod0(uvD)) - waterDist) * planeCos * WaterWaves::kUnitsToMeters;

	// Strictly reject ALL foreground above-water occluders (rawDepth < waterDist -> raw < -0.015 m:
	// dry hands, arms, Pip-Boy, bridge railings, overhanging foliage). A single-layer Z-buffer cannot
	// distinguish hovering air geometry from emergent rocks; only submerged bathymetry (raw >= -0.015 m)
	// can physically drive waterline contact collars and flow deflection.
	float fallbackD = clamp(localVertDepthM, 0.0, 4.0);
	float dL = (rawL < -0.015) ? fallbackD : clamp(rawL, 0.0, 4.0);
	float dR = (rawR < -0.015) ? fallbackD : clamp(rawR, 0.0, 4.0);
	float dU = (rawU < -0.015) ? fallbackD : clamp(rawU, 0.0, 4.0);
	float dD = (rawD < -0.015) ? fallbackD : clamp(rawD, 0.0, 4.0);

	float minD = min(min(dL, dR), min(dU, dD));
	outObsProx = 1.0 - smoothstep(0.05, 1.45, minD);
	if (outObsProx <= 1e-3)
		return;

	// Transform screen-space gradient dD/ds to world horizontal gradient grad_xy(D) via inverse-transpose Jacobian.
	float2 dD_ds = float2(dR - dL, dD - dU) / (2.0 * stepPx);
	float2 dxM = ddxRelUnits * WaterWaves::kUnitsToMeters;
	float2 dyM = ddyRelUnits * WaterWaves::kUnitsToMeters;
	float det = dxM.x * dyM.y - dxM.y * dyM.x;
	if (abs(det) > 1e-6) {
		outGradWorld = float2(
						   dyM.y * dD_ds.x - dxM.y * dD_ds.y,
						   -dyM.x * dD_ds.x + dxM.x * dD_ds.y) /
		               det;
		// Clamp extreme vertical cliff spikes to keep streamline deflection smooth.
		float gLen = length(outGradWorld);
		if (gLen > 4.0)
			outGradWorld *= (4.0 / gLen);
	}
}
#	endif

float3 unpackNormal(float2 texel)
{
	float2 tangent = texel * 2.0 - 1.0;
	return float3(tangent, sqrt(1.0 - min(dot(tangent, tangent), 1.0)));
}

// FO4: share the optical distance blend across all water consumers.
float WaterDistanceBlendFactor(float distanceFactor)
{
	float distanceBlendFactor = distanceFactor;
#	if defined(UNIFIED_WATER)
	if (FO4SharedData::EnabledUnifiedWater != 0)
		distanceBlendFactor = 1.0f;
#	endif
	return distanceBlendFactor;
}

float3 blendedNormal(float2 uv0, float2 uv1, float2 uv2, float fade)
{
	float3 detail0 = unpackNormal(SAMPLE_WATER_NORMAL(texture4, sampler4, uv0).xy);
	float3 normal = lerp(float3(0.0, 0.0, 1.0), detail0, perMaterial[9].x);
	float3 detail1 = unpackNormal(SAMPLE_WATER_NORMAL(texture5, sampler5, uv1).xy);
	float3 detail2 = unpackNormal(SAMPLE_WATER_NORMAL(texture6, sampler6, uv2).xy);
	detail1 = detail1 * perMaterial[9].y;
	detail2 = detail2 * perMaterial[9].z;
	normal = detail1 * fade + normal;
	normal = detail2 * fade + normal;
	return normal;
}

#	if !defined(LOD) && !defined(BSWATER_FLAT_INPUT)
// FO4: SSLR ray passes rebuild the normal and need the same offset.
float3 surfaceNormal(PS_INPUT input, float fade)
{
	fade = WaterDistanceBlendFactor(fade);
	float2 uv0 = input.normalUv01.xy;
	float2 uv1 = input.normalUv01.zw;
	float2 uv2 = input.normalUv2.xy;
#		ifdef WATER_PARALLAX
	[branch] if (FO4SharedData::EnabledWaterEffects != 0)
	{
		float3 normalScalesRcp = rcp(input.normalsScale);
		float2 parallaxOffset = WaterEffects::GetParallaxOffset(input, perMaterial[9].xyz, normalScalesRcp);
		uv0 += parallaxOffset * normalScalesRcp.x;
		uv1 += parallaxOffset * normalScalesRcp.y;
		uv2 += parallaxOffset * normalScalesRcp.z;
	}
#		endif
	return blendedNormal(uv0, uv1, uv2, fade);
}
#	endif

float normalStrength(float shoreFade)
{
#	ifdef UNDERWATER
	return perMaterial[11].y;
#	else
	return (1.0 - smoothstep(perMaterial[11].w, perMaterial[11].z, shoreFade)) * perMaterial[11].y;
#	endif
}

#	ifdef BSWATER_SURFACE

float3 refractedScene(float2 screenPosition, float3 normal, out float3 unclipped)
{
	float2 size;
	texture11.GetDimensions(size.x, size.y);
	float2 offset = (normal.z * 0.0625) * normal.xy;
	int2 texel;
	texel.x = (screenPosition.x * perGeometry[0].x - offset.x) * size.x;
	texel.y = (screenPosition.y * perGeometry[0].y + offset.y) * size.y;
	float3 direct = texture1.Sample(sampler1, screenPosition * perGeometry[0].xy).xyz;
	float3 refracted = texture1.Load(int3(texel, 0)).xyz;
	float stencil = texture11.Load(int3(texel, 0)).w * 255.0;
	float3 accepted = (abs(stencil - 2.0) < 0.25 || abs(stencil - 3.0) < 0.25) ? refracted : direct;
#		ifdef SHADER_FIXES
	// Stock shore blend skips the mask and pulls in first-person pixels.
	unclipped = accepted;
#		else
	unclipped = refracted;
#		endif
	return accepted;
}

#	endif

float skylightingSpecularVisibility(float3 positionMS, float3 normal, float3 eyeDirection, float roughness = 0.0)
{
#	if defined(SKYLIGHTING) && defined(DYNAMIC_CUBEMAPS)
	[branch] if (FO4SharedData::EnabledSkylighting == 0) return 1.0;
	// FO4: callers pass eyeVector.xyz, the camera-relative position OG lacks.
	// FO4: bias up; probes at the water plane read as occluded.
	float3 probePos = positionMS;
#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
	// W2.4: SkylightingZenithDepth captures the undisplaced mean water plane as a flat surface.
	// Clamp displaced wave troughs back to the cell's mean water plane when querying macro sky
	// visibility so open-ocean troughs never trip receiverCovered while bridges/overpasses still occlude.
	if (WaterFlags::HasFlag(WaterFlags::kFlagOceanDisplacement)) {
		float meanWaterZ = SharedData::GetWaterData(positionMS).w;
		if (meanWaterZ > -1e6) {
			probePos.z = max(probePos.z, meanWaterZ);
		}
	}
	if (PhysicalWater::IsEnabled()) {
		// SH2 Skylighting probes (~0.56 m cells) encode low-frequency macro sky occlusion, not capillary ripples.
		// Scoped strictly to PhysicalWater (leaving stock CS water untouched): damp wave slope (0.35, estimate)
		// and floor lobe roughness to SH2 bandwidth (0.25, estimate) to eliminate ripple-driven probe oscillation.
		float3 macroNormal = normalize(lerp(float3(0.0, 0.0, 1.0), normal, 0.35));
		float macroRoughness = max(roughness, 0.25);
		sh2 skylightingSH = Skylighting::Sample(probePos, float3(0.0, 0.0, 1.0));
		sh2 specularLobe = SphericalHarmonics::FauxSpecularLobe(macroNormal, -eyeDirection, macroRoughness);
		return Skylighting::EvaluateSpecular(skylightingSH, specularLobe, Skylighting::GetFadeOutFactor(probePos));
	}
#		endif
	sh2 skylightingSH = Skylighting::Sample(probePos, float3(0.0, 0.0, 1.0));
	sh2 specularLobe = SphericalHarmonics::FauxSpecularLobe(normal, -eyeDirection, roughness);
	return Skylighting::EvaluateSpecular(skylightingSH, specularLobe, Skylighting::GetFadeOutFactor(probePos));
#	else
	return 1.0;
#	endif
}

float3 surfaceColor(
	float slope,
	float2 screenUv,
	float3 eyeDirection,
	float3 normal,
	float3 reflectionDirection,
	float cameraDistance,
	float distanceFactor,
	float skylightingSpecular
#	if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
	,
	float envRoughness = 0.0
#	endif
)
{
	float3 color = lerp(perMaterial[3].xyz, perMaterial[4].xyz, saturate(slope + 0.75));
	color = lerp(color, perMaterial[5].xyz, saturate(slope * 1.9 + 0.35));
#	if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE) && defined(FO4_ATMOSPHERE_FOG)
	bool hasPureAtmosphereSky = false;
	float pureSkyAuthoredShare = 1.0;
	float3 pureAtmosphereSky = 0.0;
	if (PhysicalWater::IsEnabled() && !SharedData::InInterior && !SharedData::HideSky && Atmosphere::Active()) {
		pureAtmosphereSky = evaluatePureAtmosphereSky(reflectionDirection, envRoughness, pureSkyAuthoredShare);
		hasPureAtmosphereSky = (pureSkyAuthoredShare < 0.99);
		color = lerp(pureAtmosphereSky, color, pureSkyAuthoredShare);
	}
#	endif
#	if defined(REFLECTIONS) || defined(DYNAMIC_CUBEMAPS)
#		ifdef DYNAMIC_CUBEMAPS
	[branch] if (DynamicCubemaps::IsUsable())
	{
#			if defined(REFLECTIONS)
		// FO4: without a fresh engine cube the sky gradient stays the far reflection.
		// Phase P5-A (V-3): Skip unused CubeMapTex fetch when PhysicalWater or HideSky/InInterior zeroes reflectionAmount.
		bool hasCleanEngineCube = false;
#				if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
		[branch] if (!PhysicalWater::IsEnabled() && !SharedData::HideSky && !SharedData::InInterior)
#				else
		[branch] if (!SharedData::HideSky && !SharedData::InInterior)
#				endif
		{
			uint engineWidth, engineHeight;
			CubeMapTex.GetDimensions(engineWidth, engineHeight);
			hasCleanEngineCube = (engineWidth != 0);
			if (hasCleanEngineCube)
				color = CubeMapTex.SampleLevel(sampler3, reflectionDirection, 0).xyz;
		}
#			else
		bool hasCleanEngineCube = false;
#			endif

		// FO4: eyeVector.w is per-vertex; callers pass the pixel's distance.
		float reflectionAmount = saturate(cameraDistance / 1024.0);

		if (SharedData::HideSky || SharedData::InInterior)
			reflectionAmount = 0.0;
#			if !defined(REFLECTIONS)
		// Upstream: water without the Reflections flag takes the dynamic cubemap alone.
		reflectionAmount = 0.0;
#			endif

		float envMip = 0.0;
#			if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
		// Both CubeMapTex (t32, engine_cube_lod=true 1024x1024) and DynamicCubemaps::EnvReflectionsTexture mips 0-2
		// render unfiltered FO4 LOD buildings, islands, and dark LOD trees along the horizon band, stamping sharp
		// black/orange cutouts onto undulating ocean waves.
		// On outdoor physical water, sample the pure physical Atmosphere sky + deck + AtmosphereCloudCube directly
		// for crisp near swells (zero LOD/terrain cutouts) and blend smoothly into high-mip (>= 4.5) prefiltered
		// DynamicCubemaps for rough wind-gusts, distant satin horizon, and kept-layer authored weathers.
		bool usePureSkyReflection = false;
		float pureSkyRoughBlend = 0.0;
		if (PhysicalWater::IsEnabled()) {
			uint dcW = 0u, dcH = 0u, dcLevels = 1u;
			DynamicCubemaps::EnvReflectionsTexture.GetDimensions(0u, dcW, dcH, dcLevels);
			float lastMip = max(float(dcLevels) - 1.0, 0.0);
			envMip = clamp(envRoughness * lastMip, 0.0, max(lastMip - 1.0, 0.0));
			if (!SharedData::InInterior && !SharedData::HideSky) {
				envMip = clamp(max(envMip, 4.5), 0.0, max(lastMip - 1.0, 0.0));
#				if defined(FO4_ATMOSPHERE_FOG)
				if (hasPureAtmosphereSky) {
					usePureSkyReflection = true;
					// Keep physical outdoor water on mip-filtered + tangent-smoothed pureAtmosphereSky across all
					// roughnesses (never falling back into 16x16/8x8 EnvReflectionsTexture Mip 4.5 soft squares on
					// distant ocean); blend to EnvReflections only for authored-sky weather share.
					pureSkyRoughBlend = pureSkyAuthoredShare;
				}
#				endif
			}
			reflectionAmount = 0.0;
		}
#			endif

		float3 dynamicCubemap;
		if (SharedData::InInterior) {
			dynamicCubemap = DynamicCubemaps::EnvTexture.SampleLevel(sampler3, reflectionDirection, envMip).xyz;
		} else {
			float3 specularIrradiance = 0.0;
			if (skylightingSpecular < 1.0)
				specularIrradiance = DynamicCubemaps::EnvTexture.SampleLevel(sampler3, reflectionDirection, envMip).xyz;

			float3 specularIrradianceReflections = 0.0;
			if (skylightingSpecular > 0.0) {
				specularIrradianceReflections = DynamicCubemaps::EnvReflectionsTexture.SampleLevel(sampler3, reflectionDirection, envMip).xyz;
#			if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
#				if defined(FO4_ATMOSPHERE_FOG)
				if (usePureSkyReflection) {
					// Pure physical Atmosphere sky + 3D clouds for glossy swells -> soft high-mip EnvReflections for rough gusts/horizon.
					specularIrradianceReflections = lerp(pureAtmosphereSky, specularIrradianceReflections, pureSkyRoughBlend);
				} else
#				endif
					if (PhysicalWater::IsEnabled()) {
					// Fallback when Atmosphere is inactive or authoredShare == 1: stay strictly on smooth high-mip EnvReflections.
				} else
#			endif
				{
					// FO4: only the unfloored sky-visible lobe fades to the engine cube.
					float minVisibility = SharedData::skylightingSettings.MinSpecularVisibility;
					float skyVisibility = minVisibility < 1.0 ? saturate((skylightingSpecular - minVisibility) / (1.0 - minVisibility)) : 1.0;
					specularIrradianceReflections = lerp(specularIrradianceReflections, color, reflectionAmount * skyVisibility);
				}
			}

			dynamicCubemap = ColorManagement::SceneColor::LerpInLinear(specularIrradiance, specularIrradianceReflections, skylightingSpecular);
		}

		float3 debugColor;
		if (DynamicCubemaps::TryGetDebugEnvironment(reflectionDirection, sampler3, debugColor))
			dynamicCubemap = debugColor;
		color = dynamicCubemap;
	}
#		endif
#		if defined(REFLECTIONS) && defined(SSLR)
#			ifdef SCREEN_SPACE_REFLECTIONS
	[branch] if (ScreenSpaceReflections::IsWaterActive())
	{
#				if defined(LOD)
		return color;
#				else
		float ssrWaterViewZ = abs(dot(WorldToView[2].xyz, eyeDirection)) * cameraDistance;
		float4 ssrWater = ScreenSpaceReflections::SampleWater(screenUv, sampler10, ssrWaterViewZ);
		float ssrFactor = distanceFactor;
#					if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
		if (PhysicalWater::IsEnabled()) {
			// Fade deterministic mirror water SSR cleanly into prefiltered sky/env reflection
			// across rough wind-gusts and distant satin water (matches UE5 GetRoughnessFade).
			ssrFactor *= (1.0 - smoothstep(0.06, 0.24, envRoughness));
		}
#					endif
		float ssrWeight = saturate(ssrWater.a * ssrFactor);
		return color * (1.0 - ssrWeight) + max(0.0, ssrWater.rgb) * ssrFactor;
#				endif
	}
#			endif
#			if defined(OG)
	// OG 1.10.163 samples the reflection with the unclamped screen UV.
	float2 clamped = screenUv;
#			else
	float2 clamped = min(screenUv, perGeometry[1].xy);
#			endif
#			if defined(DYNAMIC_CUBEMAPS)
	[branch] if (FO4SharedData::EnabledDynamicCubemaps != 0)
	{
#				if defined(LOD)
		// Upstream: LOD water takes no screen-space reflection.
		return color;
#				else
		float pointingDirection = dot(eyeDirection, reflectionDirection) * 0.5 + 0.5;
		float pointingAlignment = dot(reflect(eyeDirection, float3(0, 0, 1)), reflectionDirection) * 0.5 + 0.5;
		float ssrAmount = sqrt(min(pointingAlignment, pointingDirection));
		// FO4: t9 is raw and t10 blurred; the offset UV keeps the stock clamp.
		float2 ssrReflectionUv = screenUv + 0.05 * normal.xy;
#					if !defined(OG)
		ssrReflectionUv = min(ssrReflectionUv, perGeometry[1].xy);
#					endif
		float4 ssrReflectionColorBlurred = texture10.SampleLevel(sampler10, ssrReflectionUv, 0.0);
		float4 ssrReflectionColorRaw = texture9.SampleLevel(sampler9, ssrReflectionUv, 0.0);
		float4 ssrReflectionColor = lerp(ssrReflectionColorBlurred, ssrReflectionColorRaw, ssrAmount * 0.7);
		float ssrFraction = saturate(ssrReflectionColor.w * distanceFactor * ssrAmount);
		return lerp(color, max(0, ssrReflectionColor.xyz), ssrFraction);
#				endif
	}
#			endif
	float4 reflection = lerp(texture9.SampleLevel(sampler9, clamped, 0.0), texture10.SampleLevel(sampler10, clamped, 0.0), WATER_PER_GEOMETRY(7).x);
	color = lerp(color, reflection.xyz, reflection.w);
#		endif
#	endif
	return color;
}

float fresnelTerm(float grazing)
{
	float f0 = perMaterial[13].z;
#	if defined(DYNAMIC_CUBEMAPS)
	// FO4 translation: Skyrim-scale F0 is FO4's F0 times its reflection amount.
	if (DynamicCubemaps::IsUsable())
		f0 *= perMaterial[8].y;
#	endif
	return (1.0 - f0) * pow(grazing, 5) + f0;
}

float3 atmosphere(float3 eyeToPosition, out float alpha)
{
	float height = dot(ViewToWorld[2], float4(eyeToPosition, 1.0)) + PosAdjust.z;
	float distance = length(eyeToPosition) * FogDistanceAndLowHeightRamps.x - FogDistanceAndLowHeightRamps.z;
	float fade = saturate(distance);
	float2 heightRange = saturate(height * FogHeightRamps.xy - FogHeightRamps.zw);
	float blend = lerp(heightRange.x, heightRange.y, fade);
	float density = (0.75 < distance) ? min((fade - 0.75) * 4.0 * (1.0 - FogColor1.w) + FogColor1.w, 1.0) : FogColor1.w;
	float scale = (distance < 0.015) ? fade * 66.666672 : 1.0;
	density = min(ShaderFixes::Pow(fade, FogColor0.w), density);

	alpha = 1.0 - blend;
	alpha = blend * FogColor2.w + alpha;
	float3 nearColor = lerp(FogColor0.xyz, FogColor2.xyz, density);
	float3 farColor = lerp(FogColor1.xyz, FogColor3.xyz, density);
	float3 fog = lerp(nearColor, farColor, blend);
	alpha = density * alpha;
	alpha = alpha * scale;
	return FO4_FOG_VANILLA_COLOR(fog);
}

#	ifdef STENCIL
float4 main(PS_INPUT input) : SV_Target0
{
	return float4(0.0, 0.0, 0.0, 0.0078432);
}
#	endif

#	ifdef STENCIL_DISPLACEMENT
float4 main(PS_INPUT input) : SV_Target0
{
#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
	if (WaterRipples::IsEnabled())
		discard;
#		endif
	return float4(0.0, 0.0, 0.0, 0.0117648);
}
#	endif

#	ifdef FOG
#		ifdef UNDERWATER
float4 main(PS_INPUT input) : SV_Target0
{
	return float4(0.0, 0.0, 0.0, 0.0);
}
#		else
float4 main(PS_INPUT input) : SV_Target0
{
#			if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
	// W1: Physical water computes Beer-Lambert volume scattering in BSWATER_SURFACE from clean scene color.
	[branch] if (PhysicalWater::IsEnabled()) return float4(0.0, 0.0, 0.0, 0.0);
#			endif
	float3 viewDirection = normalize(input.eyeVector.xyz);

	float2 screenUv = input.screenPosition.xy * perGeometry[0].xy;
	float3 hit = -viewDirection * length(sceneDepthPosition(screenUv));
	float planeDistance = dot(hit, perTechnique[4].xyz);
	float rayLength = length(hit);
	float submersion = 1.0 - perTechnique[4].w / planeDistance;
	float depthAlpha = saturate(1.0 - submersion * rayLength / perMaterial[10].w);
	float verticalAlpha = saturate(1.0 - submersion * abs(planeDistance) / perMaterial[10].w);

	float4 color;
	float opacity = pow(1.0 - smoothstep(perMaterial[12].y, perMaterial[12].x, depthAlpha), 0.33);
	color.w = lerp(perMaterial[12].z, perMaterial[12].w, opacity);
	color.xyz = lerp(perMaterial[1].xyz, perMaterial[0].xyz, smoothstep(perMaterial[13].y, perMaterial[13].x, verticalAlpha));
	return color;
}
#		endif
#	endif

#	if defined(LOD) && !defined(BSWATER_SSLR_RAY)

float4 main(PS_INPUT input) : SV_Target0
{
	float3 normal = unpackNormal(SAMPLE_WATER_NORMAL(texture4, sampler4, input.normalUv01.xy).xy);
	normal = lerp(float3(0.0, 0.0, 1.0), lerp(float3(0.0, 0.0, 1.0), normal, perMaterial[9].x), perMaterial[11].y);
	normal = normalize(normal);
#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
	float2 lodDdxRel = ddx(input.eyeVector.xy);
	float2 lodDdyRel = ddy(input.eyeVector.xy);
	float lodSurfaceRoughness = -1.0;
	float4 lodHydro = WaterWaves::SampleHydroMap(LinearSampler, input.eyeVector.xy, PosAdjust.xy);
	[branch] if (WaterWaves::IsEnabled())
	{
		WaterWaves::ComputeSurface(
			sampler4, LinearSampler, input.eyeVector.xy, PosAdjust.xy, lodDdxRel, lodDdyRel,
			length(input.eyeVector.xyz) * WaterWaves::kUnitsToMeters, perMaterial[10].w, 0.0, -1.0, 0.0, 0.0, false, true, false,
			normal, lodSurfaceRoughness, perMaterial[6].w);
	}
	float3 lodNormalDdx = ddx(normal);
	float3 lodNormalDdy = ddy(normal);
	float lodNormalVariance = dot(lodNormalDdx, lodNormalDdx) + dot(lodNormalDdy, lodNormalDdy);
#		endif

	float3 viewNormal;
	viewNormal.x = dot(WorldToView[0], float4(normal, 1.0));
	viewNormal.y = dot(WorldToView[1], float4(normal, 1.0));
	viewNormal.z = dot(WorldToView[2], float4(normal, 1.0));

	float3 viewDirection = normalize(-input.eyeToPosition);
	float3 reflected = reflect(-viewDirection, viewNormal);
	float sunGlare = ShaderFixes::Pow(max(dot(-viewDirection, WATER_PER_GEOMETRY(2).xyz), 0.0), WATER_PER_GEOMETRY(3).w) * WATER_PER_GEOMETRY(2).w;

	float3 lightColor = WATER_PER_GEOMETRY(2).w * WATER_PER_GEOMETRY(3).xyz;
#		ifdef FO4_WATER_SUN_SHADOW
	float waterSunShadow = FO4_WATER_SUN_SHADOW(FrameBuffer::ViewToWorld(input.eyeToPosition), input.screenPosition.xy);
	lightColor *= waterSunShadow;
#		else
	float waterSunShadow = 1.0;
#		endif
	float3 specular = ShaderFixes::Pow(saturate(dot(reflected, WATER_PER_GEOMETRY(2).xyz)), perMaterial[8].x) * lightColor;
	float3 ambient = ShaderFixes::Pow(saturate(dot(normal, float3(-0.099, -0.099, 0.990))), perMaterial[0].w) * lightColor;
	ambient = ambient * perMaterial[10].z;
	float3 lighting = specular * perMaterial[1].w + ambient;

	float3 eyeDirection = normalize(input.eyeVector.xyz);
#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
	if (PhysicalWater::IsEnabled()) {
		float3 lodV = -eyeDirection;
		float lodNdotV = dot(normal, lodV);
		if (lodNdotV < 0.04) {
			normal = normalize(normal + lodV * (0.04 - lodNdotV));
		}
	}
#		endif
	float3 reflectionDirection = reflect(eyeDirection, normal);
#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
	// W2.5: Monotonic above-horizon reflection lift (replaces old abs(R.z) V-fold that drew dark horizon rings).
	if (PhysicalWater::IsEnabled() && reflectionDirection.z < 0.025) {
		reflectionDirection = normalize(float3(reflectionDirection.xy, 0.025 + 0.10 * saturate(-reflectionDirection.z)));
	}
	float lodRoughness = PhysicalWater::ComputeFilteredRoughness(lodNormalVariance, saturate(dot(normal, -eyeDirection)), false, lodSurfaceRoughness);
	float lodEnvRoughness = PhysicalWater::ComputeEnvRoughness(lodNormalVariance, lodSurfaceRoughness, false);
#		endif
	float slope = reflectionDirection.z;
#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
	float skylightingSpec = skylightingSpecularVisibility(input.eyeVector.xyz, normal, eyeDirection, lodEnvRoughness);
	float3 envReflection = surfaceColor(slope, input.screenPosition.xy * perGeometry[0].xy, eyeDirection, normal, reflectionDirection, length(input.eyeVector.xyz), 0.0, skylightingSpec, lodEnvRoughness);
#		else
	float skylightingSpec = skylightingSpecularVisibility(input.eyeVector.xyz, normal, eyeDirection);
	float3 envReflection = surfaceColor(slope, input.screenPosition.xy * perGeometry[0].xy, eyeDirection, normal, reflectionDirection, length(input.eyeVector.xyz), 0.0, skylightingSpec);
#		endif
	float3 color = lerp(perMaterial[2].xyz, envReflection, perMaterial[2].w) + lighting;
#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
	[branch] if (PhysicalWater::IsEnabled())
	{
		float3 V = -eyeDirection;
		float NdotV = saturate(dot(normal, V));
		float roughness = lodRoughness;
		float envFresnel = PhysicalWater::EvalEnvFresnel(roughness, NdotV);

		float3 fallbackLightDirVS = WATER_PER_GEOMETRY(2).xyz;
		float3 fallbackLightDirWS = normalize(float3(
			dot(ViewToWorld[0].xyz, fallbackLightDirVS),
			dot(ViewToWorld[1].xyz, fallbackLightDirVS),
			dot(ViewToWorld[2].xyz, fallbackLightDirVS)));
		float3 fallbackLightColor = WATER_PER_GEOMETRY(2).w * WATER_PER_GEOMETRY(3).xyz;

		PhysicalWater::OpticalParams opt = PhysicalWater::DeriveOpticalParams(
			perMaterial[0].xyz, perMaterial[1].xyz, perMaterial[6].w, perMaterial[10].w, false, lodHydro.a);
		PhysicalWater::WaterLighting wl = PhysicalWater::GatherLighting(
			input.eyeVector.xyz, normal, fallbackLightDirWS, fallbackLightColor, waterSunShadow, skylightingSpec, false);

		float3 deepBody = PhysicalWater::EvaluateVolumeAndRefraction(opt, wl, 0.0, eyeDirection, normal, 1e4, 1e4, true);
		float3 directSpec = PhysicalWater::EvaluateDirectSpecular(wl, normal, V, roughness);
		[branch] if (WaterFoam::IsEnabled())
		{
			WaterFoam::FoamEval lodFoam = WaterFoam::Evaluate(
				sampler4, input.eyeVector.xy, PosAdjust.xy, lodDdxRel, lodDdyRel,
				normal, length(input.eyeVector.xyz) * WaterWaves::kUnitsToMeters,
				perMaterial[10].w, perMaterial[6].w, 1e4, 1e4, 0.0, 0.0, false, true, 0.0, lodHydro.a, lodHydro.r);
			color = WaterFoam::CompositeFoam(lodFoam, wl, deepBody, envReflection, directSpec, envFresnel, 1.0, 1.0, V, 1.0);
		}
		else
		{
			color = deepBody * (1.0 - envFresnel) + envReflection * envFresnel + directSpec;
		}
	}
#		endif
	float fogAlpha;
	float3 fog = atmosphere(input.eyeToPosition, fogAlpha);
	fog = lerp(fog, WATER_PER_GEOMETRY(3).xyz, sunGlare);
#		ifdef FO4_ATMOSPHERE_FOG
	[branch] if (Atmosphere::FogActive())
	{
		const float4 layer = Atmosphere::LayerView(input.eyeToPosition, fog, fog, fogAlpha);
		fog = layer.rgb;
		fogAlpha = layer.a;
	}
#		endif
	return float4(lerp(color, fog, fogAlpha), 0.0);
}

#	endif
#	if defined(SPECULAR) && !defined(BSWATER_SSLR_RAY)

float4 main(PS_INPUT input) : SV_Target0
{
#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE) && defined(WADING)
	if (WaterRipples::IsEnabled())
		discard;
#		endif
	float3 eyeDirection = normalize(input.eyeVector.xyz);
	float fade = saturate((input.eyeVector.w - 8192.0) / (perMaterial[10].x - 8192.0));
	float strength = normalStrength(1.0);

	float3 normal = surfaceNormal(input, fade);
	normal = normalize(lerp(float3(0.0, 0.0, 1.0), normalize(normal), strength));

#		ifdef UNDERWATER
	float grazing = 1.0 - saturate(dot(-eyeDirection, -normal));
#		else
	float grazing = 1.0 - saturate(dot(-eyeDirection, normal));
#		endif
	float fresnel = fresnelTerm(grazing);

	float3 specular = 0.0;
#		ifdef LIGHT_LIMIT_FIX
	// FO4: the surface shader's cluster loop replaces these lights.
	[branch] if (FO4LightLimitFix::UseClusteredLights()) return float4(0.0, 0.0, 0.0, 1.0);
#		endif
	for (int i = 0; i < NUM_SPECULAR_LIGHTS; i++) {
		float3 delta = perTechnique[i + 6].xyz - PosAdjust.xyz;
		float3 halfVector = normalize(normalize(delta) - eyeDirection);
		float falloff = saturate(length(delta) / perTechnique[i + 6].w);
		float attenuation = 1.0 - falloff * falloff;
		specular = (perTechnique[i + 14].xyz * ShaderFixes::Pow(saturate(dot(halfVector, normal)), perMaterial[13].w)) * attenuation + specular;
	}

	return float4(specular * fresnel, 1.0);
}

#	endif
#	ifdef BSWATER_SURFACE

#		ifdef WADING
float3 displacedNormal(float2 uv, float3 surface)
{
	float3 wave;
	wave.xy = (texture2.Sample(sampler2, uv).zw - 0.5) * perMaterial[9].w;
	wave.z = 0.04;
	wave = normalize(wave);
	return lerp(wave, surface, wave.z);
}
#		endif

#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE) && !defined(BSWATER_SSLR_RAY)
// Stage W3D (W3.4): Unified two-sided physical underwater ceiling / wave-underside shader.
// Shared identically between BSWATER_SURFACE UNDERWATER and half-submerged wave-crest undersides
// rasterized during !UNDERWATER (eliminates above-water mirror/cubemap/foam backface artifacts when
// 3D FFT ocean crests sweep above the camera while the engine's flat-plane underwater flag is still off).
float3 evaluatePhysicalUnderwaterSurface(
	float3 eyeVector,
	float3 eyeDirection,
	float3 normal,
	float2 screenPosXY,
	float fade,
	float openSeaFetch,
	bool isInterior)
{
	float3 V = -eyeDirection;
	// Downward-facing water surface normal when looking up from beneath the surface.
	float3 Ndown = -normal;
	if (dot(Ndown, V) < 0.02) {
		Ndown = normalize(Ndown + V * (0.02 - dot(Ndown, V)));
	}

	float uwDistM = length(eyeVector) * PhysicalWater::kUnitsToMeters;
	float skylightingSpec = skylightingSpecularVisibility(eyeVector, normal, eyeDirection);

	float3 fallbackLightDirWS = float3(0.0, 0.0, 1.0);
	float3 fallbackLightColor = 0.0;
#			ifndef INTERIOR
	fallbackLightColor = WATER_PER_GEOMETRY(2).w * WATER_PER_GEOMETRY(3).xyz;
	float3 fallbackLightDirVS = WATER_PER_GEOMETRY(2).xyz;
	fallbackLightDirWS = normalize(float3(
		dot(ViewToWorld[0].xyz, fallbackLightDirVS),
		dot(ViewToWorld[1].xyz, fallbackLightDirVS),
		dot(ViewToWorld[2].xyz, fallbackLightDirVS)));
#			endif
	PhysicalWater::OpticalParams opt = PhysicalWater::DeriveOpticalParams(
		perMaterial[0].xyz, perMaterial[1].xyz, perMaterial[6].w, perMaterial[10].w, isInterior, openSeaFetch);
	PhysicalWater::WaterLighting wl = PhysicalWater::GatherLighting(
		eyeVector, float3(0.0, 0.0, 1.0), fallbackLightDirWS, fallbackLightColor, 1.0, skylightingSpec, isInterior);

	// Match Fog.hlsli's exact live 3D camera submersion (WaterCameraSubmersionM + camWaveM - 0.04)
	// so Water.hlsl UNDERWATER and Atmosphere::TryApplyPhysicalUnderwater converge bit-identically.
	const float camFetch = WaterUnderwater::SampleOpenSeaFetch(LinearSampler, float2(0.0, 0.0), PosAdjust.xy);
	const float camWaveM = isInterior ? 0.0 : WaterUnderwater::SampleLiveWaveHeightM(LinearSampler, float2(0.0, 0.0), PosAdjust.xy, camFetch);
	const float camSubM = max(FO4SharedData::WaterCameraSubmersionM + camWaveM - 0.04, 0.0);

	float3 uwVolumeScatter;
	float3 uwExt;
	WaterUnderwater::EvaluateOpticalModel(
		eyeDirection, wl.sunDir, wl.sunIrrad, wl.moonIrrad, wl.skyAmbient, wl.lightningIrrad,
		camSubM, max(opt.oceanMask, camFetch), perMaterial[0].xyz,
		uwVolumeScatter, uwExt);

	// Snell's Window (48.6 deg critical angle, eta = n_water / n_air = 1.333):
	//   Inside critical cone: refracted rays exit into physical Atmosphere sky + clouds + rippling solar glint.
	//   Outside critical cone: 100% Total Internal Reflection reflecting the submerged underwater light field.
	float3 toSkyDir;
	bool insideSnellWindow = PhysicalWater::WaterRefract(V, Ndown, 1.333, toSkyDir);
	float uwFresnel = 1.0;
	float3 refractedSky = 0.0;
	if (insideSnellWindow) {
		float cosI = saturate(dot(V, Ndown));
		float cosT = saturate(dot(toSkyDir, normal));
		uwFresnel = PhysicalWater::SchlickFresnel(min(cosI, cosT));
		uwFresnel = lerp(uwFresnel, 1.0, 1.0 - smoothstep(0.02, 0.20, cosT));
#			if defined(FO4_ATMOSPHERE_FOG)
		if (!isInterior && !SharedData::HideSky && Atmosphere::Active()) {
			float authoredShare;
			refractedSky = evaluatePureAtmosphereSky(toSkyDir, 0.04, authoredShare);
			float sunDot = saturate(dot(toSkyDir, wl.sunDir));
			float sunDisc = smoothstep(0.9955, 0.9997, sunDot);
			float sunHalo = pow(sunDot, 24.0) * 0.35;
			refractedSky += wl.sunIrrad * (sunDisc * 2.4 + sunHalo);
		} else
#			endif
		{
			refractedSky = surfaceColor(
				toSkyDir.z, screenPosXY * perGeometry[0].xy, eyeDirection, normal, toSkyDir,
				length(eyeVector), WaterDistanceBlendFactor(fade), skylightingSpec, 0.04);
		}
	}

	// Silky 3D wave-underside Total Internal Reflection shaded by underwater sun/sky volume (UE 5.7 L_Example_Underwater_BETA).
	float3 tirReflDir = reflect(eyeDirection, Ndown);
	float tirSunLobe = pow(saturate(dot(normalize(float3(tirReflDir.xy, -abs(tirReflDir.z))), wl.sunDir) * 0.5 + 0.5), 3.0);
	float tirSlopeShade = 0.72 + 0.48 * saturate(dot(Ndown, normalize(float3(wl.sunDir.xy, -0.55))) * 0.5 + 0.5);
	float3 tirColor = uwVolumeScatter * (tirSlopeShade * lerp(0.86, 1.24, tirSunLobe));

	float3 ceilingCol = lerp(refractedSky, tirColor, uwFresnel);
	float3 uwTrans = exp(-uwExt * uwDistM);
	return ceilingCol * uwTrans + uwVolumeScatter * (1.0 - uwTrans);
}
#		endif

#	endif

#	if defined(BSWATER_SURFACE) && defined(UNDERWATER) && !defined(BSWATER_SSLR_RAY)

float4 main(PS_INPUT input) : SV_Target0
{
#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE) && defined(WADING)
	if (WaterRipples::IsEnabled())
		discard;
#		endif
	float fade = saturate((input.eyeVector.w - 8192.0) / (perMaterial[10].x - 8192.0));
	float3 eyeDirection = normalize(input.eyeVector.xyz);
#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
	// Winding-independent camera-facing geometric normal (geoN.z > 0 = air-side top of wave, < 0 = water-side underside).
	float3 uwGeoN = cross(ddy(input.eyeVector.xyz), ddx(input.eyeVector.xyz));
	float2 uwWavePosRel =
#			if !defined(OG)
		input.worldPosition.xy;
#			elif defined(WATER_OG_LAGRANGIAN_POS)
		input.baseWorldPosition.xy;
#			else
		input.eyeVector.xy;
#			endif
	float2 uwDdxRel = ddx(uwWavePosRel);
	float2 uwDdyRel = ddy(uwWavePosRel);
	float3 normal;
	float uwSurfRough = -1.0;
	float4 uwHydro = WaterWaves::SampleHydroMap(LinearSampler, uwWavePosRel, PosAdjust.xy);
	[branch] if (WaterWaves::IsEnabled() || WaterWaves::IsFlowEnabled())
	{
#			ifdef INTERIOR
		bool uwInterior = true;
#			else
		bool uwInterior = false;
#			endif
		float uwDistM = length(input.eyeVector.xyz) * WaterWaves::kUnitsToMeters;
		float uwWaveDepthM = 8.0;
		if (!uwInterior) {
			float landDepthM;
			if (WaterUnderwater::TrySampleWorldLandDepthM(LinearSampler, uwWavePosRel, PosAdjust.xy, landDepthM)) {
				uwWaveDepthM = landDepthM;
			}
		}
		WaterWaves::ComputeSurface(
			sampler4, LinearSampler, uwWavePosRel, PosAdjust.xy, uwDdxRel, uwDdyRel,
			uwDistM, perMaterial[10].w, 0.0, uwWaveDepthM, 0.0, 0.0, uwInterior, false, false,
			normal, uwSurfRough, perMaterial[6].w);
		[branch] if (WaterShoreline::IsEnabled() && !uwInterior && uwHydro.r < 66.5)
		{
			float uwOceanMask = WaterWaves::ComputeOceanMaskFromMaterial(
				perMaterial[10].w * WaterWaves::kUnitsToMeters, perMaterial[6].w, uwInterior, uwHydro.a);
			WaterShoreline::SurfEval uwCnoidal = WaterShoreline::EvaluateSurface(
				sampler4, uwHydro, uwWavePosRel, PosAdjust.xy, uwDistM, uwOceanMask, uwWaveDepthM, uwWaveDepthM, uwInterior, false);
			if (any(uwCnoidal.slopeXY != 0.0)) {
				normal = normalize(float3(normal.xy - uwCnoidal.slopeXY * normal.z, normal.z));
			}
		}
		[branch] if (WaterRipples::IsEnabled())
		{
			WaterRipples::InteractionSample uwRipple = WaterRipples::SampleInteraction(
				LinearSampler, uwWavePosRel, PosAdjust.xy, uwHydro.a, uwInterior);
			if (any(uwRipple.slopeXY != 0.0)) {
				normal = normalize(float3(normal.xy - uwRipple.slopeXY * normal.z, normal.z));
			}
		}
	}
	else
	{
		float3 blended = surfaceNormal(input, fade);
#			ifdef WADING
		normal = displacedNormal(input.displacement.xy, normalize(blended));
#			else
		normal = normalize(blended);
#			endif
		normal = normalize(lerp(float3(0.0, 0.0, 1.0), normal, normalStrength(1.0)));
		[branch] if (WaterRipples::IsEnabled())
		{
#			ifdef INTERIOR
			bool uwRippleInterior = true;
#			else
			bool uwRippleInterior = false;
#			endif
			WaterRipples::InteractionSample uwRipple = WaterRipples::SampleInteraction(
				LinearSampler, uwWavePosRel, PosAdjust.xy, uwHydro.a, uwRippleInterior);
			if (any(uwRipple.slopeXY != 0.0)) {
				normal = normalize(float3(normal.xy - uwRipple.slopeXY * normal.z, normal.z));
			}
		}
	}

	[branch] if (PhysicalWater::IsEnabled())
	{
#			ifdef INTERIOR
		bool uwIsInterior = true;
#			else
		bool uwIsInterior = false;
#			endif
		// Half-submerged 3D trough crossing: if FO4 bound UNDERWATER based on flat sea level while a 3D ocean
		// trough dropped below the camera so we are looking down at the air-side top of the wave (uwGeoN.z > 0),
		// shade the air-facing surface cleanly instead of clamping an underwater underside normal.
		const float uwCamFetch = WaterUnderwater::SampleOpenSeaFetch(LinearSampler, float2(0.0, 0.0), PosAdjust.xy);
		const float uwCamWaveM = uwIsInterior ? 0.0 : WaterUnderwater::SampleLiveWaveHeightM(LinearSampler, float2(0.0, 0.0), PosAdjust.xy, uwCamFetch);
		if (!uwIsInterior && uwGeoN.z > 1e-4 && (FO4SharedData::WaterCameraSubmersionM + uwCamWaveM) < 0.04) {
			float3 topV = -eyeDirection;
			float3 topN = normal;
			float topNdotV = dot(topN, topV);
			if (topNdotV < 0.04) {
				topN = normalize(topN + topV * (0.04 - topNdotV));
				topNdotV = 0.04;
			}
			float3 topReflDir = reflect(eyeDirection, topN);
			if (topReflDir.z < 0.025) {
				topReflDir = normalize(float3(topReflDir.xy, 0.025 + 0.10 * saturate(-topReflDir.z)));
			}
			float topSkylight = skylightingSpecularVisibility(input.eyeVector.xyz, topN, eyeDirection);
			float3 topFallbackDir = float3(0.0, 0.0, 1.0);
			float3 topFallbackCol = 0.0;
#			ifndef INTERIOR
			topFallbackCol = WATER_PER_GEOMETRY(2).w * WATER_PER_GEOMETRY(3).xyz;
			float3 topFallbackVS = WATER_PER_GEOMETRY(2).xyz;
			topFallbackDir = normalize(float3(
				dot(ViewToWorld[0].xyz, topFallbackVS),
				dot(ViewToWorld[1].xyz, topFallbackVS),
				dot(ViewToWorld[2].xyz, topFallbackVS)));
#			endif
			PhysicalWater::OpticalParams topOpt = PhysicalWater::DeriveOpticalParams(
				perMaterial[0].xyz, perMaterial[1].xyz, perMaterial[6].w, perMaterial[10].w, false, uwHydro.a);
			PhysicalWater::WaterLighting topWl = PhysicalWater::GatherLighting(
				input.eyeVector.xyz, topN, topFallbackDir, topFallbackCol, 1.0, topSkylight, false);
			float topRough = PhysicalWater::ComputeFilteredRoughness(0.0, saturate(topNdotV), false, uwSurfRough);
			float topFresnel = PhysicalWater::EvalEnvFresnel(topRough, saturate(topNdotV));
			float3 topSkyRefl = surfaceColor(
				topReflDir.z, input.screenPosition.xy * perGeometry[0].xy, eyeDirection, topN, topReflDir,
				length(input.eyeVector.xyz), WaterDistanceBlendFactor(fade), topSkylight, max(topRough, 0.06));
			float3 topBody = PhysicalWater::EvaluateVolumeAndRefraction(
				topOpt, topWl, 0.0.xxx, eyeDirection, topN, 25.0, 12.0, false, 0.0);
			float3 topSpec = PhysicalWater::EvaluateDirectSpecular(topWl, topN, topV, topRough);
			return float4(topBody * (1.0 - topFresnel) + topSkyRefl * topFresnel + topSpec, 0.0);
		}

		float3 finalUw = evaluatePhysicalUnderwaterSurface(
			input.eyeVector.xyz, eyeDirection, normal, input.screenPosition.xy, fade, uwHydro.a, uwIsInterior);
		return float4(finalUw, 0.0);
	}
#		else
	float3 blended = surfaceNormal(input, fade);
#			ifdef WADING
	float3 normal = displacedNormal(input.displacement.xy, normalize(blended));
#			else
	float3 normal = normalize(blended);
#			endif
	normal = normalize(lerp(float3(0.0, 0.0, 1.0), normal, normalStrength(1.0)));
#		endif

	float3 unclipped;
	float3 refraction = refractedScene(input.screenPosition.xy, normal, unclipped);
	float3 reflectionDirection = reflect(eyeDirection, normal);
	float slope = reflectionDirection.z;
	float grazing = 1.0 - saturate(dot(-eyeDirection, -normal));
	float3 water = lerp(perMaterial[0].xyz, surfaceColor(slope, input.screenPosition.xy * perGeometry[0].xy, eyeDirection, normal, reflectionDirection, length(input.eyeVector.xyz), WaterDistanceBlendFactor(fade), skylightingSpecularVisibility(input.eyeVector.xyz, normal, eyeDirection)), 0.5);
#		ifdef LIGHT_LIMIT_FIX
	[branch] if (FO4LightLimitFix::UseClusteredLights())
		water += 0.5 * FO4LightLimitFix::GetWaterSpecularLighting(input.eyeToPosition, FrameBuffer::ViewToWorld(input.eyeToPosition), normal, perMaterial[13].w, input.screenPosition.xy);
#		endif
	return float4(lerp(water, refraction, 1.0 - fresnelTerm(grazing)), 0.0);
}

#	endif
#	ifdef BSWATER_SSLR_RAY

struct PS_OUTPUT_SSLR
{
	float3 ray: SV_Target0;
	float4 depth: SV_Target1;
};

#		if defined(LOD)
#			define BSWATER_RAY_LOD
#		elif defined(UNDERWATER)
#			define BSWATER_RAY_UNDERWATER
#		else
#			define BSWATER_RAY_SURFACE
#		endif

#		ifndef WADING
#			ifdef BSWATER_RAY_SURFACE
float stencilTap(uint2 texel)
{
	return texture11.Load(int3(texel, 0)).w;
}
#			else
bool stencilCovered(uint2 texel)
{
	return abs(texture11.Load(int3(texel, 0)).w * 255.0 - 3.0) < 0.25;
}
#			endif
#		endif

float4 toClip(float3 world)
{
	float4 position = float4(world, 1.0);
	float4 clip;
	clip.x = dot(ViewToClip[0], position);
	clip.y = dot(ViewToClip[1], position);
	clip.z = dot(ViewToClip[2], position);
	clip.w = dot(ViewToClip[3], position);
	return clip;
}

PS_OUTPUT_SSLR main(PS_INPUT input)
{
#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE) && defined(WADING)
	if (WaterRipples::IsEnabled())
		discard;
#		endif
#		ifdef BSWATER_RAY_SURFACE
	float3 eyeDirection = normalize(input.eyeVector.xyz);
	float fade = saturate((input.eyeVector.w - 8192.0) / (perMaterial[10].x - 8192.0));
#			if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
#				if !defined(OG)
	float2 ssrWavePosRel = input.worldPosition.xy;
#				elif defined(WATER_OG_LAGRANGIAN_POS)
	float2 ssrWavePosRel = input.baseWorldPosition.xy;
#				else
	float2 ssrWavePosRel = input.eyeVector.xy;
#				endif
	// Evaluate screen-space Lagrangian derivatives before clip() so quad helper lanes stay valid.
	float2 ssrDdxRel = ddx(ssrWavePosRel);
	float2 ssrDdyRel = ddy(ssrWavePosRel);
#			endif
#		endif

#		ifdef SPECULAR
	float2 screenUv = perGeometry[0].xy;
#		else
	float2 screenUv = input.screenPosition.xy * perGeometry[0].xy;
#		endif

#		ifndef WADING
	float2 size;
	texture11.GetDimensions(size.x, size.y);
	float2 base = floor(screenUv * size);
#			ifdef BSWATER_RAY_SURFACE
	uint2 baseTexel = uint2(base);
	uint2 downTexel = uint2(base + float2(0.0, 1.0));
	uint2 rightTexel = uint2(base + float2(1.0, 0.0));
	uint2 cornerTexel = uint2(base + float2(1.0, 1.0));
	float rawBase = stencilTap(baseTexel);
	float rawDown = stencilTap(downTexel);
	float rawRight = stencilTap(rightTexel);
	float rawCorner = stencilTap(cornerTexel);
	bool coveredBase = abs(rawBase * 255.0 - 3.0) < 0.25;
	bool coveredDown = abs(rawDown * 255.0 - 3.0) < 0.25;
	bool coveredRight = abs(rawRight * 255.0 - 3.0) < 0.25;
	bool coveredCorner = abs(rawCorner * 255.0 - 3.0) < 0.25;
	bool covered = coveredBase && coveredDown && coveredRight && coveredCorner;
#			else
	bool covered = stencilCovered(uint2(base));
	float2 down = base + float2(0.0, 1.0);
	float2 right = base + float2(1.0, 0.0);
	uint2 corner = uint2(base + float2(1.0, 1.0));
	covered = covered && stencilCovered(uint2(down));
	covered = covered && stencilCovered(uint2(right));
	covered = covered && stencilCovered(corner);
#			endif
	clip(covered ? -1.0 : 1.0);
#		endif

#		ifdef SCREEN_SPACE_REFLECTIONS
	[branch] if (ScreenSpaceReflections::IsWaterActive())
	{
		PS_OUTPUT_SSLR marked;
		marked.ray = 0.0;
		marked.depth = 0.0;
#			if !defined(BSWATER_RAY_LOD)
		float3 ssrNormal = float3(0.0, 0.0, 1.0);
#				if defined(BSWATER_RAY_UNDERWATER)
		float ssrFade = saturate((input.eyeVector.w - 8192.0) / (perMaterial[10].x - 8192.0));
		ssrNormal = normalize(lerp(float3(0.0, 0.0, 1.0), normalize(surfaceNormal(input, ssrFade)), 0.35 * normalStrength(0.0)));
#				else
#					if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
		[branch] if (WaterWaves::IsEnabled() || WaterWaves::IsFlowEnabled())
		{
#						ifdef INTERIOR
			bool ssrInterior = true;
#						else
			bool ssrInterior = false;
#						endif
			float ssrDistM = length(input.eyeVector.xyz) * WaterWaves::kUnitsToMeters;
			// Align SSR trace normal to the spatially pre-filtered wave normal (matching half-res non-temporal
			// WaterTraceCS): uses true 3D displaced surface-to-seabed depth and 2.5x MIP-prefiltered gradients
			// (keeping real shallow-water ripples instead of flattening shallow surf into a dead (0,0,1) mirror).
			float ssrRayLength = length(sceneDepthPosition(screenUv));
			float ssrSurfDist = length(input.eyeVector.xyz);
			float ssrPlaneCos = max(abs(dot(-eyeDirection, perTechnique[4].xyz)), 0.05);
			float ssrRawDepth = texture7.SampleLevel(sampler7, screenUv, 0.0).x;
			float ssrVertDepthM = (ssrRawDepth >= 0.9999) ?
			                          16.0 :
			                          max((ssrRayLength - ssrSurfDist) * ssrPlaneCos * WaterWaves::kUnitsToMeters, 0.0);
			// Unified world LAND depth for wave/shoreline attenuation matching DS & main SURFACE pass 1:1 (P1-3).
			float ssrWaveDepthM = ssrVertDepthM;
			if (!ssrInterior) {
				float ssrLandDepthM;
				if (WaterUnderwater::TrySampleWorldLandDepthM(LinearSampler, ssrWavePosRel, PosAdjust.xy, ssrLandDepthM)) {
					ssrWaveDepthM = ssrLandDepthM;
				}
			}
			float ssrShore = saturate(1.0 - ssrWaveDepthM / max(perMaterial[10].w * WaterWaves::kUnitsToMeters, 0.35));
			float4 ssrHydro = WaterWaves::SampleHydroMap(LinearSampler, ssrWavePosRel, PosAdjust.xy);
			float ssrOceanMask = WaterWaves::ComputeOceanMaskFromMaterial(
				perMaterial[10].w * WaterWaves::kUnitsToMeters, perMaterial[6].w, ssrInterior, ssrHydro.a);
			ssrNormal = WaterWaves::ComputeNormal(
				sampler4, LinearSampler, ssrWavePosRel, PosAdjust.xy, ssrDdxRel * 2.5, ssrDdyRel * 2.5,
				ssrDistM, perMaterial[10].w, ssrShore, ssrWaveDepthM, 0.0, 0.0, ssrInterior, false, false, perMaterial[6].w, true);
			[branch] if (WaterShoreline::IsEnabled() && !ssrInterior && ssrOceanMask > 0.05 && ssrHydro.r < 66.5)
			{
				WaterShoreline::SurfEval ssrCnoidal = WaterShoreline::EvaluateSurface(
					sampler4, ssrHydro, ssrWavePosRel, PosAdjust.xy, ssrDistM, ssrOceanMask, ssrWaveDepthM, ssrVertDepthM, ssrInterior, false);
				if (any(ssrCnoidal.slopeXY != 0.0)) {
					ssrNormal = normalize(float3(ssrNormal.xy - (ssrCnoidal.slopeXY * 0.45) * ssrNormal.z, ssrNormal.z));
				}
			}
			[branch] if (WaterRipples::IsEnabled())
			{
				WaterRipples::InteractionSample ssrRipple = WaterRipples::SampleInteraction(
					LinearSampler, ssrWavePosRel, PosAdjust.xy, ssrHydro.a, ssrInterior);
				if (any(ssrRipple.slopeXY != 0.0)) {
					ssrNormal = normalize(float3(ssrNormal.xy - (ssrRipple.slopeXY * 0.75) * ssrNormal.z, ssrNormal.z));
				}
			}
			float ssrShoreDamp = smoothstep(0.03, 0.22, ssrVertDepthM);
			ssrNormal = normalize(lerp(float3(0.0, 0.0, 1.0), ssrNormal, 0.48 * ssrShoreDamp));
			float ssrNdotV = dot(ssrNormal, -eyeDirection);
			if (ssrNdotV < 0.08) {
				ssrNormal = normalize(ssrNormal + (-eyeDirection) * (0.08 - ssrNdotV));
			}
		}
		else
#					endif
		{
			float3 ssrBlended = surfaceNormal(input, fade);
#					ifdef WADING
			ssrNormal = displacedNormal(input.displacement.xy, normalize(ssrBlended));
#					else
			ssrNormal = normalize(ssrBlended);
#					endif
			// Low-frequency damped wave normal bends reflections naturally without breaking up silhouettes.
			ssrNormal = normalize(lerp(float3(0.0, 0.0, 1.0), ssrNormal, 0.35 * normalStrength(0.0)));
		}
#				endif
		float4 surfaceClip = toClip(input.eyeToPosition);
		marked.ray = float3(saturate(ssrNormal.xy * 0.5 + 0.5), 0.0);
		// Store normalized negative linear view-space depth in [-1, 0) instead of non-linear forward NDC depth:
		// FP16 kSSRDepth has 10-bit exponent-scaled mantissa (~1.4 cm at 20 m vs ~95 cm quantization steps with 0.99x NDC!).
		static const float kWaterLinearDepthScale = 32768.0;
		marked.depth = -clamp(surfaceClip.w * (1.0 / kWaterLinearDepthScale), 1e-4, 1.0);
#			endif
		return marked;
	}
#		endif
#		ifdef DYNAMIC_CUBEMAPS
	// FO4: marks water for upstream's flat-normal march with negated NDC depth.
	[branch] if (FO4SharedData::EnabledDynamicCubemaps != 0)
	{
		float4 surfaceClip = toClip(input.eyeToPosition);
		PS_OUTPUT_SSLR marked;
		marked.ray = 0.0;
		marked.depth = -surfaceClip.z / surfaceClip.w;
		return marked;
	}
#		endif

#		ifdef BSWATER_RAY_LOD
	float4 startClip = toClip(input.eyeToPosition);
	float3 start = startClip.xyz / startClip.w;
	float3 startScreen = start * float3(0.5, -0.5, 1.0) + float3(0.5, 0.5, 0.0);

	float3 normal = unpackNormal(SAMPLE_WATER_NORMAL(texture4, sampler4, input.normalUv01.xy).xy);
	normal = lerp(float3(0.0, 0.0, 1.0), lerp(float3(0.0, 0.0, 1.0), normal, perMaterial[9].x), 0.5 * perMaterial[11].y);
	normal = normalize(normal);
#		elif defined(BSWATER_RAY_UNDERWATER)
	float fade = saturate((input.eyeVector.w - 8192.0) / (perMaterial[10].x - 8192.0));
	float3 blended = surfaceNormal(input, fade);
	float3 normal = normalize(blended);
	normal = normalize(lerp(float3(0.0, 0.0, 1.0), normal, 0.5 * normalStrength(1.0)));
#		else
	float3 hit = -eyeDirection * length(sceneDepthPosition(screenUv));
	float planeDistance = dot(hit, perTechnique[4].xyz);
	float submersion = 1.0 - perTechnique[4].w / planeDistance;
	float shore = saturate(1.0 - submersion * abs(planeDistance) / perMaterial[10].w);

	float strength = 0.5 * normalStrength(shore);
	float3 blended = surfaceNormal(input, fade);
#			ifdef WADING
	float3 normal = displacedNormal(input.displacement.xy, normalize(blended));
#			else
	float3 normal = normalize(blended);
#			endif
	normal = normalize(lerp(float3(0.0, 0.0, 1.0), normal, strength));
#		endif

#		ifdef BSWATER_RAY_SURFACE
	float3 viewDirection = normalize(-input.eyeToPosition);

	float3 viewNormal;
	viewNormal.x = dot(WorldToView[0], float4(normal, 1.0));
	viewNormal.y = dot(WorldToView[1], float4(normal, 1.0));
	viewNormal.z = dot(WorldToView[2], float4(normal, 1.0));

	float3 reflected = reflect(-viewDirection, viewNormal);

	float4 startClip = toClip(input.eyeToPosition);
	float3 start = startClip.xyz / startClip.w;

	bool visible = WATER_PER_GEOMETRY(7).y < reflected.z;
	float3 far = reflected * 1000.0 + input.eyeToPosition;

	float4 endClip = toClip(far);
	float3 end = endClip.xyz / endClip.w;
	float2 endUv = end.xy * float2(0.5, -0.5) + float2(0.5, 0.5);
	float3 startScreen = start * float3(0.5, -0.5, 1.0) + float3(0.5, 0.5, 0.0);
	float3 endScreen = end * float3(0.5, -0.5, 1.0) + float3(0.5, 0.5, 0.0);
	float3 delta = endScreen - startScreen;
	float2 rayUv = -end.z * (delta.xy * (1.0 / delta.z)) + endUv;
#		else
	float3 viewNormal;
	viewNormal.x = dot(WorldToView[0], float4(normal, 1.0));
	viewNormal.y = dot(WorldToView[1], float4(normal, 1.0));
	viewNormal.z = dot(WorldToView[2], float4(normal, 1.0));

	float3 viewDirection = normalize(-input.eyeToPosition);
	float3 reflected = reflect(-viewDirection, viewNormal);
	float3 far = reflected * 1000.0 + input.eyeToPosition;
	bool visible = WATER_PER_GEOMETRY(7).y < reflected.z;

	float4 endClip = toClip(far);
	float3 end = endClip.xyz / endClip.w;
	float2 endUv = end.xy * float2(0.5, -0.5) + float2(0.5, 0.5);
	float3 endScreen = end * float3(0.5, -0.5, 1.0) + float3(0.5, 0.5, 0.0);
#			ifdef BSWATER_RAY_UNDERWATER
	float4 startClip = toClip(input.eyeToPosition);
	float3 start = startClip.xyz / startClip.w;
	float3 startScreen = start * float3(0.5, -0.5, 1.0) + float3(0.5, 0.5, 0.0);
#			endif
	float3 delta = endScreen - startScreen;
#		endif

	float3 ray;
	ray.xy = -end.z * (delta.xy * (1.0 / delta.z)) + endUv;
	ray.z = input.eyeToPosition.z;
	ray = visible ? ray : 0.0;

	PS_OUTPUT_SSLR output;
	output.ray = ray;
	output.depth = ray.z;
	return output;
}

#	endif
#	if defined(BSWATER_SURFACE) && !defined(UNDERWATER) && !defined(BSWATER_SSLR_RAY)

float4 main(PS_INPUT input) : SV_Target0
{
#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE) && defined(WADING)
	if (WaterRipples::IsEnabled())
		discard;
#		endif
	float3 eyeDirection = normalize(input.eyeVector.xyz);
	float fade = saturate((input.eyeVector.w - 8192.0) / (perMaterial[10].x - 8192.0));
	float2 screenUv = input.screenPosition.xy * perGeometry[0].xy;

#		if defined(VERTEX_ALPHA_DEPTH)
	float depthAlpha = input.displacement.z;
	float shoreAlpha = input.displacement.z;
#		elif defined(DEPTH)
	float3 behind = -eyeDirection * length(sceneDepthPosition(screenUv));
	float planeDistance = dot(behind, perTechnique[4].xyz);
	float rayLength = length(behind);
	float submersion = 1.0 - perTechnique[4].w / planeDistance;
	float depthAlpha = saturate(1.0 - submersion * rayLength / perMaterial[10].w);
	float shoreAlpha = saturate(1.0 - submersion * abs(planeDistance) / perMaterial[10].w);
#		else
	float depthAlpha = saturate(perMaterial[8].z - (fade - 1.0) * (1.0 - perMaterial[8].z));
	float shoreAlpha = 1.0 - depthAlpha;
#		endif

	float opacity = pow(1.0 - smoothstep(perMaterial[12].y, perMaterial[12].x, depthAlpha), 0.33);
	float tint = lerp(perMaterial[12].z, perMaterial[12].w, opacity);
	float shoreBlend = smoothstep(perMaterial[11].x, 1.0, shoreAlpha);
	float strength = normalStrength(shoreAlpha);
#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
	float2 surfDdxRel = ddx(input.eyeVector.xy);
	float2 surfDdyRel = ddy(input.eyeVector.xy);
#			if !defined(OG)
	// Undisplaced Lagrangian grid coordinate preserved by DS_Main in WPosition (pre-displacement FFT UV).
	float2 surfWavePosRel = input.worldPosition.xy;
#			elif defined(WATER_OG_LAGRANGIAN_POS)
	float2 surfWavePosRel = input.baseWorldPosition.xy;
#			else
	float2 surfWavePosRel = input.eyeVector.xy;
#			endif
	float2 surfWaveDdxRel = ddx(surfWavePosRel);
	float2 surfWaveDdyRel = ddy(surfWavePosRel);
	float3 normal;
	float surfBaseRoughness = -1.0;
	float2 obsGradWorld = 0.0;
	float obsProx = 0.0;
	float4 surfHydro = WaterWaves::SampleHydroMap(LinearSampler, surfWavePosRel, PosAdjust.xy);
	float surfWaveDepthM = -1.0;
	WaterShoreline::SurfEval surfCnoidal;
	surfCnoidal.slopeXY = 0.0;
	surfCnoidal.breakingFoam = 0.0;
	float surfInteractiveWakeFoam = 0.0;
	float2 surfInteractiveSlopeXY = 0.0;
	float surfInteractiveHeightM = 0.0;
	float4 surfFlowData = 0.0;
	float surfRiverWaveCrest = 0.0;
	float surfContactDepthPreM = 1.0;
	bool surfRiverFoamPreEvaluated = false;
	WaterFoam::FoamEval surfFoamPre;
	surfFoamPre.surfaceMask = 0.0;
	surfFoamPre.bubbleMask = 0.0;
	surfFoamPre.opacityMask = 0.0;
	surfFoamPre.laceDetail = 0.75;
	surfFoamPre.foamNormal = float3(0.0, 0.0, 1.0);
	surfFoamPre.foamRoughness = 0.25;
	surfFoamPre.bubbleTint = float3(0.476, 0.884, 1.0);
	surfFoamPre.surfaceAlbedo = float3(0.91, 0.94, 0.98);
	surfFoamPre.sunBackScatter = 0.52;
	surfFoamPre.fresnelPreserve = 0.0;
	[branch] if (WaterWaves::IsEnabled() || WaterWaves::IsFlowEnabled())
	{
#			ifdef INTERIOR
		bool waveInterior = true;
#			else
		bool waveInterior = false;
#			endif
		float surfDistUnits = length(input.eyeVector.xyz);
		float surfDistM = surfDistUnits * WaterWaves::kUnitsToMeters;
		if (!waveInterior && surfHydro.a < 0.90 && WaterWaves::IsFlowEnabled()) {
			surfFlowData = WaterWaves::SampleRiverFlowData(LinearSampler, surfWavePosRel, PosAdjust.xy);
			float surfFlowScale = (FO4SharedData::WaterWeatherState.z > 0.01) ? clamp(FO4SharedData::WaterWeatherState.z, 0.65, 1.80) : 1.0;
			surfFlowData.xy *= surfFlowScale;
		}
#			if defined(DEPTH) && !defined(VERTEX_ALPHA_DEPTH)
		// Screen-space optical vertical depth below the actual 3D displaced surface (for contact fade & obstacle probe).
		float surfPlaneCos = max(abs(dot(-eyeDirection, perTechnique[4].xyz)), 0.05);
		float rawSceneDepth = texture7.SampleLevel(sampler7, screenUv, 0.0).x;
		float localVertDepthM = (rawSceneDepth >= 0.9999) ?
		                            16.0 :
		                            max((rayLength - surfDistUnits) * surfPlaneCos * WaterWaves::kUnitsToMeters, 0.0);
		// Obstacle depth-gradient probe is only consumed by river flow deflection (inland) and shallow contact foam
		// (contactDepthM < 0.65 m). Skip 4 full-res depth unprojections on deep open ocean and far mid-field pixels.
		const bool needObsProbe = !waveInterior && surfDistM < 85.0 &&
		                          ((surfHydro.a <= 0.90 && WaterWaves::IsFlowEnabled()) ||
									  (localVertDepthM < 0.85 && WaterFoam::IsEnabled()));
		if (needObsProbe) {
			computeDepthGradientObstacle(screenUv, surfDistUnits, surfPlaneCos, localVertDepthM, surfDdxRel, surfDdyRel, obsGradWorld, obsProx);
		}
#			else
		float localVertDepthM = max((1.0 - shoreAlpha) * perMaterial[10].w * WaterWaves::kUnitsToMeters, 0.0);
#			endif
		// Unified world-space TESObjectLAND water depth (t115.r) matching DS_Main 1:1 (P1-3);
		// falls back cleanly to screen-space localVertDepthM indoors or outside the loaded 5x5 hydro grid.
		surfWaveDepthM = localVertDepthM;
		if (!waveInterior) {
			float worldLandDepthM;
			if (WaterUnderwater::TrySampleWorldLandDepthM(LinearSampler, surfWavePosRel, PosAdjust.xy, worldLandDepthM)) {
				surfWaveDepthM = worldLandDepthM;
			}
		}
		WaterWaves::ComputeSurface(
			sampler4, LinearSampler, surfWavePosRel, PosAdjust.xy, surfWaveDdxRel, surfWaveDdyRel,
			surfDistM, perMaterial[10].w, shoreAlpha, surfWaveDepthM, obsGradWorld, obsProx, waveInterior, false, false,
			normal, surfBaseRoughness, surfRiverWaveCrest, perMaterial[6].w);
		surfContactDepthPreM = localVertDepthM;
		// Stage W3C: World-space WaterHydroMap-driven asymmetric 3D Cnoidal shoreline breaking waves (1:1 DS/PS model).
		[branch] if (WaterShoreline::IsEnabled() && !waveInterior)
		{
			float surfOceanMask = WaterWaves::ComputeOceanMaskFromMaterial(
				perMaterial[10].w * WaterWaves::kUnitsToMeters, perMaterial[6].w, waveInterior, surfHydro.a);
			surfCnoidal = WaterShoreline::EvaluateSurface(
				sampler4, surfHydro, surfWavePosRel, PosAdjust.xy, surfDistM, surfOceanMask, surfWaveDepthM, localVertDepthM, waveInterior);
			if (any(surfCnoidal.slopeXY != 0.0)) {
				normal = normalize(float3(normal.xy - surfCnoidal.slopeXY * normal.z, normal.z));
			}
		}
		[branch] if (WaterRipples::IsEnabled())
		{
			WaterRipples::InteractionSample surfRipple = WaterRipples::SampleInteraction(
				LinearSampler, surfWavePosRel, PosAdjust.xy, surfHydro.a, waveInterior);
			if (any(surfRipple.slopeXY != 0.0)) {
				normal = normalize(float3(normal.xy - surfRipple.slopeXY * normal.z, normal.z));
			}
			surfInteractiveWakeFoam = surfRipple.wakeFoam;
			surfInteractiveSlopeXY = surfRipple.slopeXY;
			surfInteractiveHeightM = surfRipple.heightM;
		}
		float shoreEdgeDamp = saturate(localVertDepthM / 0.05);
		normal = normalize(lerp(float3(0.0, 0.0, 1.0), normal, shoreEdgeDamp));

		// Stage R4: Exact UE 5.7 M_FluxSurfaceOver execution order for outdoor non-ocean rivers:
		// evaluate 3-phase river foam & apply foam normal overlay (FoamRoughness=0.20)
		// onto the unified water normal & roughness BEFORE surfaceColor (SSR/sky reflections), Fresnel, and specular!
		// Strictly gated to oceanMask <= 0.01 so open-ocean / Boston Harbor shading stays 100% bit-identical.
		const float preOceanMask = WaterWaves::ComputeOceanMaskFromMaterial(
			perMaterial[10].w * WaterWaves::kUnitsToMeters, perMaterial[6].w, waveInterior, surfHydro.a);
		if (PhysicalWater::IsEnabled() && WaterFoam::IsRiverFoamActive() && !waveInterior && preOceanMask <= 0.01) {
			surfFoamPre = WaterFoam::Evaluate(
				sampler4, surfWavePosRel, PosAdjust.xy, surfWaveDdxRel, surfWaveDdyRel,
				normal, surfDistM, perMaterial[10].w, perMaterial[6].w,
				surfWaveDepthM, surfContactDepthPreM, obsGradWorld, obsProx, false, false,
				0.0, surfHydro.a, surfHydro.r, surfInteractiveWakeFoam, surfFlowData, surfRiverWaveCrest,
				surfInteractiveSlopeXY, surfInteractiveHeightM);
			surfRiverFoamPreEvaluated = true;
			if (surfFoamPre.opacityMask > 0.01) {
				normal = surfFoamPre.foamNormal;
				if (surfBaseRoughness >= 0.0) {
					surfBaseRoughness = lerp(surfBaseRoughness, surfFoamPre.foamRoughness, surfFoamPre.opacityMask);
				}
			}
		}
	}
	else
	{
		float3 blended = surfaceNormal(input, fade);
#			ifdef WADING
		normal = displacedNormal(input.displacement.xy, normalize(blended));
#			else
		normal = normalize(blended);
#			endif
		normal = normalize(lerp(float3(0.0, 0.0, 1.0), normal, strength));
		[branch] if (WaterRipples::IsEnabled())
		{
#			ifdef INTERIOR
			bool rippleInterior = true;
#			else
			bool rippleInterior = false;
#			endif
			WaterRipples::InteractionSample surfRipple = WaterRipples::SampleInteraction(
				LinearSampler, surfWavePosRel, PosAdjust.xy, surfHydro.a, rippleInterior);
			if (any(surfRipple.slopeXY != 0.0)) {
				normal = normalize(float3(normal.xy - surfRipple.slopeXY * normal.z, normal.z));
			}
			surfInteractiveWakeFoam = surfRipple.wakeFoam;
			surfInteractiveSlopeXY = surfRipple.slopeXY;
			surfInteractiveHeightM = surfRipple.heightM;
		}
	}
	float3 surfNormalDdx = ddx(normal);
	float3 surfNormalDdy = ddy(normal);
	float surfNormalVariance = dot(surfNormalDdx, surfNormalDdx) + dot(surfNormalDdy, surfNormalDdy);
	// Winding-independent camera-facing geometric normal (geoN.z < 0 = water-side underside of a 3D wave crest).
	float3 surfGeoN = cross(ddy(input.eyeVector.xyz), ddx(input.eyeVector.xyz));
#		else
	float3 blended = surfaceNormal(input, fade);
#			ifdef WADING
	float3 normal = displacedNormal(input.displacement.xy, normalize(blended));
#			else
	float3 normal = normalize(blended);
#			endif
	normal = normalize(lerp(float3(0.0, 0.0, 1.0), normal, strength));
#		endif

#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE) && !defined(INTERIOR)
	// Stage W3D (W3.4): Half-submerged 3D wave crest crossing (UE 5.7 TwoSidedSign):
	// When a 3D FFT ocean wave rises over the camera while FO4's flat-plane check still binds !UNDERWATER,
	// we are looking up at the water-side underside (surfGeoN.z < 0). Route directly to the unified physical
	// underwater ceiling shader instead of rendering a broken mirror/cubemap/foam backface.
	[branch] if (PhysicalWater::IsEnabled() && surfGeoN.z < -1e-4 && FO4SharedData::WaterCameraSubmersionM > -1.80)
	{
		const float surfCamFetch = WaterUnderwater::SampleOpenSeaFetch(LinearSampler, float2(0.0, 0.0), PosAdjust.xy);
		const float surfCamWaveM = WaterUnderwater::SampleLiveWaveHeightM(LinearSampler, float2(0.0, 0.0), PosAdjust.xy, surfCamFetch);
		if ((FO4SharedData::WaterCameraSubmersionM + surfCamWaveM) > -0.45) {
			float3 crestUnderside = evaluatePhysicalUnderwaterSurface(
				input.eyeVector.xyz, eyeDirection, normal, input.screenPosition.xy, fade, surfHydro.a, false);
			return float4(crestUnderside, 0.0);
		}
	}
	// W2.5: Grazing front-facing normal guard (UE5 / Filament) keeps steep wave backs strictly front-facing
	// before computing reflection & Fresnel so dot(N, V) never collapses to 0.
	if (PhysicalWater::IsEnabled()) {
		float3 surfV = -eyeDirection;
		float rawNdotV = dot(normal, surfV);
		if (rawNdotV < 0.04) {
			normal = normalize(normal + surfV * (0.04 - rawNdotV));
		}
	}
#		endif
	float grazing = 1.0 - saturate(dot(-eyeDirection, normal));
	float fresnel = fresnelTerm(grazing);
	float3 reflectionDirection = reflect(eyeDirection, normal);
#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE) && !defined(INTERIOR)
	// W2.5: Monotonic above-horizon reflection lift (eliminates the old abs(R.z) V-fold dark contour rings).
	if (PhysicalWater::IsEnabled() && reflectionDirection.z < 0.025) {
		reflectionDirection = normalize(float3(reflectionDirection.xy, 0.025 + 0.10 * saturate(-reflectionDirection.z)));
	}
#		endif
	float slope = reflectionDirection.z;
#		if defined(WATER_EFFECTS) && defined(FO4CS_SUBSTRATE)
	float cameraDistance = length(input.eyeVector.xyz);
#			ifdef INTERIOR
	bool surfIsInterior = true;
#			else
	bool surfIsInterior = false;
#			endif
	float surfRoughness = PhysicalWater::ComputeFilteredRoughness(surfNormalVariance, saturate(dot(normal, -eyeDirection)), surfIsInterior, surfBaseRoughness);
	float surfEnvRoughness = PhysicalWater::ComputeEnvRoughness(surfNormalVariance, surfBaseRoughness, surfIsInterior);
	float skylightingSpec = skylightingSpecularVisibility(input.eyeVector.xyz, normal, eyeDirection, surfEnvRoughness);
	float3 water = surfaceColor(
		slope,
		screenUv,
		eyeDirection,
		normal,
		reflectionDirection,
		cameraDistance,
		WaterDistanceBlendFactor(fade),
		skylightingSpec,
		surfEnvRoughness);
	[branch] if (PhysicalWater::IsEnabled())
	{
		float3 V = -eyeDirection;
		float NdotV = saturate(dot(normal, V));
		bool isInterior = surfIsInterior;
		float roughness = surfRoughness;
		float envFresnel = PhysicalWater::EvalEnvFresnel(roughness, NdotV);

		PhysicalWater::OpticalParams opt = PhysicalWater::DeriveOpticalParams(
			perMaterial[0].xyz, perMaterial[1].xyz, perMaterial[6].w, perMaterial[10].w, isInterior, surfHydro.a, perMaterial[7].xyz,
			length(surfFlowData.xy), surfHydro.r);

		float viewDistUnits = 0.0;
		float vertDepthUnits = 0.0;
		float unrefractedVertDepthUnits = 0.0;
		float3 sceneBehind = 0.0;
		float3 directScene = 0.0;
#			if defined(DEPTH) && !defined(VERTEX_ALPHA_DEPTH)
		float planeCos = max(abs(dot(-eyeDirection, perTechnique[4].xyz)), 0.05);
		// True unrefracted shoreline vertical depth at screenUv (immune to refraction-tap depth jumps near banks).
		unrefractedVertDepthUnits = max(rayLength - cameraDistance, 0.0) * planeCos;
		float unrefractedVertDepthM = unrefractedVertDepthUnits * PhysicalWater::kUnitsToMeters;
		sceneBehind = physicalRefractedScene(screenUv, normal, cameraDistance, input.screenPosition.z, rayLength, unrefractedVertDepthM, perMaterial[10].w, opt.extinction, viewDistUnits);
		vertDepthUnits = viewDistUnits * planeCos;
#			else
		float3 unusedUnclipped;
		sceneBehind = refractedScene(input.screenPosition.xy, normal, unusedUnclipped);
		viewDistUnits = (1.0 - depthAlpha) * perMaterial[10].w;
		vertDepthUnits = (1.0 - shoreAlpha) * perMaterial[10].w;
		unrefractedVertDepthUnits = vertDepthUnits;
#			endif
		float viewDistM = max(viewDistUnits * PhysicalWater::kUnitsToMeters, 0.0);
		float vertDepthM = max(vertDepthUnits * PhysicalWater::kUnitsToMeters, 0.0);
		float contactDepthM = min(vertDepthM, max(unrefractedVertDepthUnits * PhysicalWater::kUnitsToMeters, 0.0));
		float waveDepthForShadeM = (surfWaveDepthM >= 0.0) ? surfWaveDepthM : vertDepthM;

		float surfaceShadow = 1.0;
		float3 fallbackLightDirWS = float3(0.0, 0.0, 1.0);
		float3 fallbackLightColor = 0.0;
#			ifndef INTERIOR
		fallbackLightColor = WATER_PER_GEOMETRY(2).w * WATER_PER_GEOMETRY(3).xyz;
		float3 fallbackLightDirVS = WATER_PER_GEOMETRY(2).xyz;
		fallbackLightDirWS = normalize(float3(
			dot(ViewToWorld[0].xyz, fallbackLightDirVS),
			dot(ViewToWorld[1].xyz, fallbackLightDirVS),
			dot(ViewToWorld[2].xyz, fallbackLightDirVS)));
#				ifdef FO4_WATER_SUN_SHADOW
		surfaceShadow = FO4_WATER_SUN_SHADOW(FrameBuffer::ViewToWorld(input.eyeToPosition), input.screenPosition.xy);
#				endif
#			endif

		PhysicalWater::WaterLighting wl = PhysicalWater::GatherLighting(
			input.eyeVector.xyz, normal, fallbackLightDirWS, fallbackLightColor, surfaceShadow, skylightingSpec, isInterior);

		float waveHeightM = WaterWaves::SampleWaveHeightM(
			sampler4, surfWavePosRel, PosAdjust.xy, cameraDistance * PhysicalWater::kUnitsToMeters, perMaterial[10].w, waveDepthForShadeM, isInterior, perMaterial[6].w, surfHydro.a, surfHydro.r);
		float3 waterBody = PhysicalWater::EvaluateVolumeAndRefraction(
			opt, wl, sceneBehind, eyeDirection, normal, viewDistM, vertDepthM, false, waveHeightM);

		// Smooth C1 shoreline contact & alpha feather (matching vanilla Water.hlsl shoreBlend & UE5 soft waterline)
		// over unrefracted contact depth so grazing-angle volume scatter & Fresnel never trace coarse 1.83 m terrain edges.
		// Fade out near-shore alpha blending beyond 85..175 m so distant harbor UnifiedWater tiles never drop back to
		// coarse LOD4/8 seabed geometry when 24-bit depth precision collapses contactDepthM below 0.16 m.
		float nearShoreFeather = 1.0 - smoothstep(85.0, 175.0, cameraDistance * PhysicalWater::kUnitsToMeters);
		float shoreContact = lerp(1.0, smoothstep(0.0, 0.24, contactDepthM), nearShoreFeather);
		float shoreWaterAlpha = lerp(1.0, smoothstep(0.0, 0.16, contactDepthM), nearShoreFeather);
		float surfaceFresnel = envFresnel * shoreContact;
		// Clear-creek Fresnel specular balance (0.07, 0.30, 12.0):
		// strictly gated to outdoor non-ocean creeks (oceanMask <= 0.01 -> Boston Harbor 100% bit-identical).
		// Keeps downward/mid-angle views over shallow narrow creeks crystal-clear (preventing grey-white oily sky film
		// from washing out riverbed cobbles & planks) while preserving full mirror reflections at grazing angles & on wide Charles River.
		if (!isInterior && opt.oceanMask <= 0.01 && WaterWaves::IsFluidRiverSurfaceActive()) {
			const float wideRiverShare = smoothstep(7.0, 20.0, surfHydro.r);
			const float shallowCreekMask = (1.0 - wideRiverShare) * (1.0 - smoothstep(0.45, 2.20, vertDepthM));
			const float clearCreekAtten = lerp(0.46, 1.0, pow(1.0 - NdotV, 2.2));
			surfaceFresnel *= lerp(1.0, clearCreekAtten, shallowCreekMask);
		}
		// Wave-trough horizon reflection self-occlusion: deep troughs see dark opposing wave backs rather than bright sky.
		float troughReflVis = PhysicalWater::ComputeWaveTroughReflVis(waveHeightM, reflectionDirection.z, opt.oceanMask);

		float3 directSpec = PhysicalWater::EvaluateDirectSpecular(wl, normal, V, roughness) * shoreContact;
		float3 physColor;
		[branch] if (surfRiverFoamPreEvaluated || WaterFoam::IsEnabled() || surfCnoidal.breakingFoam > 1e-3 || surfInteractiveWakeFoam > 0.025 ||
					 (WaterFlags::IsFluidRiverOpticsFoamEnabled() && !isInterior && surfHydro.a < 0.99))
		{
			WaterFoam::FoamEval surfFoam = surfFoamPre;
			if (!surfRiverFoamPreEvaluated) {
				surfFoam = WaterFoam::Evaluate(
					sampler4, surfWavePosRel, PosAdjust.xy, surfWaveDdxRel, surfWaveDdyRel,
					normal, cameraDistance * PhysicalWater::kUnitsToMeters,
					perMaterial[10].w, perMaterial[6].w, waveDepthForShadeM, contactDepthM, obsGradWorld, obsProx, isInterior, false,
					surfCnoidal.breakingFoam, surfHydro.a, surfHydro.r, surfInteractiveWakeFoam,
					surfFlowData, surfRiverWaveCrest, surfInteractiveSlopeXY, surfInteractiveHeightM);
			}
			float troughSkyVis = PhysicalWater::ComputeWaveTroughSkyVis(waveHeightM, opt.oceanMask);
			physColor = WaterFoam::CompositeFoam(
				surfFoam, wl, waterBody, water, directSpec, surfaceFresnel, troughReflVis, troughSkyVis, V, shoreContact);
		}
		else
		{
			physColor = waterBody * (1.0 - surfaceFresnel) + (water * troughReflVis) * surfaceFresnel + directSpec;
		}
#			ifdef LIGHT_LIMIT_FIX
		[branch] if (FO4LightLimitFix::UseClusteredLights())
			physColor += surfaceFresnel * FO4LightLimitFix::GetWaterSpecularLighting(input.eyeToPosition, FrameBuffer::ViewToWorld(input.eyeToPosition), normal, perMaterial[13].w, input.screenPosition.xy);
#			endif
		if (shoreWaterAlpha < 0.999) {
#			if defined(DEPTH) && !defined(VERTEX_ALPHA_DEPTH)
			directScene = texture1.SampleLevel(sampler1, screenUv, 0.0).rgb;
#			else
			directScene = sceneBehind;
#			endif
			physColor = lerp(directScene, physColor, shoreWaterAlpha);
		}

		float physFogAlpha;
		float3 physFog = atmosphere(input.eyeToPosition, physFogAlpha);
		float3 physViewDir = normalize(-input.eyeToPosition);
		float physSunGlare = ShaderFixes::Pow(max(dot(-physViewDir, WATER_PER_GEOMETRY(2).xyz), 0.0), WATER_PER_GEOMETRY(3).w) * WATER_PER_GEOMETRY(2).w;
		physFog = lerp(physFog, WATER_PER_GEOMETRY(3).xyz, physSunGlare);
#			ifdef FO4_ATMOSPHERE_FOG
		[branch] if (Atmosphere::FogActive())
		{
			const float4 layer = Atmosphere::LayerView(input.eyeToPosition, physFog, physFog, physFogAlpha, false);
			physFog = layer.rgb;
			physFogAlpha = layer.a;
		}
#			endif
		return float4(lerp(physColor, physFog, physFogAlpha), 0.0);
	}
#		else
	float3 water = surfaceColor(
		slope,
		screenUv,
		eyeDirection,
		normal,
		reflectionDirection,
		length(input.eyeVector.xyz),
		WaterDistanceBlendFactor(fade),
		skylightingSpecularVisibility(input.eyeVector.xyz, normal, eyeDirection));
#		endif
	float3 tinted = lerp(perMaterial[2].xyz, water, perMaterial[2].w);

	float3 unclipped;
	float3 refraction = refractedScene(input.screenPosition.xy, normal, unclipped);
	float3 absorbed = lerp(perMaterial[7].xyz, perMaterial[6].xyz, refraction);
	float clarity = 1.0 - tint;
	absorbed = absorbed - refraction;
	refraction = perMaterial[6].w * (clarity * absorbed) + refraction;

	float fogAlpha;
	float3 fog = atmosphere(input.eyeToPosition, fogAlpha);
	float3 viewDirection = normalize(-input.eyeToPosition);
	float sunGlare = ShaderFixes::Pow(max(dot(-viewDirection, WATER_PER_GEOMETRY(2).xyz), 0.0), WATER_PER_GEOMETRY(3).w) * WATER_PER_GEOMETRY(2).w;
	fog = lerp(fog, WATER_PER_GEOMETRY(3).xyz, sunGlare);
#		ifdef FO4_ATMOSPHERE_FOG
	[branch] if (Atmosphere::FogActive())
	{
		const float4 layer = Atmosphere::LayerView(input.eyeToPosition, fog, fog, fogAlpha);
		fog = layer.rgb;
		fogAlpha = layer.a;
	}
#		endif

#		ifndef INTERIOR
	float3 lightColor = WATER_PER_GEOMETRY(2).w * WATER_PER_GEOMETRY(3).xyz;
#			ifdef FO4_WATER_SUN_SHADOW
	lightColor *= FO4_WATER_SUN_SHADOW(FrameBuffer::ViewToWorld(input.eyeToPosition), input.screenPosition.xy);
#			endif
	float3 ambient = ShaderFixes::Pow(saturate(dot(normal, float3(-0.099, -0.099, 0.990))), perMaterial[0].w) * lightColor;
	ambient = ambient * perMaterial[10].z;

	float3 viewNormal;
	viewNormal.x = dot(WorldToView[0], float4(normal, 1.0));
	viewNormal.y = dot(WorldToView[1], float4(normal, 1.0));
	viewNormal.z = dot(WorldToView[2], float4(normal, 1.0));
	float3 reflected = reflect(-viewDirection, viewNormal);
	float3 specular = ShaderFixes::Pow(saturate(dot(reflected, WATER_PER_GEOMETRY(2).xyz)), perMaterial[8].x) * lightColor;
	float3 lighting = specular * perMaterial[1].w + ambient;
#		endif

	float reflectionWeight = fresnel * perMaterial[8].y;
#		if defined(DYNAMIC_CUBEMAPS)
	if (DynamicCubemaps::IsUsable())
		reflectionWeight = fresnel;
#		endif
	float3 color = lerp(refraction, water, reflectionWeight);
	color = lerp(tinted, color, WaterDistanceBlendFactor(fade));
#		ifdef LIGHT_LIMIT_FIX
	[branch] if (FO4LightLimitFix::UseClusteredLights())
		color += fresnel * FO4LightLimitFix::GetWaterSpecularLighting(input.eyeToPosition, FrameBuffer::ViewToWorld(input.eyeToPosition), normal, perMaterial[13].w, input.screenPosition.xy);
#		endif
#		ifndef INTERIOR
	color = color + lighting;
#		endif

	color = lerp(color, unclipped, shoreBlend);
	return float4(lerp(color, fog, fogAlpha), 0.0);
}

#	endif
#endif
