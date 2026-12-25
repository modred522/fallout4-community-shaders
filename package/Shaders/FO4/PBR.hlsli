#ifndef FO4_PBR_HLSLI
#define FO4_PBR_HLSLI

#include "Common/BRDF.hlsli"
#include "Common/Color.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"
#include "FO4/FO4SharedData.hlsli"

namespace FO4PBR
{
	// Unified Metallic-Roughness G-Buffer materialClass codes (strictly disjoint from Hair=1, PipBoy=4,
	// Skin=5, Foliage=253, Eye=254, and legacy=255):
	//   SV_Target0 (Albedo):      rgb = Linear BaseColor, a = layerWeight (0 for DefaultLit)
	//   SV_Target2 (Environment): x = DielectricF0 / 0.16, y = AuxRoughness, z = AuxTint, w = WetPuddleMask [0..1]
	//   SV_Target3 (Material):    x = Roughness [0.04..1], y = Metallic [0..1], z = MaterialAO [0..1], w = materialClass
	static const float kClassDefaultLit = 240.0 / 255.0;
	static const float kClassClearCoat = 241.0 / 255.0;
	static const float kClassFuzz = 242.0 / 255.0;
	static const float kClassSubsurface = 243.0 / 255.0;

	static const uint kFlagUnifiedActive = 1u << 0;
	static const uint kFlagHasJsonOverrides = 1u << 1;
	static const uint kFlagSplitScreen = 1u << 2;
	static const uint kFlagDynamicCubemaps = 1u << 3;
	static const uint kFlagEyeSpecialHandling = 1u << 4;

	static const uint kOverrideFlagUseOrm = 1u << 0;
	static const uint kOverrideFlagOverrideRoughness = 1u << 1;
	static const uint kOverrideFlagOverrideMetallic = 1u << 2;
	static const uint kOverrideFlagOverrideF0 = 1u << 3;
	static const uint kOverrideFlagPackGltfOrm = 1u << 4;
	static const uint kOverrideFlagPackMro = 1u << 5;
	static const uint kOverrideFlagForceVanilla = 1u << 6;

	// PrepassFeatureLane.w disjoint codes (Skin owns 1..2, Foliage owns -2..-1).
	static const float kLaneCodeTruePbrOrm = 16.0;
	static const float kLaneCodeJsonBase = 17.0;

	// Mirrors cs::features::vanilla_pbr::PbrMaterialOverride (64 bytes, ABI-checked in ShaderABIChecks.cpp).
	struct PbrMaterialOverride
	{
		uint Flags;
		uint ShadingModel;
		float RoughnessScale;
		float MetallicScale;

		float DielectricF0;
		float CoatStrength;
		float CoatRoughness;
		float AuxWeight;

		float3 AuxColor;
		float AuxRoughness;

		float AoStrength;
		float ParallaxScale;
		float2 Pad;
	};

#ifdef FO4_PBR_PREPASS
	StructuredBuffer<PbrMaterialOverride> PbrMaterialOverrides : register(t44);
#else
	// Prepass MRT2 (DielectricF0/0.16, AuxRoughness, AuxTint, WetPuddleMask) for light & composite passes.
	Texture2D<float4> EnvironmentGBufferTexture : register(t43);
#endif

	uint Flags()
	{
		return asuint(FO4SharedData::PBRParams0.w);
	}

	bool IsUnifiedActive()
	{
		return (Flags() & kFlagUnifiedActive) != 0u;
	}

	bool HasJsonOverrides()
	{
		return (Flags() & kFlagHasJsonOverrides) != 0u;
	}

	bool HasDynamicCubemaps()
	{
		return (Flags() & kFlagDynamicCubemaps) != 0u;
	}

	uint OverrideCount()
	{
		return asuint(FO4SharedData::PBRParams1.w);
	}

	uint DebugMode()
	{
		return asuint(FO4SharedData::PBRParams1.z);
	}

