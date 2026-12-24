#include "Menu/Menu.h"

#include "BuildIdentity.h"
#include "Compat/Compat.h"
#include "Feature.h"
#include "Host/HostClient.h"
#include "Log.h"
#include "Menu/I18n.h"
#include "Menu/Section.h"
#include "Menu/SettingsLayout.h"
#include "PerformanceOverlay.h"
#include "Plugin.h"
#include "PostProcessing.h"
#include "Render/Engine.h"
#include "Render/FrameAnnotations.h"
#include "Render/FrameDispatcher.h"
#include "Render/ShaderCacheClear.h"
#include "Render/ShaderInjection.h"
#include "RenderDoc.h"
#include "Settings/FeatureConfig.h"
#include "Settings/LiveSettings.h"
#include "Settings/PresetManager.h"
#include "Settings/SettingsRegistry.h"
#include "Telemetry/Telemetry.h"
#include "UI/NativeOverlay.h"
#include "Utils/CSUtil.h"
#include "Utils/PathUtf8.h"
#include "Utils/ShaderCache/CacheStorage.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <format>
#include <ranges>
#include <span>
#include <vector>

#include <d3d11.h>

namespace
{
	auto* L = cs::log::Get("cs.menu");

	constexpr std::string_view kPresetRoot =
		"Data\\F4SE\\Plugins\\FO4CommunityShaders\\Presets";
	constexpr std::uint64_t kImageRetryFrames = 60;
	void SaveShaderOwnership(const cs::feature_config::ShaderOwnershipConfig& a_config)
	{
		toml::table targets;
		for (const auto& target : cs::engine::GetShaderInjectionTargets())
			targets.insert(target.name, a_config.targets[target.id]);
		const auto saved = cs::feature_config::UpdateTopLevelSection(
			"shader_ownership", toml::table{ { "enable_shaders", a_config.enableShaders }, { "targets", std::move(targets) } });
		if (saved)
			cs::render::PostToFrame([config = a_config] { cs::FeatureManager::Get().ApplyShaderOwnership(config); });
		else
			L->warn("Failed to save shader ownership: {}", saved.error);
	}

	const std::array kLogLevelOptions{
		dmui::ChoiceOption<spdlog::level::level_enum>{
			spdlog::level::trace, "Trace", "trace" },
		dmui::ChoiceOption<spdlog::level::level_enum>{
			spdlog::level::debug, "Debug", "debug" },
		dmui::ChoiceOption<spdlog::level::level_enum>{
			spdlog::level::info, "Info", "info" },
		dmui::ChoiceOption<spdlog::level::level_enum>{
			spdlog::level::warn, "Warn", "warn" },
		dmui::ChoiceOption<spdlog::level::level_enum>{
			spdlog::level::err, "Error", "error" },
		dmui::ChoiceOption<spdlog::level::level_enum>{
			spdlog::level::critical, "Critical", "critical" },
		dmui::ChoiceOption<spdlog::level::level_enum>{
			spdlog::level::off, "Off", "off" }
	};

	void OpenFileLocation(dmui::Client& a_client, const std::filesystem::path& a_file)
	{
		std::error_code error;
		const auto absolute = std::filesystem::absolute(a_file, error);
		if (error) {
			L->warn(
				"Cannot make the folder action's file path absolute: {}",
				error.message());
			cs::Menu::ShowToast(
				"Could not prepare the file location; see log.",
				4.0,
				DMUI_STATUS_SEVERITY_ERROR);
			return;
		}

		const auto target = cs::util::PathToUtf8(absolute);

		std::uint32_t nativeError{};
		if (!a_client.OpenExternal({ .targetKind = DMUI_EXTERNAL_TARGET_VIRTUAL_FILE_PARENT,
									   .target = target.c_str() },
				&nativeError)) {
			const auto result = a_client.LastResult();
			L->warn(
				"Cannot open the containing folder of '{}': {} (native error {})",
				target, DMUI_ResultToString(result), nativeError);
			cs::Menu::ShowToast(
				std::format("Could not open the folder: {}. See log.", DMUI_ResultToString(result)),
				4.0,
				DMUI_STATUS_SEVERITY_ERROR);
		}
	}

	dmui::TextTone StatusTone(DMUI_StatusSeverity a_severity)
	{
		switch (a_severity) {
		case DMUI_STATUS_SEVERITY_SUCCESS:
			return dmui::TextTone::kStatusSuccess;
		case DMUI_STATUS_SEVERITY_WARNING:
			return dmui::TextTone::kStatusWarning;
		case DMUI_STATUS_SEVERITY_ERROR:
			return dmui::TextTone::kStatusError;
		default:
			return dmui::TextTone::kStatusInfo;
		}
	}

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
	void Menu::StartupLoadSnapshot::Capture(const toml::table& a_root)
	{
		_loads.clear();
		if (const auto* features = a_root["features"].as_table()) {
			for (const auto& [key, node] : *features) {
				if (const auto* feature = node.as_table())
					_loads.emplace(std::string(key.str()), (*feature)["load"].value_or(false));
			}
		}
	}

	bool Menu::StartupLoadSnapshot::RequiresRestart(
		std::string_view a_key, bool a_requested) const
	{
		const auto found = _loads.find(std::string(a_key));
		const bool atStartup = found != _loads.end() && found->second;
		return a_requested != atStartup;
	}

	bool Menu::ShouldImportImage(
		bool a_hasHandle,
		ImageImportFailure a_previousFailure,
		bool a_sourceChanged,
		bool a_querySucceeded,
		bool a_imageReady,
		bool a_retryDue) noexcept
	{
		return a_sourceChanged ||
		       (a_hasHandle && (!a_querySucceeded || !a_imageReady)) ||
		       (!a_hasHandle &&
				   (a_previousFailure == ImageImportFailure::kNone ||
					   (a_previousFailure == ImageImportFailure::kTransient &&
						   a_retryDue)));
	}

	Menu::Menu()
	{
		// The client must outlive the menu's owned dialog session.
		(void)host::HostClient::Get();
	}

	Menu& Menu::Get()
	{
		static Menu instance;
		return instance;
	}

