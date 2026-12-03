#pragma once

namespace cs::weather
{
	// The weather a transition comes from, held to its end: FO4 clears Sky::lastWeather before currentWeatherPct reaches
	// 1, so a blend that read the engine's last weather would jump to the new weather for the transition's last part.
	// A change of the current weather starts a new transition from the engine's last weather at that moment.
	template <class Id>
	struct TransitionTracker
	{
		Id current{};
		Id previous{};
		bool started = false;

		void Step(Id a_current, Id a_last)
		{
			if (!started || a_current != current) {
				started = true;
				current = a_current;
				previous = a_last;
				return;
			}
			if (a_last)
				previous = a_last;
		}
	};
}