	float VanillaMetalnessScale()
	{
		return FO4SharedData::PBRParams0.x;
	}

	float RoughnessScale()
	{
		return FO4SharedData::PBRParams0.y;
	}

	float IndirectSpecularScale()
	{
		return FO4SharedData::PBRParams0.z;
	}

	float DefaultDielectricF0()
	{
		return FO4SharedData::PBRParams1.y;
	}

	// Right of divider = Unified PBR, left = legacy VanillaPBR when SplitScreen is enabled.
	bool UseUnifiedAtPixel(float2 a_pixelPos)
	{
		if (!IsUnifiedActive())
			return false;
		if ((Flags() & kFlagSplitScreen) == 0u)
			return true;
		const float splitX = FO4SharedData::PBRParams1.x * SharedData::BufferDim.x * FrameBuffer::DynamicResolutionParams1.x;
		return a_pixelPos.x >= splitX;
	}

	bool IsPBRMaterial(float a_materialClass)
	{
		const float id = a_materialClass * 255.0;
		return id >= 239.5 && id <= 243.5;
	}

	bool IsEye(float a_materialClass)
	{
		return abs(a_materialClass * 255.0 - 254.0) < 0.25;
	}

	bool UseEyeSpecialHandling(float a_materialClass)
	{
		return IsEye(a_materialClass) && (Flags() & kFlagEyeSpecialHandling) != 0u;
	}

	// Dedicated cornea specular lobe (IOR 1.376 -> F0 = 0.027, roughness = 0.10) for character eyes (class 254).
	float3 EvaluateEyeSpecular(float3 a_N, float3 a_V, float3 a_L)
	{
		const float NdotL = saturate(dot(a_N, a_L));
		const float NdotV = saturate(dot(a_N, a_V));
		if (NdotL <= 0.0 || NdotV <= 0.0)
			return 0.0;
		float3 H = a_L + a_V;
		H *= rsqrt(max(dot(H, H), 1e-12));
		const float NdotH = saturate(dot(a_N, H));
		const float VdotH = saturate(dot(a_V, H));
		const float rough = clamp(0.10 * RoughnessScale(), 0.04, 1.0);
		const float3 F0 = 0.027.xxx;
		float3 spec = BRDF::D_GGX(rough, NdotH) *
		              BRDF::Vis_SmithJointApprox(rough, NdotV, NdotL) *
		              BRDF::F_Schlick(F0, 1.0.xxx, VdotH) *
		              BRDF::GGXEnergyCompensation(rough, NdotV, F0);
		return min(max(spec, 0.0), 64.0.xxx) * (NdotL * Math::PI);
	}

	float EncodeDielectricF0(float a_f0)
	{
		return saturate(a_f0 * (1.0 / 0.16));
	}

	float DecodeDielectricF0(float a_encoded)
	{
		return clamp(a_encoded * 0.16, 0.0, 0.16);
	}

	struct Surface
	{
		float3 baseColor;
		float roughness;
		float metallic;
		float materialAO;
		float dielectricF0;
		float layerWeight;
		float auxRoughness;
		float auxTint;
		float materialClass;
	};

