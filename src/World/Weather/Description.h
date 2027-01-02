#pragma once

#include "Settings/SettingsSchema.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string_view>

// The weather core's description of a weather (plan 四.3, W2): what the sky holds, not how a renderer draws it. Three cloud
// slots by height, each a genus and its amount, how much of the weather's own authored sky it keeps, and the air: its
// visibility and wind (W3.1). The data packs give it per template and weather ([templates.<name>.description],
// [weathers.<key>.description]); your edits are kept in [weather.description]. Below the templates, the record level gives
// what the weather's own record says about the air (Analyzer.h ReadAirParameters), so the packs and your edits still set it.
//
// W2's renderers: the volumetric clouds draw the low slot by its form, the photo layers the middle slot's altocumulus and
// the high slot's cirrus. The other genera are descriptions the cloud stack draws from W3 on (W3.6: the cloud stack
// draws every middle and high genus, each genus's share blending on its own, UpperGenera). A genus switches halfway
// through a transition while the amounts blend, so W2's templates keep altocumulus and cirrus in their slots, at coverage
// 0 where a weather has none, and the photo layers fade as they did.
namespace cs::weather
{
	enum class LowGenus : std::uint8_t
	{
		kNone,
		kCumulus,
		kStratocumulus,
		kStratus,
		kNimbostratus,
		kCumulonimbus
	};

	enum class MiddleGenus : std::uint8_t
	{
		kNone,
		kAltocumulus,
		kAltostratus
	};

	enum class HighGenus : std::uint8_t
	{
		kNone,
		kCirrus,
		kCirrostratus,
		kCirrocumulus
	};

	inline constexpr std::array kLowGenera{
		settings::Choice<LowGenus>{ "none", LowGenus::kNone },
		settings::Choice<LowGenus>{ "cumulus", LowGenus::kCumulus },
		settings::Choice<LowGenus>{ "stratocumulus", LowGenus::kStratocumulus },
		settings::Choice<LowGenus>{ "stratus", LowGenus::kStratus },
		settings::Choice<LowGenus>{ "nimbostratus", LowGenus::kNimbostratus },
		settings::Choice<LowGenus>{ "cumulonimbus", LowGenus::kCumulonimbus }
	};

	inline constexpr std::array kMiddleGenera{
		settings::Choice<MiddleGenus>{ "none", MiddleGenus::kNone },
		settings::Choice<MiddleGenus>{ "altocumulus", MiddleGenus::kAltocumulus },
		settings::Choice<MiddleGenus>{ "altostratus", MiddleGenus::kAltostratus }
	};

	inline constexpr std::array kHighGenera{
		settings::Choice<HighGenus>{ "none", HighGenus::kNone },
		settings::Choice<HighGenus>{ "cirrus", HighGenus::kCirrus },
		settings::Choice<HighGenus>{ "cirrostratus", HighGenus::kCirrostratus },
		settings::Choice<HighGenus>{ "cirrocumulus", HighGenus::kCirrocumulus }
	};

