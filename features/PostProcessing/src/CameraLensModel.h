#pragma once

#include "PostProcessingSettings.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameState.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <string_view>

namespace cs::features::post_processing::camera_lens
{
	inline constexpr float kUnitsPerMeter = 70.0f;
	inline constexpr float kMetersPerUnit = 1.0f / kUnitsPerMeter;
	// 5 concentric rings at 8 * ring samples per ring: 8 + 16 + 24 + 32 + 40 = 120 samples.
	// 4-ring performance mode consumes the first 80 samples scaled by 1.222222222f.
	inline constexpr std::uint32_t kBokehRingCount5 = 5u;
	inline constexpr std::uint32_t kBokehSampleCount4 = 80u;
	inline constexpr std::uint32_t kBokehSampleCount5 = 120u;

	enum class FilmbackPreset : std::uint32_t
	{
		kFullFrame = 0,
		kSuper35 = 1,
		kApsC = 2,
		kCustom = 3
	};

	enum class FocusMode : std::uint32_t
	{
		kSmartAuto = 0,
		kDialogueTarget = 1,
		kManual = 2
	};

	struct LensPresetInfo
	{
		std::string_view id;
		std::string_view nameEn;
		std::string_view nameZh;
	};

	inline constexpr std::array<LensPresetInfo, 5> kLensPresets{ {
		{ "clean_off", "Clean / Off (Default)", "纯净关闭（默认）" },
		{ "modern_prime", "Modern Cinema Prime (f/2.8)", "现代电影定焦 (f/2.8)" },
		{ "anamorphic_cinema", "Anamorphic 2x Cinema", "变形宽银幕电影镜" },
		{ "vintage_70s", "Vintage 70s Prime (f/1.8)", "70年代复古大光圈 (f/1.8)" },
		{ "tactical_bodycam", "Tactical Bodycam", "战术实拍广角镜" },
	} };

	struct ApertureSample
	{
		float x = 0.0f;
		float y = 0.0f;
		float radialWeight = 1.0f;
		float canonicalRadius = 0.0f;
	};
	static_assert(sizeof(ApertureSample) == 16);

	struct PhysicalCameraState
	{
		bool valid = false;

		float sensorWidthMM = 36.0f;
		float effectiveSensorWidthMM = 36.0f;
		float focalLengthMM = 24.0f;
		float horizontalFovDeg = 80.0f;
		float verticalFovDeg = 50.0f;
		float aspectRatio = 16.0f / 9.0f;

		float fNumber = 2.8f;
		std::uint32_t apertureBlades = 6u;
		float apertureRoundness = 0.35f;
		float apertureRotationDeg = 0.0f;
		float shutterAngleDeg = 180.0f;

		FocusMode focusMode = FocusMode::kSmartAuto;
		float manualFocusMeters = 5.0f;
		float focusCoord[2]{ 0.5f, 0.5f };
		float focusTransitionAlpha = 1.0f;

		bool dialogueActive = false;
		bool targetActive = false;
		bool targetProjected = false;
		float targetScreenUV[2]{ 0.5f, 0.5f };
		float targetDistanceMeters = 3.0f;

		// Smooth [0, 1] weights suspending effects during gameplay-critical UI/ADS states.
		float gameplayDoFFade = 1.0f;
		float gameplayMotionBlurFade = 1.0f;

		// Effective L3 optical scalars derived from physical camera state + user settings.
		float effectiveDistortion = 0.0f;
		float apertureVignetteBoost = 0.0f;
		float fNumberDiffractionScale = 1.0f;
	};

	[[nodiscard]] inline float SensorWidthForPreset(std::uint32_t a_preset, float a_customWidthMM) noexcept
	{
		switch (static_cast<FilmbackPreset>(a_preset)) {
		case FilmbackPreset::kSuper35:
			return 24.89f;
		case FilmbackPreset::kApsC:
			return 23.6f;
		case FilmbackPreset::kCustom:
			return std::clamp(a_customWidthMM, 10.0f, 70.0f);
		case FilmbackPreset::kFullFrame:
		default:
			return 36.0f;
		}
	}

	// Projection._11 = 1 / tan(hFov / 2) = 2 * f / W_sensor  =>  f = 0.5 * W_sensor * Projection._11.
	[[nodiscard]] inline float ComputeEquivalentFocalLengthMM(float a_sensorWidthMM, float a_proj11) noexcept
	{
		if (!std::isfinite(a_proj11) || a_proj11 <= 1e-4f)
			return 35.0f;
		return std::clamp(0.5f * (std::max)(a_sensorWidthMM, 1.0f) * a_proj11, 8.0f, 600.0f);
	}

