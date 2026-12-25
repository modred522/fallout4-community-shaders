#include "UI/Panel.h"

#include "Compat/Compat.h"
#include "Feature.h"
#include "Menu/I18n.h"
#include "Menu/Menu.h"
#include "Render/FrameDispatcher.h"
#include "Settings/FeatureConfig.h"
#include "Settings/PresetManager.h"
#include "UI/NativeI18n.h"
#include "UI/NativeOverlay.h"
#include "UI/SearchText.h"
#include "UI/Widgets.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <format>
#include <utility>

namespace cs::ui
{
	namespace
	{
		using theme::Palette;

		constexpr ImGuiWindowFlags kPlainWindow = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
		                                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse;
		constexpr ImGuiWindowFlags kPlainChild = ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar;

		// The picker on the color page replaces this row.
		constexpr std::array<std::string_view, 1> kHiddenOnColorPage{ "ColorStyle" };

		[[nodiscard]] std::string_view NameOf(const Feature& a_feature)
		{
			const auto* module = catalog::FindModule(a_feature.GetName());
			return module ? std::string_view(module->name.In(i18n::IsChinese())) : a_feature.GetDisplayName();
		}

		// A module's names in both languages, folded for the search.
		[[nodiscard]] const std::string& Keywords(const Feature& a_feature)
		{
			static std::unordered_map<std::string_view, std::string> cache;
			const auto [found, added] = cache.try_emplace(a_feature.GetName());
			if (added) {
				found->second = search::Fold(a_feature.GetName()) + '\n' + search::Fold(a_feature.GetDisplayName());
				if (const auto* module = catalog::FindModule(a_feature.GetName()))
					found->second += '\n' + search::Fold(module->name.zh) + '\n' + search::Fold(module->name.en) + '\n' + search::Fold(module->tag);
			}
			return found->second;
		}
	}

	Panel& Panel::Get() noexcept
	{
		static Panel instance;
		return instance;
	}

	// ---- requests from other threads ----

	bool Panel::SelectPage(std::string_view a_id) noexcept
	{
		if (!a_id.starts_with("search:") && !catalog::FindPage(a_id))
			return false;
		std::scoped_lock lock(_requestMutex);
		_requestedPage = std::string(a_id);
		return true;
	}

	void Panel::TakeRequests()
	{
		std::optional<std::string> wanted;
		{
			std::scoped_lock lock(_requestMutex);
			wanted = std::exchange(_requestedPage, std::nullopt);
		}
		if (wanted && wanted->starts_with("search:")) {
			std::snprintf(_search, sizeof(_search), "%s", wanted->c_str() + 7);
		} else if (wanted) {
			_search[0] = '\0';
			if (const auto* page = catalog::FindPage(*wanted))
				Open(*page);
			if (catalog::FindModule(*wanted))
				_scrollToModule = *wanted;
		}
		if (!_page || !Available(*_page))
			Open(catalog::Pages().front());
	}

	// ---- modules ----

	void Panel::CollectModules()
	{
		_modules.clear();
		_resting.clear();
		_others.clear();
		const bool developer = Menu::Get().IsDeveloperMode();
		for (auto* feature : FeatureManager::Get().GetAll()) {
			if (!feature->IsActive() || !feature->IsInMenu() || (feature->IsDeveloperTool() && !developer))
				continue;
			_modules.emplace(feature->GetName(), feature);
			if (!catalog::FindModule(feature->GetName()))
				_others.push_back(feature);
		}
		for (auto* feature : FeatureManager::Get().GetRegisteredFeatures()) {
			if (!feature->IsHealthy() && feature->IsInMenu() && (developer || !feature->IsDeveloperTool()) && catalog::FindModule(feature->GetName()))
				_resting.emplace(feature->GetName(), feature);
		}
	}

	Feature* Panel::Find(std::string_view a_feature) const noexcept
	{
		const auto found = _modules.find(a_feature);
		return found != _modules.end() ? found->second : nullptr;
	}

	Feature* Panel::Resting(std::string_view a_feature) const noexcept
	{
		const auto found = _resting.find(a_feature);
		return found != _resting.end() ? found->second : nullptr;
	}

