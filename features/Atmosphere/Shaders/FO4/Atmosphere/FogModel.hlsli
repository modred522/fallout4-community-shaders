#ifndef FO4_ATMOSPHERE_FOG_MODEL_HLSLI
#define FO4_ATMOSPHERE_FOG_MODEL_HLSLI

// The weather's height fog, one definition for every consumer: the analytic fog and the sky fog
// (FO4/Atmosphere/Fog.hlsli), the froxel volume (FroxelCS.hlsl) and the clouds' fade (CloudTraceCS.hlsl). It holds the
// density profile, the optical depths and the light the fog scatters, and samples nothing: the callers read the
// transmittance LUT, the ambient and the sky-fog cube through their own bindings and pass the values in.
//
// Density (per km) is sigma0 * (a + (1 - a) * exp(-(h - h0) / H)) (Frame.heightFog: x sigma0, y a, z h0, w 1 / H), with
// the height h in the frame of the camera's world z (Frame.cameraZ), plus the near veil in front of the camera
// (Frame.veil), plus the fog layer's droplets (Frame.fogLayer, ModelFog; FogLayerPathDepth).

#include "FO4/Atmosphere/Model.hlsli"

namespace Atmosphere
{
	// exp(-(h - h0) / H) at a height (km), uncapped.
	float FogLayer(Frame a_frame, float a_heightKm)
	{
		return exp(-(a_heightKm - a_frame.heightFog.z) * a_frame.heightFog.w);
	}

	// The profile at a layer value, a + (1 - a) * layer, the layer capped at 1, its value at the base: under its base the
	// fog stays as dense as at it, within [a, 1] as the stock height factor (a cell with no height range has a 0.1 m
	// scale, which would overflow there).
	float FogProfile(Frame a_frame, float a_layer)
	{
		return a_frame.heightFog.y + (1.0 - a_frame.heightFog.y) * min(a_layer, 1.0);
	}

	// The mean of the capped layer min(exp(-u), 1) over u from a_u0 to a_u0 + a_x (u = (h - h0) / H): 1 under the base,
	// the exponential above it.
	float CappedLayerMean(float a_u0, float a_x)
	{
		const float lo = min(a_u0, a_u0 + a_x), hi = max(a_u0, a_u0 + a_x), span = hi - lo;
		[branch] if (hi <= 0.0) return 1.0;
		[branch] if (lo >= 0.0) return exp(-lo) * (span > 1e-4 ? (1.0 - exp(-span)) / span : 1.0 - 0.5 * span);
		return (1.0 - exp(-hi) - lo) / span;
	}

	// The optical depth of a straight path from the camera, in closed form: a_lengthKm long, rising a_riseKm, over the
	// capped profile (FogProfile).
	float FogPathDepth(Frame a_frame, float a_lengthKm, float a_riseKm)
	{
		const float u0 = (a_frame.cameraZ - a_frame.heightFog.z) * a_frame.heightFog.w;
		const float x = a_riseKm * a_frame.heightFog.w;
		return a_frame.heightFog.x * a_lengthKm * (a_frame.heightFog.y + (1.0 - a_frame.heightFog.y) * CappedLayerMean(u0, x));
	}

	// The near veil's optical depth from the camera out to a_lengthKm (the veil lies at the camera's height).
	float FogVeilDepth(Frame a_frame, float a_lengthKm)
	{
		return a_frame.veil.x * saturate((a_lengthKm - a_frame.veil.y) * a_frame.veil.z) * FogProfile(a_frame, FogLayer(a_frame, a_frame.cameraZ));
	}

	// How far the fog reaches in front of the sky along a direction (km): out to the fog distance along the horizon, and
	// higher up to the layer's top (three scale heights above its base, at least 200 m above the camera).
	float SkyFogDistance(Frame a_frame, float3 a_dir)
	{
		const float layerTop = max(a_frame.heightFog.z + 3.0 / max(a_frame.heightFog.w, 1e-4) - a_frame.cameraZ, 0.2);
		return a_dir.z > 0.0 ? min(a_frame.fogSkyDistance, layerTop / a_dir.z) : a_frame.fogSkyDistance;
	}

	// The fog layer (ModelFog, weather framework W3.3 step 4; FogLayerExtinction and FogLayerDepth in the weather's
	// description): water droplets from the ground up to Frame.fogLayer.y km above the camera (it lies on the ground
	// wherever the camera stands), Frame.fogLayer.x extinction per km, single-scattering albedo 1, asymmetry
	// Frame.fogLayer.z, grey. The haze (Frame.heightFog) keeps its own profile and top; the two add.

