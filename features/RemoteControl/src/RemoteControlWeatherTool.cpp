#include "RemoteControlTools.h"

#include "World/EditorIDs.h"
#include "World/GameTime.h"
#include "World/Sky.h"
#include "World/Weather.h"
#include "World/Weather/Core.h"
#include "World/WeatherControl.h"

#include "RE/T/TESForm.h"
#include "RE/T/TESWeather.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <format>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>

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
				{ "foggy", traits->foggy },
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
			auto warnings = Json::array();
			for (const auto& warning : a_catalog.Warnings())
				warnings.push_back(warning);
			return {
				{ "packs", std::move(packs) },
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
				{ "clearSunlight", a_daylight.clearSunlight }, { "ratio", a_daylight.Ratio() }, { "linearRatio", a_daylight.LinearRatio() },
				{ "sunlightColor", Json::array({ a_daylight.sunlightColor.r, a_daylight.sunlightColor.g, a_daylight.sunlightColor.b }) },
				{ "clearSunlightColor", Json::array({ a_daylight.clearSunlightColor.r, a_daylight.clearSunlightColor.g, a_daylight.clearSunlightColor.b }) },
				{ "lowSunColor", Json::array({ a_daylight.lowSunColor.r, a_daylight.lowSunColor.g, a_daylight.lowSunColor.b }) },
				{ "clearLowSunColor", Json::array({ a_daylight.clearLowSunColor.r, a_daylight.clearLowSunColor.g, a_daylight.clearLowSunColor.b }) },
				{ "lowSunHdrScale", a_daylight.lowSunHdrScale },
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

		Json StateJson()
		{
			const auto moment = weather::Current();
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
				{ "daylight", DaylightJson(moment.daylight) },
				{ "sunLight", nullptr },
				{ "climate", nullptr },
				{ "catalog", CatalogJson(*weather::GetCatalog()) },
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
			return Error("unknown action (state|list|set|unlock|reset|time|review|reload)", { { "action", action } });
		}
	}

	const Tool kWeatherTool{
		"communityshaders.weather",
		R"({"description":"The weather and the time of day for reviews and surveys, through the weather core (data packs in Data/F4SE/Plugins/FO4CommunityShaders/Weather). Action-dispatched; every action runs at the frame boundary, and a change reaches the renderers on the following frames, so poll state to see it. state (default): {current, previous (the weather a transition comes from, held to its end), engineLast (the engine's lastWeather key), pct, transitioning, skyHour, gameHour, timePaused, timeScale, locked (key or null), fullSky, interior (the weather's layers do not apply), skySaturation, daylight:{times:[{time,index,weight}] (the engine's two weather color times; empty when not read), ambiguous, sunlight (luminance of the engine's sunlight color), clear (the clear-sky reference key), clearFromPacks, clearSunlight (its sunlight at the same times), ratio, linearRatio (the same as light, pow 2.2), sunlightColor and clearSunlightColor (gamma, as the engine blends them), lowSunColor and clearLowSunColor (the same at the low-sun time: early sunset after noon, late sunrise before), lowSunHdrScale (that time's imagespace HDR sunlight scale, 0 when unknown), sunlightBlend:{colors,weights} (the engine's last sunlight blend)}, sunLight:{diffuse (gamma, after Sky Sync), dimmer, hdrScale} or null, climate:{sunriseBegin,sunriseEnd,sunsetBegin,sunsetEnd} in hours or null, catalog:{packs,templates,weathers,review,generation,warnings}}; a weather is {key,description,editorId,formId,flags,covered,tinted,foggy,template,templateOrigin (a pack, "inferred" or "flags"),inferred (the inferrer's template from the record),inferredReason,levels} or null. list: every loaded weather {key,description,formId,flags,template,inferred,listed (a pack lists it)}, the template names and the review stops; optional filter matches the description (the key, and the editor ID where one is known). set: params weather (a key such as 0x1c8556~fallout4.esm, a form ID as the console takes it such as 001C8556, or an editor ID where one is known, as the description shows), instant (default true: no transition), lock (default true: held against the climate and scripts, after the transition when there is one; false also releases a lock) -> {applied, instant, locked}. unlock: releases the lock; the weather stays until the climate moves it. reset: releases the lock and returns to the climate's weather. time: params hour (0-24, sets the game hour) and/or pause (true stops game time, false lets it run) -> {gameHour, timePaused}. review: no params lists the stops (Review.toml); index (0-based) or label shows one as the Weather page's review sequence does (its weather at once and locked, time paused, its hour) -> {stop, applied}. reload: reads the packs again -> {catalog}.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["state","list","set","unlock","reset","time","review","reload"]},"weather":{"type":"string"},"instant":{"type":"boolean"},"lock":{"type":"boolean"},"hour":{"type":"number","minimum":0,"maximum":24},"pause":{"type":"boolean"},"index":{"type":"integer","minimum":0},"label":{"type":"string"},"filter":{"type":"string"}}}})",
		&Handle
	};
}
