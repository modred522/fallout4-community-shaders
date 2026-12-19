// SPDX-License-Identifier: GPL-3.0-only
#ifndef FO4_WATER_EFFECTS_WATER_FOAM_HLSLI
#define FO4_WATER_EFFECTS_WATER_FOAM_HLSLI

// Stage W3.1: Persistent GPU FFT Crest Whitecaps, Subsurface Bubble Veil, and Shoreline/Obstacle Contact Foam
// References:
//   - William Faucher, EasyWaterscape (UE 5.7): MF_EasyWaterscape_Foam (two-layer subsurface bubble tint +
//     T_FoamTile_01 lace cutout + T_FoamTile_01_N_02 relief normal + FoamRoughness + MF_TextureCellBombing)
//   - Monahan & O'Muircheartaigh (1980), open-ocean whitecap coverage scaling with wind speed
//   - Strictly lit by PhysicalWater::WaterLighting (Atmosphere physical sun/moon/sky/lightning — zero night glow)

#include "FO4/FO4ShaderData.hlsli"
#include "FO4/WaterEffects/PhysicalWater.hlsli"
#include "FO4/WaterEffects/WaterWaves.hlsli"

namespace WaterFoam
{
	static const uint kFlagWaterFoam = 1u << 5;
	static const uint kFlagFoamTileReady = 1u << 6;

	// t110: 2-slice 512x512 R16G16F persistent foam state (.r = surface whitecap, .g = slow underwater bubble trail)
	// t111: 1024x1024 R8_UNORM EasyWaterscape T_FoamTile_01 lace mask (guarded by HasFoamTile())
	Texture2DArray<float2> WaterFoamState : register(t110);
	Texture2D<float> WaterFoamTile : register(t111);

	bool IsEnabled()
	{
		return (FO4SharedData::WaterEffectsFlags & kFlagWaterFoam) != 0u;
	}

	bool HasFoamTile()
	{
		return (FO4SharedData::WaterEffectsFlags & kFlagFoamTileReady) != 0u;
	}

	struct FoamEval
	{
		float surfaceMask;    // [0, 1] crisp lace whitecap / shoreline / obstacle contact foam on top of water
		float bubbleMask;     // [0, 1] submerged aerated cyan-teal bubble layer beneath Fresnel reflection
		float laceDetail;     // [0, 1] T_FoamTile_01 micro-bubble density variation for albedo relief
		float3 foamNormal;    // perturbed world-space foam relief normal (T_FoamTile_01_N_02)
		float foamRoughness;  // wet aerated foam roughness (~0.26)
	};

	// Sample C0 persistent foam with the exact same Voronoi Cell Bombing UV as WaterWaves::SampleCellBombedSlopeC0
	// so macro ocean foam stays locked to 3D wave crests and shows zero tiling in aerial views.
	float2 SampleCellBombedFoamC0(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float2 a_ddxGrad,
		float2 a_ddyGrad,
		float a_distM)
	{
		const float2 baseUv = WaterWaves::WorldWaveUv(a_relWorldUnits, a_posAdjustUnits, WaterWaves::kInvDomainUnits.x);
		const float2 ddxUv = a_ddxGrad * WaterWaves::kInvDomainUnits.x;
		const float2 ddyUv = a_ddyGrad * WaterWaves::kInvDomainUnits.x;
		const float2 fBase = WaterFoamState.SampleGrad(a_wrapSampler, float3(baseUv, 0.0), ddxUv, ddyUv).xy;
		if (!WaterWaves::HasSurfaceAssets() || a_distM < 45.0)
			return fBase;

		const float distBlend = smoothstep(45.0, 135.0, a_distM);
		const float2 vorUv = baseUv * 0.065;
		const float4 vor = WaterWaves::WaterVoronoiLut.SampleLevel(a_wrapSampler, vorUv, 0.0);
		const float scaleVar = lerp(1.32, 0.72, vor.b);
		const float2 bombUv = baseUv * scaleVar + vor.rg * 0.85;
		const float2 fBomb = WaterFoamState.SampleGrad(a_wrapSampler, float3(bombUv, 0.0), ddxUv, ddyUv).xy;
		return lerp(fBase, lerp(fBase, fBomb, vor.a), distBlend);
	}