	// The droplets' optical depth along a straight path from the camera a_lengthKm long, rising a_riseKm: the part of it
	// under the layer's top (a path that does not rise stays in the layer).
	float FogLayerPathDepth(Frame a_frame, float a_lengthKm, float a_riseKm)
	{
		const float under = a_riseKm > 1e-6 ? saturate(a_frame.fogLayer.y / a_riseKm) : 1.0;
		return a_frame.fogLayer.x * a_lengthKm * under;
	}

	// How far the fog layer reaches in front of the sky along a direction (km): up to its top, and along the horizon to
	// where a level ray leaves it on the round planet.
	float FogLayerSkyDistance(Frame a_frame, float3 a_dir)
	{
		return a_dir.z > 0.0 ? min(a_frame.fogLayer.w, a_frame.fogLayer.y / a_dir.z) : a_frame.fogLayer.w;
	}

	// The droplets at a point: their share of the fog's extinction there, and their optical depth above it toward the
	// layer's top (FogLight).
	struct LayerPoint
	{
		float droplets;
		float above;
	};

	// At a_heightKm (the camera's frame) among a_hazeDensity (per km) of haze; a_dropletDensity the droplets' there.
	LayerPoint FogLayerAt(Frame a_frame, float a_hazeDensity, float a_heightKm, out float a_dropletDensity)
	{
		const float headroom = a_frame.cameraZ + a_frame.fogLayer.y - a_heightKm;
		a_dropletDensity = headroom > 0.0 ? a_frame.fogLayer.x : 0.0;
		LayerPoint layer;
		layer.droplets = a_dropletDensity / max(a_dropletDensity + a_hazeDensity, 1e-6);
		layer.above = a_frame.fogLayer.x * max(headroom, 0.0);
		return layer;
	}

	// Of a unit of the fog's extinction with a_droplets of it droplets: x the share that scatters, y the mean cosine of
	// what scatters (the haze scatters its albedo's share by Frame.fogPhase, the droplets all of theirs by Frame.fogLayer.z),
	// the g the fog's sky light is weighted by (Deck.hlsli SkyLight).
	float2 FogScattering(Frame a_frame, float a_droplets)
	{
		const float haze = (1.0 - a_droplets) * a_frame.fogAlbedo;
		const float scattering = haze + a_droplets;
		return float2(scattering, (haze * a_frame.fogPhase + a_droplets * a_frame.fogLayer.z) / max(scattering, 1e-6));
	}

	// A beam's light scattered toward a_cos off its direction, per unit of the fog's extinction with a_droplets of it
	// droplets: the haze scatters its albedo's share by Frame.fogPhase, the droplets all of theirs by their own phase
	// function (Frame.fogLayer.z). Every light the fog scatters takes it: the sun and the moon (FogLight) and under ModelFog
	// the local lights (FroxelCS.hlsl), as Unreal's volumetric fog takes one scattering distribution for all its lights.
	float FogPhase(Frame a_frame, float a_droplets, float a_cos);

	// A conservative layer of optical depth a_tau and asymmetry a_g over a point, for a beam at zenith cosine a_mu0: the
	// delta-Eddington solution the cloud deck takes (features/Atmosphere/src/CloudDeck.h; Joseph, Wiscombe and Weinman
	// 1976). x the beam within the droplets' forward peak, exp(-(1 - g^2) tau / mu0), the light the fog under it scatters
	// by its phase function (the peak stays a few degrees about the beam, as delta-Eddington takes it; the sun's disc seen
	// through the layer is Beer's, as through the deck); y the beam's light scattered through, the total (1/2 + 3/4 mu0 +
	// (1/2 - 3/4 mu0) x) / (1 + 3/4 (1 - g) tau) less x; z the share of diffuse light from above it passes, 1 / (1 + 3/4
	// (1 - g) tau).
	float3 SlabPassage(float a_tau, float a_g, float a_mu0)
	{
		const float mu = clamp(a_mu0, 1e-3, 1.0);
		const float direct = exp(-(1.0 - a_g * a_g) * a_tau / mu);
		const float sky = 1.0 / (1.0 + 0.75 * (1.0 - a_g) * a_tau);
		const float total = saturate((0.5 + 0.75 * mu + (0.5 - 0.75 * mu) * direct) * sky);
		return float3(direct, max(total - direct, 0.0), sky);
	}

	float HenyeyGreenstein(float a_g, float a_cos)
	{
		const float g2 = a_g * a_g;
		return (1.0 - g2) / (4.0 * PI * pow(max(1.0 + g2 - 2.0 * a_g * a_cos, 1e-4), 1.5));
	}

