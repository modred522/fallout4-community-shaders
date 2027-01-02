#include "AtmosphereSettings.h"
#include "Authoring/LightAuthoring.h"
#include "CameraLensModel.h"
#include "DynamicCubemapsSettings.h"
#include "FoliageSettings.h"
#include "FrameGenerationSettings.h"
#include "GlobalIlluminationSettings.h"
#include "HDRDisplaySettings.h"
#include "HairSpecularSettings.h"
#include "HighFpsPhysicsFixSettings.h"
#include "ImageBasedLightingSettings.h"
#include "LODBlendingSettings.h"
#include "LightLimitFixSettings.h"
#include "LightningGeometry.h"
#include "PerformanceOverlaySettings.h"
#include "PhysicalShadowsSettings.h"
#include "PostProcessingSettings.h"
#include "PostProcessingStyles.h"
#include "RayTracingSettings.h"
#include "Render/TemporalRenderSettings.h"
#include "RenderDocSettings.h"
#include "SceneEngineSettings.h"
#include "ScreenSpaceGISettings.h"
#include "ScreenSpaceReflectionsSettings.h"
#include "ScreenSpaceShadowsSettings.h"
#include "ScreenshotSettings.h"
#include "Settings/FeatureConfig.h"
#include "Settings/FeatureKeys.h"
#include "Settings/LiveSettings.h"
#include "Settings/SettingsRegistry.h"
#include "SkySyncSettings.h"
#include "SkylightingSettings.h"
#include "SubsurfaceScatteringSettings.h"
#include "TacticalOpticsSettings.h"
#include "TerrainBlendingSettings.h"
#include "TerrainVariationSettings.h"
#include "TranslucencySettings.h"
#include "VanillaPBRSettings.h"
#include "WaterEffectsSettings.h"
#include "WaterTiles.h"
#include "WetnessEffectsConstants.h"
#include "WetnessEffectsSettings.h"
#include "World/Weather/Analyzer.h"
#include "World/Weather/Block.h"
#include "World/Weather/Catalog.h"
#include "World/Weather/Classify.h"
#include "World/Weather/DayPhase.h"
#include "World/Weather/Description.h"
#include "World/Weather/FogFit.h"
#include "World/Weather/Group.h"
#include "World/Weather/Simulation.h"
#include "World/Weather/Transition.h"

#include "Check.h"
#include <algorithm>
#include <filesystem>
#include <fstream>

#include <iostream>
#include <set>
#include <sstream>

namespace
{

	using namespace cs::settings;
	using namespace cs::feature_config;

	Registry BuildFullRegistry()
	{
		using namespace cs::features;
		auto registry = BuildCoreRegistry();
		const std::array features{
			std::pair{ "ScreenSpaceGI", MakeSchemaView(ssgi_settings::kSchema) },
			std::pair{ "GlobalIllumination", MakeSchemaView(global_illumination::kSchema) },
			std::pair{ "Skin", MakeSchemaView(subsurface_scattering::kSchema) },
			std::pair{ "HairSpecular", MakeSchemaView(hair_specular::kSchema) },
			std::pair{ "Foliage", MakeSchemaView(foliage::kSchema) },
			std::pair{ "Skylighting", MakeSchemaView(skylighting::kSchema) },
			std::pair{ "LightLimitFix", MakeSchemaView(light_limit_fix::kSchema) },
			std::pair{ "VanillaPBR", MakeSchemaView(vanilla_pbr::kSchema) },
			std::pair{ "Translucency", MakeSchemaView(translucency::kSchema) },
			std::pair{ "DynamicCubemaps", MakeSchemaView(dynamic_cubemaps::kSchema) },
			std::pair{ "ImageBasedLighting", MakeSchemaView(image_based_lighting::kSchema) },
			std::pair{ "WaterEffects", MakeSchemaView(water_effects::kSchema) },
			std::pair{ "UnifiedWater", SchemaView{} },
			std::pair{ "WetnessEffects", MakeSchemaView(wetness::kSchema) },
			std::pair{ "ScreenSpaceReflections", MakeSchemaView(ssr_settings::kSchema) },
			std::pair{ "ScreenSpaceShadows", MakeSchemaView(sss_settings::kSchema) },
			std::pair{ "PhysicalShadows", MakeSchemaView(physical_shadows::kSchema) },
			std::pair{ "TerrainShadows", SchemaView{} },
			std::pair{ "SkySync", MakeSchemaView(sky_sync::kSchema) },
			std::pair{ "Atmosphere", MakeSchemaView(atmosphere::kSchema) },
			std::pair{ "LODBlending", MakeSchemaView(lod_blending::kSchema) },
			std::pair{ "TerrainVariation", MakeSchemaView(terrain_variation::kSchema) },
			std::pair{ "TerrainBlending", MakeSchemaView(terrain_blending::kSchema) },
			std::pair{ "MotionVectorFixes", SchemaView{} },
			std::pair{ "ShaderFixes", SchemaView{} },
			std::pair{ "Upscaling", MakeSchemaView(cs::render::temporal::kSchema) },
			std::pair{ "FrameGeneration", MakeSchemaView(frame_generation::kSchema) },
			std::pair{ "HDRDisplay", MakeSchemaView(hdr_display::kSchema) },
			std::pair{ "HighFpsPhysicsFix", MakeSchemaView(high_fps_physics::kSchema) },
			std::pair{ "PostProcessing", MakeSchemaView(post_processing::kSchema) },
			std::pair{ "TacticalOptics", MakeSchemaView(tactical_optics::kSchema) },
			std::pair{ "SceneEngine", MakeSchemaView(scene_engine::kSchema) },
			std::pair{ "RayTracing", MakeSchemaView(ray_tracing::kSchema) },
			std::pair{ "PerformanceOverlay", MakeSchemaView(performance_overlay::kSchema) },
			std::pair{ "RenderDoc", MakeSchemaView(renderdoc_settings::kSchema) },
			std::pair{ "Screenshot", MakeSchemaView(screenshot_settings::kSchema) },
			std::pair{ "RemoteControl", SchemaView{} }
		};
		CHECK(features.size() == kAllFeatureKeys.size());
		// Mirrors Feature::SupportsEnableToggle and DefaultEnabled.
		const auto enabledDefault = [](std::string_view a_key) -> std::optional<bool> {
			for (const auto optOut : { "LightLimitFix", "MotionVectorFixes", "ShaderFixes", "Upscaling", "FrameGeneration", "HDRDisplay", "PerformanceOverlay", "RenderDoc", "Screenshot" }) {
				if (a_key == optOut)
					return std::nullopt;
			}
			if (a_key == "RayTracing")
				return false;
			return true;
		};
		const cs::weather::Block iblWeather{ "ibl", image_based_lighting::kWeatherSchema, image_based_lighting::kWeatherVariables };
		const cs::weather::Block atmosphereWeather{ "atmosphere", atmosphere::kSchema, atmosphere::kWeatherVariables };
		const cs::weather::Block wetnessWeather{ "wetness", wetness::kSchema, wetness::kWeatherVariables };
		const cs::weather::Block postProcessingWeather{ "postprocessing", post_processing::kSchema, post_processing::kWeatherVariables };
		for (const auto& [key, schema] : features) {
			SchemaView weatherEntry;
			if (std::string_view(key) == "ImageBasedLighting")
				weatherEntry = iblWeather.Entry();
			else if (std::string_view(key) == "Atmosphere")
				weatherEntry = atmosphereWeather.Entry();
			else if (std::string_view(key) == "WetnessEffects")
				weatherEntry = wetnessWeather.Entry();
			else if (std::string_view(key) == "PostProcessing")
				weatherEntry = postProcessingWeather.Entry();
			AddFeatureSections(
				registry, key, schema,
				std::move(weatherEntry),
				enabledDefault(key));
		}
		return registry;
	}

	void WriteFile(const std::filesystem::path& a_path, std::string_view a_contents)
	{
		std::ofstream output(a_path, std::ios::binary | std::ios::trunc);
		output << a_contents;
	}

	std::string ReadFile(const std::filesystem::path& a_path)
	{
		std::ifstream input(a_path, std::ios::binary);
		return { std::istreambuf_iterator<char>{ input }, {} };
	}

	void TestRegistry(const Registry& a_registry)
	{
		std::set<std::vector<std::string>> paths;
		for (const auto& section : a_registry) {
			CHECK(paths.insert(section.path).second);
			for (const auto& field : section.fields) {
				auto settingPath = section.path;
				settingPath.push_back(field.key);
				CHECK(paths.insert(std::move(settingPath)).second);
				// A multi-line description would emit an uncommented line into the file.
				const auto& description = field.description.empty() ? section.description : field.description;
				CHECK(!description.empty() && description.find_first_of("\r\n") == std::string::npos);
				CHECK(!field.minimum || *field.minimum <= field.defaultValue);
				CHECK(!field.maximum || *field.maximum >= field.defaultValue);
				const auto parsed = toml::parse("value = " + FormatValue(field.defaultValue));
				CHECK(field.read(*parsed.get("value")) == field.defaultValue);
			}
		}
	}

	void TestDocument(const Registry& a_registry, const std::filesystem::path& a_path)
	{
		const auto fresh = RenderDocument(a_registry, {});
		std::istringstream lines(fresh);
		for (std::string line; std::getline(lines, line);)
			CHECK(line.empty() || line.front() == '#' || line.front() == '[');
		CHECK(RenderDocument(a_registry, toml::parse(fresh)) == fresh);
		const auto ownership = ParseShaderOwnership(toml::parse("[shader_ownership.targets]\nimagespace = true\n"));
		CHECK(ownership.valid && ownership.config.targets[cs::engine::ShaderInjectionTarget::kImageSpace]);
		const auto defaults = ParseShaderOwnership({});
		for (const auto& target : cs::engine::GetShaderInjectionTargets())
			CHECK(defaults.config.targets[target.id]);

		CHECK(InitializeAt(a_path, a_registry).error.empty());
		CHECK(ReadFile(a_path) == fresh);

		WriteFile(a_path,
			"[features.ScreenSpaceShadows]\nload = true\n"
			"[features.ScreenSpaceShadows.settings]\nSurfaceThickness = 0.03\ncustom = 1\n"
			"[features.RetiredFeature]\nload = true\n"
			"[features.RetiredFeature.settings]\nenabled = true\ncustom = 'preserved'\n"
			"[unknown]\nvalue = 'kept'\n");
		CHECK(InitializeAt(a_path, a_registry).error.empty());
		const auto refreshed = ReadFile(a_path);
		CHECK(RenderDocument(a_registry, toml::parse(refreshed)) == refreshed);

		constexpr std::array path{
			std::string_view("features"), std::string_view("ScreenSpaceShadows"), std::string_view("settings")
		};
		CHECK(UpdateOwnedSettings(path, toml::parse("ShadowContrast = 2.0\n")));
		auto root = LoadFile(a_path).table;
		CHECK(root["features"]["ScreenSpaceShadows"]["load"].value<bool>() == true);
		CHECK(root["features"]["ScreenSpaceShadows"]["settings"]["ShadowContrast"].value<double>() == 2.0);
		CHECK(!root["features"]["ScreenSpaceShadows"]["settings"]["custom"]);
		CHECK(!root["unknown"]);
		CHECK(!root["features"]["RetiredFeature"]);
		const auto activeFeature = GetFeature("ScreenSpaceShadows");
		CHECK(activeFeature && ParseActivation(*activeFeature));

		CHECK(UpdateOwnedSettings(path, {}));
		const auto reset = ReadFile(a_path);
		CHECK(reset.find("# SurfaceThickness = 0.02\n") != std::string::npos);
		CHECK(reset.find("# ShadowContrast = 1.0\n") != std::string::npos);
		// The activation fields share a section; writing one must not drop the other.
		const auto writeActivation = [&](std::string_view a_feature, std::string_view a_field, bool a_value) {
			const std::array sectionPath{ std::string_view("features"), a_feature };
			return static_cast<bool>(UpdateOwnedSettings(sectionPath, toml::table{ { a_field, a_value } }, SectionWrite::kMerge));
		};
		CHECK(reset.find("# enabled = true\n") != std::string::npos);
		CHECK(writeActivation("ScreenSpaceShadows", "enabled", false));
		CHECK(writeActivation("ImageBasedLighting", "enabled", false));
		auto activation = LoadFile(a_path).table;
		CHECK(activation["features"]["ScreenSpaceShadows"]["load"].value<bool>() == true);
		CHECK(activation["features"]["ScreenSpaceShadows"]["enabled"].value<bool>() == false);
		CHECK(activation["features"]["ImageBasedLighting"]["enabled"].value<bool>() == false);
		CHECK(writeActivation("ScreenSpaceShadows", "load", false));
		activation = LoadFile(a_path).table;
		CHECK(!activation["features"]["ScreenSpaceShadows"].as_table()->contains("load"));
		CHECK(activation["features"]["ScreenSpaceShadows"]["enabled"].value<bool>() == false);
		CHECK(writeActivation("ScreenSpaceShadows", "enabled", true));
		activation = LoadFile(a_path).table;
		CHECK(!activation["features"]["ScreenSpaceShadows"].as_table()->contains("enabled"));
		CHECK(!activation["features"]["Upscaling"].as_table()->contains("enabled"));

		// Open-map weather tables are the one unowned section that must survive.
		WriteFile(a_path, "[menu]\ndrawer_side = 'right'\n[features.ImageBasedLighting.weather]\nClear = { SkyIBLScale = 2.0 }\nFoggy = { SkyIBLScale = 5.0 }\n");
		CHECK(InitializeAt(a_path, a_registry).error.empty());
		const auto rewritten = LoadFile(a_path).table;
		CHECK(ParseCoreSection(core::kMenu, rewritten, "menu").drawerSide == "right");
		const auto weather = rewritten["features"]["ImageBasedLighting"]["weather"];
		CHECK(weather["Clear"]["SkyIBLScale"].value<double>() == 2.0 && weather["Foggy"]["SkyIBLScale"].value<double>() == 5.0);

		// A value where an owned table belongs must still render a parseable document.
		const auto blocked = RenderDocument(a_registry, toml::parse("[features.ScreenSpaceShadows]\nsettings = false\n"));
		CHECK(RenderDocument(a_registry, toml::parse(blocked)) == blocked);
		CHECK(RenderDocument(a_registry, toml::parse("[features.DynamicCubemaps.settings]\nengine_cube_size = '4096'\n")) == fresh);

		// Wider-range saves load clamped; bad values are rejected untouched.
		namespace sss = cs::features::sss_settings;
		sss::Settings tuned;
		std::string error;
		CHECK(Parse(sss::kSchema, toml::parse("[settings]\nSurfaceThickness = 9\nShadowContrast = -3\n"), tuned, error));
		CHECK(tuned.SurfaceThickness == 0.05f && tuned.ShadowContrast == 0.0f);
		for (const auto document : { "[settings]\nSurfaceThickness = nan\n", "[settings]\nShadowContrast = 'high'\n" }) {
			auto candidate = tuned;
			CHECK(!Parse(sss::kSchema, toml::parse(document), candidate, error));
			CHECK(!error.empty());
			CHECK(candidate.SurfaceThickness == tuned.SurfaceThickness && candidate.ShadowContrast == tuned.ShadowContrast);
		}
	}

