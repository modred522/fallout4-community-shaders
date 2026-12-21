// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_PHYSICAL_WATER_HLSLI
#define FO4_WATER_EFFECTS_PHYSICAL_WATER_HLSLI

// Stage W1: Physical Water Optics based on UE 5.6 Single Layer Water (SingleLayerWaterShading.ush),
// Schlick Fresnel for liquid water (n = 1.333, F0 = 0.0204), height-correlated GGX with Karis (2013)
// spherical area-light conservation + Toksvig (2005) / Kaplanyan (2016) normal-variance specular AA,
// and Beer-Lambert exponential absorption + closed-form single in-scattering lit solely by the
// physical Atmosphere sun/moon + upper-hemisphere sky ambient (and interior linear ambient indoors).

#include "FO4/FO4ShaderData.hlsli"
#include "FO4/WaterEffects/WaterSharedResources.hlsli"

namespace PhysicalWater
{
	static const float kPi = 3.14159265;
	// Liquid water IOR n = 1.333 -> F0 = ((n - 1) / (n + 1))^2 = 0.020408 (Mobley 1994).
	static const float kWaterF0 = 0.0204;
	// FO4 world units to meters (1 m = 70 FO4 units; matches WaterFlags::kUnitsToMeters).
	static const float kUnitsToMeters = WaterFlags::kUnitsToMeters;
	// Calm indoor/sheltered liquid water capillary base roughness (Cox & Munk 1954 zero-wind residual;
	// outdoors broadened physically by 10 m wind speed via FO4SharedData::WeatherWindState + Toksvig AA).
	static const float kBaseRoughnessCalm = 0.06;
	// Moon angular half-radius in radians (~0.26 deg; sun radius comes from Atmosphere::Frame.sunRadius).
	static const float kMoonAngularRadius = 0.00454;

	bool IsEnabled()
	{
		return WaterFlags::IsPhysicalWaterEnabled();
	}

	struct OpticalParams
	{
		float3 extinction;        // sigma_t = sigma_s + sigma_a (m^-1)
		float3 scatterAlbedo;     // single-scattering albedo sigma_s / sigma_t in [0, 1] (UE 5.7 SLW)
		float3 emissiveRadiance;  // volumetric radioluminescence for Cherenkov / Quantum fluids (0 on all normal waters)
		float phaseG;             // SchlickPhase anisotropy g (MI_EasyWaterscape_01: 0.75 ocean, 0.55 inland)
		float maxDepthM;          // characteristic WATR depth (m)
		float oceanMask;          // 1 = open deep ocean, 0 = creek/marsh/interior
	};

