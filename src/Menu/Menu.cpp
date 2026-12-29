#include "Menu/Menu.h"

#include "Feature.h"
#include "Log.h"
#include "Menu/I18n.h"
#include "Render/FrameDispatcher.h"
#include "Settings/FeatureConfig.h"
#include "Settings/SettingsRegistry.h"
#include "UI/NativeOverlay.h"

#include <algorithm>
#include <vector>

namespace
{
	auto* L = cs::log::Get("cs.menu");

	const cs::FeatureDebugView* ResolveDebugView(
		std::string_view a_feature,
		std::string_view a_view)
	{
		for (const auto* feature : cs::FeatureManager::Get().GetAll()) {
			if (!feature || feature->GetName() != a_feature)
				continue;
			const auto views = feature->GetDebugViews();
			const auto found = std::ranges::find(views, a_view, &cs::FeatureDebugView::id);
			return found == views.end() ? nullptr : &*found;
		}
		return nullptr;
	}
}

namespace cs
{
	Menu& Menu::Get()
	{
		static Menu instance;
		return instance;
	}

	void Menu::Load()
	{
		_debugViews.Clear();
		const auto root = feature_config::GetRoot();
		const auto selection = settings::ParseCoreSection(settings::core::kMenu, root, "menu");
		_languageMode = selection.language.empty() ? std::string(i18n::kLangAuto) : selection.language;
		_toggleKey = selection.toggleKey.empty() ? std::string("Shift+F2") : selection.toggleKey;
		_drawerSide = (selection.drawerSide == "right") ? std::string("right") : std::string("left");
		_developerMode = selection.developerMode;
		_interfaceScale = selection.interfaceScale;
		_backdrop = selection.backdrop;
		_fadeWhileDragging = selection.fadeWhileDragging;
		_keepStyleOnPreset = selection.keepStyleOnPreset;
		_performanceReadout = selection.performanceReadout;
		_bugReportDirectory = selection.bugReportDirectory;
		i18n::Initialize(_languageMode);
		ui::NativeOverlay::Get().SetToggleKey(_toggleKey);
		ui::NativeOverlay::Get().SetDrawerRight(_drawerSide == "right");
		ui::NativeOverlay::Get().SetPerfHudVisible(_performanceReadout);

		const auto* menu = root["menu"].as_table();
		if (!menu)
			return;
		if (const auto* previews = (*menu)["debug_view_previews"].as_table()) {
			for (const auto& [feature, node] : *previews) {
				if (const auto view = node.value<std::string>()) {
					_debugViews.Select(
						std::string(feature.str()),
						*view,
						FeatureDebugViewKind::kTexturePreview);
				} else {
					L->warn("menu.debug_view_previews.{} must be a string", feature.str());
				}
			}
		}
		if (!selection.debugViewFeature.empty() && !selection.debugView.empty()) {
			_debugViews.Select(
				std::move(selection.debugViewFeature),
				std::move(selection.debugView),
				FeatureDebugViewKind::kFullscreen);
		}
	}

	bool Menu::Save()
	{
		const auto& fullscreen = _debugViews.Fullscreen();
		auto menu = settings::SerializeFull(settings::core::kMenu, settings::core::Menu{
																	   .debugViewFeature = fullscreen.feature,
																	   .debugView = fullscreen.view,
																	   .language = _languageMode,
																	   .developerMode = _developerMode,
																	   .toggleKey = _toggleKey,
																	   .drawerSide = _drawerSide,
																	   .interfaceScale = _interfaceScale,
																	   .backdrop = _backdrop,
																	   .fadeWhileDragging = _fadeWhileDragging,
																	   .keepStyleOnPreset = _keepStyleOnPreset,
																	   .performanceReadout = _performanceReadout,
																	   .bugReportDirectory = _bugReportDirectory });
		toml::table previews;
		for (const auto& [feature, view] : _debugViews.Previews())
			previews.insert_or_assign(feature, view);
		menu.insert_or_assign("debug_view_previews", std::move(previews));

		const auto result = feature_config::UpdateTopLevelSection("menu", menu);
		if (!result) {
			L->warn("Failed to save menu configuration: {}", result.error);
			return false;
		}
		return true;
	}

	void Menu::SetDeveloperMode(bool a_enabled)
	{
		if (_developerMode == a_enabled)
			return;
		_developerMode = a_enabled;
		(void)Save();
	}

	void Menu::SetLanguageMode(std::string a_mode)
	{
		i18n::SetLanguageMode(a_mode);
		_languageMode = i18n::GetLanguageMode();
		(void)Save();
	}

	void Menu::SetToggleKey(std::string a_key)
	{
		if (a_key.empty())
			a_key = "Shift+F2";
		if (_toggleKey == a_key)
			return;
		_toggleKey = std::move(a_key);
		ui::NativeOverlay::Get().SetToggleKey(_toggleKey);
		(void)Save();
	}

