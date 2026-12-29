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
		Tonemapper{ "OpenDRT", "OpenDRTTransform", 4, 0, { 1.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f } },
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

	// FO4 calibration: RenoDX ACESSDRBT709 uses the 48-nit cinema ODT (0.18 -> 0.10 linear vs UE 5.6 TonemapCommon.ush
	// 0.18 -> 0.18), so +0.15 EV lifts metered middle grey from dim ~70/255 into clean AAA gameplay ~100/255 while keeping
	// grounded shadows and unclipped sunlit clouds. GT7/AgX stay matched to ACES; ENB-style keeps a flat Reinhard base.
	inline constexpr std::array kLooks{
		Look{ "ACES", 2, 0.15f, 0.004f },
		Look{ "GT7", 0, 0.0f, 0.004f },
		Look{ "AgX", 1, -0.35f, 0.004f },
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
	inline constexpr std::array<std::string_view, 11> kIndexedTonemappers{ "GT7", "AgX Minimal", "ACES", "Frostbite", "Neutwo", "PsychoV",
		"Hermite Spline", "Uchimura", "Lottes", "Reinhard Extended", "OpenDRT" };

	inline constexpr std::array<settings::Choice<std::uint32_t>, 4> kFilmbackChoices{ {
		{ "Full Frame (36x24)", 0 },
		{ "Super 35", 1 },
		{ "APS-C", 2 },
		{ "Custom", 3 },
	} };

	inline constexpr std::array<settings::Choice<std::uint32_t>, 3> kDofFocusModeChoices{ {
		{ "Smart Auto", 0 },
		{ "Dialogue / Target Only", 1 },
		{ "Manual", 2 },
	} };

	inline constexpr std::array<settings::Choice<std::uint32_t>, 2> kDofQualityChoices{ {
		{ "Performance (4 rings)", 0 },
		{ "Quality (5 rings)", 1 },
	} };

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
		// Night (by game hour or luminance curve) and interiors: offsets on top of the look's base exposure (+0.15 EV).
		// Night -1.80 EV keeps dark wilderness nights atmospheric (net -1.65 EV vs old -2.0 EV) without washing out to day;
		// Interior -0.35 EV keeps moody interior contrast (net -0.20 EV vs old -1.0 EV) with clear playable readability.
		float nightExposureOffset = -1.80f;
		float interiorExposureOffset = -0.35f;
		float adaptationMinNight = -10.0f;
		float adaptationMinInterior = -7.0f;
		// Day and night from the climate's sunrise and sunset windows as the game lights them, in place of ENB's fixed hours
		// (W2 step 5; on since the W2 review. NAC's climate gives the same hours).
		bool dayFromClimate = true;
		// Night vision (Cao et al. 2008 LMSR rod-cone shift, upstream Skyrim CS composite.ps.hlsl; night_overhaul sign-off
		// 2026-12-18): 0.35 shifts moonlit clouds and dark night tones cool without collapsing hue diversity while bright
		// warm lamps keep 97%+ of their colour. Thresholds calibrated against W3 scene radiance so dusk and day never trigger.
		float purkinjeStrength = 0.35f;
		float purkinjeStart = -7.5f;
		float purkinjeFull = -11.0f;
		// Night tint: ENB-style moonlight color on the darker tones at night; bright lamps keep their color.
		float nightTint = 0.0f;
		settings::Float3 nightTintColor{ 0.47f, 0.71f, 1.0f };
		// Local exposure: UE 5.6 Laplacian-pyramid Exposure Fusion (Mertens et al. 2007; PostProcessLocalExposure.usf).
		// Strength 0.50 + middleGreyBias +0.90 EV keeps daytime sunlit clouds bright and crisp (avoiding mid-grey dulling),
		// while highlightContrast 0.15 (-3.4 EV on 4-stop span) strongly compresses 16x-64x night lamps without clipping.
		bool localExposure = true;
		bool localExposureFusion = true;
		float localStrength = 0.50f;
		float localHighlightContrast = 0.15f;
		float localShadowContrast = 0.75f;
		float localDetail = 1.0f;
		float localBaseBlend = 0.6f;
		// Broad blur kernel, percent of the blurred image width.
		float localBlurSize = 50.0f;
		float localMiddleGreyBias = 0.90f;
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
		// Data\F4SE\Plugins\CommonwealthShaders\PostProcessing\LUTs: a strip image (N*N by N, N = 16, 32 or 64,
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
		// Curated / user Color Style preset (id from PostProcessingStyles.h or Styles/<id>.toml; "natural_aces" = neutral default).
		std::string colorStyle = "natural_aces";
		float styleStrength = 1.0f;
		// Share of the selected Color Style kept at night so stylized daytime looks preserve night readability and lamps.
		float styleNight = 0.45f;
		// Unlocked 64^3 3D LUT grading controls (all strictly neutral by default; 0.000 ms per-pixel runtime cost).
		float hueShift = 0.0f;
		settings::Float3 shadowsOffset{ 0.0f, 0.0f, 0.0f };
		settings::Float3 midtonesOffset{ 0.0f, 0.0f, 0.0f };
		settings::Float3 highlightsOffset{ 0.0f, 0.0f, 0.0f };
		settings::Float3 sdrLift{ 0.0f, 0.0f, 0.0f };
		settings::Float3 sdrGamma{ 0.0f, 0.0f, 0.0f };
		settings::Float3 sdrGain{ 1.0f, 1.0f, 1.0f };
		// Oklch 7-band Lightroom-style color mixer: { hue (-1..1), vibrance (0..2, 1 neutral), luminance (-0.5..0.5) }.
		settings::Float3 oklchRed{ 0.0f, 1.0f, 0.0f };
		settings::Float3 oklchOrange{ 0.0f, 1.0f, 0.0f };
		settings::Float3 oklchYellow{ 0.0f, 1.0f, 0.0f };
		settings::Float3 oklchGreen{ 0.0f, 1.0f, 0.0f };
		settings::Float3 oklchCyan{ 0.0f, 1.0f, 0.0f };
		settings::Float3 oklchBlue{ 0.0f, 1.0f, 0.0f };
		settings::Float3 oklchMagenta{ 0.0f, 1.0f, 0.0f };
		// Screen-space camera optical post-effects (all default 0.0 = off, zero sampling overhead when off).
		float sharpening = 0.0f;
		float vignetteIntensity = 0.0f;
		float vignetteSoftness = 0.65f;
		float filmHalation = 0.0f;
		float filmGrain = 0.0f;
		float filmGrainSize = 1.25f;
		float chromaticAberration = 0.0f;
		// Unified physical camera parameters (L1-L4; FOV follows game projection by default so ADS/scopes/dialogue never conflict).
		std::uint32_t cameraFilmback = 0;  // 0 = Full Frame 36x24, 1 = Super 35, 2 = APS-C, 3 = Custom
		float cameraSensorWidth = 36.0f;
		bool cameraFovOverride = false;
		float cameraFocalLength = 35.0f;
		float cameraFNumber = 2.8f;
		std::uint32_t cameraApertureBlades = 6;
		float cameraApertureRoundness = 0.35f;
		float cameraApertureRotation = 0.0f;
		float cameraShutterAngle = 180.0f;
		// L1: Physical 4-component screen-space lens flare (default off; 0 VRAM / 0 ms when off).
		bool lensFlare = false;
		bool suppressVanillaLensFlare = true;
		float lensFlareIntensity = 0.45f;
		float lensFlareThreshold = 1.5f;
		float lensFlareKnee = 1.0f;
		float lensFlareGhostIntensity = 0.45f;
		float lensFlareGhostDispersion = 0.025f;
		float lensFlareHaloIntensity = 0.25f;
		float lensFlareHaloRadius = 0.52f;
		float lensFlareHaloWidth = 0.35f;
		float lensFlareStarburstIntensity = 0.40f;
		float lensFlareStarburstLength = 0.55f;
		float lensFlareAnamorphicIntensity = 0.0f;
		float lensFlareAnamorphicLength = 0.70f;
		settings::Float3 lensFlareAnamorphicTint{ 0.38f, 0.68f, 1.0f };
		float lensFlareDirt = 0.15f;
		// L2: Linear HDR physical diaphragm Depth of Field (default off; 0 VRAM / 0 ms when off).
		bool dof = false;
		std::uint32_t dofFocusMode = 0;  // 0 = Smart Auto, 1 = Dialogue / Target Only, 2 = Manual
		std::uint32_t dofQuality = 0;    // 0 = Performance (4 rings), 1 = Quality (5 rings)
		float dofManualFocus = 5.0f;
		float dofFocusPointX = 0.5f;
		float dofFocusPointY = 0.5f;
		float dofTransitionSpeed = 6.0f;
		float dofFarBlurScale = 1.0f;
		float dofNearBlurScale = 0.65f;
		float dofMaxCoCRadius = 0.024f;
		float dofCatEyeVignetting = 0.45f;
		float dofPetzvalSwirl = 0.0f;
		float dofHighlightBoost = 0.25f;
		float dofFirstPersonProtection = 1.0f;
		bool dofGameplayAutoSuspend = true;
		bool dofDialogueTargetFocus = true;
		// L3: Upgraded lens aberrations (all default off / neutral; zero overhead when off).
		float lensDistortion = 0.0f;
		bool lensDistortionAuto = false;
		float chromaticFalloff = 2.5f;
		float peripheralSoftness = 0.0f;
		float peripheralFalloff = 3.0f;
		bool vignetteFollowAperture = false;
		// L4: Shutter-angle tile motion blur (default off; 0 VRAM / 0 ms when off).
		bool motionBlur = false;
		float motionBlurIntensity = 1.0f;
		std::uint32_t motionBlurSamples = 12;
		float motionBlurMaxRadius = 32.0f;
		bool motionBlurExcludeFirstPerson = true;
		// Live split-screen A/B comparison (left = neutral Default ACES, right = active style + LUT + camera optics).
		bool splitCompare = false;
		float splitComparePosition = 0.5f;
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

	// Composes the user's global PostProcessing sliders on top of the current weather's evaluated overrides
	// (evaluated against neutral defaults). Strictly identity when a_user matches defaults so signed-off weather
	// calibration stays bit-for-bit intact, while keeping every global slider (Saturation, Contrast, Temperature,
	// Vibrance, Gains, Bloom, Glare, etc.) 100% live-editable outdoors and indoors.
	inline Settings ComposeWeatherAndUserSettings(const Settings& a_user, const Settings& a_weatherOnly)
	{
		constexpr Settings kNeutral{};
		Settings out = a_user;
		out.exposureCompensation = std::clamp(
			a_weatherOnly.exposureCompensation + (a_user.exposureCompensation - kNeutral.exposureCompensation), -8.0f, 8.0f);
		out.temperature = std::clamp(
			a_weatherOnly.temperature + (a_user.temperature - kNeutral.temperature), 15.0f, 200.0f);
		out.tint = std::clamp(
			a_weatherOnly.tint + (a_user.tint - kNeutral.tint), -2.0f, 2.0f);
		out.saturation = std::clamp(a_weatherOnly.saturation * a_user.saturation, 0.0f, 4.0f);
		out.vibrance = std::clamp(a_weatherOnly.vibrance * a_user.vibrance, 0.0f, 4.0f);
		out.contrast = std::clamp(a_weatherOnly.contrast * a_user.contrast, 0.0f, 4.0f);
		for (std::size_t i = 0; i < 3; ++i) {
			out.shadowsGain[i] = std::clamp(a_weatherOnly.shadowsGain[i] * a_user.shadowsGain[i], 0.05f, 4.0f);
			out.midtonesGain[i] = std::clamp(a_weatherOnly.midtonesGain[i] * a_user.midtonesGain[i], 0.05f, 4.0f);
			out.highlightsGain[i] = std::clamp(a_weatherOnly.highlightsGain[i] * a_user.highlightsGain[i], 0.05f, 4.0f);
		}
		out.bloomIntensity = std::clamp(
			a_weatherOnly.bloomIntensity * (a_user.bloomIntensity / kNeutral.bloomIntensity), 0.0f, 1.0f);
		out.glareStrength = std::clamp(
			a_weatherOnly.glareStrength * (a_user.glareStrength / kNeutral.glareStrength), 0.0f, 4.0f);
		out.creativeLutStrength = std::clamp(a_weatherOnly.creativeLutStrength * a_user.creativeLutStrength, 0.0f, 1.0f);
		out.gameCinematic = std::clamp(a_weatherOnly.gameCinematic * a_user.gameCinematic, 0.0f, 1.0f);
		out.gameTint = std::clamp(a_weatherOnly.gameTint * a_user.gameTint, 0.0f, 1.0f);
		return out;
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
		// Luminance-driven night exposure compensation curve (UE 5.6 EyeAdaptation / Frostbite PBR; night_overhaul
		// sign-off 2026-12-18): outdoors with auto exposure, nightExposureOffset ramps smoothly from GPU adapted
		// luminance (-5.0 to -9.5 EV) in Tonemap.hlsli instead of dimming lit night streets by game clock.
		const bool useLumCurve = !a_inputs.interior && v.autoExposure;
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
			settings::Field{ "NightExposureOffset", "Night exposure offset", &Settings::nightExposureOffset, {}, settings::Range{ -4.0f, 4.0f } }.Help("Stops added in dark outdoor scenes, ramped smoothly from adapted luminance (-5.0 to -9.5 EV) under auto exposure (clock-based only when auto exposure is off)."),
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
			settings::Field{ "CreativeLut", "Creative LUT file", &Settings::creativeLut }.Help("File name in Data/F4SE/Plugins/CommonwealthShaders/PostProcessing/LUTs; empty for none."),
			settings::Field{ "CreativeLutStrength", "Creative LUT strength", &Settings::creativeLutStrength, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Blend between the graded image and the creative LUT."),
			settings::Field{ "CreativeLutNight", "Creative LUT at night", &Settings::creativeLutNight, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Share of the creative LUT strength left at night."),
			settings::Field{ "GameCinematic", "Imagespace saturation, brightness and contrast", &Settings::gameCinematic, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("How much of the game's imagespace grading and its modifiers (VATS, low health) applies."),
			settings::Field{ "GameTint", "Imagespace tint", &Settings::gameTint, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("How much of the game's imagespace tint applies."),
			settings::Field{ "GameFade", "Imagespace fade", &Settings::gameFade, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("How much of the game's fades to a color apply."),
			settings::Field{ "GameLUT", "Imagespace LUT", &Settings::gameLut, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("How much of the game's 16^3 imagespace LUTs (ISGamma) applies after CS tone mapping; 0 prevents double-grading on vanilla weathers and modded interiors."),
			settings::Field{ "WeatherGradingNight", "Weather grading at night", &Settings::weatherGradingNight, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Share of per-weather grading overrides (temperature, saturation, contrast, gains) kept at night; 0 prevents daytime overcast/rain desaturation and cooling from applying at night."),
			settings::Field{ "ColorStyle", "Color style preset", &Settings::colorStyle }.Help("Curated or user-saved color grading style ID; 'natural_aces' keeps the neutral default look."),
			settings::Field{ "StyleStrength", "Style strength", &Settings::styleStrength, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Blend strength of the selected Color Style against the neutral baseline."),
			settings::Field{ "StyleNight", "Style at night", &Settings::styleNight, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Share of the Color Style kept at night so dark scenes and lamps stay natural."),
			settings::Field{ "HueShift", "Global hue shift", &Settings::hueShift, settings::Range{ -0.5f, 0.5f }, settings::Range{ -0.5f, 0.5f } }.Help("Global Oklch hue rotation in half-turns (0 is neutral)."),
			settings::Float3Field<Settings>{ "ShadowsOffset", "Shadows color offset (ACEScct log space; 0 is neutral).", &Settings::shadowsOffset, settings::Range{ -0.5f, 0.5f } },
			settings::Float3Field<Settings>{ "MidtonesOffset", "Midtones color offset (ACEScct log space; 0 is neutral).", &Settings::midtonesOffset, settings::Range{ -0.5f, 0.5f } },
			settings::Float3Field<Settings>{ "HighlightsOffset", "Highlights color offset (ACEScct log space; 0 is neutral).", &Settings::highlightsOffset, settings::Range{ -0.5f, 0.5f } },
			settings::Float3Field<Settings>{ "SdrLift", "Post-tonemap SDR black lift per channel (0 is neutral).", &Settings::sdrLift, settings::Range{ -0.25f, 0.25f } },
			settings::Float3Field<Settings>{ "SdrGamma", "Post-tonemap SDR midtone gamma per channel (0 is neutral).", &Settings::sdrGamma, settings::Range{ -0.5f, 0.5f } },
			settings::Float3Field<Settings>{ "SdrGain", "Post-tonemap SDR white gain per channel (1 is neutral).", &Settings::sdrGain, settings::Range{ 0.2f, 2.0f } },
			settings::Float3Field<Settings>{ "OklchRed", "Oklch Red band (Hue, Vibrance, Luminance).", &Settings::oklchRed, settings::Range{ -1.0f, 2.0f } },
			settings::Float3Field<Settings>{ "OklchOrange", "Oklch Orange band (Hue, Vibrance, Luminance).", &Settings::oklchOrange, settings::Range{ -1.0f, 2.0f } },
			settings::Float3Field<Settings>{ "OklchYellow", "Oklch Yellow band (Hue, Vibrance, Luminance).", &Settings::oklchYellow, settings::Range{ -1.0f, 2.0f } },
			settings::Float3Field<Settings>{ "OklchGreen", "Oklch Green band (Hue, Vibrance, Luminance).", &Settings::oklchGreen, settings::Range{ -1.0f, 2.0f } },
			settings::Float3Field<Settings>{ "OklchCyan", "Oklch Cyan band (Hue, Vibrance, Luminance).", &Settings::oklchCyan, settings::Range{ -1.0f, 2.0f } },
			settings::Float3Field<Settings>{ "OklchBlue", "Oklch Blue band (Hue, Vibrance, Luminance).", &Settings::oklchBlue, settings::Range{ -1.0f, 2.0f } },
			settings::Float3Field<Settings>{ "OklchMagenta", "Oklch Magenta band (Hue, Vibrance, Luminance).", &Settings::oklchMagenta, settings::Range{ -1.0f, 2.0f } },
			settings::Field{ "Sharpening", "CAS sharpening", &Settings::sharpening, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("AMD FidelityFX CAS 5-tap contrast-adaptive sharpening applied pre-HUD; 0 turns it off. Keep at 0 if using Upscaling Custom's own sharpening."),
			settings::Field{ "VignetteIntensity", "Optical vignette", &Settings::vignetteIntensity, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Physical cosine-fourth lens edge darkening; 0 turns it off."),
			settings::Field{ "VignetteSoftness", "Vignette softness", &Settings::vignetteSoftness, settings::Range{ 0.1f, 1.0f }, settings::Range{ 0.1f, 1.0f } }.Help("How gradually optical vignette falls off from center to corners."),
			settings::Field{ "FilmHalation", "Film halation", &Settings::filmHalation, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Warm red-orange analog film glow around strong highlights, reusing the bloom pyramid at near-zero cost; 0 turns it off."),
			settings::Field{ "FilmGrain", "Film grain", &Settings::filmGrain, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Luminance-weighted dynamic organic film grain strongest in midtones; 0 turns it off."),
			settings::Field{ "FilmGrainSize", "Film grain size", &Settings::filmGrainSize, settings::Range{ 0.5f, 3.0f }, settings::Range{ 0.5f, 3.0f } }.Help("Pixel size of film grain cells."),
			settings::Field{ "ChromaticAberration", "Chromatic aberration", &Settings::chromaticAberration, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Subtle radial lens color fringing at screen corners only; 0 turns it off."),
			settings::ChoiceField{ "CameraFilmback", "Sensor filmback", &Settings::cameraFilmback, kFilmbackChoices }.Help("Physical camera sensor format used to derive equivalent focal length and depth of field."),
			settings::Field{ "CameraSensorWidth", "Custom sensor width", &Settings::cameraSensorWidth, settings::Range{ 10.0f, 70.0f }, settings::Range{ 10.0f, 70.0f } }.Help("Horizontal sensor width in mm when Custom filmback is selected (36 mm = Full Frame)."),
			settings::Field{ "CameraFovOverride", "Override camera FOV by focal length", &Settings::cameraFovOverride }.Help("Off (recommended for gameplay): focal length follows the game's live projection so scopes, ADS and dialogue never conflict. On: drives PlayerCamera worldFOV from Focal Length for photography."),
			settings::Field{ "CameraFocalLength", "Focal length", &Settings::cameraFocalLength, settings::Range{ 14.0f, 200.0f }, settings::Range{ 14.0f, 200.0f } }.Help("Manual focal length in mm when Override camera FOV is enabled."),
			settings::Field{ "CameraFNumber", "Aperture (F-Number)", &Settings::cameraFNumber, settings::Range{ 1.2f, 22.0f }, settings::Range{ 1.2f, 22.0f } }.Help("Lens F-stop (e.g. f/2.8). Lower values widen bokeh and shallow DoF; higher values sharpen diffraction starbursts."),
			settings::Field{ "CameraApertureBlades", "Aperture blades", &Settings::cameraApertureBlades, settings::Range{ 5u, 9u }, settings::Range{ 5u, 9u } }.Help("Number of iris diaphragm blades (5-9); controls both DoF bokeh polygon and diffraction starburst rays."),
			settings::Field{ "CameraApertureRoundness", "Aperture roundness", &Settings::cameraApertureRoundness, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Blends iris bokeh between crisp polygon (0) and circular disc (1)."),
			settings::Field{ "CameraApertureRotation", "Aperture rotation", &Settings::cameraApertureRotation, settings::Range{ 0.0f, 360.0f }, settings::Range{ 0.0f, 360.0f } }.Help("Iris blade rotation in degrees for both bokeh polygons and starburst rays."),
			settings::Field{ "CameraShutterAngle", "Shutter angle", &Settings::cameraShutterAngle, settings::Range{ 0.0f, 360.0f }, settings::Range{ 0.0f, 360.0f } }.Help("Cinema shutter angle in degrees (180 deg = standard 1/48s cinema blur) driving Motion Blur."),
			settings::Field{ "LensFlare", "Physical lens flare", &Settings::lensFlare }.Help("Modern 4-component HDR lens flare (chromatic ghosts, optical halo, iris diffraction starbursts and anamorphic streaks) at quarter resolution; 0 VRAM when off."),
			settings::Field{ "SuppressVanillaLensFlare", "Replace vanilla billboard lens flare", &Settings::suppressVanillaLensFlare }.Help("Mutes Fallout 4's legacy 2D billboard lens flares while Physical lens flare is active to prevent double flares."),
			settings::Field{ "LensFlareIntensity", "Lens flare master intensity", &Settings::lensFlareIntensity, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.0f, 1.5f } }.Help("Master multiplier for physical lens flare energy."),
			settings::Field{ "LensFlareThreshold", "Flare highlight threshold", &Settings::lensFlareThreshold, settings::Range{ -4.0f, 10.0f }, settings::Range{ -2.0f, 8.0f } }.Help("Exposure-compensated highlight threshold (EV stops above middle grey) before flares trigger."),
			settings::Field{ "LensFlareKnee", "Flare threshold softness", &Settings::lensFlareKnee, settings::Range{ 0.1f, 4.0f }, settings::Range{ 0.1f, 4.0f } }.Help("Soft knee width (EV) smoothing the highlight onset to prevent flickering."),
			settings::Field{ "LensFlareGhostIntensity", "Chromatic ghosts", &Settings::lensFlareGhostIntensity, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.0f, 1.5f } }.Help("Multi-order internal lens reflection ghosts with spectral coating tint."),
			settings::Field{ "LensFlareGhostDispersion", "Ghost dispersion", &Settings::lensFlareGhostDispersion, settings::Range{ 0.0f, 0.1f }, settings::Range{ 0.0f, 0.08f } }.Help("Radial RGB chromatic separation on lens ghosts."),
			settings::Field{ "LensFlareHaloIntensity", "Optical halo", &Settings::lensFlareHaloIntensity, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.0f, 1.5f } }.Help("Barrel-reflection circular chromatic halo near frame edges."),
			settings::Field{ "LensFlareHaloRadius", "Halo radius", &Settings::lensFlareHaloRadius, settings::Range{ 0.2f, 0.9f }, settings::Range{ 0.2f, 0.9f } }.Help("Normalized radial position of the optical halo ring."),
			settings::Field{ "LensFlareHaloWidth", "Halo width", &Settings::lensFlareHaloWidth, settings::Range{ 0.05f, 0.8f }, settings::Range{ 0.05f, 0.8f } }.Help("Radial thickness of the optical halo ring."),
			settings::Field{ "LensFlareStarburstIntensity", "Aperture starburst", &Settings::lensFlareStarburstIntensity, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.0f, 1.5f } }.Help("Iris-blade diffraction starburst spikes around strong light sources; ray count follows Aperture blades."),
			settings::Field{ "LensFlareStarburstLength", "Starburst length", &Settings::lensFlareStarburstLength, settings::Range{ 0.1f, 1.5f }, settings::Range{ 0.1f, 1.5f } }.Help("Reach of aperture diffraction rays across the frame."),
			settings::Field{ "LensFlareAnamorphicIntensity", "Anamorphic streak", &Settings::lensFlareAnamorphicIntensity, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.0f, 1.5f } }.Help("Horizontal cinema anamorphic lens flare streak across bright highlights."),
			settings::Field{ "LensFlareAnamorphicLength", "Anamorphic streak length", &Settings::lensFlareAnamorphicLength, settings::Range{ 0.1f, 1.5f }, settings::Range{ 0.1f, 1.5f } }.Help("Horizontal spread of anamorphic cinema streaks."),
			settings::Float3Field<Settings>{ "LensFlareAnamorphicTint", "Anamorphic streak coating tint.", &Settings::lensFlareAnamorphicTint, settings::Range{ 0.0f, 2.0f } },
			settings::Field{ "LensFlareDirt", "Lens coating micro-scatter", &Settings::lensFlareDirt, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Subtle procedural low-frequency lens coating micro-dust modulation on flares."),
			settings::Field{ "DepthOfField", "Physical depth of field", &Settings::dof }.Help("Linear HDR thin-lens diaphragm depth of field with polygonal bokeh, cat's-eye vignetting and dialogue focus; replaces vanilla DoF and uses 0 VRAM when off."),
			settings::ChoiceField{ "DofFocusMode", "Focus mode", &Settings::dofFocusMode, kDofFocusModeChoices }.Help("Smart Auto: center autofocus + dialogue head lock; Dialogue / Target Only: shallow DoF only in dialogue; Manual: fixed meter distance."),
			settings::ChoiceField{ "DofQuality", "Bokeh gather quality", &Settings::dofQuality, kDofQualityChoices }.Help("4-ring (80-tap adaptive) for high FPS or 5-ring (120-tap adaptive) for smoother large bokeh discs."),
			settings::Field{ "DofManualFocus", "Manual focus distance", &Settings::dofManualFocus, settings::Range{ 0.15f, 500.0f }, settings::Range{ 0.15f, 120.0f } }.Help("Focus plane distance in meters in Manual mode."),
			settings::Field{ "DofFocusPointX", "Focus point X", &Settings::dofFocusPointX, settings::Range{ 0.05f, 0.95f }, settings::Range{ 0.05f, 0.95f } }.Help("Horizontal screen coordinate sampled by autofocus."),
			settings::Field{ "DofFocusPointY", "Focus point Y", &Settings::dofFocusPointY, settings::Range{ 0.05f, 0.95f }, settings::Range{ 0.05f, 0.95f } }.Help("Vertical screen coordinate sampled by autofocus."),
			settings::Field{ "DofTransitionSpeed", "Focus transition speed", &Settings::dofTransitionSpeed, settings::Range{ 0.5f, 30.0f }, settings::Range{ 0.5f, 20.0f } }.Help("How rapidly focus tracks distance changes (higher snaps faster)."),
			settings::Field{ "DofFarBlurScale", "Far field blur scale", &Settings::dofFarBlurScale, settings::Range{ 0.0f, 3.0f }, settings::Range{ 0.0f, 2.5f } }.Help("Artistic multiplier on background out-of-focus bokeh size."),
			settings::Field{ "DofNearBlurScale", "Near field blur scale", &Settings::dofNearBlurScale, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.0f, 1.5f } }.Help("Artistic multiplier on foreground out-of-focus bokeh blur."),
			settings::Field{ "DofMaxCoCRadius", "Max bokeh disc radius", &Settings::dofMaxCoCRadius, settings::Range{ 0.004f, 0.06f }, settings::Range{ 0.004f, 0.05f } }.Help("Maximum circle-of-confusion radius as a fraction of screen width."),
			settings::Field{ "DofCatEyeVignetting", "Cat's-eye optical vignetting", &Settings::dofCatEyeVignetting, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Clips off-axis bokeh discs into realistic cinema cat's-eye ovals near screen edges."),
			settings::Field{ "DofPetzvalSwirl", "Petzval vintage swirl", &Settings::dofPetzvalSwirl, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Tangentially stretches peripheral bokeh highlights like vintage Petzval lenses."),
			settings::Field{ "DofHighlightBoost", "HDR bokeh highlight boost", &Settings::dofHighlightBoost, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Preserves crisp, luminous specular bokeh discs on night lamps and neon."),
			settings::Field{ "DofFirstPersonProtection", "First-person weapon protection", &Settings::dofFirstPersonProtection, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Protects first-person weapon and hands from near-plane blur (1 = always sharp)."),
			settings::Field{ "DofGameplayAutoSuspend", "Gameplay auto-suspend", &Settings::dofGameplayAutoSuspend }.Help("Smoothly suspends DoF during iron sights, scopes, VATS, Pip-Boy, terminals, workbenches and menus."),
			settings::Field{ "DofDialogueTargetFocus", "Dialogue head lock", &Settings::dofDialogueTargetFocus }.Help("Automatically focuses on the speaking NPC's head during dialogue."),
			settings::Field{ "LensDistortion", "Lens distortion", &Settings::lensDistortion, settings::Range{ -0.35f, 0.35f }, settings::Range{ -0.25f, 0.25f } }.Help("Corner-normalized optical distortion applied pre-HUD (positive = wide-angle barrel, negative = telephoto pincushion); 0 turns it off."),
			settings::Field{ "LensDistortionAuto", "Auto distortion from focal length", &Settings::lensDistortionAuto }.Help("Derives subtle physical barrel/pincushion distortion automatically from the live equivalent focal length."),
			settings::Field{ "ChromaticFalloff", "Chromatic aberration falloff", &Settings::chromaticFalloff, settings::Range{ 1.0f, 6.0f }, settings::Range{ 1.0f, 6.0f } }.Help("Radial power curve confining lens chromatic aberration to outer corners while keeping the center crisp."),
			settings::Field{ "PeripheralSoftness", "Peripheral lens softness", &Settings::peripheralSoftness, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Field-curvature corner softness strongest at frame corners (0 sampling cost in screen center); 0 turns it off."),
			settings::Field{ "PeripheralFalloff", "Peripheral softness falloff", &Settings::peripheralFalloff, settings::Range{ 1.0f, 6.0f }, settings::Range{ 1.0f, 6.0f } }.Help("How tightly peripheral softness is confined to outer edges."),
			settings::Field{ "VignetteFollowAperture", "Vignette follows aperture", &Settings::vignetteFollowAperture }.Help("Adds subtle physical optical vignetting automatically at wide apertures (below f/4)."),
			settings::Field{ "MotionBlur", "Shutter motion blur", &Settings::motionBlur }.Help("Depth-aware 3-pass tile NeighborMax cinema motion blur driven by Shutter angle; replaces vanilla motion blur and uses 0 VRAM when off."),
			settings::Field{ "MotionBlurIntensity", "Motion blur strength", &Settings::motionBlurIntensity, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.0f, 1.5f } }.Help("Additional strength multiplier on top of Shutter angle (1.0 = physical 180 deg shutter)."),
			settings::Field{ "MotionBlurSamples", "Motion blur samples", &Settings::motionBlurSamples, settings::Range{ 8u, 16u }, settings::Range{ 8u, 16u } }.Help("Symmetric tap count along the local motion vector."),
			settings::Field{ "MotionBlurMaxRadius", "Motion blur max radius", &Settings::motionBlurMaxRadius, settings::Range{ 8.0f, 48.0f }, settings::Range{ 8.0f, 48.0f } }.Help("Maximum blur reach in 1080p-equivalent pixels (automatically scaled for 1440p/4K)."),
			settings::Field{ "MotionBlurExcludeFirstPerson", "Exclude first-person weapon blur", &Settings::motionBlurExcludeFirstPerson }.Help("Prevents first-person gun and hands from smearing during fast camera turns."),
			settings::Field{ "SplitCompare", "Live split-screen compare", &Settings::splitCompare }.Help("Splits the screen live: Default ACES on the left, active Color Style and camera optics on the right."),
			settings::Field{ "SplitComparePosition", "Split-screen position", &Settings::splitComparePosition, settings::Range{ 0.05f, 0.95f }, settings::Range{ 0.05f, 0.95f } }.Help("Horizontal position of the split-screen divider.") }
	};

	// The settings a weather may override (the "postprocessing" block): each weather's own grading, three-way tonal
	// gains, bloom and veiling glare strength. Not metering, night/interior offsets, local exposure, nor the LUT file.
	inline constexpr std::array<std::string_view, 14> kWeatherVariables{
		"ExposureCompensation", "Temperature", "Tint", "Saturation", "Vibrance", "Contrast", "ShadowsGain", "MidtonesGain", "HighlightsGain", "BloomIntensity", "GlareStrength",
		"CreativeLutStrength", "GameCinematic", "GameTint"
	};

	// The settings on switching from a look to Custom: carries over only the look's curve ownership (tonemapper,
	// bloom mix, and curve parameters) without mutating the user's independent exposure, contrast, saturation, or
	// metering sliders — keeping Look <-> Custom round-trips strictly idempotent with zero cumulative drift.
	inline Settings EnterCustom(const Settings& a_settings)
	{
		if (a_settings.look >= kLooks.size())
			return a_settings;
		const auto& look = kLooks[a_settings.look];
		Settings result = a_settings;
		result.look = kCustomLook;
		result.tonemapper = look.tonemapper;
		result.bloomIntensity = look.bloomIntensity;
		const auto& parameters = look.params[0] != 0.0f ? look.params : kTonemappers[look.tonemapper].defaults;
		result.curveParameters = { parameters[0], parameters[1], parameters[2], parameters[3] };
		result.curveParameters2 = { parameters[4], parameters[5], parameters[6], parameters[7] };
		return result;
	}
}
