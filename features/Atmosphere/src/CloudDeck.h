#pragma once

// Cloud decks (weather framework W3.2; SkinTests/refs/w3_design.md section 8): how a closed, horizontally extensive cloud
// layer passes the sun's, the moon's and the sky's light. Droplets barely absorb visible light (single-scattering albedo
// 1) and scatter strongly forward (g about 0.85). The delta-Eddington two-stream solution for conservative scattering
// (Joseph, Wiscombe and Weinman 1976) gives the layer's transmittance by the light's zenith cosine; under it the deck's
// base follows the CIE standard overcast sky (FO4/Atmosphere/Deck.hlsli). Broken cumuliform fields keep the clear sky's
// diffuse light, as their sides scatter light into the gaps (the independent column approximation darkens them): only
// the volumetric clouds' deck share is a slab. Pure math, shared by the renderer and the unit tests.

#include <algorithm>
#include <array>
#include <cmath>

namespace cs::features::atmosphere::deck
{
	// Water droplets' asymmetry in visible light.
	inline constexpr float kDropletG = 0.85f;

	// The droplets' scattering outside their forward diffraction peak (Jendersie and d'Eon 2023, 20 um: the Draine lobe's
	// weight; the volumetric clouds' phase function, CloudPhase.w). The peak carries the other half of the extinction, as
	// the extinction paradox has it for particles much larger than the wavelength, within a degree or two of the beam.
	inline constexpr float kDropletPeakFree = 0.4982f;

	// A deck's vertical optical depth in visible light, its droplets' asymmetry and the share of the optical depth the
	// beam that lights the scene crosses (weather framework W3.6 step 3a: kDropletPeakFree, the forward
	// peak lighting as the beam does; 1: the beam is the unscattered light alone).
	struct Layer
	{
		float opticalDepth = 0.0f;
		float g = kDropletG;
		float beam = 1.0f;
	};

	// The beam at zenith cosine a_mu0 that lights what lies below as the sun does, Beer's law over the layer's beam share
	// of its optical depth, as the cloud shadows take it (the sun's disc seen through the deck keeps the whole one,
	// FO4/Atmosphere/Deck.hlsli DeckVisibility).
	[[nodiscard]] inline float DirectTransmittance(const Layer& a_layer, float a_mu0)
	{
		return std::exp(-a_layer.beam * a_layer.opticalDepth / std::clamp(a_mu0, 1e-3f, 1.0f));
	}

	// All of a beam at zenith cosine a_mu0 that comes out below, direct and diffuse (delta-Eddington, conservative):
	// (1/2 + 3/4 mu0 + (1/2 - 3/4 mu0) exp(-tau' / mu0)) / (1 + 3/4 (1 - g) tau), with tau' = (1 - g^2) tau the
	// delta-scaled depth; (1 - g) tau is the same before and after the scaling. The rest is reflected.
	[[nodiscard]] inline float Transmittance(const Layer& a_layer, float a_mu0)
	{
		const float mu = std::clamp(a_mu0, 1e-3f, 1.0f);
		const float scaled = std::exp(-(1.0f - a_layer.g * a_layer.g) * a_layer.opticalDepth / mu);
		const float total = (0.5f + 0.75f * mu + (0.5f - 0.75f * mu) * scaled) / (1.0f + 0.75f * (1.0f - a_layer.g) * a_layer.opticalDepth);
		return std::clamp(total, 0.0f, 1.0f);
	}

	// The beam's light scattered through: the total less the beam. With a beam share of 1 the droplets' forward peak,
	// which stays a degree or two about the beam, counts here, so a thin deck's aureole spreads into its diffuse light;
	// with kDropletPeakFree (the renderer's since W3's switch-over) it lights with the beam.
	[[nodiscard]] inline float DiffuseTransmittance(const Layer& a_layer, float a_mu0)
	{
		return (std::max)(Transmittance(a_layer, a_mu0) - DirectTransmittance(a_layer, a_mu0), 0.0f);
	}

	// Diffuse light from the hemisphere above (the sky's), 1 / (1 + 3/4 (1 - g) tau): the beam's at mu0 = 2/3, where the
	// exponential term vanishes.
	[[nodiscard]] inline float SkyTransmittance(const Layer& a_layer)
	{
		return 1.0f / (1.0f + 0.75f * (1.0f - a_layer.g) * a_layer.opticalDepth);
	}