	// Editor overrides round-trip through TOML into a fresh registry.
	void TestWeatherProfiles(const Registry& a_registry, const std::filesystem::path& a_path)
	{
		namespace ibl = cs::features::image_based_lighting;
		using Profiles = cs::weather::Block<std::remove_cv_t<decltype(ibl::kWeatherSchema)>>;
		// A bad value, key or entry drops alone instead of failing the feature.
		WriteFile(a_path, "[features.ImageBasedLighting.weather]\n\"0x1~Fallout4.esm\" = { __enabled = true, SkyIBLScale = 2.0, EnvIBLScale = 'high', SkyIBLScal = 2.0 }\n\"0x2~Fallout4.esm\" = 1\n");
		const auto loaded = InitializeAt(a_path, a_registry);
		CHECK(loaded.error.empty() && loaded.warnings.size() == 3);
		std::string error;
		Profiles edited{ "ibl", ibl::kWeatherSchema, ibl::kWeatherVariables };
		CHECK(edited.Configure(LoadFile(a_path).table["features"]["ImageBasedLighting"]["weather"].node(), error));
		CHECK(edited.IsActive("0x1~fallout4.esm"));

		const auto profile = toml::parse("__enabled = true\nEnvIBLScale = 0.5\n");
		CHECK(edited.Set("0x2A~DLCCoast.esm", &profile, error));
		const auto invalid = toml::parse("DALCMode = 1\n");
		CHECK(!edited.Set("0x2a~dlccoast.esm", &invalid, error));
		const auto disabled = toml::parse("__enabled = false\nSkyIBLScale = 3.0\n");
		CHECK(edited.Set("0x1~fallout4.esm", &disabled, error));
		CHECK(!edited.IsActive("0x1~fallout4.esm"));

		constexpr std::array path{
			std::string_view("features"), std::string_view("ImageBasedLighting"), std::string_view("weather")
		};
		CHECK(UpdateOwnedSettings(path, edited.Serialize()));
		Profiles reloaded{ "ibl", ibl::kWeatherSchema, ibl::kWeatherVariables };
		CHECK(reloaded.Configure(LoadFile(a_path).table["features"]["ImageBasedLighting"]["weather"].node(), error));
		CHECK(reloaded.Serialize() == edited.Serialize());

		CHECK(reloaded.Set("0x2a~dlccoast.esm", nullptr, error));
		CHECK(!reloaded.Get("0x2a~dlccoast.esm"));
	}

	// A bad weather entry is skipped instead of failing the feature, weather keys normalize on every lookup, and a
	// transition that interrupts another one starts from the value on screen.
	void TestWeatherProfileRobustness()
	{
		namespace ibl = cs::features::image_based_lighting;
		using Profiles = cs::weather::Block<std::remove_cv_t<decltype(ibl::kWeatherSchema)>>;
		std::string error;
		Profiles profiles{ "ibl", ibl::kWeatherSchema, ibl::kWeatherVariables };
		const auto document = toml::parse(
			"\"0x1~Fallout4.esm\" = { __enabled = true, SkyIBLScale = 2.0, NotAVariable = 1.0 }\n"
			"\"0x2~Fallout4.esm\" = { __enabled = true, SkyIBLScale = 'bright' }\n"
			"\"not-a-weather\" = { __enabled = true }\n"
			"\"0x05~Fallout4.esm\" = { __enabled = true, SkyIBLScale = 6.0 }\n"
			"\"0x5~fallout4.esm\" = { __enabled = true, SkyIBLScale = 5.0 }\n"
			"\"0x3~Fallout4.esm\" = { __enabled = true, SkyIBLScale = 4.0 }\n"
			"\"0x4~Fallout4.esm\" = { __enabled = true, SkyIBLScale = 2.0 }\n"
			"\"0x6~Fallout4.esm\" = { __enabled = true, SkyIBLScale = 8.0 }\n");
		CHECK(profiles.Configure(&document, error));
		CHECK(profiles.Warnings().size() == 4);
		CHECK(profiles.IsActive("0x1~Fallout4.esm") && profiles.IsActive("0x00000001~FALLOUT4.ESM"));
		CHECK(!profiles.IsActive("0x2~fallout4.esm"));
		const auto kept = profiles.Get("0x1~FALLOUT4.esm");
		CHECK(kept.has_value() && !kept->contains("NotAVariable") && kept->contains("SkyIBLScale"));
		const auto duplicate = profiles.Get("0x5~fallout4.esm");
		CHECK(duplicate.has_value() && (*duplicate)["SkyIBLScale"].value<double>() == 6.0);
		// Edits stay strict.
		const auto unknown = toml::parse("__enabled = true\nNotAVariable = 1.0\n");
		CHECK(!profiles.Set("0x7~fallout4.esm", &unknown, error));
		// Not a table at all: ignored with a warning, the feature still loads.
		const auto scalar = toml::parse("weather = 1\n");
		Profiles ignored{ "ibl", ibl::kWeatherSchema, ibl::kWeatherVariables };
		CHECK(ignored.Configure(scalar.get("weather"), error) && ignored.Warnings().size() == 1);

		const ibl::Settings base{};
		CHECK(profiles.Evaluate(base, "", "0x3~fallout4.esm", 1.0f).SkyIBLScale == 4.0f);
		CHECK(profiles.Evaluate(base, "0x3~fallout4.esm", "0x4~fallout4.esm", 0.5f).SkyIBLScale == 3.0f);
		// Interrupted at 3.0 by a change to 0x6: it starts at 3.0, not at 0x4's own 2.0.
		CHECK(profiles.Evaluate(base, "0x4~fallout4.esm", "0x6~fallout4.esm", 0.0f).SkyIBLScale == 3.0f);
		CHECK(profiles.Evaluate(base, "0x4~fallout4.esm", "0x6~fallout4.esm", 1.0f).SkyIBLScale == 8.0f);
		// A load mid-transition starts from the previous weather's own values.
		Profiles loaded{ "ibl", ibl::kWeatherSchema, ibl::kWeatherVariables };
		CHECK(loaded.Configure(&document, error));
		CHECK(loaded.Evaluate(base, "0x3~fallout4.esm", "0x4~fallout4.esm", 0.0f).SkyIBLScale == 4.0f);
	}

	void TestPostProcessing()
	{
		namespace pp = cs::features::post_processing;
		std::string error;
		// Looks and curves are saved by name; configs from the index era read by that era's order.
		const auto read = [&](std::string_view a_text, pp::Settings& a_value) {
			a_value = {};
			return ParseTable(pp::kSchema, toml::parse(a_text), a_value, error);
		};
		pp::Settings value;
		CHECK(read("Look = 3\nTonemapper = 9\n", value) && value.look == 3 && value.tonemapper == 9);
		CHECK(read("Look = 4\n", value) && value.look == pp::kCustomLook);
		CHECK(read("Look = 99\nTonemapper = -2\n", value) && value.look == pp::kCustomLook && value.tonemapper == 0);
		CHECK(read("Look = 'AgX'\nTonemapper = 'Lottes'\n", value) && value.look == 2 && value.tonemapper == 8);
		CHECK(read("Look = 'Custom'\n", value) && value.look == pp::kCustomLook);
		CHECK(!read("Look = 'Not a look'\n", value));
		value = {};
		value.look = 3;
		const auto saved = SerializeFull(pp::kSchema, value);
		CHECK(saved["Look"].value<std::string>() == "ENB-style" && saved["Tonemapper"].value<std::string>() == "ACES");

		// The frame matches the formulas before Resolve; entering Custom transfers curve ownership only and
		// switching Look -> Custom -> Look repeatedly is strictly idempotent (zero cumulative graying/exposure drift).
		const pp::FrameInputs dusk{ .interior = false, .day = 0.3f };
		for (std::uint32_t look = 0; look < pp::kLooks.size(); ++look) {
			pp::Settings settings{};
			settings.look = look;
			settings.nightExposureOffset = 0.75f;
			pp::Normalize(settings);
			const auto frame = pp::Resolve(settings, dusk);
			// Outdoor auto exposure routes nightExposureOffset to the luminance-driven curve (night_overhaul sign-off).
			CHECK(frame.compensationEV == pp::Exposure(settings) && frame.nightExposureCurveEV == settings.nightExposureOffset);
			CHECK(frame.values.contrast == settings.contrast * pp::kLooks[look].contrast);
			CHECK(frame.values.meteringLow == pp::Metering(settings)[0] && frame.values.meteringHigh == pp::Metering(settings)[1]);

			const auto entered = pp::EnterCustom(settings);
			CHECK(entered.look == pp::kCustomLook);
			CHECK(entered.tonemapper == frame.values.tonemapper && entered.bloomIntensity == frame.values.bloomIntensity);
			CHECK(pp::CurveParameters(entered, entered.tonemapper) == pp::CurveParameters(frame.values, frame.values.tonemapper));
			// Independent user sliders must NEVER be silently mutated on Look -> Custom.
			CHECK(entered.exposureCompensation == settings.exposureCompensation);
			CHECK(entered.contrast == settings.contrast && entered.saturation == settings.saturation);
			CHECK(entered.meteringLow == settings.meteringLow && entered.meteringHigh == settings.meteringHigh);

			// Multi-cycle round-trip regression check: Look -> Custom -> Look x 5 must stay bit-identical.
			pp::Settings cycled = settings;
			for (int cycle = 0; cycle < 5; ++cycle) {
				cycled = pp::EnterCustom(cycled);
				pp::Normalize(cycled);
				cycled.look = look;
				pp::Normalize(cycled);
			}
			const auto cycledFrame = pp::Resolve(cycled, dusk);
			CHECK(cycled.exposureCompensation == settings.exposureCompensation);
			CHECK(cycled.contrast == settings.contrast && cycled.saturation == settings.saturation);
			CHECK(cycled.meteringLow == settings.meteringLow && cycled.meteringHigh == settings.meteringHigh);
			CHECK(cycledFrame.compensationEV == frame.compensationEV);
			CHECK(cycledFrame.values.contrast == frame.values.contrast && cycledFrame.values.saturation == frame.values.saturation);
		}
		// Custom's parameters: all zero is the curve's defaults; set ones apply to their curve only.
		pp::Settings custom{};
		custom.look = pp::kCustomLook;
		custom.tonemapper = 9;
		CHECK(pp::CurveParameters(custom, 9) == pp::kTonemappers[9].defaults);
		custom.curveParameters = { 1.0f, 6.0f, 0.0f, 0.0f };
		CHECK(pp::CurveParameters(custom, 9)[1] == 6.0f && pp::CurveParameters(custom, 2) == pp::kTonemappers[2].defaults);
		// Interiors count as day: no night offset, the interior one instead.
		const auto interior = pp::Resolve(pp::Settings{}, { .interior = true, .day = 0.0f });
		CHECK(interior.compensationEV == pp::Exposure(pp::Settings{}) + pp::Settings{}.interiorExposureOffset && interior.nightExposureCurveEV == 0.0f && interior.nightTint == 0.0f);

		// PostProcessing defaults: calibrated ACES (+0.15 EV base vs 48-nit cinema ODT), Purkinje 0.35 with W3 thresholds,
		// Exposure Fusion (0.50 / 0.15 / 0.75, middleGreyBias +0.90 EV), Night -1.80 EV, Interior -0.35 EV, GameLUT 0.0,
		// WeatherGradingNight 0.0, and physical outdoor exposure floor anchoring outdoor darkestEV to 6-axis diffuse irradiance.
		{
			const pp::Settings defaults{};
			CHECK(defaults.look == 0 && defaults.exposureCompensation == 0.0f && defaults.purkinjeStrength == 0.35f && defaults.purkinjeStart == -7.5f && defaults.purkinjeFull == -11.0f);
			CHECK(defaults.gameLut == 0.0f && defaults.weatherGradingNight == 0.0f);
			CHECK(defaults.nightExposureOffset == -1.80f && defaults.interiorExposureOffset == -0.15f);
			CHECK(defaults.localExposureFusion && defaults.localStrength == 0.50f && defaults.localHighlightContrast == 0.15f && defaults.localShadowContrast == 0.75f && defaults.localMiddleGreyBias == 0.90f);
			{
				pp::Settings weather = defaults;
				weather.temperature = 63.0f;
				weather.saturation = 0.90f;
				const auto atDay = pp::ApplyWeatherGradingNight(defaults, weather, 1.0f, false);
				const auto atNight = pp::ApplyWeatherGradingNight(defaults, weather, 0.0f, false);
				const auto indoors = pp::ApplyWeatherGradingNight(defaults, weather, 0.0f, true);
				CHECK(atDay.temperature == 63.0f && atDay.saturation == 0.90f);
				CHECK(atNight.temperature == defaults.temperature && atNight.saturation == defaults.saturation);
				CHECK(indoors.temperature == 63.0f && indoors.saturation == 0.90f);
			}
			const auto clearNoon = pp::Resolve(defaults, { .interior = false, .day = 1.0f, .sceneIrradiance = 0.323f });
			const auto rainNoon = pp::Resolve(defaults, { .interior = false, .day = 1.0f, .sceneIrradiance = 0.296f });
			const auto darkStorm = pp::Resolve(defaults, { .interior = false, .day = 1.0f, .sceneIrradiance = 0.12f });
			const auto nightClear = pp::Resolve(defaults, { .interior = false, .day = 0.0f, .sceneIrradiance = 0.0015f });
			const auto inside = pp::Resolve(defaults, { .interior = true, .day = 1.0f, .sceneIrradiance = 0.323f });
			CHECK(clearNoon.darkestEV > -4.6f && clearNoon.darkestEV < -4.3f);
			CHECK(rainNoon.darkestEV > -4.7f && rainNoon.darkestEV < -4.4f);
			CHECK(darkStorm.darkestEV > -6.0f && darkStorm.darkestEV < -5.7f);
			CHECK(nightClear.darkestEV == defaults.adaptationMinNight);
			CHECK(inside.darkestEV == defaults.adaptationMinInterior);
		}
	}

