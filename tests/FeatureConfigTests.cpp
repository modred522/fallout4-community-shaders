#include "AtmosphereSettings.h"
#include "Authoring/LightAuthoring.h"
#include "CloudShadowsSettings.h"
#include "DynamicCubemapsSettings.h"
#include "ExtendedMaterialsSettings.h"
#include "FrameGenerationSettings.h"
#include "HDRDisplaySettings.h"
#include "ImageBasedLightingSettings.h"
#include "LODBlendingSettings.h"
#include "LightLimitFixSettings.h"
#include "PerformanceOverlaySettings.h"
#include "PostProcessingSettings.h"
#include "Render/TemporalRenderSettings.h"
#include "RenderDocSettings.h"
#include "ScreenSpaceGISettings.h"
#include "ScreenSpaceShadowsSettings.h"
#include "ScreenshotSettings.h"
#include "Settings/FeatureConfig.h"
#include "Settings/FeatureKeys.h"
#include "Settings/LiveSettings.h"
#include "Settings/SettingsRegistry.h"
#include "SkySyncSettings.h"
#include "SkylightingSettings.h"
#include "SubsurfaceScatteringSettings.h"
#include "TerrainVariationSettings.h"
#include "VanillaPBRSettings.h"
#include "WhiteBalance.h"
#include "World/Weather/Analyzer.h"
#include "World/Weather/Block.h"
#include "World/Weather/Catalog.h"
#include "World/Weather/Classify.h"
#include "World/Weather/DayPhase.h"
#include "World/Weather/Description.h"
#include "World/Weather/FogFit.h"
#include "World/Weather/Group.h"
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
			std::pair{ "Skin", MakeSchemaView(subsurface_scattering::kSchema) },
			std::pair{ "Skylighting", MakeSchemaView(skylighting::kSchema) },
			std::pair{ "LightLimitFix", MakeSchemaView(light_limit_fix::kSchema) },
			std::pair{ "VanillaPBR", MakeSchemaView(vanilla_pbr::kSchema) },
			std::pair{ "DynamicCubemaps", MakeSchemaView(dynamic_cubemaps::kSchema) },
			std::pair{ "ImageBasedLighting", MakeSchemaView(image_based_lighting::kSchema) },
			std::pair{ "WaterEffects", SchemaView{} },
			std::pair{ "UnifiedWater", SchemaView{} },
			std::pair{ "ScreenSpaceShadows", MakeSchemaView(sss_settings::kSchema) },
			std::pair{ "TerrainShadows", SchemaView{} },
			std::pair{ "SkySync", MakeSchemaView(sky_sync::kSchema) },
			std::pair{ "VolumetricShadows", SchemaView{} },
			std::pair{ "CloudShadows", MakeSchemaView(cloud_shadows::kSchema) },
			std::pair{ "Atmosphere", MakeSchemaView(atmosphere::kSchema) },
			std::pair{ "LODBlending", MakeSchemaView(lod_blending::kSchema) },
			std::pair{ "TerrainVariation", MakeSchemaView(terrain_variation::kSchema) },
			std::pair{ "TerrainBlending", SchemaView{} },
			std::pair{ "ExtendedMaterials", MakeSchemaView(extended_materials::kSchema) },
			std::pair{ "MotionVectorFixes", SchemaView{} },
			std::pair{ "Upscaling", MakeSchemaView(cs::render::temporal::kSchema) },
			std::pair{ "FrameGeneration", MakeSchemaView(frame_generation::kSchema) },
			std::pair{ "HDRDisplay", MakeSchemaView(hdr_display::kSchema) },
			std::pair{ "PostProcessing", MakeSchemaView(post_processing::kSchema) },
			std::pair{ "PerformanceOverlay", MakeSchemaView(performance_overlay::kSchema) },
			std::pair{ "RenderDoc", MakeSchemaView(renderdoc_settings::kSchema) },
			std::pair{ "Screenshot", MakeSchemaView(screenshot_settings::kSchema) },
			std::pair{ "RemoteControl", SchemaView{} }
		};
		CHECK(features.size() == kAllFeatureKeys.size());
		// Mirrors Feature::SupportsEnableToggle and DefaultEnabled.
		const auto enabledDefault = [](std::string_view a_key) -> std::optional<bool> {
			for (const auto optOut : { "LightLimitFix", "Upscaling", "FrameGeneration", "HDRDisplay", "PerformanceOverlay", "RenderDoc", "Screenshot" }) {
				if (a_key == optOut)
					return std::nullopt;
			}
			return a_key != "ImageBasedLighting";
		};
		for (const auto& [key, schema] : features) {
			const bool hasWeather =
				std::string_view(key) == "ImageBasedLighting" ||
				std::string_view(key) == "CloudShadows" ||
				std::string_view(key) == "Atmosphere" ||
				std::string_view(key) == "PostProcessing";
			AddFeatureSections(
				registry, key, schema,
				hasWeather,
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
		CHECK(activeFeature && ParseActivation(*activeFeature).load);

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
		CHECK(writeActivation("ImageBasedLighting", "enabled", true));
		auto activation = LoadFile(a_path).table;
		CHECK(activation["features"]["ScreenSpaceShadows"]["load"].value<bool>() == true);
		CHECK(activation["features"]["ScreenSpaceShadows"]["enabled"].value<bool>() == false);
		CHECK(activation["features"]["ImageBasedLighting"]["enabled"].value<bool>() == true);
		CHECK(writeActivation("ScreenSpaceShadows", "load", false));
		activation = LoadFile(a_path).table;
		CHECK(!activation["features"]["ScreenSpaceShadows"].as_table()->contains("load"));
		CHECK(activation["features"]["ScreenSpaceShadows"]["enabled"].value<bool>() == false);
		CHECK(writeActivation("ScreenSpaceShadows", "enabled", true));
		activation = LoadFile(a_path).table;
		CHECK(!activation["features"]["ScreenSpaceShadows"].as_table()->contains("enabled"));
		CHECK(!activation["features"]["Upscaling"].as_table()->contains("enabled"));

		// Open-map weather tables are the one unowned section that must survive.
		WriteFile(a_path, "[features.ImageBasedLighting.weather]\nClear = { SkyIBLScale = 2.0 }\nFoggy = { SkyIBLScale = 5.0 }\n");
		CHECK(InitializeAt(a_path, a_registry).error.empty());
		const auto rewritten = LoadFile(a_path).table;
		const auto weather = rewritten["features"]["ImageBasedLighting"]["weather"];
		CHECK(weather["Clear"]["SkyIBLScale"].value<double>() == 2.0 && weather["Foggy"]["SkyIBLScale"].value<double>() == 5.0);

		// A value where an owned table belongs must still render a parseable document.
		const auto blocked = RenderDocument(a_registry, toml::parse("[features.ScreenSpaceShadows]\nsettings = false\n"));
		CHECK(RenderDocument(a_registry, toml::parse(blocked)) == blocked);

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
		WriteFile(a_path, "[features.ImageBasedLighting.weather]\n\"0x1~Fallout4.esm\" = { __enabled = true, SkyIBLScale = 2.0 }\n");
		CHECK(InitializeAt(a_path, a_registry).error.empty());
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

		// The frame matches the formulas before Resolve, and Custom entered from a look gives the same frame.
		const pp::FrameInputs dusk{ .interior = false, .day = 0.3f };
		for (std::uint32_t look = 0; look < pp::kLooks.size(); ++look) {
			pp::Settings settings{};
			settings.look = look;
			settings.nightExposureOffset = 0.75f;
			pp::Normalize(settings);
			const auto frame = pp::Resolve(settings, dusk);
			CHECK(frame.compensationEV == pp::Exposure(settings) + 0.7f * settings.nightExposureOffset);
			CHECK(frame.values.contrast == settings.contrast * pp::kLooks[look].contrast);
			CHECK(frame.values.meteringLow == pp::Metering(settings)[0] && frame.values.meteringHigh == pp::Metering(settings)[1]);
			const auto custom = pp::Resolve(pp::EnterCustom(settings), dusk);
			CHECK(custom.values.look == pp::kCustomLook);
			CHECK(custom.compensationEV == frame.compensationEV && custom.darkestEV == frame.darkestEV);
			CHECK(custom.values.contrast == frame.values.contrast && custom.values.saturation == frame.values.saturation);
			CHECK(custom.values.tonemapper == frame.values.tonemapper && custom.values.bloomIntensity == frame.values.bloomIntensity);
			CHECK(custom.values.meteringLow == frame.values.meteringLow && custom.values.meteringHigh == frame.values.meteringHigh);
			CHECK(pp::CurveParameters(custom.values, custom.values.tonemapper) == pp::CurveParameters(frame.values, frame.values.tonemapper));
			CHECK(frame.grade.Neutral() && custom.grade.Neutral());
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
		CHECK(interior.compensationEV == pp::Exposure(pp::Settings{}) + pp::Settings{}.interiorExposureOffset && interior.nightTint == 0.0f);

		// White balance: 6500 K without tint is D65 within upstream's tolerance; warmer sources are not; a positive tint
		// moves the source toward green (higher y).
		CHECK(pp::NearD65(pp::WhiteBalanceSource(6500.0f, 0.0f)));
		CHECK(!pp::NearD65(pp::WhiteBalanceSource(3200.0f, 0.0f)) && !pp::NearD65(pp::WhiteBalanceSource(6500.0f, 0.5f)));
		CHECK(pp::WhiteBalanceSource(6500.0f, 0.5f)[1] > pp::WhiteBalanceSource(6500.0f, 0.0f)[1]);
		CHECK(pp::WhiteBalanceSource(3200.0f, 0.0f)[0] > pp::WhiteBalanceSource(6500.0f, 0.0f)[0]);
	}

	void TestInvalidDocument(const Registry& a_registry, const std::filesystem::path& a_path)
	{
		const std::string invalid = "[features.ScreenSpaceShadows\nload = true\n";
		WriteFile(a_path, invalid);
		const auto loaded = InitializeAt(a_path, a_registry);
		CHECK(loaded.status == FileLoadStatus::kParseError);
		CHECK(!ParseActivation(*loaded.root["features"]["ScreenSpaceShadows"].as_table()).load);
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
			CHECK(commit(binding, "enable_local_shadows = true\nlocal_shadow_filter_scale = 1.5\n", Scope::kImmediate, Persist::kNow));
			CHECK(binding.Get().enableLocalShadows && binding.Get().localShadowFilterScale == 1.5f);
			const auto table = LoadFile(a_path).table;
			const auto stored = table["features"];
			CHECK(stored["LightLimitFix"]["settings"]["enable_local_shadows"].value<bool>() == true);
			CHECK(stored["LightLimitFix"]["settings"]["local_shadow_filter_scale"].value<double>() == 1.5);
			CHECK(stored["LightLimitFix"]["settings"]["local_shadow_slots"].value<std::int64_t>() == 32);
			CHECK(stored["Upscaling"]["settings"]["quality_mode"].value<std::int64_t>() == 3);
		}
		{
			Binding binding;
			open(binding, "");
			CHECK(commit(binding, "derive_unauthored_lights = true\n", Scope::kAll, Persist::kNow));
			CHECK(!binding.Get().deriveUnauthoredLights);
			CHECK(binding.RestartPending().size() == 1);
			CHECK(LoadFile(a_path).table["features"]["LightLimitFix"]["settings"]["derive_unauthored_lights"].value<bool>() == true);
		}
		{
			Binding binding;
			open(binding, "");
			WriteFile(a_path, "[features.LightLimitFix.settings]\nderive_unauthored_lights = true\n");
			const auto before = ReadFile(a_path);
			const auto stored = toml::parse(before);
			binding.ReloadNext(stored["features"]["LightLimitFix"].as_table());
			CHECK(ReadFile(a_path) == before);
			CHECK(binding.RestartPending().size() == 1);
		}
		{
			Binding binding({ .finalize = [](const llf::Settings& a_previous) {
				if (!a_previous.enableLocalShadows)
					throw std::runtime_error("Effect finalization failed");
			} });
			open(binding, "");
			const auto before = ReadFile(a_path);
			try {
				(void)commit(binding, "enable_local_shadows = true\nderive_unauthored_lights = true\n", Scope::kAll, Persist::kNow);
				CHECK(false);
			} catch (const std::runtime_error&) {
				CHECK(!binding.Get().enableLocalShadows);
				CHECK(binding.RestartPending().empty());
				CHECK(ReadFile(a_path) == before);
			}
		}
	}

	void TestLightAuthoring()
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
		TestLightAuthoring();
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
