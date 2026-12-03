#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace RE
{
	class Sky;
	class TESWeather;
}

namespace cs::weather_page
{
	// The Weather page's panels (the weather core's page in the CS menu): what the core reads now, the weather picker,
	// game time, the review sequence, and both weathers of a transition in detail. One picker and one hold serve the
	// whole page; the overrides edit the picked weather.
	class WeatherPanel
	{
	public:
		// Builds the weather list on first use and refreshes the picker's filter; once per draw, before the panels.
		void Prepare(RE::Sky& a_sky);
		// The weather shown, the transition, its template and flags, the climate's hours, and what holds them.
		void DrawCurrent(RE::Sky& a_sky);
		// The picker (search and type filter), Instant, Hold, and the return to the climate's weather.
		void DrawChange(RE::Sky& a_sky);
		// The hour with presets from the climate's sunrise and sunset, pause, and the time speed.
		void DrawTime();
		// The review sequence (Weather/Review.toml): each stop shows its weather at once and held, pauses time and sets
		// its hour, as SkinTests' surveys do.
		void DrawReview();
		// What the weather core reads for both weathers of the transition: templates, levels, packs.
		void DrawCoreReading();
		// Both weathers' records: precipitation, lightning, wind.
		void DrawRecords(RE::Sky& a_sky);

		// The picked weather, else the current one; the overrides edit this weather.
		RE::TESWeather* GetTargetWeather(const RE::Sky& a_sky) const;

	private:
		void UpdateFilteredWeathers();
		void DrawWeatherCombo();
		void DrawTypeFilter();
		// Applies a review stop: its weather at once and held, its hour, time paused.
		void ApplyStop(std::size_t a_index);

		// The review stop shown last; none yet, so Next shows the first and Previous the last.
		std::optional<std::size_t> _stop;

		std::uint32_t _flagFilter = 0x7F;
		std::uint32_t _lastFlagFilter = 0;
		bool _instantChange = false;
		std::vector<RE::TESWeather*> _filtered;
		std::size_t _loadedCount = 0;
		RE::TESWeather* _selected = nullptr;
		RE::TESWeather* _cachedLastWeather = nullptr;
		std::string _search;
		float _timeScaleSlider = 20.0f;
	};
}