	// Derive UE 5.7 SingleLayerWaterShading.ush optical parameters from FO4 WATR PerMaterial constants,
	// aligning open deep ocean (Fallout4.esm ExtOceanWater 0x18: maxDepth=42.96 m, silt=0.663) strictly to
	// MI_EasyWaterscape_01:
	//   sigma_s = (0.022786, 0.21875, 0.177091) * 0.3 = (0.00684, 0.0656, 0.0531) m^-1
	//   sigma_a = (0.61, 0.185, 0.067) m^-1
	//   -> Albedo = sigma_s / (sigma_s + sigma_a) = (0.0111, 0.2618, 0.4423), PhaseG = 0.75
	// while preserving all inland creeks (6.7 m, silt=0.85), Charles River (6.2 m, silt=1.0),
	// marshes (3.6-10.9 m, silt=1.0), irradiated, blood, Quantum, and interior pool identities.
	OpticalParams DeriveOpticalParams(
		float3 a_deepColor,
		float3 a_shallowColor,
		float a_siltAmount,
		float a_maxDepthUnits,
		bool a_isInterior = false,
		float a_openSeaFetch = -1.0,
		float3 a_unlitDeepColor = float3(0.0, 0.0, 0.0),
		float a_riverFlowSpeed = 0.0,
		float a_shoreDistM = 50.0)
	{
		OpticalParams opt;
		const float rawMaxDepthM = max(a_maxDepthUnits * kUnitsToMeters, 0.35);
		opt.maxDepthM = clamp(rawMaxDepthM, 0.35, 25.0);

		const float3 deep = max(a_deepColor, 1e-4);
		const float3 shallow = max(a_shallowColor, 1e-4);
		const float silt = saturate(a_siltAmount);
		// Unified ocean classification delegating to WaterUnderwater::ComputeOceanMask (aligned with C++ IsOpenOceanWaterForm).
		const float oceanMask = WaterUnderwater::ComputeOceanMask(rawMaxDepthM, silt, a_isInterior, a_openSeaFetch);
		opt.oceanMask = oceanMask;
		opt.phaseG = lerp(0.55, 0.75, oceanMask);

		// Inland / specialty waters derive albedo from FO4 WATR record (scaled to SLW single-scattering albedo);
		// open deep ocean uses exact MI_EasyWaterscape_01 sigma_s / sigma_t = (0.0111, 0.2618, 0.4423).
		const float3 inlandBase = clamp(lerp(deep, shallow, 0.25), 0.004, 0.85);
		const float3 inlandAlbedo = min(inlandBase / max(1.0 - 0.5 * inlandBase, 0.5), 0.88);
		const float3 ewSigmaS = float3(0.022786, 0.21875, 0.177091) * 0.3;
		const float3 ewSigmaA = float3(0.61, 0.185, 0.067);
		const float3 ewSigmaT = ewSigmaS + ewSigmaA;
		const float3 ewOceanAlbedo = ewSigmaS / ewSigmaT;
		opt.scatterAlbedo = lerp(inlandAlbedo, ewOceanAlbedo, oceanMask);

		// Base turbidity & spectral extinction for inland waters; open ocean converges to exact ewSigmaT.
		const float baseSigma = lerp(0.70, 2.4, silt) / opt.maxDepthM;
		const float3 transTint = max(lerp(shallow, deep, 0.45), 1e-4);
		const float maxCh = max(transTint.r, max(transTint.g, transTint.b));
		const float3 relTrans = clamp(transTint / max(maxCh, 1e-4), 0.12, 1.0);
		const float3 spectralSigma = -log(relTrans) / max(opt.maxDepthM * 0.75, 0.5);
		const float nonRedMask = 1.0 - saturate((relTrans.r - max(relTrans.g, relTrans.b)) * 2.0);
		const float nonBlueMask = 1.0 - saturate((relTrans.b - max(relTrans.r, relTrans.g)) * 2.0);
		const float3 pureWaterInland = float3(0.32, 0.065, 0.030) * ((1.0 - silt) * nonRedMask);
		const float3 cdomAbs = float3(0.08, 0.16, 0.45) * (silt * nonBlueMask);
		// Stage W4A: Subtle storm-runoff suspended-sediment turbidity increase on outdoor rivers/creeks during active rain
		// (0% change on clear/overcast/foggy days, open ocean, or interior pools).
		const float stormRunoff = a_isInterior ? 0.0 : saturate((FO4SharedData::WaterWeatherState.z - 1.08) / 0.52);
		const float3 inlandExt = clamp(
			(baseSigma + spectralSigma + pureWaterInland + cdomAbs) * (1.0 + 0.22 * stormRunoff),
			float3(0.06, 0.03, 0.02), float3(6.0, 6.0, 6.0));

		opt.extinction = lerp(inlandExt, ewSigmaT, oceanMask);

		// Volumetric radioluminescence for Cherenkov / Strontium-90 fluids (Nuka-Cola Quantum river,
		// Mass Fusion reactor cooling pool) identified directly from Bethesda's authored unlit deep body
		// color perMaterial[7] (extreme cool-cyan ratio min(G,B)/R >= 3.5..9.3 vs <= 1.5 on all normal
		// ocean/river/marsh/sewer waters); strictly 0 on every non-radioluminescent water body.
		const float c7MinGB = min(a_unlitDeepColor.g, a_unlitDeepColor.b);
		const float c7MaxGB = max(a_unlitDeepColor.g, a_unlitDeepColor.b);
		const float c7Ratio = c7MinGB / max(a_unlitDeepColor.r, 1e-4);
		const float cherenkovMask = (1.0 - oceanMask) *
		                            smoothstep(2.6, 4.5, c7Ratio) *
		                            smoothstep(0.015, 0.045, c7MaxGB);
		opt.emissiveRadiance = a_unlitDeepColor * (cherenkovMask * 1.15);

		// Stage R3: Realistic New England natural river optics (calibrated to FluidFlux CP_RiverGrey_01/02
		// & Kirk 2011 temperate freshwater CDOM spectroscopy: humic tannins absorb blue fastest so B > R > G,
		// keeping shallow cobbles natural warm stone while deep pools grade into serene forest emerald-olive).
		// Strictly gated to outdoor flowing rivers/creeks (a_riverFlowSpeed > 0.04 m/s), leaving open ocean,
		// stagnant swamps/marshes, interior pools, blood pools (nonRedMask), and Cherenkov/Quantum fluids untouched.
		if (WaterFlags::IsFluidRiverOpticsFoamEnabled() && !a_isInterior && oceanMask < 0.99 && a_riverFlowSpeed > 0.04) {
			const float riverFlowMask = smoothstep(0.04, 0.22, a_riverFlowSpeed);
			const float riverOpticsBlend = (1.0 - oceanMask) * riverFlowMask * (1.0 - cherenkovMask) * nonRedMask;
			if (riverOpticsBlend > 1e-3) {
				const float wideRiver = smoothstep(7.0, 22.0, a_shoreDistM);
				// Clear New England forest creeks (Sanctuary Creek): crystal-clear 0-0.8 m natural cobbles grading into
				// serene forest olive-emerald in deeper pools (FluidFlux CP_RiverGrey_01 Abs 215/200/150 + CDOM B > R > G).
				const float3 creekExt = float3(0.46, 0.38, 0.68);
				const float3 creekAlbedo = float3(0.058, 0.088, 0.044);
				// Wide temperate mainstem rivers (Charles River): rich deep olive-slate with clean shore transition
				// (FluidFlux CP_RiverGrey_02 low-blue scattering 0.38/0.33/0.20, PhaseG = 0.45).
				const float3 wideExt = float3(0.76, 0.64, 1.05);
				const float3 wideAlbedo = float3(0.064, 0.082, 0.050);

				const float3 riverExt = lerp(creekExt, wideExt, wideRiver) * (1.0 + 0.22 * stormRunoff);
				const float3 riverAlbedo = lerp(creekAlbedo, wideAlbedo, wideRiver);
				const float riverPhaseG = lerp(0.50, 0.45, wideRiver);

				opt.extinction = lerp(opt.extinction, riverExt, riverOpticsBlend);
				opt.scatterAlbedo = lerp(opt.scatterAlbedo, riverAlbedo, riverOpticsBlend);
				opt.phaseG = lerp(opt.phaseG, riverPhaseG, riverOpticsBlend);
			}
		}
		return opt;
	}