	// The clouds' defaults are the fair template's (the NWS "mostly clear", 6f69543b): every template sets the clouds, so
	// they show only where no level sets a field. The air's are a calm clear day, what interiors get (the record level gives
	// every weather its own): the near veil's start, the haze's reach and top and the fog layer's depth are estimates; the
	// aerosol's albedo and asymmetry are UE SkyAtmosphere's defaults (SkyAtmosphereComponent.cpp: Mie scattering 0.003996
	// and absorption 0.000444 per km, an albedo of 0.9; anisotropy 0.8).
	struct Description
	{
		LowGenus lowGenus = LowGenus::kCumulus;
		float lowCoverage = 0.15f;
		float lowForm = 0.9f;
		float lowBase = 1.5f;
		float lowThickness = 2.2f;
		float lowDensity = 200.0f;
		MiddleGenus middleGenus = MiddleGenus::kAltocumulus;
		float middleCoverage = 0.05f;
		HighGenus highGenus = HighGenus::kCirrus;
		float highCoverage = 0.4f;
		float middleOpticalDepth = 0.0f;
		float highOpticalDepth = 0.0f;
		float highPristineCrystals = 0.0f;
		float authoredSky = 0.0f;
		float visibility = 1.0f;
		float visibilityNight = 1.0f;
		float windSpeed = 0.0f;
		float windDirection = 0.0f;
		float fogMist = 0.0f;
		float fogMistNight = 0.0f;
		float fogMistStart = 15.0f;
		float fogMistStartNight = 15.0f;
		float fogMaxOpacity = 1.0f;
		float fogMaxOpacityNight = 1.0f;
		float fogReach = 8.0f;
		float fogReachNight = 8.0f;
		float hazeTop = 0.2f;
		float hazeTopNight = 0.2f;
		float fogLayerExtinction = 0.0f;
		float fogLayerDepth = 0.3f;
		float aerosolAlbedo = 0.9f;
		float aerosolAsymmetry = 0.8f;
		float aerosolAngstrom = 0.0f;
		// Spectral scattering selectivity of suspended particulates (neutral [1, 1, 1]; non-neutral tints physical
		// Mie scattering & absorption per channel for volumetric radstorms / dust storms without 2D sky fallback).
		settings::Float3 aerosolTint{ 1.0f, 1.0f, 1.0f };
		// Particulate albedo tint mixed into low volumetric clouds (neutral [1, 1, 1] for pure water droplets).
		settings::Float3 cloudTint{ 1.0f, 1.0f, 1.0f };
		// Physical lightning discharge plasma spectrum (default [0.78, 0.85, 1.0] N II / O II ~25,000 K air plasma).
		settings::Float3 lightningColor{ 0.78f, 0.85f, 1.0f };
	};