	// L0 frontend canonicalizer: maps vanilla FO4 Specular-Gloss (.bgsm + BC5 _s.dds + envmap) into
	// a single Metallic-Roughness space so all downstream lighting, IBL, SSR, Wetness, and GI share one model.
	// Constants grounded in Fallout4 - Materials.ba2 audit (6,559 BGSMs):
	//   - Stock FO4 direct specular uses F0 = 0.20 * specMask -> dielectrics live in specMask <= 0.35 (F0 0.02..0.08).
	//   - Bethesda Substance/Quixel SpecGloss _s.G authors smoothness = 1.0 - Roughness directly.
	//   - Conductors (Power Armor, weapons, chrome, brass) author hasEnvmap=1, high specMask (>0.35), and dark
	//     linear diffuse albedo (<0.35), while keeping warm metal tint in the authored cubemap average hue.
	Surface CanonicalizeVanilla(
		float3 a_baseColor,
		float a_gloss,
		float a_specMask,
		bool a_hasEnvmap,
		float a_envmapScale)
	{
		Surface s;
		const float spec = saturate(a_specMask);
		const float gloss = saturate(a_gloss);

		s.roughness = clamp((1.0 - gloss) * RoughnessScale(), 0.04, 1.0);
		s.dielectricF0 = clamp(0.20 * spec, 0.02, 0.08);
		s.materialAO = 1.0;
		s.layerWeight = 0.0;
		s.auxRoughness = 0.0;
		s.auxTint = 0.0;
		s.materialClass = kClassDefaultLit;

		float metallic = 0.0;
		float3 baseColor = max(a_baseColor, 0.0);
		if (a_hasEnvmap && a_envmapScale > 0.15) {
			// Estimate (validated against Fallout4 - Materials.ba2 concrete/wood/cloth/painted-car/PowerArmor):
			const float envFactor = smoothstep(0.15, 0.85, a_envmapScale);
			const float specFactor = smoothstep(0.35, 0.85, spec);
			const float albedoLum = Color::RGBToLuminance(baseColor);
			const float darkConductorHint = 1.0 - smoothstep(0.28, 0.65, albedoLum);
			metallic = saturate(specFactor * envFactor * lerp(0.35, 1.0, darkConductorHint) * VanillaMetalnessScale());

			if (metallic > 1e-3) {
				// Lift dark SpecGloss conductor diffuse into physical metal F0 (iron ~0.55 .. chrome/aluminum ~0.88)
				// while preserving authored texture chroma (bronze/brass/copper/gold).
				const float targetMetalF0 = clamp(
					lerp(0.45, 0.88, saturate((spec - 0.35) * (1.0 / 0.65))) *
						lerp(0.85, 1.05, saturate((a_envmapScale - 0.5) * 0.5)),
					0.42, 0.92);
				const float3 baseChroma = baseColor / max(albedoLum, 0.04);
				const float chromaTrust = smoothstep(0.02, 0.12, albedoLum);
				const float3 metalTint = lerp(1.0.xxx, clamp(baseChroma, 0.5, 1.6), chromaTrust * 0.65);
				const float3 metalF0 = clamp(targetMetalF0 * metalTint, 0.35, 0.96);
				baseColor = lerp(baseColor, max(baseColor, metalF0), metallic);
			}
		}

		s.baseColor = baseColor;
		s.metallic = metallic;
		return s;
	}

	// L1 zero-JSON direct TruePBR: reads *_orm.dds / *_pbr.dds (R=Roughness, G=Metallic, B=MaterialAO, A=Height->POM).
	Surface DirectTruePBR(float3 a_baseColor, float3 a_ormSample)
	{
		Surface s;
		s.baseColor = max(a_baseColor, 0.0);
		s.roughness = clamp(saturate(a_ormSample.r) * RoughnessScale(), 0.04, 1.0);
		s.metallic = saturate(a_ormSample.g);
		s.materialAO = saturate(a_ormSample.b);
		s.dielectricF0 = DefaultDielectricF0();
		s.layerWeight = 0.0;
		s.auxRoughness = 0.0;
		s.auxTint = 0.0;
		s.materialClass = kClassDefaultLit;
		return s;
	}

#ifdef FO4_PBR_PREPASS
	// Optional per-material POM height multiplier from L2 Sidecar JSON ("parallaxScale": 0 disables POM).
	float GetParallaxScale(float a_laneW)
	{
		if (!HasJsonOverrides() || a_laneW < kLaneCodeJsonBase - 0.5)
			return 1.0;
		const uint slot = uint(round(a_laneW - kLaneCodeJsonBase));
		if (slot >= OverrideCount())
			return 1.0;
		return max(PbrMaterialOverrides[slot].ParallaxScale, 0.0);
	}