	[[nodiscard]] inline float ComputeHorizontalFovDeg(float a_sensorWidthMM, float a_focalLengthMM) noexcept
	{
		const float f = (std::max)(a_focalLengthMM, 1.0f);
		const float w = (std::max)(a_sensorWidthMM, 1.0f);
		const float rad = 2.0f * std::atan(w / (2.0f * f));
		return std::clamp(rad * (180.0f / std::numbers::pi_v<float>), 10.0f, 145.0f);
	}

	// Thin-lens signed circle-of-confusion radius as fraction of screen width (Lee 2008 / UE 5.6 DiaphragmDoF).
	// Negative = foreground (near field), Positive = background (far field).
	[[nodiscard]] inline float ComputeThinLensCoCRadius(
		float a_depthMeters,
		float a_focusMeters,
		float a_focalLengthMM,
		float a_fNumber,
		float a_sensorWidthMM) noexcept
	{
		const float zM = (std::max)(a_depthMeters, 1e-4f);
		const float s1M = (std::max)(a_focusMeters, 1e-3f);
		const float fMM = (std::max)(a_focalLengthMM, 1.0f);
		const float n = (std::max)(a_fNumber, 0.7f);
		const float s1MM = s1M * 1000.0f;
		const float denomMM = (std::max)(s1MM - fMM, 1.0f);
		const float cocDiameterMM = ((fMM * fMM) / n) / denomMM * (std::abs(zM - s1M) / zM);
		const float radiusFraction = (0.5f * cocDiameterMM) / (std::max)(a_sensorWidthMM, 1.0f);
		return zM < s1M ? -radiusFraction : radiusFraction;
	}

	// Computes subtle optical barrel/pincushion distortion from equivalent 35mm focal length (wide = slight barrel, tele = slight pincushion).
	[[nodiscard]] inline float ComputeAutoDistortionFromFocal(float a_focalLengthMM, float a_sensorWidthMM) noexcept
	{
		const float eq35 = a_focalLengthMM * (36.0f / (std::max)(a_sensorWidthMM, 1.0f));
		// Neutral around 45-50 mm normal prime; +0.08 at 20 mm wide; -0.04 at 100 mm tele.
		const float logRatio = std::log2(45.0f / std::clamp(eq35, 14.0f, 200.0f));
		return std::clamp(logRatio * 0.065f, -0.06f, 0.10f);
	}

	// Wide apertures (< f/4) naturally increase mechanical/optical corner darkening.
	[[nodiscard]] inline float ComputeApertureVignetteBoost(float a_fNumber) noexcept
	{
		const float t = std::clamp((4.0f - a_fNumber) / 2.8f, 0.0f, 1.0f);
		return t * t * 0.32f;
	}

	// Stopping down increases iris-edge diffraction visibility relative to total pupil area (f/1.4 soft -> f/8+ crisp starburst).
	[[nodiscard]] inline float ComputeDiffractionFNumberScale(float a_fNumber) noexcept
	{
		const float t = std::clamp((a_fNumber - 1.4f) / 6.6f, 0.0f, 1.0f);
		return 0.55f + 0.85f * (t * t * (3.0f - 2.0f * t));
	}

