// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_PHYSICAL_WATER_HLSLI
#define FO4_WATER_EFFECTS_PHYSICAL_WATER_HLSLI

// Stage W1: Physical Water Optics based on UE 5.6 Single Layer Water (SingleLayerWaterShading.ush),
// Schlick Fresnel for liquid water (n = 1.333, F0 = 0.0204), height-correlated GGX with Karis (2013)
// spherical area-light conservation + Toksvig (2005) / Kaplanyan (2016) normal-variance specular AA,
// and Beer-Lambert exponential absorption + closed-form single in-scattering lit solely by the
// physical Atmosphere sun/moon + upper-hemisphere sky ambient (and interior linear ambient indoors).

#include "FO4/FO4ShaderData.hlsli"

namespace PhysicalWater
{
	static const uint kFlagPhysicalWater = 1u << 0;
	static const float kPi = 3.14159265;
	// Liquid water IOR n = 1.333 -> F0 = ((n - 1) / (n + 1))^2 = 0.020408 (Mobley 1994).
	static const float kWaterF0 = 0.0204;
	// FO4 world units to meters (1 m = 70 FO4 units; matches Atmosphere's unitsToKm * 1000).
	static const float kUnitsToMeters = 0.0142857;
	// Calm indoor/sheltered liquid water capillary base roughness (Cox & Munk 1954 zero-wind residual;
	// outdoors broadened physically by 10 m wind speed via FO4SharedData::WeatherWindState + Toksvig AA).
	static const float kBaseRoughnessCalm = 0.06;
	// Moon angular half-radius in radians (~0.26 deg; sun radius comes from Atmosphere::Frame.sunRadius).
	static const float kMoonAngularRadius = 0.00454;

	bool IsEnabled()
	{
		return (FO4SharedData::WaterEffectsFlags & kFlagPhysicalWater) != 0u;
	}

	struct OpticalParams
	{
		float3 extinction;     // sigma_e (m^-1)
		float3 scatterAlbedo;  // effective scattering albedo in [0, 1]
		float maxDepthM;       // characteristic WATR depth (m)
	};