	int Panel::Changed(std::string_view a_feature) const noexcept
	{
		const auto found = _changed.find(a_feature);
		return found != _changed.end() ? found->second : 0;
	}

	bool Panel::Available(const catalog::Page& a_page) const
	{
		switch (a_page.kind) {
		case catalog::PageKind::kOther:
			return !_others.empty();
		case catalog::PageKind::kDeveloper:
			return Menu::Get().IsDeveloperMode();
		case catalog::PageKind::kModules:
		case catalog::PageKind::kColor:
			return std::ranges::any_of(a_page.blocks, [this](const auto& a_block) { return Find(a_block.feature) || Resting(a_block.feature); });
		default:
			return true;
		}
	}

	void Panel::Run(Feature& a_feature, const native::PassSpec& a_spec)
	{
		const native::DrawScope scope(a_spec);
		if (auto* live = a_feature.GetLiveSettings())
			live->BeginDraft();
		a_feature.DrawSettings();
		if (a_spec.pass != native::Pass::kCount)
			FeatureManager::Get().CommitEdits(a_feature, false);
	}

	void Panel::CountChanges()
	{
		if (ImGui::GetTime() - _countedAt < 0.5)
			return;
		_countedAt = ImGui::GetTime();
		_changed.clear();
		_changedTotal = 0;
		for (const auto& [name, feature] : _modules) {
			int count = feature->SupportsEnableToggle() && feature->IsSwitchedOn() != feature->DefaultEnabled() ? 1 : 0;
			Run(*feature, { .pass = native::Pass::kCount, .feature = name, .rows = &count });
			if (count > 0)
				_changed.emplace(name, count);
			_changedTotal += count;
		}
	}

	void Panel::CommitAllEdits() noexcept
	{
		for (auto* feature : FeatureManager::Get().GetAll())
			if (feature->IsActive() && feature->GetLiveSettings())
				FeatureManager::Get().CommitEdits(*feature, true);
	}

	void Panel::SetEnabled(Feature& a_feature, bool a_enabled)
	{
		render::PostToFrame([feature = &a_feature, a_enabled] {
			std::string error;
			if (!FeatureManager::Get().CommitLiveSettings(*feature, toml::table{ { "enabled", a_enabled } }, settings::Scope::kImmediate, settings::Persist::kNow, "NativeUI::ModuleToggle", error))
				NativeOverlay::Get().AddToast(error, 3.5, NativeOverlay::ToastTone::kError);
		});
	}

	void Panel::RestoreDefaults(Feature& a_feature)
	{
		render::PostToFrame([feature = &a_feature] {
			std::string error;
			if (FeatureManager::Get().RestoreDefaults(*feature, error))
				NativeOverlay::Get().AddToast(std::format("{}{}", NameOf(*feature), i18n::Tr(": defaults restored", "：已恢复默认")), 2.2, NativeOverlay::ToastTone::kSuccess);
			else
				NativeOverlay::Get().AddToast(error, 3.5, NativeOverlay::ToastTone::kError);
		});
	}

	void Panel::ApplyPreset(const PresetMeta& a_preset)
	{
		render::PostToFrame([preset = a_preset, keepStyle = Menu::Get().KeepsStyleOnPreset()] {
			std::string error;
			if (PresetManager::Get().Apply(preset, error, keepStyle))
				NativeOverlay::Get().AddToast(std::format("{}{}", i18n::Tr("Preset loaded: ", "已载入预设："), preset.name), 2.2, NativeOverlay::ToastTone::kSuccess);
			else
				NativeOverlay::Get().AddToast(error, 3.5, NativeOverlay::ToastTone::kError);
		});
	}

	// ---- moving around ----

	void Panel::Open(const catalog::Page& a_page)
	{
		if (_page == &a_page)
			return;
		CommitAllEdits();
		_page = &a_page;
		_developerPage.store(a_page.kind == catalog::PageKind::kDeveloper, std::memory_order_release);
	}

	void Panel::Go(std::string_view a_feature, std::string_view a_section)
	{
		const auto* page = catalog::PageOf(a_feature, a_section);
		if (!page)
			return;
		Open(*page);
		_search[0] = '\0';
		if (a_section.empty())
			_scrollToModule = a_feature;
		else
			native::JumpTo(a_feature, a_section);
	}

	// ---- the frame ----

