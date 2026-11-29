#pragma once

#include "Settings/SettingsSchema.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace cs::features::post_processing
{
	// Upstream ColorGrading's tone mappers: the TONEMAP_FUNC each LUT is generated with, the color space index
	// (ColorSpace.h) it takes and returns in SDR and with HDR Display, and upstream's default parameters.
	struct Tonemapper
	{
		std::string_view name;
		std::string_view function;
		int input;
		int output;
		bool supportsHDR;
		int inputHDR;
		int outputHDR;
		std::array<float, 8> defaults;
	};

	inline constexpr std::array kTonemappers{
		Tonemapper{ "GT7", "GT7ToneMapping", 2, 2, true, 2, 2, { 1.f, 0.f, 1000.f, 0.f, 0.f, 0.f, 0.f, 0.f } },
		Tonemapper{ "AgX Minimal", "AgxMinimal", 0, 0, false, 0, 0, { 1.f, 1.f, 1.f, 0.f, 1.f, 0.f, 0.f, 0.f } },
		Tonemapper{ "ACES", "ACESTonemap", 0, 0, true, 2, 2, { 1.f, 0.0001f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f } },
		Tonemapper{ "Frostbite", "FrostbiteTonemap", 0, 0, true, 2, 2, { 1.f, 0.25f, 0.3f, 0.6f, 0.f, 0.f, 0.f, 0.f } },
		Tonemapper{ "Neutwo", "NeutwoTonemap", 0, 0, true, 2, 2, { 1.f, 100.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f } },
		Tonemapper{ "PsychoV", "PsychoVTonemap", 0, 0, true, 0, 0, { 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f } },
		Tonemapper{ "Hermite Spline", "HermiteSplineTonemap", 0, 0, true, 2, 2, { 1.f, 100.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f } },
		Tonemapper{ "Uchimura", "UchimuraFilmic", 0, 0, true, 0, 0, { 1.f, 1.f, 1.f, .22f, 0.4f, 1.33f, 0.f, 0.f } },
		Tonemapper{ "Lottes", "LottesFilmic", 0, 0, true, 0, 0, { 1.f, 1.6f, 0.977f, 8.f, 0.18f, 0.267f, 0.f, 0.f } },
		Tonemapper{ "Reinhard Extended", "ReinhardExt", 0, 0, false, 0, 0, { 1.f, 2.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f } },
	};

	// A look fixes the tone mapper, exposure compensation and bloom mix; Custom leaves them to the user.
	struct Look
	{
		std::string_view name;
		std::uint32_t tonemapper;
		float exposureCompensation;
		float bloomIntensity;
	};

	// FO4 calibration (in-game A/B, 2026-11-29): ACES keeps skies and shadows; GT7 clips bright SDR skies; AgX maps
	// middle grey brighter, so it sits a stop lower.
	inline constexpr std::array kLooks{
		Look{ "ACES", 2, -0.5f, 0.004f },
		Look{ "GT7", 0, -0.5f, 0.004f },
		Look{ "AgX", 1, -1.0f, 0.004f },
	};
	inline constexpr std::uint32_t kCustomLook = static_cast<std::uint32_t>(kLooks.size());

	// Upstream HistogramAutoExposure, CODBloom and ColorGrading values unless noted. FO4 scene radiance has no
	// physical unit, so luminance limits are log2 of the FO4 scene value instead of upstream's EV100.
	struct Settings
	{
		// Index into kLooks, or kCustomLook.
		std::uint32_t look = 0;
		// Auto exposure: the 10-90 % trimmed log average of the focus area, adapted over time.
		bool autoExposure = true;
		// FO4: half a stop under upstream's middle grey target, which leaves bright skies too light.
		float exposureCompensation = -0.5f;
		// Vanilla clamps its exposure to luminances between 0.018 and 0.36 (-5.8 to -1.5); nights may go darker.
		float adaptationMin = -7.0f;
		float adaptationMax = 0.0f;
		float adaptSpeed = 1.5f;
		float adaptAreaWidth = 0.6f;
		float adaptAreaHeight = 0.6f;
		// Share of the histogram weight dropped below and kept up to before averaging. Upstream keeps 10-90 %;
		// ENB-style highlight metering (about 60-90 %) keeps bright skies and lamps from blowing out.
		float meteringLow = 0.1f;
		float meteringHigh = 0.9f;
		// Night (by game hour) and interiors: an offset on the look's exposure and their own darkest adaptation.
		float nightExposureOffset = 0.0f;
		float interiorExposureOffset = 0.0f;
		float adaptationMinNight = -7.0f;
		float adaptationMinInterior = -7.0f;
		// Bloom: thresholded mip chain, upsampled with the 3x3 tent and added before exposure.
		bool bloom = true;
		// log2 of the FO4 scene luminance; -10 keeps upstream's near-zero default.
		float bloomThreshold = -10.0f;
		float bloomRadius = 5.0f;
		// FO4: upstream's 0.01 veils the whole frame; FO4 radiance has little dynamic range, so most of it blooms.
		float bloomIntensity = 0.004f;
		// Grading LUT (64^3, ACEScg working space).
		// FO4: ACES (upstream GT7, which clips SDR skies).
		std::uint32_t tonemapper = 2;
		float gradingExposure = 0.0f;
		// Hundreds of kelvin; 65 is D65 (neutral).
		float temperature = 65.0f;
		float tint = 0.0f;
		float saturation = 1.0f;
		float vibrance = 1.0f;
		float contrast = 1.0f;
		settings::Float3 shadowsGain{ 1.0f, 1.0f, 1.0f };
		settings::Float3 midtonesGain{ 1.0f, 1.0f, 1.0f };
		settings::Float3 highlightsGain{ 1.0f, 1.0f, 1.0f };
		// FO4: imagespace saturation, brightness and contrast carry imagespace modifiers (VATS, low health), so
		// they apply in full, where upstream ignores them.
		// Creative LUT: a display-space LUT after the tone mapper, as ENB and ReShade apply theirs. A file in
		// Data\F4SE\Plugins\FO4CommunityShaders\PostProcessing\LUTs: a strip image (N*N by N, N = 16, 32 or 64,
		// ENB and ReShade layout) or an Adobe .cube.
		std::string creativeLut;
		float creativeLutStrength = 1.0f;
		float gameCinematic = 1.0f;
		float gameTint = 1.0f;
		float gameFade = 1.0f;
	};

	// Runs on every settings path: a look overrides the fields it fixes, and the metering range stays ordered.
	inline void Normalize(Settings& a_settings)
	{
		a_settings.meteringHigh = (std::max)(a_settings.meteringHigh, a_settings.meteringLow + 0.05f);
		if (a_settings.look >= kLooks.size())
			return;
		const auto& look = kLooks[a_settings.look];
		a_settings.tonemapper = look.tonemapper;
		a_settings.exposureCompensation = look.exposureCompensation;
		a_settings.bloomIntensity = look.bloomIntensity;
	}

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "Look", "Look", &Settings::look, {}, settings::Range{ 0u, kCustomLook } }.Help("Calibrated tone mapper, exposure and bloom; Custom unlocks them."),
			settings::Field{ "AutoExposure", "Auto exposure", &Settings::autoExposure }.Help("Meters the scene with a luminance histogram and adapts exposure over time."),
			settings::Field{ "ExposureCompensation", "Exposure compensation", &Settings::exposureCompensation, {}, settings::Range{ -6.0f, 6.0f } }.Help("Stops added to the metered exposure."),
			settings::Field{ "AdaptationMin", "Darkest adapted luminance", &Settings::adaptationMin, {}, settings::Range{ -16.0f, 8.0f } }.Help("log2 of the darkest scene luminance auto exposure brightens fully."),
			settings::Field{ "AdaptationMax", "Brightest adapted luminance", &Settings::adaptationMax, {}, settings::Range{ -16.0f, 8.0f } }.Help("log2 of the brightest scene luminance auto exposure darkens fully."),
			settings::Field{ "AdaptSpeed", "Adaptation speed", &Settings::adaptSpeed, {}, settings::Range{ 0.1f, 5.0f } }.Help("How fast exposure follows the scene."),
			settings::Field{ "AdaptAreaWidth", "Metering area width", &Settings::adaptAreaWidth, {}, settings::Range{ 0.05f, 1.0f } }.Help("Width of the centered metering area, as a fraction of the screen."),
			settings::Field{ "AdaptAreaHeight", "Metering area height", &Settings::adaptAreaHeight, {}, settings::Range{ 0.05f, 1.0f } }.Help("Height of the centered metering area, as a fraction of the screen."),
			settings::Field{ "MeteringLow", "Metering low cut", &Settings::meteringLow, {}, settings::Range{ 0.0f, 0.9f } }.Help("Share of the darkest histogram weight ignored by the metering."),
			settings::Field{ "MeteringHigh", "Metering high cut", &Settings::meteringHigh, {}, settings::Range{ 0.1f, 1.0f } }.Help("Histogram weight kept up to; above it the brightest pixels are ignored."),
			settings::Field{ "NightExposureOffset", "Night exposure offset", &Settings::nightExposureOffset, {}, settings::Range{ -4.0f, 4.0f } }.Help("Stops added at night (game hour), blended over dawn and dusk."),
			settings::Field{ "InteriorExposureOffset", "Interior exposure offset", &Settings::interiorExposureOffset, {}, settings::Range{ -4.0f, 4.0f } }.Help("Stops added in interiors."),
			settings::Field{ "AdaptationMinNight", "Darkest adapted luminance at night", &Settings::adaptationMinNight, {}, settings::Range{ -16.0f, 8.0f } }.Help("Lower lets nights brighten further."),
			settings::Field{ "AdaptationMinInterior", "Darkest adapted luminance in interiors", &Settings::adaptationMinInterior, {}, settings::Range{ -16.0f, 8.0f } }.Help("Lower lets dark interiors brighten further."),
			settings::Field{ "Bloom", "Bloom", &Settings::bloom }.Help("Call of Duty style mip chain bloom; replaces the vanilla bloom."),
			settings::Field{ "BloomThreshold", "Bloom threshold", &Settings::bloomThreshold, {}, settings::Range{ -16.0f, 8.0f } }.Help("log2 of the scene luminance below which nothing blooms."),
			settings::Field{ "BloomRadius", "Bloom radius", &Settings::bloomRadius, {}, settings::Range{ 1.0f, 10.0f } }.Help("Upsampling tent radius in texels."),
			settings::Field{ "BloomIntensity", "Bloom intensity", &Settings::bloomIntensity, {}, settings::Range{ 0.0f, 0.2f } }.Help("Share of the bloom mixed into the scene."),
			settings::Field{ "Tonemapper", "Tone mapper", &Settings::tonemapper, {}, settings::Range{ 0u, static_cast<std::uint32_t>(kTonemappers.size() - 1) } }.Help("Curve that maps scene light to the display."),
			settings::Field{ "GradingExposure", "Grading exposure", &Settings::gradingExposure, {}, settings::Range{ -4.0f, 4.0f } }.Help("Stops applied before the tone mapper."),
			settings::Field{ "Temperature", "White balance temperature", &Settings::temperature, {}, settings::Range{ 20.0f, 150.0f } }.Help("Source white in hundreds of kelvin; 65 is neutral."),
			settings::Field{ "Tint", "White balance tint", &Settings::tint, {}, settings::Range{ -1.0f, 1.0f } }.Help("Green to magenta shift of the source white."),
			settings::Field{ "Saturation", "Saturation", &Settings::saturation, {}, settings::Range{ 0.0f, 2.0f } }.Help("Oklch chroma scale."),
			settings::Field{ "Vibrance", "Vibrance", &Settings::vibrance, {}, settings::Range{ 0.0f, 2.0f } }.Help("Chroma scale weighted toward muted colors."),
			settings::Field{ "Contrast", "Contrast", &Settings::contrast, {}, settings::Range{ 0.0f, 2.0f } }.Help("Contrast around middle grey before the tone mapper."),
			settings::Float3Field<Settings>{ "ShadowsGain", "Shadows gain per channel.", &Settings::shadowsGain },
			settings::Float3Field<Settings>{ "MidtonesGain", "Midtones gain per channel.", &Settings::midtonesGain },
			settings::Float3Field<Settings>{ "HighlightsGain", "Highlights gain per channel.", &Settings::highlightsGain },
			settings::Field{ "CreativeLut", "Creative LUT file", &Settings::creativeLut }.Help("File name in Data/F4SE/Plugins/FO4CommunityShaders/PostProcessing/LUTs; empty for none."),
			settings::Field{ "CreativeLutStrength", "Creative LUT strength", &Settings::creativeLutStrength, {}, settings::Range{ 0.0f, 1.0f } }.Help("Blend between the graded image and the creative LUT."),
			settings::Field{ "GameCinematic", "Imagespace saturation, brightness and contrast", &Settings::gameCinematic, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much of the game's imagespace grading and its modifiers (VATS, low health) applies."),
			settings::Field{ "GameTint", "Imagespace tint", &Settings::gameTint, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much of the game's imagespace tint applies."),
			settings::Field{ "GameFade", "Imagespace fade", &Settings::gameFade, {}, settings::Range{ 0.0f, 1.0f } }.Help("How much of the game's fades to a color apply.") }
	};
}
