#pragma once

#include "Menu/DebugViewSelection.h"
#include "Menu/SettingField.h"

#include <string>
#include <string_view>

namespace cs
{
	class Feature;

	class Menu
	{
	public:
		static Menu& Get();

		void Load();
		bool Save();
		[[nodiscard]] bool IsDeveloperMode() const noexcept { return _developerMode; }
		[[nodiscard]] const std::string& GetToggleKey() const noexcept { return _toggleKey; }
		[[nodiscard]] const std::string& GetDrawerSide() const noexcept { return _drawerSide; }
		[[nodiscard]] bool IsDrawerRight() const noexcept { return _drawerSide == "right"; }
		void SetDeveloperMode(bool a_enabled);
		void SetLanguageMode(std::string a_mode);
		void SetToggleKey(std::string a_key);
		void SetDrawerSide(std::string a_side);
		void ApplyDebugViewSelections();
		void SelectDebugView(const Feature& a_feature, std::string_view a_view);

		static void ShowToast(
			std::string a_text,
			double a_durationSec = 3.0,
			ui::ToastSeverity a_severity = ui::ToastSeverity::kInfo,
			std::string a_title = {});

	private:
		Menu() = default;

		debug_view::SelectionState _debugViews;
		std::string _languageMode{ "auto" };
		std::string _toggleKey{ "Shift+F2" };
		std::string _drawerSide{ "left" };
		bool _developerMode{ false };
	};
}
