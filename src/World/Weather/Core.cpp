#include "World/Weather/Core.h"

#include "Log.h"
#include "Render/Engine.h"
#include "World/EditorIDs.h"
#include "World/GameTime.h"
#include "World/Sky.h"
#include "World/Weather.h"
#include "World/Weather/Classify.h"
#include "World/Weather/Transition.h"
#include "World/WeatherControl.h"

#include "RE/S/Sky.h"
#include "RE/T/TESClimate.h"
#include "RE/T/TESDataHandler.h"
#include "RE/T/TESWeather.h"

#include <array>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>

namespace cs::weather
{
	namespace
	{
		constexpr auto kPackDirectory = "Data\\F4SE\\Plugins\\FO4CommunityShaders\\Weather";

		spdlog::logger* Logger()
		{
			static auto* logger = cs::log::Get("cs.weather");
			return logger;
		}

		struct State
		{
			std::mutex mutex;
			std::shared_ptr<const Catalog> catalog = std::make_shared<Catalog>();
			std::unordered_map<std::uint32_t, TraitsPtr> traits;
			TransitionTracker<const RE::TESWeather*> tracker;
			std::uint32_t frame = UINT32_MAX;
			Moment moment;
		};

		State& GetState()
		{
			static State state;
			return state;
		}

		std::uint8_t Flags(const RE::TESWeather& a_weather)
		{
			return static_cast<std::uint8_t>(a_weather.weatherData[static_cast<int>(RE::TESWeather::WeatherData::kFlags)]);
		}

		// The frame's description, so the block's transition state advances once per frame whoever reads it.
		struct DescriptionFrame
		{
			std::mutex mutex;
			std::uint32_t frame = UINT32_MAX;
			Description value{};
		};

		DescriptionFrame& GetDescriptionFrame()
		{
			static DescriptionFrame frame;
			return frame;
		}
	}

	DescriptionBlock& GetDescriptionBlock()
	{
		static DescriptionBlock block{ "description", kDescriptionSchema, kDescriptionVariables };
		static const bool attached = [] {
			Attach(block, std::function<Description()>([] { return Description{}; }));
			return true;
		}();
		static_cast<void>(attached);
		return block;
	}

	void ConfigureDescription(const toml::table& a_root)
	{
		const auto* weather = a_root["weather"].as_table();
		const toml::node* edits = weather ? weather->get("description") : nullptr;
		auto& block = GetDescriptionBlock();
		std::string error;
		block.Configure(edits, error);
		for (const auto& warning : block.Warnings())
			Logger()->warn("Weather description: {}", warning);
	}

	feature_config::WriteResult SaveDescription()
	{
		const std::array path{ std::string_view("weather"), std::string_view("description") };
		return feature_config::UpdateOwnedSettings(path, GetDescriptionBlock().Serialize());
	}

	Description CurrentDescription()
	{
		const auto* graphics = engine::GetGraphicsState();
		const auto frame = graphics ? graphics->frameCount : UINT32_MAX;
		auto& state = GetDescriptionFrame();
		const std::scoped_lock lock(state.mutex);
		if (frame != UINT32_MAX && frame == state.frame)
			return state.value;
		state.value = Evaluate(GetDescriptionBlock(), Description{});
		state.frame = frame;
		return state.value;
	}

	Description DescriptionOf(const Traits& a_traits)
	{
		return GetDescriptionBlock().Layer(Description{}, a_traits.resolved, a_traits.key, a_traits.generation);
	}

	Moment ReadEngine(const RE::Sky& a_sky)
	{
		Moment moment;
		moment.current = a_sky.currentWeather;
		moment.last = a_sky.lastWeather;
		moment.previous = a_sky.lastWeather;
		moment.pct = std::clamp(a_sky.currentWeatherPct, 0.0f, 1.0f);
		moment.hour = a_sky.currentGameHour;
		if (const auto* climate = a_sky.currentClimate) {
			moment.climate = true;
			moment.sunriseBegin = climate->sunriseBegin / 6.0f;
			moment.sunriseEnd = climate->sunriseEnd / 6.0f;
			moment.sunsetBegin = climate->sunsetBegin / 6.0f;
			moment.sunsetEnd = climate->sunsetEnd / 6.0f;
		}
		moment.fullSky = a_sky.mode.get() == RE::Sky::Mode::kFull;
		moment.interior = engine::IsInterior();
		moment.flash = a_sky.flash;
		const auto& upper = a_sky.skyColor[RE::TESWeather::kSkyUpper];
		moment.skySaturation = classify::Saturation(upper.r, upper.g, upper.b);
		return moment;
	}

	Moment Current()
	{
		auto& state = GetState();
		const auto* graphics = engine::GetGraphicsState();
		const auto frame = graphics ? graphics->frameCount : UINT32_MAX;
		const std::scoped_lock lock(state.mutex);
		if (frame != UINT32_MAX && frame == state.frame)
			return state.moment;
		const auto* sky = RE::Sky::GetSingleton();
		if (!sky) {
			state.moment = {};
			return state.moment;
		}
		auto moment = ReadEngine(*sky);
		state.tracker.Step(moment.current, moment.last);
		moment.previous = state.tracker.previous;
		state.moment = moment;
		state.frame = frame;
		return moment;
	}

