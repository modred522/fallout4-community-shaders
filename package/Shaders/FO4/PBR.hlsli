#ifndef FO4_PBR_HLSLI
#define FO4_PBR_HLSLI

#include "Common/BRDF.hlsli"
#include "Common/Color.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/Shading.hlsli"
#include "Common/SharedData.hlsli"
#include "FO4/FO4ShaderData.hlsli"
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
	static const uint kFlagShadingModels = 1u << 5;

	static const uint kOverrideFlagUseOrm = 1u << 0;
	static const uint kOverrideFlagOverrideRoughness = 1u << 1;
	static const uint kOverrideFlagOverrideMetallic = 1u << 2;
	static const uint kOverrideFlagOverrideF0 = 1u << 3;
	static const uint kOverrideFlagPackGltfOrm = 1u << 4;
	static const uint kOverrideFlagPackMro = 1u << 5;
	static const uint kOverrideFlagForceVanilla = 1u << 6;

	// PrepassFeatureLane.w disjoint codes (Skin owns 1..2, Foliage owns -2..-1).
	static const float kLaneCodeVanillaDielectric = 15.0;
	static const float kLaneCodeTruePbrOrm = 16.0;
	static const float kLaneCodeJsonBase = 17.0;
	static const float kLaneCodeJsonOrmBase = 65536.0;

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

	bool AreShadingModelsActive()
	{
		return (Flags() & kFlagShadingModels) != 0u;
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

	bool IsClearCoat(float a_materialClass)
	{
		return abs(a_materialClass * 255.0 - 241.0) < 0.5;
	}

	bool IsFuzz(float a_materialClass)
	{
		return abs(a_materialClass * 255.0 - 242.0) < 0.5;
	}

	bool IsSubsurface(float a_materialClass)
	{
		return abs(a_materialClass * 255.0 - 243.0) < 0.5;
	}

	bool IsAdvancedShadingModel(float a_materialClass)
	{
		const float id = a_materialClass * 255.0;
		return id >= 240.5 && id <= 243.5;
	}

	// Bit-exact 16-bit packing for Fuzz/Subsurface AuxColor (perceptual sqrt 4-4-4 RGB = 4,096 colors) +
	// AuxRoughness/Wrap (4-bit = 16 steps in [0.05..1.0]) into SV_Target2.yz (R8G8B8A8_UNORM, point .Load).
	float2 PackAuxColorAndRoughness(float3 a_linearColor, float a_roughness)
	{
		const float3 s = sqrt(saturate(a_linearColor));
		const uint r4 = min(uint(round(s.r * 15.0)), 15u);
		const uint g4 = min(uint(round(s.g * 15.0)), 15u);
		const uint b4 = min(uint(round(s.b * 15.0)), 15u);
		const uint a4 = min(uint(round(saturate((a_roughness - 0.05) * (1.0 / 0.95)) * 15.0)), 15u);
		return float2(float((r4 << 4u) | g4) * (1.0 / 255.0), float((b4 << 4u) | a4) * (1.0 / 255.0));
	}

	void UnpackAuxColorAndRoughness(float2 a_yz, out float3 a_linearColor, out float a_roughness)
	{
		const uint rg = uint(round(saturate(a_yz.x) * 255.0));
		const uint ba = uint(round(saturate(a_yz.y) * 255.0));
		const float3 s = float3(float((rg >> 4u) & 15u), float(rg & 15u), float((ba >> 4u) & 15u)) * (1.0 / 15.0);
		a_linearColor = s * s;
		a_roughness = lerp(0.05, 1.0, float(ba & 15u) * (1.0 / 15.0));
	}

	// OpenPBR / Zeltner et al. 2022 ("Practical Multiple-Scattering Sheen Using Linearly Transformed Cosines"):
	// MaterialX rational fit matching vendor/community-shaders-shared/package/Shaders/Common/PBRMath.hlsli.
	float FuzzDirectionalAlbedo(float a_NdotV, float a_roughness)
	{
		const float r = clamp(a_roughness, 0.05, 1.0);
		const float s = r * (0.0206607 + 1.58491 * r) / (0.0379424 + r * (1.32227 + r));
		const float m = r * (-0.193854 + r * (-1.14885 + r * (1.7932 - 0.95943 * r * r))) / (0.046391 + r);
		const float o = r * (0.000654023 + (-0.0207818 + 0.119681 * r) * r) / (1.26264 + r * (-1.92021 + r));
		const float d = (saturate(a_NdotV) - m) / s;
		return saturate(exp(-0.5 * d * d) / (s * sqrt(Math::TAU)) + o);
	}

	float EvaluateFuzzLobe(float3 a_N, float3 a_V, float3 a_L, float a_NdotV, float a_roughness)
	{
		const float r = clamp(a_roughness, 0.05, 1.0);
		const float nv = max(saturate(a_NdotV), 1e-4);
		float3 X = a_V - a_N * nv;
		const float lenSq = dot(X, X);
		X = lenSq > 1e-8 ? X * rsqrt(lenSq) : normalize(abs(a_N.z) < 0.999 ? cross(float3(0.0, 0.0, 1.0), a_N) : float3(1.0, 0.0, 0.0));
		const float3 Y = cross(a_N, X);

		const float aInv = (2.58126 * nv + 0.813703 * r) * r / (1.0 + 0.310327 * nv * nv + 2.60994 * nv * r);
		const float bInv = sqrt(1.0 - nv) * (r - 1.0) * r * r * r /
		                   (0.0000254053 + 1.71228 * nv - 1.71506 * nv * r + 1.34174 * r * r);
		const float3 w = float3(dot(a_L, X), dot(a_L, Y), dot(a_L, a_N));
		const float3 wo = float3(aInv * w.x + bInv * w.z, aInv * w.y, w.z);
		const float denom = max(dot(wo, wo), 1e-8);
		const float scale = aInv / denom;
		return max(wo.z, 0.0) * Math::INV_PI * scale * scale;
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
	//   - Bethesda / Substance SpecGloss _s.G authors smoothness = 1.0 - Roughness directly.
	//   - Conductors (Power Armor, weapons, chrome, brass) author hasEnvmap=1, high specMask (>0.35), and dark
	//     linear diffuse albedo (<0.35), while keeping warm metal tint in the authored cubemap average hue.
	Surface CanonicalizeVanilla(
		float3 a_baseColor,
		float a_gloss,
		float a_specMask,
		bool a_hasEnvmap,
		float a_envmapScale,
		bool a_allowConductor = true,
		float a_rawSpecMask = -1.0)
	{
		Surface s;
		const float spec = saturate(a_specMask);
		const float gloss = saturate(a_gloss);

		// FO4 vanilla _s.G authors Blinn-Phong gloss (n = exp2(10*g + 1), max n = 2048 -> GGX r = 0.177).
		// Keep linear (1 - gloss) on matte surfaces (g <= 0.70) and smoothly respect the physical Blinn-Phong
		// GGX equivalence floor at high gloss (matching DFComposite.hlsl & RtCommon.hlsli) so 8-bit BC5 normal
		// maps on satin appliances/metals never collapse to an unphysical 0.04 mirror lobe.
		const float rLin = 1.0 - gloss;
		const float rBp = pow(2.0 / (exp2(10.0 * gloss + 1.0) + 2.0), 0.25);
		const float rH = max(0.06 - abs(rLin - rBp), 0.0) * (1.0 / 0.06);
		const float baseRoughness = max(rLin, rBp) + rH * rH * 0.015;
		s.roughness = clamp(baseRoughness * RoughnessScale(), 0.04, 1.0);
		s.dielectricF0 = clamp(0.20 * spec, 0.02, 0.08);
		s.materialAO = 1.0;
		s.layerWeight = 0.0;
		s.auxRoughness = 0.0;
		s.auxTint = 0.0;
		s.materialClass = kClassDefaultLit;

		float metallic = 0.0;
		float3 baseColor = max(a_baseColor, 0.0);
		if (a_allowConductor && a_hasEnvmap && a_envmapScale > 0.15) {
			// Grounded in full Fallout4 - Materials.ba2 + Textures*.ba2 audit (6,616 BGSMs):
			// SpecGloss conductors (Power Armor linLum 0.04..0.10, weapons/steel/chrome < 0.24) author dark diffuse;
			// bright glazed dielectrics (porcelain toilets 0.52..0.78, tiles, white lacquer) must drop cleanly to 0.
			// Phase PBR-L0b: Bethesda's chrome/copper/brass metals (HandyArmorPrewar, MetalTemplate_Chrome,
			// MetalArmorAlloyed, Laser/Cryo copper & brass) author high envScale (2.0..10.0) with low specMult (0.10..0.35)
			// to prevent needle-sharp Blinn-Phong hotspots while keeping metalness in raw _s.R; recover it when envScale > 1.5.
			const float envFactor = smoothstep(0.15, 0.85, a_envmapScale);
			const float highEnvLift = smoothstep(1.5, 2.8, a_envmapScale);
			const float envChromeBoost = lerp(1.0, 1.35, smoothstep(2.5, 6.0, a_envmapScale));
			const float rawSpec = (a_rawSpecMask >= 0.0) ? saturate(a_rawSpecMask) : spec;
			const float conductorSpec = max(spec, saturate(rawSpec * envChromeBoost) * highEnvLift);
			const float specFactor = smoothstep(0.35, 0.85, conductorSpec);
			const float albedoLum = Color::RGBToLuminance(baseColor);
			const float darkConductorHint = 1.0 - smoothstep(0.24, 0.54, albedoLum);
			// Physical bare-metal chromaticity gate (Real-Time Rendering 4th Ed. §9.5 / Palik):
			// Real bare conductors (Fe/Cr/Al/steel/Cu/brass/bronze/Au) are achromatic or warm (R >= G >= B);
			// glossy surfaces with strong cool/green/cyan/blue paint chroma (e.g. Pre-war Lustron mint-enamel
			// house panels, painted cars, Vault-Tec blue trim, glazed tiles) are coated dielectrics, not raw metal.
			// Dark blued gunmetal stays unaffected because coolExcess < 0.04.
			const float maxChannel = max(baseColor.r, max(baseColor.g, baseColor.b));
			const float coolExcess = max(baseColor.g, baseColor.b) - baseColor.r;
			const float coolRatio = coolExcess / max(maxChannel, 0.04);
			const float bareMetalChromaGate = 1.0 - smoothstep(0.14, 0.32, coolRatio) * smoothstep(0.04, 0.11, coolExcess);
			metallic = saturate(specFactor * envFactor * darkConductorHint * bareMetalChromaGate * VanillaMetalnessScale());

			if (metallic > 1e-3) {
				// Lift dark SpecGloss conductor diffuse into physical metal F0 (iron ~0.55 .. chrome/aluminum ~0.88)
				// while preserving authored texture chroma (bronze/brass/copper/gold).
				const float targetMetalF0 = clamp(
					lerp(0.45, 0.88, saturate((conductorSpec - 0.35) * (1.0 / 0.65))) *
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
	// When Phase P2 shading models are enabled and native .bgsm SubsurfaceLighting (SpecularParam.z > 0.01) is set,
	// automatically promotes to PBR_Subsurface (243) without requiring a sidecar JSON.
	Surface DirectTruePBR(float3 a_baseColor, float3 a_ormSample, float a_subsurfaceRolloff = 0.0)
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
		if (AreShadingModelsActive() && a_subsurfaceRolloff > 0.01) {
			s.materialClass = kClassSubsurface;
			s.layerWeight = saturate(a_subsurfaceRolloff);
			const float2 packed = PackAuxColorAndRoughness(saturate(s.baseColor), 0.5);
			s.auxRoughness = packed.x;
			s.auxTint = packed.y;
		}
		return s;
	}

	// L2 optional Sidecar JSON override (Data\PBRMaterials\*.json): overrides packing, scales, F0, or shading model.
	// Automatically inherits L1 ORM packing when a_isDirectOrm is true unless JSON forces "packing": "vanilla".
	// Shared by the deferred prepass and the translucent surfaces (FO4/Translucency.hlsli).
	Surface ApplyOverride(
		PbrMaterialOverride ov,
		bool a_isDirectOrm,
		float3 a_baseColor,
		float3 a_materialSample,
		float a_gloss,
		float a_specMask,
		bool a_hasEnvmap,
		float a_envmapScale)
	{
		Surface s;
		const bool useOrm = (a_isDirectOrm || (ov.Flags & kOverrideFlagUseOrm) != 0u) && ((ov.Flags & kOverrideFlagForceVanilla) == 0u);
		if (useOrm) {
			float3 packed = a_materialSample;
			if ((ov.Flags & kOverrideFlagPackGltfOrm) != 0u)
				packed = float3(a_materialSample.g, a_materialSample.b, a_materialSample.r);
			else if ((ov.Flags & kOverrideFlagPackMro) != 0u)
				packed = float3(a_materialSample.g, a_materialSample.r, a_materialSample.b);
			s = DirectTruePBR(a_baseColor, packed);
		} else {
			s = CanonicalizeVanilla(a_baseColor, a_gloss, a_specMask, a_hasEnvmap, a_envmapScale, true, a_hasEnvmap ? a_materialSample.x : -1.0);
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
		s.materialClass = kClassDefaultLit;
		if (AreShadingModelsActive()) {
			if (ov.ShadingModel == 1u && ov.CoatStrength > 1e-3) {
				s.materialClass = kClassClearCoat;
				s.layerWeight = saturate(ov.CoatStrength);
				s.auxRoughness = clamp(ov.CoatRoughness * RoughnessScale(), 0.04, 1.0);
				s.auxTint = 0.0;
			} else if (ov.ShadingModel == 2u && ov.AuxWeight > 1e-3) {
				s.materialClass = kClassFuzz;
				s.layerWeight = saturate(ov.AuxWeight);
				const float2 packed = PackAuxColorAndRoughness(ov.AuxColor, clamp(ov.AuxRoughness, 0.05, 1.0));
				s.auxRoughness = packed.x;
				s.auxTint = packed.y;
			} else if (ov.ShadingModel == 3u && ov.AuxWeight > 1e-3) {
				s.materialClass = kClassSubsurface;
				s.layerWeight = saturate(ov.AuxWeight);
				const float2 packed = PackAuxColorAndRoughness(ov.AuxColor, clamp(ov.AuxRoughness, 0.05, 1.0));
				s.auxRoughness = packed.x;
				s.auxTint = packed.y;
			}
		}
		return s;
	}

#ifdef FO4_PBR_PREPASS
	// Geometric + normal-map specular antialiasing (Kaplanyan 2016 / Tokuyoshi & Kaplanyan 2019,
	// matching UE 5.6 NormalCurvatureToRoughness & FO4 SkinMicro::SpecularAA).
	// ComputeNormalVariance must be called in uniform pixel-shader control flow (outside [branch]).
	float ComputeNormalVariance(float3 a_normalVS)
	{
		const float3 dndx = ddx(a_normalVS);
		const float3 dndy = ddy(a_normalVS);
		return min(0.5 * (dot(dndx, dndx) + dot(dndy, dndy)), 0.18);
	}

	float ApplySpecularAA(float a_roughness, float a_kernelRoughness2)
	{
		const float alpha = a_roughness * a_roughness;
		const float filteredAlpha2 = saturate(alpha * alpha + a_kernelRoughness2);
		return clamp(sqrt(sqrt(filteredAlpha2)), 0.04, 1.0);
	}

	// Optional per-material POM height multiplier from L2 Sidecar JSON ("parallaxScale": 0 disables POM).
	float GetParallaxScale(float a_laneW)
	{
		if (!HasJsonOverrides() || a_laneW < kLaneCodeJsonBase - 0.5)
			return 1.0;
		const uint slot = (a_laneW >= kLaneCodeJsonOrmBase - 0.5) ? uint(round(a_laneW - kLaneCodeJsonOrmBase)) : uint(round(a_laneW - kLaneCodeJsonBase));
		if (slot >= OverrideCount())
			return 1.0;
		return max(PbrMaterialOverrides[slot].ParallaxScale, 0.0);
	}

	Surface ApplyPbrOverride(
		uint a_slot,
		bool a_isDirectOrm,
		float3 a_baseColor,
		float3 a_materialSample,
		float a_gloss,
		float a_specMask,
		bool a_hasEnvmap,
		float a_envmapScale)
	{
		const uint count = OverrideCount();
		if (!HasJsonOverrides() || count == 0u || a_slot >= count) {
			if (a_isDirectOrm)
				return DirectTruePBR(a_baseColor, a_materialSample);
			return CanonicalizeVanilla(a_baseColor, a_gloss, a_specMask, a_hasEnvmap, a_envmapScale, true, a_hasEnvmap ? a_materialSample.x : -1.0);
		}
		return ApplyOverride(PbrMaterialOverrides[a_slot], a_isDirectOrm, a_baseColor, a_materialSample, a_gloss, a_specMask, a_hasEnvmap, a_envmapScale);
	}

	// Phase P3 Terrain PBR: decodes a single landscape layer (L0 vanilla BC5, L1 *_orm.dds, or L2 JSON sidecar)
	// before weighted blending so L0 and L1/L2 layers on the same terrain quad never corrupt each other's roughness/metallic/AO.
	// Note: FO4 vanilla landscape _s.dds stores .x = SpecularMask and .y = Gloss (see DFPrepass.hlsl auxRoughness = landMaterial.y).
	Surface EvaluateTerrainLayer(float a_layerCode, float3 a_baseColor, float4 a_matSample)
	{
		[branch] if (a_layerCode >= kLaneCodeJsonBase - 0.5)
		{
			const bool isJsonOrm = (a_layerCode >= kLaneCodeJsonOrmBase - 0.5);
			const uint ovSlot = isJsonOrm ? uint(round(a_layerCode - kLaneCodeJsonOrmBase)) : uint(round(a_layerCode - kLaneCodeJsonBase));
			return ApplyPbrOverride(ovSlot, isJsonOrm, a_baseColor, a_matSample.xyz, a_matSample.y, a_matSample.x, false, 0.0);
		}
		[branch] if (a_layerCode >= kLaneCodeTruePbrOrm - 0.5)
		{
			return DirectTruePBR(a_baseColor, a_matSample.xyz, 0.0);
		}
		Surface s = CanonicalizeVanilla(a_baseColor, a_matSample.y, a_matSample.x, false, 0.0, false);
		// L0 natural terrain physical constraint (sand, dirt, soil, coastal ripples):
		// vanilla landscape _s.dds often authors gloss 0.65..0.75 & spec 0.35..0.45 for wet-looking sand ripples,
		// which collapses into plasticky roughness ~0.28 & F0 ~0.08 in sunny clear weather. Keep natural dry terrain
		// roughness >= 0.48 and mineral dielectric F0 <= 0.038 (rain wetness overrides G-Buffer downstream cleanly).
		s.roughness = clamp(lerp(0.48, 1.0, s.roughness), 0.48, 1.0);
		s.dielectricF0 = min(s.dielectricF0, 0.038);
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

	// Phase P2 unified direct diffuse factor (energy-conserving attenuation under ClearCoat / Fuzz / Subsurface).
	float EvaluateDirectDiffuseEx(float3 a_N, float3 a_V, float3 a_L, float4 a_matSample, float4 a_albedoSample, float4 a_envSample)
	{
		const float baseDiff = EvaluateDirectDiffuse(a_N, a_V, a_L, a_matSample.x);
		if (!IsAdvancedShadingModel(a_matSample.w) || baseDiff <= 0.0)
			return baseDiff;

		const float NdotV = saturate(dot(a_N, a_V));
		[branch] if (IsClearCoat(a_matSample.w))
		{
			// UE 5.7 ShadingModels.ush::ClearCoatBxDF dual-pass Fresnel (polyurethane F0 = 0.04).
			float3 H = a_L + a_V;
			H *= rsqrt(max(dot(H, H), 1e-12));
			const float VdotH = saturate(dot(a_V, H));
			const float F_coat = BRDF::F_Schlick(0.04.xxx, 1.0.xxx, VdotH).x;
			const float coatAtten = lerp(1.0, (1.0 - F_coat) * (1.0 - F_coat), saturate(a_albedoSample.w));
			return baseDiff * coatAtten;
		}
		[branch] if (IsFuzz(a_matSample.w))
		{
			float3 fuzzColor;
			float fuzzRough;
			UnpackAuxColorAndRoughness(a_envSample.yz, fuzzColor, fuzzRough);
			const float NdotL = saturate(dot(a_N, a_L));
			const float fuzzAlbedo = saturate(saturate(a_albedoSample.w) * max(FuzzDirectionalAlbedo(NdotV, fuzzRough), FuzzDirectionalAlbedo(NdotL, fuzzRough)));
			return baseDiff * saturate(1.0 - fuzzAlbedo);
		}
		// Subsurface (243): slight front diffuse reduction to preserve energy with wrapped terminator scatter.
		return baseDiff * (1.0 - 0.12 * saturate(a_albedoSample.w));
	}

	// Phase P2 unified direct specular BRDF (DefaultLit + UE 5.7 ClearCoat + OpenPBR/Zeltner 2022 Fuzz LTC).
	float3 EvaluateDirectSpecularEx(float3 a_N, float3 a_V, float3 a_L, float4 a_matSample, float4 a_albedoSample, float4 a_envSample)
	{
		const float dielectricF0 = DecodeDielectricF0(a_envSample.x);
		const float3 baseSpec = EvaluateDirectSpecular(a_N, a_V, a_L, a_matSample.x, a_matSample.y, a_albedoSample.rgb, dielectricF0);
		if (!IsAdvancedShadingModel(a_matSample.w))
			return baseSpec;

		const float NdotL = saturate(dot(a_N, a_L));
		const float NdotV = saturate(dot(a_N, a_V));
		if (NdotL <= 0.0 || NdotV <= 0.0)
			return baseSpec;

		[branch] if (IsClearCoat(a_matSample.w))
		{
			// UE 5.7 ShadingModels.ush::ClearCoatBxDF: top polyurethane lobe (IOR 1.5 -> F0 = 0.04) over attenuated substrate.
			const float coat = saturate(a_albedoSample.w);
			const float coatRough = clamp(a_envSample.y, 0.04, 1.0);
			float3 H = a_L + a_V;
			H *= rsqrt(max(dot(H, H), 1e-12));
			const float NdotH = saturate(dot(a_N, H));
			const float VdotH = saturate(dot(a_V, H));
			const float3 F_coat = BRDF::F_Schlick(0.04.xxx, 1.0.xxx, VdotH);
			const float coatAtten = lerp(1.0, (1.0 - F_coat.x) * (1.0 - F_coat.x), coat);
			float3 coatSpec = BRDF::D_GGX(coatRough, NdotH) *
			                  BRDF::Vis_SmithJointApprox(coatRough, NdotV, NdotL) *
			                  F_coat *
			                  BRDF::GGXEnergyCompensation(coatRough, NdotV, 0.04.xxx);
			coatSpec = min(max(coatSpec, 0.0), 64.0.xxx) * (coat * NdotL * Math::PI);
			return baseSpec * coatAtten + coatSpec;
		}
		[branch] if (IsFuzz(a_matSample.w))
		{
			// OpenPBR / Zeltner 2022 LTC multiple-scattering sheen over attenuated substrate.
			float3 fuzzColor;
			float fuzzRough;
			UnpackAuxColorAndRoughness(a_envSample.yz, fuzzColor, fuzzRough);
			const float fuzzWeight = saturate(a_albedoSample.w);
			const float fuzzAlbedo = saturate(fuzzWeight * FuzzDirectionalAlbedo(NdotV, fuzzRough));
			const float throughput = saturate(1.0 - fuzzAlbedo);
			const float fuzzLobe = EvaluateFuzzLobe(a_N, a_V, a_L, NdotV, fuzzRough);
			const float3 fuzzSpec = min(fuzzColor * fuzzAlbedo * (fuzzLobe * Math::PI), 16.0.xxx);
			return baseSpec * throughput + fuzzSpec;
		}
		return baseSpec;
	}

	// UE 5.7 ShadingModels.ush::SubsurfaceBxDF chromatic wrapped terminator + forward backlit in-scatter (FO4 linear light units).
	// Added to specular accumulator so exact RGB SubsurfaceColor is preserved independently of BaseColor.
	float3 EvaluateSubsurfaceTransmission(
		float3 a_lightColor,
		float3 a_N,
		float3 a_V,
		float3 a_L,
		float4 a_matSample,
		float4 a_albedoSample,
		float4 a_envSample)
	{
		const float thickness = saturate(a_albedoSample.w);
		if (thickness <= 1e-3)
			return 0.0;
		float3 sssColor;
		float sssWrap;
		UnpackAuxColorAndRoughness(a_envSample.yz, sssColor, sssWrap);
		const float NdotL = dot(a_N, a_L);
		const float NdotV = saturate(dot(a_N, a_V));
		const float materialAO = saturate(a_matSample.z);

		// Chromatic wrap excess across the shadow terminator only (zero neon washout on directly lit front face).
		const float w = lerp(0.35, 0.90, sssWrap);
		const float wrapped = pow(saturate((NdotL + w) / (1.0 + w)), 1.6);
		const float terminator = max(wrapped - saturate(NdotL), 0.0) * (0.48 / (1.0 + 0.35 * w));

		// Forward view-dependent backlit glow (UE 5.7 ShadingModels.ush L731 + thin-edge silhouette boost).
		const float backDot = saturate(dot(a_L, -a_V));
		const float forwardCore = pow(backDot, 8.0) * 1.15 + pow(backDot, 3.0) * 0.24;
		const float edgeThin = lerp(0.42, 1.35, pow(1.0 - NdotV, 1.5));
		const float inScatter = forwardCore * edgeThin * saturate(0.25 + 0.75 * saturate(-NdotL * 0.5 + 0.5));

		// Beer-Lambert hue-shifted transmission tint (rich deeper hue at terminator, luminous emerald/warm core when backlit).
		const float3 deepTint = sssColor * sssColor;
		const float3 transmittedColor = lerp(deepTint, sssColor, saturate(0.25 + 0.75 * saturate(inScatter)));
		return a_lightColor * transmittedColor * (terminator * materialAO + inScatter) * thickness;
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

	// Indirect specular of one surface, given as its G-buffer texels: split-sum GGX base plus the shading model's own lobe.
	// Shared by the deferred composite and the translucent surfaces.
	//   a_reflection  live environment along the mirror ray at the top layer's roughness
	//   a_secondary   the same ray at the roughness below a coat, or at the fibers' breadth
	//   a_ssr         premultiplied screen-space hit and its confidence; 0 where none is traced
	float3 EvaluateIndirectSpecular(
		float4 a_albedo,
		float4 a_mat,
		float4 a_env,
		float3 a_normalWS,
		float a_ndotv,
		float3 a_reflection,
		float3 a_secondary,
		float a_nativeAO,
		float a_ssgiVis,
		float4 a_ssr)
	{
		const float3 baseColor = max(a_albedo.rgb, 0.0);
		const float roughness = clamp(a_mat.x, 0.04, 1.0);
		const float metallic = saturate(a_mat.y);
		const float materialAO = saturate(a_mat.z);
		const float dielectricF0 = DecodeDielectricF0(a_env.x);

		const float3 F0 = lerp(dielectricF0.xxx, baseColor, metallic);
		const float3 envBRDF = EvaluateEnvBRDF(roughness, a_ndotv, F0);
		const float ssrConf = saturate(a_ssr.w);
		const float combinedAO = saturate(a_nativeAO * a_ssgiVis * materialAO);
		const float specAO = SpecularAOLagarde(a_ndotv, combinedAO, roughness);
		const float3 baseIbl = envBRDF * (max(a_reflection, 0.0) * specAO * (1.0 - ssrConf) + max(0.0, a_ssr.rgb));

		[branch] if (!IsAdvancedShadingModel(a_mat.w)) return baseIbl * IndirectSpecularScale();

		[branch] if (IsClearCoat(a_mat.w))
		{
			const float coat = saturate(a_albedo.w);
			const float coatRough = clamp(a_env.y, 0.04, 1.0);
			const float3 coatEnvBRDF = coat * EvaluateEnvBRDF(coatRough, a_ndotv, 0.04.xxx);
			const float coatSpecAO = SpecularAOLagarde(a_ndotv, combinedAO, coatRough);
			const float3 coatIbl = coatEnvBRDF * (max(a_reflection, 0.0) * coatSpecAO * (1.0 - ssrConf) + max(0.0, a_ssr.rgb));
			const float baseAtten = saturate(1.0 - coatEnvBRDF.x);
			const float3 underIbl = baseAtten * envBRDF * a_secondary * specAO;
			return (underIbl + coatIbl) * IndirectSpecularScale();
		}
		[branch] if (IsFuzz(a_mat.w))
		{
			float3 fuzzColor;
			float fuzzRough;
			UnpackAuxColorAndRoughness(a_env.yz, fuzzColor, fuzzRough);
			const float fuzzAlbedo = saturate(saturate(a_albedo.w) * FuzzDirectionalAlbedo(a_ndotv, fuzzRough));
			const float throughput = saturate(1.0 - fuzzAlbedo);
			const float fuzzSpecAO = SpecularAOLagarde(a_ndotv, combinedAO, max(fuzzRough, 0.65));
			const float3 fuzzIbl = fuzzColor * fuzzAlbedo * a_secondary * fuzzSpecAO;
			return (baseIbl * throughput + fuzzIbl) * IndirectSpecularScale();
		}
		// Subsurface (243): standard Split-Sum specular IBL + subtle edge-weighted backlit ambient subsurface wrap.
		float3 sssColor;
		float sssWrap;
		UnpackAuxColorAndRoughness(a_env.yz, sssColor, sssWrap);
		const float thickness = saturate(a_albedo.w);
		const float3 ambientBack = FO4SharedData::GetAmbientLinear(-a_normalWS);
		const float edgeWeight = lerp(0.18, 1.0, pow(1.0 - saturate(a_ndotv), 1.5));
		const float3 sssAmbient = (sssColor * sssColor) * (0.045 * thickness * edgeWeight) * ambientBack * saturate(a_nativeAO * materialAO);
		return baseIbl * IndirectSpecularScale() + sssAmbient;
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
