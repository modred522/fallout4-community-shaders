#pragma once

#include "Settings/SettingsSchema.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace cs::features::post_processing
{
	// One of a curve's parameters as upstream ColorGrading's per-curve sliders show it: its slot in the eight, name and
	// range. Slot 0, a scale on the curve's input, is every curve's and is left to the exposure settings.
	struct CurveParameter
	{
		std::uint32_t slot;
		std::string_view name;
		float min;
		float max;
	};

	namespace curve_parameters
	{
		inline constexpr std::array kAgX{ CurveParameter{ 1, "Slope", 0.0f, 2.0f }, CurveParameter{ 2, "Power", 0.0f, 2.0f },
			CurveParameter{ 3, "Offset", -1.0f, 1.0f }, CurveParameter{ 4, "Saturation", 0.0f, 2.0f } };
		inline constexpr std::array kACES{ CurveParameter{ 1, "Min luminance", 0.0001f, 1.0f } };
		inline constexpr std::array kFrostbite{ CurveParameter{ 1, "Rolloff start", 0.0f, 1.0f }, CurveParameter{ 2, "Saturation boost", 0.0f, 1.0f },
			CurveParameter{ 3, "Hue correction", 0.0f, 1.0f } };
		inline constexpr std::array kNeutwo{ CurveParameter{ 1, "Clip point", 1.0f, 100.0f } };
		inline constexpr std::array kPsychoV{ CurveParameter{ 1, "Highlights", 0.0f, 2.0f }, CurveParameter{ 2, "Shadows", 0.0f, 2.0f },
			CurveParameter{ 3, "Contrast", 0.01f, 2.0f }, CurveParameter{ 4, "Saturation", 0.0f, 2.0f }, CurveParameter{ 5, "Cone response", 0.0f, 2.0f },
			CurveParameter{ 6, "Gamut compression", 0.0f, 1.0f }, CurveParameter{ 7, "Compression", 0.0f, 2.0f } };
		inline constexpr std::array kHermiteSpline{ CurveParameter{ 1, "White clip", 1.0f, 500.0f } };
		inline constexpr std::array kUchimura{ CurveParameter{ 1, "Max brightness", 0.01f, 2.0f }, CurveParameter{ 2, "Contrast", 0.0f, 5.0f },
			CurveParameter{ 3, "Linear section start", 0.0f, 1.0f }, CurveParameter{ 4, "Linear section length", 0.01f, 0.99f },
			CurveParameter{ 5, "Black tightness shape", 1.0f, 3.0f }, CurveParameter{ 6, "Black tightness offset", 0.0f, 1.0f } };
		inline constexpr std::array kLottes{ CurveParameter{ 1, "Contrast", 1.0f, 2.0f }, CurveParameter{ 2, "Shoulder", 0.01f, 2.0f },
			CurveParameter{ 3, "Maximum HDR value", 1.0f, 10.0f }, CurveParameter{ 4, "Input mid-level", 0.0f, 1.0f },
			CurveParameter{ 5, "Output mid-level", 0.0f, 1.0f } };
		inline constexpr std::array kReinhardExtended{ CurveParameter{ 1, "White point", 0.0f, 10.0f } };
	}

	// Upstream ColorGrading's tone mappers: the TONEMAP_FUNC each LUT is generated with, the color space index
	// (ColorSpace.h) it takes and returns in SDR, upstream's default parameters and the ones its sliders edit.
	struct Tonemapper
	{
		std::string_view name;
		std::string_view function;
		int input;
		int output;
		std::array<float, 8> defaults;
		std::span<const CurveParameter> parameters{};
	};

	inline constexpr std::array kTonemappers{
		Tonemapper{ "GT7", "GT7ToneMapping", 2, 2, { 1.f, 0.f, 1000.f, 0.f, 0.f, 0.f, 0.f, 0.f } },
		Tonemapper{ "AgX Minimal", "AgxMinimal", 0, 0, { 1.f, 1.f, 1.f, 0.f, 1.f, 0.f, 0.f, 0.f }, curve_parameters::kAgX },
		Tonemapper{ "ACES", "ACESTonemap", 0, 0, { 1.f, 0.0001f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f }, curve_parameters::kACES },
		Tonemapper{ "Frostbite", "FrostbiteTonemap", 0, 0, { 1.f, 0.25f, 0.3f, 0.6f, 0.f, 0.f, 0.f, 0.f }, curve_parameters::kFrostbite },
		Tonemapper{ "Neutwo", "NeutwoTonemap", 0, 0, { 1.f, 100.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f }, curve_parameters::kNeutwo },
		Tonemapper{ "PsychoV", "PsychoVTonemap", 0, 0, { 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f }, curve_parameters::kPsychoV },
		Tonemapper{ "Hermite Spline", "HermiteSplineTonemap", 0, 0, { 1.f, 100.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f }, curve_parameters::kHermiteSpline },
		Tonemapper{ "Uchimura", "UchimuraFilmic", 0, 0, { 1.f, 1.f, 1.f, .22f, 0.4f, 1.33f, 0.f, 0.f }, curve_parameters::kUchimura },
		Tonemapper{ "Lottes", "LottesFilmic", 0, 0, { 1.f, 1.6f, 0.977f, 8.f, 0.18f, 0.267f, 0.f, 0.f }, curve_parameters::kLottes },
		Tonemapper{ "Reinhard Extended", "ReinhardExt", 0, 0, { 1.f, 2.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f }, curve_parameters::kReinhardExtended },
	};

	// A look fixes the tone mapper and bloom mix and sets a base exposure (the user's compensation adds to it); it may
	// also scale the grading contrast and saturation, fix the metering range and override the curve's parameters.
	// Custom leaves all of it to the user.
	struct Look
	{
		std::string_view name;
		std::uint32_t tonemapper;
		float exposure;
		float bloomIntensity;
		float contrast = 1.0f;
		float saturation = 1.0f;
		// Negative keeps the user's metering range.
		float meteringLow = -1.0f;
		float meteringHigh = -1.0f;
		// All zero keeps the tone mapper's default parameters.
		std::array<float, 8> params{};
	};

	// FO4 calibration (in-game A/B, 2026-11-29): ACES keeps skies and shadows; GT7 clips bright SDR skies; AgX maps
	// middle grey brighter, so it sits a stop lower. ENB-style follows ENB presets such as TKVF4: a flat base
	// (contrast and saturation 0.8, a soft Reinhard shoulder) for a strong creative LUT, metered on the highlights.
	inline constexpr std::array kLooks{
		Look{ "ACES", 2, -0.5f, 0.004f },
		Look{ "GT7", 0, -0.5f, 0.004f },
		Look{ "AgX", 1, -1.0f, 0.004f },
		Look{ "ENB-style", 9, 1.0f, 0.004f, 0.8f, 0.8f, 0.6f, 0.9f, { 1.f, 10.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f } },
	};
	inline constexpr std::uint32_t kCustomLook = static_cast<std::uint32_t>(kLooks.size());

	// FO4: the grading's contrast turns about middle grey (ACEScct 0.4136, linear 0.18). Upstream's pivot, ACEScct 0.18,
	// is linear 0.0105, 4.09 stops under middle grey, so a contrast c also moved middle grey by (1 - c) times those stops
	// before the tone mapper; a look's base exposure, which comes first, made up for it divided by c (ENB-style: +1.0 EV
	// for 0.8).
	inline constexpr float kContrastPivot = 0.41358846f;
	inline constexpr float kUpstreamPivotStops = 4.0925f;

	// A look's base exposure (stops): its authored base without the share that made up for its contrast about upstream's
	// pivot (ENB-style: about 0 EV).
	inline float LookExposure(const Look& a_look)
	{
		return a_look.exposure - kUpstreamPivotStops * (1.0f - a_look.contrast) / a_look.contrast;
	}

	// FO4: the sky's share of a pixel's weight in the metering.
	inline constexpr float kMeterSkyWeight = 0.25f;
	// FO4: the adaptation speed's scale toward a brighter and toward a darker level, adapting in stops. A four-stop step
	// then takes as long as upstream's linear lerp took (at speed 1.5, within half a stop after 0.77 s brighter and 2.3 s
	// darker).
	inline constexpr float kAdaptBrighterScale = 1.8f;
	inline constexpr float kAdaptDarkerScale = 0.6f;
	// FO4: minimum diffuse albedo anchor for PhysicalExposureFloor (estimate: dark grass/soil floor just below 18%
	// middle grey, preventing downward sky-free framing from lifting dark ground by +1..1.5 EV).
	inline constexpr float kPhysicalFloorAlbedo = 0.14f;

	// Looks and curves are saved by name, so adding one moves no saved choice. Configs written before (W0.2) saved the
	// index, which reads in the order of that time.
	inline constexpr auto kLookChoices = [] {
		std::array<settings::Choice<std::uint32_t>, kLooks.size() + 1> choices{};
		for (std::uint32_t i = 0; i < kLooks.size(); ++i)
			choices[i] = { kLooks[i].name, i };
		choices[kLooks.size()] = { "Custom", kCustomLook };
		return choices;
	}();
	inline constexpr auto kTonemapperChoices = [] {
		std::array<settings::Choice<std::uint32_t>, kTonemappers.size()> choices{};
		for (std::uint32_t i = 0; i < kTonemappers.size(); ++i)
			choices[i] = { kTonemappers[i].name, i };
		return choices;
	}();
	inline constexpr std::array<std::string_view, 5> kIndexedLooks{ "ACES", "GT7", "AgX", "ENB-style", "Custom" };
	inline constexpr std::array<std::string_view, 10> kIndexedTonemappers{ "GT7", "AgX Minimal", "ACES", "Frostbite", "Neutwo", "PsychoV",
		"Hermite Spline", "Uchimura", "Lottes", "Reinhard Extended" };

	// Upstream HistogramAutoExposure, LocalExposure and ColorGrading values unless noted (bloom uses FO4's fused
	// half-res BloomCS.hlsl). FO4 scene radiance has no physical unit, so luminance limits are log2 of the FO4 scene
	// value instead of upstream's EV100.
	struct Settings
	{
		// Index into kLooks, or kCustomLook (saved by name).
		std::uint32_t look = 0;
		// Auto exposure: the trimmed log average of the focus area (the metering cuts below), adapted over time.
		bool autoExposure = true;
		// Stops on top of the look's base exposure (Custom: the whole compensation).
		// 0.0 EV (signed-off PostFX/W6 overhaul baseline, 2026-12-16: ACES base -0.5 EV with physical exposure floor).
		float exposureCompensation = 0.0f;
		// Vanilla clamps its exposure to luminances between 0.018 and 0.36 (-5.8 to -1.5); nights may go darker. -10 since
		// W3's switch-over (review items 15 and 18, 2026-12-06): the model's dawns and nights lie below -7, which held them flat.
		float adaptationMin = -10.0f;
		float adaptationMax = 0.0f;
		float adaptSpeed = 1.5f;
		float adaptAreaWidth = 0.6f;
		float adaptAreaHeight = 0.6f;
		// Share of the histogram weight dropped below and kept up to before averaging. Upstream keeps 10-90 %;
		// ENB-style highlight metering (about 60-90 %) keeps bright skies and lamps from blowing out.
		float meteringLow = 0.1f;
		float meteringHigh = 0.9f;
		// Night (by game hour) and interiors: an offset on the look's exposure and their own darkest adaptation. Nights 1.5
		// EV under the metered exposure (review item 29, 2026-12-06): the eye adapts to a night only in part, so it stays dark.
		float nightExposureOffset = -1.5f;
		// -0.5 EV (2026-12-01, the user's pick): interiors keep the exposure they had before the +0.5 compensation, which
		// brightened them by about a third (the Third Rail's lamps, Vault 111's cryo pods).
		float interiorExposureOffset = -0.5f;
		float adaptationMinNight = -10.0f;
		float adaptationMinInterior = -7.0f;
		// Day and night from the climate's sunrise and sunset windows as the game lights them, in place of ENB's fixed hours
		// (W2 step 5; on since the W2 review. NAC's climate gives the same hours).
		bool dayFromClimate = true;
		// Night vision (Cao et al. 2008 LMSR rod-cone shift, upstream Skyrim CS composite.ps.hlsl; postfx_b1 sign-off
		// 2026-12-16): off by default (0.0) so nights keep natural colour; when enabled, shifts dark low-light tones cool
		// without collapsing hue diversity while bright lamps keep their colour. Thresholds calibrated against W3 scene
		// radiance so dusk, interiors and overcast daytime never mis-trigger.
		float purkinjeStrength = 0.0f;
		float purkinjeStart = -7.5f;
		float purkinjeFull = -11.0f;
		// Night tint: ENB-style moonlight color on the darker tones at night; bright lamps keep their color.
		float nightTint = 0.0f;
		settings::Float3 nightTintColor{ 0.47f, 0.71f, 1.0f };
		// Local exposure (upstream LocalExposure): an edge-aware base luminance (bilateral grid blended with a broad
		// blur) is pulled toward middle grey, compressing highlights and lifting shadows while detail keeps its
		// contrast. Upstream values, except the knee, halo limit and 0.5 default strength (postfx_b3 sign-off 2026-12-16:
		// preserves night lamp punch and interior contrast while keeping shaded readability).
		bool localExposure = true;
		// UE 5.6 Laplacian-pyramid Exposure Fusion (Mertens et al. 2007; PostProcessLocalExposure.usf; default off):
		// replaces the 64-pixel bilateral grid with halo-free multi-scale fusion at half resolution.
		bool localExposureFusion = false;
		float localStrength = 0.5f;
		float localHighlightContrast = 0.75f;
		float localShadowContrast = 0.8f;
		float localDetail = 1.0f;
		float localBaseBlend = 0.6f;
		// Broad blur kernel, percent of the blurred image width.
		float localBlurSize = 50.0f;
		float localMiddleGreyBias = 0.0f;
		// Stops around middle grey left alone, and the soft knee (stops) over which the contrast change sets in.
		float localHighlightThreshold = 1.0f;
		float localShadowThreshold = 1.0f;
		float localKnee = 1.0f;
		// Largest deviation (stops) of the broad blur from the edge-aware base; 8 is off (upstream).
		float localHaloLimit = 1.5f;
		// Bloom: thresholded mip chain, upsampled with the 3x3 tent and added before exposure.
		bool bloom = true;
		// log2 of the FO4 scene luminance; -10 keeps upstream's near-zero default.
		float bloomThreshold = -10.0f;
		float bloomRadius = 5.0f;
		// FO4: upstream's 0.01 veils the whole frame; FO4 radiance has little dynamic range, so most of it blooms.
		float bloomIntensity = 0.004f;
		// Glare: the camera's glare around the sun and moon that Sky & Atmosphere publishes as the frame's bright sources
		// (Render/BrightSources.h; the discs it draws outdoors). The eye's veiling glare (Stiles and Holladay: 10 E /
		// theta^2, theta in degrees) times the strength, softened inside the disc and faded past the reach; added after the
		// metering and the local exposure, which it neither dims nor passes through. 0.15: the user's pick at the W0
		// acceptance (2026-12-02).
		bool glare = true;
		float glareStrength = 0.15f;
		// Degrees from the source past which the glare fades out (a Gaussian).
		float glareReach = 20.0f;
		// Grading LUT (64^3, ACEScg working space).
		// FO4: ACES (upstream GT7, which clips SDR skies). Index into kTonemappers (saved by name).
		std::uint32_t tonemapper = 2;
		// Custom's curve parameters in the curve's eight slots (kTonemappers' parameters); all zero keeps the curve's
		// defaults. A look fixes its own.
		settings::Color4 curveParameters{};
		settings::Color4 curveParameters2{};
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
		// Creative LUT: a display-space LUT after the tone mapper, as ENB and ReShade apply theirs. A file in
		// Data\F4SE\Plugins\FO4CommunityShaders\PostProcessing\LUTs: a strip image (N*N by N, N = 16, 32 or 64,
		// ENB and ReShade layout) or an Adobe .cube.
		std::string creativeLut;
		float creativeLutStrength = 1.0f;
		// Share of the strength left at night (by game hour); strong LUTs crush moonlit scenes.
		float creativeLutNight = 0.5f;
		// FO4: imagespace saturation, brightness and contrast carry imagespace modifiers (VATS, low health), so
		// they apply in full (post-tonemap display-linear space, matching vanilla ISHDR; postfx_b2 sign-off 2026-12-16).
		float gameCinematic = 1.0f;
		float gameTint = 1.0f;
		float gameFade = 1.0f;
		// Share of vanilla/mod 16^3 imagespace LUTs in ISGamma.hlsl applied after CS tone mapping (postfx_b2 sign-off
		// 2026-12-16: default 0.0 eliminates double S-curve grading on vanilla weathers and modded interiors).
		float gameLut = 0.0f;
		// Share of per-weather grading overrides (Temperature/Tint/Saturation/Vibrance/Contrast/Gains) kept at night
		// (postfx_b3 sign-off 2026-12-16: default 0.0 keeps daytime overcast/rain desaturation and cooling off at night).
		float weatherGradingNight = 0.0f;
		// 1-LSB triangular-PDF (TPDF) dithering before 8-bit SDR quantization in ISGamma.hlsl (UE 5.6
		// PostProcessTonemap.usf; Jimenez 2014 IGN; Gjol 2016) to eliminate dark-sky/moon-halo banding; off in HDR.
		bool outputDither = false;
		// Luminance-driven night exposure compensation curve (UE 5.6 EyeAdaptation / Frostbite PBR; default off):
		// drives nightExposureOffset from GPU adapted luminance (-5.0 to -9.5 EV) instead of game clock so well-lit
		// night streets and campfires are not dimmed by -1.5 EV while dark wilderness retains natural night darkness.
		bool luminanceExposureCurve = false;
	};

	// Runs on every settings path: a look overrides the curve and bloom (every look fixes both, and Custom starts from
	// the last look's), and the metering range stays ordered. A look's metering applies at run time only (Metering),
	// so the user's range survives a switch through a look that fixes it.
	inline void Normalize(Settings& a_settings)
	{
		if (a_settings.look < kLooks.size()) {
			a_settings.tonemapper = kLooks[a_settings.look].tonemapper;
			a_settings.bloomIntensity = kLooks[a_settings.look].bloomIntensity;
		}
		a_settings.meteringHigh = (std::max)(a_settings.meteringHigh, a_settings.meteringLow + 0.05f);
	}

	// The metering range in use: the look's when it fixes one, else the user's.
	inline std::array<float, 2> Metering(const Settings& a_settings)
	{
		if (a_settings.look < kLooks.size() && kLooks[a_settings.look].meteringLow >= 0.0f)
			return { kLooks[a_settings.look].meteringLow, kLooks[a_settings.look].meteringHigh };
		return { a_settings.meteringLow, a_settings.meteringHigh };
	}

	// The look's base exposure plus the user's compensation, in stops.
	inline float Exposure(const Settings& a_settings)
	{
		return (a_settings.look < kLooks.size() ? LookExposure(kLooks[a_settings.look]) : 0.0f) + a_settings.exposureCompensation;
	}

	// The eight parameters a_curve runs with: the look's when it fixes them, Custom's when set, else the curve's
	// defaults. a_curve is the curve the LUT generator compiled, the settings' own unless that failed (then its defaults).
	inline std::array<float, 8> CurveParameters(const Settings& a_settings, std::uint32_t a_curve)
	{
		const auto curve = (std::min)(a_curve, static_cast<std::uint32_t>(kTonemappers.size() - 1));
		if (a_curve == a_settings.tonemapper) {
			if (a_settings.look < kLooks.size()) {
				if (kLooks[a_settings.look].params[0] != 0.0f)
					return kLooks[a_settings.look].params;
			} else {
				const auto& low = a_settings.curveParameters;
				const auto& high = a_settings.curveParameters2;
				const std::array<float, 8> custom{ low[0], low[1], low[2], low[3], high[0], high[1], high[2], high[3] };
				if (custom != std::array<float, 8>{})
					return custom;
			}
		}
		return kTonemappers[curve].defaults;
	}

	// The look folded into the settings, as Custom: its curve and parameters, bloom, base exposure, grading scales and
	// metering carried into the user's values, which then give the same image. Custom comes back unchanged.
	inline Settings FoldLook(const Settings& a_settings)
	{
		if (a_settings.look >= kLooks.size())
			return a_settings;
		const auto& look = kLooks[a_settings.look];
		Settings result = a_settings;
		result.look = kCustomLook;
		result.tonemapper = look.tonemapper;
		result.bloomIntensity = look.bloomIntensity;
		result.exposureCompensation = a_settings.exposureCompensation + LookExposure(look);
		result.contrast = a_settings.contrast * look.contrast;
		result.saturation = a_settings.saturation * look.saturation;
		const auto metering = Metering(a_settings);
		result.meteringLow = metering[0];
		result.meteringHigh = metering[1];
		const auto& parameters = look.params[0] != 0.0f ? look.params : kTonemappers[look.tonemapper].defaults;
		result.curveParameters = { parameters[0], parameters[1], parameters[2], parameters[3] };
		result.curveParameters2 = { parameters[4], parameters[5], parameters[6], parameters[7] };
		return result;
	}

	// What a frame resolves the settings against: interiors and the day's share by game hour. The weather's modifiers
	// join here (W1, W2).
	struct FrameInputs
	{
		bool interior = false;
		float day = 1.0f;  // 1 by day, 0 by night; interiors count as day
		// Physical outdoor ground irradiance (FO4 luminance units) from Sky & Atmosphere; 0 indoors or when unavailable.
		float sceneIrradiance = 0.0f;
	};

	// Attenuate per-weather grading overrides at night (Batch 3, matching CreativeLutNight's pattern): at day = 1 or
	// weatherGradingNight = 1 returns a_weather unchanged; at night blends grading fields back toward a_base.
	inline Settings ApplyWeatherGradingNight(const Settings& a_base, const Settings& a_weather, float a_day, bool a_interior)
	{
		if (a_interior)
			return a_weather;
		const float share = std::lerp(std::clamp(a_weather.weatherGradingNight, 0.0f, 1.0f), 1.0f, std::clamp(a_day, 0.0f, 1.0f));
		if (share >= 1.0f - 1e-5f)
			return a_weather;
		Settings result = a_weather;
		result.temperature = std::lerp(a_base.temperature, a_weather.temperature, share);
		result.tint = std::lerp(a_base.tint, a_weather.tint, share);
		result.saturation = std::lerp(a_base.saturation, a_weather.saturation, share);
		result.vibrance = std::lerp(a_base.vibrance, a_weather.vibrance, share);
		result.contrast = std::lerp(a_base.contrast, a_weather.contrast, share);
		for (std::size_t i = 0; i < 3; ++i) {
			result.shadowsGain[i] = std::lerp(a_base.shadowsGain[i], a_weather.shadowsGain[i], share);
			result.midtonesGain[i] = std::lerp(a_base.midtonesGain[i], a_weather.midtonesGain[i], share);
			result.highlightsGain[i] = std::lerp(a_base.highlightsGain[i], a_weather.highlightsGain[i], share);
		}
		return result;
	}

	// The frame's effective parameters, resolved once at its start; every pass and the tonemap read these.
	struct Frame
	{
		// The settings with the look folded in (FoldLook).
		Settings values;
		// The exposure compensation with the night or interior offset, and the adapted luminance limits (log2).
		float compensationEV = 0.0f;
		float darkestEV = 0.0f;
		float brightestEV = 0.0f;
		// The creative LUT's strength with its night share; the night tint's weight and its color at luminance 1.
		float creativeLutStrength = 0.0f;
		float nightTint = 0.0f;
		settings::Float3 nightTintColor{ 1.0f, 1.0f, 1.0f };
		// Night vision: the strength (none without auto exposure), the fade-in and the full level.
		float purkinjeStrength = 0.0f;
		float purkinjeStart = 0.0f;
		float purkinjeFull = 0.0f;
		// Luminance-driven night exposure offset (stops) applied in Tonemap.hlsli when luminanceExposureCurve is enabled.
		float nightExposureCurveEV = 0.0f;
	};

	// Settings and frame in, the frame's parameters out (pure).
	inline Frame Resolve(const Settings& a_settings, const FrameInputs& a_inputs)
	{
		Frame frame;
		frame.values = FoldLook(a_settings);
		const auto& v = frame.values;
		const float day = a_inputs.interior ? 1.0f : a_inputs.day;
		const bool useLumCurve = v.luminanceExposureCurve && !a_inputs.interior && v.autoExposure;
		frame.nightExposureCurveEV = useLumCurve ? v.nightExposureOffset : 0.0f;
		frame.compensationEV = v.exposureCompensation + (a_inputs.interior ? v.interiorExposureOffset : (useLumCurve ? 0.0f : (1.0f - day) * v.nightExposureOffset));
		frame.darkestEV = a_inputs.interior ? v.adaptationMinInterior : std::lerp(v.adaptationMinNight, v.adaptationMin, day);
		// Physical outdoor exposure floor (postfx_b1 sign-off 2026-12-16): anchor outdoor darkestEV to Sky & Atmosphere's
		// 6-axis diffuse ambient irradiance * kPhysicalFloorAlbedo so sky-free dark ground framing does not over-expose
		// while dark storms, dawn/dusk and nights relax smoothly (0 indoors or on kept authored skies).
		if (!a_inputs.interior && a_inputs.sceneIrradiance > 0.0f) {
			const float physicalFloorEV = std::log2((std::max)(a_inputs.sceneIrradiance * kPhysicalFloorAlbedo, 1e-6f));
			frame.darkestEV = (std::max)(frame.darkestEV, physicalFloorEV);
		}
		frame.brightestEV = (std::max)(frame.darkestEV, v.adaptationMax);
		frame.creativeLutStrength = v.creativeLutStrength * std::lerp(v.creativeLutNight, 1.0f, day);
		frame.nightTint = v.nightTint * (1.0f - day);
		const auto& tint = v.nightTintColor;
		const float tintLuminance = (std::max)(0.2126f * tint[0] + 0.7152f * tint[1] + 0.0722f * tint[2], 1e-3f);
		frame.nightTintColor = { tint[0] / tintLuminance, tint[1] / tintLuminance, tint[2] / tintLuminance };
		frame.purkinjeStrength = v.autoExposure ? v.purkinjeStrength : 0.0f;
		frame.purkinjeStart = v.purkinjeStart;
		frame.purkinjeFull = (std::min)(v.purkinjeFull, v.purkinjeStart - 0.1f);
		return frame;
	}

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::ChoiceField{ "Look", "Look", &Settings::look, kLookChoices }.Help("Calibrated tone mapper, base exposure and bloom; Custom unlocks them.").ReadsIndices(kIndexedLooks),
			settings::Field{ "AutoExposure", "Auto exposure", &Settings::autoExposure }.Help("Meters the scene with a luminance histogram and adapts exposure over time."),
			settings::Field{ "ExposureCompensation", "Exposure compensation", &Settings::exposureCompensation, settings::Range{ -8.0f, 8.0f }, settings::Range{ -6.0f, 6.0f } }.Help("Stops added to the metered exposure, on top of the look's base."),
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
			settings::Field{ "DayFromClimate", "Day and night from the climate", &Settings::dayFromClimate }.Help("Night turns to day over the first half of the climate's sunrise window (until the sun reaches the horizon) and back over the second half of its sunset window, as the game lights them; off keeps ENB's fixed hours (night until 5, day from 7 to 19, night from 21). NAC's climate (sunrise 5 to 9, sunset 17 to 21) gives the same hours; other climates (the DLC worlds, weather mods) differ."),
			settings::Field{ "PurkinjeStrength", "Night vision", &Settings::purkinjeStrength, {}, settings::Range{ 0.0f, 1.0f } }.Help("Night vision as the rods take over (Cao et al. 2008 LMSR rod-cone model): shifts low-light tones cool without collapsing hue diversity; bright lamps keep their colour. Follows Auto exposure's adapted luminance; 0 turns it off."),
			settings::Field{ "PurkinjeStart", "Purkinje fade-in level", &Settings::purkinjeStart, {}, settings::Range{ -16.0f, 8.0f } }.Help("log2 of the adapted luminance below which the shift starts."),
			settings::Field{ "PurkinjeFull", "Purkinje full level", &Settings::purkinjeFull, {}, settings::Range{ -16.0f, 8.0f } }.Help("log2 of the adapted luminance at which the shift is full."),
			settings::Field{ "NightTint", "Night tint", &Settings::nightTint, {}, settings::Range{ 0.0f, 1.0f } }.Help("Moonlight color on darker tones at night; lamps keep theirs."),
			settings::Float3Field<Settings>{ "NightTintColor", "Night tint color.", &Settings::nightTintColor, settings::Range{ 0.0f, 4.0f } },
			settings::Field{ "LocalExposure", "Local exposure", &Settings::localExposure }.Help("Compresses bright and lifts dark regions toward middle grey while keeping detail contrast."),
			settings::Field{ "LocalExposureFusion", "Exposure Fusion (Laplacian pyramid)", &Settings::localExposureFusion }.Help("Uses UE 5.6 multi-scale Exposure Fusion (Mertens et al. 2007) instead of the 64-pixel bilateral grid for halo-free night lamp highlight recovery and shadow readability."),
			settings::Field{ "LocalStrength", "Local exposure strength", &Settings::localStrength, {}, settings::Range{ 0.0f, 1.0f } }.Help("Blend of the local adjustment."),
			settings::Field{ "LocalHighlightContrast", "Highlight contrast", &Settings::localHighlightContrast, {}, settings::Range{ 0.0f, 1.0f } }.Help("Base contrast kept above middle grey; lower compresses bright regions more."),
			settings::Field{ "LocalShadowContrast", "Shadow contrast", &Settings::localShadowContrast, {}, settings::Range{ 0.0f, 1.0f } }.Help("Base contrast kept below middle grey; lower lifts dark regions more."),
			settings::Field{ "LocalDetail", "Detail strength", &Settings::localDetail, {}, settings::Range{ 0.0f, 2.0f } }.Help("Scale of the detail layer over the base."),
			settings::Field{ "LocalBaseBlend", "Broad base blend", &Settings::localBaseBlend, {}, settings::Range{ 0.0f, 1.0f } }.Help("0 uses the edge-aware grid alone, 1 the broad blur alone."),
			settings::Field{ "LocalBlurSize", "Broad blur size", &Settings::localBlurSize, {}, settings::Range{ 0.0f, 100.0f } }.Help("Broad blur kernel in percent of the low-resolution width."),
			settings::Field{ "LocalMiddleGreyBias", "Middle grey bias", &Settings::localMiddleGreyBias, {}, settings::Range{ -4.0f, 4.0f } }.Help("Stops added to the middle grey the base is pulled toward."),
			settings::Field{ "LocalHighlightThreshold", "Highlight threshold", &Settings::localHighlightThreshold, {}, settings::Range{ 0.0f, 8.0f } }.Help("Stops above middle grey left alone."),
			settings::Field{ "LocalShadowThreshold", "Shadow threshold", &Settings::localShadowThreshold, {}, settings::Range{ 0.0f, 8.0f } }.Help("Stops below middle grey left alone."),
			settings::Field{ "LocalKnee", "Knee width", &Settings::localKnee, {}, settings::Range{ 0.0f, 4.0f } }.Help("Stops over which the contrast change eases in past each threshold; 0 is a hard corner."),
			settings::Field{ "LocalHaloLimit", "Halo limit", &Settings::localHaloLimit, {}, settings::Range{ 0.25f, 8.0f } }.Help("Largest stops the broad blur may move the base away from the edge-aware grid; lower shrinks halos around bright windows and lamps, 8 is off."),
			settings::Field{ "Bloom", "Bloom", &Settings::bloom }.Help("Call of Duty style mip chain bloom; replaces the vanilla bloom."),
			settings::Field{ "BloomThreshold", "Bloom threshold", &Settings::bloomThreshold, {}, settings::Range{ -16.0f, 8.0f } }.Help("log2 of the scene luminance below which nothing blooms."),
			settings::Field{ "BloomRadius", "Bloom radius", &Settings::bloomRadius, {}, settings::Range{ 1.0f, 10.0f } }.Help("Upsampling tent radius in texels."),
			settings::Field{ "BloomIntensity", "Bloom intensity", &Settings::bloomIntensity, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 0.2f } }.Help("Share of the bloom mixed into the scene."),
			settings::Field{ "Glare", "Glare", &Settings::glare }.Help("The camera's glare around the sun and moon that Sky & Atmosphere draws outdoors."),
			settings::Field{ "GlareStrength", "Glare strength", &Settings::glareStrength, settings::Range{ 0.0f, 4.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Share of the eye's veiling glare (Stiles and Holladay); lower is a cleaner lens."),
			settings::Field{ "GlareReach", "Glare reach", &Settings::glareReach, settings::Range{ 1.0f, 90.0f }, settings::Range{ 2.0f, 60.0f } }.Help("Degrees from the source past which the glare fades out."),
			settings::ChoiceField{ "Tonemapper", "Tone mapper", &Settings::tonemapper, kTonemapperChoices }.Help("Curve that maps scene light to the display.").ReadsIndices(kIndexedTonemappers),
			settings::ColorField<Settings>{ "CurveParameters", "Custom curve parameters 0-3.", &Settings::curveParameters },
			settings::ColorField<Settings>{ "CurveParameters2", "Custom curve parameters 4-7.", &Settings::curveParameters2 },
			settings::Field{ "GradingExposure", "Grading exposure", &Settings::gradingExposure, settings::Range{ -8.0f, 8.0f }, settings::Range{ -4.0f, 4.0f } }.Help("Stops applied before the tone mapper."),
			settings::Field{ "Temperature", "White balance temperature", &Settings::temperature, settings::Range{ 15.0f, 200.0f }, settings::Range{ 20.0f, 150.0f } }.Help("Source white in hundreds of kelvin; 65 is neutral."),
			settings::Field{ "Tint", "White balance tint", &Settings::tint, settings::Range{ -2.0f, 2.0f }, settings::Range{ -1.0f, 1.0f } }.Help("Green to magenta shift of the source white."),
			settings::Field{ "Saturation", "Saturation", &Settings::saturation, settings::Range{ 0.0f, 4.0f }, settings::Range{ 0.0f, 2.0f } }.Help("Oklch chroma scale."),
			settings::Field{ "Vibrance", "Vibrance", &Settings::vibrance, settings::Range{ 0.0f, 4.0f }, settings::Range{ 0.0f, 2.0f } }.Help("Chroma scale weighted toward muted colors."),
			settings::Field{ "Contrast", "Contrast", &Settings::contrast, settings::Range{ 0.0f, 4.0f }, settings::Range{ 0.0f, 2.0f } }.Help("Contrast around middle grey before the tone mapper."),
			settings::Float3Field<Settings>{ "ShadowsGain", "Shadows gain per channel (ACEScct log space; 1 is neutral).", &Settings::shadowsGain, settings::Range{ 0.05f, 4.0f } },
			settings::Float3Field<Settings>{ "MidtonesGain", "Midtones gain per channel (ACEScct log space; 1 is neutral).", &Settings::midtonesGain, settings::Range{ 0.05f, 4.0f } },
			settings::Float3Field<Settings>{ "HighlightsGain", "Highlights gain per channel (ACEScct log space; 1 is neutral).", &Settings::highlightsGain, settings::Range{ 0.05f, 4.0f } },
			settings::Field{ "CreativeLut", "Creative LUT file", &Settings::creativeLut }.Help("File name in Data/F4SE/Plugins/FO4CommunityShaders/PostProcessing/LUTs; empty for none."),
			settings::Field{ "CreativeLutStrength", "Creative LUT strength", &Settings::creativeLutStrength, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Blend between the graded image and the creative LUT."),
			settings::Field{ "CreativeLutNight", "Creative LUT at night", &Settings::creativeLutNight, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Share of the creative LUT strength left at night."),
			settings::Field{ "GameCinematic", "Imagespace saturation, brightness and contrast", &Settings::gameCinematic, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("How much of the game's imagespace grading and its modifiers (VATS, low health) applies."),
			settings::Field{ "GameTint", "Imagespace tint", &Settings::gameTint, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("How much of the game's imagespace tint applies."),
			settings::Field{ "GameFade", "Imagespace fade", &Settings::gameFade, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("How much of the game's fades to a color apply."),
			settings::Field{ "GameLUT", "Imagespace LUT", &Settings::gameLut, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("How much of the game's 16^3 imagespace LUTs (ISGamma) applies after CS tone mapping; 0 prevents double-grading on vanilla weathers and modded interiors."),
			settings::Field{ "WeatherGradingNight", "Weather grading at night", &Settings::weatherGradingNight, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Share of per-weather grading overrides (temperature, saturation, contrast, gains) kept at night; 0 prevents daytime overcast/rain desaturation and cooling from applying at night."),
			settings::Field{ "OutputDither", "8-bit SDR output dither", &Settings::outputDither }.Help("Applies 1-LSB triangular-PDF (TPDF) dithering before 8-bit SDR quantization (UE 5.6 PostProcessTonemap) to eliminate night sky and moon-halo banding; inactive in HDR."),
			settings::Field{ "LuminanceExposureCurve", "Luminance-driven night exposure", &Settings::luminanceExposureCurve }.Help("Drives Night exposure offset from adapted scene luminance (-5.0 to -9.5 EV; UE 5.6 / Frostbite style) instead of game hour, so well-lit night streets keep natural exposure while dark wilderness stays dark.") }
	};

	// The settings a weather may override (the "postprocessing" block): each weather's own grading, three-way tonal
	// gains, bloom and veiling glare strength. Not metering, night/interior offsets, local exposure, nor the LUT file.
	inline constexpr std::array<std::string_view, 14> kWeatherVariables{
		"ExposureCompensation", "Temperature", "Tint", "Saturation", "Vibrance", "Contrast", "ShadowsGain", "MidtonesGain", "HighlightsGain", "BloomIntensity", "GlareStrength",
		"CreativeLutStrength", "GameCinematic", "GameTint"
	};

	// The settings on switching from a look to Custom: the look folded in (FoldLook), within the settings' ranges, so
	// the image stays as it was.
	inline Settings EnterCustom(const Settings& a_settings)
	{
		Settings result = FoldLook(a_settings);
		for (const auto member : { &Settings::exposureCompensation, &Settings::contrast, &Settings::saturation }) {
			const auto& range = kSchema.Find(member).edit;
			result.*member = std::clamp(result.*member, range.min, range.max);
		}
		return result;
	}
}
