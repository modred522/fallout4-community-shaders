#include "WeatherPanel.h"

#include "Feature.h"
#include "Host/HostClient.h"
#include "Log.h"
#include "Menu/SettingWidgets.h"
#include "World/EditorIDs.h"
#include "World/GameTime.h"
#include "World/Weather.h"
#include "World/Weather/Core.h"
#include "World/WeatherControl.h"
#include "World/WeatherProfiles.h"

#include "RE/B/BGSShaderParticleGeometryData.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/S/Sky.h"
#include "RE/T/TESWeather.h"

#include <DearModdingUI/UI.h>
#include <DearModdingUI/UI/Colors.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <format>
#include <numbers>
#include <string_view>

namespace cs::weather_page
{
	namespace
	{
		auto* L = cs::log::Get("cs.weather");

		using Data = RE::TESWeather::WeatherData;
		using Flag = RE::TESWeather::WeatherDataFlags;

		constexpr std::uint32_t kAllWeatherFlags = 0x7F;
		constexpr std::uint32_t kUnclassifiedFlag = 0x40;
		constexpr std::uint32_t kTrackedFlags = 0x3F;
		constexpr float kGameHourMax = 23.99f;
		constexpr float kTimeScaleMin = 0.1f;
		constexpr float kTimeScaleMax = 4000.0f;
		// A picker's or slider's share of the page width, its buttons beside it.
		constexpr float kControlWidth = 0.55f;

		struct FlagInfo
		{
			Flag flag;
			const char* name;
			dmui::ui::Vec4 color;
		};

		// FO4: Snow bit marks dust/radstorms, aurora bits radstorms; highest first.
		constexpr std::array<FlagInfo, 6> kFlags{
			FlagInfo{ Flag::kRainy, "Rainy", { 0.4f, 0.7f, 1.0f, 1.0f } },
			FlagInfo{ Flag::kPermAurora, "Radstorm", { 0.5f, 1.0f, 0.3f, 1.0f } },
			FlagInfo{ Flag::kAuroraFollowsSun, "Radstorm Sun", { 0.7f, 1.0f, 0.5f, 1.0f } },
			FlagInfo{ Flag::kSnow, "Dusty", { 0.85f, 0.7f, 0.45f, 1.0f } },
			FlagInfo{ Flag::kCloudy, "Cloudy", { 0.7f, 0.7f, 0.7f, 1.0f } },
			FlagInfo{ Flag::kPleasant, "Pleasant", {} }
		};

		constexpr std::array<Flag, 6> kFilterOrder{
			Flag::kPleasant, Flag::kCloudy, Flag::kRainy, Flag::kSnow, Flag::kPermAurora, Flag::kAuroraFollowsSun
		};

		std::uint8_t Raw(const RE::TESWeather& a_weather, Data a_index)
		{
			return static_cast<std::uint8_t>(a_weather.weatherData[static_cast<std::size_t>(a_index)]);
		}

		std::uint32_t Flags(const RE::TESWeather& a_weather)
		{
			return Raw(a_weather, Data::kFlags);
		}

		const FlagInfo& Info(Flag a_flag)
		{
			return *std::ranges::find(kFlags, a_flag, &FlagInfo::flag);
		}

		dmui::ui::Vec4 FlagColor(Flag a_flag)
		{
			if (a_flag == Flag::kPleasant)
				return dmui::ui::GetThemeColor(&DMUI_ThemeColors::statusSuccess);
			return Info(a_flag).color;
		}

		dmui::ui::Vec4 WeatherColor(const RE::TESWeather* a_weather)
		{
			const auto info = dmui::ui::GetThemeColor(&DMUI_ThemeColors::statusInfo);
			if (!a_weather)
				return info;
			const auto flags = Flags(*a_weather);
			for (const auto& entry : kFlags) {
				if (flags & static_cast<std::uint32_t>(entry.flag))
					return FlagColor(entry.flag);
			}
			if (flags == 0)
				return dmui::ui::GetThemeColor(&DMUI_ThemeColors::statusWarning);
			return info;
		}

		std::string FlagNames(const RE::TESWeather& a_weather)
		{
			const auto flags = Flags(a_weather);
			if ((flags & kTrackedFlags) == 0)
				return "None";
			std::string names;
			for (const auto flag : kFilterOrder) {
				if (flags & static_cast<std::uint32_t>(flag)) {
					if (!names.empty())
						names += ", ";
					names += Info(flag).name;
				}
			}
			return names;
		}

		std::string FormatWeather(const RE::TESWeather* a_weather)
		{
			if (!a_weather)
				return "None";
			return std::format("{} [{}]", engine::DescribeWeather(a_weather), FlagNames(*a_weather));
		}

