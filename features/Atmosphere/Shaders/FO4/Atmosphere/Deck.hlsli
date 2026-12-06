#ifndef FO4_ATMOSPHERE_DECK_HLSLI
#define FO4_ATMOSPHERE_DECK_HLSLI

// The cloud deck's light (CloudDeckSky, weather framework W3.2). The CPU's rows (FO4/Atmosphere/Rows.hlsli
// ATMOSPHERE_ROW_DECK, _DECK_LIGHT, _DECK_VIEW) say how the deck the description's low layer forms passes the sun's, the
// moon's and the sky's light (delta-Eddington; features/Atmosphere/src/CloudDeck.h has the math and its sources). Here
// the deck's base shines as the CIE standard overcast sky, the ground and the base reflect the light between them, and
// the air under the deck is lit by both instead of the clear sky's multiple scattering. The ambient pass
// (LutCS.hlsl CS_SkyAmbient) keeps the light under the deck in the ambient texture: texel 5 the base's level irradiance,
// texel 6 the mean radiance about a point under it, texel 7 its first moment (z: the base above, the ground below), all
// without the drawn sky's brightness scales, as the LUTs' radiance times the lights' illuminance.

#include "FO4/Atmosphere/Lut.hlsli"

namespace Atmosphere
{
	// The CIE standard overcast sky (Moon and Spencer 1942; CIE S 011): radiance at zenith cosine a_cos per unit of the
	// level irradiance it gives, 3 (1 + 2 cos) / (7 pi), the horizon a third of the zenith; its mean over the upper
	// hemisphere is 6 / (7 pi).
	float OvercastRadiance(float a_cos)
	{
		return 3.0 * (1.0 + 2.0 * saturate(a_cos)) / (7.0 * PI);
	}

	// The deck's share of the sky over the camera: it thins out as the camera climbs from its base through its top.
	float DeckShareAt(Frame f)
	{
		return f.deckShare * saturate((f.deckTop - max(f.cameraZ, 0.0)) / max(f.deckTop - f.deckBottom, 1e-3));
	}

	struct DeckUnder
	{
		float3 down;    // the base's level irradiance downward, the light the ground and the base reflect between them included
		float3 mean;    // the mean radiance about a point under the deck: the base above, the ground below
		float3 moment;  // its first moment's z, the mean of the radiance times the direction's z (x and y are 0)
	};

	// The air over a_heightKm sends a share of the diffuse light from below back down (its spherical albedo, per channel):
	// features/Atmosphere/src/CloudDeck.h AirReflectance over the air's scattering optical depth above the height.
	float3 AirReflectance(Params p, float a_heightKm)
	{
		const float h = max(a_heightKm, 0.0);
		const float3 rayleigh = p.rayleighScattering * p.rayleighScaleHeight * exp(-h / p.rayleighScaleHeight);
		const float3 mie = p.mieScattering * p.mieScaleHeight * exp(-h / p.mieScaleHeight);
		const float3 x = 0.75 * (rayleigh + (1.0 - p.mieG) * mie);
		return x / (1.0 + x);
	}

	// The sky's level irradiance over a closed deck (CloudDeckAirLight): the clear sky's with the ground's bounce off the
	// air above replaced by the deck top's (features/Atmosphere/src/CloudDeck.h SkyOverDeck).
	float3 SkyOverDeck(float3 a_skyTop, float3 a_beamTop, float3 a_beamReflected, float a_skyReflectance, float3 a_albedo, float3 a_airTop, float3 a_airCamera)
	{
		const float3 bounce = a_airCamera * saturate(a_albedo);
		const float3 clear = max(a_skyTop * (1.0 - bounce) - bounce * a_beamTop, 0.0);
		return (clear + a_airTop * a_beamReflected) / (1.0 - clamp(a_airTop * a_skyReflectance, 0.0, 0.99));
	}

	// The sky's light over the closed deck from the clear sky's (a_skyTop), the beams' (a_sunTop, a_moonTop) and the
	// ground's albedo: the clear sky's, or under CloudDeckAirLight (weather framework W3.7) with the air over the deck
	// sending part of what its bright top reflects back down onto it (SkyOverDeck; a conservative deck reflects what it
	// does not pass). Without it the light under the deck kept the clear day's colour, warmer and dimmer than the
	// volumetric clouds drew the deck, where overcast skies are bluer than clear daylight (Lee and Hernandez-Andres 2005;
	// W3.7 review item 6). The light under the deck (UnderDeck) and the clouds' sky light (LutCS.hlsl) take the same.
	float3 DeckSkyTop(Params p, Frame f, float3 a_albedo, float3 a_sunTop, float3 a_moonTop, float3 a_skyTop)
	{
		[branch] if (!f.deckAirLight) return a_skyTop;
		const float3 reflected = a_sunTop * (1.0 - f.deckSun.x - f.deckSun.y) + a_moonTop * (1.0 - f.deckMoon.x - f.deckMoon.y);
		return SkyOverDeck(a_skyTop, a_sunTop + a_moonTop, reflected, 1.0 - f.deckSkyTransmittance, a_albedo, AirReflectance(p, f.deckTop), AirReflectance(p, f.cameraZ));
	}