	void Panel::Draw(const PanelStatus& a_status) noexcept
	{
		_status = a_status;
		CollectModules();
		TakeRequests();
		CountChanges();

		const auto& ctx = widgets::GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const theme::AlphaScope ink(theme::g_alpha * (1.0f - widgets::DragFade()));
		widgets::DrawPanelBackdrop(ImGui::GetBackgroundDrawList(), a_status.right, m.PanelWidth(), m.PanelFade());
		ImGui::PushStyleVar(ImGuiStyleVar_Alpha, (std::max)(theme::g_alpha, 0.02f));

		const float left = a_status.right ? ctx.displaySize.x - m.PanelWidth() : 0.0f;
		ImGui::SetNextWindowPos(ImVec2(left, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(m.PanelWidth(), ctx.displaySize.y));
		if (ImGui::Begin("##cs_panel", nullptr, kPlainWindow)) {
			const float navX = left + m.PanelMargin();
			const float contentX = navX + m.NavWidth() + m.NavGap();
			const float top = 56.0f * s;
			const float footerY = ctx.displaySize.y - 38.0f * s;
			const float noteY = footerY - 104.0f * s;
			const float gutter = m.Gutter();
			DrawHeader(navX, contentX + m.ContentWidth(), 24.0f * s);

			ImGui::SetCursorScreenPos(ImVec2(navX, top));
			if (ImGui::BeginChild("##nav", ImVec2(m.NavWidth(), footerY - top - 6.0f * s), ImGuiChildFlags_None, kPlainChild))
				DrawNav();
			ImGui::EndChild();

			ImGui::SetCursorScreenPos(ImVec2(contentX, top));
			(void)widgets::SearchInput("##search", i18n::Tr("Search settings   (Ctrl+F)", "搜索设置，支持拼音   (Ctrl+F)"), _search, sizeof(_search), m.ContentWidth(), _focusRequested.exchange(false, std::memory_order_acq_rel));
			widgets::DescribeItem(i18n::Tr("Search", "搜索"), i18n::Tr("Finds settings and modules by Chinese name, pinyin or initials, English name or config key.", "可用中文、拼音全拼或首字母、英文名称和配置项名查找设置与模块。"));

			// Each page keeps its own scroll position.
			const std::string child = _search[0] ? "##page_search" : "##page_" + std::string(_page->id);
			const float bodyY = top + 46.0f * s;
			ImGui::SetCursorScreenPos(ImVec2(contentX - gutter, bodyY));
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(gutter, 4.0f * s));
			const bool visible = ImGui::BeginChild(child.c_str(), ImVec2(m.ContentWidth() + gutter * 2.0f, noteY - bodyY), ImGuiChildFlags_AlwaysUseWindowPadding, kPlainChild);
			ImGui::PopStyleVar();
			if (visible) {
				DrawContent();
				// The weather list fills its page to the bottom.
				ImGui::Dummy(ImVec2(0.0f, (_page->kind == catalog::PageKind::kWeather && !_search[0] ? 4.0f : 28.0f) * s));
				widgets::ScrollHandle();
			}
			ImGui::EndChild();

			DrawDescription(contentX, noteY, m.ContentWidth());
			DrawFooter(navX, footerY);
		}
		ImGui::End();
		ImGui::PopStyleVar();
	}

	void Panel::DrawHeader(float a_navX, float a_right, float a_y)
	{
		const auto& ctx = widgets::GetFrameContext();
		const auto& m = ctx.metrics;
		auto* dl = ImGui::GetWindowDrawList();
		(void)widgets::TrackedText(dl, m.FontMicro(), ImVec2(a_navX, a_y), Palette::TextSecondary, "COMMUNITY SHADERS", 1.5f * m.scale);
		const auto stats = _status.vramKnown ? std::format("{:.0f} FPS      {:.1f} ms      {:.1f} GB", _status.fps, _status.frameMs, _status.vramGB) :
		                                       std::format("{:.0f} FPS      {:.1f} ms", _status.fps, _status.frameMs);
		const float width = widgets::Measure(ctx.regularFont, m.FontMicro(), stats).x;
		widgets::Text(dl, ctx.regularFont, m.FontMicro(), ImVec2(a_right - width, a_y), Palette::TextMuted, stats);
	}

