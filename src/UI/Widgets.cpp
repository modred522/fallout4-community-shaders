#include "UI/Widgets.h"

#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

namespace cs::ui::widgets
{
	namespace
	{
		Context g_ctx{};
		std::unordered_map<ImGuiID, float> g_anim;
		std::unordered_map<ImGuiID, bool> g_collapsible;
		std::unordered_set<ImGuiID> g_sliderDirty;

		[[nodiscard]] ImVec2 CalcTextSizeAt(ImFont* a_font, float a_size, const char* a_text) noexcept
		{
			if (!a_text || !*a_text)
				return ImVec2(0.0f, a_size);
			ImGui::PushFont(a_font, a_size);
			const ImVec2 sz = ImGui::CalcTextSize(a_text);
			ImGui::PopFont();
			return sz;
		}

		// Soft 1px vertical drop shadow behind frameless text so typography stays legible over sunlit sky or water.
		void AddTextShadowed(ImDrawList* a_dl, const ImVec2& a_pos, ImU32 a_col, const char* a_text, float a_shadowAlpha = 0.52f) noexcept
		{
			const float off = (std::max)(1.0f, 0.9f * g_ctx.metrics.scale);
			a_dl->AddText(ImVec2(a_pos.x, a_pos.y + off), IM_COL32(0, 0, 0, static_cast<int>(a_shadowAlpha * 255.0f)), a_text);
			a_dl->AddText(a_pos, a_col, a_text);
		}

