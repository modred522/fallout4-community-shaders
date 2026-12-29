// SPDX-License-Identifier: GPL-3.0-only
// Phase G3b: Pure D3D11 SM5.0 Infinite GPU Grass Unified PBR G-Buffer Shader.
// Pulls real load-order simplified GRAS species meshes from .sgrs buffers, applies synchronized
// physical wind sway (with exact curr/prev Motion Vectors for TAA/DLSS-SR/DLSS-G), samples
// alpha-coverage-preserved 256x256 BC3_UNORM_SRGB atlas, and writes FO4 4-MRT Unified PBR G-Buffer
// with MaterialClass = 253/255 (FO4Foliage) & Phase F2 GrassLighting normal softening.
//
// Compile defines:
//   Always: StandardShaderDefines() (FRAMEBUFFER_REGISTER=b4, ENABLE_LL), FO4_PBR_PREPASS=1, VANILLA_PBR=1, FO4_FOLIAGE=1
//   Variants: GRASS_GBUFFER_VS, GRASS_GBUFFER_PS

struct SgrsSpecies
{
	float4 BaseColorAndAlphaRef;  // xyz = linear fallback albedo, w = alphaTestRef
	float4 SizeAndRange;          // x = widthU, y = heightU, z = heightRange, w = colorRange
	float4 SlopeAndWater;         // x = minNormalZ, y = maxNormalZ, z = distFromWater, w = wavePeriod
	uint FirstIndex;
	uint TriCount;
	uint VertexOffset;
	uint SliceAndFlags;  // low16 = albedoSlice, high16 = SgrsSpeciesFlags
};

struct SgrsVertex
{
	float3 Pos;
	uint PackedUV;
	uint NormalAndTip;  // [0..7]=octX, [8..15]=octY, [16..23]=tipWeight, [24..31]=ao
	uint ColorRgba;
};

struct GrassVisibleInstance
{
	float3 WorldPos;
	uint SpeciesAndYaw;  // [0..7]=speciesId, [8..23]=unorm16 yaw, [24..31]=unorm8 scale (0..2.5)
	uint TintAndFade;    // RGBA8: sRGB landscape tint (rgb), fade (a)
	uint SlopeAndPhase;  // [0..7]=snorm8 tiltX, [8..15]=snorm8 tiltY, [16..31]=unorm16 windPhase
};

static const uint kInvalidSlice = 0xFFFFu;
static const uint kGrassFlagFitToSlope = 1u << 0;

cbuffer GrassCameraCB : register(b0)
{
	row_major float4x4 WorldToClip;
	row_major float4x4 WorldToView;
	row_major float4x4 UnjitteredWorldToClip;
	row_major float4x4 PreviousWorldToClip;
	float4 PosAdjustAndTime;      // xyz = PosAdjust, w = currWindTimeSec
	float4 PrevPosAdjustAndTime;  // xyz = PreviousPosAdjust, w = prevWindTimeSec
	float4 WindDirAndStrength;    // xy = unit wind dir, z = windAmpUnits, w = extraRtvCount
};

struct VS_OUTPUT
{
	float4 Position: SV_POSITION;
	float3 ViewNormal: TEXCOORD0;
	float4 CurrPosAndU: TEXCOORD1;
	float4 PrevPosAndV: TEXCOORD2;
	float4 TintAndTip: COLOR0;                  // rgb = linear tint * vertexColor, a = tipWeight
	nointerpolation uint SpeciesAndAo: COLOR1;  // low16 = speciesId, high16 = ao8 | fade8
};

#ifdef GRASS_GBUFFER_VS

StructuredBuffer<GrassVisibleInstance> VisibleInstances : register(t0);
StructuredBuffer<SgrsSpecies> SpeciesBuf : register(t1);
StructuredBuffer<SgrsVertex> Vertices : register(t2);
StructuredBuffer<uint> Indices : register(t3);