	// Dual-scale world-space lace pattern from EasyWaterscape T_FoamTile_01 (or smooth procedural fallback)
	// with wind-drifted UV warping to eliminate visible close-up or mid-range tiling.
	float SampleFoamLace(
		SamplerState a_wrapSampler,
		float2 a_worldWindM,
		float2 a_worldM,
		float2 a_windDir,
		float a_timeSec,
		out float2 a_outLaceUv)
	{
		float2 warp = 0.0;
		if (WaterWaves::HasSurfaceAssets()) {
			warp = (WaterWaves::WaterWindNoise.Sample(a_wrapSampler, a_worldM / 18.0 - a_windDir * (a_timeSec * 0.012)).rg * 2.0 - 1.0) * 0.14;
		}
		// Primary 4.6 m lace web + rotated 1.55 m fine bubble lattice with gentle organic drift (~0.08 m/s).
		const float2 uv0 = a_worldWindM / 4.6 + float2(0.0, -a_timeSec * 0.018) + warp;
		const float2 rotM = float2(a_worldWindM.x * 0.7986 - a_worldWindM.y * 0.6018, a_worldWindM.x * 0.6018 + a_worldWindM.y * 0.7986);
		const float2 uv1 = rotM / 1.55 + float2(0.37, 0.61) - float2(0.0, a_timeSec * 0.011) + warp * 0.6;
		a_outLaceUv = uv0;

		if (HasFoamTile()) {
			const float l0 = WaterFoamTile.Sample(a_wrapSampler, uv0).r;
			const float l1 = WaterFoamTile.Sample(a_wrapSampler, uv1).r;
			return saturate(l0 * 0.68 + l1 * 0.42);
		}
		if (WaterWaves::HasSurfaceAssets()) {
			const float n0 = WaterWaves::WaterWindNoise.Sample(a_wrapSampler, uv0 * 0.7).b;
			const float n1 = WaterWaves::WaterWindNoise.Sample(a_wrapSampler, uv1 * 0.9).a;
			return saturate(n0 * 0.65 + n1 * 0.45);
		}
		return 0.65;
	}