	void Menu::Load()
	{
		_debugViews.Clear();
		const auto root = feature_config::GetRoot();
		_startupLoads.Capture(root);
		const auto selection = settings::ParseCoreSection(settings::core::kMenu, root, "menu");
		_languageMode = selection.language.empty() ? std::string(i18n::kLangAuto) : selection.language;
		_uiBackend = selection.uiBackend.empty() ? std::string("native") : selection.uiBackend;
		_toggleKey = selection.toggleKey.empty() ? std::string("Shift+F2") : selection.toggleKey;
		_drawerSide = (selection.drawerSide == "right") ? std::string("right") : std::string("left");
		_developerMode = selection.developerMode;
		_startupDeveloperMode = _developerMode;
		i18n::Initialize(_languageMode);
		ui::NativeOverlay::Get().SetToggleKey(_toggleKey);
		ui::NativeOverlay::Get().SetDrawerRight(_drawerSide == "right");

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
																	   .uiBackend = _uiBackend,
																	   .toggleKey = _toggleKey,
																	   .drawerSide = _drawerSide });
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

	void Menu::SetDebugViewSelection(const Feature& a_feature, std::string_view a_view)
	{
		SelectDebugView(a_feature, a_view);
		(void)Save();
	}

	void Menu::SelectDebugView(const Feature& a_feature, std::string_view a_view)
	{
		_debugImages.erase(std::string(a_feature.GetName()));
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

	void Menu::DrawDebugViewSelector(const Feature& a_feature)
	{
		const auto views = a_feature.GetDebugViews();
		if (views.empty())
			return;

		const auto selectedId = _debugViews.SelectedView(a_feature.GetName());
		std::vector<dmui::ChoiceOption<std::string>> options;
		options.reserve(views.size() + 1);
		options.push_back({ {}, "Off", "off" });
		for (const auto& view : views) {
			options.push_back({ std::string(view.id),
				std::string(view.label),
				std::string(view.id) });
		}
		const auto choiceId = std::format("feature-debug-view-{}", a_feature.GetName());
		const auto selection = dmui::DrawChoice<std::string>(
			choiceId.c_str(),
			std::string(selectedId),
			std::span<const dmui::ChoiceOption<std::string>>{ options },
			"Unavailable",
			"Debug visualization");
		if (selection.changed)
			SetDebugViewSelection(a_feature, *selection.selected);
		DrawDebugTexture(host::HostClient::Get().Client(), a_feature);
	}

	void Menu::DrawDebugTexture(dmui::Client& a_client, const Feature& a_feature)
	{
		const auto views = a_feature.GetDebugViews();
		const auto selectedId = _debugViews.SelectedView(a_feature.GetName());
		const auto selected = std::ranges::find(views, selectedId, &FeatureDebugView::id);
		if (selected == views.end())
			return;
		if (selected->kind == FeatureDebugViewKind::kFullscreen) {
			dmui::ui::TextWrapped(
				"Close the menu to inspect it.");
			return;
		}
		if (!selected->textureProvider)
			return;

		const auto texture = selected->textureProvider(a_feature);
		if (!texture.texture || texture.width == 0 || texture.height == 0) {
			dmui::ui::TextDisabled(
				"%.*s",
				static_cast<int>(texture.unavailableText.size()),
				texture.unavailableText.data());
			_debugImages.erase(std::string(a_feature.GetName()));
			return;
		}
		auto& cached = _debugImages[std::string(a_feature.GetName())];
		const bool generationChanged =
			cached.generation != _debugImageGeneration;
		const bool sourceChanged =
			generationChanged ||
			cached.source != texture.texture ||
			cached.width != texture.width ||
			cached.height != texture.height;
		std::optional<DMUI_ImageInfo> imageInfo;
		bool querySucceeded = true;
		if (cached.image.Handle() && !sourceChanged) {
			if (_hostFrameSerial < cached.retryAfterFrame) {
				dmui::ui::TextDisabled("Preview unavailable. See FO4CommunityShaders.log.");
				return;
			}
			imageInfo = a_client.QueryImage(cached.image.Handle());
			querySucceeded = imageInfo.has_value();
			if (!querySucceeded) {
				const auto result = a_client.LastResult();
				if (!cached.loggedFailure || *cached.loggedFailure != result) {
					L->warn(
						"Debug image query failed for {}: {}",
						a_feature.GetName(),
						DMUI_ResultToString(result));
					cached.loggedFailure = result;
				}
			} else {
				cached.loggedFailure.reset();
			}
		}
		if (ShouldImportImage(
				static_cast<bool>(cached.image.Handle()),
				cached.importFailure,
				sourceChanged,
				querySucceeded,
				imageInfo && imageInfo->status == DMUI_IMAGE_STATUS_READY,
				_hostFrameSerial >= cached.retryAfterFrame)) {
			const auto previousFailure =
				sourceChanged ? std::optional<DMUI_Result>{} : cached.loggedFailure;
			cached = {};
			cached.loggedFailure = previousFailure;
			auto imported = a_client.ImportD3D11Image(
				texture.texture, texture.width, texture.height);
			if (!imported) {
				cached.source = texture.texture;
				cached.width = texture.width;
				cached.height = texture.height;
				cached.generation = _debugImageGeneration;
				const auto result = a_client.LastResult();
				cached.importFailure =
					result == DMUI_RESULT_UNSUPPORTED_RESOURCE ||
							result == DMUI_RESULT_INVALID_ARGUMENT ?
						ImageImportFailure::kPermanent :
						ImageImportFailure::kTransient;
				cached.retryAfterFrame = _hostFrameSerial + kImageRetryFrames;
				if (!cached.loggedFailure || *cached.loggedFailure != result) {
					D3D11_SHADER_RESOURCE_VIEW_DESC descriptor{};
					texture.texture->GetDesc(&descriptor);
					winrt::com_ptr<ID3D11Device> sourceDevice;
					texture.texture->GetDevice(sourceDevice.put());
					// The host rejects views created on another device.
					L->warn(
						"Debug image import failed for {} view {}: {} (result={}, format={}, dimension={}, device={}, renderer={})",
						a_feature.GetName(),
						selectedId,
						DMUI_ResultToString(result),
						result,
						static_cast<unsigned>(descriptor.Format),
						static_cast<unsigned>(descriptor.ViewDimension),
						static_cast<const void*>(sourceDevice.get()),
						static_cast<const void*>(cs::engine::GetDevice()));
					cached.loggedFailure = result;
				}
				dmui::ui::TextDisabled(
					"Preview unavailable. See FO4CommunityShaders.log.");
				return;
			}
			cached.source = texture.texture;
			cached.width = texture.width;
			cached.height = texture.height;
			cached.generation = _debugImageGeneration;
			cached.image = std::move(*imported);
		}
		if (cached.importFailure != ImageImportFailure::kNone) {
			dmui::ui::TextDisabled(
				"Preview unavailable. See FO4CommunityShaders.log.");
			return;
		}

		const DMUI_ImageDrawOptions options{
			{ (std::max)(1.0f, dmui::ui::GetContentRegionAvail().x), 0.0f },
			{ 0.0f, 0.0f },
			{ 1.0f, 1.0f },
			{ 1.0f, 1.0f, 1.0f, 1.0f },
			1u,
			0u
		};
		if (!dmui::ui::Image(cached.image.Handle(), options)) {
			L->warn(
				"Debug image draw failed for {}: {}",
				a_feature.GetName(),
				DMUI_ResultToString(dmui::ui::LastResult()));
		}
	}

	void Menu::DrawStylePreview(
		dmui::Client& a_client,
		std::string_view a_styleId,
		const std::string& a_previewFile,
		float a_width,
		const char* a_fallbackTitle)
	{
		const float width = (std::max)(80.0f, a_width);
		const float height = width * (9.0f / 16.0f);

		// Fast path: all 15 built-in styles share a single 5x3 preview atlas (styles_atlas.png),
		// consuming only 1 DearModdingUI image handle so all 15 gallery cards render simultaneously.
		static constexpr std::array<std::string_view, 15> kAtlasOrder{
			"natural_aces", "wasteland_cinema", "boston_autumn", "bleach_bypass", "crisp_photography",
			"classic_commonwealth", "nordic_overcast", "vibrant_nextgen", "lut_kodak_2383", "lut_fuji_3513",
			"lut_classic_chrome", "lut_portra_400", "lut_fuji_velvia", "lut_fuji_superia", "lut_trix_400"
		};
		int atlasIndex = -1;
		for (std::size_t i = 0; i < kAtlasOrder.size(); ++i) {
			if (kAtlasOrder[i] == a_styleId) {
				atlasIndex = static_cast<int>(i);
				break;
			}
		}

		const auto ensureLoaded = [&](const std::string& a_file) -> dmui::ImageHandle {
			if (a_file.empty())
				return {};
			auto& entry = _stylePreviews[a_file];
			if (entry.generation != _debugImageGeneration) {
				entry = {};
				entry.generation = _debugImageGeneration;
			}
			if (!entry.attempted) {
				entry.attempted = true;
				std::error_code ec;
				const auto relPath = std::filesystem::path(features::post_processing::kPreviewsFolder) /
				                     std::filesystem::path(a_file).filename();
				if (std::filesystem::is_regular_file(relPath, ec)) {
					const auto absPath = std::filesystem::absolute(relPath, ec);
					if (!ec) {
						const auto utf8 = cs::util::PathToUtf8(absPath);
						if (auto loaded = a_client.LoadImageFile(utf8.c_str()))
							entry.image = std::move(*loaded);
					}
				}
			}
			if (entry.image.Handle()) {
				const auto info = a_client.QueryImage(entry.image.Handle());
				if (info && info->status == DMUI_IMAGE_STATUS_READY)
					return entry.image.Handle();
			}
			return {};
		};

		if (atlasIndex >= 0) {
			if (const auto handle = ensureLoaded("styles_atlas.png")) {
				constexpr float kCols = 5.0f;
				constexpr float kRows = 3.0f;
				const int col = atlasIndex % 5;
				const int row = atlasIndex / 5;
				// Inset by 0.5 texel to prevent bilinear bleeding from neighboring atlas tiles.
				constexpr float kPadU = 0.5f / 1600.0f;
				constexpr float kPadV = 0.5f / 540.0f;
				const DMUI_ImageDrawOptions opts{
					{ width, height },
					{ static_cast<float>(col) / kCols + kPadU, static_cast<float>(row) / kRows + kPadV },
					{ static_cast<float>(col + 1) / kCols - kPadU, static_cast<float>(row + 1) / kRows - kPadV },
					{ 1.0f, 1.0f, 1.0f, 1.0f },
					0u,
					0u
				};
				(void)dmui::ui::Image(handle, opts);
				return;
			}
		}

		if (const auto handle = ensureLoaded(a_previewFile)) {
			(void)dmui::ui::Image(handle, { width, height });
			return;
		}
		dmui::ui::TextDisabled("[%s]", a_fallbackTitle ? a_fallbackTitle : a_previewFile.c_str());
	}

	void Menu::DrawLanguageSelector(dmui::Client& a_client, const char* a_id)
	{
		(void)a_client;
		const std::array options{
			dmui::ChoiceOption<std::string>{ "auto", i18n::Tr("Auto (Follow Game/OS)", "自动 (跟随系统/游戏)"), "auto" },
			dmui::ChoiceOption<std::string>{ "zh_CN", "简体中文", "zh_CN" },
			dmui::ChoiceOption<std::string>{ "en", "English", "en" }
		};
		const auto selection = dmui::DrawChoice<std::string>(
			a_id,
			_languageMode,
			std::span<const dmui::ChoiceOption<std::string>>{ options });
		if (selection.changed)
			SetLanguageMode(*selection.selected);
	}

	void Menu::DrawQuickColorStyle(dmui::Client& a_client)
	{
		auto* pp = features::PostProcessing::GetSingleton();
		if (!pp || !pp->IsActive())
			return;
		const bool zh = i18n::IsChinese();
		const ui::Section section{
			"home-quick-style",
			i18n::TrKey("$CS_Section_QuickStyle", "Quick Color Style & Live Compare", "快捷调色风格与实时分屏")
		};
		if (!section)
			return;

		const auto& cur = pp->CurrentSettings();
		const auto styles = pp->GetColorStyles();
		const auto* activeStyle = features::post_processing::FindColorStyle(styles, cur.colorStyle);
		const std::string activeName = activeStyle ? (zh ? activeStyle->nameZh : activeStyle->nameEn) :
		                                             std::string(zh ? "自然写实 (默认 ACES)" : "Natural ACES (Default)");

		const auto commitField = [pp](const char* a_key, auto a_val, bool a_persist) {
			toml::table patch;
			patch.insert(a_key, a_val);
			render::PostToFrame([pp, patch = std::move(patch), a_persist] {
				std::string err;
				(void)FeatureManager::Get().CommitLiveSettings(
					*pp, patch, settings::Scope::kImmediate,
					a_persist ? settings::Persist::kNow : settings::Persist::kNo,
					"Home::QuickStyle", err);
			});
		};

		// Style dropdown + action buttons
		dmui::ui::SetNextItemWidth((std::max)(220.0f, dmui::ui::GetContentRegionAvail().x * 0.56f));
		if (dmui::ui::BeginCombo(i18n::Tr("Color Style##home-style", "调色风格##home-style"), activeName.c_str())) {
			for (const auto& s : styles) {
				const bool selected = (cur.colorStyle == s.id);
				const std::string item = std::format("{}  [{}]##home-s-{}",
					zh ? s.nameZh : s.nameEn,
					zh ? s.tagZh : s.tagEn,
					s.id);
				if (dmui::ui::Selectable(item.c_str(), selected)) {
					const std::string chosenId = s.id;
					render::PostToFrame([pp, chosenId] { (void)pp->ApplyColorStyleId(chosenId); });
				}
				if (selected)
					dmui::ui::SetItemDefaultFocus();
			}
			dmui::ui::EndCombo();
		}
		dmui::ui::SameLine();
		if (dmui::ui::Button(i18n::Tr("Style Gallery...##home-gallery", "风格画廊...##home-gallery")))
			host::HostClient::Get().SelectPage(host::HostPageKind::kPresets);
		dmui::ui::SameLine();
		if (dmui::ui::Button(i18n::Tr("Reset##home-style-reset", "恢复默认##home-style-reset"))) {
			render::PostToFrame([pp] {
				(void)pp->ApplyColorStyleId(std::string(features::post_processing::kDefaultStyleId));
			});
		}

		if (activeStyle) {
			const auto& desc = zh ? activeStyle->descZh : activeStyle->descEn;
			if (!desc.empty())
				dmui::ui::TextDisabled("%s", desc.c_str());
		}

		// Side-by-side real in-game visual preview card (Default ACES vs Active Style)
		if (dmui::ui::BeginTable("home-style-preview-pair", 2, dmui::ui::TableFlags::kSizingStretchSame)) {
			dmui::ui::TableSetupColumn("left", dmui::ui::TableColumnFlags::kWidthStretch, 1.0f);
			dmui::ui::TableSetupColumn("right", dmui::ui::TableColumnFlags::kWidthStretch, 1.0f);
			dmui::ui::TableNextRow();
			(void)dmui::ui::TableSetColumnIndex(0);
			const float previewW = (std::min)(520.0f, (std::max)(180.0f, dmui::ui::GetContentRegionAvail().x - 12.0f));
			dmui::ui::TextDisabled("%s", zh ? "默认基准：自然写实 (ACES)" : "Baseline: Natural ACES");
			DrawStylePreview(a_client, features::post_processing::kDefaultStyleId, "natural_aces.png", previewW, "Default ACES");

			(void)dmui::ui::TableSetColumnIndex(1);
			const std::string rightTitle = std::format("{}: {}", zh ? "当前风格" : "Active Style", activeName);
			(void)dmui::DrawStyledText(a_client, rightTitle, { .tone = dmui::TextTone::kStatusSuccess });
			const std::string activePreview = activeStyle ? activeStyle->previewFile : std::string("natural_aces.png");
			DrawStylePreview(a_client, activeStyle ? std::string_view(activeStyle->id) : features::post_processing::kDefaultStyleId, activePreview, previewW, activeName.c_str());
			dmui::ui::EndTable();
		}

		// Quick sliders (5 everyday controls)
		dmui::ui::Spacing();
		auto quickSlider = [&](const char* a_label, const char* a_key, float a_cur, float a_min, float a_max, const char* a_fmt) {
			float v = a_cur;
			const bool changed = dmui::ui::SliderScalar<float>(a_label, &v, &a_min, &a_max, a_fmt);
			const bool done = dmui::ui::IsItemDeactivatedAfterEdit();
			if (changed || done)
				commitField(a_key, v, done);
		};
		quickSlider(i18n::Tr("Style Strength##hs-str", "风格强度##hs-str"), "StyleStrength", cur.styleStrength, 0.0f, 1.0f, "%.2f");
		quickSlider(i18n::Tr("Brightness (Exposure)##hs-exp", "画面亮度 (曝光)##hs-exp"), "ExposureCompensation", cur.exposureCompensation, -2.0f, 2.0f, "%+.2f EV");
		quickSlider(i18n::Tr("Contrast##hs-con", "对比度##hs-con"), "Contrast", cur.contrast, 0.5f, 1.5f, "%.2f");
		quickSlider(i18n::Tr("Saturation##hs-sat", "色彩饱和度##hs-sat"), "Saturation", cur.saturation, 0.0f, 1.8f, "%.2f");
		quickSlider(i18n::Tr("CAS Sharpening##hs-cas", "CAS 画面锐化##hs-cas"), "Sharpening", cur.sharpening, 0.0f, 1.0f, "%.2f");

		// Live Split-Screen toggle + divider position
		const bool splitOn = pp->IsSplitCompareEnabled();
		const char* splitBtn = splitOn ?
		                           i18n::Tr("Disable Live Split-Screen##home-split", "关闭实时分屏对比##home-split") :
		                           i18n::Tr("Live Split-Screen Compare (Left Default / Right Active)##home-split", "开启实时分屏对比 (左默认 / 右当前)##home-split");
		if (dmui::ui::Button(splitBtn)) {
			render::PostToFrame([pp, next = !splitOn] { pp->SetSplitCompareEnabled(next); });
		}
		if (splitOn) {
			dmui::ui::SameLine();
			dmui::ui::SetNextItemWidth(180.0f);
			float pos = pp->GetSplitComparePosition();
			constexpr float kMinPos = 0.05f;
			constexpr float kMaxPos = 0.95f;
			if (dmui::ui::SliderScalar<float>(i18n::Tr("Divider##home-split-pos", "分割线##home-split-pos"), &pos, &kMinPos, &kMaxPos, "%.0f%%")) {
				render::PostToFrame([pp, pos] { pp->SetSplitComparePosition(pos); });
			}
		}
	}

	void Menu::DrawQuickGraphicsAndModules(dmui::Client& a_client)
	{
		const bool zh = i18n::IsChinese();
		const ui::Section section{
			"home-quick-graphics",
			i18n::TrKey("$CS_Section_QuickGraphics", "Quick Graphics Tier & Core Modules", "快捷画质档位与核心特效")
		};
		if (!section)
			return;

		// One-click Graphics Tiers (preserving Color Style!)
		auto& presets = PresetManager::Get();
		dmui::ui::TextDisabled("%s", zh ? "一键画质档位（自动保留当前调色风格与外置超分 Mod）：" :
										  "One-click Graphics Tiers (preserves your active Color Style & external Upscaling Custom):");
		struct TierBtn
		{
			const char* id;
			const char* en;
			const char* zh;
		};
		constexpr std::array kTiers{
			TierBtn{ "b:ultra", "Ultra (Max Quality)", "极致画质 (Ultra)" },
			TierBtn{ "b:high", "High (Recommended)", "推荐均衡 (High)" },
			TierBtn{ "b:performance", "Performance (High FPS)", "高帧流畅 (Performance)" }
		};
		for (std::size_t i = 0; i < kTiers.size(); ++i) {
			if (i > 0)
				dmui::ui::SameLine();
			const auto* meta = presets.FindByIdentity(kTiers[i].id);
			const bool isActive = meta && presets.activeIdentity == meta->identity;
			const std::string label = std::format("{}{}##home-tier-{}",
				zh ? kTiers[i].zh : kTiers[i].en,
				isActive ? (zh ? " [当前]" : " [Active]") : "",
				i);
			const dmui::DisabledScope disabled{ !meta };
			if (dmui::ui::Button(label.c_str()) && meta) {
				render::PostToFrame([&presets, m = *meta] {
					std::string err;
					if (!presets.Apply(m, err, true))
						presets.lastError = err;
					else
						presets.lastError.clear();
				});
			}
		}

		// Compact 2-column grid of core live visual module switches (zero Upscaling/FG entries)
		dmui::ui::Spacing();
		static constexpr std::array<std::string_view, 8> kCoreModules{
			"Atmosphere", "PhysicalShadows", "GlobalIllumination", "WaterEffects",
			"WetnessEffects", "Skin", "ScreenSpaceReflections", "VanillaPBR"
		};
		if (dmui::ui::BeginTable("home-core-modules", 2, dmui::ui::TableFlags::kSizingStretchSame)) {
			dmui::ui::TableSetupColumn("c0", dmui::ui::TableColumnFlags::kWidthStretch, 1.0f);
			dmui::ui::TableSetupColumn("c1", dmui::ui::TableColumnFlags::kWidthStretch, 1.0f);
			for (const auto modName : kCoreModules) {
				Feature* target = nullptr;
				for (auto* f : FeatureManager::Get().GetRegisteredFeatures()) {
					if (f && f->GetName() == modName) {
						target = f;
						break;
					}
				}
				if (!target || !target->IsActive() || !target->SupportsEnableToggle())
					continue;
				(void)dmui::ui::TableNextColumn();
				bool on = target->IsSwitchedOn();
				const std::string lbl = std::format("{}##home-mod-{}",
					i18n::LocalizedFeatureName(target->GetName(), target->GetDisplayName()),
					target->GetName());
				if (dmui::ui::Checkbox(lbl.c_str(), &on)) {
					render::PostToFrame([target, on] {
						std::string err;
						(void)FeatureManager::Get().CommitLiveSettings(
							*target, toml::table{ { "enabled", on } },
							settings::Scope::kImmediate, settings::Persist::kNow,
							"Home::QuickModule", err);
					});
				}
			}
			// Performance Overlay (FPS HUD) quick toggle
			auto* overlay = features::PerformanceOverlay::GetSingleton();
			if (overlay && overlay->IsHealthy() && overlay->IsOverlayActive()) {
				(void)dmui::ui::TableNextColumn();
				bool showHud = host::HostClient::Get().IsOverlayVisible();
				const char* hudLbl = zh ? "显示性能监测浮窗 (FPS)##home-fps-hud" : "Show Performance Overlay (FPS)##home-fps-hud";
				if (dmui::ui::Checkbox(hudLbl, &showHud))
					host::HostClient::Get().SetOverlayVisible(showHud);
			}
			dmui::ui::EndTable();
		}
		(void)a_client;
	}

	void Menu::DrawHome(dmui::Client& a_client)
	{
		const bool zh = i18n::IsChinese();
		if (!CheckHostResult(
				a_client,
				dmui::DrawStyledText(
					a_client,
					i18n::TrKey("$CS_Title", "Fallout 4 Community Shaders", "辐射 4 社区着色器 (Community Shaders)"),
					{ .fontRole = DMUI_FONT_ROLE_TITLE }),
				"draw home title"))
			return;
		dmui::ui::TextDisabled("%s", i18n::TrKey(
										 "$CS_Subtitle",
										 "Next-generation physically based rendering, real-time color grading and atmosphere overhaul for Fallout 4.",
										 "次世代物理渲染、实时电影调色与大气水体全面增强面板。"));

		// Compact Hardware + VRAM + Live Language bar
		if (dmui::ui::BeginTable("home-top-status", 2, dmui::ui::TableFlags::kSizingStretchProp)) {
			dmui::ui::TableSetupColumn("hw", dmui::ui::TableColumnFlags::kWidthStretch, 0.65f);
			dmui::ui::TableSetupColumn("lang", dmui::ui::TableColumnFlags::kWidthStretch, 0.35f);
			dmui::ui::TableNextRow();
			(void)dmui::ui::TableSetColumnIndex(0);
			auto gpu = util::AdapterDescription(engine::GetDevice());
			if (const auto paren = gpu.find(" ("); paren != std::string::npos)
				gpu.resize(paren);
			dmui::ui::TextDisabled("%s: %s", zh ? "显卡" : "GPU", gpu.c_str());
			if (const auto mem = a_client.QueryVideoMemory(); mem && mem->budget > 0) {
				const float usedGb = static_cast<float>(mem->used) / (1024.0f * 1024.0f * 1024.0f);
				const float budgetGb = static_cast<float>(mem->budget) / (1024.0f * 1024.0f * 1024.0f);
				const float frac = std::clamp(usedGb / (std::max)(budgetGb, 0.1f), 0.0f, 1.0f);
				const std::string vramLabel = std::format("VRAM {:.1f} / {:.1f} GB", usedGb, budgetGb);
				dmui::ui::ProgressBar(frac, { -FLT_MIN, 0.0f }, vramLabel.c_str());
			}
			(void)dmui::ui::TableSetColumnIndex(1);
			dmui::ui::TextDisabled("%s", zh ? "界面语言 (Language)" : "Language (语言)");
			DrawLanguageSelector(a_client, "home-lang-choice");
			dmui::ui::EndTable();
		}

		DrawCompatibility(a_client);
		DrawQuickColorStyle(a_client);
		DrawQuickGraphicsAndModules(a_client);
		if (_developerMode) {
			DrawWhatsNew(a_client);
			DrawFeatureOverview(a_client);
		}
		DrawLinks(a_client);
		DrawFaq(a_client);
	}

	void Menu::DrawLinks(dmui::Client& a_client)
	{
		const ui::Section section{ "home-links", i18n::Tr("Project Links", "项目链接"), ui::Collapsible{} };
		if (!section)
			return;
		// Host icon data is immutable, so one lookup per icon suffices.
		static const char32_t githubGlyph =
			a_client.ResolveIconGlyph("GitHub", "github-logo").value_or(0);
		static const char32_t nexusGlyph =
			a_client.ResolveIconGlyph("Nexus Mods", "download-simple").value_or(0);
		static const char32_t discordGlyph =
			a_client.ResolveIconGlyph("Discord", "discord-logo").value_or(0);
		const std::array links{
			dmui::Link{
				.label = "GitHub",
				.external = {
					.targetKind = DMUI_EXTERNAL_TARGET_URI,
					.target = "https://github.com/northaxosky/fallout4-community-shaders" },
				.glyph = githubGlyph,
				.action = dmui::LinkAction::kOpenExternal },
			dmui::Link{ .label = "Nexus Mods", .external = { .targetKind = DMUI_EXTERNAL_TARGET_URI, .target = "https://www.nexusmods.com/fallout4/mods/109442" }, .glyph = nexusGlyph, .action = dmui::LinkAction::kOpenExternal }, dmui::Link{ .label = "Discord", .external = { .targetKind = DMUI_EXTERNAL_TARGET_URI, .target = "https://discord.com/invite/nkrQybAsyy" }, .glyph = discordGlyph, .action = dmui::LinkAction::kOpenExternal }
		};
		(void)CheckHostResult(
			a_client,
			a_client.DrawLinkRow("community-shaders-links", links),
			"draw project links");
	}

	void Menu::DrawFaq(dmui::Client& a_client)
	{
		const bool zh = i18n::IsChinese();
		const ui::Section section{ "home-faq", i18n::Tr("FAQ & Quick Guide", "常见问题与上手指南"), ui::Collapsible{} };
		if (!section)
			return;
		const std::array faq{
			dmui::FaqEntry{
				zh ? "如何实时对比不同调色风格？" : "How do I preview Color Styles live?",
				zh ? "在首页或「风格与预设」页任选电影/胶片风格，点击「开启实时分屏对比」即可在画面中左默认 ACES / 右当前风格实时对照，且零额外显存开销。" :
					 "Pick any parametric or bundled open-license film LUT style on Home or Presets, then click Live Split-Screen Compare to inspect Default ACES (left) vs Active Style (right) in real time." },
			dmui::FaqEntry{
				zh ? "切换画质档位会覆盖我的调色风格吗？" : "Will switching Graphics Tiers reset my Color Style?",
				zh ? "不会。内置 Ultra / High / Performance 画质档位默认独立于调色风格，切换画质不会重置你选好的色彩或镜头光学。" :
					 "No. Built-in Ultra / High / Performance tiers deliberately omit Post Processing so your active Color Style and camera optics stay intact." },
			dmui::FaqEntry{
				zh ? "如何与外置超分辨率 Mod (Upscaling Custom) 配合？" : "How does this work with Upscaling Custom?",
				zh ? "CS 已自动屏蔽内置重复的超分辨率与帧生成模块，同时保留动态分辨率跟踪与原生兼容支持，可直接与 Upscaling Custom 无缝共存。" :
					 "CS automatically delegates upscaling and frame generation to Upscaling Custom while retaining full dynamic-resolution tracking and compatibility." },
			dmui::FaqEntry{
				zh ? "配置文件和自定义 LUT 放在哪里？" : "Where are settings and custom LUTs stored?",
				zh ? "主配置为 Data/F4SE/Plugins/FO4CommunityShaders/FO4CommunityShaders.toml；自定义 .cube/.png LUT 放入同目录 PostProcessing/LUTs/ 后点击刷新即可加载。" :
					 "Settings live in FO4CommunityShaders.toml (MO2 Overwrite). Drop custom .cube or strip .png LUTs into PostProcessing/LUTs/ and click Refresh." }
		};
		(void)CheckHostResult(
			a_client,
			a_client.DrawFaq("community-shaders-faq", faq),
			"draw FAQ");
	}

	void Menu::DrawCompatibility(dmui::Client& a_client)
	{
		const auto findings = compat::Findings();
		if (findings.empty())
			return;
		const ui::Section section{ "home-compatibility", "Compatibility" };
		if (!section)
			return;
		(void)CheckHostResult(a_client, ui::DrawTable(a_client, "home-compatibility-table", [&] {
			for (const auto& [index, finding] : std::views::enumerate(findings)) {
				const auto id = std::format("compat-{}", index);
				const auto label = std::string(finding.rule.mod);
				if (!ui::DrawRow(a_client, id.c_str(), label.c_str(), finding.source.c_str(), [&](auto&) {
						return CheckHostResult(
							a_client,
							dmui::DrawStyledText(a_client, finding.rule.reason, { .wrapped = true }),
							"draw compatibility detail");
					}))
					return false;
			}
			return true;
		}),
			"draw compatibility table");
	}

	void Menu::DrawFeatureOverview(dmui::Client& a_client)
	{
		const ui::Section section{ "home-feature-status-section", "Feature status" };
		if (!section)
			return;
		(void)CheckHostResult(a_client, ui::DrawTable(a_client, "home-feature-status", [&] {
			for (const auto* feature : FeatureManager::Get().GetRegisteredFeatures()) {
				if (!feature || !feature->IsInMenu() || feature->IsCoreInfrastructure())
					continue;
				if (feature->IsDeveloperTool() && !feature->IsActive() &&
					feature->GetState().runtimeState != FeatureRuntimeState::kFailed)
					continue;
				const auto& state = feature->GetState();
				const char* status = "Not loaded";
				DMUI_StatusSeverity severity = DMUI_STATUS_SEVERITY_INFO;
				switch (state.runtimeState) {
				case FeatureRuntimeState::kActive:
					status = "Loaded";
					severity = DMUI_STATUS_SEVERITY_SUCCESS;
					break;
				case FeatureRuntimeState::kDegraded:
					status = "Unavailable";
					severity = DMUI_STATUS_SEVERITY_WARNING;
					break;
				case FeatureRuntimeState::kFailed:
					status = "Failed";
					severity = DMUI_STATUS_SEVERITY_ERROR;
					break;
				default:
					break;
				}
				const auto id = std::format("feature-status-{}", feature->GetName());
				const auto label = std::string(feature->GetDisplayName());
				if (!ui::DrawRow(a_client, id.c_str(), label.c_str(), "", [&](auto&) {
						if (!CheckHostResult(
								a_client,
								dmui::DrawStyledText(
									a_client,
									status,
									{ .tone = StatusTone(severity) }),
								"draw feature status"))
							return false;
						if (!state.detail.empty() &&
							!CheckHostResult(
								a_client,
								dmui::DrawStyledText(
									a_client,
									state.detail,
									{ .wrapped = true }),
								"draw feature status detail"))
							return false;
						return true;
					}))
					return false;
			}
			return true;
		}),
			"draw feature status table");
	}

	void Menu::DrawShaderSettings(dmui::Client& a_client)
	{
		const bool zh = i18n::IsChinese();
		auto config = engine::GetShaderOwnershipConfig();
		if (_developerMode) {
			if (const ui::Section section{ "section-shader-ownership", i18n::Tr("Shader Ownership", "着色器接管开关 (开发者)"), ui::Collapsible{} }; section) {
				// A comparison restores the ownership it started from.
				const dmui::DisabledScope disabled{ cs::settings::liveComparisonActive };
				if (!CheckHostResult(a_client, ui::DrawTable(a_client, "advanced-shader-ownership", [&] {
						if (!ui::DrawRow(a_client, "shader-ownership-status", i18n::Tr("Use Custom Shaders", "启用社区着色器管线"), "", [&](auto&) {
								if (dmui::ui::Checkbox("##enable-shaders", &config.enableShaders))
									SaveShaderOwnership(config);
								return true;
							}))
							return false;

						for (const auto& target : engine::GetShaderInjectionTargets()) {
							if (!ui::DrawRow(a_client, target.name.data(), target.label.data(), "", [&](auto&) {
									if (dmui::ui::Checkbox("##enabled", &config.targets[target.id]))
										SaveShaderOwnership(config);
									return true;
								}))
								return false;
						}
						return true;
					}),
						"draw shader ownership table"))
					return;
			}
		}

		if (const ui::Section section{ "section-shader-cache", i18n::Tr("Shader Cache", "着色器缓存"), ui::Collapsible{} }; section) {
			if (!CheckHostResult(a_client, ui::DrawTable(a_client, "advanced-shader-cache", [&] {
					const auto cacheRoot = shader_cache::DefaultCacheRoot();
					{
						if (!ui::DrawRow(a_client, "shader-cache-location", i18n::Tr("Cache directory", "缓存目录"), "", [&](auto&) {
								return dmui::DrawStyledText(
									a_client,
									cacheRoot.string(),
									{ .wrapped = true });
							}))
							return false;
					}

					return ui::DrawRow(a_client, "open-shader-cache", i18n::Tr("Manage cache", "管理缓存"),
						zh ? "在 MO2 下可能位于 Overwrite 目录中。" : "Under MO2 this may be in Overwrite.", [&](auto&) {
							if (dmui::ui::Button(i18n::Tr("Open Folder", "打开目录"))) {
								const auto identity = cacheRoot / shader_cache::kIdentityFileName;
								std::error_code error;
								if (!std::filesystem::exists(identity, error) && !error) {
									ShowToast(zh ? "着色器缓存尚未初始化，重启游戏后生效。" : "The shader cache is not initialized. Restart to initialize it.", 4.0);
								} else {
									OpenFileLocation(a_client, identity);
								}
							}
							dmui::ui::SameLine();
							if (dmui::ui::Button(i18n::Tr("Clear Shader Cache", "清除着色器缓存")))
								RequestClearShaderCache();
							return true;
						});
				}),
					"draw shader cache table"))
				return;
		}
	}

	void Menu::DrawAdvanced(dmui::Client& a_client)
	{
		const bool zh = i18n::IsChinese();
		if (const ui::Section section{ "section-configuration", i18n::Tr("Interface & Configuration", "界面语言与模式配置") }; section) {
			if (!CheckHostResult(a_client, ui::DrawTable(a_client, "advanced-configuration", [&] {
					if (!ui::DrawRow(a_client, "ui-language", i18n::Tr("Interface language", "界面语言 (Language)"),
							zh ? "页内文字即时切换；侧边栏标题在下次启动游戏时更新。" : "In-page text updates immediately; sidebar labels update on next launch.", [&](auto&) {
								DrawLanguageSelector(a_client, "adv-lang-choice");
								return true;
							}))
						return false;
					if (!ui::DrawRow(a_client, "developer-mode", i18n::Tr("Developer Mode", "开发者模式 (Developer Mode)"),
							zh ? "显示性能分析、天气调试、日志频道、着色器接管与单模块 Debug 视图。" :
								 "Shows Profiling, Weather, Unloaded, Changelog, Shader Ownership, 40-channel Logging and per-feature Debug panels.",
							[&](auto&) {
								bool dev = _developerMode;
								if (dmui::ui::Checkbox("##developer-mode", &dev))
									SetDeveloperMode(dev);
								if (_developerMode != _startupDeveloperMode) {
									dmui::ui::SameLine();
									if (!DrawRestartRequired(a_client, "draw developer mode restart status"))
										return false;
								}
								return true;
							}))
						return false;
					return ui::DrawRow(a_client, "open-configuration-folder", i18n::Tr("Configuration file location", "主配置文件位置"), "", [&](auto&) {
						if (dmui::ui::Button(i18n::Tr("Open", "打开目录"))) {
							OpenFileLocation(a_client, feature_config::kConfigPath);
						}
						return true;
					});
				}),
					"draw configuration table"))
				return;
		}

		const auto drawStartupRows = [&](const char* a_tableId, bool a_developerTools) -> bool {
			const auto& registered = FeatureManager::Get().GetRegisteredFeatures();
			const auto hostDisplayName = [&](std::string_view a_host) -> std::string {
				for (const auto* candidate : registered) {
					if (candidate && candidate->GetName() == a_host)
						return i18n::LocalizedFeatureName(candidate->GetName(), candidate->GetDisplayName());
				}
				return std::string(a_host);
			};
			auto features = registered;
			std::ranges::sort(
				features,
				{},
				[](const Feature* a_feature) {
					return a_feature->GetDisplayName();
				});
			return CheckHostResult(a_client, ui::DrawTable(a_client, a_tableId, [&] {
				for (auto* feature : features) {
					if (!feature || !feature->IsInMenu() || feature->IsCoreInfrastructure())
						continue;
					if (feature->IsDeveloperTool() != a_developerTools)
						continue;
					const auto featureConfig =
						feature_config::GetFeature(feature->GetConfigKey());
					bool loadAtBoot = featureConfig &&
					                  featureConfig->get("load") &&
					                  featureConfig->get("load")->value_or(false);
					const auto id =
						std::format("load-on-startup-{}", feature->GetName());
					const auto host = feature->GetHostFeature();
					const auto locName = i18n::LocalizedFeatureName(feature->GetName(), feature->GetDisplayName());
					const auto label = host.empty() ?
					                       locName :
					                       std::format("{} ({})", locName, hostDisplayName(host));
					if (!ui::DrawRow(a_client, id.c_str(), label.c_str(), "", [&](auto&) {
							if (dmui::ui::Checkbox("##load", &loadAtBoot)) {
								const auto result = feature_config::UpdateFeatureLoad(
									feature->GetConfigKey(), loadAtBoot);
								if (!result) {
									L->warn(
										"Failed to save boot state for {}: {}",
										feature->GetName(),
										result.error);
								}
							}
							if (_startupLoads.RequiresRestart(feature->GetConfigKey(), loadAtBoot)) {
								dmui::ui::SameLine();
								if (!DrawRestartRequired(a_client, "draw startup restart status"))
									return false;
							}
							return true;
						}))
						return false;
				}
				return true;
			}),
				"draw startup loading table");
		};

		if (const ui::Section section{ "section-load-on-startup", i18n::Tr("Load on startup", "启动时加载的渲染模块"), ui::Collapsible{} }; section) {
			dmui::ui::TextWrapped("%s", zh ? "勾选或取消模块后需重启游戏生效；超分辨率已交由外置 Upscaling Custom 接管。" :
											 "Changes require a restart. Upscaling & Frame Generation are delegated to external Upscaling Custom.");
			if (!drawStartupRows("advanced-startup-loading", false))
				return;
		}

		if (_developerMode) {
			if (const ui::Section section{ "section-developer-tools", i18n::Tr("Developer Tools", "开发者工具 (启动加载)"), ui::Collapsible{} }; section) {
				dmui::ui::TextWrapped("%s", zh ? "着色器开发用截帧与自动化工具，改动需重启游戏。" :
												 "Capture and automation tools for shader development; changes require a restart.");
				if (!drawStartupRows("advanced-developer-tools", true))
					return;
			}
		}

		DrawShaderSettings(a_client);

		if (_developerMode) {
			if (const ui::Section section{ "section-logging", i18n::Tr("Logging", "日志级别与频道 (开发者)"), ui::Collapsible{} }; section) {
				if (!CheckHostResult(a_client, ui::DrawTable(a_client, "advanced-logging", [&] {
						return ui::DrawRow(a_client, "global-log-level", i18n::Tr("Global level", "全局日志级别"), "", [&](auto&) {
							const auto selected =
								dmui::DrawChoice<spdlog::level::level_enum>(
									"global-log-level-choice",
									log::GlobalLevel(),
									std::span<const dmui::ChoiceOption<
										spdlog::level::level_enum>>{
										kLogLevelOptions });
							if (selected.changed) {
								log::SetGlobalLevel(*selected.selected);
								(void)log::SaveConfigToToml();
							}
							return true;
						});
					}),
						"draw global logging table"))
					return;

				static std::string loggerSearch;
				if (!a_client.DrawSearchInput(
						"advanced-logger-search",
						i18n::Tr("Search logging channels...", "搜索日志频道..."),
						loggerSearch)) {
					CheckHostResult(a_client, false, "draw logger search");
					return;
				}
				if (!CheckHostResult(a_client, ui::DrawTable(a_client, "advanced-log-channels", [&] {
						for (const auto& name : log::ListLoggers()) {
							if (!dmui::ContainsFolded(name, loggerSearch))
								continue;
							auto* logger = log::Get(name.c_str());
							const auto current =
								logger ? logger->level() : log::GlobalLevel();
							const auto id = "log-channel-" + name;
							if (!ui::DrawRow(a_client, id.c_str(), name.c_str(), "", [&](auto&) {
									const auto selected =
										dmui::DrawChoice<spdlog::level::level_enum>(
											"log-channel-level-choice",
											current,
											std::span<const dmui::ChoiceOption<
												spdlog::level::level_enum>>{
												kLogLevelOptions });
									if (selected.changed) {
										log::SetLevel(name.c_str(), *selected.selected);
										(void)log::SaveConfigToToml();
									}
									return true;
								}))
								return false;
						}
						return true;
					}),
						"draw log channels table"))
					return;
			}

			if (const ui::Section section{ "section-telemetry", i18n::Tr("Telemetry", "遥测统计 (开发者)"), ui::Collapsible{} }; section) {
				if (!CheckHostResult(a_client, ui::DrawTable(a_client, "advanced-telemetry", [&] {
						{
							if (!ui::DrawRow(a_client, "telemetry-enabled", i18n::Tr("Emit telemetry", "输出周期遥测"), "", [&](auto&) {
									bool enabled = telemetry::pump::Enabled();
									if (dmui::ui::Checkbox("##enabled", &enabled)) {
										telemetry::pump::SetEnabled(enabled);
										(void)log::SaveConfigToToml();
									}
									return true;
								}))
								return false;
						}
						return ui::DrawRow(a_client, "telemetry-dump", i18n::Tr("Dump now", "立即导出日志"), "", [&](auto&) {
							if (dmui::ui::Button(i18n::Tr("Dump", "导出")))
								telemetry::pump::RequestDump();
							return true;
						});
					}),
						"draw telemetry table"))
					return;
			}
		}

		if (const ui::Section section{ "section-diagnostics", i18n::Tr("System & Diagnostics", "系统与版本信息") }; section) {
			if (!CheckHostResult(a_client, ui::DrawTable(a_client, "advanced-diagnostics", [&] {
					if (_developerMode) {
						if (!ui::DrawRow(a_client, "frame-annotations", i18n::Tr("Frame annotations", "GPU 帧标注 (RenderDoc)"),
								"Names engine passes and draws in GPU captures such as RenderDoc. Adds CPU cost.", [&](auto&) {
									bool requested = render::frame_annotations::Requested();
									if (dmui::ui::Checkbox("##frame-annotations", &requested))
										(void)render::frame_annotations::SetRequested(requested);
									if (render::frame_annotations::Requested() != render::frame_annotations::Installed()) {
										dmui::ui::SameLine();
										if (!DrawRestartRequired(a_client, "draw frame annotations restart status"))
											return false;
									}
									return true;
								}))
							return false;
					}
					const std::array values{
						std::pair{ i18n::Tr("Plugin version", "插件版本"), Plugin::VERSION.string(".") },
						std::pair{ i18n::Tr("Build", "构建版本"), std::string(CS_BUILD_DESCRIBE) },
						std::pair{ i18n::Tr("GPU adapter", "图形适配器"), util::AdapterDescription(engine::GetDevice()) }
					};
					for (std::size_t index = 0; index < values.size(); ++index) {
						const auto id = std::format("diagnostic-{}", index);
						if (!ui::DrawRow(a_client, id.c_str(), values[index].first, "", [&](auto&) {
								return dmui::DrawStyledText(
									a_client,
									values[index].second,
									{ .wrapped = true });
							}))
							return false;
					}
					return true;
				}),
					"draw diagnostics table"))
				return;
		}
	}

	void Menu::DrawColorStyleGallery(dmui::Client& a_client)
	{
		auto* pp = features::PostProcessing::GetSingleton();
		if (!pp || !pp->IsActive())
			return;
		const bool zh = i18n::IsChinese();
		const ui::Section section{
			"section-color-style-gallery",
			i18n::TrKey("$CS_Section_StyleGallery", "Color Style Gallery", "调色风格画廊")
		};
		if (!section)
			return;

		// Filter bar + Save Current Style + Split-Screen toggle + Refresh
		const std::array<const char*, 4> filters{
			zh ? "全部风格" : "All",
			zh ? "内置调色" : "Parametric",
			zh ? "开源胶片 LUT" : "Film LUTs",
			zh ? "自定义" : "Custom"
		};
		for (int i = 0; i < 4; ++i) {
			if (i > 0)
				dmui::ui::SameLine();
			const std::string btn = std::format("{}{}##sg-filter-{}",
				filters[i], _styleGalleryFilter == i ? " *" : "", i);
			if (dmui::ui::Button(btn.c_str()))
				_styleGalleryFilter = i;
		}
		dmui::ui::SameLine();
		if (dmui::ui::Button(i18n::Tr("Save Current Style...##sg-save", "保存当前风格...##sg-save")) && !_dialog.Active()) {
			const DMUI_DialogDescriptor descriptor{
				DMUI_DIALOG_KIND_TEXT_ENTRY,
				zh ? "保存自定义调色风格" : "Save Custom Color Style",
				zh ? "输入风格名称（保存当前所有调色与 LUT 参数至 PostProcessing/Styles/）。" :
					 "Enter a name to save the current Post Processing grading and LUT as a reusable Color Style.",
				zh ? "保存" : "Save",
				zh ? "取消" : "Cancel",
				zh ? "风格名称 (例如 MyCinema)" : "Style name (e.g. MyCinema)",
				"",
				65u
			};
			StartDialog(a_client, descriptor, [pp, zh](std::string_view a_text) -> std::optional<std::string> {
				std::string err;
				if (!pp->SaveCurrentAsCustomStyle(std::string(a_text), err))
					return err;
				ShowToast(zh ? "自定义风格已保存" : "Custom Color Style saved", 2.5, DMUI_STATUS_SEVERITY_SUCCESS, std::string(a_text));
				return std::nullopt;
			});
		}
		dmui::ui::SameLine();
		const bool splitOn = pp->IsSplitCompareEnabled();
		if (dmui::ui::Button(splitOn ? i18n::Tr("Split-Screen: ON##sg-sp", "分屏对比: 开##sg-sp") :
									   i18n::Tr("Split-Screen: OFF##sg-sp", "分屏对比: 关##sg-sp"))) {
			render::PostToFrame([pp, next = !splitOn] { pp->SetSplitCompareEnabled(next); });
		}
		dmui::ui::SameLine();
		if (dmui::ui::Button(i18n::Tr("Refresh##sg-ref", "刷新##sg-ref"))) {
			pp->RefreshCreativeLuts();
			_stylePreviews.clear();
		}

		dmui::ui::Spacing();
		const auto styles = pp->GetColorStyles();
		const std::string activeId = pp->CurrentSettings().colorStyle;

		std::vector<const features::post_processing::ColorStylePreset*> visible;
		visible.reserve(styles.size());
		for (const auto& s : styles) {
			if (_styleGalleryFilter == 1 && (!s.isBuiltin || s.isLutBacked))
				continue;
			if (_styleGalleryFilter == 2 && !s.isLutBacked)
				continue;
			if (_styleGalleryFilter == 3 && s.isBuiltin)
				continue;
			visible.push_back(&s);
		}
		if (visible.empty()) {
			dmui::ui::TextDisabled("%s", zh ? "当前分类下暂无风格。" : "No styles in this category.");
			return;
		}

		const float availW = (std::max)(360.0f, dmui::ui::GetContentRegionAvail().x);
		const int cols = availW >= 960.0f ? 3 : 2;
		const float cardThumbW = (std::max)(180.0f, (availW / static_cast<float>(cols)) - 24.0f);

		const auto gridFlags = dmui::ui::TableFlags::kSizingStretchSame |
		                       dmui::ui::TableFlags::kBordersInnerH |
		                       dmui::ui::TableFlags::kBordersInnerV;
		if (dmui::ui::BeginTable("presets-style-gallery-grid", cols, gridFlags)) {
			for (int c = 0; c < cols; ++c)
				dmui::ui::TableSetupColumn(std::format("col{}", c).c_str(), dmui::ui::TableColumnFlags::kWidthStretch, 1.0f);
			for (const auto* s : visible) {
				(void)dmui::ui::TableNextColumn();
				dmui::ui::PushID(s->id.c_str());
				const bool isActive = (activeId == s->id);
				const std::string& name = zh ? s->nameZh : s->nameEn;
				const std::string& tag = zh ? s->tagZh : s->tagEn;
				const std::string& desc = zh ? s->descZh : s->descEn;

				const float colW = (std::max)(160.0f, dmui::ui::GetContentRegionAvail().x - 8.0f);
				DrawStylePreview(a_client, s->id, s->previewFile, (std::min)(cardThumbW, colW), name.c_str());
				const std::string titleLine = std::format("{}  [{}]", name, tag);
				(void)dmui::DrawStyledText(
					a_client,
					titleLine,
					{ .tone = isActive ? dmui::TextTone::kStatusSuccess : dmui::TextTone{}, .wrapped = true });
				if (!desc.empty()) {
					dmui::ui::PushTextWrapPos(0.0f);
					dmui::ui::TextDisabled("%s", desc.c_str());
					dmui::ui::PopTextWrapPos();
				}

				{
					const dmui::DisabledScope disabled{ isActive };
					const char* applyLbl = isActive ?
					                           i18n::Tr("Active", "当前使用") :
					                           i18n::Tr("Apply Style", "应用风格");
					if (dmui::ui::Button(applyLbl) && !isActive) {
						const std::string sid = s->id;
						render::PostToFrame([pp, sid] { (void)pp->ApplyColorStyleId(sid); });
					}
				}
				if (!s->isBuiltin && !_dialog.Active()) {
					dmui::ui::SameLine();
					if (dmui::ui::Button(i18n::Tr("Delete", "删除"))) {
						const std::string delId = s->id;
						const std::string delName = name;
						const std::string body = zh ? std::format("确定删除自定义风格 '{}'？", delName) :
						                              std::format("Delete custom color style '{}'?", delName);
						const DMUI_DialogDescriptor descDlg{
							DMUI_DIALOG_KIND_CONFIRM,
							zh ? "删除自定义风格" : "Delete Custom Style",
							body.c_str(),
							zh ? "删除" : "Delete",
							zh ? "取消" : "Cancel",
							nullptr,
							nullptr,
							1u
						};
						StartDialog(a_client, descDlg, [pp, delId, delName, zh](std::string_view) -> std::optional<std::string> {
							std::string err;
							if (!pp->DeleteCustomStyle(delId, err))
								return err;
							ShowToast(zh ? "风格已删除" : "Custom style deleted", 2.5, DMUI_STATUS_SEVERITY_SUCCESS, delName);
							return std::nullopt;
						});
					}
				}
				dmui::ui::Spacing();
				dmui::ui::PopID();
			}
			dmui::ui::EndTable();
		}
	}

	void Menu::DrawPresets(dmui::Client& a_client)
	{
		const bool zh = i18n::IsChinese();
		DrawColorStyleGallery(a_client);

		auto& presets = PresetManager::Get();
		const auto& list = presets.List();
		if (presets.pendingComboIdentity.empty() && !list.empty())
			presets.pendingComboIdentity = list.front().identity;

		const ui::Section section{
			"section-presets",
			i18n::TrKey("$CS_Section_GraphicsPresets", "Graphics & Performance Presets", "画质与性能预设")
		};
		if (!section)
			return;
		(void)CheckHostResult(a_client, ui::DrawTable(a_client, "presets", [&] {
			{
				if (!ui::DrawRow(a_client, "active-preset", i18n::Tr("Active preset", "当前画质预设"), "", [&](auto&) {
						return dmui::DrawStyledText(
							a_client,
							presets.activeName.empty() ?
								(zh ? "(未选择)" : "(none)") :
								presets.activeName);
					}))
					return false;
			}
			if (!presets.lastError.empty()) {
				if (!ui::DrawRow(a_client, "preset-error", i18n::Tr("Preset error", "预设错误"), "", dmui::RowPresentation::Layout::kFullSpan, [&](auto&) -> bool { return dmui::DrawStyledText(a_client, presets.lastError, { .tone = dmui::TextTone::kStatusError }); }))
					return false;
			}

			{
				if (!ui::DrawRow(a_client, "preset-keep-style", i18n::Tr("Preserve active Color Style", "切换预设时保留当前调色风格"),
						zh ? "勾选后加载画质预设不会覆盖后期调色、LUT 与镜头光学。" :
							 "When enabled, loading a graphics preset skips Post Processing so your active Color Style stays intact.",
						[&](auto&) {
							(void)dmui::ui::Checkbox("##keep-color-style", &_keepColorStyleOnPreset);
							return true;
						}))
					return false;
			}

			{
				if (!ui::DrawRow(a_client, "preset-selection", i18n::Tr("Preset", "选择预设"), "", [&](auto&) {
						std::vector<dmui::ChoiceOption<std::string>> options;
						options.reserve(list.size());
						for (const auto& preset : list) {
							options.push_back({ preset.identity,
								std::format(
									"{}: {}",
									preset.builtin ? (zh ? "内置" : "B") : (zh ? "自定义" : "U"),
									preset.name),
								preset.identity });
						}
						const auto selection = dmui::DrawChoice<std::string>(
							"preset-selection-choice",
							presets.pendingComboIdentity,
							std::span<const dmui::ChoiceOption<std::string>>{
								options },
							zh ? "(未找到预设)" : "(no presets found)");
						if (selection.changed)
							presets.pendingComboIdentity = *selection.selected;
						return true;
					}))
					return false;
			}

			const auto* pending = presets.FindByIdentity(presets.pendingComboIdentity);
			const auto* active = presets.FindByIdentity(presets.activeIdentity);
			if (!ui::DrawRow(a_client, "preset-actions", "", "", dmui::RowPresentation::Layout::kFullSpan, [&](auto&) -> bool {
		{
			const dmui::DisabledScope disabled{ !pending };
			if (dmui::ui::Button(i18n::Tr("Load", "应用预设")) && pending) {
				const bool keepStyle = _keepColorStyleOnPreset;
				render::PostToFrame([&presets, meta = *pending, keepStyle] {
					std::string error;
					if (!presets.Apply(meta, error, keepStyle))
						presets.lastError = "Load failed: " + error;
					else
						presets.lastError.clear();
				});
			}
		}

		dmui::ui::SameLine();
		{
			const dmui::DisabledScope disabled{ !active || active->builtin };
			if (dmui::ui::Button(i18n::Tr("Save", "覆盖保存")) && active && !active->builtin) {
				const auto identity = active->identity;
				const auto name = active->name;
				const auto path = active->path;
				std::string error;
				if (!presets.Save(path, name, error, true)) {
					presets.lastError = "Save failed: " + error;
				} else {
					presets.Refresh();
					presets.activeIdentity = identity;
					presets.activeName = name;
					presets.pendingComboIdentity = identity;
					presets.lastError.clear();
				}
				active = presets.FindByIdentity(presets.activeIdentity);
			}
		}

		dmui::ui::SameLine();
		if (dmui::ui::Button(i18n::Tr("Save As...", "另存为...")) && !_dialog.Active()) {
			const DMUI_DialogDescriptor descriptor{
				DMUI_DIALOG_KIND_TEXT_ENTRY,
				zh ? "预设另存为" : "Save Preset As",
				zh ? "输入唯一预设名（仅限 ASCII 字母、数字、下划线或连字符）。" :
					 "Enter a unique preset name using ASCII letters, digits, underscore, or hyphen.",
				zh ? "保存" : "Save",
				zh ? "取消" : "Cancel",
				zh ? "预设名称 (1-64 字符)" : "Preset name (1-64 characters)",
				"",
				65u
			};
			StartDialog(a_client, descriptor, [](std::string_view a_text) -> std::optional<std::string> {
				auto& manager = PresetManager::Get();
				std::string error;
				if (!ValidatePresetName(a_text, manager.List(), error))
					return "Invalid name: " + error;
				const std::string name(a_text);
				const auto path = std::filesystem::path(kPresetRoot) / (name + ".toml");
				if (!manager.Save(path, name, error))
					return error;
				manager.Refresh();
				if (const auto* saved = manager.FindByName(name)) {
					manager.activeIdentity = saved->identity;
					manager.activeName = saved->name;
					manager.pendingComboIdentity = saved->identity;
				}
				if (!manager.SaveCoreConfig())
					return "Preset was saved, but active preset configuration could not be persisted.";
				manager.lastError.clear();
				ShowToast("Preset saved", 2.5, DMUI_STATUS_SEVERITY_SUCCESS, name);
				return std::nullopt;
			});
		}

		dmui::ui::SameLine();
		{
			const dmui::DisabledScope disabled{ !active || active->builtin };
			if (dmui::ui::Button(i18n::Tr("Delete", "删除")) && active && !active->builtin &&
				!_dialog.Active()) {
				const PresetMeta target{ active->name, active->identity, active->path, false };
				const auto body = std::format(
					"Delete preset '{}'? File is removed from disk. This cannot be undone.",
					active->name);
				const DMUI_DialogDescriptor descriptor{
					DMUI_DIALOG_KIND_CONFIRM,
					zh ? "删除预设" : "Delete Preset",
					body.c_str(),
					zh ? "删除" : "Delete",
					zh ? "取消" : "Cancel",
					nullptr,
					nullptr,
					1u
				};
				StartDialog(a_client, descriptor, [target](std::string_view) -> std::optional<std::string> {
					auto& manager = PresetManager::Get();
					std::string error;
					if (!manager.Delete(target, error))
						return error;
					manager.Refresh();
					manager.activeIdentity.clear();
					manager.activeName.clear();
					manager.pendingComboIdentity.clear();
					manager.autoLoadOnBoot = false;
					if (!manager.SaveCoreConfig())
						return "Preset was deleted, but preset configuration could not be persisted.";
					manager.lastError.clear();
					ShowToast("Preset deleted", 2.5, DMUI_STATUS_SEVERITY_SUCCESS, target.name);
					return std::nullopt;
				});
			}
		}

		dmui::ui::SameLine();
		if (dmui::ui::Button(i18n::Tr("Refresh", "刷新"))) {
			presets.Refresh();
			if (!presets.FindByIdentity(presets.pendingComboIdentity))
				presets.pendingComboIdentity.clear();
			presets.lastError.clear();
		}
			return true; }))
				return false;

			{
				return ui::DrawRow(a_client, "preset-auto-load", i18n::Tr("Auto-load on boot", "启动游戏时自动加载"), "", [&](auto&) {
					if (dmui::ui::Checkbox("##auto-load", &presets.autoLoadOnBoot))
						(void)presets.SaveCoreConfig();
					return true;
				});
			}
		}),
			"draw presets table");
	}

	void Menu::ObserveHostFrame(dmui::Client& a_client)
	{
		++_hostFrameSerial;
		const bool active = _dialog.Active();
		_dialog.Poll();
		if (active && _dialog.LastResult() != DMUI_RESULT_OK)
			L->warn("Dialog polling failed: {}", DMUI_ResultToString(_dialog.LastResult()));
		const auto operation = _clearRequested.exchange(ClearRequest::kNone, std::memory_order_acq_rel);
		if (operation == ClearRequest::kNone)
			return;
		if (_dialog.Active()) {
			ShowToast("Finish the current dialog before deleting files.", 4.0);
			return;
		}
		const bool captures = operation == ClearRequest::kClearRenderDocCaptures;
		const DMUI_DialogDescriptor descriptor{
			DMUI_DIALOG_KIND_CONFIRM,
			captures ? "Clear RenderDoc Captures" : "Clear Shader Cache",
			captures ? "This permanently deletes every .rdc file in the configured capture directory." :
					   "This deletes every compiled shader record on disk. Shaders are recompiled the next time they are needed.",
			"Clear",
			"Cancel",
			nullptr,
			nullptr,
			1u
		};
		if (captures) {
			const auto path = features::RenderDoc::GetSingleton()->CaptureDirectory();
			StartDialog(a_client, descriptor, [path](std::string_view) -> std::optional<std::string> {
				auto* renderDoc = features::RenderDoc::GetSingleton();
				if (path != renderDoc->CaptureDirectory())
					return "The capture directory changed; cancel and request deletion again.";
				renderDoc->ClearCaptures();
				return std::nullopt;
			});
		} else {
			StartDialog(a_client, descriptor, [](std::string_view) -> std::optional<std::string> {
				render::PostToFrame(&ClearShaderCache);
				return std::nullopt;
			});
		}
	}

	void Menu::OnHostDeviceReady() noexcept
	{
		++_debugImageGeneration;
		ReleaseDebugImages();
	}

	void Menu::StartDialog(
		dmui::Client& a_client,
		const DMUI_DialogDescriptor& a_descriptor,
		dmui::DialogSession::Submit a_submit)
	{
		if (!_dialog.Open(a_client, a_descriptor, [submit = std::move(a_submit)](std::string_view a_text) -> std::optional<std::string> {
				try {
					return submit(a_text);
				} catch (const std::exception& error) {
					return std::format("Operation failed: {}", error.what());
				} catch (...) {
					return "Operation failed with a non-standard exception.";
				}
			})) {
			L->warn(
				"Dialog request failed: {}",
				DMUI_ResultToString(_dialog.LastResult()));
		}
	}

	void Menu::ClearShaderCache()
	{
		const auto cleared = engine::ClearShaderCache(engine::ShaderCacheScope::kMemoryAndDisk);
		if (!cleared.succeeded) {
			L->warn("Failed to clear shader cache at '{}': {}", cleared.root.string(), cleared.error);
			ShowToast(
				"Failed to clear the shader cache (see log)",
				4.0,
				DMUI_STATUS_SEVERITY_ERROR);
			return;
		}
		L->info("Cleared {} shader cache entries from '{}'", cleared.removed, cleared.root.string());
		ShowToast("Shader cache cleared", 2.5);
	}

	void Menu::RequestClearShaderCache() noexcept
	{
		_clearRequested.store(ClearRequest::kClearCache, std::memory_order_release);
	}

	void Menu::RequestClearRenderDocCaptures() noexcept
	{
		_clearRequested.store(ClearRequest::kClearRenderDocCaptures, std::memory_order_release);
	}

	bool Menu::DrawRestartRequired(dmui::Client& a_client, std::string_view a_operation)
	{
		return CheckHostResult(
			a_client,
			dmui::DrawStyledText(
				a_client,
				i18n::Tr("Restart required", "需重启游戏生效"),
				{ .tone = dmui::TextTone::kStatusWarning }),
			a_operation);
	}

	bool Menu::CheckHostResult(
		dmui::Client& a_client,
		bool a_succeeded,
		std::string_view a_operation)
	{
		const std::string operation(a_operation);
		if (a_succeeded) {
			_hostCallFailures.erase(operation);
			return true;
		}

		const auto result = a_client.LastResult();
		const auto previous = _hostCallFailures.find(operation);
		if (previous == _hostCallFailures.end() || previous->second != result) {
			L->warn(
				"DearModdingUI {} failed: {}",
				a_operation,
				DMUI_ResultToString(result));
			_hostCallFailures.insert_or_assign(operation, result);
		}
		return false;
	}

	void Menu::ReleaseDebugImages() noexcept
	{
		_debugImages.clear();
		_stylePreviews.clear();
	}

	void Menu::ShowToast(
		std::string a_text,
		double a_durationSec,
		DMUI_StatusSeverity a_severity,
		std::string a_title)
	{
		if (Menu::Get().UseNativeUI() && ui::NativeOverlay::Get().IsReady()) {
			using Tone = ui::NativeOverlay::ToastTone;
			const Tone tone = a_severity == DMUI_STATUS_SEVERITY_SUCCESS ? Tone::kSuccess :
			                  a_severity == DMUI_STATUS_SEVERITY_WARNING ? Tone::kWarning :
			                  a_severity == DMUI_STATUS_SEVERITY_ERROR   ? Tone::kError :
			                                                               Tone::kInfo;
			ui::NativeOverlay::Get().AddToast(std::move(a_text), a_durationSec, tone);
			return;
		}
		host::HostClient::Get().PostNotification(
			a_severity,
			std::move(a_text),
			static_cast<std::uint32_t>(a_durationSec * 1000.0),
			std::move(a_title));
	}

}