	// Diffuse light from below (the ground's) that the base sends back down; conservative, so the rest of the sky's.
	[[nodiscard]] inline float SkyReflectance(const Layer& a_layer)
	{
		return 1.0f - SkyTransmittance(a_layer);
	}

	// The ground and the deck's base reflect the light between them: the series 1 + A R + (A R)^2 + ... on the light
	// under the deck, for ground albedo a_albedo.
	[[nodiscard]] inline float Interreflection(const Layer& a_layer, float a_albedo)
	{
		return 1.0f / (1.0f - std::clamp(a_albedo, 0.0f, 1.0f) * SkyReflectance(a_layer));
	}

	// The air over a height sends part of the diffuse light from below back down (its spherical albedo): the same
	// delta-Eddington as the deck's (SkyReflectance) over the air's scattering optical depth above the height, Rayleigh's
	// (a_rayleighDepth, isotropic enough at g 0) and the aerosol's (a_mieDepth) by 1 - g. Absorption (ozone, the aerosol's)
	// is left out. Eddington's thin-layer reflectance is about three quarters of single scattering's (tau for diffuse light),
	// so this errs low (weather framework W3.7; FO4/Atmosphere/Deck.hlsli AirReflectance).
	[[nodiscard]] inline float AirReflectance(float a_rayleighDepth, float a_mieDepth, float a_mieG)
	{
		const float x = 0.75f * ((std::max)(a_rayleighDepth, 0.0f) + (1.0f - a_mieG) * (std::max)(a_mieDepth, 0.0f));
		return x / (1.0f + x);
	}

	// The sky's level irradiance over a closed deck (weather framework W3.7). The clear-sky LUTs give it
	// (a_skyTop) over a ground of albedo a_albedo, the air above reflecting a_airCamera of what the ground sends up; over a
	// deck the air sees the deck's top instead, which reflects a_beamReflected of the beams (a_beamTop their level
	// irradiance) and a_skyReflectance of the sky's light, and the air above it reflects a_airTop of that back down. The
	// surface-atmosphere coupling, the light reflected between them 1 / (1 - S R) (Tanre et al. 1979; the 6S code): the
	// ground's bounce taken out to first order, the deck top's put in. Without air (a_airTop and a_airCamera 0) the clear
	// sky's; with a top as reflective as the ground, the clear sky's too.
	[[nodiscard]] inline float SkyOverDeck(float a_skyTop, float a_beamTop, float a_beamReflected, float a_skyReflectance, float a_albedo, float a_airTop, float a_airCamera)
	{
		const float bounce = a_airCamera * std::clamp(a_albedo, 0.0f, 1.0f);
		const float clear = (std::max)(a_skyTop * (1.0f - bounce) - bounce * a_beamTop, 0.0f);
		return (clear + a_airTop * a_beamReflected) / (1.0f - std::clamp(a_airTop * a_skyReflectance, 0.0f, 0.99f));
	}

	// The CIE standard overcast sky (Moon and Spencer 1942; CIE S 011): the base's radiance at zenith cosine a_cos per unit
	// of the level irradiance it gives, 3 (1 + 2 cos) / (7 pi); the horizon a third of the zenith. Physical units; FO4's
	// radiance carries pi more.
	[[nodiscard]] inline float OvercastRadiance(float a_cos)
	{
		return 3.0f * (1.0f + 2.0f * std::clamp(a_cos, 0.0f, 1.0f)) / (7.0f * 3.14159265f);
	}

	// The volumetric clouds' deck (FO4/Atmosphere/VolumetricClouds.hlsli DeckShare): the share of the sky it covers,
	// smoothstep(0.6, 0.9) of the coverage, the clouds' own remap (the thresholds are estimates of where their cells close
	// up, not measured).
	[[nodiscard]] inline float DeckShare(float a_coverage)
	{
		const float x = std::clamp((a_coverage - 0.6f) / 0.3f, 0.0f, 1.0f);
		return x * x * (3.0f - 2.0f * x);
	}