	// Evaluate all three foam sources (FFT persistent ocean crests + shoreline contact + obstacle wakes)
	// and sculpt them into crisp lace surface foam + submerged cyan bubble veil + relief normal.
	FoamEval Evaluate(
		SamplerState a_wrapSampler,
		float2 a_relWorldUnits,
		float2 a_posAdjustUnits,
		float2 a_ddxRelUnits,
		float2 a_ddyRelUnits,
		float3 a_waterNormal,
		float a_distM,
		float a_maxDepthUnits,
		float a_siltAmount,
		float a_vertDepthM,
		float2 a_obsGradWorld,
		float a_obsProx,
		bool a_isInterior,
		bool a_isLod,
		float a_cnoidalBreakingFoam = 0.0,
		float a_cnoidalSwashBubble = 0.0,
		float a_openSeaFetch = -1.0)
	{
		FoamEval outFoam;
		outFoam.surfaceMask = 0.0;
		outFoam.bubbleMask = 0.0;
		outFoam.laceDetail = 0.75;
		outFoam.foamNormal = a_waterNormal;
		outFoam.foamRoughness = 0.26;

		if (a_isInterior || (!IsEnabled() && a_cnoidalBreakingFoam <= 1e-3 && a_cnoidalSwashBubble <= 1e-3))
			return outFoam;

		const float rawMaxDepthM = a_maxDepthUnits * WaterWaves::kUnitsToMeters;
		const float maxDepthM = clamp(rawMaxDepthM, 0.35, 25.0);
		const float2 worldM = (a_relWorldUnits + a_posAdjustUnits) * WaterWaves::kUnitsToMeters;

		const float2 windXY = FO4SharedData::WeatherWindState.xy;
		const float rawWind = length(windXY);
		const float2 windDir = (rawWind > 0.25) ? (windXY / rawWind) : float2(0.8660254, 0.5);
		const float2 windPerp = float2(-windDir.y, windDir.x);
		const float2 worldWindM = float2(dot(worldM, windPerp), dot(worldM, windDir));
		// Match WaterEffects.cpp marine wind ramp: rawWind ~3 m/s (clear) -> ~9.5 m/s (storm).
		const float stormT = saturate((rawWind - 3.0) / 6.0);
		const float t = SharedData::Timer;

		// --- Source 1: Persistent GPU FFT ocean wave-crest whitecaps & bubble trails ---
		// Strictly gated to true open ocean (ExtOceanWater) and deep water (TMA shallow dissipation > 1.8 m);
		// inland rivers, creeks, lakes, and marshes stay free of open-sea whitecaps.
		float oceanCrestRaw = 0.0;
		float oceanBubbleRaw = 0.0;
		const float oceanOpenMask = WaterWaves::ComputeOceanMaskFromMaterial(rawMaxDepthM, a_siltAmount, a_isInterior, a_openSeaFetch);
		const float oceanDepthGate = a_isLod ? 1.0 : smoothstep(1.40, 3.60, a_vertDepthM);
		if (IsEnabled() && oceanOpenMask > 0.01 && oceanDepthGate > 0.01) {
			const float mipScale = exp2(max(SharedData::MipBias, 0.0));
			const float2 ddxGrad = a_ddxRelUnits * mipScale;
			const float2 ddyGrad = a_ddyRelUnits * mipScale;

			const float2 f0 = SampleCellBombedFoamC0(a_wrapSampler, a_relWorldUnits, a_posAdjustUnits, ddxGrad, ddyGrad, a_distM);
			float2 f1 = 0.0;
			const float c1Fade = a_isLod ? 0.0 : (1.0 - smoothstep(25.0, 95.0, a_distM));
			if (c1Fade > 0.01) {
				const float2 uv1 = WaterWaves::WorldWaveUv(a_relWorldUnits, a_posAdjustUnits, WaterWaves::kInvDomainUnits.y);
				f1 = WaterFoamState.SampleGrad(
									   a_wrapSampler, float3(uv1, 1.0), ddxGrad * WaterWaves::kInvDomainUnits.y, ddyGrad * WaterWaves::kInvDomainUnits.y)
				         .xy *
				     c1Fade;
			}

			// Combine 512x512 Slice 0 full-spectrum crests & Slice 1 micro-breakup with wind-modulated intensity.
			const float seaIntensity = lerp(0.75, 1.48, stormT);
			const float env = WaterWaves::SwellGroupEnvelope(worldM, t);
			const float crestCombined = saturate(f0.x * (1.12 * env) + f1.x * lerp(0.18, 0.38, stormT));
			const float bubbleCombined = saturate(f0.y * (0.90 * env) + f1.y * 0.25);

			const float gate = oceanOpenMask * oceanDepthGate * seaIntensity;
			oceanCrestRaw = saturate(crestCombined * gate);
			oceanBubbleRaw = saturate(bubbleCombined * gate);
		}

		// --- Source 2 & 3: Shoreline shallow-water contact foam & emergent obstacle wake foam ---
		float contactCrestRaw = 0.0;
		float contactBubbleRaw = 0.0;
		if (IsEnabled() && !a_isLod && a_distM < 220.0) {
			const float contactDistFade = 1.0 - smoothstep(120.0, 215.0, a_distM);
			// Keep shoreline foam subtle on inland creeks/rivers/marshes (which lack ocean surf) and crisp on open beaches.
			const float cleanWaterFactor = lerp(1.0, 0.35, saturate((a_siltAmount - 0.80) / 0.20) * (1.0 - oceanOpenMask));
			const float shoreWaterGate = smoothstep(0.45, 2.20, maxDepthM) * cleanWaterFactor;

			// Gentle lapping contact foam along the waterline (~8..11 s period, synchronized to coastal swell scale
			// so it never pulses frantically against the W3.2 Cnoidal breaking surf):
			//   - Open ocean beaches: 0.36..0.72 m subtle wet-edge residual foam (Cnoidal surf drives outer breakers)
			//   - Inland rivers/creeks: very narrow 0.09..0.15 m whisper-thin stone edge (never floods shallow creek beds)
			float washNoise = 0.5;
			float washBreakup = 0.5;
			if (WaterWaves::HasSurfaceAssets()) {
				washNoise = WaterWaves::WaterWindNoise.Sample(a_wrapSampler, worldM / 12.0 - windDir * (t * 0.012)).a;
				washBreakup = WaterWaves::WaterWindNoise.Sample(a_wrapSampler, worldM / 5.8 + windDir * (t * 0.008)).b;
			}
			const float washWave = 0.68 + 0.32 * sin(t * lerp(0.58, 0.88, stormT) + washNoise * 6.2831853);
			const float inlandShoreW = lerp(0.09, 0.15, stormT);
			const float oceanShoreW = lerp(0.36, 0.72, stormT);
			const float shoreWidthM = lerp(inlandShoreW, oceanShoreW, oceanOpenMask) * washWave * lerp(0.65, 1.25, washBreakup);
			const float edgeFeather = smoothstep(0.0, 0.045, a_vertDepthM);
			const float shoreBand = (1.0 - smoothstep(0.04, max(shoreWidthM, 0.08), a_vertDepthM)) * edgeFeather * lerp(0.45, 1.0, washBreakup);
			const float shoreBubbleBand = (1.0 - smoothstep(0.06, max(shoreWidthM * 1.45, 0.14), a_vertDepthM)) * edgeFeather;

			// Emergent rocks, bridge piers, and ship hulls: gate strictly to true shallow waterline contact
			// (vertDepthM < 0.70 m) so tall foreground bridge pilings & branches above water NEVER draw white silhouettes.
			const float contactShallowGate = 1.0 - smoothstep(0.18, 0.72, a_vertDepthM);
			const float obsGradStrength = saturate(length(a_obsGradWorld) * 1.55);
			const float obsRing = saturate(a_obsProx) * obsGradStrength * edgeFeather * contactShallowGate * lerp(0.70, 1.20, stormT);

			const float inlandAtten = lerp(0.24, 1.0, oceanOpenMask);
			const float contactScale = contactDistFade * shoreWaterGate * inlandAtten;
			contactCrestRaw = saturate((shoreBand * lerp(0.65, 1.05, stormT) + obsRing * 0.95) * contactScale);
			contactBubbleRaw = saturate((shoreBubbleBand * lerp(0.35, 0.65, stormT) + obsRing * 0.50) * contactScale);
		}

		// Combine persistent ocean whitecaps, shoreline/obstacle contact foam, and W3.2 Cnoidal breaking surf foam.
		const float surfCombined = max(contactCrestRaw, saturate(a_cnoidalBreakingFoam));
		const float rawSurface = saturate(max(oceanCrestRaw, surfCombined) + 0.25 * min(oceanCrestRaw, surfCombined));
		const float rawBubble = saturate(max(oceanBubbleRaw, max(contactBubbleRaw, saturate(a_cnoidalSwashBubble))));
		if (rawSurface <= 1e-3 && rawBubble <= 1e-3)
			return outFoam;

		// --- EasyWaterscape T_FoamTile_01 lace cutout + T_FoamTile_01_N_02 relief normal ---
		float2 laceUv;
		const float lace = SampleFoamLace(a_wrapSampler, worldWindM, worldM, windDir, t, laceUv);

		// Sculpt both trailing wakes and breaking wave cores strictly through T_FoamTile_01 lace porosity
		// (never overlay a flat untextured solid fill on wave crests); fade smoothly to filtered coverage afar.
		const float laceDistFade = a_isLod ? 0.0 : (1.0 - smoothstep(85.0, 230.0, a_distM));
		const float laceCutout = smoothstep(saturate(0.72 - rawSurface * 0.88), saturate(0.96 - rawSurface * 0.50), lace);
		const float texturedCore = saturate(pow(max(lace, 0.01), 0.48) * 1.12) * smoothstep(0.42, 0.94, rawSurface) * 0.92;
		const float nearSurfaceMask = saturate(max(laceCutout * smoothstep(0.03, 0.22, rawSurface), texturedCore));
		const float farSurfaceMask = saturate(pow(rawSurface, 1.10) * 0.80);
		outFoam.surfaceMask = lerp(farSurfaceMask, nearSurfaceMask, laceDistFade);
		outFoam.laceDetail = lerp(0.82, lace, laceDistFade);

		// Subtle submerged bubble veil stays tightly coupled to lace structure & active foam (no detached cyan blobs).
		const float bubbleDetail = lerp(0.45, 0.22 + 0.78 * lace, laceDistFade);
		const float bubbleCouple = smoothstep(0.08, 0.42, rawBubble);
		outFoam.bubbleMask = saturate(rawBubble * bubbleCouple * bubbleDetail * lerp(0.28, 0.58, stormT));

		// Relief normal from WaterDetailNormals slice 2 (T_FoamTile_01_N_02, MF_EasyWaterscape_Foam line 38).
		if (!a_isLod && WaterWaves::HasSurfaceAssets() && outFoam.surfaceMask > 0.02 && a_distM < 115.0) {
			const float nFade = (1.0 - smoothstep(45.0, 110.0, a_distM)) * outFoam.surfaceMask;
			const float2 foamRG = WaterWaves::WaterDetailNormals.Sample(a_wrapSampler, float3(laceUv, 2.0)).xy;
			const float3 foamDetailN = WaterWaves::DecodeAndRotateDetailNormal(foamRG, 0.95 * nFade, windDir);
			outFoam.foamNormal = WaterWaves::BlendRNM(a_waterNormal, foamDetailN);
		}
		outFoam.foamRoughness = lerp(0.22, 0.30, outFoam.surfaceMask);
		return outFoam;
	}