	void Panel::DrawNav()
	{
		const auto& m = widgets::GetFrameContext().metrics;
		const bool zh = i18n::IsChinese();
		// Every page stays in sight, whatever the interface size.
		float tall = 0.0f;
		auto group = catalog::Group::kNone;
		for (const auto& page : catalog::Pages())
			if (Available(page))
				tall += m.NavRow() + (std::exchange(group, page.group) != page.group ? m.NavGroupRow() : 0.0f);
		const float fit = std::clamp(ImGui::GetContentRegionAvail().y / tall, 0.7f, 1.0f);
		group = catalog::Group::kNone;
		for (const auto& page : catalog::Pages()) {
			if (!Available(page))
				continue;
			if (page.group != group) {
				group = page.group;
				widgets::NavGroup(catalog::GroupName(group).In(zh), fit);
			}
			const bool counted = page.kind == catalog::PageKind::kChanged && _changedTotal > 0;
			ImGui::PushID(page.id.data(), page.id.data() + page.id.size());
			if (widgets::NavItem("##item", page.name.In(zh), &page == _page && !_search[0], counted ? std::to_string(_changedTotal) : std::string{}, fit)) {
				_search[0] = '\0';
				Open(page);
			}
			widgets::DescribeItem(page.name.In(zh), page.description.In(zh));
			ImGui::PopID();
		}
	}

	void Panel::DrawContent()
	{
		if (_search[0]) {
			DrawMatches();
			return;
		}
		switch (_page->kind) {
		case catalog::PageKind::kOverview:
			DrawOverview();
			break;
		case catalog::PageKind::kWeather:
			DrawWeather();
			break;
		case catalog::PageKind::kChanged:
			DrawChanged();
			break;
		case catalog::PageKind::kSettings:
			DrawPanelSettings();
			break;
		case catalog::PageKind::kDeveloper:
			DrawDeveloper();
			break;
		case catalog::PageKind::kOther:
			DrawOther();
			break;
		case catalog::PageKind::kColor:
		case catalog::PageKind::kTools:
		case catalog::PageKind::kModules:
			DrawModulePage(*_page);
			break;
		}
	}

	void Panel::DrawDescription(float a_x, float a_y, float a_width)
	{
		const auto& ctx = widgets::GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const bool zh = ctx.isChinese;
		auto* dl = ImGui::GetWindowDrawList();
		dl->AddRectFilled(ImVec2(a_x, a_y), ImVec2(a_x + a_width, a_y + (std::max)(1.0f, std::floor(s + 0.25f))), theme::ToU32(Palette::HairlineHi));
		const auto body = [&](std::string_view a_text, const ImVec4& a_colour, float a_top) {
			return widgets::Paragraph(dl, m.FontSmall(), ImVec2(a_x, a_top), theme::ToU32(a_colour), a_text, a_width);
		};
		if (const auto* hover = widgets::CurrentHover(); hover && (!hover->title.empty() || !hover->text.empty())) {
			float top = a_y + 12.0f * s;
			if (!hover->title.empty()) {
				const float meta = widgets::Measure(ctx.regularFont, m.FontMicro(), hover->meta).x;
				widgets::Text(dl, ctx.titleFont, m.FontValue(), ImVec2(a_x, top), hover->warn ? Palette::GoldAccent : Palette::TextPrimary, hover->title, a_width - (meta > 0.0f ? meta + 16.0f * s : 0.0f));
				if (meta > 0.0f)
					widgets::Text(dl, ctx.regularFont, m.FontMicro(), ImVec2(a_x + a_width - meta, top + (m.FontValue() - m.FontMicro()) * 0.6f), Palette::TextMuted, hover->meta);
				top += m.FontValue() + 9.0f * s;
			}
			(void)body(hover->text, Palette::TextSecondary, top);
			return;
		}
		const std::string_view text = _search[0] ? i18n::Tr("Click a heading to open its page.", "点分组标题可前往对应页面。") : _page->description.In(zh);
		const float top = a_y + 12.0f * s;
		const float height = body(text, Palette::TextSecondary, top);
		(void)body(i18n::Tr("Click a number to type it. Hold Shift to adjust finely. Right-click a row or click its gold mark to restore the default. Changes save themselves.",
					   "点数值可直接输入，按住 Shift 拖动为微调，右键某一行或点金色标记恢复默认。改动会自动保存。"),
			Palette::TextMuted, top + height + 7.0f * s);
	}