	// Builds 120 area-normalized concentric polygonal iris samples (5 rings: 8, 16, 24, 32, 40 taps).
	// Roundness in [0, 1] morphs cleanly between a crisp N-gon and a unit circle.
	[[nodiscard]] inline std::array<ApertureSample, kBokehSampleCount5> BuildProceduralApertureSamples(
		std::uint32_t a_blades, float a_roundness) noexcept
	{
		const std::uint32_t n = std::clamp(a_blades, 5u, 9u);
		const float roundness = std::clamp(a_roundness, 0.0f, 1.0f);
		const float pi = std::numbers::pi_v<float>;
		const float sector = (2.0f * pi) / static_cast<float>(n);
		const float halfSector = 0.5f * sector;
		const float cosHalf = std::cos(halfSector);

		// Area normalization: regular N-gon inscribed in r=1 has area 0.5*N*sin(2pi/N); rescale so polygon
		// area matches the unit circle pi, preventing brightness/radius jumps as blade count or roundness changes.
		const float polyAreaRatio = (0.5f * static_cast<float>(n) * std::sin(sector)) / pi;
		const float areaScale = 1.0f / std::sqrt(std::lerp(polyAreaRatio, 1.0f, roundness));

		std::array<ApertureSample, kBokehSampleCount5> samples{};
		std::size_t idx = 0;
		for (std::uint32_t ring = 1u; ring <= kBokehRingCount5; ++ring) {
			const std::uint32_t count = ring * 8u;
			const float canonicalR = static_cast<float>(ring) / (static_cast<float>(kBokehRingCount5) + 0.5f);
			// Equal-annulus radial weight so outer rings carry physical bokeh area.
			const float radialWeight = canonicalR;
			for (std::uint32_t j = 0u; j < count; ++j) {
				const float theta = (static_cast<float>(j) + 0.5f) * ((2.0f * pi) / static_cast<float>(count));
				// Distance from center to regular N-gon boundary at angle theta.
				const float localAngle = std::fmod(theta + halfSector, sector) - halfSector;
				const float polyR = cosHalf / (std::max)(std::cos(localAngle), 1e-4f);
				const float shapedR = canonicalR * std::lerp(polyR, 1.0f, roundness) * areaScale;
				samples[idx++] = ApertureSample{
					.x = shapedR * std::cos(theta),
					.y = shapedR * std::sin(theta),
					.radialWeight = radialWeight,
					.canonicalRadius = canonicalR
				};
			}
		}
		return samples;
	}

