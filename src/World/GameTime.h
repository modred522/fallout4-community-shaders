#pragma once

#include <optional>

namespace cs::engine
{
	inline constexpr float kVanillaTimeScale = 20.0f;

	// While our pause is on, lets time run as long as a menu that hangs on a zero timescale is open (loading, sleep and
	// wait, Pip-Boy). A zero timescale set elsewhere is left alone.
	void InstallGameTimeMenuGuard();

	void PauseGameTime();
	void ResumeGameTime();
	bool IsGameTimePaused() noexcept;
	// The scale restored on resume while paused.
	std::optional<float> GetTimeScale();
	void SetTimeScale(float a_scale);
	void ResetTimeScale();

	std::optional<float> GetGameHour();
	void SetGameHour(float a_hour);
}
