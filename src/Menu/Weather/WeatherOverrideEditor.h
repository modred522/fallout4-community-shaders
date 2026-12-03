#pragma once

#include <set>
#include <string>

namespace RE
{
	class TESWeather;
}

namespace cs::weather_page
{
	// Your overrides of one weather or its template, as the Weather page's Per-Weather Overrides section lists them: each
	// feature's overridden settings with their values, what the weather inherits, and Add override for another setting.
	// Changes apply live and persist to each feature's [features.<key>.weather] table.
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
		// The Add override list's search.
		std::string _search;
	};
}