		std::string IdentityText(const RE::TESWeather* a_weather)
		{
			const auto editorID = engine::GetEditorID(a_weather);
			return std::format("Editor ID: {}\nForm ID: 0x{:08X}\nFlags: {}",
				editorID.empty() ? "None" : std::string(editorID), a_weather->GetFormID(), FlagNames(*a_weather));
		}

		bool MatchesSearch(std::string_view a_text, std::string_view a_search)
		{
			const auto lower = [](char a_c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(a_c))); };
			return std::ranges::search(a_text, a_search, {}, lower, lower).begin() != a_text.end() || a_search.empty();
		}

		void Bullet(const char* a_format, auto... a_args)
		{
			dmui::ui::Text("- %s", std::vformat(a_format, std::make_format_args(a_args...)).c_str());
		}

		std::string FlagsText(std::uint8_t a_flags)
		{
			std::string text;
			const auto add = [&](std::uint8_t a_flag, const char* a_name) {
				if (a_flags & a_flag)
					text += (text.empty() ? "" : ", ") + std::string(a_name);
			};
			add(weather::flags::kPleasant, "pleasant");
			add(weather::flags::kCloudy, "cloudy");
			add(weather::flags::kRainy, "rainy");
			add(weather::flags::kSnow, "snow");
			return text.empty() ? std::string("none") : text;
		}

		std::string OriginText(const weather::Traits& a_traits)
		{
			if (a_traits.resolved.templateOrigin == "flags")
				return "by its flags";
			if (a_traits.resolved.templateOrigin == "inferred")
				return "inferred from the record";
			return a_traits.resolved.templateOrigin;
		}

		std::string HourText(float a_hour)
		{
			const int minutes = static_cast<int>(std::lround(std::fmod(a_hour + 24.0f, 24.0f) * 60.0f)) % (24 * 60);
			return std::format("{:02}:{:02}", minutes / 60, minutes % 60);
		}

		// The climate's sunrise and sunset windows; without a climate (indoors) the usual 5-9 and 17-21.
		struct Day
		{
			float riseBegin = 5.0f, riseEnd = 9.0f, setBegin = 17.0f, setEnd = 21.0f;
		};

		Day DayOf(const weather::Moment& a_moment)
		{
			if (!a_moment.climate)
				return {};
			return { a_moment.sunriseBegin, a_moment.sunriseEnd, a_moment.sunsetBegin, a_moment.sunsetEnd };
		}

		std::string DayText(const Day& a_day)
		{
			return std::format("sunrise {}-{}, sunset {}-{}", HourText(a_day.riseBegin), HourText(a_day.riseEnd), HourText(a_day.setBegin), HourText(a_day.setEnd));
		}

		// A description in one line: the cloud slots by height, then the authored sky where it is kept.
		std::string DescriptionText(const weather::Description& a_description)
		{
			auto text = std::format("low {} {:.0f}% (form {:.2f}, base {:.1f} km, {:.1f} km thick, density {:.0f}), middle {} {:.0f}%, high {} {:.0f}%",
				weather::GenusName(weather::kLowGenera, a_description.lowGenus), a_description.lowCoverage * 100.0f, a_description.lowForm, a_description.lowBase,
				a_description.lowThickness, a_description.lowDensity, weather::GenusName(weather::kMiddleGenera, a_description.middleGenus),
				a_description.middleCoverage * 100.0f, weather::GenusName(weather::kHighGenera, a_description.highGenus), a_description.highCoverage * 100.0f);
			if (a_description.authoredSky > 0.0f)
				text += std::format(", authored sky {:.2f}", a_description.authoredSky);
			return text;
		}

		// The sources with your own enabled edits (Per-Weather Overrides) of a weather key or "@template": the weather
		// description, then the features.
		std::string EditedBy(std::string_view a_identity)
		{
			std::string names;
			if (a_identity.empty() || a_identity == "@")
				return names;
			if (weather::GetDescriptionBlock().IsActive(a_identity))
				names = "Weather description";
			for (auto* feature : FeatureManager::Get().GetAll()) {
				const auto* profiles = feature->GetWeatherProfiles();
				if (profiles && profiles->IsActive(a_identity))
					names += (names.empty() ? "" : ", ") + std::string(feature->GetDisplayName());
			}
			return names;
		}

		void DisplayBasicInfo(const RE::TESWeather* a_weather, float a_pct)
		{
			if (!a_weather) {
				dmui::ui::Text("- No Weather Found");
				return;
			}
			dmui::ui::TextColored(WeatherColor(a_weather), "- %s", FormatWeather(a_weather).c_str());
			ui::Tooltip([&] { return IdentityText(a_weather); });
			if (a_pct >= 0.0f)
				Bullet("Weather Percentage: {:.1f}%", a_pct * 100.0f);
		}

		void DisplayPrecipitationInfo(const RE::TESWeather* a_weather)
		{
			if (!a_weather || !a_weather->precipitationData) {
				dmui::ui::Text("- Particle Density: No precipitation data");
				return;
			}
			// FO4: SPGD keeps Skyrim's DATA order; particle density is entry 11.
			constexpr std::size_t kParticleDensity = 11;
			const auto& settings = a_weather->precipitationData->data;
			if (settings.size() > kParticleDensity)
				Bullet("Particle Density: {:.3f}", settings[kParticleDensity].f);
			const auto* texture = a_weather->precipitationData->particleTexture.textureName.c_str();
			Bullet("Particle Texture: {}", texture && *texture ? texture : "None");
			const auto begin = Raw(*a_weather, Data::kBeginPrecip);
			const auto end = Raw(*a_weather, Data::kEndPrecip);
			Bullet("Precip Begin Fade-In: {:.3f} (raw {})", begin / 255.0f, begin);
			Bullet("Precip End Fade-Out: {:.3f} (raw {})", end / 255.0f, end);
			ui::Tooltip(
				"Precipitation fade transition parameters:\n"
				"Begin Fade-In: Point where precipitation starts appearing\n"
				"End Fade-Out: Point where precipitation fully disappears\n"
				"Raw values: 0-255 (uint8), Normalized: 0.0-1.0");
		}

		void DisplayLightningInfo(RE::TESWeather* a_weather)
		{
			if (!a_weather || Raw(*a_weather, Data::kThunderFreq) == 0)
				return;
			dmui::ui::Text("Lightning Color:");
			// The forwarding ABI has no color editor, so channels edit as 0-255 sliders.
			constexpr std::array<std::pair<Data, const char*>, 3> channels{
				std::pair{ Data::kLightningR, "R" }, std::pair{ Data::kLightningG, "G" }, std::pair{ Data::kLightningB, "B" }
			};
			for (const auto& [index, name] : channels) {
				int value = Raw(*a_weather, index);
				constexpr int min = 0, max = 255;
				const auto label = std::format("{}##lightning-{:08X}", name, a_weather->GetFormID());
				if (dmui::ui::SliderScalar(label.c_str(), &value, &min, &max))
					a_weather->weatherData[static_cast<std::size_t>(index)] = static_cast<std::int8_t>(static_cast<std::uint8_t>(value));
				ui::Tooltip("Edits the loaded record until the game restarts; nothing is saved");
			}
			Bullet("Thunder Frequency: {}", Raw(*a_weather, Data::kThunderFreq));
			ui::Tooltip(
				"Thunder frequency raw value (0-255):\n\n"
				"Known data points from Creation Kit slider:\n"
				"- Raw 15 = ~100% frequency (highest thunder)\n"
				"- Raw 76 = ~75% frequency\n"
				"- Raw 203 = ~20% frequency\n"
				"- Raw 246 = ~5% frequency\n"
				"- Raw 255 = ~0% frequency (lowest thunder)\n\n"
				"Range: 0-255 (unsigned 8-bit integer)\n"
				"Note: Creation Kit interprets this value non-linearly");
			const auto begin = Raw(*a_weather, Data::kBeginThunder);
			const auto end = Raw(*a_weather, Data::kEndThunder);
			Bullet("Lightning Begin Fade-In: {:.3f} (raw {})", begin / 255.0f, begin);
			Bullet("Lightning End Fade-Out: {:.3f} (raw {})", end / 255.0f, end);
		}

		void DisplayWindInfo(const RE::TESWeather* a_weather, const RE::Sky& a_sky)
		{
			const auto speed = a_weather ? Raw(*a_weather, Data::kWindSpeed) : 0;
			if (!a_weather || (speed == 0 && a_sky.windSpeed <= 0.0f))
				return;
			Bullet("Weather Wind Speed: {:.2f} (raw {})", speed / 255.0f, speed);
			ui::Tooltip("Wind speed from weather definition");
			Bullet("Sky Wind Speed: {:.2f}", a_sky.windSpeed);
			ui::Tooltip("Current active wind speed from the sky system\nThis affects particle behavior and wind-based effects");
			const auto direction = Raw(*a_weather, Data::kWindDir);
			const auto range = Raw(*a_weather, Data::kWindDirRange);
			Bullet("Wind Direction: {:.1f}\xc2\xb0 (raw {})", direction * (360.0f / 256.0f), direction);
			Bullet("Wind Direction Range: {:.1f}\xc2\xb0 (raw {})", range * (180.0f / 256.0f), range);
			// FO4: wind-vs-player needs Skyrim's 30.5 degree offset; heading only.
			if (const auto* player = RE::PlayerCharacter::GetSingleton()) {
				auto heading = std::fmod(player->data.angle.z * (180.0f / std::numbers::pi_v<float>), 360.0f);
				if (heading < 0.0f)
					heading += 360.0f;
				Bullet("Player Direction: {:.1f}\xc2\xb0", heading);
			}
		}

		void DisplayWeatherInfo(RE::TESWeather* a_weather, float a_pct, const RE::Sky& a_sky)
		{
			DisplayBasicInfo(a_weather, a_pct);
			DisplayPrecipitationInfo(a_weather);
			DisplayLightningInfo(a_weather);
			DisplayWindInfo(a_weather, a_sky);
		}
	}

	void WeatherPanel::Prepare(RE::Sky& a_sky)
	{
		if (engine::GetAllWeathers().empty())
			engine::LoadWeatherList();
		UpdateFilteredWeathers();
		// Keep the last weather once the engine clears it.
		if (a_sky.lastWeather)
			_cachedLastWeather = a_sky.lastWeather;
	}

	void WeatherPanel::DrawCurrent(RE::Sky& a_sky)
	{
		auto* current = a_sky.currentWeather;
		if (!current) {
			dmui::ui::TextColored(dmui::ui::GetThemeColor(&DMUI_ThemeColors::statusWarning), "No active weather");
			return;
		}
		const auto moment = weather::Current();
		dmui::ui::TextColored(WeatherColor(current), "%s", FormatWeather(current).c_str());
		ui::Tooltip([&] { return IdentityText(current); });

		// The weather the transition comes from, as the core holds it to the end. The line and the bar always show, so
		// the page does not jump when a transition starts or ends.
		const float pct = std::clamp(a_sky.currentWeatherPct, 0.0f, 1.0f);
		const bool transitioning = moment.previous && pct < 1.0f;
		if (transitioning)
			dmui::ui::Text("%s", std::format("From {}", engine::DescribeWeather(moment.previous)).c_str());
		else
			dmui::ui::TextDisabled("No transition");
		if (!transitioning)
			dmui::ui::PushStyleColor(dmui::ui::Color::kPlotHistogram, dmui::ui::GetStyleColor(dmui::ui::Color::kFrameBg));
		const auto overlay = transitioning ? std::format("Transition {:.0f}%", pct * 100.0f) : std::string{};
		dmui::ui::ProgressBar(transitioning ? pct : 1.0f, { -1.0f, 0.0f }, overlay.c_str());
		if (!transitioning)
			dmui::ui::PopStyleColor();

		// What the core makes of it, and your edits of it.
		const auto traits = weather::TraitsOf(current);
		if (traits)
			dmui::ui::Text("%s", std::format("Template {} ({}), flags {}", traits->resolved.templateName, OriginText(*traits), FlagsText(traits->flags)).c_str());
		const auto own = EditedBy(engine::WeatherKey(current));
		const auto shared = traits ? EditedBy("@" + traits->resolved.templateName) : std::string{};
		if (own.empty() && shared.empty()) {
			dmui::ui::TextDisabled("Your overrides: none for this weather or its template");
		} else {
			std::string text = "Your overrides: ";
			if (!own.empty())
				text += std::format("this weather ({})", own);
			if (!shared.empty())
				text += std::format("{}its template ({})", own.empty() ? "" : "; ", shared);
			dmui::ui::TextColored(dmui::ui::GetThemeColor(&DMUI_ThemeColors::statusSuccess), "%s", text.c_str());
		}

		// The hour and what holds the weather and time.
		dmui::ui::Text("%s", std::format("Hour {}; the climate's {}{}", HourText(moment.hour), DayText(DayOf(moment)), moment.climate ? "" : " (no climate: the usual hours)").c_str());
		std::string holds = engine::GetLockedWeather() ? std::format("Held: {}", engine::DescribeWeather(engine::GetLockedWeather())) :
		                                                 std::string("Not held: the climate and scripts change it");
		if (engine::IsGameTimePaused())
			holds += "; time paused";
		else if (const auto scale = engine::GetTimeScale())
			holds += std::format("; time runs at {:.1f}x", *scale);
		dmui::ui::TextDisabled("%s", holds.c_str());
	}

	void WeatherPanel::DrawChange(RE::Sky& a_sky)
	{
		dmui::ui::SetNextItemWidth(dmui::ui::GetContentRegionAvail().x * kControlWidth);
		DrawWeatherCombo();
		dmui::ui::SameLine();
		static_cast<void>(dmui::ui::Checkbox("Instant", &_instantChange));
		ui::Tooltip("A picked weather shows at once, without the transition");
		dmui::ui::SameLine();
		bool held = engine::GetLockedWeather() != nullptr;
		if (dmui::ui::Checkbox("Hold", &held)) {
			if (held && a_sky.currentWeather)
				engine::LockWeather(a_sky.currentWeather);
			else
				engine::UnlockWeather();
		}
		if (engine::AreWeatherLockHooksInstalled())
			ui::Tooltip("Keep the weather: the climate and scripts cannot change it. A picked weather moves the hold to it.");
		else
			ui::Tooltip("Keep the weather: the climate and scripts cannot change it. The lock hooks failed to install, so the weather may flash for a frame before the hold restores it.");
		if (dmui::ui::Button("Back to the climate")) {
			engine::UnlockWeather();
			engine::ResetWeather();
			_selected = nullptr;
		}
		ui::Tooltip("Releases the hold and returns to the climate's weather");
	}

	void WeatherPanel::UpdateFilteredWeathers()
	{
		const auto all = engine::GetAllWeathers();
		if (_lastFlagFilter == _flagFilter && _loadedCount == all.size())
			return;
		_lastFlagFilter = _flagFilter;
		_loadedCount = all.size();
		_filtered.clear();
		for (auto* weather : all) {
			const auto flags = Flags(*weather);
			// Unclassified includes weathers with no flags or only untracked flags.
			const bool include = _flagFilter == kAllWeatherFlags ||
			                     (flags & _flagFilter & kTrackedFlags) != 0 ||
			                     ((_flagFilter & kUnclassifiedFlag) && (flags & kTrackedFlags) == 0);
			if (include)
				_filtered.push_back(weather);
		}
	}

	void WeatherPanel::DrawTypeFilter()
	{
		if (dmui::ui::Button("All types"))
			_flagFilter = kAllWeatherFlags;
		dmui::ui::SameLine();
		if (dmui::ui::Button("No types"))
			_flagFilter = 0;
		// As many checkboxes per row as fit.
		constexpr float checkboxWidth = 110.0f;
		const int perRow = std::max(1, static_cast<int>(dmui::ui::GetContentRegionAvail().x / checkboxWidth));
		for (std::size_t i = 0; i <= kFilterOrder.size(); ++i) {
			if (i > 0 && i % perRow != 0)
				dmui::ui::SameLine();
			const bool unclassified = i == kFilterOrder.size();
			const auto bit = unclassified ? kUnclassifiedFlag : static_cast<std::uint32_t>(kFilterOrder[i]);
			const auto color = unclassified ? dmui::ui::GetThemeColor(&DMUI_ThemeColors::statusWarning) : FlagColor(kFilterOrder[i]);
			bool checked = (_flagFilter & bit) != 0;
			dmui::ui::PushStyleColor(dmui::ui::Color::kText, color);
			if (dmui::ui::Checkbox(unclassified ? "None" : Info(kFilterOrder[i]).name, &checked))
				_flagFilter = checked ? (_flagFilter | bit) : (_flagFilter & ~bit);
			dmui::ui::PopStyleColor();
			if (unclassified)
				ui::Tooltip(
					"Shows weathers that are not classified under any specific category.\n"
					"Includes weathers with no flags or only untracked flags.\n"
					"Categories tracked: Pleasant, Cloudy, Rainy, Dusty, Radstorm, Radstorm Sun");
		}
	}

	void WeatherPanel::DrawWeatherCombo()
	{
		const auto preview = _selected ? FormatWeather(_selected) : std::string("Pick a weather");
		if (!dmui::ui::BeginCombo("Weather", preview.c_str())) {
			_search.clear();
			return;
		}
		// The search and the type filter narrow the list.
		static_cast<void>(host::HostClient::Get().Client().DrawSearchInput("##weather-search", "Search", _search));
		DrawTypeFilter();
		UpdateFilteredWeathers();
		dmui::ui::Separator();
		for (auto* weather : _filtered) {
			// Filter by editor ID and form ID only, not classification tags.
			if (!MatchesSearch(engine::DescribeWeather(weather), _search) &&
				!MatchesSearch(std::format("{:08X}", weather->GetFormID()), _search))
				continue;
			const bool isSelected = weather == _selected;
			dmui::ui::PushStyleColor(dmui::ui::Color::kText, WeatherColor(weather));
			const bool picked = dmui::ui::Selectable(std::format("{}##{:08X}", FormatWeather(weather), weather->GetFormID()).c_str(), isSelected);
			dmui::ui::PopStyleColor();
			if (picked) {
				_selected = weather;
				engine::ApplyWeather(weather, _instantChange);
				_search.clear();
				break;
			}
			ui::Tooltip([&] { return IdentityText(weather); });
			if (isSelected)
				dmui::ui::SetItemDefaultFocus();
		}
		dmui::ui::EndCombo();
	}

	void WeatherPanel::DrawTime()
	{
		const auto hour = engine::GetGameHour();
		const auto scale = engine::GetTimeScale();
		if (!hour || !scale) {
			dmui::ui::TextDisabled("Game time is not available yet.");
			return;
		}
		const bool paused = engine::IsGameTimePaused();
		float value = *hour;
		constexpr float hourMin = 0.0f, hourMax = kGameHourMax;
		dmui::ui::SetNextItemWidth(dmui::ui::GetContentRegionAvail().x * kControlWidth);
		if (dmui::ui::SliderScalar("Hour", &value, &hourMin, &hourMax, HourText(*hour).c_str()))
			engine::SetGameHour(value);
		ui::Tooltip("Sets the game hour; the sun, the sky and the clouds' light follow at once");
		dmui::ui::SameLine();
		if (dmui::ui::Button(paused ? "Resume time" : "Pause time")) {
			if (paused)
				engine::ResumeGameTime();
			else
				engine::PauseGameTime();
		}
		ui::Tooltip(paused ? "Lets game time run again at its speed" : "Stops game time; the hour stays where it is");

		// The climate's moments.
		const auto day = DayOf(weather::Current());
		const std::array<std::pair<const char*, float>, 6> presets{
			std::pair{ "Sunrise", (day.riseBegin + day.riseEnd) * 0.5f }, std::pair{ "Morning", day.riseEnd }, std::pair{ "Noon", (day.riseEnd + day.setBegin) * 0.5f },
			std::pair{ "Sunset", (day.setBegin + day.setEnd) * 0.5f }, std::pair{ "Dusk", day.setEnd }, std::pair{ "Midnight", 0.0f }
		};
		for (std::size_t i = 0; i < presets.size(); ++i) {
			if (i > 0)
				dmui::ui::SameLine();
			if (dmui::ui::Button(presets[i].first))
				engine::SetGameHour(presets[i].second);
			ui::Tooltip([&] { return std::format("{} (the climate's {})", HourText(presets[i].second), DayText(day)); });
		}

		// The speed, kept while paused for when time runs again.
		if (paused)
			_timeScaleSlider = std::max(*scale, kTimeScaleMin);
		else if (std::abs(*scale - _timeScaleSlider) > 0.01f)
			_timeScaleSlider = *scale;
		{
			const dmui::DisabledScope disabled{ paused };
			constexpr float scaleMin = kTimeScaleMin, scaleMax = kTimeScaleMax;
			dmui::ui::SetNextItemWidth(dmui::ui::GetContentRegionAvail().x * kControlWidth);
			if (dmui::ui::SliderScalar("Time speed", &_timeScaleSlider, &scaleMin, &scaleMax,
					_timeScaleSlider == engine::kVanillaTimeScale ? "Vanilla (20x)" : "%.1fx", dmui::ui::SliderFlags::kLogarithmic))
				engine::SetTimeScale(_timeScaleSlider);
		}
		ui::Tooltip("How fast game time runs (vanilla %.0fx); paused time keeps it", engine::kVanillaTimeScale);
		dmui::ui::SameLine();
		if (dmui::ui::Button("Vanilla speed")) {
			engine::ResetTimeScale();
			_timeScaleSlider = engine::kVanillaTimeScale;
		}
	}

	void WeatherPanel::ApplyStop(std::size_t a_index)
	{
		const auto catalog = weather::GetCatalog();
		const auto stops = catalog->Review();
		if (stops.empty())
			return;
		const auto index = a_index % stops.size();
		_stop = index;
		const auto& stop = stops[index];
		auto* weather = weather::FindWeather(stop.weather);
		if (!weather) {
			L->warn("Weather page: review stop {} names {}, which no loaded plugin defines", index + 1, stop.weather);
			return;
		}
		_selected = weather;
		weather::ShowForReview(weather, stop.hour);
	}

	void WeatherPanel::DrawReview()
	{
		const auto catalog = weather::GetCatalog();
		const auto stops = catalog->Review();
		if (stops.empty()) {
			dmui::ui::TextDisabled("No review stops: Weather/Review.toml and the data packs list them.");
			return;
		}
		const auto count = stops.size();
		const auto shown = _stop ? std::optional<std::size_t>(*_stop % count) : std::nullopt;
		const auto name = [&](std::size_t a_index) {
			const auto& stop = stops[a_index];
			return std::format("{}/{}: {}, {}", a_index + 1, count, stop.label.empty() ? stop.weather : stop.label, HourText(stop.hour));
		};

		const auto preview = shown ? name(*shown) : std::format("{} stops", count);
		dmui::ui::SetNextItemWidth(dmui::ui::GetContentRegionAvail().x * kControlWidth);
		if (dmui::ui::BeginCombo("##review-stop", preview.c_str())) {
			for (std::size_t i = 0; i < count; ++i) {
				const bool loaded = weather::FindWeather(stops[i].weather) != nullptr;
				if (!loaded)
					dmui::ui::PushStyleColor(dmui::ui::Color::kText, dmui::ui::GetThemeColor(&DMUI_ThemeColors::statusDisable));
				if (dmui::ui::Selectable(std::format("{}##review-stop-{}", name(i), i).c_str(), shown == i))
					ApplyStop(i);
				if (!loaded)
					dmui::ui::PopStyleColor();
				ui::Tooltip([&] {
					const auto& stop = stops[i];
					return loaded ? std::format("{} (from {})", stop.weather, stop.pack) : std::format("{} (from {}): no loaded plugin defines it", stop.weather, stop.pack);
				});
			}
			dmui::ui::EndCombo();
		}
		ui::Tooltip("Each stop shows its weather at once and held, pauses time and sets its hour (Weather/Review.toml and the packs)");
		dmui::ui::SameLine();
		// Previous and Next pass over the stops whose weather no loaded plugin defines (Review.toml also lists NAC's), so the
		// numbering stays the same with and without the mod.
		const auto loadedFrom = [&](std::size_t a_start, bool a_forward) {
			for (std::size_t n = 0; n < count; ++n) {
				const auto index = a_forward ? (a_start + n) % count : (a_start + count - n) % count;
				if (weather::FindWeather(stops[index].weather))
					return index;
			}
			return a_start % count;
		};
		if (dmui::ui::Button("< Previous"))
			ApplyStop(loadedFrom(shown ? *shown + count - 1 : count - 1, false));
		dmui::ui::SameLine();
		if (dmui::ui::Button("Next >"))
			ApplyStop(loadedFrom(shown ? *shown + 1 : 0, true));
		if (shown) {
			if (dmui::ui::Button("End review")) {
				engine::UnlockWeather();
				engine::ResetWeather();
				if (engine::IsGameTimePaused())
					engine::ResumeGameTime();
				_stop.reset();
				_selected = nullptr;
			}
			ui::Tooltip("Back to the climate's weather, and time runs again");
		}
	}

	void WeatherPanel::DrawCoreReading()
	{
		const auto moment = weather::Current();
		const auto catalog = weather::GetCatalog();
		dmui::ui::Text("%s", std::format("Transition {:.1f}%; the engine's last weather {}, the core holds the previous one: {}", moment.pct * 100.0f, moment.last ? "set" : "cleared", moment.previous ? "yes" : "no").c_str());
		dmui::ui::Text("Authored sky saturation %.2f", moment.skySaturation);
		constexpr float kDegree = 3.14159265f / 180.0f;
		dmui::ui::Text("%s", std::format("Sky dome as drawn (luminance): zenith {:.4f}, 15 degrees up {:.4f}, horizon {:.4f}; HDR sky scale {:.2f}", weather::dome::Luminance(moment.dome, 90.0f * kDegree), weather::dome::Luminance(moment.dome, 15.0f * kDegree), weather::dome::Luminance(moment.dome, 0.0f), moment.dome.skyScale).c_str());
		dmui::ui::TextWrapped("%s", std::format("Description this frame{}: {}", moment.interior ? " (indoors: the defaults)" : "", DescriptionText(weather::CurrentDescription())).c_str());
		// The engine's color times and the sunlight against the clear sky's at the same time (W2 step 2).
		if (const auto& daylight = moment.daylight; daylight.phase.Valid()) {
			auto times = std::format("{} {:.0f}%", weather::TimeName(daylight.phase.times[0]), daylight.phase.weights[0] * 100.0f);
			if (daylight.phase.times[1] != weather::kNoTime)
				times += std::format(", {} {:.0f}%", weather::TimeName(daylight.phase.times[1]), daylight.phase.weights[1] * 100.0f);
			dmui::ui::TextWrapped("%s", std::format("Color times {}{}; sunlight {:.3f}, the clear sky's {:.3f} ({}, {}), ratio {:.2f}", times, daylight.phase.ambiguous ? " (times with the same colors: the previous one kept)" : "",
											daylight.sunlight, daylight.clearSunlight, daylight.clear ? engine::DescribeWeather(daylight.clear) : std::string("no reference"), daylight.clearFromPacks ? "the packs' reference" : "the climate's clearest", daylight.Ratio())
											.c_str());
		} else {
			dmui::ui::TextDisabled("Color times: not read this frame (indoors, a lighting template, or the sky not updating)");
		}
		std::string packs;
		for (const auto& name : catalog->Packs())
			packs += (packs.empty() ? "" : ", ") + name;
		dmui::ui::TextDisabled("%s", std::format("Packs: {}; {} templates, {} weathers, {} review stops", packs, catalog->TemplateNames().size(), catalog->Weathers().size(), catalog->Review().size()).c_str());
		// The packs for plugins not loaded ([pack] requires), such as NAC.toml in a game without NAC.
		if (!catalog->Skipped().empty()) {
			std::string skipped;
			for (const auto& pack : catalog->Skipped())
				skipped += std::format("{}{} (needs {})", skipped.empty() ? "" : ", ", pack.name, pack.missing);
			dmui::ui::TextDisabled("%s", std::format("Not used: {}", skipped).c_str());
		}
		if (!catalog->Warnings().empty())
			dmui::ui::TextColored(dmui::ui::GetThemeColor(&DMUI_ThemeColors::statusWarning), "%zu pack warning(s): see the log", catalog->Warnings().size());

		using dmui::ui::TableFlags;
		if (!dmui::ui::BeginTable("weather-core-reading", 2, TableFlags::kResizable | TableFlags::kBorders))
			return;
		dmui::ui::TableSetupColumn("Current weather", dmui::ui::TableColumnFlags::kWidthStretch, 0.5f);
		dmui::ui::TableSetupColumn("Transition from", dmui::ui::TableColumnFlags::kWidthStretch, 0.5f);
		dmui::ui::TableHeadersRow();
		dmui::ui::TableNextRow();
		for (const auto* weather : { moment.current, moment.previous }) {
			static_cast<void>(dmui::ui::TableNextColumn());
			const auto traits = weather::TraitsOf(weather);
			if (!traits) {
				dmui::ui::TextDisabled("None");
				continue;
			}
			dmui::ui::TextWrapped("%s", traits->description.c_str());
			Bullet("Template: {} ({})", traits->resolved.templateName, OriginText(*traits));
			// The inferrer's reading of the record: the template of a weather no pack lists, a comparison for the others.
			dmui::ui::TextWrapped("- %s", std::format("Inferred: {}, {}", traits->inference.templateName, traits->inference.reason).c_str());
			std::string chain;
			for (const auto& level : traits->resolved.levels)
				chain += (chain.empty() ? "" : " > ") + level.identity;
			Bullet("Levels: {}", chain.empty() ? std::string("none") : chain);
			Bullet("Flags: {}", FlagsText(traits->flags));
			Bullet("Cloud cover {:.0f}, tint {:.2f}, fog {:.0f}", traits->covered, traits->tinted, traits->foggy);
			dmui::ui::TextWrapped("- %s", std::format("Description: {}", DescriptionText(weather::DescriptionOf(*traits))).c_str());
			for (const auto& level : traits->resolved.levels) {
				for (const auto& [field, pack] : level.fieldPacks)
					Bullet("{} {} from {}", level.identity, field, pack);
			}
		}
		dmui::ui::EndTable();
	}

	void WeatherPanel::DrawRecords(RE::Sky& a_sky)
	{
		auto* last = a_sky.lastWeather ? a_sky.lastWeather : _cachedLastWeather;
		using dmui::ui::TableFlags;
		if (!dmui::ui::BeginTable("weather-records", 2, TableFlags::kResizable | TableFlags::kBorders))
			return;
		dmui::ui::TableSetupColumn("Current weather", dmui::ui::TableColumnFlags::kWidthStretch, 0.5f);
		dmui::ui::TableSetupColumn("Last weather", dmui::ui::TableColumnFlags::kWidthStretch, 0.5f);
		dmui::ui::TableHeadersRow();
		dmui::ui::TableNextRow();
		static_cast<void>(dmui::ui::TableNextColumn());
		dmui::ui::PushID("current");
		DisplayWeatherInfo(a_sky.currentWeather, a_sky.currentWeatherPct, a_sky);
		dmui::ui::PopID();
		static_cast<void>(dmui::ui::TableNextColumn());
		dmui::ui::PushID("last");
		DisplayWeatherInfo(last, std::abs(a_sky.currentWeatherPct - 1.0f), a_sky);
		dmui::ui::PopID();
		dmui::ui::EndTable();
	}

	RE::TESWeather* WeatherPanel::GetTargetWeather(const RE::Sky& a_sky) const
	{
		return _selected ? _selected : a_sky.currentWeather;
	}
}