	// L2 optional Sidecar JSON override (Data\PBRMaterials\*.json): overrides packing, scales, F0, or shading model.
	Surface ApplyPbrOverride(
		uint a_slot,
		float3 a_baseColor,
		float3 a_materialSample,
		float a_gloss,
		float a_specMask,
		bool a_hasEnvmap,
		float a_envmapScale)
	{
		const uint count = OverrideCount();
		if (!HasJsonOverrides() || count == 0u || a_slot >= count)
			return CanonicalizeVanilla(a_baseColor, a_gloss, a_specMask, a_hasEnvmap, a_envmapScale);

		const PbrMaterialOverride ov = PbrMaterialOverrides[a_slot];
		Surface s;
		const bool useOrm = ((ov.Flags & kOverrideFlagUseOrm) != 0u) && ((ov.Flags & kOverrideFlagForceVanilla) == 0u);
		if (useOrm) {
			float3 packed = a_materialSample;
			if ((ov.Flags & kOverrideFlagPackGltfOrm) != 0u)
				packed = float3(a_materialSample.g, a_materialSample.b, a_materialSample.r);
			else if ((ov.Flags & kOverrideFlagPackMro) != 0u)
				packed = float3(a_materialSample.g, a_materialSample.r, a_materialSample.b);
			s = DirectTruePBR(a_baseColor, packed);
		} else {
			s = CanonicalizeVanilla(a_baseColor, a_gloss, a_specMask, a_hasEnvmap, a_envmapScale);
		}

		if ((ov.Flags & kOverrideFlagOverrideRoughness) != 0u)
			s.roughness = clamp(ov.RoughnessScale, 0.04, 1.0);
		else
			s.roughness = clamp(s.roughness * ov.RoughnessScale, 0.04, 1.0);

		if ((ov.Flags & kOverrideFlagOverrideMetallic) != 0u)
			s.metallic = saturate(ov.MetallicScale);
		else
			s.metallic = saturate(s.metallic * ov.MetallicScale);

		if ((ov.Flags & kOverrideFlagOverrideF0) != 0u)
			s.dielectricF0 = clamp(ov.DielectricF0, 0.0, 0.16);

		s.materialAO = saturate(lerp(1.0, s.materialAO, ov.AoStrength));
		// Phase P1 writes DefaultLit (240); Phase P2 enables ClearCoat (241) / Fuzz (242) / Subsurface (243) lobes.
		s.materialClass = kClassDefaultLit;
		return s;
	}
#endif

	// Disney/Burley 2012 energy-consistent diffuse normalized to FO4 linear light units (DirLightColor already has 1/PI).
	float EvaluateDirectDiffuse(float3 a_N, float3 a_V, float3 a_L, float a_roughness)
	{
		const float NdotL = saturate(dot(a_N, a_L));
		if (NdotL <= 0.0)
			return 0.0;
		const float NdotV = saturate(dot(a_N, a_V));
		float3 H = a_L + a_V;
		H *= rsqrt(max(dot(H, H), 1e-12));
		const float VdotH = saturate(dot(a_V, H));
		const float rough = clamp(a_roughness, 0.04, 1.0);
		const float FD90 = 0.5 + 2.0 * VdotH * VdotH * rough;
		const float oneMinusNV = 1.0 - NdotV;
		const float oneMinusNL = 1.0 - NdotL;
		const float nv2 = oneMinusNV * oneMinusNV;
		const float nl2 = oneMinusNL * oneMinusNL;
		const float FdV = 1.0 + (FD90 - 1.0) * (nv2 * nv2 * oneMinusNV);
		const float FdL = 1.0 + (FD90 - 1.0) * (nl2 * nl2 * oneMinusNL);
		return NdotL * (FdV * FdL);
	}