	float FogPhase(Frame a_frame, float a_droplets, float a_cos)
	{
		const float haze = (1.0 - a_droplets) * a_frame.fogAlbedo;
		return haze * HenyeyGreenstein(a_frame.fogPhase, a_cos) + a_droplets * HenyeyGreenstein(a_frame.fogLayer.z, a_cos);
	}

	// The fog's ambient: the sky's (a_skyAmbient, the ambient texture's mean) blended to the game's ambient and, in clear
	// weathers, to the sky along the view (a_skyAlongView, the sky-fog cube), so far surfaces fade into the sky behind
	// them rather than into one haze color.
	float3 FogAmbient(Frame a_frame, float3 a_skyAmbient, float3 a_skyAlongView)
	{
		const float3 ambient = lerp(a_skyAmbient, a_frame.gameAmbient, a_frame.gameAmbientShare);
		return lerp(ambient, a_skyAlongView, a_frame.skyMatchedHaze);
	}

	// The physical fog's light: what a unit of its opacity scatters toward the viewer along a_view (FO4 radiance, which
	// carries pi: a light of illuminance E scatters pi * E * phase). The sun and moon arrive through the atmosphere
	// (a_sunTransmittance, a_moonTransmittance: the LUT at the point) and the shadows (a_cloudShadow the clouds' on the
	// sun, a_moonCloudShadow on the moon: the cloud deck's, FO4/Atmosphere/Deck.hlsli DeckShadow, where no shadow map holds
	// them; a_shadow both lights' local shadow); a_ambient from FogAmbient. The authored share is the caller's.
	// Under the fog layer's droplets above the point (a_layer; ModelFog, W3.3 step 4) the beams pass within their forward
	// peak (SlabPassage x) and the rest of what the droplets pass comes down as diffuse light, as under the cloud deck: from
	// above evenly, from the ground (a_groundAlbedo) its share, the ground and the layer reflecting between them (Deck.hlsli
	// UnderDeck), weighted by the phase function to first order as the sky light is; the sky's light (a_ambient) passes
	// SlabPassage z of itself. The haze scatters its albedo's share by Frame.fogPhase, the droplets all of theirs by
	// their own phase function. Without a fog layer this is the haze's light alone.
	// The sun and moon light the fog as they light the surfaces it veils, without the sky's brightness match
	// (Frame.skyRadianceScale), which the sky, the haze and the clouds carry against the sky; the fog meets the sky through
	// its ambient (FogAmbient). With the match the sunward fog outshone the sunlit ground (W0.3 item 4, w03e_fog: the
	// valley washed out at 16:30, the forest glowing red at 19:15), as Unreal's volumetric fog follows its lights too.
	float3 FogLight(Frame a_frame, float3 a_view, float3 a_sunTransmittance, float3 a_moonTransmittance, float a_cloudShadow, float a_moonCloudShadow, float a_shadow,
		float3 a_ambient, LayerPoint a_layer, float3 a_groundAlbedo)
	{
		const float2 scattering = FogScattering(a_frame, a_layer.droplets);
		const float g = a_frame.fogLayer.z;
		const float sunCos = dot(a_view, a_frame.skySun), moonCos = dot(a_view, a_frame.moonDirection);
		// The ground's sunlight (CloudLitSun's gain on it included), as the surfaces take it, at normal incidence.
		const float3 sunBeam = a_frame.sunIlluminance * a_frame.groundSunGain * a_sunTransmittance * a_cloudShadow;
		const float3 moonBeam = a_frame.moonIlluminance * a_moonTransmittance * a_moonCloudShadow;
		const float3 sunPass = SlabPassage(a_layer.above, g, a_frame.skySun.z);
		const float3 moonPass = SlabPassage(a_layer.above, g, a_frame.moonDirection.z);
		const float3 beams = sunBeam * sunPass.x * FogPhase(a_frame, a_layer.droplets, sunCos) + moonBeam * moonPass.x * FogPhase(a_frame, a_layer.droplets, moonCos);
		// The beams' light the droplets scatter through, on a level surface; about the point its mean radiance is half of
		// (1 + A) of it and its first moment's z a quarter of (1 - A) (FO4 radiance carries pi).
		const float3 down = sunBeam * saturate(a_frame.skySun.z) * sunPass.y + moonBeam * saturate(a_frame.moonDirection.z) * moonPass.y;
		const float3 scattered = down * (0.5 * (1.0 + a_groundAlbedo) + 0.75 * scattering.y * (1.0 - a_groundAlbedo) * a_view.z);
		const float3 bounce = 1.0 / max(1.0 - a_groundAlbedo * (1.0 - sunPass.z), 1e-3);
		return beams * a_shadow * PI + scattering.x * (a_ambient * sunPass.z + scattered) * bounce;
	}
}

#endif