	// Physically composite the submerged bubble veil (under Fresnel) and aerated surface foam (over water),
	// strictly driven by Atmosphere physical sun/moon/sky/lightning (zero self-illumination at night).
	float3 CompositeFoam(
		FoamEval a_foam,
		PhysicalWater::WaterLighting a_light,
		float3 a_waterBody,
		float3 a_envReflection,
		float3 a_directSpec,
		float a_surfaceFresnel,
		float a_troughReflVis,
		float a_troughSkyVis,
		float3 a_V,
		float a_shoreContact)
	{
		// 1. Subtle submerged cyan-teal micro-bubble veil sitting BENEATH the air-water Fresnel interface.
		float3 bodyWithBubbles = a_waterBody;
		if (a_foam.bubbleMask > 1e-3) {
			const float3 bubbleAlbedo = float3(0.18, 0.56, 0.66);
			const float sunNdotL = saturate(dot(a_foam.foamNormal, a_light.sunDir));
			const float moonNdotL = saturate(dot(a_foam.foamNormal, a_light.moonDir));
			const float sunWrap = 0.30 + 0.70 * sunNdotL;
			const float moonWrap = 0.30 + 0.70 * moonNdotL;
			const float3 bubbleIrrad =
				a_light.sunIrrad * sunWrap +
				a_light.moonIrrad * moonWrap +
				a_light.skyAmbient * (0.75 * a_troughSkyVis) +
				a_light.lightningIrrad * 0.55;
			const float3 bubbleLit = bubbleAlbedo * bubbleIrrad * 0.34;
			bodyWithBubbles = lerp(a_waterBody, max(a_waterBody, bubbleLit), a_foam.bubbleMask * 0.52);
		}

		// Standard physical water surface with submerged bubble layer underneath Fresnel reflection.
		const float3 waterCol = bodyWithBubbles * (1.0 - a_surfaceFresnel) + (a_envReflection * a_troughReflVis) * a_surfaceFresnel + a_directSpec;
		if (a_foam.surfaceMask <= 1e-3)
			return waterCol;

		// 2. Aerated wet whitecap surface foam sitting ON TOP of the water surface.
		//    Real sea foam is a high-albedo multiple-scattering air/water medium (~0.90-0.95 diffuse reflectance in FO4
		//    ground-irradiance units), bright cool white on overcast storm seas yet strictly dark at night (zero glow).
		const float3 foamN = a_foam.foamNormal;
		// Modulate albedo gently by micro-bubble lace density so thick storm crests show rich cellular texture rather than flat paint.
		const float3 foamAlbedo = float3(0.90, 0.93, 0.95) * lerp(0.76, 1.04, saturate(a_foam.laceDetail));

		// Soft wrapped diffuse + subtle thin-bubble forward translucency for sun/moon (energy-conserving).
		const float sunWrap = saturate((dot(foamN, a_light.sunDir) + 0.35) / 1.35);
		const float sunBack = 0.20 * pow(saturate(dot(a_V, -a_light.sunDir)), 2.2);
		const float moonWrap = saturate((dot(foamN, a_light.moonDir) + 0.35) / 1.35);
		const float boltWrap = saturate((dot(foamN, a_light.lightningDir) + 0.35) / 1.35);

		const float3 foamDiffuse = foamAlbedo * (a_light.sunIrrad * (sunWrap * 0.92 + sunBack) +
													a_light.moonIrrad * (moonWrap * 0.90) +
													a_light.skyAmbient * (0.96 * a_troughSkyVis) +
													a_light.lightningIrrad * (boltWrap * 0.85));

		// Wet foam retains soft broad specular glint & damped Fresnel sky sheen (FoamRoughness ~0.25).
		const float foamNdotV = saturate(dot(foamN, a_V));
		const float foamFresnel = PhysicalWater::EvalEnvFresnel(a_foam.foamRoughness, foamNdotV) * a_shoreContact;
		const float3 foamSpec = PhysicalWater::EvaluateDirectSpecular(a_light, foamN, a_V, a_foam.foamRoughness) * a_shoreContact * 0.45;
		const float3 foamLit = foamDiffuse * (1.0 - foamFresnel * 0.30) + (a_envReflection * a_troughReflVis) * (foamFresnel * 0.30) + foamSpec;

		return lerp(waterCol, foamLit, a_foam.surfaceMask);
	}
}

#endif
