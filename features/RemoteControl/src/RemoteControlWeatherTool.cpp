#include "RemoteControlTools.h"

#include "Feature.h"
#include "Settings/SettingsJson.h"
#include "World/EditorIDs.h"
#include "World/GameTime.h"
#include "World/Sky.h"
#include "World/Weather.h"
#include "World/Weather/Core.h"
#include "World/WeatherControl.h"
#include "World/WeatherProfiles.h"

#include "RE/I/ImageSpaceManager.h"
#include "RE/T/TESForm.h"
#include "RE/T/TESWeather.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <format>
#include <functional>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cs::features::remote_control
{
	namespace
	{
		char Lower(char a_char)
		{
			return static_cast<char>(std::tolower(static_cast<unsigned char>(a_char)));
		}

		bool EqualsIgnoreCase(std::string_view a_left, std::string_view a_right)
		{
			return std::ranges::equal(a_left, a_right, [](char a_l, char a_r) { return Lower(a_l) == Lower(a_r); });
		}

		bool ContainsIgnoreCase(std::string_view a_text, std::string_view a_part)
		{
			return !std::ranges::search(a_text, a_part, [](char a_l, char a_r) { return Lower(a_l) == Lower(a_r); }).empty();
		}

		// The loaded weathers, built on first use as the Weather page builds them.
		std::span<RE::TESWeather* const> AllWeathers()
		{
			if (engine::GetAllWeathers().empty())
				engine::LoadWeatherList();
			return engine::GetAllWeathers();
		}

		// A weather key ("0x1c8556~fallout4.esm"), a form ID as the console takes it ("001C8556") or an editor ID.
		RE::TESWeather* Lookup(std::string_view a_name)
		{
			if (a_name.contains('~'))
				return weather::FindWeather(a_name);
			auto hex = a_name;
			if (hex.starts_with("0x") || hex.starts_with("0X"))
				hex.remove_prefix(2);
			std::uint32_t id = 0;
			const auto [end, error] = std::from_chars(hex.data(), hex.data() + hex.size(), id, 16);
			if (!hex.empty() && error == std::errc{} && end == hex.data() + hex.size()) {
				if (auto* found = RE::TESForm::GetFormByID<RE::TESWeather>(id))
					return found;
			}
			for (auto* candidate : AllWeathers()) {
				if (EqualsIgnoreCase(engine::GetEditorID(candidate), a_name))
					return candidate;
			}
			return nullptr;
		}

		Json WeatherJson(const RE::TESWeather* a_weather)
		{
			const auto traits = weather::TraitsOf(a_weather);
			if (!traits)
				return nullptr;
			auto levels = Json::array();
			for (const auto& level : traits->resolved.levels)
				levels.push_back(level.identity);
			return {
				{ "key", traits->key },
				{ "description", traits->description },
				{ "editorId", std::string(engine::GetEditorID(a_weather)) },
				{ "formId", std::format("{:08X}", a_weather->GetFormID()) },
				{ "flags", traits->flags },
				{ "covered", traits->covered },
				{ "tinted", traits->tinted },
				{ "template", traits->resolved.templateName },
				{ "templateOrigin", traits->resolved.templateOrigin },
				{ "inferred", traits->inference.templateName },
				{ "inferredReason", traits->inference.reason },
				{ "levels", std::move(levels) },
			};
		}

		Json StopJson(const weather::ReviewStop& a_stop, std::size_t a_index)
		{
			return { { "index", a_index }, { "label", a_stop.label }, { "weather", a_stop.weather }, { "hour", a_stop.hour }, { "pack", a_stop.pack }, { "loaded", weather::FindWeather(a_stop.weather) != nullptr } };
		}

		Json ReviewJson(const weather::Catalog& a_catalog)
		{
			auto stops = Json::array();
			for (std::size_t i = 0; i < a_catalog.Review().size(); ++i)
				stops.push_back(StopJson(a_catalog.Review()[i], i));
			return stops;
		}

		Json CatalogJson(const weather::Catalog& a_catalog)
		{
			auto packs = Json::array();
			for (const auto& pack : a_catalog.Packs())
				packs.push_back(pack);
			auto skipped = Json::array();
			for (const auto& pack : a_catalog.Skipped())
				skipped.push_back({ { "name", pack.name }, { "missing", pack.missing } });
			auto warnings = Json::array();
			for (const auto& warning : weather::PackWarnings())
				warnings.push_back(warning);
			return {
				{ "packs", std::move(packs) },
				{ "skipped", std::move(skipped) },
				{ "templates", a_catalog.TemplateNames().size() },
				{ "weathers", a_catalog.Weathers().size() },
				{ "review", a_catalog.Review().size() },
				{ "generation", a_catalog.Generation() },
				{ "warnings", std::move(warnings) },
			};
		}

		template <class T>
		Json Optional(const std::optional<T>& a_value)
		{
			return a_value ? Json(*a_value) : Json(nullptr);
		}

		std::string HexColor(std::uint32_t a_packed)
		{
			return std::format("#{:02x}{:02x}{:02x}", a_packed & 0xFF, (a_packed >> 8) & 0xFF, (a_packed >> 16) & 0xFF);
		}

		// The engine's color times this frame, its sunlight against the clear sky's, and the raw sunlight blend.
		Json DaylightJson(const weather::Daylight& a_daylight)
		{
			Json result{ { "times", Json::array() }, { "ambiguous", a_daylight.phase.ambiguous }, { "sunlight", a_daylight.sunlight },
				{ "clear", a_daylight.clear ? Json(engine::WeatherKey(a_daylight.clear)) : Json(nullptr) }, { "clearFromPacks", a_daylight.clearFromPacks },
				{ "clearSunlight", a_daylight.clearSunlight },
				{ "sunlightColor", Json::array({ a_daylight.sunlightColor.r, a_daylight.sunlightColor.g, a_daylight.sunlightColor.b }) },
				{ "clearSunlightColor", Json::array({ a_daylight.clearSunlightColor.r, a_daylight.clearSunlightColor.g, a_daylight.clearSunlightColor.b }) },
				{ "daySunlight", a_daylight.daySunlight }, { "clearDaySunlight", a_daylight.clearDaySunlight }, { "clearNightSunlight", a_daylight.clearNightSunlight }, { "dayRatio", a_daylight.DayRatio() },
				{ "sunlightBlend", nullptr } };
			for (std::size_t k = 0; k < 2; ++k) {
				if (a_daylight.phase.times[k] != weather::kNoTime)
					result["times"].push_back({ { "time", std::string(weather::TimeName(a_daylight.phase.times[k])) }, { "index", a_daylight.phase.times[k] }, { "weight", a_daylight.phase.weights[k] } });
			}
			if (const auto blend = weather::LastColorBlend(RE::TESWeather::kSunlight)) {
				Json colors = Json::array();
				Json weights = Json::array();
				for (std::size_t i = 0; i < 4; ++i) {
					colors.push_back(HexColor(blend->colors[i]));
					weights.push_back(blend->weights[i]);
				}
				result["sunlightBlend"] = { { "colors", colors }, { "weights", weights } };
			}
			return result;
		}

		Json ImageSpaceBaseJson(const RE::ImageSpaceBaseData& a_data)
		{
			const auto& hdr = a_data.hdrData;
			return { { "cinematic", { { "saturation", a_data.cinematicData.saturation }, { "brightness", a_data.cinematicData.brightness }, { "contrast", a_data.cinematicData.contrast } } },
				{ "tint", { { "amount", a_data.tintData.amount }, { "color", Json::array({ a_data.tintData.color.red, a_data.tintData.color.green, a_data.tintData.color.blue }) } } },
				{ "hdr", { { "eyeAdaptSpeed", hdr.eyeAdaptSpeed }, { "tonemapE", hdr.tonemapE }, { "bloomThreshold", hdr.bloomThreshold }, { "bloomScale", hdr.bloomScale },
							 { "autoExposureMax", hdr.autoExposureMax }, { "autoExposureMin", hdr.autoExposureMin }, { "sunlightScale", hdr.sunlightScale }, { "skyScale", hdr.skyScale },
							 { "middleGray", hdr.middleGray } } } };
		}

		// The game's imagespace this frame as the ImageSpaceManager holds it: the base the weather, the time of day and the
		// cell give (and the override and underwater bases, null when unset), and the values after the modifiers (VATS,
		// damage, drugs) with the modifiers' own fade, blurs and highest tint and fade.
		// The LUT slots in use: {file, weight} where a slot names a file or carries weight.
		Json ImageSpaceLutJson(const RE::ImageSpaceLUTData& a_data)
		{
			auto slots = Json::array();
			for (int i = 0; i < 4; ++i) {
				const char* file = a_data.filename[i].c_str();
				if ((file && *file) || a_data.weight[i] != 0.0f)
					slots.push_back({ { "file", file ? file : "" }, { "weight", a_data.weight[i] }, { "texture", a_data.texture[i] != nullptr } });
			}
			return slots;
		}

		Json ImageSpaceJson()
		{
			const auto* manager = RE::ImageSpaceManager::GetSingleton();
			if (!manager)
				return nullptr;
			const auto& current = manager->currentEOFData;
			const auto& mod = current.modData;
			return { { "base", manager->baseData ? ImageSpaceBaseJson(*manager->baseData) : Json(nullptr) },
				{ "overrideBase", manager->overRideBaseData ? ImageSpaceBaseJson(*manager->overRideBaseData) : Json(nullptr) },
				{ "underwaterBase", manager->underwaterBaseData ? ImageSpaceBaseJson(*manager->underwaterBaseData) : Json(nullptr) },
				{ "current", ImageSpaceBaseJson(current.baseData) },
				{ "fade", Json::array({ mod.fadeAmount, mod.fadeR, mod.fadeG, mod.fadeB }) },
				{ "blurRadius", mod.blurRadius },
				{ "doubleVision", mod.doubleVisionStrength },
				{ "radialBlur", mod.radiusBlurStrength },
				{ "highestTint", current.highestTintAmount },
				{ "highestFade", current.highestFadeAmount },
				{ "lut", ImageSpaceLutJson(manager->lutData) },
				{ "overrideLut", manager->overrideLUTData ? ImageSpaceLutJson(*manager->overrideLUTData) : Json(nullptr) } };
		}

		const char* BoltKindName(weather::lightning::BoltKind a_kind) noexcept
		{
			switch (a_kind) {
			case weather::lightning::BoltKind::kCloudToGround:
				return "cg";
			case weather::lightning::BoltKind::kCloudCrawler:
				return "ic";
			default:
				return "sheet";
			}
		}

		Json DynamicJson(const weather::DynamicState& a_dyn)
		{
			return {
				{ "lightning", { { "active", a_dyn.lightningActive },
								   { "override", a_dyn.lightningOverride },
								   { "strikeId", a_dyn.lightningStrikeId },
								   { "seed", a_dyn.lightningSeed },
								   { "boltKind", BoltKindName(a_dyn.lightningBoltKind) },
								   { "relKm", Json::array({ a_dyn.lightningRelKm[0], a_dyn.lightningRelKm[1], a_dyn.lightningRelKm[2] }) },
								   { "radiusKm", a_dyn.lightningRadiusKm },
								   { "color", Json::array({ a_dyn.lightningColor[0], a_dyn.lightningColor[1], a_dyn.lightningColor[2] }) },
								   { "pulse", a_dyn.lightningPulse },
								   { "branchPulse", a_dyn.lightningBranchPulse },
								   { "leaderProgress", a_dyn.lightningLeaderProgress } } },
				{ "wind", { { "effectiveSpeed", a_dyn.effectiveWindSpeed },
							  { "effectiveDirection", a_dyn.effectiveWindDirection },
							  { "velX", a_dyn.windVelX },
							  { "velY", a_dyn.windVelY },
							  { "gustFactor", a_dyn.gustFactor } } },
				{ "rainIntensity", a_dyn.rainIntensity },
				{ "wetness", a_dyn.wetness },
				{ "puddleWetness", a_dyn.puddleWetness },
				{ "rainRippleRate", a_dyn.rainRippleRate }
			};
		}

		Json StateJson()
		{
			const auto moment = weather::Current();
			const auto dynamic = weather::CurrentDynamicState();
			const auto* locked = engine::GetLockedWeather();
			Json result{
				{ "current", WeatherJson(moment.current) },
				{ "previous", WeatherJson(moment.previous) },
				{ "engineLast", moment.last ? Json(engine::WeatherKey(moment.last)) : Json(nullptr) },
				{ "pct", moment.pct },
				{ "transitioning", moment.pct < 1.0f },
				{ "skyHour", moment.hour },
				{ "gameHour", Optional(engine::GetGameHour()) },
				{ "timePaused", engine::IsGameTimePaused() },
				{ "timeScale", Optional(engine::GetTimeScale()) },
				{ "locked", locked ? Json(engine::WeatherKey(locked)) : Json(nullptr) },
				{ "fullSky", moment.fullSky },
				{ "interior", moment.interior },
				{ "skySaturation", moment.skySaturation },
				{ "flash", moment.flash },
				{ "dynamic", DynamicJson(dynamic) },
				{ "daylight", DaylightJson(moment.daylight) },
				{ "sunLight", nullptr },
				{ "climate", nullptr },
				{ "catalog", CatalogJson(*weather::GetCatalog()) },
				{ "imageSpace", ImageSpaceJson() },
			};
			if (engine::SunLightRaw raw; engine::TryGetSunLightRaw(raw))
				result["sunLight"] = { { "diffuse", Json::array({ raw.diffuse.x, raw.diffuse.y, raw.diffuse.z }) }, { "dimmer", raw.dimmer }, { "hdrScale", raw.hdrScale } };
			if (moment.climate)
				result["climate"] = { { "sunriseBegin", moment.sunriseBegin }, { "sunriseEnd", moment.sunriseEnd }, { "sunsetBegin", moment.sunsetBegin }, { "sunsetEnd", moment.sunsetEnd } };
			return result;
		}

		Json ListJson(const std::string& a_filter)
		{
			const auto catalog = weather::GetCatalog();
			std::set<std::string, std::less<>> listed;
			for (const auto& [key, inherit] : catalog->Weathers())
				listed.insert(key);
			auto weathers = Json::array();
			for (auto* candidate : AllWeathers()) {
				const auto traits = weather::TraitsOf(candidate);
				if (!traits || (!a_filter.empty() && !ContainsIgnoreCase(traits->description, a_filter)))
					continue;
				weathers.push_back({ { "key", traits->key },
					{ "description", traits->description },
					{ "formId", std::format("{:08X}", candidate->GetFormID()) },
					{ "flags", traits->flags },
					{ "template", traits->resolved.templateName },
					{ "inferred", traits->inference.templateName },
					{ "listed", listed.contains(traits->key) } });
			}
			auto templates = Json::array();
			for (const auto& name : catalog->TemplateNames())
				templates.push_back(name);
			return { { "weathers", std::move(weathers) }, { "templates", std::move(templates) }, { "review", ReviewJson(*catalog) } };
		}

		std::optional<bool> OptionalBool(const Json& a_args, const char* a_name)
		{
			const auto found = a_args.find(a_name);
			if (found == a_args.end() || found->is_null())
				return std::nullopt;
			if (!found->is_boolean())
				throw std::invalid_argument(std::format("{} must be a boolean", a_name));
			return found->get<bool>();
		}

		Json Set(const Json& a_args)
		{
			const auto name = a_args.value("weather", std::string{});
			if (name.empty())
				return Error("set needs weather: a key (0x1c8556~fallout4.esm), a form ID (001C8556) or an editor ID");
			const bool instant = OptionalBool(a_args, "instant").value_or(true);
			const bool lock = OptionalBool(a_args, "lock").value_or(true);
			return OnFrame([name, instant, lock]() -> Json {
				auto* weather = Lookup(name);
				if (!weather)
					return Error("no loaded weather by that name", { { "weather", name } });
				if (!lock)
					engine::UnlockWeather();
				engine::ApplyWeather(weather, instant);
				if (lock)
					engine::LockWeather(weather);
				return { { "applied", WeatherJson(weather) }, { "instant", instant }, { "locked", lock } };
			});
		}

		Json Time(const Json& a_args)
		{
			std::optional<float> hour;
			if (const auto found = a_args.find("hour"); found != a_args.end() && !found->is_null()) {
				if (!found->is_number())
					return Error("hour must be a number of hours, 0 to 24");
				hour = found->get<float>();
				if (!(*hour >= 0.0f && *hour <= 24.0f))
					return Error("hour must be between 0 and 24", { { "hour", *hour } });
			}
			const auto pause = OptionalBool(a_args, "pause");
			if (!hour && !pause)
				return Error("time needs hour (0 to 24), pause (boolean) or both");
			return OnFrame([hour, pause]() -> Json {
				if (pause && *pause && !engine::IsGameTimePaused())
					engine::PauseGameTime();
				else if (pause && !*pause)
					engine::ResumeGameTime();  // also a zero timescale set from the console
				if (hour)
					engine::SetGameHour(*hour);
				return { { "gameHour", Optional(engine::GetGameHour()) }, { "timePaused", engine::IsGameTimePaused() } };
			});
		}

		Json Review(const Json& a_args)
		{
			std::optional<std::size_t> index;
			if (const auto found = a_args.find("index"); found != a_args.end() && !found->is_null()) {
				if (!found->is_number_unsigned())
					return Error("index must be a stop's 0-based index");
				index = found->get<std::size_t>();
			}
			const auto label = a_args.value("label", std::string{});
			return OnFrame([index, label]() -> Json {
				const auto catalog = weather::GetCatalog();
				const auto stops = catalog->Review();
				if (!index && label.empty())
					return { { "review", ReviewJson(*catalog) } };
				std::size_t at = stops.size();
				if (index)
					at = *index < stops.size() ? *index : stops.size();
				else
					at = static_cast<std::size_t>(std::ranges::find_if(stops, [&](const weather::ReviewStop& a_stop) { return EqualsIgnoreCase(a_stop.label, label); }) - stops.begin());
				if (at >= stops.size())
					return Error("no review stop by that index or label", { { "stops", stops.size() } });
				const auto& stop = stops[at];
				auto* weather = weather::FindWeather(stop.weather);
				if (!weather)
					return Error("the stop's weather is not loaded", { { "stop", StopJson(stop, at) } });
				weather::ShowForReview(weather, stop.hour);
				return { { "stop", StopJson(stop, at) }, { "applied", WeatherJson(weather) } };
			});
		}

		// ---- Your per-weather overrides by block (W2 step 6), the blocks the Weather page edits.

		// A block your overrides of a weather (or "@template") go into: the weather core's description, then each feature's.
		struct OverrideBlock
		{
			std::string name;  // "description", or the feature's short name
			weather::Profiles* profiles = nullptr;
			std::function<feature_config::WriteResult()> save;
			const Feature* feature = nullptr;  // null for the description
		};

		std::vector<OverrideBlock> OverrideBlocks()
		{
			std::vector<OverrideBlock> blocks;
			blocks.push_back({ .name = "description", .profiles = &weather::GetDescriptionBlock(), .save = [] { return weather::SaveDescription(); } });
			for (auto* feature : FeatureManager::Get().GetAll()) {
				auto* profiles = feature->GetWeatherProfiles();
				if (!profiles)
					continue;
				const std::string configKey(feature->GetConfigKey());
				blocks.push_back({ .name = std::string(feature->GetName()), .profiles = profiles, .save = [configKey, profiles] { return weather::Save(configKey, *profiles); }, .feature = feature });
			}
			return blocks;
		}

		Json BlockNames()
		{
			auto names = Json::array();
			for (const auto& block : OverrideBlocks())
				names.push_back(block.name);
			return names;
		}

		// One block by name (case ignored), or all of them for an empty name.
		std::vector<OverrideBlock> SelectBlocks(const std::string& a_name, std::string& a_error)
		{
			auto blocks = OverrideBlocks();
			if (a_name.empty())
				return blocks;
			for (auto& block : blocks) {
				if (EqualsIgnoreCase(block.name, a_name))
					return { std::move(block) };
			}
			a_error = "no block by that name";
			return {};
		}

		// The identity an override is kept under: "@template" for a template the packs define, else a loaded weather's key
		// ("current": the current weather's); empty with a_error when there is none.
		std::string OverrideIdentity(std::string_view a_name, std::string& a_error)
		{
			if (a_name.starts_with('@')) {
				if (weather::GetCatalog()->HasTemplate(a_name.substr(1)))
					return std::string(a_name);
				a_error = "no template by that name (list shows them)";
				return {};
			}
			const RE::TESWeather* found = EqualsIgnoreCase(a_name, "current") ? weather::Current().current : Lookup(a_name);
			if (!found) {
				a_error = "no loaded weather by that name";
				return {};
			}
			return engine::WeatherKey(found);
		}

		// An origin's value (TOML, as the settings file writes it) as JSON; the text itself when it does not parse.
		Json OriginValue(const std::string& a_value)
		{
			try {
				const auto parsed = settings::TomlToJson(toml::parse("v = " + a_value));
				if (const auto found = parsed.find("v"); found != parsed.end())
					return *found;
			} catch (const std::exception&) {
			}
			return a_value;
		}

		// One block's view of an identity: your override (null without one), whether it is active, and every variable's
		// value with its source: your override, a data pack's layer (its pack and the layer, "@template" or the weather), or
		// below them the feature's settings (the defaults for the description).
		Json BlockJson(const OverrideBlock& a_block, const std::string& a_identity)
		{
			const auto variables = a_block.profiles->Variables();
			const auto stored = a_block.profiles->Get(a_identity);
			const toml::table base = a_block.profiles->Base(a_identity).value_or(a_block.feature ? FeatureManager::Get().SnapshotLiveSettings(*a_block.feature).value_or(toml::table{}) : settings::DefaultValues(variables));
			const auto baseJson = settings::TomlToJson(base);
			const auto origins = a_block.profiles->Origins(a_identity);
			Json values = Json::object();
			for (const auto& field : variables) {
				const auto origin = std::ranges::find(origins, field.key, &weather::Origin::key);
				if (origin != origins.end()) {
					values[field.key] = { { "value", OriginValue(origin->value) }, { "source", origin->pack == weather::kRecordOrigin ? "record" : origin->pack.empty() ? "override" :
																																										  "pack" },
						{ "layer", origin->identity }, { "pack", origin->pack } };
				} else {
					const auto found = baseJson.find(field.key);
					values[field.key] = { { "value", found != baseJson.end() ? *found : Json(nullptr) }, { "source", a_block.feature ? "settings" : "default" } };
				}
			}
			return { { "block", a_block.name }, { "override", stored ? settings::TomlToJson(*stored) : Json(nullptr) }, { "active", a_block.profiles->IsActive(a_identity) }, { "values", std::move(values) } };
		}

		Json SavedJson(const OverrideBlock& a_block, Json a_result)
		{
			const auto saved = a_block.save();
			a_result["saved"] = saved.success;
			if (!saved)
				a_result["saveError"] = saved.error;
			return a_result;
		}

		Json OverrideGet(const Json& a_args)
		{
			const auto name = a_args.value("weather", std::string{ "current" });
			const auto blockName = a_args.value("block", std::string{});
			return OnFrame([name, blockName]() -> Json {
				std::string error;
				const auto identity = OverrideIdentity(name, error);
				if (identity.empty())
					return Error(error, { { "weather", name } });
				const auto blocks = SelectBlocks(blockName, error);
				if (blocks.empty())
					return Error(error, { { "block", blockName }, { "blocks", BlockNames() } });
				auto result = Json::array();
				for (const auto& block : blocks)
					result.push_back(BlockJson(block, identity));
				return { { "identity", identity }, { "blocks", std::move(result) } };
			});
		}

		Json OverrideSet(const Json& a_args)
		{
			const auto name = a_args.value("weather", std::string{});
			const auto blockName = a_args.value("block", std::string{});
			if (name.empty() || blockName.empty())
				return Error("override needs weather (a key, a form ID, an editor ID, \"current\" or \"@template\") and block", { { "blocks", BlockNames() } });
			const auto values = a_args.find("values");
			if (values == a_args.end() || !values->is_object() || values->empty())
				return Error("override needs values: an object of variable names and values");
			auto converted = settings::JsonToToml(*values);
			if (!converted)
				return Error(converted.error());
			const bool enabled = OptionalBool(a_args, "enabled").value_or(true);
			const bool save = OptionalBool(a_args, "save").value_or(false);
			return OnFrame([name, blockName, table = std::move(*converted), enabled, save]() -> Json {
				std::string error;
				const auto identity = OverrideIdentity(name, error);
				if (identity.empty())
					return Error(error, { { "weather", name } });
				const auto blocks = SelectBlocks(blockName, error);
				if (blocks.empty())
					return Error(error, { { "block", blockName }, { "blocks", BlockNames() } });
				const auto& block = blocks.front();
				// Onto your override as it is: the values given replace theirs, the others stay.
				toml::table profile = block.profiles->Get(identity).value_or(toml::table{});
				for (const auto& [key, node] : table)
					profile.insert_or_assign(key, node);
				profile.insert_or_assign(weather::kEnabledKey, enabled);
				if (!block.profiles->Set(identity, &profile, error))
					return Error(error, { { "block", block.name } });
				auto result = BlockJson(block, identity);
				result["identity"] = identity;
				return save ? SavedJson(block, std::move(result)) : result;
			});
		}

		Json OverrideClear(const Json& a_args)
		{
			const auto name = a_args.value("weather", std::string{});
			if (name.empty())
				return Error("clear needs weather (a key, a form ID, an editor ID, \"current\" or \"@template\"); block and variables are optional");
			const auto blockName = a_args.value("block", std::string{});
			std::vector<std::string> names;
			if (const auto found = a_args.find("variables"); found != a_args.end() && !found->is_null()) {
				if (!found->is_array())
					return Error("variables must be an array of variable names");
				for (const auto& entry : *found) {
					if (!entry.is_string())
						return Error("variables must be an array of variable names");
					names.push_back(entry.get<std::string>());
				}
			}
			const bool save = OptionalBool(a_args, "save").value_or(false);
			return OnFrame([name, blockName, names, save]() -> Json {
				std::string error;
				const auto identity = OverrideIdentity(name, error);
				if (identity.empty())
					return Error(error, { { "weather", name } });
				const auto blocks = SelectBlocks(blockName, error);
				if (blocks.empty())
					return Error(error, { { "block", blockName }, { "blocks", BlockNames() } });
				auto cleared = Json::array();
				for (const auto& block : blocks) {
					auto profile = block.profiles->Get(identity);
					if (!profile)
						continue;
					// Some variables: the override stays while it sets any other; all of them: it goes.
					bool keep = false;
					if (!names.empty()) {
						for (const auto& variable : names)
							profile->erase(variable);
						for (const auto& [key, node] : *profile) {
							(void)node;
							keep = keep || key.str() != weather::kEnabledKey;
						}
					}
					if (!block.profiles->Set(identity, keep ? &*profile : nullptr, error))
						return Error(error, { { "block", block.name } });
					Json entry{ { "block", block.name }, { "removed", keep ? "variables" : "override" } };
					cleared.push_back(save ? SavedJson(block, std::move(entry)) : entry);
				}
				return { { "identity", identity }, { "cleared", std::move(cleared) } };
			});
		}

		Json Lightning(const Json& a_args)
		{
			const bool clear = OptionalBool(a_args, "clear").value_or(false);
			if (clear) {
				return OnFrame([]() -> Json {
					weather::ClearTestLightning();
					return { { "cleared", true }, { "dynamic", DynamicJson(weather::CurrentDynamicState()) } };
				});
			}
			const float azimuth = a_args.value("azimuth", 0.0f);
			const float distance = a_args.value("distance", 3.5f);
			const float height = a_args.value("height", 0.45f);
			const float hold = a_args.value("hold", 0.0f);
			const float radius = a_args.value("radius", 0.0f);
			const bool relative = OptionalBool(a_args, "relative").value_or(true);
			const auto boltName = a_args.value("bolt", std::string{ "cg" });
			const auto boltKind = boltName == "sheet" || boltName == "none" ? weather::lightning::BoltKind::kSheet :
			                      boltName == "ic" || boltName == "crawler" ? weather::lightning::BoltKind::kCloudCrawler :
			                                                                  weather::lightning::BoltKind::kCloudToGround;
			const std::uint32_t seed = a_args.value("seed", 0u);
			return OnFrame([azimuth, distance, height, hold, radius, relative, boltKind, seed]() -> Json {
				weather::TriggerTestLightning(azimuth, distance, height, hold, radius, relative, boltKind, seed);
				return { { "triggered", true }, { "azimuth", azimuth }, { "distance", distance }, { "height", height }, { "hold", hold },
					{ "radius", radius }, { "relative", relative }, { "bolt", BoltKindName(boltKind) }, { "seed", seed },
					{ "dynamic", DynamicJson(weather::CurrentDynamicState()) } };
			});
		}

		Json Wetness(const Json& a_args)
		{
			const bool clear = OptionalBool(a_args, "clear").value_or(false);
			if (clear) {
				return OnFrame([]() -> Json {
					weather::ClearWetnessOverride();
					return { { "cleared", true }, { "dynamic", DynamicJson(weather::CurrentDynamicState()) } };
				});
			}
			const float wetness = a_args.value("wetness", 1.0f);
			const float puddleWetness = a_args.value("puddleWetness", wetness * 0.8f);
			const float rainRippleRate = a_args.value("rainRippleRate", wetness);
			return OnFrame([wetness, puddleWetness, rainRippleRate]() -> Json {
				weather::SetWetnessOverride(wetness, puddleWetness, rainRippleRate);
				return { { "override", true }, { "dynamic", DynamicJson(weather::CurrentDynamicState()) } };
			});
		}

		Json Bridge(const Json& a_args)
		{
			const bool clear = OptionalBool(a_args, "clear").value_or(false);
			if (clear) {
				return OnFrame([]() -> Json {
					weather::ClearExteriorBridgeOverride();
					const auto b = weather::ExteriorBridge();
					return { { "cleared", true }, { "valid", b.valid }, { "weather", WeatherJson(b.current) } };
				});
			}
			const auto name = a_args.value("weather", std::string{});
			if (name.empty()) {
				return OnFrame([]() -> Json {
					const auto b = weather::ExteriorBridge();
					return { { "valid", b.valid }, { "fromExterior", b.fromExterior }, { "hour", b.hour },
						{ "weather", WeatherJson(b.current) }, { "keepLayersShare", b.keepLayersShare },
						{ "thunderFreq", b.thunderFreq }, { "rainIntensity", b.rainIntensity } };
				});
			}
			return OnFrame([name]() -> Json {
				auto* w = Lookup(name);
				if (!w)
					return Error("unknown weather", { { "weather", name } });
				weather::SetExteriorBridgeOverride(w);
				const auto b = weather::ExteriorBridge();
				return { { "override", true }, { "valid", b.valid }, { "weather", WeatherJson(b.current) },
					{ "keepLayersShare", b.keepLayersShare }, { "thunderFreq", b.thunderFreq } };
			});
		}

		Json Handle(const Json& a_args)
		{
			const auto action = a_args.value("action", std::string{ "state" });
			if (action == "state")
				return OnFrame([] { return StateJson(); });
			if (action == "list")
				return OnFrame([filter = a_args.value("filter", std::string{})] { return ListJson(filter); });
			if (action == "set")
				return Set(a_args);
			if (action == "unlock")
				return OnFrame([]() -> Json { engine::UnlockWeather(); return { { "locked", nullptr } }; });
			if (action == "reset")
				return OnFrame([]() -> Json { engine::UnlockWeather(); engine::ResetWeather(); return { { "locked", nullptr }, { "reset", true } }; });
			if (action == "time")
				return Time(a_args);
			if (action == "review")
				return Review(a_args);
			if (action == "reload")
				return OnFrame([]() -> Json { weather::LoadPacks(); return { { "catalog", CatalogJson(*weather::GetCatalog()) } }; });
			if (action == "get")
				return OverrideGet(a_args);
			if (action == "override")
				return OverrideSet(a_args);
			if (action == "clear")
				return OverrideClear(a_args);
			if (action == "lightning")
				return Lightning(a_args);
			if (action == "wetness")
				return Wetness(a_args);
			if (action == "bridge")
				return Bridge(a_args);
			return Error("unknown action (state|list|set|unlock|reset|time|review|reload|get|override|clear|lightning|wetness|bridge)", { { "action", action } });
		}
	}

	const Tool kWeatherTool{
		"communityshaders.weather",
		R"({"description":"The weather and the time of day for reviews and surveys, through the weather core (data packs in Data/F4SE/Plugins/FO4CommunityShaders/Weather). Action-dispatched; every action runs at the frame boundary, and a change reaches the renderers on the following frames, so poll state to see it. state (default): includes current, previous, pct, skyHour, gameHour, flash, dynamic (lightning, wind gusts, rainIntensity, wetness, puddleWetness, rainRippleRate), daylight, sunLight, climate, catalog, imageSpace. list, set, unlock, reset, time, review, reload, get, override, clear: per-weather controls and overrides. lightning: trigger or clear a deterministic thunderstorm strike (params clear, azimuth deg, distance km, height 0-1, hold pulse >0 for steady captures, radius km, relative bool, bolt cg|ic|sheet, seed uint). wetness: override or clear dynamic rain wetness state (params clear, wetness, puddleWetness, rainRippleRate).","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["state","list","set","unlock","reset","time","review","reload","get","override","clear","lightning","wetness","bridge"]},"weather":{"type":"string"},"instant":{"type":"boolean"},"lock":{"type":"boolean"},"hour":{"type":"number","minimum":0,"maximum":24},"pause":{"type":"boolean"},"index":{"type":"integer","minimum":0},"label":{"type":"string"},"filter":{"type":"string"},"block":{"type":"string"},"values":{"type":"object"},"enabled":{"type":"boolean"},"save":{"type":"boolean"},"variables":{"type":"array","items":{"type":"string"}},"clear":{"type":"boolean"},"azimuth":{"type":"number"},"distance":{"type":"number"},"height":{"type":"number"},"hold":{"type":"number"},"radius":{"type":"number"},"relative":{"type":"boolean"},"bolt":{"type":"string","enum":["cg","ic","sheet"]},"seed":{"type":"integer","minimum":0},"wetness":{"type":"number"},"puddleWetness":{"type":"number"},"rainRippleRate":{"type":"number"}}}})",
		&Handle
	};
}