	// Derive Beer-Lambert extinction and physical scattering albedo from FO4 WATR PerMaterial constants,
	// preserving all 6 water categories (creek, ocean, marsh, irradiated, blood/Quantum, interior pools)
	// without unlit emissive silt/fog colors.
	OpticalParams DeriveOpticalParams(float3 a_deepColor, float3 a_shallowColor, float a_siltAmount, float a_maxDepthUnits)
	{
		OpticalParams opt;
		opt.maxDepthM = clamp(a_maxDepthUnits * kUnitsToMeters, 0.35, 25.0);

		const float3 deep = max(a_deepColor, 1e-4);
		const float3 shallow = max(a_shallowColor, 1e-4);
		const float silt = saturate(a_siltAmount);

		// Physical scattering albedo from authored WATR deep/shallow colors (linear space) with
		// two-stream multiple-scattering lift (bounded strictly < 0.90 for energy conservation).
		const float3 baseAlbedo = clamp(lerp(deep, shallow, 0.25), 0.004, 0.85);
		opt.scatterAlbedo = min(baseAlbedo / max(1.0 - 0.5 * baseAlbedo, 0.5), 0.88);

		// Base turbidity extinction scaled by WATR maxDepth and silt fraction (estimate).
		const float baseSigma = lerp(0.75, 2.4, silt) / opt.maxDepthM;

		// Spectral absorption derived from relative channel transmission of WATR colors.
		const float3 transTint = max(lerp(shallow, deep, 0.45), 1e-4);
		const float maxCh = max(transTint.r, max(transTint.g, transTint.b));
		const float3 relTrans = clamp(transTint / max(maxCh, 1e-4), 0.12, 1.0);
		const float3 spectralSigma = -log(relTrans) / max(opt.maxDepthM * 0.75, 0.5);

		// Pure-water red absorption (Mobley 1994 / Jerlov I) dominates clear low-silt water (oceans, pools),
		// while CDOM / humic sediment (Mobley 1994 Table 3.16: exponential blue absorption) dominates turbid
		// freshwater creeks/marshes. Both taper off for stylized red (blood) or cyan (Quantum) waters.
		const float nonRedMask = 1.0 - saturate((relTrans.r - max(relTrans.g, relTrans.b)) * 2.0);
		const float nonBlueMask = 1.0 - saturate((relTrans.b - max(relTrans.r, relTrans.g)) * 2.0);
		const float3 pureWaterAbs = float3(0.30, 0.055, 0.025) * ((1.0 - silt) * nonRedMask);
		const float3 cdomAbs = float3(0.08, 0.16, 0.45) * (silt * nonBlueMask);

		opt.extinction = clamp(baseSigma + spectralSigma + pureWaterAbs + cdomAbs, float3(0.06, 0.03, 0.02), float3(6.0, 6.0, 6.0));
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

	// Henyey-Greenstein phase normalized to isotropic mean = 1 (4*pi * P_HG) for backlit wave-crest SSS.
	float PhaseForward(float a_cosTheta, float a_g)
	{
		const float g2 = a_g * a_g;
		return (1.0 - g2) / pow(max(1.0 + g2 - 2.0 * a_g * a_cosTheta, 1e-4), 1.5);
	}

	// Toksvig (2005) / Kaplanyan (2016) screen-space normal-variance specular AA combined with
	// Cox & Munk (1954) unresolved capillary-ripple roughness driven by 10 m wind speed and grazing footprint broadening.
	float ComputeFilteredRoughness(float a_normalVariance, float a_NdotV, bool a_isInterior)
	{
		float baseRough = kBaseRoughnessCalm;
		if (!a_isInterior) {
			const float windSpeed = length(FO4SharedData::WeatherWindState.xy);
			// Unresolved sub-texel capillary slope scales gently with wind (Cox & Munk 1954; range [0.085, 0.145] estimate).
			baseRough = lerp(0.085, 0.145, saturate(windSpeed / 12.0));
		}
		// At grazing angles a pixel footprint stretches by 1/NdotV along the water plane, integrating wider slopes
		// and preventing 1-pixel HDR sun-glint fireflies from beating against TAA sub-pixel jitter (Kaplanyan 2016).
		const float grazing = 1.0 - saturate(a_NdotV);
		const float grazingPad = 0.085 * (grazing * grazing * grazing);
		const float r2 = baseRough * baseRough + grazingPad * grazingPad + 1.25 * clamp(a_normalVariance, 0.0, 0.6);
		return sqrt(clamp(r2, 0.0025, 0.64));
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

	// Evaluate UE 5.6 Single Layer Water analytical volume scattering + wave-crest SSS + Beer-Lambert refraction.
	// When a_infiniteDepth is true (LOD pass), background transmittance is 0 and volume reaches asymptotic deep color.
	float3 EvaluateVolumeAndRefraction(
		OpticalParams a_opt,
		WaterLighting a_light,
		float3 a_sceneBehind,
		float3 a_eyeDir,
		float3 a_normal,
		float a_viewDistM,
		float a_vertDepthM,
		bool a_infiniteDepth)
	{
		const float cosView = max(-a_eyeDir.z, 0.08);

		// Beer-Lambert view transmittance of refracted underwater background + gentle light-path bottom darkening
		// (FO4 deferred lighting does not attenuate direct light underwater, so partial light extinction prevents
		// unnaturally bright deep creek beds while preserving crisp shallow caustics).
		float3 transmittanceView = 0.0;
		float3 transmittedScene = 0.0;
		if (!a_infiniteDepth) {
			transmittanceView = exp(-a_opt.extinction * a_viewDistM);
			const float3 bottomLightTrans = exp(-a_opt.extinction * (a_vertDepthM * 0.45));
			transmittedScene = a_sceneBehind * transmittanceView * bottomLightTrans;
		}

		// Closed-form single in-scattering integral along the underwater view segment [0, a_viewDistM]:
		//   integral_0^d sigma_s * exp(-(sigma_e * (1 + cosView / cosLightRefracted)) * s) ds
		// Snell's law (n = 1.333) refracts incoming sky/sun beams into water: cosTheta_r >= 0.661 even at sunset.
		float3 volumeInscatter = 0.0;

		// Diffuse upper-hemisphere sky ambient in-scattering (mean underwater cosine ~ 0.75).
		{
			const float pathRatio = 1.0 + cosView / 0.75;
			const float3 extTerm = a_infiniteDepth ? 1.0 : (1.0 - exp(-a_opt.extinction * (a_viewDistM * pathRatio)));
			volumeInscatter += a_light.skyAmbient * (a_opt.scatterAlbedo / pathRatio) * extTerm;
		}

		// Direct sun in-scattering + backlit wave-crest subsurface scattering (UE 5.6 SingleLayerWaterShading.ush).
		if (any(a_light.sunIrrad > 0.0)) {
			const float cosSunIn = saturate(a_light.sunDir.z);
			const float cosSunRefract = sqrt(max(1.0 - (1.0 - cosSunIn * cosSunIn) * (1.0 / (1.333 * 1.333)), 0.43));
			const float pathRatio = 1.0 + cosView / cosSunRefract;
			const float3 extTerm = a_infiniteDepth ? 1.0 : (1.0 - exp(-a_opt.extinction * (a_viewDistM * pathRatio)));

			// Base direct diffuse scatter inside water column (enters proportional to cosSunIn * (1 - F_sun)).
			const float fresnelIn = SchlickFresnel(cosSunIn);
			const float3 sunInWater = a_light.sunIrrad * (cosSunIn * (1.0 - fresnelIn));
			volumeInscatter += sunInWater * (a_opt.scatterAlbedo / pathRatio) * extTerm;

			// Forward backlit wave-crest SSS: strongest when looking toward low sun across sloped wave facets.
			const float backCos = dot(a_eyeDir, a_light.sunDir);
			const float waveSlope = saturate((1.0 - a_normal.z) * 6.0);
			const float sssDepthMask = a_infiniteDepth ? 1.0 : saturate(a_vertDepthM * 2.0);
			const float sssPhase = PhaseForward(backCos, 0.55) * 0.14;  // estimate: subtle backlit crest glow
			volumeInscatter += a_light.sunIrrad * (1.0 - fresnelIn) * a_opt.scatterAlbedo * (sssPhase * (0.25 + 0.75 * waveSlope) * sssDepthMask) * extTerm;
		}

		// Direct moon in-scattering (same physical formula -> natural subtle nocturnal sheen, zero glow).
		if (any(a_light.moonIrrad > 0.0)) {
			const float cosMoonIn = saturate(a_light.moonDir.z);
			const float cosMoonRefract = sqrt(max(1.0 - (1.0 - cosMoonIn * cosMoonIn) * (1.0 / (1.333 * 1.333)), 0.43));
			const float pathRatio = 1.0 + cosView / cosMoonRefract;
			const float3 extTerm = a_infiniteDepth ? 1.0 : (1.0 - exp(-a_opt.extinction * (a_viewDistM * pathRatio)));
			const float fresnelIn = SchlickFresnel(cosMoonIn);
			volumeInscatter += a_light.moonIrrad * (cosMoonIn * (1.0 - fresnelIn)) * (a_opt.scatterAlbedo / pathRatio) * extTerm;
		}

		// W6.1 thunderstorm lightning transient water-body scatter.
		if (any(a_light.lightningIrrad > 0.0)) {
			const float cosBolt = saturate(a_light.lightningDir.z);
			const float pathRatio = 1.0 + cosView / 0.75;
			const float3 extTerm = a_infiniteDepth ? 1.0 : (1.0 - exp(-a_opt.extinction * (a_viewDistM * pathRatio)));
			volumeInscatter += a_light.lightningIrrad * cosBolt * (a_opt.scatterAlbedo / pathRatio) * extTerm;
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