	// The light under a closed deck from the light on a level surface over it: a_sunTop and a_moonTop the beams' level
	// irradiance there, a_skyTop the sky's (DeckSkyTop). The ground's albedo a_albedo.
	DeckUnder UnderDeck(Frame f, float3 a_albedo, float3 a_sunTop, float3 a_moonTop, float3 a_skyTop)
	{
		const float3 direct = a_sunTop * f.deckSun.x + a_moonTop * f.deckMoon.x;
		const float sky = f.deckSkyTransmittance;
		const float3 diffuse = a_sunTop * f.deckSun.y + a_moonTop * f.deckMoon.y + a_skyTop * sky;
		// The ground and the base: 1 + A R + (A R)^2 + ..., the base reflecting what the deck does not pass of the sky's.
		const float3 ground = (direct + diffuse) / max(1.0 - a_albedo * (1.0 - sky), 1e-3);
		DeckUnder under;
		under.down = ground - direct;
		under.mean = 0.5 * (6.0 / (7.0 * PI)) * under.down + 0.5 * a_albedo * ground / PI;
		// Over the sphere (4 pi): the base's radiance times cos over the upper hemisphere is its level irradiance, the ground's
		// over the lower one the light it reflects.
		under.moment = (under.down - a_albedo * ground) / (4.0 * PI);
		return under;
	}

	DeckUnder LoadDeckUnder(Texture2D<float4> a_ambient)
	{
		DeckUnder under;
		under.down = a_ambient.Load(int3(5, 0, 0)).rgb;
		under.mean = a_ambient.Load(int3(6, 0, 0)).rgb;
		under.moment = a_ambient.Load(int3(7, 0, 0)).rgb;
		return under;
	}

	// The mean radiance about a point at a_heightKm (FO4 units, with the drawn sky's brightness scale), the light the fog
	// scatters about: the clear sky's and the ground's (the ambient texture's texel 0), below the deck's base its share
	// of the light under it (texel 6), as the air under the deck takes it (AerialCS.hlsl).
	float3 SkyMean(Frame f, Texture2D<float4> a_ambient, float a_heightKm)
	{
		const float3 clear = a_ambient.Load(int3(0, 0, 0)).rgb;
		const float share = DeckShareAt(f);
		[branch] if (share <= 0.0 || a_heightKm >= f.deckBottom) return clear;
		return lerp(clear, a_ambient.Load(int3(6, 0, 0)).rgb * f.skyRadianceScale, share);
	}

	// The sky's light the fog scatters toward the eye along a_view (world) at a_heightKm (FO4 units, with the drawn sky's
	// brightness scale): the radiance about the point to first order, M0 + 3 M1.w (the ambient texture's texels 0-3, the
	// clouds' sky light's), weighted by the phase function of mean cosine a_g, M0 + 3 g M1.v (Unreal's volumetric fog: the
	// sky light's harmonics times Henyey-Greenstein's zonal ones, VolumetricFog.usf). Below the deck's base its share of the
	// light under it (texels 6 and 7), as SkyMean. Without ModelFog the mean alone (SkyMean). The first order overshoots
	// below zero for a strongly lopsided sky: kept above a tenth of the mean, as the clouds' (CloudTraceCS.hlsl).
	float3 SkyLight(Frame f, Texture2D<float4> a_ambient, float a_heightKm, float3 a_view, float a_g)
	{
		[branch] if (!f.modelFog) return SkyMean(f, a_ambient, a_heightKm);
		const float3 mean = a_ambient.Load(int3(0, 0, 0)).rgb;
		const float3 moment = a_ambient.Load(int3(1, 0, 0)).rgb * a_view.x + a_ambient.Load(int3(2, 0, 0)).rgb * a_view.y + a_ambient.Load(int3(3, 0, 0)).rgb * a_view.z;
		const float3 clear = max(mean + 3.0 * a_g * moment, 0.1 * mean);
		const float share = DeckShareAt(f);
		[branch] if (share <= 0.0 || a_heightKm >= f.deckBottom) return clear;
		const float3 deckMean = a_ambient.Load(int3(6, 0, 0)).rgb;
		const float3 deck = max(deckMean + 3.0 * a_g * a_ambient.Load(int3(7, 0, 0)).rgb * a_view.z, 0.1 * deckMean) * f.skyRadianceScale;
		return lerp(clear, deck, share);
	}

	// Where the deck stops the clear sky's light: the sun's or moon's beam (a_direct, its unscattered share under the
	// deck) for a point below the deck's base, by the deck's share; 1 above it and without a deck.
	float DeckShadow(Frame f, float a_heightKm, float a_direct)
	{
		return a_heightKm < f.deckBottom ? 1.0 - DeckShareAt(f) * (1.0 - a_direct) : 1.0;
	}