		// Explicitly submits an ImGui layout footprint so ImGui 1.92+ never flags dangling SetCursorScreenPos calls.
		void AdvanceWidgetLayout(const ImVec2& a_origin, float a_width, float a_height, float a_bottomGap = 0.0f) noexcept
		{
			ImGui::SetCursorScreenPos(a_origin);
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, a_bottomGap));
			ImGui::Dummy(ImVec2(a_width, a_height));
			ImGui::PopStyleVar();
		}

		// Draws a razor-sharp 2px pure-ivory left focus light bar outside the row's left margin (inside the focus gutter).
		void DrawLeftFocusBar(ImDrawList* a_dl, const ImVec2& a_p0, float a_rowH, float a_alpha) noexcept
		{
			if (a_alpha <= 0.01f)
				return;
			const float s = g_ctx.metrics.scale;
			const float barX = a_p0.x - 18.0f * s;
			const float padY = 10.0f * s;
			a_dl->AddRectFilled(
				ImVec2(barX, a_p0.y + padY),
				ImVec2(barX + 2.0f * s, a_p0.y + a_rowH - padY),
				theme::ToU32(theme::Palette::Accent, a_alpha));
		}

		// Draws a tiny 5x5px rotated diamond indicator (filled ivory when ON, hollow hairline when OFF).
		void DrawDiamondPip(ImDrawList* a_dl, const ImVec2& a_center, float a_halfDiag, bool a_filled, float a_alpha = 1.0f) noexcept
		{
			const ImVec2 pts[4]{
				ImVec2(a_center.x, a_center.y - a_halfDiag),
				ImVec2(a_center.x + a_halfDiag, a_center.y),
				ImVec2(a_center.x, a_center.y + a_halfDiag),
				ImVec2(a_center.x - a_halfDiag, a_center.y),
			};
			if (a_filled) {
				a_dl->AddConvexPolyFilled(pts, 4, theme::ToU32(theme::Palette::Accent, a_alpha));
			} else {
				a_dl->AddPolyline(pts, 4, theme::ToU32(theme::Palette::TextMuted, a_alpha), ImDrawFlags_Closed, 1.0f);
			}
		}

		// Tiny clickable diamond reset affordance when a setting differs from default.
		bool DrawModifiedResetDot(const char* a_id, const ImVec2& a_center, float a_halfDiag, bool a_modified) noexcept
		{
			if (!a_modified)
				return false;
			const float hit = a_halfDiag * 2.6f;
			ImGui::SetCursorScreenPos(ImVec2(a_center.x - hit, a_center.y - hit));
			const bool clicked = ImGui::InvisibleButton(a_id, ImVec2(hit * 2.0f, hit * 2.0f));
			const bool hovered = ImGui::IsItemHovered();
			const float hoverT = Animate(ImGui::GetItemID(), hovered ? 1.0f : 0.0f, 18.0f);

			auto* dl = ImGui::GetWindowDrawList();
			const ImVec4 col = theme::LerpColor(theme::Palette::GoldAccent, theme::Palette::AccentHover, hoverT);
			const float r = a_halfDiag * (1.0f + 0.35f * hoverT);
			const ImVec2 pts[4]{
				ImVec2(a_center.x, a_center.y - r),
				ImVec2(a_center.x + r, a_center.y),
				ImVec2(a_center.x, a_center.y + r),
				ImVec2(a_center.x - r, a_center.y),
			};
			dl->AddConvexPolyFilled(pts, 4, theme::ToU32(col, 0.85f + 0.15f * hoverT));
			if (hovered) {
				ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
				HoverTip(g_ctx.isChinese ? "恢复默认" : "Reset to Default");
			}
			return clicked;
		}
	}

	void SetFrameContext(const Context& a_ctx) noexcept
	{
		g_ctx = a_ctx;
	}

	const Context& GetFrameContext() noexcept
	{
		return g_ctx;
	}

	float Animate(ImGuiID a_id, float a_target, float a_speed) noexcept
	{
		auto [it, inserted] = g_anim.try_emplace(a_id, a_target);
		if (inserted)
			return a_target;
		const float dt = std::clamp(g_ctx.deltaTime, 0.0005f, 0.05f);
		const float alpha = 1.0f - std::exp(-a_speed * dt);
		it->second += (a_target - it->second) * alpha;
		if (std::fabs(a_target - it->second) < 0.001f)
			it->second = a_target;
		return it->second;
	}

	void DrawLeftScrim(ImDrawList* a_dl, const ImVec2& a_displaySize, float a_intensity) noexcept
	{
		if (!a_dl || a_displaySize.x < 10.0f || a_displaySize.y < 10.0f)
			return;
		const float k = std::clamp(a_intensity, 0.35f, 1.45f);
		const float w = a_displaySize.x;
		const float h = a_displaySize.y;

		// 4-stop silky horizontal atmospheric gradient (matches Concept 1 prototype, zero visible box border).
		const float x0 = 0.0f;
		const float x1 = w * 0.21f;
		const float x2 = w * 0.34f;
		const float x3 = w * 0.50f;

		const ImU32 c0 = theme::ToU32(theme::Palette::ScrimDark, std::clamp(0.84f * k, 0.0f, 0.96f));
		const ImU32 c1 = theme::ToU32(theme::Palette::ScrimDark, std::clamp(0.68f * k, 0.0f, 0.90f));
		const ImU32 c2 = theme::ToU32(theme::Palette::ScrimDark, std::clamp(0.32f * k, 0.0f, 0.60f));
		const ImU32 c3 = theme::ToU32(theme::Palette::ScrimDark, 0.0f);

		a_dl->AddRectFilledMultiColor(ImVec2(x0, 0.0f), ImVec2(x1, h), c0, c1, c1, c0);
		a_dl->AddRectFilledMultiColor(ImVec2(x1, 0.0f), ImVec2(x2, h), c1, c2, c2, c1);
		a_dl->AddRectFilledMultiColor(ImVec2(x2, 0.0f), ImVec2(x3, h), c2, c3, c3, c2);
	}

	void DrawRightScrim(ImDrawList* a_dl, const ImVec2& a_displaySize, float a_intensity) noexcept
	{
		if (!a_dl || a_displaySize.x < 10.0f || a_displaySize.y < 10.0f)
			return;
		const float k = std::clamp(a_intensity, 0.35f, 1.45f);
		const float w = a_displaySize.x;
		const float h = a_displaySize.y;

		// Exact right-edge mirror of DrawLeftScrim (seamless 4-stop fade melting leftward into the world).
		const float x0 = w * 0.50f;
		const float x1 = w * 0.66f;
		const float x2 = w * 0.79f;
		const float x3 = w;

		const ImU32 c3 = theme::ToU32(theme::Palette::ScrimDark, 0.0f);
		const ImU32 c2 = theme::ToU32(theme::Palette::ScrimDark, std::clamp(0.32f * k, 0.0f, 0.60f));
		const ImU32 c1 = theme::ToU32(theme::Palette::ScrimDark, std::clamp(0.68f * k, 0.0f, 0.90f));
		const ImU32 c0 = theme::ToU32(theme::Palette::ScrimDark, std::clamp(0.84f * k, 0.0f, 0.96f));

		a_dl->AddRectFilledMultiColor(ImVec2(x0, 0.0f), ImVec2(x1, h), c3, c2, c2, c3);
		a_dl->AddRectFilledMultiColor(ImVec2(x1, 0.0f), ImVec2(x2, h), c2, c1, c1, c2);
		a_dl->AddRectFilledMultiColor(ImVec2(x2, 0.0f), ImVec2(x3, h), c1, c0, c0, c1);
	}

	void DrawBottomScrim(ImDrawList* a_dl, const ImVec2& a_displaySize, float a_intensity) noexcept
	{
		if (!a_dl || a_displaySize.x < 10.0f || a_displaySize.y < 10.0f)
			return;
		const float k = std::clamp(a_intensity, 0.35f, 1.45f);
		const float w = a_displaySize.x;
		const float h = a_displaySize.y;

		// 4-stop silky vertical bottom scrim fading upward cleanly into the live world.
		const float y0 = h * 0.46f;
		const float y1 = h * 0.62f;
		const float y2 = h * 0.76f;
		const float y3 = h;

		const ImU32 c0 = theme::ToU32(theme::Palette::ScrimDark, 0.0f);
		const ImU32 c1 = theme::ToU32(theme::Palette::ScrimDark, std::clamp(0.28f * k, 0.0f, 0.55f));
		const ImU32 c2 = theme::ToU32(theme::Palette::ScrimDark, std::clamp(0.68f * k, 0.0f, 0.90f));
		const ImU32 c3 = theme::ToU32(theme::Palette::ScrimDark, std::clamp(0.92f * k, 0.0f, 0.97f));

		a_dl->AddRectFilledMultiColor(ImVec2(0.0f, y0), ImVec2(w, y1), c0, c0, c1, c1);
		a_dl->AddRectFilledMultiColor(ImVec2(0.0f, y1), ImVec2(w, y2), c1, c1, c2, c2);
		a_dl->AddRectFilledMultiColor(ImVec2(0.0f, y2), ImVec2(w, y3), c2, c2, c3, c3);
	}

	void DrawGlassPanel(
		ImDrawList* a_dl,
		const ImVec2& a_min,
		const ImVec2& a_max,
		float a_rounding,
		float a_opacityOverride,
		bool a_goldBorder) noexcept
	{
		if (!a_dl)
			return;
		const float opacity = a_opacityOverride >= 0.0f ? a_opacityOverride : 0.62f;

		if (g_ctx.blurSRV && g_ctx.displaySize.x > 1.0f && g_ctx.displaySize.y > 1.0f) {
			const ImVec2 uv0(
				std::clamp(a_min.x / g_ctx.displaySize.x, 0.0f, 1.0f),
				std::clamp(a_min.y / g_ctx.displaySize.y, 0.0f, 1.0f));
			const ImVec2 uv1(
				std::clamp(a_max.x / g_ctx.displaySize.x, 0.0f, 1.0f),
				std::clamp(a_max.y / g_ctx.displaySize.y, 0.0f, 1.0f));
			a_dl->AddImageRounded(
				ImTextureRef(reinterpret_cast<void*>(g_ctx.blurSRV)),
				a_min, a_max, uv0, uv1, IM_COL32_WHITE, a_rounding);
		}

		const ImVec4 tint(theme::Palette::GlassBase.x, theme::Palette::GlassBase.y, theme::Palette::GlassBase.z, std::clamp(opacity, 0.25f, 0.95f));
		a_dl->AddRectFilled(a_min, a_max, theme::ToU32(tint), a_rounding);

		const ImU32 borderCol = a_goldBorder ?
		                            theme::ToU32(theme::Palette::GoldAccent, 0.58f) :
		                            theme::ToU32(theme::Palette::HairlineHi, 0.85f);
		a_dl->AddRect(a_min, a_max, borderCol, a_rounding, 0, 1.0f);
	}

	void HoverTip(const char* a_text) noexcept
	{
		if (!a_text || !*a_text)
			return;
		if (!ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_NoSharedDelay))
			return;

		const auto& m = g_ctx.metrics;
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * m.scale, 8.0f * m.scale));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
		ImGui::PushStyleColor(ImGuiCol_PopupBg, theme::Palette::GlassDeep);
		ImGui::PushStyleColor(ImGuiCol_Border, theme::Palette::HairlineHi);
		ImGui::PushFont(g_ctx.regularFont, m.FontSmall());
		ImGui::BeginTooltip();
		ImGui::PushTextWrapPos(310.0f * m.scale);
		ImGui::TextColored(theme::Palette::TextPrimary, "%s", a_text);
		ImGui::PopTextWrapPos();
		ImGui::EndTooltip();
		ImGui::PopFont();
		ImGui::PopStyleColor(2);
		ImGui::PopStyleVar(2);
	}

	namespace
	{
		void ShowTooltipImmediate(const char* a_text) noexcept
		{
			if (!a_text || !*a_text)
				return;
			const auto& m = g_ctx.metrics;
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * m.scale, 8.0f * m.scale));
			ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
			ImGui::PushStyleColor(ImGuiCol_PopupBg, theme::Palette::GlassDeep);
			ImGui::PushStyleColor(ImGuiCol_Border, theme::Palette::HairlineHi);
			ImGui::PushFont(g_ctx.regularFont, m.FontSmall());
			ImGui::BeginTooltip();
			ImGui::PushTextWrapPos(310.0f * m.scale);
			ImGui::TextColored(theme::Palette::TextPrimary, "%s", a_text);
			ImGui::PopTextWrapPos();
			ImGui::EndTooltip();
			ImGui::PopFont();
			ImGui::PopStyleColor(2);
			ImGui::PopStyleVar(2);
		}
	}

	void SectionLabel(const char* a_title) noexcept
	{
		const auto& m = g_ctx.metrics;
		ImGui::Dummy(ImVec2(0.0f, 16.0f * m.scale));
		const float availW = ImGui::GetContentRegionAvail().x;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		auto* dl = ImGui::GetWindowDrawList();
		ImGui::PushFont(g_ctx.regularFont, m.FontMicro());
		const ImVec2 textSz = ImGui::CalcTextSize(a_title);
		dl->AddText(pos, theme::ToU32(theme::Palette::TextMuted), a_title);
		ImGui::PopFont();
		AdvanceWidgetLayout(pos, availW, textSz.y + 6.0f * m.scale, 2.0f * m.scale);
	}

	bool CollapsibleSection(const char* a_id, const char* a_title, bool a_defaultOpen) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float availW = ImGui::GetContentRegionAvail().x;
		const float rowH = 38.0f * m.scale;
		const ImGuiID id = ImGui::GetID(a_id);
		auto [it, _] = g_collapsible.try_emplace(id, a_defaultOpen);
		bool& open = it->second;

		ImGui::Dummy(ImVec2(0.0f, 10.0f * m.scale));
		const ImVec2 p0 = ImGui::GetCursorScreenPos();
		const ImVec2 p1(p0.x + availW, p0.y + rowH);
		if (ImGui::InvisibleButton(a_id, ImVec2(availW, rowH)))
			open = !open;
		const bool hovered = ImGui::IsItemHovered();
		if (hovered)
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

		const float hoverT = Animate(id + 1, hovered ? 1.0f : 0.0f, 16.0f);
		const float openT = Animate(id + 2, open ? 1.0f : 0.0f, 16.0f);

		auto* dl = ImGui::GetWindowDrawList();
		DrawLeftFocusBar(dl, p0, rowH, hoverT);

		const float cy = (p0.y + p1.y) * 0.5f;
		const float cx = p0.x + 6.0f * m.scale;
		const float r = 3.5f * m.scale;
		const float ang = openT * 1.5707963f;
		const float cs = std::cos(ang);
		const float sn = std::sin(ang);
		auto rot = [&](float x, float y) {
			return ImVec2(cx + x * cs - y * sn, cy + x * sn + y * cs);
		};
		const ImU32 chevCol = theme::ToU32(theme::LerpColor(theme::Palette::TextMuted, theme::Palette::TextPrimary, (std::max)(openT, hoverT)));
		dl->AddLine(rot(-r * 0.45f, -r), rot(r * 0.6f, 0.0f), chevCol, 1.3f * m.scale);
		dl->AddLine(rot(r * 0.6f, 0.0f), rot(-r * 0.45f, r), chevCol, 1.3f * m.scale);

		ImGui::PushFont(g_ctx.regularFont, m.FontSmall());
		const ImVec2 textSz = ImGui::CalcTextSize(a_title);
		const ImVec4 textCol = theme::LerpColor(theme::Palette::TextSecondary, theme::Palette::TextPrimary, (std::max)(openT * 0.7f, hoverT));
		dl->AddText(ImVec2(p0.x + 18.0f * m.scale + 3.0f * m.scale * hoverT, cy - textSz.y * 0.5f), theme::ToU32(textCol), a_title);
		ImGui::PopFont();

		dl->AddLine(ImVec2(p0.x, p1.y - 1.0f), ImVec2(p1.x, p1.y - 1.0f), theme::ToU32(theme::Palette::Hairline), 1.0f);
		AdvanceWidgetLayout(p0, availW, rowH, 0.0f);
		return open;
	}

	bool ToggleRow(
		const char* a_id,
		const char* a_label,
		bool& a_value,
		const char* a_tooltip,
		bool a_modified,
		bool* a_resetPressed) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float availW = ImGui::GetContentRegionAvail().x;
		const float rowH = m.RowHeight();
		const ImVec2 p0 = ImGui::GetCursorScreenPos();
		const ImVec2 p1(p0.x + availW, p0.y + rowH);
		const float cy = (p0.y + p1.y) * 0.5f;

		const char* stateText = a_value ? (g_ctx.isChinese ? "开启" : "ON") : (g_ctx.isChinese ? "关闭" : "OFF");
		const ImVec2 stateSz = CalcTextSizeAt(g_ctx.regularFont, m.FontValue(), stateText);
		const float pipGap = 11.0f * m.scale;
		const float pipHalf = 3.2f * m.scale;
		const float stateTotalW = stateSz.x + pipGap + pipHalf * 2.0f;

		bool resetClicked = false;
		const float dotReserve = a_modified && a_resetPressed ? 20.0f * m.scale : 0.0f;
		if (a_modified && a_resetPressed) {
			char resetId[128];
			std::snprintf(resetId, sizeof(resetId), "%s##rst", a_id);
			resetClicked = DrawModifiedResetDot(
				resetId,
				ImVec2(p1.x - stateTotalW - 14.0f * m.scale, cy),
				2.8f * m.scale,
				true);
			*a_resetPressed = resetClicked;
		}

		ImGui::SetCursorScreenPos(p0);
		const bool clicked = ImGui::InvisibleButton(a_id, ImVec2(availW - dotReserve, rowH));
		const bool hovered = ImGui::IsItemHovered();
		if (hovered) {
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			HoverTip(a_tooltip);
		}

		bool changed = false;
		if (clicked && !resetClicked) {
			a_value = !a_value;
			changed = true;
		}

		const ImGuiID id = ImGui::GetItemID();
		const float hoverT = Animate(id + 11, hovered ? 1.0f : 0.0f, 18.0f);
		auto* dl = ImGui::GetWindowDrawList();

		// Delicate bottom hairline + left vertical focus bar on hover.
		dl->AddLine(ImVec2(p0.x, p1.y - 1.0f), ImVec2(p1.x, p1.y - 1.0f), theme::ToU32(theme::Palette::Hairline), 1.0f);
		DrawLeftFocusBar(dl, p0, rowH, hoverT);

		// Left editorial label with gentle +4px hover glide.
		ImGui::PushFont(g_ctx.regularFont, m.FontBody());
		const ImVec2 labelSz = ImGui::CalcTextSize(a_label);
		const ImVec4 labelCol = theme::LerpColor(
			a_value ? theme::Palette::TextBody : theme::Palette::TextSecondary,
			theme::Palette::TextPrimary,
			hoverT);
		dl->AddText(ImVec2(p0.x + 4.0f * m.scale * hoverT, cy - labelSz.y * 0.5f), theme::ToU32(labelCol), a_label);
		ImGui::PopFont();

		// Right minimal diamond pip + pure typographic state (ZERO iOS pill switch).
		const float textX = p1.x - stateSz.x;
		const float pipX = textX - pipGap - pipHalf;
		DrawDiamondPip(dl, ImVec2(pipX, cy), pipHalf, a_value, a_value ? 1.0f : (0.55f + 0.45f * hoverT));

		ImGui::PushFont(g_ctx.regularFont, m.FontValue());
		const ImVec4 stateCol = a_value ?
		                            theme::Palette::TextPrimary :
		                            theme::LerpColor(theme::Palette::TextMuted, theme::Palette::TextSecondary, hoverT);
		dl->AddText(ImVec2(textX, cy - stateSz.y * 0.5f), theme::ToU32(stateCol), stateText);
		ImGui::PopFont();

		AdvanceWidgetLayout(p0, availW, rowH, 0.0f);
		return changed;
	}

	bool CycleRow(
		const char* a_id,
		const char* a_label,
		std::span<const char* const> a_labels,
		int& a_selected,
		bool a_pinnedFocus,
		const char* a_tooltip) noexcept
	{
		if (a_labels.empty())
			return false;
		const auto& m = g_ctx.metrics;
		const float availW = ImGui::GetContentRegionAvail().x;
		const float rowH = m.RowHeight();
		const ImVec2 p0 = ImGui::GetCursorScreenPos();
		const ImVec2 p1(p0.x + availW, p0.y + rowH);
		const float cy = (p0.y + p1.y) * 0.5f;

		const int count = static_cast<int>(a_labels.size());
		const int curIdx = std::clamp(a_selected, 0, count - 1);
		const char* curText = a_labels[curIdx];

		ImGui::SetCursorScreenPos(p0);
		const bool clicked = ImGui::InvisibleButton(a_id, ImVec2(availW, rowH));
		const bool hovered = ImGui::IsItemHovered();
		if (hovered) {
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			HoverTip(a_tooltip);
		}

		bool changed = false;
		if (clicked && count > 1) {
			// Click left side of value cycles backward, right side cycles forward.
			const float mouseX = ImGui::GetIO().MousePos.x;
			const float valCenter = p1.x - 42.0f * m.scale;
			const int step = (mouseX < valCenter && mouseX > p1.x - 110.0f * m.scale) ? -1 : 1;
			a_selected = (curIdx + step + count) % count;
			changed = (a_selected != curIdx);
		}

		const ImGuiID id = ImGui::GetItemID();
		const float hoverT = Animate(id + 14, hovered ? 1.0f : 0.0f, 18.0f);
		const float focusVis = (std::max)(hoverT, a_pinnedFocus ? 0.92f : 0.0f);

		auto* dl = ImGui::GetWindowDrawList();
		dl->AddLine(ImVec2(p0.x, p1.y - 1.0f), ImVec2(p1.x, p1.y - 1.0f), theme::ToU32(theme::Palette::Hairline), 1.0f);
		DrawLeftFocusBar(dl, p0, rowH, focusVis);

		ImGui::PushFont(g_ctx.regularFont, m.FontBody());
		const ImVec2 lsz = ImGui::CalcTextSize(a_label);
		const ImVec4 lcol = theme::LerpColor(theme::Palette::TextBody, theme::Palette::TextPrimary, focusVis);
		dl->AddText(ImVec2(p0.x + 4.0f * m.scale * focusVis, cy - lsz.y * 0.5f), theme::ToU32(lcol), a_label);
		ImGui::PopFont();

		// Right-aligned `‹   高   ›` editorial selector.
		ImGui::PushFont(g_ctx.regularFont, m.FontValue());
		const ImVec2 vsz = ImGui::CalcTextSize(curText);
		const ImVec2 asz = ImGui::CalcTextSize("‹");
		const float arrGap = 14.0f * m.scale;
		const float rightArrX = p1.x - asz.x;
		const float valX = rightArrX - arrGap - vsz.x;
		const float leftArrX = valX - arrGap - asz.x;

		const ImU32 arrCol = theme::ToU32(theme::LerpColor(theme::Palette::TextMuted, theme::Palette::TextPrimary, hoverT));
		dl->AddText(ImVec2(leftArrX, cy - asz.y * 0.5f), arrCol, "‹");
		dl->AddText(ImVec2(valX, cy - vsz.y * 0.5f), theme::ToU32(theme::Palette::TextPrimary), curText);
		dl->AddText(ImVec2(rightArrX, cy - asz.y * 0.5f), arrCol, "›");
		ImGui::PopFont();

		AdvanceWidgetLayout(p0, availW, rowH, 0.0f);
		return changed;
	}

	SliderOutcome SliderFloatRow(
		const char* a_id,
		const char* a_label,
		float& a_value,
		float a_min,
		float a_max,
		const char* a_format,
		const char* a_tooltip,
		bool a_modified,
		bool a_logarithmic,
		const char* a_valueOverride) noexcept
	{
		SliderOutcome out{};
		const auto& m = g_ctx.metrics;
		const float availW = ImGui::GetContentRegionAvail().x;

		char valBuf[64]{};
		if (a_valueOverride && *a_valueOverride) {
			std::snprintf(valBuf, sizeof(valBuf), "%s", a_valueOverride);
		} else {
			std::snprintf(valBuf, sizeof(valBuf), a_format ? a_format : "%.2f", static_cast<double>(a_value));
		}
		const ImVec2 labelSz = CalcTextSizeAt(g_ctx.regularFont, m.FontBody(), a_label);
		const ImVec2 valSz = CalcTextSizeAt(g_ctx.regularFont, m.FontValue(), valBuf);

		// Use Concept 1 single-row horizontal alignment whenever label fits cleanly with >= 18px gap;
		// auto-expand to clean 2-line editorial layout for wider localized feature labels so nothing ever overlaps.
		const float singleLabelCol = 110.0f * m.scale;
		const float singleValCol = (std::max)(74.0f * m.scale, valSz.x + 12.0f * m.scale);
		const bool twoLine = (labelSz.x > singleLabelCol - 4.0f * m.scale) || (availW < 280.0f * m.scale) || (singleValCol > 96.0f * m.scale);

		const float rowH = twoLine ? (56.0f * m.scale) : m.SliderRowHeight();
		const ImVec2 p0 = ImGui::GetCursorScreenPos();
		const ImVec2 p1(p0.x + availW, p0.y + rowH);

		float railX0 = 0.0f;
		float railX1 = 0.0f;
		float railY = 0.0f;
		if (!twoLine) {
			railX0 = p0.x + singleLabelCol + 14.0f * m.scale;
			railX1 = (std::max)(p1.x - singleValCol - 14.0f * m.scale, railX0 + 24.0f * m.scale);
			railY = (p0.y + p1.y) * 0.5f;
		} else {
			railX0 = p0.x + 3.0f * m.scale;
			railX1 = (std::max)(p1.x - 3.0f * m.scale, railX0 + 24.0f * m.scale);
			railY = p0.y + 39.0f * m.scale;
		}
		const float railW = railX1 - railX0;

		// Optional tiny reset diamond left of value readout.
		bool resetHovered = false;
		if (a_modified) {
			char rstId[128];
			std::snprintf(rstId, sizeof(rstId), "%s##rst", a_id);
			const float rstY = twoLine ? (p0.y + 15.0f * m.scale) : ((p0.y + p1.y) * 0.5f);
			out.resetPressed = DrawModifiedResetDot(
				rstId,
				ImVec2(p1.x - valSz.x - 10.0f * m.scale, rstY),
				2.6f * m.scale,
				true);
			resetHovered = ImGui::IsItemHovered();
		}

		// Interactive drag hit region over the track area.
		if (!twoLine) {
			ImGui::SetCursorScreenPos(ImVec2(railX0 - 8.0f * m.scale, p0.y + 4.0f * m.scale));
			ImGui::InvisibleButton(a_id, ImVec2(railW + 16.0f * m.scale, rowH - 8.0f * m.scale));
		} else {
			ImGui::SetCursorScreenPos(ImVec2(p0.x, p0.y + 24.0f * m.scale));
			ImGui::InvisibleButton(a_id, ImVec2(availW, rowH - 24.0f * m.scale));
		}
		const ImGuiID id = ImGui::GetItemID();
		const bool trackHovered = ImGui::IsItemHovered();
		const bool rowHovered = trackHovered ||
		                        (!resetHovered && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
									ImGui::IsMouseHoveringRect(p0, p1));
		const bool active = ImGui::IsItemActive();
		if (trackHovered || active) {
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
		}
		if (rowHovered && !active && !resetHovered && a_tooltip && *a_tooltip) {
			if (trackHovered) {
				HoverTip(a_tooltip);
			} else if (ImGui::GetCurrentContext() && ImGui::GetCurrentContext()->HoveredIdTimer >= 0.0f) {
				ShowTooltipImmediate(a_tooltip);
			}
		}

		auto normToValue = [&](float a_norm) noexcept -> float {
			const float n = std::clamp(a_norm, 0.0f, 1.0f);
			if (!a_logarithmic)
				return a_min + n * (a_max - a_min);
			if (a_min > 0.0f && a_max > a_min) {
				const float loL = std::log(a_min);
				const float hiL = std::log(a_max);
				return std::exp(loL + n * (hiL - loL));
			}
			if (a_min == 0.0f && a_max > 0.0f) {
				return a_max * n * n * n;
			}
			return a_min + n * (a_max - a_min);
		};

		auto valueToNorm = [&](float a_v) noexcept -> float {
			if (a_max <= a_min)
				return 0.0f;
			if (!a_logarithmic)
				return std::clamp((a_v - a_min) / (a_max - a_min), 0.0f, 1.0f);
			if (a_min > 0.0f && a_max > a_min) {
				const float clamped = std::clamp(a_v, a_min, a_max);
				return std::clamp((std::log(clamped) - std::log(a_min)) / (std::log(a_max) - std::log(a_min)), 0.0f, 1.0f);
			}
			if (a_min == 0.0f && a_max > 0.0f) {
				return std::cbrt(std::clamp(a_v / a_max, 0.0f, 1.0f));
			}
			return std::clamp((a_v - a_min) / (a_max - a_min), 0.0f, 1.0f);
		};

		if (active && a_max > a_min && !out.resetPressed) {
			const float mouseX = ImGui::GetIO().MousePos.x;
			const float norm = std::clamp((mouseX - railX0) / railW, 0.0f, 1.0f);
			const float nextVal = normToValue(norm);
			if (std::fabs(nextVal - a_value) > 1e-6f) {
				a_value = nextVal;
				out.changed = true;
				g_sliderDirty.insert(id);
			}
		}
		if (ImGui::IsItemDeactivated()) {
			if (g_sliderDirty.erase(id) > 0 || out.changed) {
				out.completed = true;
			}
		}
		if (trackHovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && a_modified) {
			out.resetPressed = true;
			g_sliderDirty.erase(id);
		}

		const float focusT = Animate(id + 20, (rowHovered || active) ? 1.0f : 0.0f, 18.0f);
		const float frac = valueToNorm(a_value);

		auto* dl = ImGui::GetWindowDrawList();
		dl->AddLine(ImVec2(p0.x, p1.y - 1.0f), ImVec2(p1.x, p1.y - 1.0f), theme::ToU32(theme::Palette::Hairline), 1.0f);
		DrawLeftFocusBar(dl, p0, rowH, focusT);

		// Label + right-aligned tabular numeric value.
		const float textY = twoLine ? (p0.y + 7.0f * m.scale) : ((p0.y + p1.y - labelSz.y) * 0.5f);
		ImGui::PushFont(g_ctx.regularFont, m.FontBody());
		const ImVec4 labelCol = theme::LerpColor(theme::Palette::TextBody, theme::Palette::TextPrimary, focusT);
		dl->AddText(ImVec2(p0.x + 4.0f * m.scale * focusT, textY), theme::ToU32(labelCol), a_label);
		ImGui::PopFont();

		const float valY = twoLine ? (p0.y + 8.0f * m.scale) : ((p0.y + p1.y - valSz.y) * 0.5f);
		ImGui::PushFont(g_ctx.regularFont, m.FontValue());
		const ImVec4 valCol = theme::LerpColor(
			a_modified ? theme::Palette::TextPrimary : theme::Palette::TextBody,
			theme::Palette::AccentHover,
			focusT);
		dl->AddText(ImVec2(p1.x - valSz.x, valY), theme::ToU32(valCol), valBuf);
		ImGui::PopFont();

		// Concept 1 precision hairline track (1px dim + 1.5px ivory active fill + crisp 2x13px vertical tick needle `|`).
		const float fillX = railX0 + railW * frac;
		dl->AddLine(ImVec2(railX0, railY), ImVec2(railX1, railY), theme::ToU32(theme::Palette::TrackBg), 1.0f * m.scale);
		if (fillX > railX0 + 0.5f) {
			dl->AddLine(ImVec2(railX0, railY), ImVec2(fillX, railY), theme::ToU32(theme::Palette::Accent), (1.5f + 0.5f * focusT) * m.scale);
		}

		const float tickHalfH = (6.0f + 2.0f * focusT) * m.scale;
		const float tickW = (2.0f + 0.6f * focusT) * m.scale;
		dl->AddRectFilled(
			ImVec2(fillX - tickW * 0.5f, railY - tickHalfH),
			ImVec2(fillX + tickW * 0.5f, railY + tickHalfH),
			theme::ToU32(theme::Palette::AccentHover));

		AdvanceWidgetLayout(p0, availW, rowH, 0.0f);
		return out;
	}

	SliderOutcome SliderIntRow(
		const char* a_id,
		const char* a_label,
		int& a_value,
		int a_min,
		int a_max,
		const char* a_format,
		const char* a_tooltip,
		bool a_modified) noexcept
	{
		char intBuf[64]{};
		std::snprintf(intBuf, sizeof(intBuf), a_format ? a_format : "%d", a_value);
		float fv = static_cast<float>(a_value);
		auto out = SliderFloatRow(
			a_id, a_label, fv,
			static_cast<float>(a_min), static_cast<float>(a_max),
			"%.0f", a_tooltip, a_modified, false, intBuf);
		const int snapped = std::clamp(static_cast<int>(std::lround(fv)), a_min, a_max);
		out.changed = (snapped != a_value);
		a_value = snapped;
		return out;
	}

	bool FramelessSearchInput(
		const char* a_id,
		const char* a_placeholder,
		char* a_buf,
		std::size_t a_bufSize) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float availW = ImGui::GetContentRegionAvail().x;
		const float h = 34.0f * m.scale;
		const ImVec2 p0 = ImGui::GetCursorScreenPos();
		const ImVec2 p1(p0.x + availW, p0.y + h);

		ImGui::PushFont(g_ctx.regularFont, m.FontSmall());
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(2.0f * m.scale, 8.0f * m.scale));
		ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
		ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
		ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(1.0f, 1.0f, 1.0f, 0.03f));
		ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(1.0f, 1.0f, 1.0f, 0.05f));
		ImGui::PushStyleColor(ImGuiCol_TextDisabled, theme::Palette::TextMuted);
		ImGui::SetNextItemWidth(availW);
		const bool changed = ImGui::InputTextWithHint(a_id, a_placeholder, a_buf, a_bufSize);
		const bool active = ImGui::IsItemActive();
		const bool hovered = ImGui::IsItemHovered();
		ImGui::PopStyleColor(4);
		ImGui::PopStyleVar(2);
		ImGui::PopFont();

		const float focusT = Animate(ImGui::GetItemID() + 88, (active || hovered) ? 1.0f : 0.0f, 18.0f);
		auto* dl = ImGui::GetWindowDrawList();
		const ImVec4 lineCol = theme::LerpColor(theme::Palette::HairlineHi, theme::Palette::Accent, active ? 1.0f : focusT * 0.6f);
		dl->AddLine(ImVec2(p0.x, p1.y - 1.0f), ImVec2(p1.x, p1.y - 1.0f), theme::ToU32(lineCol), (active ? 1.5f : 1.0f) * m.scale);
		return changed;
	}

	SliderOutcome InlineTickSlider(
		const char* a_id,
		const char* a_label,
		float& a_value,
		float a_min,
		float a_max,
		const char* a_format,
		float a_totalWidth) noexcept
	{
		SliderOutcome out{};
		const auto& m = g_ctx.metrics;
		const float rowH = 26.0f * m.scale;
		const ImVec2 p0 = ImGui::GetCursorScreenPos();
		const ImVec2 p1(p0.x + a_totalWidth, p0.y + rowH);
		const float cy = (p0.y + p1.y) * 0.5f;

		char valBuf[32]{};
		std::snprintf(valBuf, sizeof(valBuf), a_format ? a_format : "%.0f%%", static_cast<double>(a_value));
		const ImVec2 lsz = CalcTextSizeAt(g_ctx.regularFont, m.FontSmall(), a_label);
		const ImVec2 vsz = CalcTextSizeAt(g_ctx.regularFont, m.FontSmall(), valBuf);

		const float railX0 = p0.x + lsz.x + 12.0f * m.scale;
		const float railX1 = (std::max)(p1.x - vsz.x - 12.0f * m.scale, railX0 + 36.0f * m.scale);
		const float railW = railX1 - railX0;

		ImGui::SetCursorScreenPos(ImVec2(railX0 - 6.0f * m.scale, p0.y));
		ImGui::InvisibleButton(a_id, ImVec2(railW + 12.0f * m.scale, rowH));
		const bool hovered = ImGui::IsItemHovered();
		const bool active = ImGui::IsItemActive();
		if (hovered || active)
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

		if (active && a_max > a_min) {
			const float norm = std::clamp((ImGui::GetIO().MousePos.x - railX0) / railW, 0.0f, 1.0f);
			const float nextVal = a_min + norm * (a_max - a_min);
			if (std::fabs(nextVal - a_value) > 1e-5f) {
				a_value = nextVal;
				out.changed = true;
			}
		}

		const float focusT = Animate(ImGui::GetItemID() + 25, (hovered || active) ? 1.0f : 0.0f, 18.0f);
		const float frac = (a_max > a_min) ? std::clamp((a_value - a_min) / (a_max - a_min), 0.0f, 1.0f) : 0.0f;
		const float fillX = railX0 + railW * frac;

		auto* dl = ImGui::GetWindowDrawList();
		ImGui::PushFont(g_ctx.regularFont, m.FontSmall());
		AddTextShadowed(dl, ImVec2(p0.x, cy - lsz.y * 0.5f), theme::ToU32(theme::Palette::TextBody), a_label);
		AddTextShadowed(dl, ImVec2(p1.x - vsz.x, cy - vsz.y * 0.5f), theme::ToU32(theme::Palette::TextPrimary), valBuf);
		ImGui::PopFont();

		dl->AddLine(ImVec2(railX0, cy), ImVec2(railX1, cy), theme::ToU32(theme::Palette::TrackBg), 1.0f * m.scale);
		if (fillX > railX0 + 0.5f) {
			dl->AddLine(ImVec2(railX0, cy), ImVec2(fillX, cy), theme::ToU32(theme::Palette::Accent), 1.5f * m.scale);
		}
		const float tickHalfH = (5.0f + 1.5f * focusT) * m.scale;
		dl->AddRectFilled(
			ImVec2(fillX - 1.0f * m.scale, cy - tickHalfH),
			ImVec2(fillX + 1.0f * m.scale, cy + tickHalfH),
			theme::ToU32(theme::Palette::AccentHover));

		AdvanceWidgetLayout(p0, a_totalWidth, rowH, 0.0f);
		return out;
	}

	bool SegmentedBar(
		const char* a_id,
		std::span<const char* const> a_labels,
		int& a_selected,
		float a_height) noexcept
	{
		if (a_labels.empty())
			return false;
		const auto& m = g_ctx.metrics;
		const float availW = ImGui::GetContentRegionAvail().x;
		const float h = a_height > 0.0f ? a_height : 32.0f * m.scale;
		const int count = static_cast<int>(a_labels.size());
		const ImVec2 p0 = ImGui::GetCursorScreenPos();
		const ImVec2 p1(p0.x + availW, p0.y + h);

		auto* dl = ImGui::GetWindowDrawList();
		const ImGuiID barId = ImGui::GetID(a_id);
		const float segW = availW / static_cast<float>(count);
		const float animIdx = Animate(barId + 30, static_cast<float>(std::clamp(a_selected, 0, count - 1)), 16.0f);

		// Quiet editorial baseline rule + crisp 1.5px pure ivory sliding underline (zero pill box!).
		dl->AddLine(ImVec2(p0.x, p1.y - 1.0f), ImVec2(p1.x, p1.y - 1.0f), theme::ToU32(theme::Palette::Hairline), 1.0f);
		const float indPad = segW * 0.18f;
		dl->AddRectFilled(
			ImVec2(p0.x + animIdx * segW + indPad, p1.y - 2.0f * m.scale),
			ImVec2(p0.x + (animIdx + 1.0f) * segW - indPad, p1.y - 0.5f),
			theme::ToU32(theme::Palette::Accent));

		bool changed = false;
		ImGui::PushFont(g_ctx.regularFont, m.FontValue());
		for (int i = 0; i < count; ++i) {
			const ImVec2 sMin(p0.x + static_cast<float>(i) * segW, p0.y);
			ImGui::SetCursorScreenPos(sMin);
			ImGui::PushID(barId + 100 + i);
			if (ImGui::InvisibleButton("seg", ImVec2(segW, h))) {
				if (a_selected != i) {
					a_selected = i;
					changed = true;
				}
			}
			const bool hov = ImGui::IsItemHovered();
			if (hov)
				ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			ImGui::PopID();

			const ImVec2 tsz = ImGui::CalcTextSize(a_labels[i]);
			const bool isSel = (i == a_selected);
			const ImVec4 tcol = isSel ? theme::Palette::TextPrimary : (hov ? theme::Palette::TextBody : theme::Palette::TextMuted);
			dl->AddText(
				ImVec2(sMin.x + (segW - tsz.x) * 0.5f, sMin.y + (h - tsz.y) * 0.5f - 2.0f * m.scale),
				theme::ToU32(tcol),
				a_labels[i]);
		}
		ImGui::PopFont();

		AdvanceWidgetLayout(p0, availW, h, 8.0f * m.scale);
		return changed;
	}

	bool EditorialNavTabs(
		const char* a_id,
		std::span<const char* const> a_labels,
		int& a_selected) noexcept
	{
		if (a_labels.empty())
			return false;
		const auto& m = g_ctx.metrics;
		const float availW = ImGui::GetContentRegionAvail().x;
		const float h = 40.0f * m.scale;
		const ImVec2 p0 = ImGui::GetCursorScreenPos();
		const ImGuiID navId = ImGui::GetID(a_id);
		auto* dl = ImGui::GetWindowDrawList();

		float totalTextW = 0.0f;
		for (int i = 0; i < static_cast<int>(a_labels.size()); ++i) {
			const float fontSize = (i == a_selected) ? m.FontNavActive() : m.FontNav();
			totalTextW += CalcTextSizeAt(g_ctx.regularFont, fontSize, a_labels[i]).x;
		}
		float gap = 28.0f * m.scale;
		if (a_labels.size() > 1) {
			const float maxGap = (availW - totalTextW - 6.0f * m.scale) / static_cast<float>(a_labels.size() - 1);
			gap = std::clamp(maxGap, 12.0f * m.scale, 28.0f * m.scale);
		}
		const float baselineY = p0.y + 30.0f * m.scale;
		float x = p0.x;
		bool changed = false;

		for (int i = 0; i < static_cast<int>(a_labels.size()); ++i) {
			const bool isSel = (i == a_selected);
			const float fontSize = isSel ? m.FontNavActive() : m.FontNav();
			ImFont* font = isSel ? g_ctx.regularFont : g_ctx.regularFont;
			const ImVec2 tsz = CalcTextSizeAt(font, fontSize, a_labels[i]);

			ImGui::SetCursorScreenPos(ImVec2(x, p0.y));
			ImGui::PushID(navId + 200 + i);
			if (ImGui::InvisibleButton("nav", ImVec2(tsz.x + 8.0f * m.scale, h))) {
				if (a_selected != i) {
					a_selected = i;
					changed = true;
				}
			}
			const bool hov = ImGui::IsItemHovered();
			if (hov)
				ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			ImGui::PopID();

			const float hovT = Animate(navId + 300 + i, hov ? 1.0f : 0.0f, 16.0f);
			const ImVec4 col = isSel ?
			                       theme::Palette::TextPrimary :
			                       theme::LerpColor(theme::Palette::TextMuted, theme::Palette::TextPrimary, hovT * 0.85f);

			ImGui::PushFont(font, fontSize);
			dl->AddText(ImVec2(x, baselineY - tsz.y), theme::ToU32(col), a_labels[i]);
			ImGui::PopFont();

			// Crisp 24px wide x 1.5px pure ivory underline strictly beneath the active tab.
			if (isSel) {
				const float ulW = (std::min)(24.0f * m.scale, tsz.x);
				dl->AddRectFilled(
					ImVec2(x, baselineY + 8.0f * m.scale),
					ImVec2(x + ulW, baselineY + 9.5f * m.scale),
					theme::ToU32(theme::Palette::Accent));
			}

			x += tsz.x + gap;
		}

		AdvanceWidgetLayout(p0, availW, h, 24.0f * m.scale);
		return changed;
	}

	bool HeroStyleStill(
		const char* a_id,
		const char* a_title,
		const char* a_hint,
		ID3D11ShaderResourceView* a_srv,
		const ImVec2& a_uv0,
		const ImVec2& a_uv1,
		const ImVec2& a_size) noexcept
	{
		const auto& m = g_ctx.metrics;
		const ImVec2 p0 = ImGui::GetCursorScreenPos();
		const ImVec2 p1(p0.x + a_size.x, p0.y + a_size.y);

		const bool clicked = ImGui::InvisibleButton(a_id, a_size);
		const bool hovered = ImGui::IsItemHovered();
		if (hovered)
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

		const float hoverT = Animate(ImGui::GetItemID() + 50, hovered ? 1.0f : 0.0f, 16.0f);
		auto* dl = ImGui::GetWindowDrawList();

		DrawLeftFocusBar(dl, p0, a_size.y, hoverT);

		if (a_srv) {
			const float zoom = 0.016f * hoverT;
			const ImVec2 duv((a_uv1.x - a_uv0.x) * zoom, (a_uv1.y - a_uv0.y) * zoom);
			dl->AddImage(
				ImTextureRef(reinterpret_cast<void*>(a_srv)),
				p0, p1,
				ImVec2(a_uv0.x + duv.x, a_uv0.y + duv.y),
				ImVec2(a_uv1.x - duv.x, a_uv1.y - duv.y),
				IM_COL32_WHITE);
		} else {
			dl->AddRectFilled(p0, p1, theme::ToU32(theme::Palette::GlassDeep));
		}

		// Soft bottom gradient scrim keeping top 58% of image crystal clear.
		dl->AddRectFilledMultiColor(
			ImVec2(p0.x, p0.y + a_size.y * 0.44f),
			p1,
			IM_COL32(6, 7, 9, 0),
			IM_COL32(6, 7, 9, 0),
			IM_COL32(6, 7, 9, 205),
			IM_COL32(6, 7, 9, 205));

		const float padX = 16.0f * m.scale;
		const float padY = 12.0f * m.scale;
		ImGui::PushFont(g_ctx.regularFont, m.FontHeading());
		const ImVec2 tsz = ImGui::CalcTextSize(a_title);
		dl->AddText(ImVec2(p0.x + padX, p1.y - padY - tsz.y), theme::ToU32(theme::Palette::AccentHover), a_title);
		ImGui::PopFont();

		if (a_hint && *a_hint) {
			ImGui::PushFont(g_ctx.regularFont, m.FontSmall());
			const ImVec2 hsz = ImGui::CalcTextSize(a_hint);
			const ImVec4 hcol = theme::LerpColor(theme::Palette::TextBody, theme::Palette::AccentHover, hoverT);
			dl->AddText(ImVec2(p1.x - padX - hsz.x, p1.y - padY - hsz.y - 1.0f * m.scale), theme::ToU32(hcol), a_hint);
			ImGui::PopFont();
		}

		const ImVec4 borderCol = theme::LerpColor(theme::Palette::HairlineHi, theme::Palette::AccentHover, hoverT * 0.78f);
		dl->AddRect(p0, p1, theme::ToU32(borderCol), 0.0f, 0, 1.0f);

		AdvanceWidgetLayout(p0, a_size.x, a_size.y, 6.0f * m.scale);
		return clicked;
	}

	bool GalleryStyleCard(
		const char* a_id,
		const char* a_title,
		const char* a_tag,
		ID3D11ShaderResourceView* a_srv,
		const ImVec2& a_uv0,
		const ImVec2& a_uv1,
		bool a_selected,
		const ImVec2& a_imgSize,
		float a_elevationY,
		const char* a_tooltip) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float capH = 26.0f * m.scale;
		const ImVec2 slotPos = ImGui::GetCursorScreenPos();
		const ImVec2 totalSz(a_imgSize.x, a_imgSize.y + capH);

		const bool clicked = ImGui::InvisibleButton(a_id, totalSz);
		const bool hovered = ImGui::IsItemHovered();
		if (hovered) {
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			HoverTip(a_tooltip);
		}

		const ImGuiID id = ImGui::GetItemID();
		const float hoverT = Animate(id + 55, hovered ? 1.0f : 0.0f, 16.0f);
		const float selT = Animate(id + 56, a_selected ? 1.0f : 0.0f, 14.0f);

		const float lift = a_elevationY * selT + 5.0f * m.scale * hoverT * (1.0f - selT);
		const ImVec2 p0(slotPos.x, slotPos.y - lift);
		const ImVec2 p1(p0.x + a_imgSize.x, p0.y + a_imgSize.y);

		auto* dl = ImGui::GetWindowDrawList();

		// Deep cinematic drop shadow behind the elevated selected frame.
		if (selT > 0.02f) {
			for (int i = 3; i >= 1; --i) {
				const float sp = static_cast<float>(i) * 6.0f * m.scale;
				const float a = (0.22f / static_cast<float>(i)) * selT;
				dl->AddRectFilled(
					ImVec2(p0.x - sp * 0.35f, p0.y + sp * 0.45f),
					ImVec2(p1.x + sp * 0.35f, p1.y + sp * 1.15f),
					IM_COL32(0, 0, 0, static_cast<int>(a * 255.0f)));
			}
		}

		// Dim unselected cards gently (58% -> 92% on hover -> 100% when selected) for true gallery depth.
		const float imgBrightness = std::clamp(0.58f + 0.34f * hoverT + 0.42f * selT, 0.58f, 1.0f);
		const int tintByte = static_cast<int>(imgBrightness * 255.0f);
		const ImU32 imgTint = IM_COL32(tintByte, tintByte, tintByte, 255);

		if (a_srv) {
			const float zoom = 0.015f * hoverT;
			const ImVec2 duv((a_uv1.x - a_uv0.x) * zoom, (a_uv1.y - a_uv0.y) * zoom);
			dl->AddImage(
				ImTextureRef(reinterpret_cast<void*>(a_srv)),
				p0, p1,
				ImVec2(a_uv0.x + duv.x, a_uv0.y + duv.y),
				ImVec2(a_uv1.x - duv.x, a_uv1.y - duv.y),
				imgTint);
		} else {
			dl->AddRectFilled(p0, p1, theme::ToU32(theme::Palette::GlassDeep));
		}

		// Razor-sharp 0px border: pure #FFFFFF 1.5px when selected, subtle hairline otherwise.
		const ImVec4 borderCol = a_selected ?
		                             theme::Palette::AccentHover :
		                             theme::LerpColor(theme::Palette::HairlineHi, theme::Palette::AccentHover, hoverT * 0.65f);
		dl->AddRect(p0, p1, theme::ToU32(borderCol), 0.0f, 0, a_selected ? 1.5f * m.scale : 1.0f);

		// Clean editorial caption BELOW the image (never cluttering the photograph!).
		const float capY = p1.y + 8.0f * m.scale;
		const float titleSize = a_selected ? m.FontHeading() : m.FontValue();
		ImGui::PushFont(g_ctx.regularFont, titleSize);
		const ImVec4 titleCol = a_selected ?
		                            theme::Palette::AccentHover :
		                            theme::LerpColor(theme::Palette::TextSecondary, theme::Palette::TextPrimary, hoverT);
		dl->AddText(ImVec2(p0.x, capY), theme::ToU32(titleCol), a_title);
		ImGui::PopFont();

		if (a_tag && *a_tag) {
			ImGui::PushFont(g_ctx.regularFont, m.FontMicro());
			const ImVec2 tsz = ImGui::CalcTextSize(a_tag);
			dl->AddText(
				ImVec2(p1.x - tsz.x, capY + (a_selected ? 3.5f : 2.0f) * m.scale),
				theme::ToU32(theme::Palette::TextMuted, a_selected ? 1.25f : 0.90f),
				a_tag);
			ImGui::PopFont();
		}

		return clicked;
	}

	bool GlassButton(
		const char* a_id,
		const char* a_label,
		bool a_primary,
		const ImVec2& a_size) noexcept
	{
		const auto& m = g_ctx.metrics;
		ImGui::PushFont(g_ctx.regularFont, m.FontValue());
		const ImVec2 tsz = ImGui::CalcTextSize(a_label);
		const ImVec2 sz(
			a_size.x > 0.0f ? a_size.x : (tsz.x + 24.0f * m.scale),
			a_size.y > 0.0f ? a_size.y : 34.0f * m.scale);
		const ImVec2 p0 = ImGui::GetCursorScreenPos();
		const ImVec2 p1(p0.x + sz.x, p0.y + sz.y);

		const bool clicked = ImGui::InvisibleButton(a_id, sz);
		const bool hov = ImGui::IsItemHovered();
		if (hov)
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

		const float hovT = Animate(ImGui::GetItemID() + 60, hov ? 1.0f : 0.0f, 18.0f);
		auto* dl = ImGui::GetWindowDrawList();

		// Sharp 0px hairline editorial bar (zero rounded web button boxes!).
		if (a_primary || hovT > 0.01f) {
			const float bgA = a_primary ? (0.10f + 0.06f * hovT) : (0.07f * hovT);
			dl->AddRectFilled(p0, p1, IM_COL32(255, 255, 255, static_cast<int>(bgA * 255.0f)));
		}
		if (a_primary) {
			dl->AddRectFilled(p0, ImVec2(p0.x + 2.0f * m.scale, p1.y), theme::ToU32(theme::Palette::Accent));
		}
		const ImVec4 borderCol = a_primary ?
		                             theme::Palette::HairlineHi :
		                             theme::LerpColor(theme::Palette::Hairline, theme::Palette::HairlineHi, hovT);
		dl->AddRect(p0, p1, theme::ToU32(borderCol), 0.0f, 0, 1.0f);

		const ImVec4 textCol = a_primary ?
		                           theme::Palette::AccentHover :
		                           theme::LerpColor(theme::Palette::TextBody, theme::Palette::AccentHover, hovT);
		dl->AddText(ImVec2(p0.x + (sz.x - tsz.x) * 0.5f, p0.y + (sz.y - tsz.y) * 0.5f), theme::ToU32(textCol), a_label);
		ImGui::PopFont();
		return clicked;
	}

	bool EditorialLink(
		const char* a_id,
		const char* a_label,
		bool a_active,
		float a_fontSize) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float fsz = a_fontSize > 0.0f ? a_fontSize : m.FontSmall();
		const ImVec2 tsz = CalcTextSizeAt(g_ctx.regularFont, fsz, a_label);
		const float h = tsz.y + 8.0f * m.scale;
		const ImVec2 p0 = ImGui::GetCursorScreenPos();

		const bool clicked = ImGui::InvisibleButton(a_id, ImVec2(tsz.x + 4.0f * m.scale, h));
		const bool hov = ImGui::IsItemHovered();
		if (hov)
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

		const float hovT = Animate(ImGui::GetItemID() + 64, hov ? 1.0f : 0.0f, 18.0f);
		auto* dl = ImGui::GetWindowDrawList();
		const ImVec4 col = a_active ?
		                       theme::Palette::AccentHover :
		                       theme::LerpColor(theme::Palette::TextSecondary, theme::Palette::AccentHover, hovT);

		ImGui::PushFont(g_ctx.regularFont, fsz);
		AddTextShadowed(dl, ImVec2(p0.x, p0.y + 2.0f * m.scale), theme::ToU32(col), a_label);
		ImGui::PopFont();

		if (a_active) {
			dl->AddRectFilled(
				ImVec2(p0.x, p0.y + h - 1.5f * m.scale),
				ImVec2(p0.x + tsz.x, p0.y + h),
				theme::ToU32(theme::Palette::Accent));
		}
		return clicked;
	}

	bool ChoiceRow(
		const char* a_id,
		const char* a_label,
		std::span<const char* const> a_labels,
		int& a_selected,
		const char* a_tooltip,
		bool a_modified,
		bool* a_resetPressed) noexcept
	{
		if (a_labels.empty())
			return false;
		const auto& m = g_ctx.metrics;
		const float availW = ImGui::GetContentRegionAvail().x;
		const float rowH = m.RowHeight();
		const ImVec2 p0 = ImGui::GetCursorScreenPos();
		const ImVec2 p1(p0.x + availW, p0.y + rowH);
		const float cy = (p0.y + p1.y) * 0.5f;

		const int curIdx = std::clamp(a_selected, 0, static_cast<int>(a_labels.size()) - 1);
		const char* curText = a_labels[curIdx];
		const ImVec2 csz = CalcTextSizeAt(g_ctx.regularFont, m.FontValue(), curText);
		const float hitW = (std::min)(availW * 0.52f, (std::max)(csz.x + 32.0f * m.scale, 100.0f * m.scale));

		if (a_modified && a_resetPressed) {
			char rstId[128];
			std::snprintf(rstId, sizeof(rstId), "%s##rst", a_id);
			*a_resetPressed = DrawModifiedResetDot(
				rstId,
				ImVec2(p1.x - hitW - 12.0f * m.scale, cy),
				2.6f * m.scale,
				true);
		}

		char popupId[128];
		std::snprintf(popupId, sizeof(popupId), "%s##pop", a_id);

		ImGui::SetCursorScreenPos(ImVec2(p1.x - hitW, p0.y));
		const bool openPopup = ImGui::InvisibleButton(a_id, ImVec2(hitW, rowH));
		const bool btnHov = ImGui::IsItemHovered();
		const bool rowHov = btnHov || (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(p0, p1));
		if (btnHov) {
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			HoverTip(a_tooltip);
		} else if (rowHov && a_tooltip && *a_tooltip) {
			ShowTooltipImmediate(a_tooltip);
		}
		if (openPopup)
			ImGui::OpenPopup(popupId);

		const float hovT = Animate(ImGui::GetItemID() + 70, rowHov ? 1.0f : 0.0f, 18.0f);
		auto* dl = ImGui::GetWindowDrawList();
		dl->AddLine(ImVec2(p0.x, p1.y - 1.0f), ImVec2(p1.x, p1.y - 1.0f), theme::ToU32(theme::Palette::Hairline), 1.0f);
		DrawLeftFocusBar(dl, p0, rowH, hovT);

		ImGui::PushFont(g_ctx.regularFont, m.FontBody());
		const ImVec2 lsz = ImGui::CalcTextSize(a_label);
		const ImVec4 lcol = theme::LerpColor(theme::Palette::TextBody, theme::Palette::TextPrimary, hovT);
		dl->AddText(ImVec2(p0.x + 4.0f * m.scale * hovT, cy - lsz.y * 0.5f), theme::ToU32(lcol), a_label);
		ImGui::PopFont();

		// Right pure typographic value + subtle down caret (zero pill box!).
		ImGui::PushFont(g_ctx.regularFont, m.FontValue());
		const float caretGap = 14.0f * m.scale;
		const float valX = (std::max)(p1.x - caretGap - csz.x, p1.x - hitW + 4.0f * m.scale);
		dl->PushClipRect(ImVec2(p1.x - hitW, p0.y), ImVec2(p1.x - caretGap + 2.0f * m.scale, p1.y), true);
		dl->AddText(ImVec2(valX, cy - csz.y * 0.5f), theme::ToU32(theme::Palette::TextPrimary), curText);
		dl->PopClipRect();
		ImGui::PopFont();

		const float cx = p1.x - 5.0f * m.scale;
		const float cr = 3.0f * m.scale;
		const ImU32 caretCol = theme::ToU32(theme::LerpColor(theme::Palette::TextMuted, theme::Palette::TextPrimary, hovT));
		dl->AddLine(ImVec2(cx - cr, cy - cr * 0.45f), ImVec2(cx, cy + cr * 0.55f), caretCol, 1.2f * m.scale);
		dl->AddLine(ImVec2(cx, cy + cr * 0.55f), ImVec2(cx + cr, cy - cr * 0.45f), caretCol, 1.2f * m.scale);

		bool changed = false;
		ImGui::SetNextWindowPos(ImVec2(p1.x - hitW, p1.y));
		ImGui::SetNextWindowSizeConstraints(ImVec2(hitW, 0.0f), ImVec2(hitW * 1.4f, 280.0f * m.scale));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f * m.scale, 6.0f * m.scale));
		ImGui::PushStyleColor(ImGuiCol_PopupBg, theme::Palette::GlassDeep);
		ImGui::PushStyleColor(ImGuiCol_Border, theme::Palette::HairlineHi);
		if (ImGui::BeginPopup(popupId)) {
			ImGui::PushFont(g_ctx.regularFont, m.FontValue());
			for (int i = 0; i < static_cast<int>(a_labels.size()); ++i) {
				if (ImGui::Selectable(a_labels[i], i == curIdx)) {
					if (a_selected != i) {
						a_selected = i;
						changed = true;
					}
				}
			}
			ImGui::PopFont();
			ImGui::EndPopup();
		}
		ImGui::PopStyleColor(2);
		ImGui::PopStyleVar();

		AdvanceWidgetLayout(p0, availW, rowH, 0.0f);
		return changed;
	}

	bool DrawSplitScreenDivider(
		float& a_position01,
		const char* a_leftLabel,
		const char* a_rightLabel,
		bool a_interactive) noexcept
	{
		const auto& m = g_ctx.metrics;
		const ImVec2 disp = g_ctx.displaySize;
		if (disp.x < 10.0f || disp.y < 10.0f)
			return false;

		const float x = std::clamp(a_position01, 0.05f, 0.95f) * disp.x;
		auto* dl = ImGui::GetBackgroundDrawList();

		// Delicate luminous vertical divider line.
		dl->AddLine(ImVec2(x, 0.0f), ImVec2(x, disp.y), IM_COL32(0, 0, 0, 115), 3.0f * m.scale);
		dl->AddLine(ImVec2(x, 0.0f), ImVec2(x, disp.y), IM_COL32(255, 255, 255, 210), 1.4f * m.scale);

		// Sharp 0px translucent top badges matching Concept 1 prototype.
		auto drawBadge = [&](const char* a_text, bool a_leftSide, bool a_gold) {
			if (!a_text || !*a_text)
				return;
			ImGui::PushFont(g_ctx.regularFont, m.FontSmall());
			const ImVec2 tsz = ImGui::CalcTextSize(a_text);
			const float padX = 14.0f * m.scale;
			const float padY = 6.0f * m.scale;
			const float bw = tsz.x + padX * 2.0f;
			const float bh = tsz.y + padY * 2.0f;
			const float gap = 16.0f * m.scale;
			const float px = a_leftSide ? (x - gap - bw) : (x + gap);
			const float py = 64.0f * m.scale;
			const ImVec2 bMin(std::clamp(px, 16.0f * m.scale, disp.x - bw - 16.0f * m.scale), py);
			const ImVec2 bMax(bMin.x + bw, bMin.y + bh);
			DrawGlassPanel(dl, bMin, bMax, 0.0f, 0.58f, a_gold);
			dl->AddText(
				ImVec2(bMin.x + padX, bMin.y + padY),
				theme::ToU32(a_gold ? theme::Palette::GoldAccent : theme::Palette::TextPrimary),
				a_text);
			ImGui::PopFont();
		};
		drawBadge(a_leftLabel, true, false);
		drawBadge(a_rightLabel, false, true);

		// Minimal interactive drag grip on the split line when UI is open.
		bool dragged = false;
		const float cy = disp.y * 0.44f;
		const float gripW = 26.0f * m.scale;
		const float gripH = 26.0f * m.scale;
		if (a_interactive) {
			ImGui::SetNextWindowPos(ImVec2(x - gripW * 0.5f - 6.0f * m.scale, cy - gripH * 0.5f - 6.0f * m.scale));
			ImGui::SetNextWindowSize(ImVec2(gripW + 12.0f * m.scale, gripH + 12.0f * m.scale));
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
			if (ImGui::Begin("##cs_split_handle", nullptr,
					ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings |
						ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollbar)) {
				ImGui::InvisibleButton("##drag", ImVec2(gripW + 12.0f * m.scale, gripH + 12.0f * m.scale));
				const bool hov = ImGui::IsItemHovered();
				const bool act = ImGui::IsItemActive();
				if (hov || act)
					ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
				if (act) {
					const float next = std::clamp(ImGui::GetIO().MousePos.x / disp.x, 0.05f, 0.95f);
					if (std::fabs(next - a_position01) > 0.0005f) {
						a_position01 = next;
						dragged = true;
					}
				}
				const float hotT = Animate(ImGui::GetID("split_hdl"), (hov || act) ? 1.0f : 0.0f, 18.0f);
				auto* fdl = ImGui::GetWindowDrawList();
				const ImVec2 gMin(x - gripW * 0.5f, cy - gripH * 0.5f);
				const ImVec2 gMax(x + gripW * 0.5f, cy + gripH * 0.5f);
				fdl->AddRectFilled(gMin, gMax, theme::ToU32(theme::Palette::GlassDeep, 0.72f + 0.22f * hotT));
				fdl->AddRect(gMin, gMax, theme::ToU32(theme::LerpColor(theme::Palette::HairlineHi, theme::Palette::AccentHover, hotT)), 0.0f, 0, 1.0f);

				const ImU32 arrCol = theme::ToU32(theme::Palette::AccentHover);
				const float ax = 5.0f * m.scale;
				const float ay = 3.5f * m.scale;
				fdl->AddLine(ImVec2(x - ax * 0.45f, cy - ay), ImVec2(x - ax * 1.15f, cy), arrCol, 1.3f * m.scale);
				fdl->AddLine(ImVec2(x - ax * 1.15f, cy), ImVec2(x - ax * 0.45f, cy + ay), arrCol, 1.3f * m.scale);
				fdl->AddLine(ImVec2(x + ax * 0.45f, cy - ay), ImVec2(x + ax * 1.15f, cy), arrCol, 1.3f * m.scale);
				fdl->AddLine(ImVec2(x + ax * 1.15f, cy), ImVec2(x + ax * 0.45f, cy + ay), arrCol, 1.3f * m.scale);
			}
			ImGui::End();
			ImGui::PopStyleVar();
		}
		return dragged;
	}
}
