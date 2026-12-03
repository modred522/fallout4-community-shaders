#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace RE
{
	class Sky;
	class TESWeather;
}

namespace cs
{
	class Feature;
}

namespace cs::features::cs_editor
{
	// Upstream CSEditor's weather picker, status and information panels.
	class WeatherPanel
	{
	public:
		void DrawTimeControls();
		void DrawStatus(RE::Sky& a_sky);
		void DrawControls(RE::Sky& a_sky);
		void DrawInformation(RE::Sky& a_sky);
		// The review bar the Sky & Atmosphere and CS Editor pages share (weather plan W1): the weather, applied at once
		// and held when asked; the hour with presets from the climate; the review sequence (Weather/Review.toml); and one
		// line of what the weather core reads.
		void DrawReviewBar(RE::Sky& a_sky);
		// What the weather core reads this frame: both weathers of the transition, their templates and levels.
		void DrawCoreReadout();

		// The picked weather, else the current one; overrides edit this weather.
		RE::TESWeather* GetTargetWeather(const RE::Sky& a_sky) const;

	private:
		void UpdateFilteredWeathers();
		void DrawWeatherCombo();
		// Applies a review stop: its weather at once and held, its hour, time paused.
		void ApplyStop(std::size_t a_index);

		std::size_t _stop = 0;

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