	void Panel::DrawFooter(float a_x, float a_y)
	{
		const auto& ctx = widgets::GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		auto& overlay = NativeOverlay::Get();
		auto* dl = ImGui::GetWindowDrawList();
		float x = a_x;
		// A key and what it does; also a button.
		const auto hint = [&](const char* a_id, std::string_view a_key, std::string_view a_text, bool a_active) {
			const float size = m.FontMicro();
			const float key = widgets::Measure(ctx.regularFont, size, a_key).x + 12.0f * s;
			const float text = widgets::Measure(ctx.regularFont, size, a_text).x;
			const float height = size + 8.0f * s;
			ImGui::SetCursorScreenPos(ImVec2(x, a_y));
			const bool clicked = ImGui::InvisibleButton(a_id, ImVec2(key + 7.0f * s + text, height));
			const bool over = ImGui::IsItemHovered();
			if (over)
				ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			const ImVec4& ink = a_active ? Palette::GoldAccent : over ? Palette::TextPrimary :
			                                                            Palette::TextSecondary;
			const ImVec2 lo(std::floor(x), std::floor(a_y));
			const ImVec2 hi(std::floor(x + key), std::floor(a_y + height));
			dl->AddRectFilled(lo, hi, theme::ToU32(over ? Palette::ControlOn : Palette::ControlFill, over ? 1.0f : 1.4f));
			widgets::Text(dl, ctx.regularFont, size, ImVec2(x + 6.0f * s, a_y + 4.0f * s), ink, a_key);
			widgets::Text(dl, ctx.regularFont, size, ImVec2(x + key + 7.0f * s, a_y + 4.0f * s), ink, a_text);
			x += key + 7.0f * s + text + 22.0f * s;
			return clicked;
		};
		if (hint("##close", overlay.GetToggleKeyLabel(), i18n::Tr("Close", "收起"), false))
			overlay.SetOpen(false);
		(void)hint("##peek", i18n::Tr("Space", "空格"), i18n::Tr("Hold to see the scene", "按住查看画面"), false);
		if (ImGui::IsItemActive())
			overlay.HoldPeek();
		const bool bypassed = FeatureManager::Get().IsGlobalBypassActive();
		if (hint("##vanilla", "Shift+F3", bypassed ? i18n::Tr("Showing vanilla", "正在显示原版") : i18n::Tr("Compare with vanilla", "对比原版"), bypassed))
			overlay.ToggleGlobalBypass();
	}

	// ---- pages made of modules ----

	void Panel::DrawTitle(std::string_view a_name)
	{
		(void)widgets::ModuleHeader("##title", a_name, {}, {}, nullptr, false, true);
	}

	void Panel::DrawAnchors(const catalog::Page& a_page)
	{
		std::vector<const catalog::Block*> present;
		for (const auto& block : a_page.blocks)
			if (block.sections.empty() && Find(block.feature))
				present.push_back(&block);
		if (present.size() < 3)
			return;
		const float s = widgets::GetFrameContext().metrics.scale;
		const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
		for (std::size_t i = 0; i < present.size(); ++i) {
			const auto& feature = *Find(present[i]->feature);
			const auto name = NameOf(feature);
			ImGui::PushID(static_cast<int>(i));
			if (i > 0) {
				ImGui::SameLine(0.0f, 18.0f * s);
				if (ImGui::GetCursorScreenPos().x + widgets::Measure(widgets::GetFrameContext().regularFont, widgets::GetFrameContext().metrics.FontSmall(), name).x > right)
					ImGui::NewLine();
			}
			if (widgets::Link("##anchor", name))
				_scrollToModule = present[i]->feature;
			if (const auto* module = catalog::FindModule(present[i]->feature))
				widgets::DescribeItem(name, module->description.In(i18n::IsChinese()));
			ImGui::PopID();
		}
		ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
	}