	// Karis (2014) / Lazarov (2013) analytical GGX split-sum environment Fresnel (UE 5.6 BRDF.ush).
	float EvalEnvFresnel(float a_roughness, float a_NdotV)
	{
		const float4 c0 = float4(-1.0, -0.0275, -0.572, 0.022);
		const float4 c1 = float4(1.0, 0.0425, 1.04, -0.04);
		const float4 r = a_roughness * c0 + c1;
		const float a004 = min(r.x * r.x, exp2(-9.28 * a_NdotV)) * r.x + r.y;
		const float2 ab = float2(-1.04, 1.04) * a004 + r.zw;
		return saturate(kWaterF0 * ab.x + ab.y);
	}

	float SchlickFresnel(float a_VdotH)
	{
		const float m = saturate(1.0 - a_VdotH);
		const float m2 = m * m;
		return kWaterF0 + (1.0 - kWaterF0) * (m2 * m2 * m);
	}

	// Energy-conserving GGX specular in FO4 radiance units (pi * f_GGX * E_FO4 * NdotL),
	// with angular-radius area-light convolution (prevents infinite spikes on smooth ripples)
	// and Heitz (2014) height-correlated Smith visibility.
	float3 EvalGGXSpecular(float3 a_N, float3 a_V, float3 a_L, float3 a_irradianceFO4, float a_roughness, float a_angularRadius)
	{
		const float NdotL = dot(a_N, a_L);
		const float NdotV = max(dot(a_N, a_V), 1e-4);
		if (NdotL <= 0.0 || !any(a_irradianceFO4 > 0.0))
			return 0.0;

		const float3 H = normalize(a_V + a_L);
		const float NdotH = saturate(dot(a_N, H));
		const float VdotH = saturate(dot(a_V, H));

		const float alphaSurf = max(a_roughness * a_roughness, 0.0004);
		const float alpha = sqrt(alphaSurf * alphaSurf + a_angularRadius * a_angularRadius);
		const float a2 = alpha * alpha;

		// pi * D_GGX = a2 / (NdotH^2 * (a2 - 1) + 1)^2 (FO4 units carry pi).
		const float denom = NdotH * NdotH * (a2 - 1.0) + 1.0;
		const float piD = a2 / max(denom * denom, 1e-7);

		// Heitz (2014) height-correlated Smith visibility V = G / (4 * NdotV * NdotL).
		const float visV = NdotL * sqrt(NdotV * NdotV * (1.0 - a2) + a2);
		const float visL = NdotV * sqrt(NdotL * NdotL * (1.0 - a2) + a2);
		const float V = 0.5 / max(visV + visL, 1e-5);

		const float F = SchlickFresnel(VdotH);
		return a_irradianceFO4 * (piD * V * F * NdotL);
	}