float3 UnpackOctNormal8(uint a_packed)
{
	int ox_i = (int)(a_packed << 24u) >> 24;
	int oy_i = (int)(a_packed << 16u) >> 24;
	float2 oct = float2(ox_i, oy_i) * (1.0 / 127.0);
	float3 n = float3(oct.x, oct.y, 1.0 - abs(oct.x) - abs(oct.y));
	if (n.z < 0.0) {
		n.xy = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	}
	return normalize(n);
}

float3 ComputeWindOffset(float3 a_worldBase, float a_tipWeight, float a_phase, float a_wavePeriod, float a_timeSec)
{
	float bend = a_tipWeight * a_tipWeight;
	if (bend <= 1e-4 || WindDirAndStrength.z <= 1e-4)
		return float3(0.0, 0.0, 0.0);
	float2 wDir = WindDirAndStrength.xy;
	float spatial = dot(a_worldBase.xy, wDir) * 0.0045 + a_phase * 6.2831853;
	float freq = 1.65 / max(a_wavePeriod, 0.35);
	float wave = sin(a_timeSec * freq + spatial) * 0.65 + sin(a_timeSec * (freq * 2.13) + spatial * 1.7 + 1.3) * 0.35;
	float gust = 0.72 + 0.28 * sin(a_timeSec * 0.45 + dot(a_worldBase.xy, float2(-wDir.y, wDir.x)) * 0.0018);
	float disp = wave * gust * WindDirAndStrength.z * bend;
	return float3(wDir.x * disp, wDir.y * disp, -abs(disp) * 0.14);
}

VS_OUTPUT main(uint a_vertexId : SV_VertexID, uint a_instanceId : SV_InstanceID)
{
	VS_OUTPUT output = (VS_OUTPUT)0;
	GrassVisibleInstance inst = VisibleInstances[a_instanceId];
	uint spIdx = inst.SpeciesAndYaw & 0xFFu;
	SgrsSpecies sp = SpeciesBuf[spIdx];

	if (a_vertexId >= sp.TriCount * 3u) {
		output.Position = float4(0.0, 0.0, 0.0, 0.0);
		return output;
	}

	uint localIdx = Indices[sp.FirstIndex + a_vertexId];
	SgrsVertex v = Vertices[sp.VertexOffset + localIdx];

	float yaw = float((inst.SpeciesAndYaw >> 8u) & 0xFFFFu) * (6.2831853 / 65535.0);
	float scale = float((inst.SpeciesAndYaw >> 24u) & 0xFFu) * (2.5 / 255.0);
	float sinY = sin(yaw);
	float cosY = cos(yaw);

	float3 lp = v.Pos * scale;
	float3 rotPos = float3(lp.x * cosY - lp.y * sinY, lp.x * sinY + lp.y * cosY, lp.z);

	// Optional terrain slope alignment (FitToSlope).
	uint spFlags = sp.SliceAndFlags >> 16u;
	if ((spFlags & kGrassFlagFitToSlope) != 0u) {
		int sx = (int)(inst.SlopeAndPhase << 24u) >> 24;
		int sy = (int)(inst.SlopeAndPhase << 16u) >> 24;
		float2 slope = float2(sx, sy) * (1.0 / 127.0);
		rotPos.z += dot(rotPos.xy, slope);
	}

	float tipW = float((v.NormalAndTip >> 16u) & 0xFFu) * (1.0 / 255.0);
	uint ao8 = (v.NormalAndTip >> 24u) & 0xFFu;
	float phase = float((inst.SlopeAndPhase >> 16u) & 0xFFFFu) * (1.0 / 65535.0);

	float3 currWind = ComputeWindOffset(inst.WorldPos, tipW, phase, sp.SlopeAndWater.w, PosAdjustAndTime.w);
	float3 prevWind = ComputeWindOffset(inst.WorldPos, tipW, phase, sp.SlopeAndWater.w, PrevPosAdjustAndTime.w);

	float3 currWorldRel = (inst.WorldPos - PosAdjustAndTime.xyz) + rotPos + currWind;
	float3 prevWorldRel = (inst.WorldPos - PrevPosAdjustAndTime.xyz) + rotPos + prevWind;

	output.Position = mul(WorldToClip, float4(currWorldRel, 1.0));

	float3 ln = UnpackOctNormal8(v.NormalAndTip);
	float3 wn = normalize(float3(ln.x * cosY - ln.y * sinY, ln.x * sinY + ln.y * cosY, max(ln.z, 0.25)));
	output.ViewNormal = normalize(mul((float3x3)WorldToView, wn));

	float2 uv = float2(f16tof32(v.PackedUV), f16tof32(v.PackedUV >> 16u));
	output.CurrPosAndU = float4(currWorldRel, uv.x);
	output.PrevPosAndV = float4(prevWorldRel, uv.y);

	float3 landSrgb = float3(
						  float(inst.TintAndFade & 0xFFu),
						  float((inst.TintAndFade >> 8u) & 0xFFu),
						  float((inst.TintAndFade >> 16u) & 0xFFu)) *
	                  (1.0 / 255.0);
	float3 vColSrgb = float3(
						  float(v.ColorRgba & 0xFFu),
						  float((v.ColorRgba >> 8u) & 0xFFu),
						  float((v.ColorRgba >> 16u) & 0xFFu)) *
	                  (1.0 / 255.0);
	// Convert landscape VCLR & vertex color from sRGB to linear (matches DFPrepass).
	float3 linTint = pow(max(landSrgb * vColSrgb, 0.0), 2.2);
	output.TintAndTip = float4(linTint, tipW);

	uint fade8 = (inst.TintAndFade >> 24u) & 0xFFu;
	output.SpeciesAndAo = (spIdx & 0xFFFFu) | (ao8 << 16u) | (fade8 << 24u);
	return output;
}