	inline constexpr settings::Schema kDescriptionSchema{
		std::tuple{
			settings::ChoiceField{ "LowGenus", "Low clouds", &Description::lowGenus, kLowGenera }.Help("Metadata label for the low clouds' genus (bases below about 2 km); 3D volumetric clouds are shaped by coverage, base, thickness, density, and the Atmosphere cloud morphology parameters rather than this label. Set LowCoverage = 0 to turn off low clouds."),
			settings::Field{ "LowCoverage", "Low clouds: coverage", &Description::lowCoverage, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("The share of the sky the low clouds cover, before the global coverage scale."),
			settings::Field{ "LowForm", "Low clouds: form", &Description::lowForm, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Legacy stratiform-to-cumuliform form hint kept for pack compatibility; 3D volumetric clouds use Atmosphere CloudErosion, CloudWisps, CloudFloorVariation, and CloudMacroVariation instead."),
			settings::Field{ "LowBase", "Low clouds: base", &Description::lowBase, settings::Range{ 0.2f, 10.0f }, settings::Range{ 0.3f, 6.0f } }.Help("Kilometres above the ground to the low clouds' base."),
			settings::Field{ "LowThickness", "Low clouds: thickness", &Description::lowThickness, settings::Range{ 0.1f, 10.0f }, settings::Range{ 0.3f, 8.0f } }.Help("Kilometres from the low clouds' base to their top."),
			settings::Field{ "LowDensity", "Low clouds: density", &Description::lowDensity, settings::Range{ 0.0f, 600.0f }, settings::Range{ 1.0f, 600.0f } }.Help("Extinction per km at full density."),
			settings::ChoiceField{ "MiddleGenus", "Middle clouds", &Description::middleGenus, kMiddleGenera }.Help("The middle clouds' genus (2 to 6 km), drawn as a sheet at 4.3 km: altocumulus in patches, altostratus as a veil."),
			settings::Field{ "MiddleCoverage", "Middle clouds: coverage", &Description::middleCoverage, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("The middle clouds' share of the sky."),
			settings::Field{ "MiddleOpticalDepth", "Middle clouds: optical depth", &Description::middleOpticalDepth, settings::Range{ 0.0f, 60.0f }, settings::Range{ 0.0f, 30.0f } }.Help("The middle clouds' vertical optical depth in visible light where they are thickest (their texture's white cores; most of the layer is thinner): how much of the sun shows through them and how grey they turn. 0 takes the genus's typical value: altocumulus 2, altostratus 6. The ISCCP sorts middle clouds by it (Rossow and Schiffer 1999): altocumulus below 3.6, altostratus 3.6 to 23; a thin altostratus shows the sun as through ground glass, a thick one hides it. Weather framework W3.6."),
			settings::ChoiceField{ "HighGenus", "High clouds", &Description::highGenus, kHighGenera }.Help("The high clouds' genus (6 to 12 km), drawn as an ice sheet at 8.5 km: cirrus and cirrocumulus in patches and fibres, cirrostratus as a veil."),
			settings::Field{ "HighCoverage", "High clouds: coverage", &Description::highCoverage, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("The high clouds' share of the sky."),
			settings::Field{ "HighOpticalDepth", "High clouds: optical depth", &Description::highOpticalDepth, settings::Range{ 0.0f, 30.0f }, settings::Range{ 0.0f, 10.0f } }.Help("The same for the high clouds. 0 takes the genus's typical value: cirrus 0.8, cirrostratus 1.5, cirrocumulus 1. Ice clouds are thin: cirrus from 0.03 (barely visible) to about 3, and a cirrostratus veil shows halos only below about 3 (Sassen and Cho 1992). Weather framework W3.6."),
			settings::Field{ "HighPristineCrystals", "High clouds: pristine crystals", &Description::highPristineCrystals, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("The share of the high ice cloud's scattering by pristine crystals (smooth, regular hexagonal columns and plates), which refract the light through two side faces into the 22 degree halo; the rest are distorted or rough and scatter smoothly. A halo shows above about 0.1 (van Diedenhoven 2014), and at least a quarter of cirrus show one (Forster and Mayer 2022). 0 takes the genus's typical value: cirrostratus 0.2, cirrus 0.1, cirrocumulus 0.05; a small value such as 0.01 for rough crystals. Weather framework W3.6."),
			settings::Field{ "AuthoredSky", "Authored sky", &Description::authoredSky, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("1 keeps the weather's own 2D layers and authored sky: the volumetric clouds are suppressed (radiation storms, dust and other tinted skies)."),
			settings::Field{ "Visibility", "Visibility by day", &Description::visibility, settings::Range{ 0.01f, 10.0f }, settings::Range{ 0.05f, 2.0f } }.Help("How far you see through the air by day against the climate's clear sky: 1 as far, 0.5 half as far, which is twice the haze (the extinction goes as one over the visibility). The weather's record gives it from its fog distance, within 0.125 to 1.33."),
			settings::Field{ "VisibilityNight", "Visibility by night", &Description::visibilityNight, settings::Range{ 0.01f, 10.0f }, settings::Range{ 0.05f, 2.0f } }.Help("The same at night: many weathers bring the fog closer after dark. Between the two the visibility follows the sun, as the game's fog distance does."),
			settings::Field{ "WindSpeed", "Wind speed", &Description::windSpeed, settings::Range{ 0.0f, 80.0f }, settings::Range{ 0.0f, 30.0f } }.Help("Metres a second at 10 m above the ground; higher up it grows on a 1/7 power law, about twice that at 1.5 km. The clouds drift with the wind at their base, the fog's grain with the ground's. The weather's record gives it."),
			settings::Field{ "WindDirection", "Wind direction", &Description::windDirection, settings::Range{ 0.0f, 360.0f }, settings::Range{ 0.0f, 360.0f } }.Help("Where the wind blows to, degrees clockwise from north. A transition turns it the short way round."),
			settings::Field{ "FogMist", "Near veil by day", &Description::fogMist, settings::Range{ 0.0f, 10.0f }, settings::Range{ 0.0f, 3.0f } }.Help("The veil the game's fog lays at once where it starts (Near veil starts) by day, as an optical depth: 0.25 a fifth of the way to the fog's colour (clear days), 1.2 seventy percent (NAC's fog weather). Not a medium: the immediate fade of the game's fog curves, which no physical fog gives; it lies about you wherever you stand and leaves the sky alone. The weather's record gives it. Weather framework W3.3."),
			settings::Field{ "FogMistNight", "Near veil by night", &Description::fogMistNight, settings::Range{ 0.0f, 10.0f }, settings::Range{ 0.0f, 3.0f } }.Help("The same at night; between the two it follows the sun, as the visibility does."),
			settings::Field{ "FogMistStart", "Near veil starts by day", &Description::fogMistStart, settings::Range{ 0.0f, 1000.0f }, settings::Range{ 0.0f, 300.0f } }.Help("Metres from the camera where the game's fog starts by day: the veil fades in from there over as far again (at least 30 m), and nothing nearer is veiled. The weather's record gives it (its fog's near distance: 14 m in most weathers). Weather framework W3.3."),
			settings::Field{ "FogMistStartNight", "Near veil starts by night", &Description::fogMistStartNight, settings::Range{ 0.0f, 1000.0f }, settings::Range{ 0.0f, 300.0f } }.Help("The same at night."),
			settings::Field{ "FogMaxOpacity", "Haze's greatest opacity by day", &Description::fogMaxOpacity, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.05f, 1.0f } }.Help("The most the haze and the veil hide of what lies behind them by day, however far: the game's fog never hides distant terrain entirely (0.85 on clear days). The game's look, not a physical medium's. The weather's record gives it. Weather framework W3.3."),
			settings::Field{ "FogMaxOpacityNight", "Haze's greatest opacity by night", &Description::fogMaxOpacityNight, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.05f, 1.0f } }.Help("The same at night."),
			settings::Field{ "FogReach", "Haze's reach over the sky by day", &Description::fogReach, settings::Range{ 0.01f, 50.0f }, settings::Range{ 0.05f, 20.0f } }.Help("Kilometres the haze reaches in front of the sky along the horizon by day; higher up it stops at its top (Haze top). The weather's record gives it (its fog's far distance: 8.6 km on NAC's clear days, 0.12 km in the radiation storms, whose authored sky shows through). Weather framework W3.3."),
			settings::Field{ "FogReachNight", "Haze's reach over the sky by night", &Description::fogReachNight, settings::Range{ 0.01f, 50.0f }, settings::Range{ 0.05f, 20.0f } }.Help("The same at night."),
			settings::Field{ "HazeTop", "Haze top by day", &Description::hazeTop, settings::Range{ 0.0f, 10.0f }, settings::Range{ 0.0f, 2.0f } }.Help("The world height (km) the haze near the ground reaches up to over the sky by day: the air close to the ground holds the haze, so the sky overhead stays clear while the horizon fades. Where the camera stands higher, the haze over the sky still reaches 200 m above it. The weather's record gives it (its fog's height range: 0.36 km on clear days, 0.21 overcast). Weather framework W3.3."),
			settings::Field{ "HazeTopNight", "Haze top by night", &Description::hazeTopNight, settings::Range{ 0.0f, 10.0f }, settings::Range{ 0.0f, 2.0f } }.Help("The same at night."),
			settings::Field{ "FogLayerExtinction", "Fog layer: extinction", &Description::fogLayerExtinction, settings::Range{ 0.0f, 50.0f }, settings::Range{ 0.0f, 20.0f } }.Help("Extinction per km of the fog layer, water droplets lying on the ground, in the world's distances as the haze's: you see 3.912 over it km through it (Koschmieder), 2 km at 2. 0: no fog layer (an extinction, not a visibility, so a transition thickens it evenly). Unlike the haze its droplets do not absorb, scatter strongly forward and are grey; above you they hide the clouds and the sun as the layer deepens, and turn their light into the even light of a foggy day, as a cloud deck does. The game's records hold no such value: the fog template gives it. Weather framework W3.3."),
			settings::Field{ "FogLayerDepth", "Fog layer: depth", &Description::fogLayerDepth, settings::Range{ 0.01f, 5.0f }, settings::Range{ 0.01f, 2.0f } }.Help("Kilometres the fog layer reaches above the ground wherever you stand: its optical depth over you is its extinction times this, which sets how much of the sky and the sun shows through. Weather framework W3.3."),
			settings::Field{ "AerosolAlbedo", "Aerosol: albedo", &Description::aerosolAlbedo, settings::Range{ 0.1f, 1.0f }, settings::Range{ 0.5f, 1.0f } }.Help("The share of the haze's extinction that scatters rather than absorbs (single-scattering albedo at 550 nm), for the sky's haze and the haze over the world alike. OPAC's mixtures (Hess, Koepke and Schult 1998): clean continental 0.97, average continental 0.93, urban 0.82, desert 0.89, clean maritime 1.0; 0.9 the sky's former constant (UE SkyAtmosphere's default). Weather framework W3.3."),
			settings::Field{ "AerosolAsymmetry", "Aerosol: forward scattering", &Description::aerosolAsymmetry, settings::Range{ 0.0f, 0.98f }, settings::Range{ 0.0f, 0.95f } }.Help("The haze particles' asymmetry g (Henyey-Greenstein): how strongly they scatter forward, brightening the haze toward the sun. OPAC: continental and urban 0.69-0.71, desert 0.73, maritime 0.77; 0.8 the sky's former constant (UE SkyAtmosphere's default; the world's haze took 0.5 before W3.3). Weather framework W3.3."),
			settings::Field{ "AerosolAngstrom", "Aerosol: colour (Angstrom)", &Description::aerosolAngstrom, settings::Range{ -1.0f, 4.0f }, settings::Range{ -0.5f, 2.5f } }.Help("How the haze's scattering falls with wavelength, as wavelength to the minus this power (Angstrom): 0 grey, as before; small particles (continental, urban, smoke: 1.1-1.4) scatter blue more and redden the low sun, large ones (desert dust, sea salt: 0.1-0.2) stay grey. Weather framework W3.3."),
			settings::Float3Field<Description>{ "AerosolTint", "Luminance-normalized spectral scattering selectivity of suspended particulates (default [1, 1, 1] neutral). Drives per-channel Mie scattering & absorption across sky LUTs, fog, and volumetric godrays for 3D volumetric radstorms and dust storms.", &Description::aerosolTint, settings::Range{ 0.2f, 2.0f } },
			settings::Float3Field<Description>{ "CloudTint", "Suspended particulate (ash/dust) scattering albedo tint inside low volumetric clouds (default [1, 1, 1] pure water droplets).", &Description::cloudTint, settings::Range{ 0.3f, 1.5f } },
			settings::Float3Field<Description>{ "LightningColor", "RGB emission spectrum of thunderstorm lightning discharges across 3D bolts, volumetric cloud internal flashes, froxels, water reflections, and indoor window sync (default [0.78, 0.85, 1.0] ~25,000 K air plasma).", &Description::lightningColor, settings::Range{ 0.0f, 2.0f } } }
	};

	inline constexpr std::array<std::string_view, 36> kDescriptionVariables{
		"LowGenus", "LowCoverage", "LowForm", "LowBase", "LowThickness", "LowDensity", "MiddleGenus", "MiddleCoverage", "MiddleOpticalDepth", "HighGenus", "HighCoverage",
		"HighOpticalDepth", "HighPristineCrystals", "AuthoredSky",
		"Visibility", "VisibilityNight", "WindSpeed", "WindDirection", "FogMist", "FogMistNight", "FogMistStart", "FogMistStartNight", "FogMaxOpacity", "FogMaxOpacityNight", "FogReach",
		"FogReachNight", "HazeTop", "HazeTopNight", "FogLayerExtinction", "FogLayerDepth", "AerosolAlbedo", "AerosolAsymmetry", "AerosolAngstrom",
		"AerosolTint", "CloudTint", "LightningColor"
	};

	// The description's art (weather framework W3.7, VariableKind): the authored sky's share (keep_layers, the one explicit
	// authored look) and the game's fog look, which no physical medium gives (the near veil, where it starts, the haze's
	// greatest opacity and its reach over the sky; the record gives them). The rest describes the sky's clouds and air.
	inline constexpr std::array<std::string_view, 9> kDescriptionArtVariables{
		"AuthoredSky", "FogMist", "FogMistNight", "FogMistStart", "FogMistStartNight", "FogMaxOpacity", "FogMaxOpacityNight", "FogReach", "FogReachNight"
	};

	// What the block's straight blend through a transition (Block::Evaluate) gets wrong: the wind direction turns the short
	// way round, so 350 to 10 degrees passes north, not south.
	inline void FinishBlend(const Description& a_from, const Description& a_to, float a_factor, Description& a_result)
	{
		const float turn = std::fmod(a_to.windDirection - a_from.windDirection + 540.0f, 360.0f) - 180.0f;
		a_result.windDirection = std::fmod(a_from.windDirection + turn * a_factor + 360.0f, 360.0f);
	}

	// The visibility between night (0) and day (1): the distance itself blends, as the game blends its fog's.
	[[nodiscard]] inline float VisibilityAt(const Description& a_description, float a_day)
	{
		return std::lerp(a_description.visibilityNight, a_description.visibility, std::clamp(a_day, 0.0f, 1.0f));
	}

	// The near veil, where it starts (m), the haze's greatest opacity, its reach over the sky and its top (km) between night
	// (0) and day (1), as the visibility.
	[[nodiscard]] inline float MistAt(const Description& a_description, float a_day)
	{
		return std::lerp(a_description.fogMistNight, a_description.fogMist, std::clamp(a_day, 0.0f, 1.0f));
	}

	[[nodiscard]] inline float MistStartAt(const Description& a_description, float a_day)
	{
		return std::lerp(a_description.fogMistStartNight, a_description.fogMistStart, std::clamp(a_day, 0.0f, 1.0f));
	}

	[[nodiscard]] inline float ReachAt(const Description& a_description, float a_day)
	{
		return std::lerp(a_description.fogReachNight, a_description.fogReach, std::clamp(a_day, 0.0f, 1.0f));
	}

	[[nodiscard]] inline float HazeTopAt(const Description& a_description, float a_day)
	{
		return std::lerp(a_description.hazeTopNight, a_description.hazeTop, std::clamp(a_day, 0.0f, 1.0f));
	}

	[[nodiscard]] inline float MaxOpacityAt(const Description& a_description, float a_day)
	{
		return std::lerp(a_description.fogMaxOpacityNight, a_description.fogMaxOpacity, std::clamp(a_day, 0.0f, 1.0f));
	}

	// The wind (m/s) at a height in km above the ground: the 10 m wind on the 1/7 power law of a neutral atmosphere over
	// open land (Hellmann), 2.05 times it at 1.5 km.
	[[nodiscard]] inline float WindAt(const Description& a_description, float a_heightKm)
	{
		return a_description.windSpeed * std::pow((std::max)(a_heightKm, 0.01f) / 0.01f, 1.0f / 7.0f);
	}

	// The genera's typical vertical optical depth where the layer is thickest, for an optical depth of 0 (the fields' help).
	[[nodiscard]] constexpr float TypicalOpticalDepth(MiddleGenus a_genus)
	{
		return a_genus == MiddleGenus::kAltostratus ? 6.0f : 2.0f;
	}

	[[nodiscard]] constexpr float TypicalOpticalDepth(HighGenus a_genus)
	{
		return a_genus == HighGenus::kCirrostratus ? 1.5f : a_genus == HighGenus::kCirrocumulus ? 1.0f :
		                                                                                          0.8f;
	}

	// The ice genera's typical share of pristine crystals, for a share of 0 (the field's help).
	[[nodiscard]] constexpr float TypicalPristineCrystals(HighGenus a_genus)
	{
		return a_genus == HighGenus::kCirrostratus ? 0.2f : a_genus == HighGenus::kCirrocumulus ? 0.05f :
		                                                                                          0.1f;
	}

	// The middle and high clouds by genus (weather framework W3.6): each genus's share of the sky and its optical depth where
	// thickest, in the order of UpperGenus. A slot holds one genus at a time; through a transition (Blend) each genus's share
	// blends on its own, so the one leaving fades while the one arriving grows, where the slot's genus switches halfway.
	enum class UpperGenus : std::uint8_t
	{
		kAltocumulus,
		kAltostratus,
		kCirrus,
		kCirrostratus,
		kCirrocumulus,
		kCount
	};

	struct UpperGenera
	{
		std::array<float, static_cast<std::size_t>(UpperGenus::kCount)> share{};
		std::array<float, static_cast<std::size_t>(UpperGenus::kCount)> opticalDepth{};  // 0 where the genus is not in its slot
		std::array<float, static_cast<std::size_t>(UpperGenus::kCount)> pristine{};      // the ice genera's pristine crystals
	};

	[[nodiscard]] inline UpperGenera UpperGeneraOf(const Description& a_description)
	{
		UpperGenera genera;
		const auto put = [&genera](UpperGenus a_genus, float a_share, float a_set, float a_typical) {
			const auto index = static_cast<std::size_t>(a_genus);
			genera.share[index] = std::clamp(a_share, 0.0f, 1.0f);
			genera.opticalDepth[index] = a_set > 0.0f ? a_set : a_typical;
		};
		if (a_description.middleGenus != MiddleGenus::kNone)
			put(a_description.middleGenus == MiddleGenus::kAltostratus ? UpperGenus::kAltostratus : UpperGenus::kAltocumulus, a_description.middleCoverage,
				a_description.middleOpticalDepth, TypicalOpticalDepth(a_description.middleGenus));
		if (a_description.highGenus != HighGenus::kNone) {
			const auto genus = a_description.highGenus == HighGenus::kCirrostratus ? UpperGenus::kCirrostratus :
			                   a_description.highGenus == HighGenus::kCirrocumulus ? UpperGenus::kCirrocumulus :
			                                                                         UpperGenus::kCirrus;
			put(genus, a_description.highCoverage, a_description.highOpticalDepth, TypicalOpticalDepth(a_description.highGenus));
			genera.pristine[static_cast<std::size_t>(genus)] = a_description.highPristineCrystals > 0.0f ? (std::min)(a_description.highPristineCrystals, 1.0f) :
			                                                                                               TypicalPristineCrystals(a_description.highGenus);
		}
		return genera;
	}

	// Through a transition: the shares blend; a genus in both weathers blends its optical depth, one in either keeps its own.
	[[nodiscard]] inline UpperGenera Blend(const UpperGenera& a_from, const UpperGenera& a_to, float a_factor)
	{
		const float factor = std::clamp(a_factor, 0.0f, 1.0f);
		UpperGenera genera;
		for (std::size_t i = 0; i < genera.share.size(); ++i) {
			genera.share[i] = std::lerp(a_from.share[i], a_to.share[i], factor);
			const float from = a_from.opticalDepth[i], to = a_to.opticalDepth[i];
			genera.opticalDepth[i] = from > 0.0f && to > 0.0f ? std::lerp(from, to, factor) : (std::max)(from, to);
			const float pristineFrom = a_from.pristine[i], pristineTo = a_to.pristine[i];
			genera.pristine[i] = pristineFrom > 0.0f && pristineTo > 0.0f ? std::lerp(pristineFrom, pristineTo, factor) : (std::max)(pristineFrom, pristineTo);
		}
		return genera;
	}

	// A genus's name as the packs write it.
	template <class Genus, std::size_t N>
	[[nodiscard]] constexpr std::string_view GenusName(const std::array<settings::Choice<Genus>, N>& a_choices, Genus a_genus)
	{
		for (const auto& choice : a_choices) {
			if (choice.value == a_genus)
				return choice.text;
		}
		return "unknown";
	}
}