	void Panel::DrawModulePage(const catalog::Page& a_page)
	{
		// A page about one module carries that module's switch in its title.
		const auto& first = a_page.blocks.front();
		const auto* module = catalog::FindModule(first.feature);
		const bool titled = first.sections.empty() && Find(first.feature) && (a_page.blocks.size() == 1 || (module && std::string_view(module->name.en) == a_page.name.en));
		if (!titled) {
			DrawTitle(a_page.name.In(i18n::IsChinese()));
			DrawAnchors(a_page);
			if (a_page.kind == catalog::PageKind::kTools)
				DrawReadoutSwitch();
		}
		for (const auto& block : a_page.blocks)
			DrawBlock(block, titled && &block == &first);
		DrawResting(a_page);
	}

	void Panel::DrawBlock(const catalog::Block& a_block, bool a_isPage)
	{
		auto* feature = Find(a_block.feature);
		if (!feature)
			return;
		const bool zh = i18n::IsChinese();
		const float s = widgets::GetFrameContext().metrics.scale;
		const auto* module = catalog::FindModule(a_block.feature);
		const std::string_view name = a_isPage ? std::string_view(_page->name.In(zh)) : NameOf(*feature);
		bool on = feature->IsSwitchedOn();
		ImGui::PushID(a_block.feature.data(), a_block.feature.data() + a_block.feature.size());

		if (!a_block.sections.empty()) {
			if (!on) {
				widgets::Note(std::vformat(i18n::Tr("{} is off, so the settings below have no effect.", "「{}」已关闭，下面的设置暂不生效。"), std::make_format_args(name)), true);
				if (widgets::Link("##parent", i18n::Tr("Open its page", "前往开启")))
					Go(a_block.feature);
			}
			for (const auto& section : a_block.sections)
				Run(*feature, { .feature = a_block.feature, .sections = std::span(&section.id, 1), .home = false, .expanded = section.open });
			ImGui::PopID();
			return;
		}

		if (!a_isPage)
			ImGui::Dummy(ImVec2(0.0f, 14.0f * s));
		const auto header = widgets::ModuleHeader("##module", name, module && !a_isPage ? module->tag : "", module && !a_isPage ? module->description.In(zh) : "",
			feature->SupportsEnableToggle() ? &on : nullptr, Changed(a_block.feature) > 0, a_isPage);
		if (_scrollToModule == a_block.feature) {
			ImGui::SetScrollHereY(0.0f);
			_scrollToModule.clear();
		}
		if (header.toggled)
			SetEnabled(*feature, on);
		if (header.reset)
			RestoreDefaults(*feature);
		if (on) {
			const bool color = _page->kind == catalog::PageKind::kColor;
			if (color)
				DrawColorHead();
			Run(*feature, { .feature = a_block.feature, .name = name, .sections = catalog::SectionsElsewhere(a_block.feature), .hidden = color ? std::span<const std::string_view>(kHiddenOnColorPage) : std::span<const std::string_view>{} });
		}
		ImGui::PopID();
	}