#else  // GRASS_GBUFFER_PS

#	include "Common/SharedData.hlsli"
#	include "FO4/FO4SharedData.hlsli"
#	include "FO4/Foliage.hlsli"
#	include "FO4/PBR.hlsli"

Texture2DArray<float4> GrassAlbedoAtlas : register(t0);
StructuredBuffer<SgrsSpecies> SpeciesBuf : register(t1);
Texture2D<float4> DistantTerrainMacroAlbedo : register(t2);
SamplerState AnisoWrapSampler : register(s0);
SamplerState LinearClampSampler : register(s1);

struct PS_OUTPUT
{
	float4 Albedo: SV_Target0;
	float2 NormalOct: SV_Target1;
	float4 Material: SV_Target2;
	float4 AuxA: SV_Target3;
	float4 SpecTint: SV_Target4;
	float2 MotionVec: SV_Target5;
	float4 ParallaxShadow: SV_Target6;
	float4 SssProfile: SV_Target7;
};

PS_OUTPUT main(VS_OUTPUT input, uint isFrontFace : SV_IsFrontFace)
{
	PS_OUTPUT output = (PS_OUTPUT)0;
	uint spIdx = input.SpeciesAndAo & 0xFFFFu;
	SgrsSpecies sp = SpeciesBuf[spIdx];
	uint slice = sp.SliceAndFlags & 0xFFFFu;
	float2 uv = float2(input.CurrPosAndU.w, input.PrevPosAndV.w);

	float4 albedoSample = float4(sp.BaseColorAndAlphaRef.rgb, 1.0);
	[branch] if (slice != kInvalidSlice)
	{
		// Negative mip bias preserves feathery arching grass tips on distant 3D-baked impostor cards.
		albedoSample = GrassAlbedoAtlas.SampleBias(AnisoWrapSampler, float3(uv, float(slice)), min(SharedData::MipBias - 0.75, -0.5));
	}

	// Coverage-preserving anti-flicker alpha test (Jimenez IGN edge dither) + smooth far-distance dither fade.
	float fade = float((input.SpeciesAndAo >> 24u) & 0xFFu) * (1.0 / 255.0);
	float alphaRef = lerp(0.58, sp.BaseColorAndAlphaRef.w, saturate(fade * 1.5));
	FO4Foliage::ClipLeafAlpha(albedoSample.a, alphaRef, input.Position.xy);

	float3 baseColor = albedoSample.rgb * input.TintAndTip.rgb;
	// Subtle world-space autumn/meadow hue variation matching near-field FO4Foliage.
	float3 absWorld = input.CurrPosAndU.xyz + PosAdjustAndTime.xyz;
	baseColor = FO4Foliage::ApplyWorldAutumnTint(baseColor, absWorld, 0.70);

	// Unified single-source-of-truth root grounding: gently anchor the bottom 25% of each grass tuft
	// into the exact underlying Load-Order terrain macro PBR albedo while keeping tips fresh and lush!
	[branch] if (FO4SharedData::DistantTerrainMacroBounds.z > 0.0)
	{
		float2 macroUV = (absWorld.xy - FO4SharedData::DistantTerrainMacroBounds.xy) * FO4SharedData::DistantTerrainMacroBounds.zw;
		if (all(macroUV > 0.001) && all(macroUV < 0.999)) {
			float3 macroGroundRgb = DistantTerrainMacroAlbedo.Sample(LinearClampSampler, macroUV).rgb;
			float tipBlend = saturate(0.48 + 0.52 * input.TintAndTip.a);
			baseColor = lerp(macroGroundRgb, baseColor, tipBlend);
		}
	}

	// Phase F2 GrassLighting: blend cross-card normals toward world-up in view space for soft uniform meadows.
	float3 nView = normalize(input.ViewNormal);
	if (isFrontFace == 0u)
		nView = -nView;
	float3 upVS = normalize(mul((float3x3)WorldToView, float3(0.0, 0.0, 1.0)));
	float upWeight = (FO4Foliage::IsGrassLightingActive() ? FO4Foliage::GrassNormalUpBlend() : 0.72) * (0.45 + 0.55 * input.TintAndTip.a);
	float3 softN = normalize(lerp(nView, upVS, saturate(upWeight)));
	float3 nHemisphere = normalize(float3(softN.xy, min(softN.z, -0.01)));
	float octZ = sqrt(nHemisphere.z * -8.0 + 8.0);
	output.NormalOct = nHemisphere.xy / octZ.xx + 0.5;

	float rootAo = float((input.SpeciesAndAo >> 16u) & 0xFFu) * (1.0 / 255.0);
	float roughness = max(0.76, FO4Foliage::IsGrassLightingActive() ? FO4Foliage::GrassRoughnessFloor() : 0.76);

	[branch] if (FO4PBR::UseUnifiedAtPixel(input.Position.xy))
	{
		output.Albedo = float4(baseColor, 0.52);  // LayerWeight = foliage subsurface transmission
		output.Material = float4(FO4PBR::EncodeDielectricF0(0.04), 0.0, 0.0, 0.0);
		output.AuxA = float4(roughness, 0.0, rootAo, FO4Foliage::kMaterialClassFoliage);
	}
	else
	{
		output.Albedo = float4(baseColor, 0.52);
		output.Material = float4(0.0, 0.0, 0.0, 0.0);
		output.AuxA = float4(1.0 - roughness, 0.08, 0.0, FO4Foliage::kMaterialClassFoliage);
	}

	output.SpecTint = float4(0.0, 0.0, 0.0, saturate(1.0 - rootAo));

	// Exact camera + wind Motion Vectors (zero DLSS-SR / DLSS-G ghosting!).
	float4 currClip = mul(UnjitteredWorldToClip, float4(input.CurrPosAndU.xyz, 1.0));
	float4 prevClip = mul(PreviousWorldToClip, float4(input.PrevPosAndV.xyz, 1.0));
	float2 currNDC = currClip.xy / currClip.w;
	float2 prevNDC = prevClip.xy / prevClip.w;
	output.MotionVec = (currNDC - prevNDC) * float2(-0.5, 0.5);

	output.ParallaxShadow = float4(1.0, 0.0, 0.0, 1.0);
	output.SssProfile = float4(0.0, 0.0, 0.0, 1.0);
	return output;
}

#endif
