#pragma once

#include "Menu/DebugViewSelection.h"

#include <DearModdingUI/Client.h>

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <toml++/toml.hpp>
#include <unordered_map>
#include <vector>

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
		[[nodiscard]] bool UseNativeUI() const noexcept { return _uiBackend != "dmui"; }
		[[nodiscard]] const std::string& GetToggleKey() const noexcept { return _toggleKey; }
		[[nodiscard]] const std::string& GetDrawerSide() const noexcept { return _drawerSide; }
		[[nodiscard]] bool IsDrawerRight() const noexcept { return _drawerSide == "right"; }
		void SetDeveloperMode(bool a_enabled);
		void SetLanguageMode(std::string a_mode);
		void SetToggleKey(std::string a_key);
		void SetDrawerSide(std::string a_side);
		void ApplyDebugViewSelections();
		void SelectDebugView(const Feature& a_feature, std::string_view a_view);
		void DrawDebugViewSelector(const Feature& a_feature);

		void DrawHome(dmui::Client& a_client);
		void DrawAdvanced(dmui::Client& a_client);
		void DrawPresets(dmui::Client& a_client);
		void DrawChangelog(dmui::Client& a_client);
		void ObserveHostFrame(dmui::Client& a_client);
		void OnHostDeviceReady() noexcept;

		void RequestClearShaderCache() noexcept;
		void RequestClearRenderDocCaptures() noexcept;
		void ReleaseDebugImages() noexcept;

		static void ShowToast(
			std::string a_text,
			double a_durationSec = 3.0,
			DMUI_StatusSeverity a_severity = DMUI_STATUS_SEVERITY_INFO,
			std::string a_title = {});

	private:
		Menu();

		class StartupLoadSnapshot
		{
		public:
			void Capture(const toml::table& a_root);
			[[nodiscard]] bool RequiresRestart(std::string_view a_key, bool a_requested) const;

		private:
			std::unordered_map<std::string, bool> _loads;
		};

		enum class ImageImportFailure : std::uint8_t
		{
			kNone,
			kTransient,
			kPermanent
		};

		[[nodiscard]] static bool ShouldImportImage(
			bool a_hasHandle,
			ImageImportFailure a_previousFailure,
			bool a_sourceChanged,
			bool a_querySucceeded,
			bool a_imageReady,
			bool a_retryDue) noexcept;

		enum class ClearRequest : std::uint8_t
		{
			kNone,
			kClearCache,
			kClearRenderDocCaptures
		};

		struct DebugImage
		{
			ID3D11ShaderResourceView* source{};
			std::uint32_t width{};
			std::uint32_t height{};
			std::uint64_t generation{};
			std::uint64_t retryAfterFrame{};
			ImageImportFailure importFailure{
				ImageImportFailure::kNone
			};
			std::optional<DMUI_Result> loggedFailure;
			dmui::ImageResource image;
		};

		struct StylePreviewImage
		{
			std::uint64_t generation{};
			bool attempted{};
			dmui::ImageResource image;
		};

		void SetDebugViewSelection(const Feature& a_feature, std::string_view a_view);
		void DrawStylePreview(dmui::Client& a_client, std::string_view a_styleId, const std::string& a_previewFile, float a_width, const char* a_fallbackTitle);
		void DrawLanguageSelector(dmui::Client& a_client, const char* a_id);
		void DrawQuickColorStyle(dmui::Client& a_client);
		void DrawQuickGraphicsAndModules(dmui::Client& a_client);
		void DrawColorStyleGallery(dmui::Client& a_client);
		void DrawWhatsNew(dmui::Client& a_client);
		void DrawCompatibility(dmui::Client& a_client);
		void DrawFeatureOverview(dmui::Client& a_client);
		void DrawLinks(dmui::Client& a_client);
		void DrawFaq(dmui::Client& a_client);
		void DrawBulletList(dmui::Client& a_client, const std::vector<std::string>& a_items);
		void DrawShaderSettings(dmui::Client& a_client);
		void DrawDebugTexture(dmui::Client& a_client, const Feature& a_feature);
		void StartDialog(
			dmui::Client& a_client,
			const DMUI_DialogDescriptor& a_descriptor,
			dmui::DialogSession::Submit a_submit);
		// Posted to the frame boundary; failures surface as a toast.
		static void ClearShaderCache();
		bool DrawRestartRequired(dmui::Client& a_client, std::string_view a_operation);
		bool CheckHostResult(
			dmui::Client& a_client,
			bool a_succeeded,
			std::string_view a_operation);

		debug_view::SelectionState _debugViews;
		StartupLoadSnapshot _startupLoads;
		std::string _languageMode{ "auto" };
		std::string _uiBackend{ "native" };
		std::string _toggleKey{ "Shift+F2" };
		std::string _drawerSide{ "left" };
		bool _developerMode{ false };
		bool _startupDeveloperMode{ false };
		bool _keepColorStyleOnPreset{ true };
		int _styleGalleryFilter{ 0 };  // 0 All, 1 Builtin Parametric, 2 Film LUT, 3 Custom
		std::unordered_map<std::string, DebugImage> _debugImages;
		std::unordered_map<std::string, StylePreviewImage> _stylePreviews;
		std::unordered_map<std::string, DMUI_Result> _hostCallFailures;
		dmui::DialogSession _dialog;
		std::atomic<ClearRequest> _clearRequested{ ClearRequest::kNone };
		std::uint64_t _hostFrameSerial{};
		std::uint64_t _debugImageGeneration{};
	};
}