	void Panel::DrawResting(const catalog::Page& a_page)
	{
		const bool zh = i18n::IsChinese();
		const float s = widgets::GetFrameContext().metrics.scale;
		// One note for each mod that takes modules of this page over.
		std::vector<const compat::Rule*> told;
		for (const auto& block : a_page.blocks) {
			const auto* feature = Resting(block.feature);
			const auto* finding = feature ? compat::Find(*feature) : nullptr;
			if (!finding || std::ranges::find(told, &finding->rule) != told.end())
				continue;
			told.push_back(&finding->rule);
			widgets::Note(native_i18n::ResolveMisc(finding->rule.reason, zh));
		}
		for (const auto& block : a_page.blocks) {
			auto* feature = Resting(block.feature);
			if (!feature || compat::Find(*feature))
				continue;
			const auto* module = catalog::FindModule(block.feature);
			ImGui::PushID(block.feature.data(), block.feature.data() + block.feature.size());
			if (a_page.blocks.size() > 1) {
				ImGui::Dummy(ImVec2(0.0f, 14.0f * s));
				(void)widgets::ModuleHeader("##module", NameOf(*feature), module->tag, module->description.In(zh), nullptr, false);
			}
			if (_scrollToModule == block.feature) {
				ImGui::SetScrollHereY(0.0f);
				_scrollToModule.clear();
			}
			const auto key = feature->GetConfigKey();
			const auto stored = feature_config::GetFeature(key);
			bool load = stored && feature_config::ParseActivation(*stored);
			const auto row = widgets::ToggleRow({ .id = "##load",
													.label = i18n::Tr("Load at startup", "启动时加载"),
													.tip = i18n::Tr("A module that is not loaded costs nothing. Its settings appear here once it is.", "没有加载的模块不占用任何性能，加载后它的设置会出现在这里。"),
													.meta = i18n::Tr("Applies after a restart", "重启游戏后生效") },
				load);
			if (row.changed) {
				render::PostToFrame([key, load] {
					const auto saved = feature_config::UpdateFeatureLoad(key, load);
					NativeOverlay::Get().AddToast(saved ? std::string(i18n::Tr("Saved; applies after a restart", "已保存，重启游戏后生效")) : saved.error,
						saved ? 2.2 : 3.5, saved ? NativeOverlay::ToastTone::kInfo : NativeOverlay::ToastTone::kError);
				});
			}
			const auto state = feature->GetState();
			if (state.runtimeState == FeatureRuntimeState::kFailed || state.runtimeState == FeatureRuntimeState::kDegraded)
				widgets::Note(std::format("{}{}", i18n::Tr("Stopped by an error: ", "因出错而停用："), native_i18n::ResolveMisc(state.detail, zh)), true);
			else
				widgets::Note(load ? i18n::Tr("Loads the next time the game starts.", "下次启动游戏时加载。") : i18n::Tr("Not loaded. Turn this on and restart the game to use it.", "目前没有加载，打开后重启游戏即可使用。"));
			ImGui::PopID();
		}
	}

	void Panel::DrawOther()
	{
		DrawTitle(_page->name.In(i18n::IsChinese()));
		for (auto* feature : std::vector(_others))
			DrawBlock({ .feature = feature->GetName() }, false);
	}

	// ---- search and changed settings ----

	void Panel::DrawGroupHeading(const Feature& a_feature, std::string_view a_section, std::string_view a_title, bool a_withModule)
	{
		const auto& ctx = widgets::GetFrameContext();
		const auto feature = a_feature.GetName();
		const auto* page = catalog::PageOf(feature, a_section);

		// The way to the settings: page, module where the page shows its name, section. Sections and pages often repeat
		// their module's name; each name is given once.
		std::vector<std::string_view> steps;
		const auto add = [&](std::string_view a_step) {
			const auto same = [&](std::string_view a_other) { return a_other.size() == a_step.size() && search::Overlap(a_other, a_step); };
			if (!a_step.empty() && std::ranges::none_of(steps, same))
				steps.push_back(a_step);
		};
		if (page)
			add(page->name.In(ctx.isChinese));
		const bool named = !page || page->kind == catalog::PageKind::kOther ||
		                   (page->blocks.size() > 1 && std::ranges::any_of(page->blocks, [&](const catalog::Block& a_block) { return a_block.feature == feature && a_block.sections.empty(); }));
		if (a_withModule && named)
			add(NameOf(a_feature));
		add(a_title);
		std::string path;
		for (const auto step : steps)
			path.append(path.empty() ? "" : "  ›  ").append(step);

		ImGui::Dummy(ImVec2(0.0f, 10.0f * ctx.metrics.scale));
		ImGui::PushID(a_section.data(), a_section.data() + a_section.size());
		if (widgets::Link("##heading", path))
			Go(feature, a_section);
		if (page)
			widgets::DescribeItem(path, std::format("{}{}", i18n::Tr("Opens the page: ", "前往页面："), page->name.In(ctx.isChinese)));
		ImGui::PopID();
	}