	// Exact UE 5.7 SingleLayerWaterCommon.ush:37-51 Snell refraction (V points to camera, N points up, Eta = 1/1.333).
	bool WaterRefract(float3 a_V, float3 a_N, float a_eta, out float3 a_R)
	{
		const float cosThetaI = dot(a_V, a_N);
		const float cosThetaT2 = 1.0 - a_eta * a_eta * (1.0 - cosThetaI * cosThetaI);
		if (cosThetaT2 < 0.0) {
			a_R = reflect(-a_V, a_N);
			return false;
		}
		const float cosThetaT = -(cosThetaI >= 0.0 ? 1.0 : -1.0) * sqrt(cosThetaT2);
		a_R = (a_eta * cosThetaI + cosThetaT) * a_N - a_eta * a_V;
		return true;
	}

	// Exact UE 5.7 ParticipatingMediaCommon.ush:107-117 Schlick phase function (multiplied by 4*pi so isotropic mean = 1.0).
	// PBRT/UE convention: forward scattering occurs at CosTheta = dot(-LightDir, UnderWaterRayDir) -> -1.
	float SchlickPhase4Pi(float a_g, float a_cosTheta)
	{
		const float k = 1.55 * a_g - 0.55 * a_g * a_g * a_g;
		const float denom = max(1.0 + k * a_cosTheta, 0.18);
		return min((1.0 - k * k) / (denom * denom), 8.5);
	}

	// Wave-trough sky-hemisphere & low-horizon reflection self-occlusion (Bruneton 2010 / Heitz 2016):
	// Deep 3D troughs (waveHeightM < 0) are shadowed by surrounding wave walls while crests stand open to the sky.
	float ComputeWaveTroughSkyVis(float a_waveHeightM, float a_oceanMask)
	{
		if (a_oceanMask <= 1e-3)
			return 1.0;
		const float seaState = saturate(FO4SharedData::WaterWeatherState.x);
		const float charHeightM = lerp(0.14, 0.85, seaState);
		const float hNorm = clamp(a_waveHeightM / charHeightM, -1.0, 1.0);
		return lerp(1.0, lerp(0.45, 1.06, smoothstep(-0.90, 0.55, hNorm)), a_oceanMask);
	}