	void TestInvalidDocument(const Registry& a_registry, const std::filesystem::path& a_path)
	{
		const std::string invalid = "[features.ScreenSpaceShadows\nload = true\n";
		WriteFile(a_path, invalid);
		const auto loaded = InitializeAt(a_path, a_registry);
		CHECK(loaded.status == FileLoadStatus::kParseError);
		CHECK(!ParseActivation(*loaded.root["features"]["ScreenSpaceShadows"].as_table()));
		constexpr std::array path{ std::string_view("logging") };
		CHECK(!UpdateOwnedSettings(path, toml::parse("level = 'debug'")));
		CHECK(ReadFile(a_path) == invalid);
	}

	// Writes merge onto the file and refuse a broken one.
	void TestExternalEdits(const Registry& a_registry, const std::filesystem::path& a_path)
	{
		CHECK(InitializeAt(a_path, a_registry).error.empty());
		WriteFile(a_path, "[features.ScreenSpaceShadows]\nload = true\n[logging]\nlevel = 'debug'\n");
		constexpr std::array path{ std::string_view("preset") };
		CHECK(UpdateOwnedSettings(path, toml::parse("active = 'user'\n")));
		const auto merged = LoadFile(a_path).table;
		CHECK(merged["features"]["ScreenSpaceShadows"]["load"].value<bool>() == true);
		CHECK(merged["logging"]["level"].value<std::string>() == "debug");
		CHECK(merged["preset"]["active"].value<std::string>() == "user");

		const std::string broken = "[preset\nactive = 'x'\n";
		WriteFile(a_path, broken);
		CHECK(!UpdateOwnedSettings(path, toml::parse("active = 'other'\n")));
		CHECK(ReadFile(a_path) == broken);
	}

	// Commits go through the binding onto a real store file.
	void TestSettingsTransactions(const Registry& a_registry, const std::filesystem::path& a_path)
	{
		namespace llf = cs::features::light_limit_fix;
		using Binding = LiveSettings<llf::kSchema>;
		const auto open = [&](Binding& a_binding, std::string_view a_file) {
			WriteFile(a_path, a_file);
			CHECK(InitializeAt(a_path, a_registry).error.empty());
			a_binding.section = { "features", "LightLimitFix", "settings" };
			std::string error;
			CHECK(a_binding.Configure(GetRoot()["features"]["LightLimitFix"].ref<toml::table>(), error));
		};
		const auto commit = [](Binding& a_binding, std::string_view a_values, Scope a_scope, Persist a_persist) {
			std::string error;
			auto prepared = a_binding.Prepare(toml::parse(a_values), a_scope, a_persist, error);
			CHECK(prepared.has_value());
			std::array transaction{ std::move(*prepared) };
			return ApplyPreparedLiveSettings(transaction);
		};

		{
			Binding binding;
			open(binding, "");
			// Another section and an unrelated key edited by hand since the load.
			WriteFile(a_path, "[features.LightLimitFix.settings]\nlocal_shadow_slots = 32\n[features.Upscaling.settings]\nquality_mode = 3\n");
			CHECK(commit(binding, "enable_local_shadows = false\nlocal_shadow_filter_scale = 1.5\n", Scope::kImmediate, Persist::kNow));
			CHECK(!binding.Get().enableLocalShadows && binding.Get().localShadowFilterScale == 1.5f);
			const auto table = LoadFile(a_path).table;
			const auto stored = table["features"];
			CHECK(stored["LightLimitFix"]["settings"]["enable_local_shadows"].value<bool>() == false);
			CHECK(stored["LightLimitFix"]["settings"]["local_shadow_filter_scale"].value<double>() == 1.5);
			CHECK(stored["LightLimitFix"]["settings"]["local_shadow_slots"].value<std::int64_t>() == 32);
			CHECK(stored["Upscaling"]["settings"]["quality_mode"].value<std::int64_t>() == 3);
		}
		{
			Binding binding;
			open(binding, "");
			CHECK(commit(binding, "derive_unauthored_lights = false\n", Scope::kAll, Persist::kNow));
			CHECK(binding.Get().deriveUnauthoredLights);
			CHECK(binding.RestartPending().size() == 1);
			CHECK(LoadFile(a_path).table["features"]["LightLimitFix"]["settings"]["derive_unauthored_lights"].value<bool>() == false);
		}
		{
			Binding binding;
			open(binding, "");
			WriteFile(a_path, "[features.LightLimitFix.settings]\nderive_unauthored_lights = false\n");
			const auto before = ReadFile(a_path);
			const auto stored = toml::parse(before);
			binding.ReloadNext(stored["features"]["LightLimitFix"].as_table());
			CHECK(ReadFile(a_path) == before);
			CHECK(binding.RestartPending().size() == 1);
		}
		{
			Binding binding({ .finalize = [](const llf::Settings& a_previous) {
				if (a_previous.enableLocalShadows)
					throw std::runtime_error("Effect finalization failed");
			} });
			open(binding, "");
			const auto before = ReadFile(a_path);
			try {
				(void)commit(binding, "enable_local_shadows = false\nderive_unauthored_lights = false\n", Scope::kAll, Persist::kNow);
				CHECK(false);
			} catch (const std::runtime_error&) {
				CHECK(binding.Get().enableLocalShadows);
				CHECK(binding.RestartPending().empty());
				CHECK(ReadFile(a_path) == before);
			}
		}
		{
			// Regression: closing the settings drawer calls QueueEdits(true) after an external commit
			// (Overview quick slider / preset / filmstrip) advanced _version without updating _draftVersion.
			// QueueEdits(true) must resync the stale draft instead of reverting live settings & disk.
			Binding binding;
			open(binding, "");
			(void)binding.Draft();
			CHECK(commit(binding, "local_shadow_filter_scale = 1.75\n", Scope::kImmediate, Persist::kNow));
			CHECK(binding.Get().localShadowFilterScale == 1.75f);
			CHECK(!binding.QueueEdits(true));
			CHECK(binding.Get().localShadowFilterScale == 1.75f);
			CHECK(binding.Draft().localShadowFilterScale == 1.75f);
			CHECK(LoadFile(a_path).table["features"]["LightLimitFix"]["settings"]["local_shadow_filter_scale"].value<double>() == 1.75);
		}
	}