	// The distance (km) along a_dir (world) up to the deck's base; -1 without a deck, at and under the horizon, and with the
	// camera at or above the base.
	float DeckBaseDistance(Params p, Frame f, float3 a_dir)
	{
		const float camera = max(f.cameraZ, 0.0);
		[branch] if (DeckShareAt(f) <= 0.0 || a_dir.z <= 0.0 || camera >= f.deckBottom) return -1.0;
		return RaySphere(float3(0.0, 0.0, p.bottomRadius + camera), a_dir, p.bottomRadius + f.deckBottom);
	}

	// How much of the sky along a_dir (world) the dome's deck covers: none where the volumetric clouds stand in front of
	// it (they draw the deck themselves, its gaps included), its share where they fade out with distance
	// (CloudTraceCS.hlsl: their opacity falls over the last quarter of their distance) or do not draw. a_distance: the
	// distance to its base (km).
	float DeckCover(Params p, Frame f, float3 a_dir, out float a_distance)
	{
		a_distance = DeckBaseDistance(p, f, a_dir);
		[branch] if (a_distance <= 0.0) return 0.0;
		const float near = saturate((f.deckFadeEnd - a_distance) / max(f.deckFadeEnd - f.deckFadeStart, 1e-3));
		return DeckShareAt(f) * (1.0 - f.deckCloudOpacity * near);
	}

	// What the dome's deck lets through of what lies beyond it along a_dir (the sun's and moon's discs, the stars): where
	// it covers, the light unscattered through its optical depth along the view, exp(-tau / mu) (CloudDeck.h
	// DirectTransmittance).
	float DeckVisibility(Params p, Frame f, float3 a_dir)
	{
		[branch] if (f.deckShare <= 0.0) return 1.0;
		float distance;
		const float cover = DeckCover(p, f, a_dir, distance);
		return 1.0 - cover * (1.0 - exp(-f.deckOpticalDepth / clamp(a_dir.z, 1e-3, 1.0)));
	}

	// The deck's base along a_dir (world) at a_distance (DeckBaseDistance), through the air under it (with the drawn sky's
	// brightness scale).
	float3 DeckBase(Texture2D<float4> a_transmittance, SamplerState a_sampler, Params p, Frame f, float3 a_dir, float a_distance, DeckUnder a_under)
	{
		const float distance = a_distance;
		const float camera = max(f.cameraZ, 0.0);
		const float r = p.bottomRadius + camera;
		const float3 origin = float3(0.0, 0.0, r);
		const float3 hit = origin + a_dir * distance;
		const float hitR = length(hit);
		const float hitMu = dot(a_dir, hit / hitR);
		// The air between: the ray's transmittance to the top of the atmosphere over the base's own along it.
		const float3 air = saturate(Transmittance(a_transmittance, a_sampler, p, r, a_dir.z) / max(Transmittance(a_transmittance, a_sampler, p, hitR, hitMu), 1e-4));
		// It scatters the light about it (the base above, the ground below) at its single-scattering albedo.
		const Medium m = SampleMedium(p, 0.5 * (camera + f.deckBottom));
		const float3 albedo = m.scattering / max(m.extinction, 1e-6);
		return (OvercastRadiance(hitMu) * a_under.down * air + albedo * a_under.mean * (1.0 - air)) * f.skyRadianceScale;
	}

	// The dome seen along a_dir (world) from under the deck, as drawn: the clear sky (a_clear) in its gaps and where the
	// volumetric clouds stand in front of it; elsewhere the deck's base at its distance through the air under it.
	float3 DeckSky(Texture2D<float4> a_transmittance, SamplerState a_sampler, Params p, Frame f, float3 a_dir, float3 a_clear, DeckUnder a_under)
	{
		float distance;
		const float cover = DeckCover(p, f, a_dir, distance);
		[branch] if (cover <= 0.0) return a_clear;
		return lerp(a_clear, DeckBase(a_transmittance, a_sampler, p, f, a_dir, distance, a_under), cover);
	}

	// The sky as seen along a_dir (world) from under the deck, the clouds included: the clear sky (a_clear) and the deck's
	// base by the deck's share, the volumetric clouds being the deck where they draw (its mean); DeckSky leaves them out.
	float3 DeckSkySeen(Texture2D<float4> a_transmittance, SamplerState a_sampler, Params p, Frame f, float3 a_dir, float3 a_clear, DeckUnder a_under)
	{
		const float distance = DeckBaseDistance(p, f, a_dir);
		[branch] if (distance <= 0.0) return a_clear;
		return lerp(a_clear, DeckBase(a_transmittance, a_sampler, p, f, a_dir, distance, a_under), DeckShareAt(f));
	}
}

#endif
