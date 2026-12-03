#pragma once

#include <string_view>

namespace RE
{
	class TESForm;
}

namespace cs::engine
{
	// FO4 drops most editor IDs; tracked types are cached as they load, so this runs at plugin load.
	void InstallEditorIDCache();

	// After data load: how many weathers got an editor ID (a warning when none did).
	void LogWeatherEditorIDs();

	// Empty for untracked or unnamed forms.
	std::string_view GetEditorID(const RE::TESForm* a_form) noexcept;
}