	void TestLightAuthoring(const std::filesystem::path& a_directory)
	{
		using namespace cs::features::light_limit_fix;
		std::vector<LightDefinition> definitions;
		std::string error;
		CHECK(ParseLightDefinitions(toml::parse(R"(
[[lights]]
plugin = "Test.esm"
form_id = 0x800
inverse_square = true
linear = true
cutoff = 0.1
size = 2.0
[[references]]
plugin = "Test.esm"
form_id = 0x801
inverse_square = false
)"),
			definitions, error));
		CHECK(definitions.size() == 2);
		if (definitions.size() != 2)
			return;

		for (const char* invalid : {
				 R"([[lights]]
plugin = "Test.esm"
form_id = 0x1000800
)",
				 R"([[lights]]
plugin = "Test.esm"
form_id = 0x800
inverse_square = "true"
)",
				 R"([[lights]]
plugin = "Test.esm"
form_id = 0x800
size = nan
)" }) {
			CHECK(!ParseLightDefinitions(toml::parse(invalid), definitions, error));
			CHECK(definitions.size() == 2);
		}

		// A bad document is rejected alone; the rest still load.
		std::filesystem::create_directories(a_directory);
		WriteFile(a_directory / "a.toml", "[[lights]]\nplugin = \"Test.esm\"\nform_id = 0x800\n");
		WriteFile(a_directory / "b.toml", "[[lights]]\nplugin = \"Test.esm\"\nform_id = 0x801\nradius = 300\n");
		WriteFile(a_directory / "c.toml", "[[lights]\n");
		WriteFile(a_directory / "d.toml", "[[references]]\nplugin = \"Test.esm\"\nform_id = 0x802\n");
		LightDocuments documents;
		CHECK(LoadLightDefinitions(a_directory, documents, error));
		CHECK(documents.definitions.size() == 2);
		CHECK(documents.rejected.size() == 2);
	}

	// Non-zero terrain LOD origins (e.g. DLC03FarHarbor at (-73, -59), SanctuaryHillsWorld at (-96, -96) with
	// bounds starting at (-28, -13)) must align chunk buckets to the engine's BGSTerrainManager grid without
	// crossing chunk boundaries or dropping edge cells.
	void TestUnifiedWaterTiles()
	{
		namespace uw = cs::features::unified_water;

		// Far Harbor origin (-73, -59): LOD32 chunk origins are -73, -41, -9, 23, 55.
		CHECK(uw::GetLODCoord(32, -73, -73) == 0);
		CHECK(uw::GetLODCoord(32, -42, -73) == 0);
		CHECK(uw::GetLODCoord(32, -41, -73) == 1);
		CHECK(uw::GetLODCoord(32, -9, -73) == 2);
		CHECK(uw::GetLODCoord(32, 69, -73) == 4);
		CHECK(uw::GetLODCoord(4, -74, -73) == -1);
		CHECK(uw::GetLODCoord(4, -77, -73) == -1);
		CHECK(uw::GetLODCoord(4, -78, -73) == -2);

		// Old "WTCH" headers must fail validation; new "WTC2" headers with valid origins pass.
		uw::CacheHeader header{};
		header.bounds = { -73, -59, 69, 78 };
		header.width = 143;
		header.height = 138;
		header.originX = -73;
		header.originY = -59;
		header.dataCount = 0;
		CHECK(uw::IsValidCacheHeader(header, sizeof(header)));
		auto legacyHeader = header;
		legacyHeader.label = 0x48435457;
		CHECK(!uw::IsValidCacheHeader(legacyHeader, sizeof(legacyHeader)));

		// Far Harbor-like offset grid: verify every generated instruction stays inside its origin-aligned chunk
		// and covers every water cell exactly once per LOD level.
		{
			const uw::Bounds bounds{ -73, -59, -30, -20 };
			const int width = bounds.maxX - bounds.minX + 1;
			const int height = bounds.maxY - bounds.minY + 1;
			std::vector<uw::CellData> cells(static_cast<std::size_t>(width) * height, uw::CellData{ 450.0f, 0x18u, 0 });
			for (const int level : { 4, 8, 16, 32 }) {
				std::vector<uw::Instruction> instructions;
				uw::GenerateInstructions(level, bounds, cells, instructions, -73, -59);
				std::size_t covered = 0;
				for (const auto& inst : instructions) {
					const int chunkX = -73 + uw::GetLODCoord(level, inst.x, -73) * level;
					const int chunkY = -59 + uw::GetLODCoord(level, inst.y, -59) * level;
					CHECK(inst.x >= chunkX && inst.x + static_cast<int>(inst.size) <= chunkX + level);
					CHECK(inst.y >= chunkY && inst.y + static_cast<int>(inst.size) <= chunkY + level);
					CHECK(inst.x >= bounds.minX && inst.x + static_cast<int>(inst.size) - 1 <= bounds.maxX);
					CHECK(inst.y >= bounds.minY && inst.y + static_cast<int>(inst.size) - 1 <= bounds.maxY);
					covered += static_cast<std::size_t>(inst.size) * inst.size;
				}
				CHECK(covered == cells.size());
			}
		}

		// SanctuaryHillsWorld-like grid where bounds.minX (-28) does not align with origin (-96) so baseX < 0.
		{
			const uw::Bounds bounds{ -28, -13, 7, 34 };
			const int width = bounds.maxX - bounds.minX + 1;
			const int height = bounds.maxY - bounds.minY + 1;
			std::vector<uw::CellData> cells(static_cast<std::size_t>(width) * height, uw::CellData{ 450.0f, 0x19892Au, 0 });
			for (const int level : { 4, 8, 16, 32 }) {
				std::vector<uw::Instruction> instructions;
				uw::GenerateInstructions(level, bounds, cells, instructions, -96, -96);
				std::size_t covered = 0;
				for (const auto& inst : instructions) {
					const int chunkX = -96 + uw::GetLODCoord(level, inst.x, -96) * level;
					const int chunkY = -96 + uw::GetLODCoord(level, inst.y, -96) * level;
					CHECK(inst.x >= chunkX && inst.x + static_cast<int>(inst.size) <= chunkX + level);
					CHECK(inst.y >= chunkY && inst.y + static_cast<int>(inst.size) <= chunkY + level);
					CHECK(inst.x >= bounds.minX && inst.x + static_cast<int>(inst.size) - 1 <= bounds.maxX);
					CHECK(inst.y >= bounds.minY && inst.y + static_cast<int>(inst.size) - 1 <= bounds.maxY);
					covered += static_cast<std::size_t>(inst.size) * inst.size;
				}
				CHECK(covered == cells.size());
			}
		}
	}

	void TestWeatherSimulation()
	{
		using namespace cs::weather;

		// 1. Frame-rate invariant multi-stroke lightning pulse energy integration (30 Hz vs 60 Hz vs 144 Hz) and
		//    optically broadened peak visibility (peak frame must reach >= 0.70 so real dynamic strikes match calibration).
		{
			const lightning::PulseParameters params{};
			const double total = lightning::Duration(params);
			auto integrateAt = [&](double a_dt, float& a_peak) {
				double energy = 0.0;
				a_peak = 0.0f;
				for (double t = 0.0; t < total + 0.1; t += a_dt) {
					const float v = lightning::Average(t, t + a_dt, params);
					a_peak = (std::max)(a_peak, v);
					energy += static_cast<double>(v) * a_dt;
				}
				return energy;
			};
			float peak30 = 0.0f, peak60 = 0.0f, peak144 = 0.0f;
			const double e30 = integrateAt(1.0 / 30.0, peak30);
			const double e60 = integrateAt(1.0 / 60.0, peak60);
			const double e144 = integrateAt(1.0 / 144.0, peak144);
			CHECK(total > 0.35 && total < 0.60);
			CHECK(e60 > 0.08);
			CHECK(peak30 >= 0.70f && peak60 >= 0.74f && peak144 >= 0.88f);
			CHECK(std::abs(e30 - e60) < 1e-4);
			CHECK(std::abs(e144 - e60) < 1e-4);
			CHECK(lightning::Average(total + 0.01, total + 0.05, params) == 0.0f);

			// Pre-flash lead stroke variant keeps stroke #1 brighter than stroke #0 and preserves total energy.
			lightning::PulseParameters pre = params;
			pre.leadScale = 0.50;
			float prePeak30 = 0.0f, prePeak60 = 0.0f;
			const double pe30 = integrateAt(1.0 / 30.0, prePeak30);
			const double pe60 = integrateAt(1.0 / 60.0, prePeak60);
			CHECK(std::abs(pe30 - pe60) < 1e-4);
			CHECK(lightning::Average(pre.interval, pre.interval + 1.0 / 60.0, pre) > lightning::Average(0.0, 1.0 / 60.0, pre));
		}

		// 2. Engine strike sync, altitude placement inside cloud shell, clean termination & interior clearing.
		{
			Simulation sim;
			SimulationInput in{};
			in.realDeltaSec = 1.0f / 60.0f;
			in.cloudBaseKm = 1.2f;
			in.cloudThicknessKm = 3.0f;
			in.cameraZKm = 0.1f;
			in.cameraForwardXY[0] = 0.0f;
			in.cameraForwardXY[1] = 1.0f;
			in.hasCameraForward = true;
			CHECK(!sim.Step(in).lightningActive);

			in.engineFlash = 0.9f;
			in.engineFlashTime = 123456ull;
			const auto onset = sim.Step(in);
			CHECK(onset.lightningActive);
			CHECK(onset.lightningStrikeId == 1u);
			CHECK(onset.lightningPulse > 0.0f);
			CHECK(onset.lightningRadiusKm >= 0.65f && onset.lightningRadiusKm <= 1.05f);
			// Bolt absolute altitude must sit inside [cloudBase, cloudBase + cloudThickness].
			const float absAlt = onset.lightningRelKm[2] + in.cameraZKm;
			CHECK(absAlt >= in.cloudBaseKm && absAlt <= in.cloudBaseKm + in.cloudThicknessKm);
			// Physical ~25,000 K plasma spectrum (never authored record color).
			CHECK(onset.lightningColor[2] > onset.lightningColor[0]);

			in.engineFlash = 0.0f;
			for (int i = 0; i < 90; ++i)
				sim.Step(in);
			CHECK(!sim.Current().lightningActive);
			CHECK(sim.Current().lightningPulse == 0.0f);

			// Interior immediately clears active lightning.
			in.engineFlash = 1.0f;
			in.engineFlashTime = 999999ull;
			CHECK(sim.Step(in).lightningActive);
			in.interior = true;
			CHECK(!sim.Step(in).lightningActive);
			CHECK(sim.Current().lightningPulse == 0.0f);
		}

		// 3. Deterministic TriggerLightning holds steady pulse and locks world azimuth even if camera turns.
		{
			Simulation sim;
			SimulationInput in{};
			in.realDeltaSec = 1.0f / 60.0f;
			in.cloudBaseKm = 1.0f;
			in.cloudThicknessKm = 4.0f;
			in.cameraForwardXY[0] = 0.0f;
			in.cameraForwardXY[1] = 1.0f;
			in.hasCameraForward = true;
			sim.TriggerLightning(0.0f, 4.0f, 0.5f, 1.0f, 0.9f, true);
			const auto held1 = sim.Step(in);
			CHECK(held1.lightningActive && held1.lightningOverride);
			CHECK(std::abs(held1.lightningPulse - 1.0f) < 1e-5f);
			CHECK(std::abs(held1.lightningRelKm[0]) < 1e-4f);
			CHECK(std::abs(held1.lightningRelKm[1] - 4.0f) < 1e-4f);
			CHECK(std::abs(held1.lightningRelKm[2] - 3.0f) < 1e-4f);
			CHECK(std::abs(held1.lightningRadiusKm - 0.9f) < 1e-4f);

			// Rotate camera east: bolt stays locked at north (0, 4, 3).
			in.cameraForwardXY[0] = 1.0f;
			in.cameraForwardXY[1] = 0.0f;
			const auto held2 = sim.Step(in);
			CHECK(std::abs(held2.lightningRelKm[1] - 4.0f) < 1e-4f);

			sim.ClearLightningOverride();
			CHECK(!sim.Step(in).lightningActive);
		}

		// 4. Mean-preserving boundary-layer wind gusts (never reverses; stronger gusts in storms).
		{
			Simulation calmSim, stormSim;
			SimulationInput calmIn{};
			calmIn.realDeltaSec = 0.1f;
			calmIn.meanWindSpeed = 10.0f;
			calmIn.meanWindDirection = 45.0f;
			calmIn.windTurbulence = 0.05f;
			calmIn.windDirRangeDeg = 10.0f;

			SimulationInput stormIn = calmIn;
			stormIn.windTurbulence = 0.9f;
			stormIn.rainIntensity = 1.0f;
			stormIn.windDirRangeDeg = 40.0f;

			double calmSum = 0.0, stormSum = 0.0;
			float calmMax = 0.0f, stormMax = 0.0f;
			constexpr int kSamples = 4000;  // 400 seconds (~13+ longest periods)
			for (int i = 0; i < kSamples; ++i) {
				const auto c = calmSim.Step(calmIn);
				const auto s = stormSim.Step(stormIn);
				CHECK(c.effectiveWindSpeed >= 0.0f && s.effectiveWindSpeed >= 0.0f);
				CHECK(c.effectiveWindDirection >= 0.0f && c.effectiveWindDirection < 360.0f);
				CHECK(s.effectiveWindDirection >= 0.0f && s.effectiveWindDirection < 360.0f);
				calmSum += c.effectiveWindSpeed;
				stormSum += s.effectiveWindSpeed;
				calmMax = (std::max)(calmMax, c.effectiveWindSpeed);
				stormMax = (std::max)(stormMax, s.effectiveWindSpeed);
			}
			CHECK(std::abs(calmSum / kSamples - 10.0) < 0.25);
			CHECK(std::abs(stormSum / kSamples - 10.0) < 0.50);
			CHECK(stormMax > calmMax + 2.0f);
		}

		// 5. Rain wetness & puddle accumulation ODE (puddle lag, sun+wind drying, game-hour jump; zero snow).
		{
			Simulation sim;
			SimulationInput in{};
			in.realDeltaSec = 0.5f;
			in.gameHour = 12.0f;
			in.hasGameHour = true;
			in.rainIntensity = 1.0f;
			in.cloudCoverage = 0.95f;
			in.sunElevationSin = 0.8f;
			in.meanWindSpeed = 12.0f;

			// After 10 s of rain: surface starts wetting, puddles still lag far behind.
			for (int i = 0; i < 20; ++i)
				sim.Step(in);
			const auto early = sim.Current();
			CHECK(early.wetness > 0.15f && early.wetness < 0.5f);
			CHECK(early.puddleWetness < early.wetness * 0.2f);
			CHECK(early.rainRippleRate > 0.95f);

			// After 240 s of heavy rain: both surface and puddles are well soaked.
			for (int i = 0; i < 480; ++i)
				sim.Step(in);
			const auto soaked = sim.Current();
			CHECK(soaked.wetness > 0.95f);
			CHECK(soaked.puddleWetness > 0.80f);

			// Stop rain under sunny wind vs shady calm: sun+wind dries faster, puddles dry slower than film, ripples stop quickly.
			Simulation sunSim = sim, shadeSim = sim;
			SimulationInput sunIn = in;
			sunIn.rainIntensity = 0.0f;
			sunIn.cloudCoverage = 0.05f;
			sunIn.sunElevationSin = 0.9f;
			sunIn.meanWindSpeed = 12.0f;

			SimulationInput shadeIn = sunIn;
			shadeIn.sunElevationSin = -0.3f;
			shadeIn.meanWindSpeed = 0.0f;

			for (int i = 0; i < 120; ++i) {  // 60 seconds
				sunSim.Step(sunIn);
				shadeSim.Step(shadeIn);
			}
			CHECK(sunSim.Current().rainRippleRate < 0.01f);
			CHECK(sunSim.Current().wetness < shadeSim.Current().wetness - 0.15f);
			CHECK(sunSim.Current().puddleWetness > sunSim.Current().wetness);

			// Waiting 6 game hours in dry weather analytically dries both film and puddles near zero.
			sunIn.gameHour = 18.0f;
			const auto afterWait = sunSim.Step(sunIn);
			CHECK(afterWait.wetness < 0.02f);
			CHECK(afterWait.puddleWetness < 0.10f);

			// Penman finite-time evaporation: even in calm sunless zero-wind night, puddles dry completely within ~16 min
			// (no 34+ min asymptotic zombie tail), and fine 40 fps steps match coarse 0.5 s steps (semigroup exactness).
			Simulation fineSim = sim, coarseSim = sim;
			SimulationInput fineIn = shadeIn, coarseIn = shadeIn;
			fineIn.realDeltaSec = 0.025f;
			coarseIn.realDeltaSec = 0.5f;
			for (int s = 0; s < 240; ++s) {
				for (int k = 0; k < 20; ++k)
					fineSim.Step(fineIn);
				coarseSim.Step(coarseIn);
			}
			CHECK(std::abs(fineSim.Current().wetness - coarseSim.Current().wetness) < 1e-4f);
			CHECK(std::abs(fineSim.Current().puddleWetness - coarseSim.Current().puddleWetness) < 1e-4f);
			for (int s = 0; s < 2000; ++s)
				coarseSim.Step(coarseIn);
			CHECK(coarseSim.Current().wetness == 0.0f && coarseSim.Current().puddleWetness == 0.0f);
		}
	}

	void TestLightningGeometry()
	{
		using namespace cs::features::atmosphere;
		using namespace cs::weather::lightning;

		// 1. Multi-phase stepped-leader / spider-crawler progression, dart zip and faster bare-bolt / branch cooling.
		const double cgDur = LeaderDuration(BoltKind::kCloudToGround, 1337u);
		const double icDur = LeaderDuration(BoltKind::kCloudCrawler, 2026u);
		CHECK(LeaderDuration(BoltKind::kSheet, 1u) == 0.0);
		CHECK(cgDur >= 0.060 && cgDur <= 0.085);
		CHECK(icDur >= 0.150 && icDur <= 0.205);
		CHECK(LeaderProgress(0.0, cgDur) == 0.0f);
		CHECK(LeaderProgress(cgDur * 0.5, cgDur) > 0.35f && LeaderProgress(cgDur * 0.5, cgDur) < 0.65f);
		CHECK(LeaderProgress(cgDur + 0.01, cgDur) == 1.0f);
		// Monotonic stepped-leader progression (never moves backward).
		float prevP = 0.0f;
		for (int i = 1; i <= 50; ++i) {
			const float curP = LeaderProgress(cgDur * (static_cast<double>(i) / 50.0), cgDur);
			CHECK(curP >= prevP - 1e-6f);
			prevP = curP;
		}

		const PulseParameters p{ .count = 3, .duration = 0.165, .interval = 0.135, .decay = 0.72, .leadScale = 1.0 };
		CHECK(DartProgress(0.010, p) == 1.0f);
		CHECK(DartProgress(0.145, p) > 0.35f && DartProgress(0.145, p) < 0.60f);
		CHECK(DartProgress(0.170, p) == 1.0f);

		const float stroke0Trunk = BoltAverage(0.010, 0.030, p);
		const float stroke0Branch = BranchAverage(0.010, 0.030, p);
		const float stroke1Trunk = BoltAverage(0.140, 0.165, p);
		const float stroke1Branch = BranchAverage(0.140, 0.165, p);
		CHECK(stroke0Trunk > 0.55f);
		CHECK(stroke0Branch > 0.45f);
		CHECK(stroke1Trunk > 0.35f);
		CHECK(stroke1Branch < stroke1Trunk * 0.25f);

		// End-to-end CG simulation phase check: Phase 1 stepped leader (returnWave == 0, 0 < leaderProgress < 1)
		// transitions into Phase 2 return stroke (returnWave -> 1, peak cloud + bolt flash) and cleans up cleanly.
		{
			cs::weather::Simulation sim;
			cs::weather::SimulationInput in{};
			in.realDeltaSec = 1.0f / 60.0f;
			in.cloudBaseKm = 1.4f;
			in.cloudThicknessKm = 2.5f;
			sim.TriggerLightning(0.0f, 4.0f, 0.25f, 0.0f, 0.0f, true, BoltKind::kCloudToGround, 1337u);
			const auto f1 = sim.Step(in);
			CHECK(f1.lightningActive && f1.lightningBoltPulse > 0.35f && f1.lightningReturnWave == 0.0f);
			CHECK(f1.lightningLeaderProgress > 0.10f && f1.lightningLeaderProgress < 0.45f);
			bool sawMidLeader = false, sawReturnPeak = false;
			for (int k = 0; k < 50; ++k) {
				const auto st = sim.Step(in);
				if (st.lightningLeaderProgress > 0.35f && st.lightningLeaderProgress < 0.95f && st.lightningReturnWave == 0.0f)
					sawMidLeader = true;
				if (st.lightningReturnWave > 0.8f && st.lightningPulse > 0.70f)
					sawReturnPeak = true;
			}
			CHECK(sawMidLeader && sawReturnPeak);
		}

		// 2. Sheet strikes emit zero bolt geometry.
		std::vector<LightningBoltSegment> segs;
		LightningBoltSpec spec{};
		spec.kind = BoltKind::kSheet;
		spec.seed = 42u;
		GenerateLightningBolt(spec, segs);
		CHECK(segs.empty());

		// 3. CG forked bolt: finite coords, unit tangents, watertight shared miter tangents along trunk,
		//    Kirchhoff downward taper (cloud exit thicker than ground contact), multiple generations, and determinism.
		spec.kind = BoltKind::kCloudToGround;
		spec.seed = 1337u;
		spec.anchorRelKm[0] = 1.2f;
		spec.anchorRelKm[1] = 3.8f;
		spec.anchorRelKm[2] = 1.85f;
		spec.cloudBaseRelKm = 1.35f;
		spec.groundZRelKm = -0.15f;
		GenerateLightningBolt(spec, segs);
		CHECK(segs.size() > 160u && segs.size() <= kMaxLightningBoltSegments);

		std::vector<LightningBoltSegment> segs2;
		GenerateLightningBolt(spec, segs2);
		CHECK(segs.size() == segs2.size());
		CHECK(segs[0].p0[2] == segs2[0].p0[2] && segs[64].p1[0] == segs2[64].p1[0]);
		// Continuous Kirchhoff hierarchy: main trunk tapers organically from cloud exit down toward ground and stays
		// clearly wider than tapering gen-1 primary branches (avg > 2.2x) without an abrupt cliff at branch roots.
		float avgTrunkW = 0.0f, avgBranchW = 0.0f;
		std::size_t nTrunkW = 0, nBranchW = 0;
		for (const auto& s : segs) {
			if (s.meta[0] < 0.5f && s.meta[3] > 0.5f && nTrunkW < 128u) {
				avgTrunkW += s.width0;
				++nTrunkW;
			} else if (s.meta[0] >= 0.5f && s.meta[0] < 1.5f) {
				avgBranchW += s.width0;
				++nBranchW;
			}
		}
		CHECK(nTrunkW == 128u && nBranchW > 0u);
		CHECK((avgTrunkW / static_cast<float>(nTrunkW)) > 2.2f * (avgBranchW / static_cast<float>(nBranchW)));
		CHECK(segs[0].width0 > segs[127].width1 * 1.15f);

		std::size_t gen0 = 0, gen1 = 0, gen2 = 0;
		float minZ = 1e9f, maxZ = -1e9f;
		for (const auto& s : segs) {
			for (int k = 0; k < 3; ++k) {
				CHECK(std::isfinite(s.p0[k]) && std::isfinite(s.p1[k]));
				CHECK(std::isfinite(s.t0[k]) && std::isfinite(s.t1[k]));
			}
			const float l0 = std::sqrt(s.t0[0] * s.t0[0] + s.t0[1] * s.t0[1] + s.t0[2] * s.t0[2]);
			const float l1 = std::sqrt(s.t1[0] * s.t1[0] + s.t1[1] * s.t1[1] + s.t1[2] * s.t1[2]);
			CHECK(std::abs(l0 - 1.0f) < 1e-3f && std::abs(l1 - 1.0f) < 1e-3f);
			CHECK(s.width0 > 0.0f && s.width1 > 0.0f && s.width0 < 0.02f);
			minZ = (std::min)(minZ, (std::min)(s.p0[2], s.p1[2]));
			maxZ = (std::max)(maxZ, (std::max)(s.p0[2], s.p1[2]));
			if (s.meta[0] < 0.5f)
				++gen0;
			else if (s.meta[0] < 1.5f)
				++gen1;
			else
				++gen2;
		}
		CHECK(gen0 >= 128u && gen1 >= 64u && gen2 >= 32u);
		CHECK(maxZ >= spec.cloudBaseRelKm + 0.10f);
		CHECK(minZ <= spec.groundZRelKm + 0.05f);
		// Trunk segments 0..127 must share watertight endpoints and miter tangents.
		for (std::size_t i = 0; i + 1 < 128u; ++i) {
			for (int k = 0; k < 3; ++k) {
				CHECK(std::abs(segs[i].p1[k] - segs[i + 1].p0[k]) < 1e-5f);
				CHECK(std::abs(segs[i].t1[k] - segs[i + 1].t0[k]) < 1e-5f);
			}
		}

		// 4. Horizontal IC cloud-underside spider crawler spans wide horizontally near cloud base without plunging to ground.
		spec.kind = BoltKind::kCloudCrawler;
		spec.seed = 2026u;
		GenerateLightningBolt(spec, segs);
		CHECK(segs.size() > 160u && segs.size() <= kMaxLightningBoltSegments);
		float icMinZ = 1e9f;
		for (const auto& s : segs)
			icMinZ = (std::min)(icMinZ, (std::min)(s.p0[2], s.p1[2]));
		CHECK(icMinZ > 0.3f);
		CHECK(segs.front().intensity0 < 0.01f);  // soft start tip fade on IC crawler
	}

	void TestWetnessEffects()
	{
		using namespace cs::features::wetness;
		// Stage B1 RainStreaks, B2 RainSplashes, B3 RainCurtains, C1 SurfaceWetness & C2 Puddles signed off default-on.
		const Settings defaults{};
		CHECK(defaults.rainStreaks);
		CHECK(defaults.rainSplashes);
		CHECK(defaults.rainCurtains);
		CHECK(defaults.surfaceWetness);
		CHECK(defaults.puddles);
		CHECK(defaults.rainDensity == 1.0f);
		CHECK(defaults.rainOpacity == 1.0f);
		CHECK(defaults.rainBacklight == 1.0f);
		CHECK(defaults.rainGlimmer == 1.0f);
		CHECK(defaults.splashDensity == 1.0f);
		CHECK(defaults.splashOpacity == 1.0f);
		CHECK(defaults.splashScale == 1.0f);
		CHECK(defaults.curtainDensity == 1.0f);
		CHECK(defaults.curtainOpacity == 1.0f);
		CHECK(defaults.curtainSpeed == 1.0f);
		CHECK(defaults.curtainScale == 1.0f);
		CHECK(defaults.wetnessStrength == 1.0f);
		CHECK(defaults.wetnessDarkening == 1.0f);
		CHECK(defaults.wetnessGlossiness == 1.0f);
		CHECK(defaults.wetnessPorosity == 1.0f);
		CHECK(defaults.puddleCoverage == 1.0f);
		CHECK(defaults.puddleScale == 1.0f);
		CHECK(defaults.puddleRainRipples == 1.0f);
		CHECK(defaults.puddleWindRipples == 1.0f);

		// Stage C1 effective surface wetness & Stage C2 puddle wetness stay 0 when dry/disabled, rise monotonically, clamp at 1.
		CHECK(ComputeEffectiveSurfaceWetness(0.0f, 1.0f) == 0.0f);
		CHECK(ComputeEffectiveSurfaceWetness(0.001f, 1.0f) == 0.0f);
		CHECK(ComputeEffectiveSurfaceWetness(0.8f, 0.0f) == 0.0f);
		const float wetDamp = ComputeEffectiveSurfaceWetness(0.35f, 1.0f);
		const float wetSoaked = ComputeEffectiveSurfaceWetness(1.0f, 1.0f);
		CHECK(wetDamp > 0.30f && wetDamp < wetSoaked);
		CHECK(wetSoaked == 1.0f);
		CHECK(ComputeEffectiveSurfaceWetness(0.8f, 2.0f) == 1.0f);

		CHECK(ComputeEffectivePuddleWetness(0.0f, 1.0f) == 0.0f);
		CHECK(ComputeEffectivePuddleWetness(0.001f, 1.0f) == 0.0f);
		CHECK(ComputeEffectivePuddleWetness(0.8f, 0.0f) == 0.0f);
		const float pudMid = ComputeEffectivePuddleWetness(0.45f, 1.0f);
		const float pudFull = ComputeEffectivePuddleWetness(1.0f, 1.0f);
		CHECK(pudMid > 0.40f && pudMid < pudFull);
		CHECK(pudFull == 1.0f);
		CHECK(ComputeEffectivePuddleWetness(0.7f, 2.0f) == 1.0f);

		// Curtain sheet count must be zero when dry or density=0, ramp monotonically with intensity, and cap cleanly.
		CHECK(ComputeCurtainInstanceCount(0.0f, 1.0f) == 0u);
		CHECK(ComputeCurtainInstanceCount(0.001f, 1.0f) == 0u);
		CHECK(ComputeCurtainInstanceCount(0.8f, 0.0f) == 0u);
		const auto curDrizzle = ComputeCurtainInstanceCount(0.15f, 1.0f);
		const auto curHeavy = ComputeCurtainInstanceCount(1.0f, 1.0f);
		CHECK(curDrizzle >= 50u && curDrizzle < curHeavy);
		CHECK(curHeavy == 180u);
		CHECK(ComputeCurtainInstanceCount(1.0f, 3.0f) == kMaxCurtainInstances);

		// Splash spawn probability must be zero when dry or density=0, ramp monotonically, and clamp at 1.
		CHECK(ComputeSplashSpawnProbability(0.0f, 1.0f) == 0.0f);
		CHECK(ComputeSplashSpawnProbability(0.001f, 1.0f) == 0.0f);
		CHECK(ComputeSplashSpawnProbability(0.8f, 0.0f) == 0.0f);
		const float spDrizzle = ComputeSplashSpawnProbability(0.15f, 1.0f);
		const float spHeavy = ComputeSplashSpawnProbability(1.0f, 1.0f);
		CHECK(spDrizzle > 0.1f && spDrizzle < spHeavy);
		CHECK(spHeavy > 0.5f && spHeavy <= 1.0f);
		CHECK(ComputeSplashSpawnProbability(1.0f, 3.0f) == 1.0f);

		// Instance count must be zero when dry or density=0, ramp monotonically with intensity, and cap cleanly.
		CHECK(ComputeRainInstanceCount(0.0f, 1.0f) == 0u);
		CHECK(ComputeRainInstanceCount(0.001f, 1.0f) == 0u);
		CHECK(ComputeRainInstanceCount(0.8f, 0.0f) == 0u);
		const auto drizzle = ComputeRainInstanceCount(0.15f, 1.0f);
		const auto heavy = ComputeRainInstanceCount(1.0f, 1.0f);
		CHECK(drizzle >= 8000u && drizzle < heavy);
		CHECK(heavy == 42000u);
		CHECK(ComputeRainInstanceCount(1.0f, 3.0f) == kMaxRainInstances);

		// Double-precision toroidal phase wrap stays strictly in [0, 1) across large negative/positive world coords.
		for (double x : { -123456.789, -18.0, -0.0001, 0.0, 9.0, 18.0, 987654.321 }) {
			const float p = WrapPhase01(x, 18.0);
			CHECK(p >= 0.0f && p < 1.0f);
		}
		CHECK(std::abs(WrapPhase01(18.0 + 4.5, 18.0) - 0.25f) < 1e-6f);
		CHECK(std::abs(WrapPhase01(-4.5, 18.0) - 0.75f) < 1e-6f);
	}

	void TestPostProcessingStylesAndMenu(const std::filesystem::path& a_dir)
	{
		namespace pp = cs::features::post_processing;
		const auto& builtins = pp::BuiltinColorStyles();
		CHECK(builtins.size() == 15u);
		CHECK(builtins.front().id == pp::kDefaultStyleId);

		// 1. Default natural_aces style must be strictly identity.
		{
			pp::Settings base{};
			pp::Settings after = base;
			float lutStrength = 0.0f;
			pp::ApplyColorStyle(after, lutStrength, builtins.front(), 1.0f, true);
			CHECK(after.tonemapper == base.tonemapper);
			CHECK(after.gradingExposure == base.gradingExposure);
			CHECK(after.contrast == base.contrast);
			CHECK(after.saturation == base.saturation);
			CHECK(after.temperature == base.temperature);
			CHECK(lutStrength == 0.0f);
		}

		// 2. Weight 0 must also be strictly identity on any style.
		{
			const auto* cinema = pp::FindColorStyle(builtins, "wasteland_cinema");
			CHECK(cinema != nullptr);
			pp::Settings base{};
			pp::Settings after = base;
			float lutStrength = 0.0f;
			pp::ApplyColorStyle(after, lutStrength, *cinema, 0.0f, true);
			CHECK(after.contrast == base.contrast);
			CHECK(after.temperature == base.temperature);
		}

		// 3. Crisp Photography activates AgX Punchy curve parameters & calibrated gradingExposure.
		{
			const auto* crisp = pp::FindColorStyle(builtins, "crisp_photography");
			CHECK(crisp != nullptr);
			pp::Settings values{};
			float lutStrength = 0.0f;
			pp::ApplyColorStyle(values, lutStrength, *crisp, 1.0f, true);
			CHECK(values.tonemapper == 1u);
			CHECK(std::abs(values.curveParameters[2] - 1.32f) < 1e-4f);
			CHECK(std::abs(values.curveParameters2[0] - 1.30f) < 1e-4f);
			CHECK(std::abs(values.gradingExposure - (-0.55f)) < 1e-4f);
		}

		// 4. Boston Autumn activates OpenDRT (index 10) with grounded shadows.
		{
			const auto* autumn = pp::FindColorStyle(builtins, "boston_autumn");
			CHECK(autumn != nullptr);
			pp::Settings values{};
			float lutStrength = 0.0f;
			pp::ApplyColorStyle(values, lutStrength, *autumn, 1.0f, true);
			CHECK(values.tonemapper == 10u);
			CHECK(std::abs(values.gradingExposure - (-0.20f)) < 1e-4f);
			CHECK(values.sdrLift[0] <= 0.005f);
		}

		// 5. Graceful degradation: empty LUT dir hides LUT-backed styles while keeping 8 parametric styles.
		{
			const auto emptyDir = a_dir / "empty_luts";
			std::filesystem::create_directories(emptyDir);
			const auto catalog = pp::BuildColorStyleCatalog(emptyDir, emptyDir);
			CHECK(catalog.size() == 8u);
		}

		// 6. User style TOML save / load round-trip.
		{
			const auto styleDir = a_dir / "user_styles";
			pp::ColorStylePreset custom{
				.id = "test_noir",
				.nameEn = "Test Noir",
				.nameZh = "测试黑白",
				.tagEn = "Custom",
				.tagZh = "自定义",
				.descEn = "Unit test custom style",
				.descZh = "单元测试自定义风格",
				.isBuiltin = false,
				.exposureOffsetEV = -0.15f,
				.temperatureDelta = -3.0f,
				.contrastMult = 1.12f,
				.saturationMult = 0.75f,
				.sdrLift = { -0.01f, -0.01f, -0.005f },
				.creativeLutFile = "Cinema_Kodak_2383_D65.png",
				.creativeLutStrength = 0.60f,
			};
			std::string err;
			CHECK(pp::SaveUserStyleFile(styleDir, custom, err));
			const auto loaded = pp::LoadUserStyleFile(styleDir / "test_noir.toml");
			CHECK(loaded.has_value());
			if (loaded) {
				CHECK(loaded->id == "test_noir");
				CHECK(loaded->nameEn == "Test Noir");
				CHECK(std::abs(loaded->contrastMult - 1.12f) < 1e-4f);
				CHECK(std::abs(loaded->sdrLift[2] - (-0.005f)) < 1e-4f);
				CHECK(loaded->creativeLutFile == "Cinema_Kodak_2383_D65.png");
			}
		}

		// 7. core::Menu language, developer_mode, toggle_key & drawer_side defaults and TOML round-trip.
		{
			cs::settings::core::Menu defaults{};
			CHECK(defaults.language == "auto");
			CHECK(defaults.developerMode == false);
			CHECK(defaults.toggleKey == "Shift+F2");
			// Only the panel toggle hotkey (Shift+F2) is occupied globally by default.
			CHECK(cs::features::performance_overlay::Settings{}.toggleHotkey.empty());
			CHECK(cs::features::tactical_optics::Settings{}.toggleHotkey.empty());
			CHECK(cs::features::tactical_optics::Settings{}.cycleModeHotkey.empty());
			CHECK(defaults.drawerSide == "left");
			CHECK(defaults.interfaceScale == 1.0f);
			CHECK(defaults.backdrop == 1.0f);
			CHECK(defaults.fadeWhileDragging);
			CHECK(defaults.keepStyleOnPreset);
			CHECK(!defaults.performanceReadout);
			cs::settings::core::Menu edited{ .debugViewFeature = "", .debugView = "", .language = "zh_CN", .developerMode = true, .toggleKey = "Shift+End", .drawerSide = "right" };
			edited.interfaceScale = 1.15f;
			edited.backdrop = 0.75f;
			edited.fadeWhileDragging = false;
			edited.keepStyleOnPreset = false;
			edited.performanceReadout = true;
			const auto tbl = cs::settings::SerializeFull(cs::settings::core::kMenu, edited);
			toml::table root;
			root.insert("menu", tbl);
			const auto parsed = cs::settings::ParseCoreSection(cs::settings::core::kMenu, root, "menu");
			CHECK(parsed.language == "zh_CN");
			CHECK(parsed.developerMode == true);
			CHECK(parsed.toggleKey == "Shift+End");
			CHECK(parsed.drawerSide == "right");
			CHECK(std::abs(parsed.interfaceScale - 1.15f) < 1e-6f);
			CHECK(std::abs(parsed.backdrop - 0.75f) < 1e-6f);
			CHECK(!parsed.fadeWhileDragging);
			CHECK(!parsed.keepStyleOnPreset);
			CHECK(parsed.performanceReadout);
		}

		// 8. PostProcessing weather + user slider composition (default identity & live editability outdoors).
		{
			pp::Settings weatherOnly{};
			weatherOnly.saturation = 0.85f;
			weatherOnly.contrast = 1.08f;
			weatherOnly.temperature = 72.0f;
			weatherOnly.shadowsGain = { 0.92f, 0.98f, 1.04f };
			weatherOnly.bloomIntensity = 0.006f;
			weatherOnly.glareStrength = 0.20f;

			// Defaults must remain bit-for-bit identical to weatherOnly.
			const pp::Settings neutral{};
			const auto atDefault = pp::ComposeWeatherAndUserSettings(neutral, weatherOnly);
			CHECK(std::abs(atDefault.saturation - 0.85f) < 1e-6f);
			CHECK(std::abs(atDefault.contrast - 1.08f) < 1e-6f);
			CHECK(std::abs(atDefault.temperature - 72.0f) < 1e-6f);
			CHECK(std::abs(atDefault.shadowsGain[0] - 0.92f) < 1e-6f);
			CHECK(std::abs(atDefault.bloomIntensity - 0.006f) < 1e-6f);
			CHECK(std::abs(atDefault.glareStrength - 0.20f) < 1e-6f);

			// User dragging Saturation to 0.0 must produce true grayscale even when weather sets 0.85!
			pp::Settings edited{};
			edited.saturation = 0.0f;
			edited.contrast = 1.5f;
			edited.temperature = 75.0f;      // +10 over neutral 65
			edited.bloomIntensity = 0.008f;  // 2x neutral 0.004
			const auto composed = pp::ComposeWeatherAndUserSettings(edited, weatherOnly);
			CHECK(std::abs(composed.saturation - 0.0f) < 1e-6f);
			CHECK(std::abs(composed.contrast - (1.08f * 1.5f)) < 1e-5f);
			CHECK(std::abs(composed.temperature - 82.0f) < 1e-5f);
			CHECK(std::abs(composed.bloomIntensity - 0.012f) < 1e-5f);
		}

		// 9. Atmosphere weather + user slider composition (default identity & live FogDensity/Haze editability).
		{
			namespace at = cs::features::atmosphere;
			at::Settings weatherOnly{};
			weatherOnly.fogDensity = 1.8f;
			weatherOnly.haze = 1.4f;
			weatherOnly.cloudAmbient = 0.95f;
			weatherOnly.cloudMidTexture = 2u;

			const at::Settings neutral{};
			const auto atDefault = at::ComposeWeatherAndUserSettings(neutral, weatherOnly);
			CHECK(std::abs(atDefault.fogDensity - 1.8f) < 1e-6f);
			CHECK(std::abs(atDefault.haze - 1.4f) < 1e-6f);
			CHECK(std::abs(atDefault.cloudAmbient - 0.95f) < 1e-6f);
			CHECK(atDefault.cloudMidTexture == 2u);

			at::Settings edited{};
			edited.fogDensity = 0.0f;
			edited.haze = 2.0f;
			edited.cloudMidTexture = 3u;
			const auto composed = at::ComposeWeatherAndUserSettings(edited, weatherOnly);
			CHECK(std::abs(composed.fogDensity - 0.0f) < 1e-6f);
			CHECK(std::abs(composed.haze - 2.8f) < 1e-5f);
			CHECK(composed.cloudMidTexture == 3u);
			// Phase 2-6 interior overhaul & AO Stage 2 defaults (signed off 2026-12-24 interior_phase6).
			CHECK(neutral.syncExteriorWeatherIndoors);
			CHECK(neutral.interiorVolumetricOverhaul);
			CHECK(neutral.interiorVolumetricRange >= 20.0f && neutral.interiorVolumetricRange <= 120.0f);
			CHECK(neutral.interiorDustPhaseG >= 0.15f && neutral.interiorDustPhaseG <= 0.85f);
			const cs::features::global_illumination::Settings giNeutral{};
			CHECK(giNeutral.EnableInteriorGI);
			CHECK(giNeutral.DecoupleInteriorAmbient);
			CHECK(giNeutral.InteriorAmbientFloor > 0.0f && giNeutral.InteriorAmbientFloor < 1.0f);
			// Interior Light Overhaul Phase A+B defaults (signed off 2026-12-24 interior_light_overhaul).
			CHECK(giNeutral.InteriorLightOverhaul);
			CHECK(giNeutral.InteriorFakeFillFloor >= 0.0f && giNeutral.InteriorFakeFillFloor <= 1.0f);
			CHECK(giNeutral.InteriorVoxelLocalShadows);
			CHECK(giNeutral.InteriorVoxelShadowSoftness >= 0.04f && giNeutral.InteriorVoxelShadowSoftness <= 0.30f);
			// Phase F1 Next-Gen Foliage defaults (signed off default ON via foliage_phase_f1 review).
			const cs::features::foliage::Settings foliageNeutral{};
			CHECK(foliageNeutral.EnableFoliageOverhaul);
			CHECK(foliageNeutral.EnableTranslucency);
			CHECK(foliageNeutral.DecoupleCanopyVertexAO);
			CHECK(foliageNeutral.EnableAntiFlickerAlpha);
			// Phase F2 GrassLighting & FoliageBendField defaults (signed off default ON via foliage_phase_f2 review).
			CHECK(foliageNeutral.EnableGrassLighting);
			CHECK(foliageNeutral.EnableFoliageInteraction);
			// Phase F3 Next-Gen 4-layer hierarchical physical wind default (signed off default ON via foliage_phase_f3 review).
			CHECK(foliageNeutral.EnableNextGenWind);
			const cs::features::ssgi_settings::Settings ssgiNeutral{};
			CHECK(ssgiNeutral.vbShortRangeWithGI);
			CHECK(ssgiNeutral.vbShortRangeRadiusMeters >= 0.25f && ssgiNeutral.vbShortRangeRadiusMeters <= 1.50f);
		}

		// 10. Phase 3 interior weather lightning simulation gate (default OFF clears strikes indoors; opt-in fires
		//     both deterministic test strikes and natural storm cadence while keeping indoor rain/wind strictly zero).
		{
			cs::weather::Simulation sim;
			cs::weather::SimulationInput in{};
			in.realDeltaSec = 1.0f / 60.0f;
			in.gameHour = 23.0f;
			in.hasGameHour = true;
			in.interior = true;
			in.rainIntensity = 1.0f;
			in.meanWindSpeed = 12.0f;
			in.allowIndoorLightning = false;
			sim.TriggerLightning(0.0f, 3.0f, 0.45f, 0.8f);
			const auto offState = sim.Step(in);
			CHECK(!offState.lightningActive && offState.lightningPulse == 0.0f);
			CHECK(offState.rainIntensity == 0.0f && offState.effectiveWindSpeed == 0.0f);

			in.allowIndoorLightning = true;
			sim.TriggerLightning(0.0f, 3.0f, 0.45f, 0.8f);
			const auto onState = sim.Step(in);
			CHECK(onState.lightningActive && std::abs(onState.lightningPulse - 0.8f) < 1e-5f);
			CHECK(onState.rainIntensity == 0.0f && onState.effectiveWindSpeed == 0.0f);
			sim.ClearLightningOverride();

			// Natural storm cadence indoors when cached exterior weather has thunderFreq > 0.
			in.indoorThunderFreq = 0.9f;
			in.realDeltaSec = 0.5f;
			bool fired = false;
			for (int i = 0; i < 60 && !fired; ++i) {
				const auto st = sim.Step(in);
				if (st.lightningActive && st.lightningPulse > 0.0f)
					fired = true;
			}
			CHECK(fired);
		}
	}
}