	float ComputeWaveTroughReflVis(float a_waveHeightM, float a_reflZ, float a_oceanMask)
	{
		if (a_oceanMask <= 1e-3)
			return 1.0;
		const float seaState = saturate(FO4SharedData::WaterWeatherState.x);
		const float charHeightM = lerp(0.14, 0.85, seaState);
		const float hNorm = clamp(a_waveHeightM / charHeightM, -1.0, 1.0);
		// Low-elevation reflections inside deep troughs hit opposing dark wave backs instead of bright horizon sky.
		const float horizonMask = 1.0 - smoothstep(0.02, 0.42, a_reflZ);
		const float troughDepth = 1.0 - smoothstep(-0.85, 0.20, hNorm);
		return 1.0 - 0.58 * troughDepth * horizonMask * a_oceanMask;
	}

	// Direct-specular Toksvig AA roughness (gentle 0.30 variance weight preserves crisp sparkling wave facets
	// instead of washing close waves out into matte plastic).
	float ComputeFilteredRoughness(float a_normalVariance, float a_NdotV, bool a_isInterior, float a_surfaceRoughness = -1.0)
	{
		float baseRough = a_surfaceRoughness;
		if (baseRough < 0.0) {
			baseRough = kBaseRoughnessCalm;
			if (!a_isInterior) {
				const float weatherRough = max(saturate(FO4SharedData::WaterWeatherState.x), saturate(FO4SharedData::WaterWeatherState.y));
				baseRough = lerp(0.022, 0.085, weatherRough) + 0.025 * saturate(FO4SharedData::WaterWeatherState.w);
			}
		}
		const float grazing = 1.0 - saturate(a_NdotV);
		const float grazingPad = 0.055 * (grazing * grazing * grazing);
		const float r2 = baseRough * baseRough + grazingPad * grazingPad + 0.30 * clamp(a_normalVariance, 0.0, 0.45);
		return sqrt(clamp(r2, 0.0012, 0.55));
	}

	// Crisp environment-cubemap roughness for DynamicCubemaps prefiltered sampling (avoids over-blurring near
	// sky reflections into mip 3-4 grey mush while keeping far horizon satin and alias-free).
	float ComputeEnvRoughness(float a_normalVariance, float a_surfaceRoughness, bool a_isInterior)
	{
		const float baseRough = (a_surfaceRoughness >= 0.0) ? a_surfaceRoughness : (a_isInterior ? 0.035 : 0.065);
		const float r2 = baseRough * baseRough + 0.08 * clamp(a_normalVariance, 0.0, 0.35);
		return sqrt(clamp(r2, 0.0012, 0.45));
	}

	struct WaterLighting
	{
		float3 sunDir;
		float3 sunIrrad;
		float sunRadius;
		float3 moonDir;
		float3 moonIrrad;
		float3 skyAmbient;
		float3 lightningDir;
		float3 lightningIrrad;
	};

