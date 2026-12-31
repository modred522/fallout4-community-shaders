#include "UI/Panel.h"

#include "Compat/Compat.h"
#include "Feature.h"
#include "Log.h"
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
#include <cmath>
#include <cstdio>
#include <exception>
#include <format>
#include <unordered_set>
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

		// The page's English name beside the Chinese one.
		[[nodiscard]] std::string_view Caption(const catalog::Page& a_page) { return i18n::IsChinese() ? a_page.name.en : ""; }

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

	std::vector<widgets::Figure> PanelStatus::Figures() const
	{
		const bool fgActive = fgMultiplier >= 1.15f;
		const float shownFps = fgActive ? (fps * fgMultiplier) : fps;
		const float shownMs = fgActive ? (frameMs / fgMultiplier) : frameMs;
		std::vector<widgets::Figure> figures{ { std::format("{:.0f}", shownFps), "FPS" } };
		if (fgActive)
			figures.push_back({ std::format("{:.1f}x", fgMultiplier), "FG" });
		figures.push_back({ std::format("{:.1f}", shownMs), "MS" });
		if (vramKnown)
			figures.push_back({ std::format("{:.1f}", vramGB), "GB" });
		return figures;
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
			const auto* page = catalog::FindPage(*wanted);
			if (page)
				Open(*page);
			if (catalog::FindModule(*wanted) && (!page || page->blocks.size() > 1 && page->blocks.front().feature != *wanted))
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
		try {
			a_feature.DrawSettings();
		} catch (const std::exception& a_error) {
			static std::unordered_set<std::string_view> logged;
			if (logged.insert(a_feature.GetName()).second)
				cs::log::Get("cs.ui.panel")->error("UI DrawSettings failed for '{}': {}", a_feature.GetName(), a_error.what());
			return;
		}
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
		_bugReportPage.store(a_page.kind == catalog::PageKind::kBugReport, std::memory_order_release);
		if (a_page.kind == catalog::PageKind::kBugReport)
			_bugFocusDescription = true;
	}

	void Panel::Go(std::string_view a_feature, std::string_view a_section)
	{
		const auto* page = catalog::PageOf(a_feature, a_section);
		if (!page)
			return;
		Open(*page);
		_search[0] = '\0';
		if (a_section.empty()) {
			if (page->blocks.size() > 1 && page->blocks.front().feature != a_feature)
				_scrollToModule = a_feature;
		} else {
			native::JumpTo(a_feature, a_section);
		}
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
		widgets::DrawPanelBackdrop(ImGui::GetBackgroundDrawList(), a_status.right);
		ImGui::PushStyleVar(ImGuiStyleVar_Alpha, (std::max)(theme::g_alpha, 0.02f));

		// The text follows the dark in from the screen edge.
		const float slide = (1.0f - widgets::Smooth(a_status.reveal)) * 16.0f * s;
		const float left = std::floor(a_status.right ? ctx.displaySize.x - m.PanelWidth() + slide : -slide);
		ImGui::SetNextWindowPos(ImVec2(left, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(m.PanelWidth(), ctx.displaySize.y));
		if (ImGui::Begin("##cs_panel", nullptr, kPlainWindow)) {
			const float navX = left + m.PanelMargin();
			const float contentX = navX + m.NavWidth() + m.NavGap();
			const float right = contentX + m.ContentWidth();
			const float top = 70.0f * s;
			const float footerY = ctx.displaySize.y - 52.0f * s;
			const float noteY = ctx.displaySize.y - 142.0f * s;
			const float gutter = m.Gutter();
			DrawHeader(navX + m.NavInset(), right, 34.0f * s);

			ImGui::SetCursorScreenPos(ImVec2(navX, top + 8.0f * s));
			if (ImGui::BeginChild("##nav", ImVec2(m.NavWidth(), footerY - top - 24.0f * s), ImGuiChildFlags_None, kPlainChild))
				DrawNav();
			ImGui::EndChild();
			DrawRule(navX + m.NavWidth() + 16.0f * s, top + 8.0f * s, footerY - 18.0f * s);

			ImGui::SetCursorScreenPos(ImVec2(contentX, top));
			(void)widgets::SearchInput("##search", i18n::Tr("Search settings", "搜索设置，支持拼音"), _search, sizeof(_search), m.ContentWidth(), _focusRequested.exchange(false, std::memory_order_acq_rel), "CTRL + F");
			widgets::DescribeItem(i18n::Tr("Search", "搜索"), i18n::Tr("Finds settings and modules by Chinese name, pinyin or initials, English name or config key.", "可用中文、拼音全拼或首字母、英文名称和配置项名查找设置与模块。"));

			// Each page keeps its own scroll position.
			const std::string child = _search[0] ? "##page_search" : "##page_" + std::string(_page->id);
			if (std::exchange(_shown, child) != child)
				_shownAt = ImGui::GetTime();
			const float arrival = widgets::Smooth(static_cast<float>(ImGui::GetTime() - _shownAt) / 0.22f);
			const float bodyY = top + 42.0f * s;
			ImGui::SetCursorScreenPos(ImVec2(contentX - gutter, bodyY + std::floor((1.0f - arrival) * 12.0f * s)));
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(gutter, 0.0f));
			const bool visible = ImGui::BeginChild(child.c_str(), ImVec2(m.ContentWidth() + gutter * 2.0f, noteY - 6.0f * s - bodyY), ImGuiChildFlags_AlwaysUseWindowPadding, kPlainChild);
			ImGui::PopStyleVar();
			if (visible) {
				const theme::AlphaScope arriving(theme::g_alpha * arrival);
				ImGui::Dummy(ImVec2(0.0f, 20.0f * s));
				DrawContent();
				// The weather list fills its page to the bottom.
				ImGui::Dummy(ImVec2(0.0f, (_page->kind == catalog::PageKind::kWeather && !_search[0] ? 4.0f : 34.0f) * s));
				widgets::ScrollHandle();
			}
			ImGui::EndChild();

			// A long description needs the footer's place while it shows.
			const float end = DrawDescription(contentX, noteY, m.ContentWidth());
			const theme::AlphaScope yielding(theme::g_alpha * (1.0f - widgets::Animate(ImGui::GetID("##footer"), end > footerY + 6.0f * s ? 1.0f : 0.0f, 20.0f)));
			DrawFooter(navX + m.NavInset(), footerY);
		}
		ImGui::End();
		ImGui::PopStyleVar();
	}

	void Panel::DrawHeader(float a_navX, float a_right, float a_y)
	{
		const auto& ctx = widgets::GetFrameContext();
		const auto& m = ctx.metrics;
		auto* dl = ImGui::GetWindowDrawList();
		(void)widgets::Tracked(dl, ctx.digits, m.FontMicro(), ImVec2(a_navX, a_y), Palette::TextSecondary, "COMMONWEALTH SHADERS", 0.30f);
		const auto figures = _status.Figures();
		const float size = m.FontGroup();
		(void)widgets::Figures(dl, ImVec2(a_right - widgets::Figures(nullptr, {}, size, figures), a_y - 0.5f * m.scale), size, figures);
	}

	// The upright line between the navigation and the page, fading out at both ends.
	void Panel::DrawRule(float a_x, float a_top, float a_bottom)
	{
		auto* dl = ImGui::GetWindowDrawList();
		const float x = widgets::Snap(a_x);
		const float upper = widgets::Snap(a_top + (a_bottom - a_top) * 0.12f);
		const float lower = widgets::Snap(a_top + (a_bottom - a_top) * 0.80f);
		const float hair = widgets::Hair();
		const ImU32 lit = theme::ToU32(Palette::LineStrong, 0.72f), clear = lit & ~IM_COL32_A_MASK;
		dl->AddRectFilledMultiColor(ImVec2(x, a_top), ImVec2(x + hair, upper), clear, clear, lit, lit);
		dl->AddRectFilled(ImVec2(x, upper), ImVec2(x + hair, lower), lit);
		dl->AddRectFilledMultiColor(ImVec2(x, lower), ImVec2(x + hair, a_bottom), lit, lit, clear, clear);
	}

	void Panel::DrawNav()
	{
		const auto& m = widgets::GetFrameContext().metrics;
		const bool zh = i18n::IsChinese();
		int rows = 0, heads = 0, rowsAbove = -1, headsAbove = 0;
		auto group = catalog::Group::kNone;
		for (const auto& page : catalog::Pages()) {
			if (!Available(page))
				continue;
			heads += std::exchange(group, page.group) != page.group ? 1 : 0;
			if (&page == _page && !_search[0]) {
				rowsAbove = rows;
				headsAbove = heads;
			}
			++rows;
		}
		// Every page stays in sight, whatever the interface size.
		const float fit = std::clamp(ImGui::GetContentRegionAvail().y / (m.NavRow() * static_cast<float>(rows) + m.NavGroupRow() * static_cast<float>(heads)), 0.7f, 1.0f);
		const float row = std::floor(m.NavRow() * fit);
		const float head = std::floor(m.NavGroupRow() * fit);
		widgets::NavMarker(row * static_cast<float>(rowsAbove) + head * static_cast<float>(headsAbove), row);
		group = catalog::Group::kNone;
		for (const auto& page : catalog::Pages()) {
			if (!Available(page))
				continue;
			if (page.group != group) {
				group = page.group;
				widgets::NavGroup(catalog::GroupName(group).In(zh), head);
			}
			const bool counted = page.kind == catalog::PageKind::kChanged && _changedTotal > 0;
			ImGui::PushID(page.id.data(), page.id.data() + page.id.size());
			if (widgets::NavItem("##item", page.name.In(zh), &page == _page && !_search[0], counted ? std::to_string(_changedTotal) : std::string{}, row)) {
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
		case catalog::PageKind::kBugReport:
			DrawBugReport();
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

	float Panel::DrawDescription(float a_x, float a_y, float a_width)
	{
		const auto& ctx = widgets::GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		auto* dl = ImGui::GetWindowDrawList();
		widgets::Fill(dl, a_x, a_y, a_x + a_width, a_y + widgets::Hair(), theme::ToU32(Palette::LineStrong, 0.85f));
		const float top = a_y + 14.0f * s;
		const auto body = [&](std::string_view a_text, const ImVec4& a_colour, float a_top) {
			return widgets::Paragraph(dl, m.FontSmall(), ImVec2(a_x, a_top), theme::ToU32(a_colour), a_text, a_width);
		};
		if (const auto* hover = widgets::CurrentHover(); hover && (!hover->title.empty() || !hover->text.empty())) {
			float y = top;
			if (!hover->title.empty()) {
				const float meta = widgets::Measure(ctx.sans, m.FontGroup(), hover->meta).x;
				widgets::Text(dl, ctx.sans, m.FontValue(), ImVec2(a_x, y), Palette::Bright, hover->title, a_width - (meta > 0.0f ? meta + 16.0f * s : 0.0f));
				if (meta > 0.0f)
					widgets::Text(dl, ctx.sans, m.FontGroup(), ImVec2(a_x + a_width - meta, y + (m.FontValue() - m.FontGroup()) * 0.6f), Palette::TextMuted, hover->meta);
				y += m.FontValue() + 8.0f * s;
			}
			return y + body(hover->text, Palette::TextSecondary, y);
		}
		const float hint = top + 8.0f * s + body(_search[0] ? i18n::Tr("Click a heading to open its page.", "点分组标题可前往对应页面。") : _page->description.In(ctx.isChinese), Palette::TextSecondary, top);
		return hint + body(i18n::Tr("Click a number to type it. Hold Shift to adjust finely. Right-click a row or click its gold mark to restore the default. Changes save themselves.",
							   "点数值可直接输入，按住 Shift 拖动为微调，右键某一行或点金色标记恢复默认。改动会自动保存。"),
						  Palette::TextMuted, hint);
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
			const float keySize = m.FontGroup();
			const float size = m.FontGroup();
			const float height = 28.0f * s;
			const float cy = a_y + height * 0.5f;
			const float key = widgets::TrackedCapitals(nullptr, keySize, {}, {}, a_key, 0.09f);
			const float text = widgets::Measure(ctx.sans, size, a_text).x;
			const float gap = 9.0f * s;
			ImGui::SetCursorScreenPos(ImVec2(x, a_y));
			const bool clicked = ImGui::InvisibleButton(a_id, ImVec2(key + gap + text, height));
			const bool over = ImGui::IsItemHovered();
			if (over)
				ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			const float hover = widgets::Animate(ImGui::GetItemID() + 1, over ? 1.0f : 0.0f, 18.0f);
			(void)widgets::TrackedCapitals(dl, keySize, ImVec2(x, cy - keySize * 0.5f), a_active ? Palette::Amber : theme::LerpColor(Palette::TextBody, Palette::Bright, hover), a_key, 0.09f);
			widgets::Text(dl, ctx.sans, size, ImVec2(x + key + gap, cy - size * 0.5f), a_active ? Palette::Amber : theme::LerpColor(Palette::TextMuted, Palette::Bright, hover), a_text);
			x += key + gap + text + 28.0f * s;
			return clicked;
		};
		if (hint("##close", overlay.GetToggleKeyLabel(), i18n::Tr("Close", "收起"), false))
			overlay.SetOpen(false);
		(void)hint("##peek", "Space", i18n::Tr("Hold to see the scene", "按住查看画面"), false);
		if (ImGui::IsItemActive())
			overlay.HoldPeek();
		const bool bypassed = FeatureManager::Get().IsGlobalBypassActive();
		if (hint("##vanilla", bypassed ? "OFF" : "A/B", bypassed ? i18n::Tr("Showing vanilla", "正在显示原版") : i18n::Tr("Compare with vanilla", "对比原版"), bypassed))
			overlay.ToggleGlobalBypass();
		const bool onBugPage = _page && _page->kind == catalog::PageKind::kBugReport && !_search[0];
		if (hint("##bug_quick", "BUG", i18n::Tr("Report", "报障"), onBugPage)) {
			if (const auto* bugPage = catalog::FindPage("bug-report")) {
				_search[0] = '\0';
				Open(*bugPage);
				_bugFocusDescription = true;
			}
		}
	}

	// ---- pages made of modules ----

	void Panel::DrawTitle(std::string_view a_name)
	{
		(void)widgets::ModuleHeader("##title", { .name = a_name, .caption = !_search[0] ? Caption(*_page) : "" }, nullptr, false, true);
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
				if (ImGui::GetCursorScreenPos().x + widgets::Measure(widgets::GetFrameContext().sans, widgets::GetFrameContext().metrics.FontSmall(), name).x > right)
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

		const auto extOverride = on ? feature->GetExternalOverride() : Feature::ExternalOverrideInfo{};
		const bool overridden = extOverride.scope != Feature::ExternalOverrideScope::kNone;
		const auto drawOverrideHint = [&]() {
			if (!overridden)
				return;
			widgets::Note(zh ? extOverride.reasonZh : extOverride.reasonEn, false);
			if (!extOverride.ownerFeature.empty()) {
				if (const auto* owner = Find(extOverride.ownerFeature)) {
					const std::string jump = std::format("{} {}  \xE2\x80\xBA", i18n::Tr("Open", "前往"), NameOf(*owner));
					if (widgets::Link("##override_owner", jump))
						Go(extOverride.ownerFeature);
					ImGui::Dummy(ImVec2(0.0f, 4.0f * s));
				}
			}
		};

		if (!a_block.sections.empty()) {
			if (!on) {
				widgets::Note(std::vformat(i18n::Tr("{} is off, so the settings below have no effect.", "「{}」已关闭，下面的设置暂不生效。"), std::make_format_args(name)), true);
				if (widgets::Link("##parent", i18n::Tr("Open its page", "前往开启")))
					Go(a_block.feature);
			} else {
				drawOverrideHint();
			}
			for (const auto& section : a_block.sections)
				Run(*feature, { .feature = a_block.feature, .sections = std::span(&section.id, 1), .home = false, .expanded = section.open });
			ImGui::PopID();
			return;
		}

		if (!a_isPage)
			ImGui::Dummy(ImVec2(0.0f, 24.0f * s));
		widgets::ModuleHeaderText headerText{
			.name = name,
			.caption = a_isPage ? Caption(*_page) : module ? module->tag :
			                                                 "",
			.description = module && !a_isPage ? module->description.In(zh) : "",
		};
		if (overridden) {
			headerText.state = zh ? extOverride.badgeZh : extOverride.badgeEn;
			headerText.stateTip = zh ? extOverride.reasonZh : extOverride.reasonEn;
			headerText.stateKey = i18n::Tr("Click to toggle this module", "点击仍可开关此模块");
			headerText.stateSubdued = true;
			headerText.stateLampLevel = extOverride.scope == Feature::ExternalOverrideScope::kFull ? 0.45f : 0.85f;
		}
		if (_scrollToModule == a_block.feature) {
			ImGui::SetScrollHereY(0.0f);
			_scrollToModule.clear();
		}
		const auto header = widgets::ModuleHeader("##module",
			headerText,
			feature->SupportsEnableToggle() ? &on : nullptr, Changed(a_block.feature) > 0, a_isPage);
		if (header.toggled)
			SetEnabled(*feature, on);
		if (header.reset)
			RestoreDefaults(*feature);
		if (on) {
			drawOverrideHint();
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
			if (_scrollToModule == block.feature) {
				ImGui::SetScrollHereY(0.0f);
				_scrollToModule.clear();
			}
			if (a_page.blocks.size() > 1) {
				ImGui::Dummy(ImVec2(0.0f, 24.0f * s));
				(void)widgets::ModuleHeader("##module", { .name = NameOf(*feature), .caption = module->tag, .description = module->description.In(zh) }, nullptr, false);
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

		ImGui::Dummy(ImVec2(0.0f, 14.0f * ctx.metrics.scale));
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
			const float width = widgets::Measure(widgets::GetFrameContext().sans, widgets::GetFrameContext().metrics.FontValue(), a_name).x + 32.0f * s;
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
			ImGui::Dummy(ImVec2(0.0f, 20.0f * widgets::GetFrameContext().metrics.scale));
			const auto* module = catalog::FindModule(name);
			if (widgets::ModuleHeader("##module", { .name = NameOf(a_feature), .caption = module ? module->tag : "" }, nullptr, true).reset)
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
