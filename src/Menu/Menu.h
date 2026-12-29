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
		[[nodiscard]] float GetInterfaceScale() const noexcept { return _interfaceScale; }
		[[nodiscard]] float GetBackdrop() const noexcept { return _backdrop; }
		[[nodiscard]] bool FadesWhileDragging() const noexcept { return _fadeWhileDragging; }
		[[nodiscard]] bool KeepsStyleOnPreset() const noexcept { return _keepStyleOnPreset; }
		[[nodiscard]] const std::string& GetBugReportDirectory() const noexcept { return _bugReportDirectory; }
		void SetDeveloperMode(bool a_enabled);
		void SetLanguageMode(std::string a_mode);
		void SetToggleKey(std::string a_key);
		void SetDrawerSide(std::string a_side);
		void SetInterfaceScale(float a_scale);
		// Saves only when a_save is set, so a drag writes the file once.
		void SetBackdrop(float a_strength, bool a_save);
		void SetFadeWhileDragging(bool a_enabled);
		void SetKeepStyleOnPreset(bool a_enabled);
		void SetPerformanceReadout(bool a_visible);
		void SetBugReportDirectory(std::string a_directory);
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
		float _interfaceScale{ 1.0f };
		float _backdrop{ 1.0f };
		bool _fadeWhileDragging{ true };
		bool _keepStyleOnPreset{ true };
		bool _performanceReadout{ false };
		bool _developerMode{ false };
		std::string _bugReportDirectory;
	};
}