	WaterLighting GatherLighting(
		float3 a_worldPosRel,
		float3 a_normal,
		float3 a_fallbackLightDirWS,
		float3 a_fallbackLightColor,
		float a_surfaceShadow,
		float a_skylightingVis,
		bool a_isInterior)
	{
		WaterLighting L;
		L.sunDir = float3(0.0, 0.0, 1.0);
		L.sunIrrad = 0.0;
		L.sunRadius = 0.00465;
		L.moonDir = float3(0.0, 0.0, 1.0);
		L.moonIrrad = 0.0;
		L.skyAmbient = 0.0;
		L.lightningDir = float3(0.0, 0.0, 1.0);
		L.lightningIrrad = 0.0;

		if (a_isInterior) {
			L.skyAmbient = FO4SharedData::GetAmbientLinear(a_normal);
			return L;
		}

#ifdef FO4_ATMOSPHERE_FOG
		[branch] if (Atmosphere::FogActive())
		{
			const Atmosphere::Params p = Atmosphere::Current();
			const Atmosphere::Frame f = Atmosphere::CurrentFrame();
			const float r = Atmosphere::CameraRadius(p);

			L.sunDir = normalize(f.skySun);
			L.sunRadius = max(f.sunRadius, 0.00465);
			L.moonDir = normalize(f.moonDirection);

			const bool sunDominant = (L.sunDir.z > 0.0) && any(f.sunIlluminance > 0.0);
			const float sunDeck = Atmosphere::DeckShadow(f, f.cameraZ, f.deckSun.x);
			const float moonDeck = Atmosphere::DeckShadow(f, f.cameraZ, f.deckMoon.x);

			// Active directional caster receives real-time terrain/cascade/cloud shadow (FO4_WATER_SUN_SHADOW);
			// secondary celestial body uses physical cloud-deck transmittance.
			const float sunVis = sunDominant ? min(a_surfaceShadow, (f.cloudMap.w < 0.5) ? sunDeck : 1.0) : sunDeck;
			const float moonVis = (!sunDominant && L.moonDir.z > 0.0) ? min(a_surfaceShadow, (f.cloudMap.w < 0.5) ? moonDeck : 1.0) : moonDeck;

			if (any(f.sunIlluminance > 0.0) && L.sunDir.z > -0.02) {
				const float3 sunTrans = Atmosphere::SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, L.sunDir.z);
				L.sunIrrad = f.sunIlluminance * sunTrans * sunVis;
			}
			if (any(f.moonIlluminance > 0.0) && L.moonDir.z > 0.0) {
				const float3 moonTrans = Atmosphere::SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, L.moonDir.z);
				L.moonIrrad = f.moonIlluminance * moonTrans * moonVis;
			}

			// Cosine-weighted upper-hemisphere sky horizontal irradiance in FO4 ground irradiance units
			// (LutCS.hlsl:227,244: OutAmbient[10] = 0.5 * MomentZ / 64, so 4 * pi * OutAmbient[10] / skyRadianceScale
			// matches f.sunIlluminance and OutAmbient[5] under.down without the sky dome's brightness multiplier).
			const float3 clearSkyIrrad = 4.0 * kPi * AtmosphereAmbient.Load(int3(10, 0, 0)).rgb / max(f.skyRadianceScale, kPi);
			const float3 deckSkyIrrad = AtmosphereAmbient.Load(int3(5, 0, 0)).rgb;
			const float3 skyIrrad = lerp(clearSkyIrrad, deckSkyIrrad, Atmosphere::DeckShareAt(f));
			L.skyAmbient = (skyIrrad + f.airglow) * lerp(0.25, 1.0, saturate(a_skylightingVis));

			// W6.1 3D thunderstorm lightning illuminates water volume and surface glint in sync with sky bolts.
			const float4 lPos = FO4SharedData::WeatherLightningPos;
			const float4 lCol = FO4SharedData::WeatherLightningLight;
			[branch] if (lCol.w > 0.0 && lPos.w > 0.0)
			{
				const float3 toBoltKm = lPos.xyz - a_worldPosRel * f.unitsToKm;
				const float d2 = dot(toBoltKm, toBoltKm);
				L.lightningDir = toBoltKm * rsqrt(max(d2, 1e-6));
				const float airRadius = max(lPos.w, 1.5);
				const float atten = 1.0 / (d2 + airRadius * airRadius);
				L.lightningIrrad = lCol.rgb * (lCol.w * atten);
			}
			return L;
		}