	// Single unified multi-scattering GGX specular BRDF (Walter 2007 / Heitz 2014 / Turquin 2019).
	// Multiplies by Math::PI to match FO4 linear light units (DirLightColor already divides by PI).
	float3 EvaluateDirectSpecular(
		float3 a_N,
		float3 a_V,
		float3 a_L,
		float a_roughness,
		float a_metallic,
		float3 a_baseColor,
		float a_dielectricF0)
	{
		const float NdotL = saturate(dot(a_N, a_L));
		const float NdotV = saturate(dot(a_N, a_V));
		if (NdotL <= 0.0 || NdotV <= 0.0)
			return 0.0;

		float3 H = a_L + a_V;
		H *= rsqrt(max(dot(H, H), 1e-12));
		const float NdotH = saturate(dot(a_N, H));
		const float VdotH = saturate(dot(a_V, H));

		const float rough = clamp(a_roughness, 0.04, 1.0);
		const float3 F0 = lerp(clamp(a_dielectricF0, 0.0, 0.16).xxx, max(a_baseColor, 0.0), saturate(a_metallic));

		float3 spec = BRDF::D_GGX(rough, NdotH) *
		              BRDF::Vis_SmithJointApprox(rough, NdotV, NdotL) *
		              BRDF::F_Schlick(F0, 1.0.xxx, VdotH) *
		              BRDF::GGXEnergyCompensation(rough, NdotV, F0);
		// Guard against NaN/Inf/extreme grazing singularities without distorting physical conductor highlights.
		spec = min(max(spec, 0.0), 64.0.xxx);
		return spec * (NdotL * Math::PI);
	}

	// Multi-scattering Split-Sum EnvBRDF (Karis 2014 / Lazarov 2013 + Fdez-Aguera 2019 energy conservation).
	float3 EvaluateEnvBRDF(float a_roughness, float a_NdotV, float3 a_F0)
	{
		const float rough = clamp(a_roughness, 0.04, 1.0);
		const float2 ab = BRDF::EnvBRDF(rough, saturate(a_NdotV));
		const float3 FssEss = a_F0 * ab.x + ab.y;
		const float Ess = saturate(ab.x + ab.y);
		const float Ems = 1.0 - Ess;
		const float3 Favg = a_F0 + (1.0 - a_F0) * (1.0 / 21.0);
		const float3 Fms = FssEss * Favg / max(1.0 - Ems * Favg, 1e-4);
		return saturate(FssEss + Fms * Ems);
	}

	// Color-coded visualization for pbr-model debug view.
	float3 DebugClassColor(float a_materialClass)
	{
		const float id = a_materialClass * 255.0;
		if (abs(id - 240.0) < 0.5)
			return float3(0.15, 0.78, 0.28);  // PBR_DefaultLit (green)
		if (abs(id - 241.0) < 0.5)
			return float3(0.18, 0.50, 0.95);  // PBR_ClearCoat (blue)
		if (abs(id - 242.0) < 0.5)
			return float3(0.85, 0.25, 0.85);  // PBR_Fuzz (magenta)
		if (abs(id - 243.0) < 0.5)
			return float3(0.95, 0.52, 0.12);  // PBR_Subsurface (orange)
		if (abs(id - 253.0) < 0.5)
			return float3(0.55, 0.95, 0.15);  // Foliage (lime)
		if (abs(id - 254.0) < 0.5)
			return float3(0.95, 0.95, 0.95);  // Eye (white)
		if (abs(id - 5.0) < 0.5)
			return float3(0.95, 0.68, 0.55);  // Skin (peach)
		if (abs(id - 1.0) < 0.5)
			return float3(0.95, 0.88, 0.20);  // Hair (yellow)
		if (abs(id - 4.0) < 0.5)
			return float3(0.10, 0.90, 0.85);  // PipBoy (cyan)
		return float3(0.85, 0.18, 0.18);      // Legacy 255 (red)
	}
}

#endif