	// The deck the single-layer UDS volumetric clouds draw for a low layer (coverage, CloudErosion, LowDensity per km,
	// bottom and top in km): its share of the sky, effective optical top (90th percentile of UDS vertical extinction),
	// vertical optical depth tau, and mean normalized density for shadow rays past the 3.2 km sample reach.
	//
	// Measured directly on the deployed UDS assets (uds_formation_256x256x128_rg8.uvol + uds_cloud_profile_64x256_rgba8.uvol,
	// 8 Z-slices x 64x64 columns x 64 height steps, mean 3D erosion 0.1474 * erosion * profile.b, thickness-conserving
	// 10000 / (thickness / 0.7) * g^3 at LowDensity = 200 / km matching VolumetricClouds.hlsli):
	//   - tau is strictly invariant to LowThickness (matching VolumetricClouds.hlsli) and scales linearly with
	//     clamp(LowDensity / 200, 0, 3);
	//   - erosion response tau(c, e) = tau(c, 1.2) * exp(-k(c) * (e - 1.2)) matches exact .uvol integration within 3.7%
	//     across CloudErosion in [0.2, 2.0] and within 1.1% for overcast/rain (coverage >= 0.90);
	//   - meanDensity * extinction * (top - bottom) == opticalDepth so shadow rays past lightReach match the UDS column.
	struct Deck
	{
		float share = 0.0f;
		float meanDensity = 0.0f;
		float bottom = 0.0f;
		float top = 0.0f;
		Layer layer{};
	};

	[[nodiscard]] inline Deck LowDeck(float a_coverage, float a_erosion, float a_extinction, float a_bottom, float a_top)
	{
		Deck deck;
		const float cov = std::clamp(a_coverage, 0.0f, 1.0f);
		deck.share = DeckShare(cov);
		deck.bottom = a_bottom;
		const float thickness = (std::max)(a_top - a_bottom, 0.0f);
		if (deck.share <= 0.0f || !(a_extinction > 0.0f) || !(thickness > 0.0f)) {
			deck.top = a_bottom;
			return deck;
		}
		struct Knot
		{
			float cov;
			float tau200;  // mean vertical tau at LowDensity = 200 / km, CloudErosion = 1.2
			float kErode;  // exponential erosion slope around CloudErosion = 1.2
			float h90;     // 90th-percentile extinction height fraction of thickness
		};
		static constexpr std::array<Knot, 7> kUdsKnots{ {
			{ 0.60f, 3.22f, 0.788f, 0.30f },
			{ 0.70f, 4.63f, 0.768f, 0.34f },
			{ 0.80f, 6.93f, 0.732f, 0.38f },
			{ 0.90f, 11.74f, 0.658f, 0.43f },
			{ 0.95f, 17.91f, 0.574f, 0.46f },
			{ 0.98f, 25.65f, 0.484f, 0.49f },
			{ 1.00f, 32.30f, 0.418f, 0.51f },
		} };
		Knot sample = kUdsKnots.back();
		if (cov <= kUdsKnots.front().cov) {
			sample = kUdsKnots.front();
		} else {
			for (std::size_t i = 1; i < kUdsKnots.size(); ++i) {
				if (cov <= kUdsKnots[i].cov) {
					const float t = (cov - kUdsKnots[i - 1].cov) / (kUdsKnots[i].cov - kUdsKnots[i - 1].cov);
					sample = {
						cov,
						std::lerp(kUdsKnots[i - 1].tau200, kUdsKnots[i].tau200, t),
						std::lerp(kUdsKnots[i - 1].kErode, kUdsKnots[i].kErode, t),
						std::lerp(kUdsKnots[i - 1].h90, kUdsKnots[i].h90, t),
					};
					break;
				}
			}
		}
		const float erosion = std::clamp(a_erosion, 0.05f, 3.0f);
		const float densityScale = std::clamp(a_extinction / 200.0f, 0.0f, 3.0f);
		deck.layer.opticalDepth = sample.tau200 * std::exp(-sample.kErode * (erosion - 1.2f)) * densityScale;
		deck.top = a_bottom + sample.h90 * thickness;
		deck.meanDensity = deck.layer.opticalDepth / ((std::max)(deck.top - deck.bottom, 0.1f) * (std::max)(a_extinction, 1.0f));
		return deck;
	}

	// How the deck passes one light at zenith cosine a_mu0, per unit of its level irradiance above the deck: unscattered
	// and scattered through. Under the deck only; the gaps pass all of it.
	struct Passage
	{
		float direct = 1.0f;
		float diffuse = 0.0f;
	};

	[[nodiscard]] inline Passage Pass(const Layer& a_layer, float a_mu0)
	{
		if (a_mu0 <= 0.0f)
			return { 0.0f, 0.0f };
		return { DirectTransmittance(a_layer, a_mu0), DiffuseTransmittance(a_layer, a_mu0) };
	}
}