#endif

		// Graceful fallback when Atmosphere is inactive: use engine directional light + linear ambient.
		L.sunDir = a_fallbackLightDirWS;
		L.sunIrrad = a_fallbackLightColor * a_surfaceShadow;
		L.skyAmbient = FO4SharedData::GetAmbientLinear(a_normal) * lerp(0.25, 1.0, saturate(a_skylightingVis));
		return L;
	}

	// Exact UE 5.7 SingleLayerWaterShading.ush:208-268 analytical single in-scattering + Snell WaterRefract
	// SchlickPhase anisotropic volume scatter + Beer-Lambert refraction, in FO4 linear radiance units.
	float3 EvaluateVolumeAndRefraction(
		OpticalParams a_opt,
		WaterLighting a_light,
		float3 a_sceneBehind,
		float3 a_eyeDir,
		float3 a_normal,
		float a_viewDistM,
		float a_vertDepthM,
		bool a_infiniteDepth,
		float a_waveHeightM = 0.0)
	{
		const float3 V = -a_eyeDir;
		const float troughSkyVis = ComputeWaveTroughSkyVis(a_waveHeightM, a_opt.oceanMask);
		const float crestThinness = smoothstep(0.06, 0.62, a_waveHeightM);
		const float sssDepthMask = a_infiniteDepth ? 1.0 : saturate(a_vertDepthM * 1.5);

		// UE 5.7 SingleLayerWaterShading.ush:228-266 Beer-Lambert view transmittance + seabed-to-surface light transmittance.
		float3 transmittanceView = 0.0;
		float3 transmittedScene = 0.0;
		if (!a_infiniteDepth) {
			transmittanceView = exp(-a_opt.extinction * a_viewDistM);
			const float3 bottomLightTrans = exp(-a_opt.extinction * (a_vertDepthM * 0.65));
			transmittedScene = a_sceneBehind * transmittanceView * bottomLightTrans;
		}
		const float3 safeScatAmount = a_infiniteDepth ? a_opt.scatterAlbedo : (a_opt.scatterAlbedo * (1.0 - transmittanceView));

		// UE 5.7 SingleLayerWaterShading.ush:213-220 Snell refraction through curved wave surface (eta = 1/1.333).
		float3 underWaterRayDir = a_eyeDir;
		const bool refractedOk = WaterRefract(V, a_normal, 1.0 / 1.333, underWaterRayDir);

		// In FO4 irradiance units (where Lambertian white = 1.0 * E), UE's IsotropicPhase()=1/(4*pi) maps to 0.25.
		// On inland waters keep 0.50 scale matching prior W1 calibration; on open ocean use exact UE SLW 0.25 with
		// MI_EasyWaterscape_01 Albedo=(0.011, 0.262, 0.442) and trough sky self-occlusion.
		const float isoScale = lerp(0.50, 0.25, a_opt.oceanMask);
		float3 volumeInscatter = 0.0;

		// 1. Ambient sky in-scattering (trough-occluded for deep navy troughs and translucent crests; dark at night).
		volumeInscatter += a_light.skyAmbient * (isoScale * troughSkyVis) * safeScatAmount;
		// Subtle overcast thin-crest emerald lift strictly driven by physical skyAmbient (zero at night).
		if (a_opt.oceanMask > 0.01) {
			const float3 ewCrestTint = float3(0.023, 0.219, 0.177);
			volumeInscatter += a_light.skyAmbient * ewCrestTint * (0.18 * crestThinness * sssDepthMask * a_opt.oceanMask) *
			                   (a_infiniteDepth ? 1.0 : (1.0 - transmittanceView));
		}

		// 2. Direct sun in-scattering matching exact UE 5.7 SingleLayerWaterShading.ush:216-254
		//    (WaterRefract + SchlickPhase(PhaseG=0.75, dot(-SunDir, UnderWaterRayDir)) without unphysical
		//    flat-plane Fresnel/cosSun double attenuation, plus physical thin-crest wedge transmission
		//    where low sunlight enters the raised wave back wall and exits emerald-teal out the camera-facing crest).
		if (any(a_light.sunIrrad > 0.0)) {
			const float horizonVis = smoothstep(-0.01, 0.04, a_light.sunDir.z);
			const float sunPhase4Pi = refractedOk ? SchlickPhase4Pi(a_opt.phaseG, dot(-a_light.sunDir, underWaterRayDir)) : 1.0;
			// Back-to-front alignment through a raised thin wave ridge (Mobley 1994 / HZD / UE 5.7 EasyWaterscape):
			const float3 backRay = normalize(-a_light.sunDir + a_normal * 0.40);
			const float backAlign = pow(saturate(dot(V, backRay)), 2.2);
			const float crestFactor = crestThinness * sssDepthMask * a_opt.oceanMask;
			const float crestLift = 1.0 + crestFactor * (0.65 + 1.45 * backAlign);
			// Short-path Beer-Lambert spectral shift (~1.2 m through raised crest: red absorbed, emerald-teal transmitted).
			const float3 crestSpectral = lerp(float3(1.0, 1.0, 1.0), float3(0.45, 1.18, 0.92), crestFactor * backAlign * 0.65);
			const float sunWeight = (isoScale * sunPhase4Pi) * horizonVis * crestLift;
			volumeInscatter += a_light.sunIrrad * sunWeight * (safeScatAmount * crestSpectral);
		}

		// 3. Direct moon in-scattering (same UE SLW refracted phase -> natural nocturnal sheen, zero glow).
		if (any(a_light.moonIrrad > 0.0)) {
			const float horizonVis = smoothstep(-0.01, 0.04, a_light.moonDir.z);
			const float moonPhase4Pi = refractedOk ? SchlickPhase4Pi(a_opt.phaseG, dot(-a_light.moonDir, underWaterRayDir)) : 1.0;
			volumeInscatter += a_light.moonIrrad * ((isoScale * moonPhase4Pi) * horizonVis) * safeScatAmount;
		}

		// 4. W6.1 thunderstorm lightning transient water-body scatter.
		if (any(a_light.lightningIrrad > 0.0)) {
			const float cosBolt = saturate(a_light.lightningDir.z);
			volumeInscatter += a_light.lightningIrrad * (isoScale * cosBolt * troughSkyVis) * safeScatAmount;
		}

		// 5. Volumetric radioluminescent emission (Cherenkov / Nuka-Cola Quantum; 0 on all normal water).
		if (any(a_opt.emissiveRadiance > 0.0)) {
			volumeInscatter += a_opt.emissiveRadiance * (a_infiniteDepth ? 1.0 : (1.0 - transmittanceView));
		}

		return transmittedScene + volumeInscatter;
	}

	float3 EvaluateDirectSpecular(WaterLighting a_light, float3 a_normal, float3 a_V, float a_roughness)
	{
		// Energy-conserving dual-lobe capillary GGX: crisp micro-facet glint (80%) + broader capillary sheen (20%)
		// capturing both sharp wave-facet sparkles and the continuous sun/moon glitter highway (Cox & Munk 1954).
		const float sheenRough = clamp(a_roughness * 2.2, 0.20, 0.55);
		float3 spec = 0.0;
		spec += 0.80 * EvalGGXSpecular(a_normal, a_V, a_light.sunDir, a_light.sunIrrad, a_roughness, a_light.sunRadius) +
		        0.20 * EvalGGXSpecular(a_normal, a_V, a_light.sunDir, a_light.sunIrrad, sheenRough, a_light.sunRadius);
		spec += 0.80 * EvalGGXSpecular(a_normal, a_V, a_light.moonDir, a_light.moonIrrad, a_roughness, kMoonAngularRadius) +
		        0.20 * EvalGGXSpecular(a_normal, a_V, a_light.moonDir, a_light.moonIrrad, sheenRough, kMoonAngularRadius);
		if (any(a_light.lightningIrrad > 0.0)) {
			spec += EvalGGXSpecular(a_normal, a_V, a_light.lightningDir, a_light.lightningIrrad, max(a_roughness, 0.14), 0.05);
		}
		return spec;
	}
}

#endif