	TraitsPtr TraitsOf(const RE::TESWeather* a_weather)
	{
		if (!a_weather)
			return {};
		auto& state = GetState();
		std::shared_ptr<const Catalog> catalog;
		{
			const std::scoped_lock lock(state.mutex);
			if (const auto found = state.traits.find(a_weather->GetFormID()); found != state.traits.end())
				return found->second;
			catalog = state.catalog;
		}
		auto traits = std::make_shared<Traits>();
		traits->key = engine::WeatherKey(a_weather);
		traits->description = engine::DescribeWeather(a_weather);
		traits->flags = Flags(*a_weather);
		traits->covered = classify::Covered(traits->flags);
		const auto day = static_cast<std::size_t>(RE::TESWeather::ColorTime::kDay);
		traits->tinted = classify::Tinted(a_weather->colorData[RE::TESWeather::kSkyUpper][day], a_weather->colorData[RE::TESWeather::kFogNear][day]);
		// FNAM: day near, day far, night near, night far, day power, night power.
		traits->foggy = classify::Foggy(a_weather->fogData[0], a_weather->fogData[1], a_weather->fogData[4]);
		traits->resolved = catalog->Resolve(traits->key, traits->flags);
		traits->generation = catalog->Generation();
		const std::scoped_lock lock(state.mutex);
		// A reload in between replaced the catalog: these traits are stale, so they are returned but not kept.
		if (state.catalog == catalog)
			state.traits.insert_or_assign(a_weather->GetFormID(), traits);
		return traits;
	}

	void LoadPacks()
	{
		std::vector<PackSource> packs;
		std::error_code error;
		for (const auto& entry : std::filesystem::directory_iterator(kPackDirectory, error)) {
			if (!entry.is_regular_file() || entry.path().extension() != ".toml")
				continue;
			std::ifstream file(entry.path(), std::ios::binary);
			std::stringstream text;
			text << file.rdbuf();
			packs.push_back({ entry.path().filename().string(), text.str() });
		}
		if (error)
			Logger()->warn("Weather: cannot read {}: {}", kPackDirectory, error.message());
		Catalog::SortPacks(packs);
		// Loaded into a copy of the current catalog so the generation goes on: blocks then drop the pack values they
		// cached from the old one.
		auto catalog = std::make_shared<Catalog>(*GetCatalog());
		catalog->Load(packs);
		for (const auto& warning : catalog->Warnings())
			Logger()->warn("Weather pack {}", warning);
		std::string names;
		for (const auto& name : catalog->Packs())
			names += (names.empty() ? "" : ", ") + name;
		Logger()->info("Weather: {} pack(s) ({}), {} template(s), {} weather(s)", catalog->Packs().size(), names, catalog->TemplateNames().size(), catalog->Weathers().size());
		auto& state = GetState();
		const std::scoped_lock lock(state.mutex);
		state.catalog = std::move(catalog);
		state.traits.clear();
	}

	std::shared_ptr<const Catalog> GetCatalog()
	{
		auto& state = GetState();
		const std::scoped_lock lock(state.mutex);
		return state.catalog;
	}

	std::optional<std::pair<Resolved, std::size_t>> ResolveIdentity(std::string_view a_identity)
	{
		const auto catalog = GetCatalog();
		if (a_identity.starts_with('@'))
			return std::pair{ catalog->ResolveTemplate(a_identity.substr(1)), catalog->Generation() };
		// "0x<id>~<plugin>": the record's flags pick the template when no pack lists it.
		const auto traits = TraitsOf(FindWeather(a_identity));
		if (!traits)
			return std::nullopt;
		return std::pair{ traits->resolved, traits->generation };
	}

	void ShowForReview(RE::TESWeather* a_weather, float a_hour)
	{
		if (a_weather) {
			engine::ApplyWeather(a_weather, true);
			engine::LockWeather(a_weather);
		}
		if (!engine::IsGameTimePaused())
			engine::PauseGameTime();
		engine::SetGameHour(a_hour);
	}

	RE::TESWeather* FindWeather(std::string_view a_key)
	{
		const auto key = Catalog::NormalizeWeatherKey(a_key);
		const auto separator = key.find('~');
		auto* handler = RE::TESDataHandler::GetSingleton();
		if (key.empty() || !handler)
			return nullptr;
		std::uint32_t local = 0;
		const auto id = std::string_view(key).substr(2, separator - 2);
		if (std::from_chars(id.data(), id.data() + id.size(), local, 16).ec != std::errc{})
			return nullptr;
		return handler->LookupForm<RE::TESWeather>(local, std::string_view(key).substr(separator + 1));
	}
}
