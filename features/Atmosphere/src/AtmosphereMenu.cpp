// Sky & Atmosphere: the settings page.

#include "Atmosphere.h"
#include "AtmosphereInternal.h"

#include "CloudShadows.h"
#include "LightLimitFix.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "Render/FrameProfiler.h"
#include "SkySync.h"
#include "World/EditorIDs.h"

#include <DearModdingUI/Client.h>

#include <cmath>
#include <format>
#include <string>

namespace cs::features
{
	using namespace atmosphere::detail;

	namespace
	{
		namespace at = atmosphere;
	}

	void Atmosphere::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		// Detail sections start closed; the weather, the hour and the review sequence are on the Weather page.
		constexpr ui::Collapsible closed{};
		if (_failed)
			dmui::ui::TextDisabled("Shaders or resources failed; the stock sky is in use.");
		if (const ui::Section section{ "atmosphere-sky", "Sky" }; section) {
			field(&Settings::skyBrightness, { .format = "%.2f" });
			field(&Settings::authoredBlend, { .format = "%.2f" });
			field(&Settings::weatherSkyBlend, { .format = "%.2f" });
			field(&Settings::coveredSkyGrey);
			field(&Settings::cloudDeckSky);
			field(&Settings::modelFog);
			field(&Settings::sunFromClearSky);
			if (_fixedSun.valid) {
				const auto name = cs::engine::GetEditorID(_fixedSun.reference);
				const float noon = std::asin(std::clamp(_fixedSun.noonZ, -1.0f, 1.0f)) * 180.0f / 3.14159265f;
				dmui::ui::TextDisabled("%s", std::format("Sun above the atmosphere {:.3f}: clear sky {:.3f} ({}, noon sun {:.1f} deg) x weather {:.2f}", _fixedSun.illuminance,
												 _fixedSun.top, name.empty() ? std::string_view{ "clear-sky reference" } : name, noon, _fixedSun.factor)
												 .c_str());
			} else {
				dmui::ui::TextDisabled("No clear-sky reference in this climate: the last sun stays.");
			}
			field(&Settings::groundSunTint, { .format = "%.2f" });
			field(&Settings::cloudLitSun, { .format = "%.2f" });
			field(&Settings::groundSunFromModel);
			field(&Settings::ambientFromModel);
			field(&Settings::groundMoonFromModel);
			if (_settings.groundMoonFromModel)
				dmui::ui::TextDisabled("%s", _inputs.groundMoonFromModel ? std::format("Ground moon from the model: {:.5f} {:.5f} {:.5f}", _groundMoonLight[0], _groundMoonLight[1], _groundMoonLight[2]).c_str() :
																		   "Ground moon from the model: needs Sky Sync, Cloud Shadows and the volumetric clouds; the game's light stays.");
			if (_settings.ambientFromModel)
				dmui::ui::TextDisabled("%s", _modelAmbientActive ? std::format("Ambient from the model: up {:.3f} {:.3f} {:.3f}, down {:.3f} {:.3f} {:.3f}", _modelAmbient[12], _modelAmbient[13], _modelAmbient[14], _modelAmbient[15], _modelAmbient[16], _modelAmbient[17]).c_str() :
																   "Ambient from the model: needs Sky Sync and the sky's light read back; the game's ambient stays.");
			if (_settings.groundSunFromModel)
				dmui::ui::TextDisabled("%s", _inputs.groundSunFromModel ? std::format("Ground sun from the model: {:.3f} {:.3f} {:.3f}", _groundSunLight[0], _groundSunLight[1], _groundSunLight[2]).c_str() :
																		  "Ground sun from the model: needs Sky Sync, Cloud Shadows and the volumetric clouds; the game's light stays.");
			if (_live.Draft().cloudLitSun > 0.0f || _settings.cloudLitSun > 0.0f)
				dmui::ui::TextDisabled("%s", std::format("Clouds around you: occlusion {:.2f}, contrast {:.2f}; shadow opacity {:.2f}, sunlight x{:.2f}", _cloudOcclusion, _cloudContrast, _cloudLitOpacity, _inputs.groundSunScale).c_str());
			field(&Settings::authoredBrightness, { .format = "%.2f" });
			field(&Settings::cloudRelight, { .format = "%.2f" });
		}
		if (const ui::Section section{ "atmosphere-celestial", "Sun, Moon & Stars" }; section) {
			field(&Settings::sunDiameter, { .format = "%.2f deg" });
			field(&Settings::sunDiscBrightness, { .format = "%.0f", .flags = dmui::ui::SliderFlags::kLogarithmic });
			field(&Settings::sunGlare, { .format = "%.2f" });
			field(&Settings::moonBrightness, { .format = "%.2f" });
			field(&Settings::moonExposure, { .format = "%.1f EV" });
			field(&Settings::moonFromClearNight);
			if (_settings.moonFromClearNight && _fixedSun.valid && _fixedSun.moonTop > 0.0f)
				dmui::ui::TextDisabled("%s", std::format("Full moon from the clear night {:.5f}: {:.1f} EV over the real full moon", _fixedSun.moonTop, _fixedSun.moonEv).c_str());
			field(&Settings::nightFollowFade);
			field(&Settings::moonDiscBrightness, { .format = "%.1f", .flags = dmui::ui::SliderFlags::kLogarithmic });
			field(&Settings::starBrightness, { .format = "%.2f" });
			field(&Settings::nightAirglow, { .format = "%.4f" });
			field(&Settings::sunIlluminance, { .format = "%.2f" });
		}
		if (const ui::Section section{ "atmosphere-medium", "Atmosphere" }; section) {
			field(&Settings::haze, { .format = "%.2f" });
			field(&Settings::weatherHaze);
			field(&Settings::ozone, { .format = "%.2f" });
			field(&Settings::groundAlbedo, { .format = "%.2f" });
			field(&Settings::multipleScattering, { .format = "%.2f" });
		}
		if (const ui::Section section{ "atmosphere-clouds", "Volumetric Clouds" }; section) {
			field(&Settings::volumetricClouds);
			field(&Settings::cloudCoverage, { .format = "%.2f" });
			field(&Settings::cloudDistance, { .format = "%.0f" });
			// Only while the 2D layers stay (CloudReplaceLayers off); otherwise the pull is 0 and the slider does nothing.
			if (!_live.Get().cloudReplaceLayers)
				field(&Settings::cloudLayerPull, { .format = "%.2f" });
			field(&Settings::cloudPrecipitation);
			dmui::ui::TextDisabled("%s", std::format("Weather template {} (from {}), coverage {:.2f}, type {:.2f}, base {:.2f} km, thickness {:.2f} km", _inputs.cloudTemplate, _inputs.cloudLastTemplate, _inputs.cloudCoverage, _inputs.cloudType, _inputs.cloudBase, _inputs.cloudThickness).c_str());
			dmui::ui::TextWrapped("Each weather takes the clouds of its template (Data/F4SE/Plugins/FO4CommunityShaders/Weather/*.toml). Edit a weather's clouds, or its template's for every weather that uses it, on the Weather page under Per-Weather Overrides.");
		}
		if (const ui::Section section{ "atmosphere-cloud-shape", "Cloud Shape", closed }; section) {
			field(&Settings::cloudBodies, { .format = "%.2f" });
			field(&Settings::cloudBodyFill, { .format = "%.2f" });
			field(&Settings::cloudBodyTop, { .format = "%.2f" });
			field(&Settings::cloudFragments, { .format = "%.2f" });
			field(&Settings::cloudTypeProfiles, { .format = "%.2f" });
			field(&Settings::cloudShapeSize, { .format = "%.1f" });
			field(&Settings::cloudDetailSize, { .format = "%.2f" });
			field(&Settings::cloudDetail, { .format = "%.2f" });
			field(&Settings::cloudDetailFine, { .format = "%.2f" });
			field(&Settings::cloudCurl, { .format = "%.2f" });
			field(&Settings::cloudEdgeSharpness, { .format = "%.2f" });
			field(&Settings::cloudMidTexture);
			field(&Settings::cloudUpperGenera);
			field(&Settings::cloudSheetLight);
			field(&Settings::cloudIcePhase);
			if (_live.Get().cloudUpperGenera) {
				field(&Settings::cloudAltostratusTexture);
				field(&Settings::cloudCirrusTexture);
				field(&Settings::cloudCirrostratusTexture);
				field(&Settings::cloudCirrocumulusTexture);
			}
		}
		if (const ui::Section section{ "atmosphere-cloud-lighting", "Cloud Lighting", closed }; section) {
			field(&Settings::cloudAmbient, { .format = "%.2f" });
			field(&Settings::cloudSkyOcclusion, { .format = "%.2f" });
			field(&Settings::cloudSkyDirection, { .format = "%.2f" });
			field(&Settings::cloudGroundBounce, { .format = "%.2f" });
			field(&Settings::cloudMultipleScattering, { .format = "%.2f" });
			field(&Settings::cloudMultipleFalloff, { .format = "%.2f" });
			field(&Settings::cloudPenetration, { .format = "%.2f" });
			field(&Settings::cloudForwardScattering, { .format = "%.2f" });
			field(&Settings::cloudForwardFade, { .format = "%.1f" });
			field(&Settings::cloudPowder, { .format = "%.2f" });
			field(&Settings::cloudDeepTint, { .format = "%.2f" });
			field(&Settings::cloudDiffusion);
			field(&Settings::cloudForwardPeak);
			field(&Settings::cloudLightErosion, { .format = "%.2f" });
			field(&Settings::cloudHighShading, { .format = "%.2f" });
		}
		if (const ui::Section section{ "atmosphere-cloud-quality", "Cloud Quality", closed }; section) {
			field(&Settings::cloudSteps);
			field(&Settings::cloudResolution);
			field(&Settings::cloudAccumulation, { .format = "%.2f" });
			field(&Settings::cloudNoiseBlur, { .format = "%.2f" });
			field(&Settings::cloudLightSamples);
			field(&Settings::cloudLightStep, { .format = "%.3f" });
		}
		if (const ui::Section section{ "atmosphere-fog", "Fog" }; section) {
			field(&Settings::fog);
			field(&Settings::fogDensity, { .format = "%.2f" });
			field(&Settings::fogPhase, { .format = "%.2f" });
			field(&Settings::fogAlbedo, { .format = "%.2f" });
			field(&Settings::fogGameAmbient, { .format = "%.2f" });
			field(&Settings::coveredStockFog, { .format = "%.2f" });
			field(&Settings::skyMatchedFog, { .format = "%.2f" });
			field(&Settings::skyMatchedHaze, { .format = "%.2f" });
			field(&Settings::volumetricInteriors);
			field(&Settings::interiorFogDensity, { .format = "%.2f" });
		}
		if (const ui::Section section{ "atmosphere-volumetric", "Volumetric Light" }; section) {
			field(&Settings::volumetric);
			field(&Settings::volumetricRange, { .format = "%.0f m" });
			field(&Settings::volumetricNoise, { .format = "%.2f" });
			field(&Settings::volumetricNoiseSize, { .format = "%.0f m" });
			field(&Settings::nativeGodrays, { .format = "%.2f" });
			if (!SkySync::GetSingleton()->AppliesGodrayScale())
				dmui::ui::TextDisabled("Native godrays: Sky Sync is not loaded, so the game's godrays stay at full strength.");
			field(&Settings::volumetricLocalLights);
			field(&Settings::localLightScattering, { .format = "%.2f" });
			field(&Settings::localLightPhase, { .format = "%.2f" });
			field(&Settings::cloudShadows);
			field(&Settings::cloudShadowStrength, { .format = "%.2f" });
			dmui::ui::TextDisabled("%s", std::format("Cloud provider: {}", _cloudProvider ? _cloudProvider->Name() : std::string_view{ "none" }).c_str());
		}
		if (const ui::Section section{ "atmosphere-volumetric-quality", "Volumetric Light Quality", closed }; section) {
			field(&Settings::volumetricQuality);
			field(&Settings::volumetricHistory, { .format = "%.2f" });
			field(&Settings::volumetricCheckerboard);
			field(&Settings::volumetricAdaptive);
			field(&Settings::volumetricBudget, { .format = "%.2f ms" });
			dmui::ui::TextDisabled("%s", std::format("Froxels {}x{}x{} ({}-pixel tiles), {:.2f} ms", _froxelDims[0], _froxelDims[1], _froxelDims[2], _froxelTile, _froxelMs).c_str());
		}
		// The W0 review's fixes the user adopted (2026-12-02) are part of the model; the one kept for later stays a toggle.
		if (const ui::Section section{ "atmosphere-development", "Development", closed }; section) {
			field(&Settings::fixCloudCellSize);
			field(&Settings::cloudDebugView);
		}
		if (const ui::Section section{ "atmosphere-performance", "Performance" }; section) {
			field(&Settings::skyViewSteps);
			cs::render::profiling::KeepActive();
			float total = 0.0f;
			for (const auto& result : cs::render::profiling::GetProfiler().GetResults()) {
				if (!result.valid || !result.name.starts_with("Atmosphere::"))
					continue;
				total += result.gpuTimeMs;
				dmui::ui::TextDisabled("%s", std::format("{}: {:.3f} ms", result.name.substr(12), result.gpuTimeMs).c_str());
			}
			dmui::ui::TextDisabled("%s", std::format("Total: {:.3f} ms (medium LUTs rebuilt {} times)", total, _mediumTask.runs).c_str());
		}
	}
}
