#pragma once

#include <set>
#include <string>

namespace RE
{
	class TESWeather;
}

namespace cs::weather_page
{
	// Edits and persists each feature's weather block for one weather or its template: the Weather page's Per-Weather
	// Overrides section.
	class WeatherOverrideEditor
	{
	public:
		void Draw(const RE::TESWeather* a_weather);

	private:
		std::string _error;
		// Edits the weather's template ("@name", every weather that uses it) instead of the weather.
		bool _editTemplate = false;
		// Features with live overrides not yet written to the TOML.
		std::set<std::string, std::less<>> _unsaved;
	};
}
