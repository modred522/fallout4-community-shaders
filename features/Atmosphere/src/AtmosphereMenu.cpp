// Sky & Atmosphere: the settings page.

#include "Atmosphere.h"
#include "AtmosphereInternal.h"

#include "Menu/I18n.h"
#include "Menu/Menu.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "Render/FrameProfiler.h"
#include "SkySync.h"
#include "UI/NativeWidgetsBridge.h"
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
		const bool devMode = cs::Menu::Get().IsDeveloperMode();
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		constexpr ui::Collapsible closed{};
		if (_failed && !ui::native::IsDrawing())
			dmui::ui::TextDisabled("%s", i18n::Tr("Shaders or resources failed; the stock sky is in use.", "着色器或资源加载失败，已回退至原版天空。"));
		if (const ui::Section section{ "atmosphere-clouds", i18n::Tr("Sky & Volumetric Clouds", "天空与体积云") }; section) {
			field(&Settings::skyBrightness, { .label = i18n::Tr("Sky brightness", "天空亮度"), .format = "%.2f" });
			field(&Settings::volumetricClouds, { .label = i18n::Tr("Volumetric clouds", "开启 3D 体积云") });
			field(&Settings::cloudCoverage, { .label = i18n::Tr("Cloud coverage scale", "云层覆盖倍率"), .format = "%.2f" });
			field(&Settings::cloudDistance, { .label = i18n::Tr("Cloud view distance (km)", "云层可视距离 (km)"), .format = "%.0f" });
			field(&Settings::cloudLightning, { .label = i18n::Tr("3D thunderstorm lightning", "开启雷暴云内闪电") });
			field(&Settings::cloudLightningBolts, { .label = i18n::Tr("3D branching lightning bolts", "开启 3D 物理分叉闪电") });
			if (devMode && !ui::native::IsDrawing()) {
				if (_fixedSun.valid) {
					const auto name = cs::engine::GetEditorID(_fixedSun.reference);
					const float noon = std::asin(std::clamp(_fixedSun.noonZ, -1.0f, 1.0f)) * 180.0f / 3.14159265f;
					dmui::ui::TextDisabled("%s", std::format("Sun above the atmosphere {:.3f} ({}, noon sun {:.1f} deg)", _fixedSun.illuminance,
													 name.empty() ? std::string_view{ "clear-sky reference" } : name, noon)
													 .c_str());
				}
				dmui::ui::TextDisabled("%s", _inputs.groundSunFromModel ? std::format("Ground sun: {:.3f} {:.3f} {:.3f} | Moon: {:.5f} {:.5f} {:.5f}", _groundSunLight[0], _groundSunLight[1], _groundSunLight[2], _groundMoonLight[0], _groundMoonLight[1], _groundMoonLight[2]).c_str() :
																		  "Ground sun/moon: needs Sky Sync and volumetric clouds.");
				dmui::ui::TextDisabled("%s", std::format("Weather template {} (from {}), coverage {:.2f}, type {:.2f}, base {:.2f} km", _inputs.cloudTemplate, _inputs.cloudLastTemplate, _inputs.cloudCoverage, _inputs.cloudType, _inputs.cloudBase).c_str());
			}
		}
		const bool isNative = ui::native::IsDrawing();
		auto scopedDis = [isNative](bool a_dis) {
			struct Guard
			{
				std::optional<dmui::DisabledScope> dmuiGuard;
				std::optional<ui::native::DisabledScope> natGuard;
				Guard(bool a_nat, bool a_d)
				{
					if (a_nat)
						natGuard.emplace(a_d);
					else
						dmuiGuard.emplace(a_d);
				}
			};
			return Guard(isNative, a_dis);
		};
		if (const ui::Section section{ "atmosphere-fog", i18n::Tr("Outdoor Fog & Volumetric Light", "室外雾效与体积光") }; section) {
			field(&Settings::fog, { .label = i18n::Tr("Physical height fog", "开启物理高度雾") });
			field(&Settings::fogDensity, { .label = i18n::Tr("Outdoor fog density", "室外雾效浓度"), .format = "%.2f" });
			field(&Settings::volumetric, { .label = i18n::Tr("Volumetric godrays & froxels", "开启体积光 (丁达尔效应)") });
			field(&Settings::volumetricQuality, { .label = i18n::Tr("Volumetric quality (0 Low, 1 High, 2 Ultra)", "体积光画质 (0 低 / 1 高 / 2 极致)") });
			field(&Settings::cloudShadows, { .label = i18n::Tr("Cloud ground shadows", "开启体积云地面投影") });
		}
		if (const ui::Section section{ "atmosphere-interior", i18n::Tr("Interior Weather Sync & Volumetrics", "室内天气同步与体积光照") }; section) {
			field(&Settings::syncExteriorWeatherIndoors, { .label = i18n::Tr("Sync exterior weather indoors", "室内同步室外天气与时间") });
			field(&Settings::volumetricInteriors, { .label = i18n::Tr("Volumetric interior fog", "开启室内体积雾") });
			{
				const auto gInt = scopedDis(!_live.Draft().volumetricInteriors);
				field(&Settings::interiorVolumetricOverhaul, { .label = i18n::Tr("Cinematic interior volumetrics", "开启室内电影级体积光照") });
			}
		}
		if (const ui::Section section{ "atmosphere-celestial", i18n::Tr("Sun, Moon & Stars (Advanced)", "日月与星空参数 (高级)"), closed }; section) {
			field(&Settings::sunDiameter, { .format = "%.2f deg" });
			field(&Settings::sunDiscBrightness, { .format = "%.0f", .flags = dmui::ui::SliderFlags::kLogarithmic });
			field(&Settings::moonBrightness, { .format = "%.2f" });
			if (devMode && !ui::native::IsDrawing() && _fixedSun.valid && _fixedSun.moonTop > 0.0f)
				dmui::ui::TextDisabled("%s", std::format("Full moon from the clear night {:.5f}: {:.1f} EV over the real full moon", _fixedSun.moonTop, _fixedSun.moonEv).c_str());
			field(&Settings::moonDiscBrightness, { .format = "%.1f", .flags = dmui::ui::SliderFlags::kLogarithmic });
			field(&Settings::starBrightness, { .format = "%.2f" });
			field(&Settings::nightAirglow, { .format = "%.4f" });
			field(&Settings::nightCloudSkyglow, { .format = "%.4f" });
			field(&Settings::sunIlluminance, { .format = "%.2f" });
		}
		if (const ui::Section section{ "atmosphere-medium", i18n::Tr("Atmospheric Scattering (Advanced)", "大气散射介质 (高级)"), closed }; section) {
			field(&Settings::haze, { .format = "%.2f" });
			field(&Settings::weatherHaze);
			field(&Settings::ozone, { .format = "%.2f" });
			field(&Settings::groundAlbedo, { .format = "%.2f" });
			field(&Settings::multipleScattering, { .format = "%.2f" });
		}
		if (const ui::Section section{ "atmosphere-cloud-shape", i18n::Tr("Cloud Morphology & Textures (Advanced)", "云层形态与高空云贴图 (高级)"), closed }; section) {
			field(&Settings::cloudErosion, { .format = "%.2f" });
			field(&Settings::cloudWisps, { .format = "%.2f" });
			field(&Settings::cloudFloorVariation, { .format = "%.2f" });
			field(&Settings::cloudMacroVariation, { .format = "%.2f" });
			field(&Settings::cloudEvolution, { .format = "%.2f" });
			field(&Settings::cloudMidTexture);
			field(&Settings::cloudAltostratusTexture);
			field(&Settings::cloudCirrusTexture);
			field(&Settings::cloudCirrostratusTexture);
			field(&Settings::cloudCirrocumulusTexture);
		}
		if (const ui::Section section{ "atmosphere-cloud-lighting", i18n::Tr("Cloud Lighting (Advanced)", "云层光照细节 (高级)"), closed }; section) {
			field(&Settings::cloudAmbient, { .format = "%.2f" });
			field(&Settings::cloudSkyDirection, { .format = "%.2f" });
			field(&Settings::cloudMultipleScattering, { .format = "%.2f" });
			field(&Settings::cloudDeepTint, { .format = "%.2f" });
			field(&Settings::cloudLightErosion, { .format = "%.2f" });
			field(&Settings::cloudHighShading, { .format = "%.2f" });
			field(&Settings::cloudAmbientAO, { .format = "%.2f" });
		}
		if (const ui::Section section{ "atmosphere-storm-dynamics", i18n::Tr("Storm & Wind Dynamics (Advanced)", "雷暴与强风动态 (高级)"), closed }; section) {
			field(&Settings::lightningIntensity, { .format = "%.2f" });
			field(&Settings::windGusts);
			field(&Settings::windGustStrength, { .format = "%.2f" });
		}
		if (const ui::Section section{ "atmosphere-cloud-quality", i18n::Tr("Cloud Quality & Performance (Advanced)", "体积云采样与性能 (高级)"), closed }; section) {
			field(&Settings::cloudSteps);
			field(&Settings::cloudResolution);
			field(&Settings::cloudAccumulation, { .format = "%.2f" });
			field(&Settings::cloudNoiseBlur, { .format = "%.2f" });
			field(&Settings::cloudLightSamples);
			field(&Settings::cloudLightStep, { .format = "%.3f" });
			field(&Settings::skyViewSteps);
		}
		if (const ui::Section section{ "atmosphere-interior-advanced", i18n::Tr("Interior Volumetrics Tuning (Advanced)", "室内体积光与微尘微调 (高级)"), closed }; section) {
			const auto gIntFog = scopedDis(!_live.Draft().volumetricInteriors);
			field(&Settings::interiorFogDensity, { .format = "%.2f" });
			{
				const auto gIntOv = scopedDis(!_live.Draft().volumetricInteriors || !_live.Draft().interiorVolumetricOverhaul);
				field(&Settings::interiorVolumetricRange, { .format = "%.0f m" });
				field(&Settings::interiorDustNoise, { .format = "%.2f" });
				field(&Settings::interiorDustSize, { .format = "%.1f m" });
				field(&Settings::interiorDustPhaseG, { .format = "%.2f" });
				field(&Settings::interiorFogVeilKeep, { .format = "%.2f" });
				field(&Settings::interiorAirBounce, { .format = "%.2f" });
			}
		}
		if (const ui::Section section{ "atmosphere-volumetric-quality", i18n::Tr("Outdoor Volumetric Tuning (Advanced)", "室外体积光精细参数 (高级)"), closed }; section) {
			field(&Settings::volumetricRange, { .format = "%.0f m" });
			field(&Settings::volumetricNoise, { .format = "%.2f" });
			field(&Settings::volumetricNoiseSize, { .format = "%.0f m" });
			field(&Settings::nativeGodrays, { .format = "%.2f" });
			field(&Settings::volumetricLocalLights);
			field(&Settings::localLightScattering, { .format = "%.2f" });
			field(&Settings::cloudShadowStrength, { .format = "%.2f" });
			field(&Settings::volumetricHistory, { .format = "%.2f" });
			field(&Settings::volumetricCheckerboard);
			field(&Settings::volumetricAdaptive);
			field(&Settings::volumetricBudget, { .format = "%.2f ms" });
			if (devMode) {
				const auto msg = std::format("Froxels {}x{}x{} ({}-pixel tiles), {:.2f} ms", _froxelDims[0], _froxelDims[1], _froxelDims[2], _froxelTile, _froxelMs);
				if (ui::native::IsDrawing())
					ui::native::DrawNote(msg);
				else
					dmui::ui::TextDisabled("%s", msg.c_str());
			}
		}
		if (devMode) {
			if (const ui::Section section{ "atmosphere-development", i18n::Tr("Development & Pass Timings", "开发者调试与 Pass 耗时"), closed }; section) {
				field(&Settings::cloudDebugView);
				cs::render::profiling::KeepActive();
				float total = 0.0f;
				for (const auto& result : cs::render::profiling::GetProfiler().GetResults()) {
					if (!result.valid || !result.name.starts_with("Atmosphere::"))
						continue;
					total += result.gpuTimeMs;
					const auto line = std::format("{}: {:.3f} ms", result.name.substr(12), result.gpuTimeMs);
					if (ui::native::IsDrawing())
						ui::native::DrawNote(line);
					else
						dmui::ui::TextDisabled("%s", line.c_str());
				}
				const auto sum = std::format("Total: {:.3f} ms (medium LUTs rebuilt {} times)", total, _mediumTask.runs);
				if (ui::native::IsDrawing())
					ui::native::DrawNote(sum);
				else
					dmui::ui::TextDisabled("%s", sum.c_str());
			}
		}
	}
}