	void Menu::SetDrawerSide(std::string a_side)
	{
		const std::string normalized = (a_side == "right") ? std::string("right") : std::string("left");
		if (_drawerSide == normalized)
			return;
		_drawerSide = normalized;
		ui::NativeOverlay::Get().SetDrawerRight(_drawerSide == "right");
		(void)Save();
	}

	void Menu::SetInterfaceScale(float a_scale)
	{
		if (_interfaceScale == a_scale)
			return;
		_interfaceScale = a_scale;
		(void)Save();
	}

	void Menu::SetBackdrop(float a_strength, bool a_save)
	{
		_backdrop = a_strength;
		if (a_save)
			(void)Save();
	}

	void Menu::SetFadeWhileDragging(bool a_enabled)
	{
		if (_fadeWhileDragging == a_enabled)
			return;
		_fadeWhileDragging = a_enabled;
		(void)Save();
	}

	void Menu::SetKeepStyleOnPreset(bool a_enabled)
	{
		if (_keepStyleOnPreset == a_enabled)
			return;
		_keepStyleOnPreset = a_enabled;
		(void)Save();
	}

	void Menu::SetPerformanceReadout(bool a_visible)
	{
		ui::NativeOverlay::Get().SetPerfHudVisible(a_visible);
		if (_performanceReadout == a_visible)
			return;
		_performanceReadout = a_visible;
		(void)Save();
	}

	void Menu::SetBugReportDirectory(std::string a_directory)
	{
		if (_bugReportDirectory == a_directory)
			return;
		_bugReportDirectory = std::move(a_directory);
		(void)Save();
	}

	void Menu::ApplyDebugViewSelections()
	{
		debug_view::SelectionState valid;
		const auto& fullscreen = _debugViews.Fullscreen();
		if (!fullscreen.Empty()) {
			const auto* view = ResolveDebugView(fullscreen.feature, fullscreen.view);
			if (view && view->kind == FeatureDebugViewKind::kFullscreen) {
				valid.Select(
					fullscreen.feature,
					fullscreen.view,
					FeatureDebugViewKind::kFullscreen);
			}
		}
		for (const auto& [feature, viewId] : _debugViews.Previews()) {
			const auto* view = ResolveDebugView(feature, viewId);
			if (view && view->kind == FeatureDebugViewKind::kTexturePreview)
				valid.Select(feature, viewId, FeatureDebugViewKind::kTexturePreview);
		}

		_debugViews = std::move(valid);
		render::PostToFrame([this] {
			std::vector<FeatureDebugSelection> selections;
			if (!_debugViews.Fullscreen().Empty()) {
				selections.push_back({ .feature = _debugViews.Fullscreen().feature,
					.view = _debugViews.Fullscreen().view });
			}
			for (const auto& [feature, view] : _debugViews.Previews())
				selections.push_back({ .feature = feature, .view = view });
			if (FeatureManager::Get().ApplyDebugViews(selections))
				return;
			L->warn("Invalid debug-view state; disabling debug views");
			_debugViews.Clear();
			FeatureManager::Get().ApplyDebugViews({});
		});
	}

	void Menu::SelectDebugView(const Feature& a_feature, std::string_view a_view)
	{
		if (a_view.empty()) {
			_debugViews.ClearFeature(a_feature.GetName());
		} else {
			const auto views = a_feature.GetDebugViews();
			const auto selected = std::ranges::find(views, a_view, &FeatureDebugView::id);
			if (selected == views.end())
				return;
			_debugViews.Select(
				std::string(a_feature.GetName()),
				std::string(a_view),
				selected->kind);
		}
		ApplyDebugViewSelections();
	}

	void Menu::ShowToast(
		std::string a_text,
		double a_durationSec,
		ui::ToastSeverity a_severity,
		std::string a_title)
	{
		if (a_text.empty())
			return;
		auto tone = ui::NativeOverlay::ToastTone::kInfo;
		switch (a_severity) {
		case ui::ToastSeverity::kSuccess:
			tone = ui::NativeOverlay::ToastTone::kSuccess;
			break;
		case ui::ToastSeverity::kWarning:
			tone = ui::NativeOverlay::ToastTone::kWarning;
			break;
		case ui::ToastSeverity::kError:
			tone = ui::NativeOverlay::ToastTone::kError;
			break;
		case ui::ToastSeverity::kInfo:
		default:
			tone = ui::NativeOverlay::ToastTone::kInfo;
			break;
		}
		const std::string body = a_title.empty() ? a_text : (a_title + ": " + a_text);
		ui::NativeOverlay::Get().AddToast(body, a_durationSec, tone);
	}
}