#include "CloudDeckTests.inl"
#include "WeatherCoreTests.inl"

int main()
{
	const auto directory = std::filesystem::temp_directory_path() / "fo4cs-feature-config-tests";
	std::filesystem::remove_all(directory);
	std::filesystem::create_directories(directory);
	try {
		const auto registry = BuildFullRegistry();
		TestRegistry(registry);
		TestDocument(registry, directory / "settings.toml");
		TestInvalidDocument(registry, directory / "invalid.toml");
		TestExternalEdits(registry, directory / "external.toml");
		TestSettingsTransactions(registry, directory / "transactions.toml");
		TestWeatherProfiles(registry, directory / "weather.toml");
		TestWeatherProfileRobustness();
		TestWeatherCatalog();
		TestWeatherPackRequires();
		TestWeatherLayering();
		TestWeatherGroup();
		TestWeatherVariableKinds();
		TestWeatherDescription();
		TestWeatherAir();
		TestUpperGenera();
		TestCloudDeck();
		TestDayPhase();
		TestClearReference();
		TestWeatherInference();
		TestWeatherTransition();
		TestWeatherClassify();
		TestShippedWeatherPacks();
		TestWeatherPackValidationAndArrays();
		TestPostProcessing();
		TestLightAuthoring(directory / "Lights");
		TestUnifiedWaterTiles();
		TestWeatherSimulation();
		TestLightningGeometry();
		TestWetnessEffects();
		TestPostProcessingStylesAndMenu(directory / "PostFXMenu");
		{
			namespace to = cs::features::tactical_optics;
			to::Settings s{};
			std::string err;
			CHECK(ParseTable(to::kSchema, toml::parse("Mode = 'NVG P45 White'\nNvgGainEV = 6.5\nThermalContrast = 1.4\n"), s, err));
			CHECK(s.mode == static_cast<std::uint32_t>(to::OpticsMode::kNvgWhite));
			CHECK(s.nvgGainEV == 6.5f && s.thermalContrast == 1.4f);
			CHECK(to::ModeNeedsNvg(to::OpticsMode::kNvgGreen) && !to::ModeNeedsThermal(to::OpticsMode::kNvgGreen));
			CHECK(to::ModeNeedsThermal(to::OpticsMode::kThermalIronbow) && !to::ModeNeedsNvg(to::OpticsMode::kThermalIronbow));
			CHECK(to::ModeNeedsNvg(to::OpticsMode::kEnvgFusion) && to::ModeNeedsThermal(to::OpticsMode::kEnvgFusion));
			// Vanilla night vision IMAD interception must match NV scopes/perk and strictly ignore non-NV IMADs.
			CHECK(to::ClassifyNightVisionImad(to::kFormIdScopeNightVision, "zd_ScopeNightVision") == to::ImadMatchKind::kScopeNightVision);
			CHECK(to::ClassifyNightVisionImad(to::kFormIdNightPersonImod, "NightPersonperkImod") == to::ImadMatchKind::kFullScreenNightVision);
			CHECK(to::ClassifyNightVisionImad(to::kFormIdNightPersonImodOn, "NightPersonperkImodOn") == to::ImadMatchKind::kTransitionSuppressOnly);
			CHECK(to::ClassifyNightVisionImad(0x01001234u, "WestTek_NVG_White") == to::ImadMatchKind::kFullScreenNightVision);
			CHECK(to::ClassifyNightVisionImad(0x01001235u, "MyMod_ThermalVisor", "ThermalVisor") == to::ImadMatchKind::kFullScreenNightVision);
			CHECK(to::ClassifyNightVisionImad(0x00012345u, "VATSImageSpaceMod") == to::ImadMatchKind::kNone);
			CHECK(to::ClassifyNightVisionImad(0x00012346u, "GetHitRedFlashImod") == to::ImadMatchKind::kNone);
			CHECK(to::ClassifyNightVisionImad(0x00012347u, "FadeToBlackImod") == to::ImadMatchKind::kNone);
		}
		{
			namespace pp = cs::features::post_processing;
			namespace cl = cs::features::post_processing::camera_lens;
			// All new modern camera lens effects must default strictly OFF so signed-off visuals never change.
			pp::Settings s{};
			CHECK(!s.cameraFovOverride && !s.lensFlare && !s.dof && !s.motionBlur);
			CHECK(s.lensDistortion == 0.0f && !s.lensDistortionAuto && s.peripheralSoftness == 0.0f && !s.vignetteFollowAperture);
			CHECK(s.cameraFilmback == 0u && s.cameraFNumber == 2.8f && s.cameraApertureBlades == 6u && s.cameraShutterAngle == 180.0f);

			// Physical camera optics math checks: 36 mm full frame at 50 mm focal length => ~39.6 deg horizontal FOV.
			const float fov50 = cl::ComputeHorizontalFovDeg(36.0f, 50.0f);
			CHECK(std::abs(fov50 - 39.59775f) < 0.05f);
			const float proj11 = 1.0f / std::tan(fov50 * (3.14159265f / 360.0f));
			const float eqFocal = cl::ComputeEquivalentFocalLengthMM(36.0f, proj11);
			CHECK(std::abs(eqFocal - 50.0f) < 0.05f);

			// Thin-lens CoC: zero at focus plane, negative in foreground, positive in background, inverse in F-number.
			CHECK(std::abs(cl::ComputeThinLensCoCRadius(5.0f, 5.0f, 50.0f, 2.8f, 36.0f)) < 1e-6f);
			const float nearCoC = cl::ComputeThinLensCoCRadius(2.0f, 5.0f, 50.0f, 2.8f, 36.0f);
			const float farCoC28 = cl::ComputeThinLensCoCRadius(20.0f, 5.0f, 50.0f, 2.8f, 36.0f);
			const float farCoC56 = cl::ComputeThinLensCoCRadius(20.0f, 5.0f, 50.0f, 5.6f, 36.0f);
			CHECK(nearCoC < 0.0f && farCoC28 > 0.0f && std::abs(farCoC28 - 2.0f * farCoC56) < 1e-5f);

			// Procedural polygonal iris sample table: 120 finite area-normalized points, 5..9 blades.
			for (std::uint32_t blades = 5u; blades <= 9u; ++blades) {
				const auto poly = cl::BuildProceduralApertureSamples(blades, 0.0f);
				const auto round = cl::BuildProceduralApertureSamples(blades, 1.0f);
				for (const auto& pt : poly)
					CHECK(std::isfinite(pt.x) && std::isfinite(pt.y) && pt.canonicalRadius > 0.0f && pt.canonicalRadius <= 1.0f);
				// Outer ring of circular aperture sits at canonical radius 5 / 5.5 = 0.9091.
				const float rOut = std::hypot(round.back().x, round.back().y);
				CHECK(std::abs(rOut - (5.0f / 5.5f)) < 1e-3f);
			}

			// Preset application mutates only camera/lens optics and Clean/Off restores every effect to off.
			const float origSat = s.saturation;
			const float origExp = s.exposureCompensation;
			cl::ApplyLensPreset(s, 2);  // Anamorphic 2x Cinema
			CHECK(s.lensFlare && s.lensFlareAnamorphicIntensity > 0.5f && s.dof && s.dofCatEyeVignetting > 0.5f);
			CHECK(s.saturation == origSat && s.exposureCompensation == origExp);
			cl::ApplyLensPreset(s, 0);  // Clean / Off
			CHECK(!s.lensFlare && !s.dof && !s.motionBlur && s.lensDistortion == 0.0f && s.peripheralSoftness == 0.0f);

			// TOML round-trip of modern camera lens fields.
			std::string err;
			CHECK(ParseTable(pp::kSchema, toml::parse("CameraFilmback = 'Super 35'\nCameraFNumber = 1.8\nCameraApertureBlades = 7\n"
													  "LensFlare = true\nLensFlareAnamorphicIntensity = 0.7\n"
													  "DepthOfField = true\nDofFocusMode = 'Dialogue / Target Only'\nDofQuality = 'Quality (5 rings)'\n"
													  "LensDistortion = 0.08\nPeripheralSoftness = 0.25\nMotionBlur = true\nMotionBlurSamples = 16\n"),
				s, err));
			CHECK(s.cameraFilmback == 1u && s.cameraFNumber == 1.8f && s.cameraApertureBlades == 7u);
			CHECK(s.lensFlare && s.lensFlareAnamorphicIntensity == 0.7f);
			CHECK(s.dof && s.dofFocusMode == 1u && s.dofQuality == 1u);
			CHECK(s.lensDistortion == 0.08f && s.peripheralSoftness == 0.25f && s.motionBlur && s.motionBlurSamples == 16u);

			// Schema::Visit / EditRange must resolve heterogeneous Field<S, uint32_t> and ChoiceField<S, uint32_t>
			// sharing ValueType == uint32_t (regression guard for Shift+F2 UI crash on CameraApertureBlades / MotionBlurSamples).
			const auto bladeRange = pp::kSchema.EditRange(&pp::Settings::cameraApertureBlades);
			const auto mbRange = pp::kSchema.EditRange(&pp::Settings::motionBlurSamples);
			CHECK(bladeRange.min == 5u && bladeRange.max == 9u);
			CHECK(mbRange.min == 8u && mbRange.max == 16u);
			CHECK(pp::kSchema.Visit(&pp::Settings::cameraFilmback, [](const auto& f) { return std::string_view(f.key); }) == "CameraFilmback");
			CHECK(pp::kSchema.Visit(&pp::Settings::cameraApertureBlades, [](const auto& f) { return std::string_view(f.key); }) == "CameraApertureBlades");
			CHECK(pp::kSchema.Visit(&pp::Settings::dofFocusMode, [](const auto& f) { return std::string_view(f.key); }) == "DofFocusMode");
			CHECK(pp::kSchema.Visit(&pp::Settings::motionBlurSamples, [](const auto& f) { return std::string_view(f.key); }) == "MotionBlurSamples");
		}
		{
			namespace tb = cs::features::terrain_blending;
			tb::Settings s{};
			std::string err;
			CHECK(ParseTable(tb::kSchema, toml::parse("BlendHeightMeters = 0.45\nHeightContrast = 0.8\nFadeStartMeters = 40.0\nFadeEndMeters = 35.0\n"), s, err));
			tb::Normalize(s);
			CHECK(s.blendHeightMeters == 0.45f && s.heightContrast == 0.8f);
			CHECK(s.fadeEndMeters >= s.fadeStartMeters + 4.0f);
		}
		{
			namespace se = cs::features::scene_engine;
			se::Settings s{};
			CHECK(s.FixStaticClassification && s.SharedHiZ && s.GpuZPrepass && s.TwoPhaseHiZ && s.GpuSunShadows && s.StaticSunShadowCache && s.LlfHiZLightCull);
			CHECK(s.GpuGBuffer && s.TextureArrayHotPool && s.TextureArrayBudgetMiB == 256 && s.BypassVanillaPrecombine && s.FrontEndScenePruning);
			CHECK(s.HavokBatchOptimize && s.StaticPhysicsCompound && s.OuterCellLazyPhysics && s.DynamicVisibilityThrottle);
			CHECK(s.DistantNanite && !s.DistantNaniteD3D12 && s.DistantNaniteShadows && !s.DistantNaniteAutoBake && s.DistantNaniteVramBudgetMiB == 256);
			CHECK(s.DistantGrass && s.DistantGiFeedback && s.DistantCubemapProxy && !s.DxrSceneSync);
			CHECK(std::abs(s.DistantGrassMaxDistanceM - 280.0f) < 1e-6f);
			CHECK(std::abs(s.DistantGrassDensity - 1.0f) < 1e-6f);
			CHECK(std::abs(s.DistantNanitePixelError - 1.5f) < 1e-6f);
			CHECK(std::abs(s.SubTexelShadowThreshold - 0.75f) < 1e-6f);
			std::string err;
			CHECK(ParseTable(se::kSchema, toml::parse("FixStaticClassification = false\nGpuZPrepass = false\nTwoPhaseHiZ = false\nGpuSunShadows = true\nStaticSunShadowCache = false\nLlfHiZLightCull = false\nSubTexelShadowThreshold = 1.25\nGpuGBuffer = false\nTextureArrayHotPool = false\nTextureArrayBudgetMiB = 128\nBypassVanillaPrecombine = false\nFrontEndScenePruning = false\nHavokBatchOptimize = false\nStaticPhysicsCompound = false\nOuterCellLazyPhysics = false\nDynamicVisibilityThrottle = false\nDistantNanite = false\nDistantNaniteD3D12 = true\nDistantNaniteShadows = false\nDistantNaniteAutoBake = true\nDistantNanitePixelError = 2.5\nDistantNaniteVramBudgetMiB = 192\nDistantGrass = false\nDistantGrassMaxDistanceM = 350.0\nDistantGrassDensity = 1.5\nDistantGiFeedback = false\nDistantCubemapProxy = false\nDxrSceneSync = true\n"), s, err));
			CHECK(!s.FixStaticClassification && !s.GpuZPrepass && !s.TwoPhaseHiZ && s.GpuSunShadows && !s.StaticSunShadowCache && !s.LlfHiZLightCull);
			CHECK(!s.GpuGBuffer && !s.TextureArrayHotPool && s.TextureArrayBudgetMiB == 128 && !s.BypassVanillaPrecombine && !s.FrontEndScenePruning);
			CHECK(!s.HavokBatchOptimize && !s.StaticPhysicsCompound && !s.OuterCellLazyPhysics && !s.DynamicVisibilityThrottle);
			CHECK(!s.DistantNanite && s.DistantNaniteD3D12 && !s.DistantNaniteShadows && s.DistantNaniteAutoBake && s.DistantNaniteVramBudgetMiB == 192);
			CHECK(!s.DistantGrass && !s.DistantGiFeedback && !s.DistantCubemapProxy && s.DxrSceneSync);
			CHECK(std::abs(s.DistantGrassMaxDistanceM - 350.0f) < 1e-6f);
			CHECK(std::abs(s.DistantGrassDensity - 1.5f) < 1e-6f);
			CHECK(std::abs(s.DistantNanitePixelError - 2.5f) < 1e-6f);
			CHECK(std::abs(s.SubTexelShadowThreshold - 1.25f) < 1e-6f);

			cs::features::water_effects::Settings ws{};
			CHECK(!ws.asyncComputeWaves);
			CHECK(ParseTable(cs::features::water_effects::kSchema, toml::parse("AsyncComputeWaves = true\n"), ws, err));
			CHECK(ws.asyncComputeWaves);
		}
		{
			namespace hf = cs::features::high_fps_physics;
			hf::Settings s{};
			CHECK(s.UntieSpeedFromFPS && s.DynamicPhysicsStep && s.FastLoadingScreens && s.UnlockVSync && s.FixRotationSpeed && s.DynamicPapyrusBudget && s.DisablePowerThrottling && s.FlipModelBorderless);
			CHECK(s.MaxPhysicsFps == 350 && s.MinPhysicsFps == 30 && s.InGameFpsLimit == 0);
			std::string err;
			CHECK(ParseTable(hf::kSchema, toml::parse("UntieSpeedFromFPS = false\nDynamicPhysicsStep = true\nMaxPhysicsFps = 240\nMinPhysicsFps = 25\nFastLoadingScreens = false\nUnlockVSync = false\nInGameFpsLimit = 144\nFixRotationSpeed = false\nDynamicPapyrusBudget = false\nDisablePowerThrottling = false\nFlipModelBorderless = false\n"), s, err));
			CHECK(!s.UntieSpeedFromFPS && s.DynamicPhysicsStep && s.MaxPhysicsFps == 240 && s.MinPhysicsFps == 25);
			CHECK(!s.FastLoadingScreens && !s.UnlockVSync && s.InGameFpsLimit == 144 && !s.FixRotationSpeed && !s.DynamicPapyrusBudget && !s.DisablePowerThrottling && !s.FlipModelBorderless);

			// Dynamic Havok physics step invariants across 20..500 FPS & VATS slow-motion:
			const auto s120 = hf::ComputeDynamicHavokStep(1.0f / 120.0f, 0.0f, 1.0f, 30, 350);
			CHECK(s120.steps == 1u && std::abs(s120.stepDelta - (1.0f / 120.0f)) < 1e-6f);
			const auto s240 = hf::ComputeDynamicHavokStep(1.0f / 240.0f, 0.0f, 1.0f, 30, 350);
			CHECK(s240.steps == 1u && std::abs(s240.stepDelta - (1.0f / 240.0f)) < 1e-6f);
			const auto sVats = hf::ComputeDynamicHavokStep(0.1f / 120.0f, 0.0f, 0.1f, 30, 350);
			CHECK(sVats.steps == 1u && std::abs(sVats.stepDelta - (0.1f / 120.0f)) < 1e-6f);
			const auto s500a = hf::ComputeDynamicHavokStep(1.0f / 500.0f, 0.0f, 1.0f, 30, 350);
			CHECK(s500a.steps == 0u && std::abs(s500a.baseStep - (1.0f / 350.0f)) < 1e-6f);
			const auto s500b = hf::ComputeDynamicHavokStep(1.0f / 500.0f, 1.0f / 500.0f, 1.0f, 30, 350);
			CHECK(s500b.steps == 1u);
			const auto s20 = hf::ComputeDynamicHavokStep(1.0f / 20.0f, 0.0f, 1.0f, 30, 350);
			CHECK(s20.steps == 1u && std::abs(s20.baseStep - (1.0f / 30.0f)) < 1e-6f);
			CHECK(std::abs(hf::ComputeSixtyFpsRotationScale(1.0f / 60.0f) - 1.0f) < 1e-5f);
			CHECK(std::abs(hf::ComputeSixtyFpsRotationScale(1.0f / 120.0f) - 0.5f) < 1e-5f);
			CHECK(std::abs(hf::ComputeSixtyFpsRotationScale(1.0f / 240.0f) - 0.25f) < 1e-5f);
			CHECK(std::abs(hf::ComputePapyrusBudgetScale(1.0f / 120.0f) - 0.5f) < 1e-5f);
		}
		// 11. Builtin 3-tier quality presets (Performance / High / Ultra) full schema, win-win, hardware-exemption,
		//     DXR 2.0 Ultra + CloudResolution==0, and monotonic scaling regression checks.
		{
			auto findPresetsDir = []() -> std::filesystem::path {
				std::filesystem::path cur = std::filesystem::current_path();
				for (int i = 0; i < 6; ++i) {
					const auto cand = cur / "package" / "F4SE" / "Plugins" / "CommonwealthShaders" / "Presets" / "Builtin";
					if (std::filesystem::exists(cand / "High.toml"))
						return cand;
					if (!cur.has_parent_path() || cur.parent_path() == cur)
						break;
					cur = cur.parent_path();
				}
				return {};
			};
			const auto builtinDir = findPresetsDir();
			CHECK(!builtinDir.empty());

			// Verify HighFpsPhysicsFix::FlipModelBorderless is strictly restart-only (kNextLaunch).
			{
				const auto hfSchema = MakeSchemaView(cs::features::high_fps_physics::kSchema);
				const auto it = std::ranges::find(hfSchema, "FlipModelBorderless", &FieldView::key);
				CHECK(it != hfSchema.end() && it->timing == ApplyTiming::kNextLaunch);
			}

			// Verify RayTracing DXR 2.0 ReSTIR GI schema field & default.
			{
				cs::features::ray_tracing::Settings rt{};
				CHECK(rt.EnableRestirGi && rt.DenoiserPasses == 3u);
				std::string err;
				CHECK(ParseTable(cs::features::ray_tracing::kSchema, toml::parse("EnableRestirGi = false\nDenoiserPasses = 2\n"), rt, err));
				CHECK(!rt.EnableRestirGi && rt.DenoiserPasses == 2u);
			}

			if (!builtinDir.empty()) {
				const std::array<std::string_view, 3> tierNames{ "Performance", "High", "Ultra" };
				const std::array<std::string_view, 12> forbiddenFeatures{
					"PostProcessing", "Upscaling", "FrameGeneration", "HDRDisplay",
					"HighFpsPhysicsFix", "TacticalOptics", "PerformanceOverlay",
					"RenderDoc", "Screenshot", "RemoteControl", "ShaderFixes", "MotionVectorFixes"
				};
				const std::array<std::string_view, 25> expectedFeatures{
					"SceneEngine", "RayTracing", "Atmosphere", "SkySync",
					"PhysicalShadows", "ScreenSpaceShadows", "TerrainShadows", "LightLimitFix",
					"GlobalIllumination", "ScreenSpaceGI", "Skylighting",
					"DynamicCubemaps", "ImageBasedLighting", "ScreenSpaceReflections",
					"UnifiedWater", "WaterEffects", "WetnessEffects",
					"VanillaPBR", "TerrainBlending", "TerrainVariation", "LODBlending",
					"Foliage", "Translucency", "Skin", "HairSpecular"
				};
				const std::array<std::string_view, 23> alwaysOnWinWinFeatures{
					"SceneEngine", "Atmosphere", "SkySync",
					"PhysicalShadows", "ScreenSpaceShadows", "TerrainShadows",
					"GlobalIllumination", "ScreenSpaceGI", "Skylighting",
					"DynamicCubemaps", "ImageBasedLighting", "ScreenSpaceReflections",
					"UnifiedWater", "WaterEffects", "WetnessEffects",
					"VanillaPBR", "TerrainBlending", "TerrainVariation", "LODBlending",
					"Foliage", "Translucency", "Skin", "HairSpecular"
				};
				const std::array<std::string_view, 12> winWinSceneEngineKnobs{
					"SharedHiZ", "GpuZPrepass", "TwoPhaseHiZ", "GpuSunShadows", "StaticSunShadowCache",
					"GpuGBuffer", "BypassVanillaPrecombine", "FrontEndScenePruning",
					"HavokBatchOptimize", "DistantNanite", "DistantNaniteD3D12", "DynamicVramGovernor"
				};

				std::array<toml::table, 3> parsedTiers;
				for (std::size_t t = 0; t < tierNames.size(); ++t) {
					const auto path = builtinDir / (std::string(tierNames[t]) + ".toml");
					CHECK(std::filesystem::exists(path));
					parsedTiers[t] = toml::parse_file(path.string());
					const auto& doc = parsedTiers[t];
					CHECK(doc["meta"]["schema_version"].value<std::int64_t>() == 1);
					CHECK(doc["meta"]["name"].value<std::string>() == tierNames[t]);

					const auto* feats = doc["features"].as_table();
					CHECK(feats != nullptr);
					if (!feats)
						continue;

					// Zero forbidden/hardware/style features in any builtin preset.
					for (const auto forb : forbiddenFeatures)
						CHECK(!feats->contains(forb));

					// Every participating visual/engine feature must be explicitly declared for deterministic switching.
					CHECK(feats->size() == expectedFeatures.size());
					for (const auto exp : expectedFeatures)
						CHECK(feats->contains(exp));

					// Validate every single key against the live Registry (0 unknown, 0 bad type/range, 0 restart-only keys).
					for (const auto& [featKey, node] : *feats) {
						const auto* tbl = node.as_table();
						CHECK(tbl != nullptr);
						if (!tbl)
							continue;
						const std::vector<std::string> actPath{ "features", std::string(featKey.str()) };
						const std::vector<std::string> setPath{ "features", std::string(featKey.str()), "settings" };
						const auto actIt = std::ranges::find(registry, actPath, &Section::path);
						const auto setIt = std::ranges::find(registry, setPath, &Section::path);
						CHECK(actIt != registry.end());

						const bool supportsEnabled = actIt != registry.end() &&
						                             std::ranges::any_of(actIt->fields, [](const FieldView& f) { return f.key == "enabled"; });
						for (const auto& [k, val] : *tbl) {
							if (k.str() == "enabled") {
								CHECK(supportsEnabled && val.is_boolean());
								continue;
							}
							CHECK(setIt != registry.end());
							if (setIt == registry.end())
								continue;
							const auto fIt = std::ranges::find(setIt->fields, k.str(), &FieldView::key);
							CHECK(fIt != setIt->fields.end());
							if (fIt != setIt->fields.end()) {
								CHECK(fIt->timing == ApplyTiming::kImmediate);
								CHECK(fIt->read(val).has_value());
							}
						}
					}

					// All win-win visual & SceneEngine features must be ON across all 3 tiers.
					for (const auto fName : alwaysOnWinWinFeatures)
						CHECK((*feats)[fName]["enabled"].value<bool>() == true);
					for (const auto knob : winWinSceneEngineKnobs)
						CHECK((*feats)["SceneEngine"][knob].value<bool>() == true);
					CHECK((*feats)["WaterEffects"]["AsyncComputeWaves"].value<bool>() == true);
					// CloudResolution must stay 0 across all 3 tiers (avoid 4x Ultra cloud trace regression).
					CHECK((*feats)["Atmosphere"]["CloudResolution"].value<std::int64_t>() == 0);
				}

				// RayTracing: OFF in Performance/High, ON with DXR 2.0 ReSTIR GI + 3-pass ReBLUR in Ultra.
				CHECK(parsedTiers[0]["features"]["RayTracing"]["enabled"].value<bool>() == false);
				CHECK(parsedTiers[1]["features"]["RayTracing"]["enabled"].value<bool>() == false);
				CHECK(parsedTiers[2]["features"]["RayTracing"]["enabled"].value<bool>() == true);
				CHECK(parsedTiers[2]["features"]["RayTracing"]["EnableRtSunShadows"].value<bool>() == true);
				CHECK(parsedTiers[2]["features"]["RayTracing"]["EnableRtLocalShadows"].value<bool>() == true);
				CHECK(parsedTiers[2]["features"]["RayTracing"]["EnableRtGi"].value<bool>() == true);
				CHECK(parsedTiers[2]["features"]["RayTracing"]["EnableRestirGi"].value<bool>() == true);
				CHECK(parsedTiers[2]["features"]["RayTracing"]["EnableRtReflections"].value<bool>() == true);
				CHECK(parsedTiers[2]["features"]["RayTracing"]["DenoiserPasses"].value<std::int64_t>() == 3);

				// Strict monotonic quality/cost ladder (Performance < High < Ultra).
				auto getI = [&](std::size_t t, std::string_view f, std::string_view k) {
					return parsedTiers[t]["features"][f][k].value<std::int64_t>().value_or(-1);
				};
				auto getD = [&](std::size_t t, std::string_view f, std::string_view k) {
					return parsedTiers[t]["features"][f][k].value<double>().value_or(-1.0);
				};
				CHECK(getI(0, "Atmosphere", "VolumetricQuality") < getI(1, "Atmosphere", "VolumetricQuality") &&
					  getI(1, "Atmosphere", "VolumetricQuality") < getI(2, "Atmosphere", "VolumetricQuality"));
				CHECK(getI(0, "Atmosphere", "CloudSteps") < getI(1, "Atmosphere", "CloudSteps") &&
					  getI(1, "Atmosphere", "CloudSteps") < getI(2, "Atmosphere", "CloudSteps"));
				CHECK(getI(0, "Atmosphere", "CloudLightSamples") < getI(1, "Atmosphere", "CloudLightSamples") &&
					  getI(1, "Atmosphere", "CloudLightSamples") < getI(2, "Atmosphere", "CloudLightSamples"));
				CHECK(getI(0, "PhysicalShadows", "QualityPreset") < getI(1, "PhysicalShadows", "QualityPreset") &&
					  getI(1, "PhysicalShadows", "QualityPreset") < getI(2, "PhysicalShadows", "QualityPreset"));
				CHECK(getI(0, "GlobalIllumination", "RaysPerProbe") < getI(1, "GlobalIllumination", "RaysPerProbe") &&
					  getI(1, "GlobalIllumination", "RaysPerProbe") < getI(2, "GlobalIllumination", "RaysPerProbe"));
				CHECK(getI(0, "LightLimitFix", "local_shadow_slots") < getI(1, "LightLimitFix", "local_shadow_slots") &&
					  getI(1, "LightLimitFix", "local_shadow_slots") < getI(2, "LightLimitFix", "local_shadow_slots"));
				CHECK(getI(0, "ScreenSpaceReflections", "MaxSteps") < getI(1, "ScreenSpaceReflections", "MaxSteps") &&
					  getI(1, "ScreenSpaceReflections", "MaxSteps") < getI(2, "ScreenSpaceReflections", "MaxSteps"));
				CHECK(getD(0, "ScreenSpaceReflections", "MaxRoughness") < getD(1, "ScreenSpaceReflections", "MaxRoughness") &&
					  getD(1, "ScreenSpaceReflections", "MaxRoughness") < getD(2, "ScreenSpaceReflections", "MaxRoughness"));
				CHECK(getI(0, "Skin", "BurleySamples") < getI(1, "Skin", "BurleySamples") &&
					  getI(1, "Skin", "BurleySamples") < getI(2, "Skin", "BurleySamples"));
				CHECK(getD(0, "TerrainBlending", "FadeEndMeters") < getD(1, "TerrainBlending", "FadeEndMeters") &&
					  getD(1, "TerrainBlending", "FadeEndMeters") < getD(2, "TerrainBlending", "FadeEndMeters"));
				CHECK(getD(0, "SceneEngine", "DistantGrassMaxDistanceM") < getD(1, "SceneEngine", "DistantGrassMaxDistanceM") &&
					  getD(1, "SceneEngine", "DistantGrassMaxDistanceM") < getD(2, "SceneEngine", "DistantGrassMaxDistanceM"));
				CHECK(getD(0, "SceneEngine", "DistantNanitePixelError") > getD(1, "SceneEngine", "DistantNanitePixelError") &&
					  getD(1, "SceneEngine", "DistantNanitePixelError") > getD(2, "SceneEngine", "DistantNanitePixelError"));
				CHECK(getI(0, "Skylighting", "StillCaptureInterval") > getI(1, "Skylighting", "StillCaptureInterval") &&
					  getI(1, "Skylighting", "StillCaptureInterval") > getI(2, "Skylighting", "StillCaptureInterval"));
			}

			// DefaultLoad() activation defaults & user settings preservation across mod upgrades:
			// 1) Missing CommonwealthShaders.toml uses per-feature DefaultLoad() (playable=true, opt-in/dev=false).
			// 2) User overrides (load = false on a default-on feature, load = true on opt-in Upscaling, custom settings)
			//    survive re-initialization intact without resetting to defaults.
			{
				const auto upgradeToml = directory / "upgrade_preserve.toml";
				Registry reg = BuildCoreRegistry();
				AddFeatureSections(reg, "Atmosphere", {}, {}, true, true);
				AddFeatureSections(reg, "RayTracing", {}, {}, false, true);
				AddFeatureSections(reg, "Upscaling", {}, {}, std::nullopt, false);
				AddFeatureSections(reg, "RemoteControl", {}, {}, std::nullopt, false);

				const auto fresh = InitializeAt(upgradeToml, reg);
				CHECK(fresh.status == FileLoadStatus::kMissing && fresh.error.empty());
				CHECK(ParseActivation(*fresh.root["features"]["Atmosphere"].as_table(), true) == true);
				CHECK(ParseActivation(*fresh.root["features"]["RayTracing"].as_table(), true) == true);
				CHECK(ParseActivation(*fresh.root["features"]["Upscaling"].as_table(), false) == false);
				CHECK(ParseActivation(*fresh.root["features"]["RemoteControl"].as_table(), false) == false);

				// User customizes: disables Atmosphere load, enables Upscaling load & RayTracing live switch.
				CHECK(UpdateFeatureLoad("Atmosphere", false).success);
				CHECK(UpdateFeatureLoad("Upscaling", true).success);
				CHECK(UpdateFeatureEnabled("RayTracing", true).success);

				// Simulate next launch after mod update (file untouched by package -> re-initialized).
				const auto afterUpgrade = InitializeAt(upgradeToml, reg);
				CHECK(afterUpgrade.status == FileLoadStatus::kParsed && afterUpgrade.error.empty());
				CHECK(ParseActivation(*afterUpgrade.root["features"]["Atmosphere"].as_table(), true) == false);
				CHECK(ParseActivation(*afterUpgrade.root["features"]["Upscaling"].as_table(), false) == true);
				CHECK((*afterUpgrade.root["features"]["RayTracing"].as_table())["enabled"].value_or(false) == true);
			}
		}
	} catch (const std::exception& error) {
		std::cerr << "Unexpected exception: " << error.what() << '\n';
		++cs::tests::failures;
	}
	std::error_code ignored;
	std::filesystem::remove_all(directory, ignored);
	if (cs::tests::failures) {
		std::cerr << cs::tests::failures << " check(s) failed\n";
		return 1;
	}
	std::cout << "FeatureConfig tests passed\n";
	return 0;
}