	// Applies one of the curated physical lens presets to camera/lens fields only (never mutates color grading or exposure).
	inline void ApplyLensPreset(Settings& a_settings, std::size_t a_presetIndex) noexcept
	{
		switch (a_presetIndex) {
		case 0:  // Clean / Off (Default)
			a_settings.cameraFovOverride = false;
			a_settings.lensFlare = false;
			a_settings.dof = false;
			a_settings.motionBlur = false;
			a_settings.lensDistortion = 0.0f;
			a_settings.lensDistortionAuto = false;
			a_settings.chromaticAberration = 0.0f;
			a_settings.peripheralSoftness = 0.0f;
			a_settings.vignetteIntensity = 0.0f;
			a_settings.vignetteFollowAperture = false;
			a_settings.filmHalation = 0.0f;
			a_settings.filmGrain = 0.0f;
			break;
		case 1:  // Modern Cinema Prime (f/2.8)
			a_settings.cameraFilmback = 0;
			a_settings.cameraFovOverride = false;
			a_settings.cameraFNumber = 2.8f;
			a_settings.cameraApertureBlades = 7;
			a_settings.cameraApertureRoundness = 0.45f;
			a_settings.cameraApertureRotation = 15.0f;
			a_settings.lensFlare = true;
			a_settings.lensFlareIntensity = 0.40f;
			a_settings.lensFlareGhostIntensity = 0.35f;
			a_settings.lensFlareHaloIntensity = 0.20f;
			a_settings.lensFlareStarburstIntensity = 0.35f;
			a_settings.lensFlareAnamorphicIntensity = 0.0f;
			a_settings.dof = true;
			a_settings.dofFocusMode = 0;
			a_settings.dofCatEyeVignetting = 0.35f;
			a_settings.dofPetzvalSwirl = 0.0f;
			a_settings.lensDistortion = 0.0f;
			a_settings.lensDistortionAuto = false;
			a_settings.chromaticAberration = 0.12f;
			a_settings.chromaticFalloff = 3.0f;
			a_settings.peripheralSoftness = 0.08f;
			a_settings.vignetteIntensity = 0.18f;
			a_settings.vignetteFollowAperture = true;
			a_settings.filmHalation = 0.0f;
			a_settings.filmGrain = 0.08f;
			break;
		case 2:                             // Anamorphic 2x Cinema
			a_settings.cameraFilmback = 1;  // Super 35
			a_settings.cameraFovOverride = false;
			a_settings.cameraFNumber = 2.4f;
			a_settings.cameraApertureBlades = 6;
			a_settings.cameraApertureRoundness = 0.25f;
			a_settings.cameraApertureRotation = 0.0f;
			a_settings.lensFlare = true;
			a_settings.lensFlareIntensity = 0.55f;
			a_settings.lensFlareGhostIntensity = 0.55f;
			a_settings.lensFlareHaloIntensity = 0.30f;
			a_settings.lensFlareStarburstIntensity = 0.20f;
			a_settings.lensFlareAnamorphicIntensity = 0.65f;
			a_settings.lensFlareAnamorphicLength = 0.85f;
			a_settings.lensFlareAnamorphicTint = { 0.34f, 0.66f, 1.0f };
			a_settings.dof = true;
			a_settings.dofFocusMode = 0;
			a_settings.dofCatEyeVignetting = 0.65f;
			a_settings.dofPetzvalSwirl = 0.0f;
			a_settings.lensDistortion = 0.04f;
			a_settings.lensDistortionAuto = false;
			a_settings.chromaticAberration = 0.22f;
			a_settings.chromaticFalloff = 2.5f;
			a_settings.peripheralSoftness = 0.15f;
			a_settings.vignetteIntensity = 0.24f;
			a_settings.vignetteFollowAperture = true;
			a_settings.filmHalation = 0.15f;
			a_settings.filmGrain = 0.12f;
			break;
		case 3:  // Vintage 70s Prime (f/1.8)
			a_settings.cameraFilmback = 0;
			a_settings.cameraFovOverride = false;
			a_settings.cameraFNumber = 1.8f;
			a_settings.cameraApertureBlades = 6;
			a_settings.cameraApertureRoundness = 0.15f;
			a_settings.cameraApertureRotation = 30.0f;
			a_settings.lensFlare = true;
			a_settings.lensFlareIntensity = 0.50f;
			a_settings.lensFlareGhostIntensity = 0.60f;
			a_settings.lensFlareHaloIntensity = 0.35f;
			a_settings.lensFlareStarburstIntensity = 0.30f;
			a_settings.lensFlareAnamorphicIntensity = 0.12f;
			a_settings.lensFlareAnamorphicTint = { 1.0f, 0.76f, 0.42f };
			a_settings.dof = true;
			a_settings.dofFocusMode = 0;
			a_settings.dofCatEyeVignetting = 0.70f;
			a_settings.dofPetzvalSwirl = 0.45f;
			a_settings.lensDistortion = 0.03f;
			a_settings.lensDistortionAuto = false;
			a_settings.chromaticAberration = 0.28f;
			a_settings.chromaticFalloff = 2.2f;
			a_settings.peripheralSoftness = 0.28f;
			a_settings.vignetteIntensity = 0.30f;
			a_settings.vignetteFollowAperture = true;
			a_settings.filmHalation = 0.32f;
			a_settings.filmGrain = 0.22f;
			break;
		case 4:                             // Tactical Bodycam
			a_settings.cameraFilmback = 2;  // APS-C
			a_settings.cameraFovOverride = false;
			a_settings.cameraFNumber = 5.6f;
			a_settings.cameraApertureBlades = 5;
			a_settings.cameraApertureRoundness = 0.20f;
			a_settings.cameraApertureRotation = 0.0f;
			a_settings.lensFlare = true;
			a_settings.lensFlareIntensity = 0.35f;
			a_settings.lensFlareGhostIntensity = 0.25f;
			a_settings.lensFlareHaloIntensity = 0.18f;
			a_settings.lensFlareStarburstIntensity = 0.50f;
			a_settings.lensFlareAnamorphicIntensity = 0.0f;
			a_settings.dof = false;
			a_settings.lensDistortion = 0.12f;
			a_settings.lensDistortionAuto = false;
			a_settings.chromaticAberration = 0.35f;
			a_settings.chromaticFalloff = 2.0f;
			a_settings.peripheralSoftness = 0.20f;
			a_settings.vignetteIntensity = 0.26f;
			a_settings.vignetteFollowAperture = false;
			a_settings.filmHalation = 0.0f;
			a_settings.filmGrain = 0.18f;
			break;
		default:
			break;
		}
	}

	class Controller
	{
	public:
		// Installs the lightweight BSImagespaceShaderLensFlare::RenderLensFlare suppression hook once.
		static void InstallVanillaLensFlareSuppressionHook();
		static void SetVanillaLensFlareSuppressed(bool a_suppressed) noexcept;

		void Update(
			const Settings& a_settings,
			const engine::WorldCameraRecord* a_camera,
			const render::FrameState& a_frameState,
			float a_aspectRatio,
			float a_deltaSec) noexcept;

		[[nodiscard]] const PhysicalCameraState& State() const noexcept { return _state; }

	private:
		void UpdateFovOverride(bool a_enableOverride, float a_targetFovDeg) noexcept;
		void ResolveDialogueTarget(const engine::WorldCameraRecord* a_camera) noexcept;
		void UpdateGameplaySuspensions(const Settings& a_settings, const render::FrameState& a_frameState, float a_deltaSec) noexcept;

		PhysicalCameraState _state{};
		float _restoreFov = 0.0f;
		float _lastAppliedFov = 0.0f;
		bool _fovApplied = false;
		bool _fovExternallyModified = false;
	};
}
