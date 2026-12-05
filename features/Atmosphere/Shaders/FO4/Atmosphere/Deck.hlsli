#ifndef FO4_ATMOSPHERE_DECK_HLSLI
#define FO4_ATMOSPHERE_DECK_HLSLI

// The cloud deck's light (CloudDeckSky, weather framework W3.2). The CPU's rows (FO4/Atmosphere/Rows.hlsli
// ATMOSPHERE_ROW_DECK, _DECK_LIGHT, _DECK_VIEW) say how the deck the description's low layer forms passes the sun's, the
// moon's and the sky's light (delta-Eddington; features/Atmosphere/src/CloudDeck.h has the math and its sources). Here
// the deck's base shines as the CIE standard overcast sky, the ground and the base reflect the light between them, and
// the air under the deck is lit by both instead of the clear sky's multiple scattering. The ambient pass
// (LutCS.hlsl CS_SkyAmbient) keeps the light under the deck in the ambient texture: texel 5 the base's level irradiance,
// texel 6 the mean radiance about a point under it, both without the drawn sky's brightness scales, as the LUTs'
// radiance times the lights' illuminance.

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
		float3 down;  // the base's level irradiance downward, the light the ground and the base reflect between them included
		float3 mean;  // the mean radiance about a point under the deck: the base above, the ground below
	};

	// The light under a closed deck from the light on a level surface over it: a_sunTop and a_moonTop the beams' level
	// irradiance there, a_skyTop the sky's. The ground's albedo a_albedo.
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
		return under;
	}

	DeckUnder LoadDeckUnder(Texture2D<float4> a_ambient)
	{
		DeckUnder under;
		under.down = a_ambient.Load(int3(5, 0, 0)).rgb;
		under.mean = a_ambient.Load(int3(6, 0, 0)).rgb;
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
