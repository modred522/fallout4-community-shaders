#pragma once

#include "UI/NativeWidgetsBridge.h"
#include "UI/PanelCatalog.h"
#include "UI/Widgets.h"

#include <d3d11.h>

#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace cs
{
	class Feature;
	struct PresetMeta;
}

namespace cs::ui
{
	// What the overlay measures each frame.
	struct PanelStatus
	{
		float fps{};
		float frameMs{};
		float fgMultiplier{ 1.0f };
		float vramGB{};
		bool vramKnown{};
		bool right{};
		// 0 hidden, 1 fully open.
		float reveal = 1.0f;
		ID3D11ShaderResourceView* styleAtlas{};

		[[nodiscard]] std::vector<widgets::Figure> Figures() const;
	};

	// The settings panel at the screen edge: navigation, the open page, search and the description strip.
	class Panel
	{
	public:
		static Panel& Get() noexcept;

		void Draw(const PanelStatus& a_status) noexcept;

		// Any thread. The page opens on the next frame; false for an unknown id. "search:<text>" opens the results.
		bool SelectPage(std::string_view a_id) noexcept;
		void FocusSearch() noexcept { _focusRequested.store(true, std::memory_order_release); }

		// Interface thread only.
		[[nodiscard]] bool IsSearching() const noexcept { return _search[0] != '\0'; }
		void ClearSearch() noexcept { _search[0] = '\0'; }

		[[nodiscard]] bool ShowsDeveloperPage() const noexcept { return _developerPage.load(std::memory_order_acquire); }
		[[nodiscard]] bool ShowsBugReportPage() const noexcept { return _bugReportPage.load(std::memory_order_acquire); }

		// Posts every module's unfinished edits; the overlay calls it when the panel closes.
		static void CommitAllEdits() noexcept;

	private:
		Panel() = default;

		// ---- Panel.cpp ----
		void TakeRequests();
		void CollectModules();
		void CountChanges();
		void Open(const catalog::Page& a_page);
		// Opens the page holding a section and scrolls to it.
		void Go(std::string_view a_feature, std::string_view a_section = {});
		[[nodiscard]] bool Available(const catalog::Page& a_page) const;
		[[nodiscard]] Feature* Find(std::string_view a_feature) const noexcept;
		// A module that is not running: not loaded, held back by another mod, or stopped by an error.
		[[nodiscard]] Feature* Resting(std::string_view a_feature) const noexcept;
		[[nodiscard]] int Changed(std::string_view a_feature) const noexcept;

		void DrawHeader(float a_navX, float a_right, float a_y);
		void DrawRule(float a_x, float a_top, float a_bottom);
		void DrawNav();
		void DrawContent();
		// Returns where the text ends.
		float DrawDescription(float a_x, float a_y, float a_width);
		void DrawFooter(float a_x, float a_y);
		void DrawModulePage(const catalog::Page& a_page);
		void DrawBlock(const catalog::Block& a_block, bool a_isPage);
		// The page's resting modules: why, and how to start them.
		void DrawResting(const catalog::Page& a_page);
		void DrawOther();
		void DrawMatches();
		void DrawChanged();
		void DrawTitle(std::string_view a_name);
		void DrawAnchors(const catalog::Page& a_page);
		void DrawGroupHeading(const Feature& a_feature, std::string_view a_section, std::string_view a_title, bool a_withModule);
		static void Run(Feature& a_feature, const native::PassSpec& a_spec);

		// ---- PanelHome.cpp ----
		void DrawOverview();
		void DrawPresets();
		void DrawModuleGrid();
		void DrawColorHead();
		void DrawReadoutSwitch();
		void DrawBugReport();
		void DrawPanelSettings();
		void DrawDeveloper();

		// ---- PanelWeather.cpp ----
		void DrawWeather();

		static void SetEnabled(Feature& a_feature, bool a_enabled);
		static void RestoreDefaults(Feature& a_feature);
		static void ApplyPreset(const PresetMeta& a_preset);

		PanelStatus _status{};
		const catalog::Page* _page{};
		std::unordered_map<std::string_view, Feature*> _modules;
		std::unordered_map<std::string_view, Feature*> _resting;
		// Active modules the catalogue does not list.
		std::vector<Feature*> _others;
		std::unordered_map<std::string_view, int> _changed;
		int _changedTotal{};
		double _countedAt = -10.0;
		char _search[96]{};
		std::string _scrollToModule;
		// When the open page came up, and which it was; its content fades in.
		double _shownAt = -10.0;
		std::string _shown;

		// Overview.
		bool _namingPreset{};
		bool _focusPresetName{};
		char _presetName[64]{};

		// Time and weather.
		int _weatherKind{};  // 0 all, then the filter's order
		bool _weatherInstant{ true };
		char _weatherSearch[96]{};
		// Values just set, shown until the engine has taken them.
		float _hourDraft{ 12.0f };
		float _timeScaleDraft{ 20.0f };
		double _hourHeldUntil{};
		double _timeScaleHeldUntil{};

		std::mutex _requestMutex;
		std::optional<std::string> _requestedPage;
		std::atomic_bool _focusRequested{ false };
		std::atomic_bool _developerPage{ false };
		std::atomic_bool _bugReportPage{ false };

		// Bug Report page state.
		int _bugCategory{ 0 };
		char _bugDescription[2048]{};
		char _bugOutputDir[512]{};
		bool _bugOutputDirLoaded{ false };
		bool _bugIncludeScreenshot{ true };
		bool _bugIncludeConfigLog{ true };
		bool _bugCopyPath{ true };
		bool _bugFocusDescription{ false };
	};
}