	void Panel::DrawMatches()
	{
		const bool zh = i18n::IsChinese();
		const float s = widgets::GetFrameContext().metrics.scale;
		const search::Query query(_search);
		DrawTitle(i18n::Tr("Results", "搜索结果"));

		// Pages and modules by name.
		const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
		int places = 0;
		const auto place = [&](const char* a_id, std::string_view a_name, std::string_view a_description, auto&& a_go) {
			const float width = widgets::Measure(widgets::GetFrameContext().regularFont, widgets::GetFrameContext().metrics.FontValue(), a_name).x + 28.0f * s;
			if (places++ > 0) {
				ImGui::SameLine(0.0f, 8.0f * s);
				if (ImGui::GetCursorScreenPos().x + width > right) {
					ImGui::NewLine();
					ImGui::Dummy(ImVec2(0.0f, 8.0f * s));
				}
			}
			ImGui::PushID(a_id);
			if (widgets::Button("##place", a_name))
				a_go();
			widgets::DescribeItem(a_name, a_description);
			ImGui::PopID();
		};
		std::vector<std::string_view> named;
		for (const auto& page : catalog::Pages()) {
			if (!Available(page) || !query.Matches(search::Fold(page.name.zh) + '\n' + search::Fold(page.name.en) + '\n' + search::Fold(page.keywords)))
				continue;
			named.emplace_back(page.name.zh);
			place(page.id.data(), page.name.In(zh), page.description.In(zh), [&] {
				_search[0] = '\0';
				Open(page);
			});
		}
		for (const auto& module : catalog::Modules()) {
			auto* feature = Find(module.feature) ? Find(module.feature) : Resting(module.feature);
			if (feature && std::ranges::find(named, std::string_view(module.name.zh)) == named.end() && query.Matches(Keywords(*feature)))
				place(module.feature.data(), module.name.In(zh), module.description.In(zh), [&] { Go(module.feature); });
		}
		if (places > 0)
			ImGui::Dummy(ImVec2(0.0f, 4.0f * s));

		int rows = 0;
		const auto list = [&](Feature& a_feature) {
			const auto name = a_feature.GetName();
			ImGui::PushID(name.data(), name.data() + name.size());
			Run(a_feature, { .pass = native::Pass::kMatches,
							   .feature = name,
							   .query = &query,
							   .context = Keywords(a_feature),
							   .heading = [&](std::string_view a_section, std::string_view a_title) { DrawGroupHeading(a_feature, a_section, a_title, true); ++rows; },
							   .rows = &rows });
			ImGui::PopID();
		};
		for (const auto& module : catalog::Modules())
			if (auto* feature = Find(module.feature))
				list(*feature);
		for (auto* feature : _others)
			list(*feature);
		if (rows == 0 && places == 0)
			widgets::Note(i18n::Tr("Nothing matches. Try fewer words.", "没有匹配的设置，试试更短的关键词。"));
	}

	void Panel::DrawChanged()
	{
		DrawTitle(_page->name.In(i18n::IsChinese()));
		if (_changedTotal == 0) {
			widgets::Note(i18n::Tr("Everything is at its default.", "所有设置都是默认值。"));
			return;
		}
		const auto list = [this](Feature& a_feature) {
			const auto name = a_feature.GetName();
			if (Changed(name) == 0)
				return;
			ImGui::PushID(name.data(), name.data() + name.size());
			ImGui::Dummy(ImVec2(0.0f, 10.0f * widgets::GetFrameContext().metrics.scale));
			const auto* module = catalog::FindModule(name);
			if (widgets::ModuleHeader("##module", NameOf(a_feature), module ? module->tag : "", {}, nullptr, true).reset)
				RestoreDefaults(a_feature);
			if (a_feature.SupportsEnableToggle() && a_feature.IsSwitchedOn() != a_feature.DefaultEnabled()) {
				bool on = a_feature.IsSwitchedOn();
				const auto row = widgets::ToggleRow({ .id = "##switch",
														.label = i18n::Tr("Module switch", "模块开关"),
														.tip = module ? module->description.In(i18n::IsChinese()) : "",
														.meta = a_feature.DefaultEnabled() ? i18n::Tr("Default on", "默认 开启") : i18n::Tr("Default off", "默认 关闭"),
														.modified = true,
														.resettable = true },
					on);
				if (row.changed || row.reset)
					SetEnabled(a_feature, a_feature.DefaultEnabled());
			}
			Run(a_feature, { .pass = native::Pass::kChanged,
							   .feature = name,
							   .heading = [&](std::string_view a_section, std::string_view a_title) {
								   if (!a_title.empty())
									   DrawGroupHeading(a_feature, a_section, a_title, false);
							   } });
			ImGui::PopID();
		};
		for (const auto& module : catalog::Modules())
			if (auto* feature = Find(module.feature))
				list(*feature);
		for (auto* feature : _others)
			list(*feature);
	}
}
