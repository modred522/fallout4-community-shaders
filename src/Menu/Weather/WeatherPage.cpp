#include "Menu/Weather/WeatherPage.h"

#include "Menu/Section.h"
#include "Menu/Weather/WeatherOverrideEditor.h"
#include "Menu/Weather/WeatherPanel.h"

#include "RE/S/Sky.h"

#include <DearModdingUI/UI.h>

namespace cs::weather_page
{
	void Draw()
	{
		static WeatherPanel panel;
		static WeatherOverrideEditor overrides;

		auto* sky = RE::Sky::GetSingleton();
		if (!sky || sky->mode.get() != RE::Sky::Mode::kFull) {
			if (const ui::Section section{ "weather-current", "Current" }; section)
				dmui::ui::TextDisabled("No weather here: interiors and cells without a sky have none. Outdoors this page shows and changes it.");
			if (const ui::Section section{ "weather-time", "Time" }; section)
				panel.DrawTime();
			return;
		}

		panel.Prepare(*sky);
		if (const ui::Section section{ "weather-current", "Current" }; section)
			panel.DrawCurrent(*sky);
		if (const ui::Section section{ "weather-change", "Change Weather" }; section)
			panel.DrawChange(*sky);
		if (const ui::Section section{ "weather-time", "Time" }; section)
			panel.DrawTime();
		if (const ui::Section section{ "weather-review", "Review Sequence" }; section)
			panel.DrawReview();
		if (const ui::Section section{ "weather-overrides", "Per-Weather Overrides" }; section)
			overrides.Draw(panel.GetTargetWeather(*sky));
		constexpr ui::Collapsible closed{};
		if (const ui::Section section{ "weather-core-reading", "Core Reading", closed }; section)
			panel.DrawCoreReading();
		if (const ui::Section section{ "weather-records", "Weather Records", closed }; section)
			panel.DrawRecords(*sky);
	}
}
