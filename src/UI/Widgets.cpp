#include "UI/Widgets.h"

#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace cs::ui::widgets
{
	namespace
	{
		using theme::LerpColor;
		using theme::Palette;
		using theme::ToU32;

		std::unordered_map<ImGuiID, float> g_anim;
		std::unordered_map<ImGuiID, bool> g_open;
		// Sliders edited since their last finished edit.
		std::unordered_set<ImGuiID> g_dirty;

		// The slider under the mouse button.
		struct Drag
		{
			ImGuiID id{};
			float startMouse{};
			float grab{};
			float anchorMouse{};
			float anchorNorm{};
			bool fine{};
			bool moved{};
			bool keepPanel{};
			int frame = -10;
		};
		Drag g_drag;
		// The row that stays while the panel fades, kept until the panel is back.
		ImGuiID g_fadeRow{};
		float g_fade{};

		// The number being typed.
		struct Typing
		{
			ImGuiID id{};
			char text[64]{};
			bool focus{};
		};
		Typing g_typing;

		struct Armed
		{
			ImGuiID id{};
			double until{};
		};
		Armed g_armed;

		// How far open the section above is; a heading starts over.
		float g_openAbove{};

		HoverInfo g_hover;
		double g_hoverTime = -100.0;

		constexpr float kDisabled = 0.42f;

		[[nodiscard]] bool IsDisabled() noexcept { return (ImGui::GetCurrentContext()->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0; }

		// Registers an item's footprint after custom drawing moved the cursor.
		void Advance(const ImVec2& a_origin, float a_width, float a_height, float a_gap = 0.0f) noexcept
		{
			ImGui::SetCursorScreenPos(a_origin);
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, a_gap));
			ImGui::Dummy(ImVec2(a_width, a_height));
			ImGui::PopStyleVar();
		}

		void Hand() noexcept { ImGui::SetMouseCursor(ImGuiMouseCursor_Hand); }

		[[nodiscard]] ImVec4 Dimmed(const ImVec4& a_col, float a_alpha) noexcept { return ImVec4(a_col.x, a_col.y, a_col.z, a_col.w * a_alpha); }

		[[nodiscard]] std::string_view Says(bool a_on) noexcept
		{
			return GetFrameContext().isChinese ? (a_on ? "开启" : "关闭") : (a_on ? "On" : "Off");
		}

		// ---- numbers ----

		// Digits after the point in a printf format.
		[[nodiscard]] int Precision(const char* a_format) noexcept
		{
			const char* percent = a_format ? std::strchr(a_format, '%') : nullptr;
			while (percent && percent[1] == '%')
				percent = std::strchr(percent + 2, '%');
			const char* point = percent ? std::strchr(percent, '.') : nullptr;
			return point && point[1] >= '0' && point[1] <= '9' ? point[1] - '0' : 2;
		}

		[[nodiscard]] float RoundTo(float a_value, int a_digits) noexcept
		{
			const double k = std::pow(10.0, a_digits);
			return static_cast<float>(std::round(static_cast<double>(a_value) * k) / k);
		}

		[[nodiscard]] float ToNorm(float a_value, const SliderSpec& a_spec) noexcept
		{
			const float lo = a_spec.min;
			const float hi = a_spec.max;
			if (hi <= lo)
				return 0.0f;
			const float value = std::clamp(a_value, lo, hi);
			if (a_spec.logarithmic && lo > 0.0f)
				return std::clamp((std::log(value) - std::log(lo)) / (std::log(hi) - std::log(lo)), 0.0f, 1.0f);
			if (a_spec.logarithmic && lo == 0.0f)
				return std::cbrt(value / hi);
			return (value - lo) / (hi - lo);
		}

		[[nodiscard]] float FromNorm(float a_norm, const SliderSpec& a_spec) noexcept
		{
			const float lo = a_spec.min;
			const float hi = a_spec.max;
			const float n = std::clamp(a_norm, 0.0f, 1.0f);
			float value = lo + n * (hi - lo);
			if (a_spec.logarithmic && lo > 0.0f)
				value = std::exp(std::log(lo) + n * (std::log(hi) - std::log(lo)));
			else if (a_spec.logarithmic && lo == 0.0f)
				value = hi * n * n * n;
			value = a_spec.integer ? std::round(value) : RoundTo(value, Precision(a_spec.format));
			return std::clamp(value, lo, hi);
		}

		// One key press: about a hundredth of the range, at least one unit of what is shown.
		[[nodiscard]] float NudgeStep(const SliderSpec& a_spec, bool a_fine) noexcept
		{
			const float unit = a_spec.integer ? 1.0f : static_cast<float>(std::pow(10.0, -Precision(a_spec.format)));
			if (a_fine)
				return unit;
			const float raw = (a_spec.max - a_spec.min) / 100.0f;
			const float decade = std::pow(10.0f, std::floor(std::log10((std::max)(raw, 1e-6f))));
			const float lead = raw / decade;
			const float nice = (lead < 1.5f ? 1.0f : lead < 3.5f ? 2.0f :
												 lead < 7.5f     ? 5.0f :
																   10.0f) *
			                   decade;
			return (std::max)(unit, a_spec.integer ? (std::max)(1.0f, std::round(nice)) : nice);
		}

		// ---- text fields ----

		struct Field
		{
			bool active{};
			bool over{};
		};

		// An ImGui text field without a box, its text centred in the height; a_input submits the widget itself.
		template <class Input>
		Field TextField(const ImVec2& a_min, const ImVec2& a_max, float a_size, float a_pad, bool a_focus, Input&& a_input) noexcept
		{
			ImGui::SetCursorScreenPos(a_min);
			ImGui::PushFont(GetFrameContext().sans, a_size);
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(a_pad, (a_max.y - a_min.y - a_size) * 0.5f));
			ImGui::SetNextItemWidth(a_max.x - a_min.x);
			if (a_focus)
				ImGui::SetKeyboardFocusHere();
			a_input();
			const Field field{ ImGui::IsItemActive(), ImGui::IsItemHovered() };
			if (field.over)
				ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
			ImGui::PopStyleVar();
			ImGui::PopFont();
			return field;
		}

		// The line under a field; the accent runs along it while the field has the keyboard.
		void Underline(ImDrawList* a_dl, ImGuiID a_id, float a_x0, float a_x1, float a_y, const Field& a_field) noexcept
		{
			const float hair = Hair();
			const float hover = Animate(a_id + 1, a_field.over ? 1.0f : 0.0f, 18.0f);
			const float active = Animate(a_id + 2, a_field.active ? 1.0f : 0.0f, 16.0f);
			Fill(a_dl, a_x0, a_y - hair, a_x1, a_y, ToU32(Palette::LineStrong, 1.0f + 0.9f * hover));
			if (active > 0.01f)
				Stroke(a_dl, ImVec2(a_x0, a_y - hair), ImVec2(a_x0 + (a_x1 - a_x0) * Smooth(active), a_y), Palette::Amber, active);
		}

		// The field that replaces a number while it is typed; true when a number was entered.
		bool TypeNumber(const ImVec2& a_min, const ImVec2& a_max, float& a_value) noexcept
		{
			const auto& m = GetFrameContext().metrics;
			bool entered = false, left = false, edited = false;
			const auto field = TextField(a_min, a_max, m.FontValue(), 4.0f * m.scale, std::exchange(g_typing.focus, false), [&] {
				entered = ImGui::InputText("##type", g_typing.text, sizeof(g_typing.text),
					ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CharsScientific);
				left = ImGui::IsItemDeactivated();
				edited = ImGui::IsItemDeactivatedAfterEdit();
			});
			Stroke(ImGui::GetWindowDrawList(), ImVec2(a_min.x, a_max.y - Hair()), a_max, Palette::Amber, field.active ? 1.0f : 0.6f);
			if (!entered && !left)
				return false;
			g_typing.id = 0;
			if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || (!entered && !edited))
				return false;
			char* end = nullptr;
			const float typed = std::strtof(g_typing.text, &end);
			if (end == g_typing.text || !std::isfinite(typed))
				return false;
			a_value = typed;
			return true;
		}

		void BeginTyping(ImGuiID a_id, float a_value, int a_digits) noexcept
		{
			g_typing = {};
			g_typing.id = a_id;
			g_typing.focus = true;
			std::snprintf(g_typing.text, sizeof(g_typing.text), "%.*f", a_digits, static_cast<double>(a_value));
		}

		// ---- rows ----

		struct Row
		{
			ImVec2 p0{};
			ImVec2 p1{};
			float width{};
			float cy{};
			// Left edge of the control column.
			float control{};
			float hover{};
			float dim = 1.0f;
			bool hovered{};
			ImGuiID id{};
			ImDrawList* dl{};
		};

		// Lays the row out and draws its light, line, mark and label; false when it is scrolled out of view.
		bool BeginRow(const RowText& a_text, float a_labelColumn, Row& a_row, RowOutcome& a_out, bool a_rightClickResets = true) noexcept
		{
			const auto& ctx = GetFrameContext();
			const auto& m = ctx.metrics;
			const float s = m.scale;
			const float height = m.RowHeight();
			a_row.dl = ImGui::GetWindowDrawList();
			a_row.p0 = ImGui::GetCursorScreenPos();
			a_row.width = ImGui::GetContentRegionAvail().x;
			a_row.p1 = ImVec2(a_row.p0.x + a_row.width, a_row.p0.y + height);
			a_row.cy = a_row.p0.y + height * 0.5f;
			a_row.control = a_row.p0.x + a_labelColumn;
			a_row.id = ImGui::GetID(a_text.id);

			const ImVec2 plate0(a_row.p0.x - m.Gutter(), a_row.p0.y);
			const ImVec2 plate1(a_row.p1.x + m.Gutter() * 0.6f, a_row.p1.y);
			// An active item must be submitted every frame, so nothing is skipped while one is held.
			if (ImGui::GetActiveID() == 0 && g_typing.id == 0 && !ImGui::IsRectVisible(plate0, plate1)) {
				Advance(a_row.p0, a_row.width, height);
				return false;
			}

			const bool disabled = IsDisabled();
			a_row.dim = disabled ? kDisabled : 1.0f;
			const bool held = g_drag.id == a_row.id;
			a_row.hovered = held || (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(plate0, plate1));
			a_row.hover = Animate(a_row.id + 1, a_row.hovered ? 1.0f : 0.0f, 20.0f);

			const float lone = g_fadeRow == a_row.id ? g_fade : 0.0f;
			if (lone > 0.01f)
				Plate(a_row.dl, plate0, plate1, 0.80f, lone);
			if (lone < 0.99f) {
				RowLight(a_row.dl, plate0, plate1, a_row.hover * (1.0f - lone));
				Fill(a_row.dl, a_row.p0.x, a_row.p1.y - Hair(), a_row.p1.x, a_row.p1.y, ToU32(Palette::Line, 1.0f - lone));
			}

			if (a_text.modified && a_text.resettable && !disabled) {
				ImGui::PushID(a_text.id);
				ImGui::SetCursorScreenPos(plate0);
				if (ImGui::InvisibleButton("##reset", ImVec2(m.Gutter() - 1.0f, height)))
					a_out.reset = true;
				const bool over = ImGui::IsItemHovered();
				ImGui::PopID();
				if (over)
					Hand();
				const float grow = Animate(a_row.id + 2, over ? 1.0f : 0.0f, 20.0f);
				const ImVec2 mark(a_row.p0.x - 11.0f * s, a_row.cy);
				Glow(a_row.dl, mark, (7.0f + 4.0f * grow) * s, Palette::Amber, 0.35f + 0.30f * grow);
				a_row.dl->AddCircleFilled(mark, (2.0f + 1.4f * grow) * s, ToU32(LerpColor(Palette::Amber, Palette::Bright, grow * 0.5f)));
				if (a_rightClickResets && a_row.hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
					a_out.reset = true;
			}

			Text(a_row.dl, ctx.sans, m.FontBody(), ImVec2(a_row.p0.x + 3.0f * s * a_row.hover, a_row.cy - m.FontBody() * 0.5f),
				Dimmed(LerpColor(Palette::TextBody, Palette::Bright, a_row.hover), a_row.dim), a_text.label, a_labelColumn - 12.0f * s);

			if (a_row.hovered)
				ReportHover(a_text.label, a_text.tip, a_text.meta);
			ImGui::SetCursorScreenPos(a_row.p0);
			return true;
		}

		void EndRow(const Row& a_row) noexcept { Advance(a_row.p0, a_row.width, a_row.p1.y - a_row.p0.y); }

		// English names run longer than Chinese ones.
		[[nodiscard]] float LabelColumn() noexcept
		{
			const auto& ctx = GetFrameContext();
			return ctx.metrics.LabelColumn() + (ctx.isChinese ? 0.0f : 20.0f * ctx.metrics.scale);
		}

		// The label column widens for a long label instead of cutting it.
		[[nodiscard]] float LabelColumnFor(std::string_view a_label) noexcept
		{
			const auto& ctx = GetFrameContext();
			const auto& m = ctx.metrics;
			const float wanted = Measure(ctx.sans, m.FontBody(), a_label).x + 15.0f * m.scale;
			return std::clamp(wanted, LabelColumn(), LabelColumn() + 56.0f * m.scale);
		}

		// The dragged row draws at full strength while the rest of the panel fades.
		[[nodiscard]] float RowAlpha(const char* a_id) noexcept
		{
			return g_fade > 0.0f && g_fadeRow == ImGui::GetID(a_id) ? 1.0f : theme::g_alpha;
		}

		[[nodiscard]] ImVec4 ValueInk(bool a_modified, float a_hover, float a_dim) noexcept
		{
			return Dimmed(a_modified ? LerpColor(Palette::Amber, Palette::Bright, 0.25f * a_hover) : LerpColor(Palette::TextBody, Palette::Bright, a_hover), a_dim);
		}

		// A value as it stands in the value column: the figure, and its unit smaller and fainter behind it.
		struct Reading
		{
			std::string_view figure;
			std::string_view unit;
			float unitSize{};
			float gap{};
			float width{};
		};

		[[nodiscard]] Reading Read(std::string_view a_shown) noexcept
		{
			const auto& ctx = GetFrameContext();
			const float size = ctx.metrics.FontDigits();
			Reading reading{ .figure = a_shown };
			// The degree sign hangs high and stays with the figure.
			constexpr std::string_view kDegree = "°";
			if (const auto last = a_shown.find_last_of("0123456789"); last != std::string_view::npos && a_shown.find_first_not_of("0123456789.,:+- ") > last) {
				const auto end = last + 1 + (a_shown.substr(last + 1).starts_with(kDegree) ? kDegree.size() : 0);
				if (const auto unit = a_shown.find_first_not_of(' ', end); unit != std::string_view::npos) {
					reading.figure = a_shown.substr(0, end);
					reading.unit = a_shown.substr(unit);
					reading.unitSize = size * 0.84f;
					reading.gap = size * (unit > end ? 0.26f : 0.10f);
				}
			}
			reading.width = Measure(ctx.digits, size, reading.figure).x;
			if (!reading.unit.empty())
				reading.width += reading.gap + Measure(ctx.digits, reading.unitSize, reading.unit).x;
			return reading;
		}

		// Right-aligned at a_right, the unit on the figure's baseline.
		void DrawReading(ImDrawList* a_dl, float a_right, float a_cy, const Reading& a_reading, const ImVec4& a_ink) noexcept
		{
			const auto& ctx = GetFrameContext();
			const float size = ctx.metrics.FontDigits();
			const ImVec2 at(a_right - a_reading.width, a_cy - size * 0.5f);
			Text(a_dl, ctx.digits, size, at, a_ink, a_reading.figure);
			if (!a_reading.unit.empty())
				Text(a_dl, ctx.digits, a_reading.unitSize, ImVec2(a_right - Measure(ctx.digits, a_reading.unitSize, a_reading.unit).x, at.y + (size - a_reading.unitSize) * 0.86f), Dimmed(a_ink, 0.62f), a_reading.unit);
		}

		// A hairline that brightens from its origin to the handle, a short upright stroke.
		void DrawTrack(ImDrawList* a_dl, float a_x0, float a_x1, float a_cy, float a_origin, float a_norm, float a_default, float a_hover, float a_held, float a_dim) noexcept
		{
			const float s = GetFrameContext().metrics.scale;
			const float w = a_x1 - a_x0;
			const float hair = Hair();
			const float y = Snap(a_cy - hair * 0.5f);
			a_dl->AddRectFilled(ImVec2(a_x0, y), ImVec2(a_x1, y + hair), ToU32(Palette::Track, a_dim));
			const float at = Snap(a_x0 + w * a_norm);
			const float from = Snap(a_x0 + w * a_origin);
			const ImVec4 ink = LerpColor(Palette::Bright, Palette::Amber, a_held);
			if (std::fabs(at - from) > 0.5f) {
				const float thick = hair * 2.0f;
				const float top = y - Snap((thick - hair) * 0.5f);
				const ImU32 faint = ToU32(ink, 0.34f * a_dim);
				const ImU32 lit = ToU32(ink, 0.96f * a_dim);
				if (at > from)
					a_dl->AddRectFilledMultiColor(ImVec2(from, top), ImVec2(at, top + thick), faint, lit, lit, faint);
				else
					a_dl->AddRectFilledMultiColor(ImVec2(at, top), ImVec2(from, top + thick), lit, faint, faint, lit);
			}
			if (std::isfinite(a_default)) {
				const float x = Snap(a_x0 + w * a_default);
				if (std::fabs(x - at) > 3.0f * s)
					Fill(a_dl, x, a_cy + 4.0f * s, x + hair, a_cy + 8.0f * s, ToU32(Palette::TextMuted, a_dim));
			}
			const float hw = (std::max)(Snap((1.0f + 0.35f * a_hover) * s), 1.0f);
			const float hh = Snap((7.0f + 1.5f * a_hover) * s);
			const float cy = Snap(a_cy);
			Glow(a_dl, ImVec2(at, cy), (13.0f + 3.0f * a_hover) * s, ink, (0.20f + 0.18f * a_hover + 0.14f * a_held) * a_dim);
			a_dl->AddRectFilled(ImVec2(at - hw, cy - hh), ImVec2(at + hw, cy + hh), ToU32(ink, a_dim));
		}

		// One choice of several side by side.
		void DrawOption(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, float a_size, std::string_view a_label, bool a_selected, bool a_over, ImGuiID a_id) noexcept
		{
			const float hover = Animate(a_id + 1, a_over ? 1.0f : 0.0f, 18.0f);
			const float chosen = Animate(a_id + 2, a_selected ? 1.0f : 0.0f, 16.0f);
			const float room = a_max.x - a_min.x;
			const float width = (std::min)(Measure(GetFrameContext().sans, a_size, a_label).x, room);
			Text(a_dl, GetFrameContext().sans, a_size, ImVec2((a_min.x + a_max.x - width) * 0.5f, (a_min.y + a_max.y - a_size) * 0.5f),
				LerpColor(LerpColor(Palette::TextSecondary, Palette::TextBody, hover), Palette::Bright, chosen), a_label, room);
		}

		// The accent under the choice made, from a_from to a_to along the control, with a_light rising from it; it
		// glides to a new choice.
		void DrawChosen(ImDrawList* a_dl, ImGuiID a_id, float a_left, float a_from, float a_to, float a_top, float a_bottom, float a_light, bool a_any) noexcept
		{
			const float s = GetFrameContext().metrics.scale;
			const float shown = Animate(a_id + 1, a_any ? 1.0f : 0.0f, 18.0f);
			if (a_any && shown < 0.02f) {
				g_anim[a_id + 2] = a_from;
				g_anim[a_id + 3] = a_to;
			}
			if (shown <= 0.01f)
				return;
			const float x0 = a_left + (a_any ? Animate(a_id + 2, a_from, 20.0f) : g_anim[a_id + 2]);
			const float x1 = a_left + (a_any ? Animate(a_id + 3, a_to, 20.0f) : g_anim[a_id + 3]);
			if (a_light > 0.0f)
				Rise(a_dl, ImVec2(x0, a_top), ImVec2(x1, a_bottom), Palette::Amber, a_light * shown);
			Stroke(a_dl, ImVec2(x0, a_bottom - Snap(2.0f * s)), ImVec2(x1, a_bottom), Palette::Amber, shown);
		}
	}

	void BeginFrame(const Context& a_ctx) noexcept
	{
		SetPaintContext(a_ctx);
		const int frame = ImGui::GetFrameCount();
		if (g_drag.id != 0 && frame - g_drag.frame > 1)
			g_drag.id = 0;
		const bool fading = a_ctx.fadeOnDrag && g_drag.id != 0 && g_drag.moved && !g_drag.keepPanel;
		if (fading)
			g_fadeRow = g_drag.id;
		const float dt = std::clamp(a_ctx.deltaTime, 0.0005f, 0.05f);
		g_fade += ((fading ? 1.0f : 0.0f) - g_fade) * (1.0f - std::exp(-(fading ? 14.0f : 9.0f) * dt));
		if (!fading && g_fade < 0.01f) {
			g_fade = 0.0f;
			g_fadeRow = 0;
		}
		if (g_armed.id != 0 && ImGui::GetTime() > g_armed.until)
			g_armed = {};
	}

	float Animate(ImGuiID a_id, float a_target, float a_speed) noexcept
	{
		auto [it, inserted] = g_anim.try_emplace(a_id, a_target);
		if (inserted)
			return a_target;
		const float dt = std::clamp(GetFrameContext().deltaTime, 0.0005f, 0.05f);
		it->second += (a_target - it->second) * (1.0f - std::exp(-a_speed * dt));
		if (std::fabs(a_target - it->second) < 0.002f)
			it->second = a_target;
		return it->second;
	}

	float DragFade() noexcept { return g_fade; }

	// ---- the description strip ----

	void ReportHover(std::string_view a_title, std::string_view a_text, std::string_view a_meta)
	{
		g_hoverTime = ImGui::GetTime();
		if (g_hover.title == a_title && g_hover.text == a_text && g_hover.meta == a_meta)
			return;
		g_hover = { std::string(a_title), std::string(a_text), std::string(a_meta) };
	}

	const HoverInfo* CurrentHover() noexcept
	{
		// Stays while the pointer crosses the gap between two rows.
		return ImGui::GetTime() - g_hoverTime < 0.35 ? &g_hover : nullptr;
	}

	void DescribeItem(std::string_view a_title, std::string_view a_text)
	{
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
			ReportHover(a_title, a_text);
	}

	void HoverTip(const char* a_text) noexcept
	{
		if (!a_text || !*a_text || !ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_NoSharedDelay))
			return;
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * m.scale, 11.0f * m.scale));
		if (ImGui::BeginTooltip()) {
			auto* dl = ImGui::GetWindowDrawList();
			const ImVec2 lo = ImGui::GetWindowPos();
			const ImVec2 size = ImGui::GetWindowSize();
			Plate(dl, lo, ImVec2(lo.x + size.x, lo.y + size.y), 0.90f);
			const float font = m.FontSmall();
			const float width = (std::min)(Measure(ctx.sans, font, a_text).x, 320.0f * m.scale);
			ImGui::Dummy(ImVec2(width, Paragraph(dl, font, ImGui::GetCursorScreenPos(), ToU32(Palette::TextBody), a_text, width)));
			ImGui::EndTooltip();
		}
		ImGui::PopStyleVar();
	}

	// ---- structure ----

	void SectionHeader(const char* a_title) noexcept
	{
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		g_openAbove = 0.0f;
		ImGui::Dummy(ImVec2(0.0f, 22.0f * s));
		const float width = ImGui::GetContentRegionAvail().x;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const float height = 24.0f * s;
		const float cy = pos.y + height * 0.5f;
		auto* dl = ImGui::GetWindowDrawList();
		const float size = ctx.isChinese ? m.FontGroup() : m.FontMicro();
		const ImVec2 at(pos.x, cy - size * 0.5f);
		const float taken = ctx.isChinese ? Tracked(dl, ctx.sans, size, at, Palette::Amber, a_title, 0.20f) : TrackedCapitals(dl, size, at, Palette::Amber, a_title, 0.18f);
		const float from = pos.x + taken + 16.0f * s;
		if (from < pos.x + width)
			Ray(dl, ImVec2(from, cy), ImVec2(pos.x + width, cy + Hair()), Palette::LineStrong);
		Advance(pos, width, height, 3.0f * s);
	}

	bool CollapsibleSection(const char* a_id, const char* a_title, bool a_defaultOpen) noexcept
	{
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const ImGuiID id = ImGui::GetID(a_id);
		bool& open = g_open.try_emplace(id, a_defaultOpen).first->second;
		const float width = ImGui::GetContentRegionAvail().x;
		const float height = m.RowHeight();
		// An open section stands off from the rows before it, and what follows stands off from it.
		const float turn = Animate(id + 2, open ? 1.0f : 0.0f, 18.0f);
		if (const float apart = (std::max)(turn, std::exchange(g_openAbove, turn)); apart > 0.0f)
			ImGui::Dummy(ImVec2(0.0f, 12.0f * s * apart));
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		ImGui::SetCursorScreenPos(ImVec2(pos.x - m.Gutter(), pos.y));
		if (ImGui::InvisibleButton(a_id, ImVec2(width + m.Gutter() * 1.6f, height)))
			open = !open;
		const bool hovered = ImGui::IsItemHovered();
		if (hovered)
			Hand();
		const float hover = Animate(id + 1, hovered ? 1.0f : 0.0f, 20.0f);
		auto* dl = ImGui::GetWindowDrawList();
		RowLight(dl, ImVec2(pos.x - m.Gutter(), pos.y), ImVec2(pos.x + width + m.Gutter() * 0.6f, pos.y + height), hover);
		// Closed it is one more row; open it turns into the heading of what follows.
		const float cy = pos.y + height * 0.5f;
		const float size = m.FontValue();
		const ImVec4 ink = LerpColor(LerpColor(Palette::TextSecondary, Palette::Amber, turn), Palette::Bright, hover * (1.0f - 0.6f * turn));
		(void)Tracked(dl, ctx.sans, size, ImVec2(pos.x + 3.0f * s * hover, cy - size * 0.5f), ink, a_title, ctx.isChinese ? 0.08f : 0.03f);
		Chevron(dl, ImVec2(pos.x + width - 5.0f * s, cy), 3.8f * s, turn * 0.25f, ToU32(LerpColor(Palette::TextMuted, ink, (std::max)(hover, turn))));
		Fill(dl, pos.x, pos.y + height - Hair(), pos.x + width, pos.y + height, ToU32(LerpColor(Palette::Line, Palette::LineStrong, turn)));
		Advance(pos, width, height);
		return open;
	}

	void OpenSection(const char* a_id) noexcept { g_open[ImGui::GetID(a_id)] = true; }

	void Note(std::string_view a_text, bool a_warn) noexcept
	{
		if (a_text.empty())
			return;
		const auto& m = GetFrameContext().metrics;
		const float s = m.scale;
		const float width = ImGui::GetContentRegionAvail().x;
		const float indent = a_warn ? 14.0f * s : 0.0f;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const float top = pos.y + 9.0f * s;
		const float size = m.FontSmall();
		auto* dl = ImGui::GetWindowDrawList();
		const float height = Paragraph(dl, size, ImVec2(pos.x + indent, top), ToU32(a_warn ? LerpColor(Palette::Amber, Palette::Bright, 0.35f) : Palette::TextSecondary), a_text, width - indent);
		if (a_warn)
			Stroke(dl, ImVec2(pos.x, top + 1.0f * s), ImVec2(pos.x + Snap(2.0f * s), top + height), Palette::Amber, 1.0f);
		Advance(pos, width, height + 18.0f * s);
	}

	void RowLight(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, float a_hover, float a_chosen) noexcept
	{
		const float tick = Snap(2.0f * GetFrameContext().metrics.scale);
		if (a_hover > 0.01f) {
			Ray(a_dl, a_min, a_max, Palette::Beam, a_hover * (1.0f - 0.5f * a_chosen));
			if (a_chosen < 0.99f)
				Fill(a_dl, a_min.x, a_min.y, a_min.x + tick, a_max.y, ToU32(Palette::TextBody, 0.55f * a_hover * (1.0f - a_chosen)));
		}
		if (a_chosen > 0.01f) {
			Ray(a_dl, a_min, ImVec2(a_min.x + (a_max.x - a_min.x) * 0.92f, a_max.y), Palette::Amber, 0.20f * a_chosen);
			const float inset = (a_max.y - a_min.y) * 0.5f * (1.0f - 0.62f * a_chosen);
			Stroke(a_dl, ImVec2(a_min.x, a_min.y + inset), ImVec2(a_min.x + tick, a_max.y - inset), Palette::Amber, a_chosen);
		}
	}

	float LampState(ImDrawList* a_dl, float a_right, float a_cy, bool a_value, float a_on, float a_hover, std::string_view a_text) noexcept
	{
		const auto& ctx = GetFrameContext();
		const float s = ctx.metrics.scale;
		const float size = ctx.metrics.FontValue();
		// The lamps of a column stand in line whatever their words.
		const float width = a_text.empty() ? (std::max)(Measure(ctx.sans, size, Says(true)).x, Measure(ctx.sans, size, Says(false)).x) : Measure(ctx.sans, size, a_text).x;
		const float left = a_right - width;
		Text(a_dl, ctx.sans, size, ImVec2(left, a_cy - size * 0.5f), LerpColor(LerpColor(Palette::TextMuted, Palette::TextBody, a_hover), Palette::Bright, a_on), a_text.empty() ? Says(a_value) : a_text);
		const float lamp = left - 16.0f * s;
		Lamp(a_dl, ImVec2(lamp, a_cy), a_on, a_hover);
		return lamp - 8.0f * s;
	}

	float Figures(ImDrawList* a_dl, const ImVec2& a_pos, float a_size, std::span<const Figure> a_figures) noexcept
	{
		const auto& ctx = GetFrameContext();
		const float unitSize = a_size * 0.84f;
		float x = 0.0f;
		for (const auto& figure : a_figures) {
			if (x > 0.0f)
				x += a_size * 1.75f;
			if (a_dl)
				Text(a_dl, ctx.digits, a_size, ImVec2(a_pos.x + x, a_pos.y), Palette::TextBody, figure.value);
			x += Measure(ctx.digits, a_size, figure.value).x + a_size * 0.34f;
			// On the baseline of the value.
			x += Tracked(a_dl, ctx.digits, unitSize, ImVec2(a_pos.x + x, a_pos.y + (a_size - unitSize) * 0.86f), Palette::TextMuted, figure.unit, 0.06f);
		}
		return std::ceil(x);
	}

	ModuleHeaderResult ModuleHeader(const char* a_id, const ModuleHeaderText& a_text, bool* a_enabled, bool a_canReset, bool a_page) noexcept
	{
		ModuleHeaderResult out{};
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const bool zh = ctx.isChinese;
		g_openAbove = 0.0f;
		ImGui::PushID(a_id);
		const float width = ImGui::GetContentRegionAvail().x;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const float size = a_page ? m.FontPage() : m.FontModule();
		const float height = (a_page ? 46.0f : 34.0f) * s;
		const float top = pos.y + (height - size) * 0.5f;
		const float cy = pos.y + height * 0.5f + (a_page ? 3.0f * s : 0.0f);
		auto* dl = ImGui::GetWindowDrawList();

		float right = pos.x + width;
		if (a_enabled) {
			const ImGuiID id = ImGui::GetID("##on");
			const float reach = (a_text.state.empty() ? (std::max)(Measure(ctx.sans, m.FontValue(), Says(true)).x, Measure(ctx.sans, m.FontValue(), Says(false)).x) : Measure(ctx.sans, m.FontValue(), a_text.state).x) + 30.0f * s;
			ImGui::SetCursorScreenPos(ImVec2(right - reach, pos.y));
			if (ImGui::InvisibleButton("##on", ImVec2(reach, height))) {
				*a_enabled = !*a_enabled;
				out.toggled = true;
			}
			const bool over = ImGui::IsItemHovered();
			if (over)
				Hand();
			if (over && !a_text.state.empty())
				ReportHover(a_text.state, a_text.stateTip, a_text.stateKey);
			else if (over)
				ReportHover(a_text.name, a_text.description, *a_enabled ? (zh ? "点击关闭此模块" : "Click to turn this module off") : (zh ? "点击开启此模块" : "Click to turn this module on"));
			const float lampAnim = Animate(id + 1, *a_enabled ? a_text.stateLampLevel : 0.0f, 14.0f);
			const float hoverAnim = Animate(id + 2, over ? 1.0f : 0.0f, 20.0f);
			if (a_text.stateSubdued && !a_text.state.empty()) {
				const float stateWidth = Measure(ctx.sans, m.FontValue(), a_text.state).x;
				const float left = right - stateWidth;
				const ImVec4 ink = LerpColor(LerpColor(Palette::Amber, Palette::TextSecondary, 0.35f), Palette::Bright, hoverAnim);
				Text(dl, ctx.sans, m.FontValue(), ImVec2(left, cy - m.FontValue() * 0.5f), ink, a_text.state);
				const float lampX = left - 16.0f * s;
				Lamp(dl, ImVec2(lampX, cy), lampAnim, hoverAnim);
				right = lampX - 22.0f * s;
			} else {
				right = LampState(dl, right, cy, *a_enabled, lampAnim, hoverAnim, a_text.state) - 14.0f * s;
			}
		}
		if (a_canReset) {
			const char* label = zh ? "恢复默认" : "Reset";
			const char* confirm = zh ? "确认恢复？" : "Reset all?";
			const float room = (std::max)(Measure(ctx.sans, m.FontSmall(), label).x, Measure(ctx.sans, m.FontSmall(), confirm).x) + 4.0f * s;
			ImGui::SetCursorScreenPos(ImVec2(right - room + 4.0f * s, cy - (m.FontSmall() + 11.0f * s) * 0.5f));
			if (ConfirmLink("##reset", label, confirm))
				out.reset = true;
			right -= room + 14.0f * s;
		}

		Text(dl, ctx.serif, size, ImVec2(pos.x, top), Palette::Bright, a_text.name, right - pos.x);
		if (!a_text.caption.empty()) {
			const float caption = m.FontMicro() * (a_page ? 0.96f : 0.92f);
			const float x = pos.x + Measure(ctx.serif, size, a_text.name).x + (a_page ? 16.0f : 11.0f) * s;
			const float tracking = a_page ? 0.26f : 0.12f;
			// On the baseline of the name.
			if (x + TrackedCapitals(nullptr, caption, {}, Palette::TextMuted, a_text.caption, tracking) < right)
				(void)TrackedCapitals(dl, caption, ImVec2(x, top + size * 0.88f - caption * 0.88f), Palette::TextMuted, a_text.caption, tracking);
		}
		ImGui::PopID();
		Advance(pos, width, height + (a_page ? 8.0f * s : 0.0f));
		if (!a_text.description.empty()) {
			const ImVec2 at = ImGui::GetCursorScreenPos();
			Advance(at, width, Paragraph(dl, m.FontSmall(), ImVec2(at.x, at.y + 1.0f * s), ToU32(Palette::TextSecondary), a_text.description, width) + 9.0f * s);
		}
		return out;
	}

	namespace
	{
		// The grip on a scrolled window's track; returns how far it was dragged along it.
		float Grip(const ImVec2& a_at, float a_length, bool a_upright) noexcept
		{
			const float s = GetFrameContext().metrics.scale;
			const float reach = 5.0f * s;
			ImGui::SetCursorScreenPos(a_upright ? ImVec2(a_at.x - reach, a_at.y) : ImVec2(a_at.x, a_at.y - reach));
			ImGui::InvisibleButton("##scroll", a_upright ? ImVec2(reach * 2.0f, a_length) : ImVec2(a_length, reach * 2.0f));
			const bool active = ImGui::IsItemActive();
			const ImGuiID id = ImGui::GetItemID();
			const float hover = Animate(id + 1, active || ImGui::IsItemHovered() ? 1.0f : 0.0f, 18.0f);
			// Hardly there until the pointer is on the page.
			const float awake = Animate(id + 2, active || ImGui::IsWindowHovered() ? 1.0f : 0.0f, 10.0f);
			const float thick = (1.0f + hover) * s;
			Fill(ImGui::GetWindowDrawList(), a_at.x, a_at.y, a_at.x + (a_upright ? thick : a_length), a_at.y + (a_upright ? a_length : thick), ToU32(Palette::TextBody, 0.07f + 0.15f * awake + 0.50f * hover));
			return !active ? 0.0f : a_upright ? ImGui::GetIO().MouseDelta.y :
			                                    ImGui::GetIO().MouseDelta.x;
		}
	}

	void ScrollHandle() noexcept
	{
		ImGuiWindow* window = ImGui::GetCurrentWindow();
		if (!window)
			return;
		// Compute real scroll range from actual laid-out content (CursorMaxPos) before drawing the grip, and
		// immediately clamp stale ScrollY whenever content shrinks (e.g. toggling RayTracing OFF while scrolled down).
		const float realContentH = window->ContentSizeExplicit.y > 0.0f ? window->ContentSizeExplicit.y : (std::max)(0.0f, window->DC.CursorMaxPos.y - window->DC.CursorStartPos.y);
		const float viewH = (std::max)(0.0f, window->InnerRect.GetHeight());
		const float realMaxY = (std::max)(0.0f, realContentH + window->WindowPadding.y * 2.0f - viewH);
		if (ImGui::GetScrollY() > realMaxY)
			ImGui::SetScrollY(realMaxY);
		const float most = (std::min)(ImGui::GetScrollMaxY(), realMaxY);
		if (most <= 0.0f)
			return;
		const float s = GetFrameContext().metrics.scale;
		// What runs on past an edge fades there. The vertices carry the fade, so what lies behind stays as it is.
		{
			const float length = 34.0f * s;
			const float above = std::clamp(ImGui::GetScrollY() / length, 0.0f, 1.0f);
			const float below = std::clamp((most - ImGui::GetScrollY()) / length, 0.0f, 1.0f);
			const float top = ImGui::GetWindowPos().y;
			const float bottom = top + ImGui::GetWindowSize().y;
			for (auto& vertex : ImGui::GetWindowDrawList()->VtxBuffer) {
				const float keep = (std::min)(1.0f - above * std::clamp(1.0f - (vertex.pos.y - top) / length, 0.0f, 1.0f),
					1.0f - below * std::clamp(1.0f - (bottom - vertex.pos.y) / length, 0.0f, 1.0f));
				if (keep < 1.0f) {
					const auto alpha = static_cast<ImU32>(static_cast<float>(vertex.col >> IM_COL32_A_SHIFT) * keep);
					vertex.col = (vertex.col & ~IM_COL32_A_MASK) | (alpha << IM_COL32_A_SHIFT);
				}
			}
		}
		const ImVec2 at = ImGui::GetCursorPos();
		const ImVec2 savedMax = window->DC.CursorMaxPos;
		const ImVec2 savedIdeal = window->DC.IdealMaxPos;
		const ImVec2 lo = ImGui::GetWindowPos();
		const ImVec2 size = ImGui::GetWindowSize();
		const float length = (std::max)(size.y * size.y / (size.y + most), 36.0f * s);
		const float travel = size.y - length;
		if (const float moved = Grip(ImVec2(lo.x + size.x - 5.0f * s, lo.y + travel * std::clamp(ImGui::GetScrollY() / most, 0.0f, 1.0f)), length, true); moved != 0.0f && travel > 0.0f)
			ImGui::SetScrollY(std::clamp(ImGui::GetScrollY() + moved * most / travel, 0.0f, most));
		// Restore CursorMaxPos/IdealMaxPos so the scrollbar grip itself never self-inflates ContentSize/ScrollMaxY.
		ImGui::SetCursorPos(at);
		window->DC.CursorMaxPos = savedMax;
		window->DC.IdealMaxPos = savedIdeal;
	}

	void ScrollHandleAcross(float a_margin) noexcept
	{
		ImGuiWindow* window = ImGui::GetCurrentWindow();
		if (!window)
			return;
		const float realContentW = window->ContentSizeExplicit.x > 0.0f ? window->ContentSizeExplicit.x : (std::max)(0.0f, window->DC.CursorMaxPos.x - window->DC.CursorStartPos.x);
		const float viewW = (std::max)(0.0f, window->InnerRect.GetWidth());
		const float realMaxX = (std::max)(0.0f, realContentW + window->WindowPadding.x * 2.0f - viewW);
		if (ImGui::GetScrollX() > realMaxX)
			ImGui::SetScrollX(realMaxX);
		const float most = (std::min)(ImGui::GetScrollMaxX(), realMaxX);
		if (most <= 0.0f)
			return;
		const float s = GetFrameContext().metrics.scale;
		const ImVec2 at = ImGui::GetCursorPos();
		const ImVec2 savedMax = window->DC.CursorMaxPos;
		const ImVec2 savedIdeal = window->DC.IdealMaxPos;
		const ImVec2 lo = ImGui::GetWindowPos();
		const ImVec2 size = ImGui::GetWindowSize();
		const float track = size.x - a_margin * 2.0f;
		const float length = (std::max)(track * size.x / (size.x + most), 48.0f * s);
		const float travel = track - length;
		if (const float moved = Grip(ImVec2(lo.x + a_margin + travel * std::clamp(ImGui::GetScrollX() / most, 0.0f, 1.0f), lo.y + size.y - 6.0f * s), length, false); moved != 0.0f && travel > 0.0f)
			ImGui::SetScrollX(std::clamp(ImGui::GetScrollX() + moved * most / travel, 0.0f, most));
		ImGui::SetCursorPos(at);
		window->DC.CursorMaxPos = savedMax;
		window->DC.IdealMaxPos = savedIdeal;
	}

	// ---- setting rows ----

	RowOutcome ToggleRow(const RowText& a_text, bool& a_value) noexcept
	{
		RowOutcome out{};
		Row row{};
		const float width = ImGui::GetContentRegionAvail().x;
		if (!BeginRow(a_text, width - 74.0f * GetFrameContext().metrics.scale, row, out))
			return out;
		if (ImGui::InvisibleButton(a_text.id, ImVec2(row.width, row.p1.y - row.p0.y)) && !out.reset) {
			a_value = !a_value;
			out.changed = out.completed = true;
		}
		if (ImGui::IsItemHovered())
			Hand();
		const theme::AlphaScope dim(theme::g_alpha * row.dim);
		(void)LampState(row.dl, row.p1.x, row.cy, a_value, Animate(row.id + 3, a_value ? 1.0f : 0.0f, 14.0f), row.hover);
		EndRow(row);
		return out;
	}

	RowOutcome SliderRow(const RowText& a_text, float& a_value, const SliderSpec& a_spec) noexcept
	{
		RowOutcome out{};
		const theme::AlphaScope lone(RowAlpha(a_text.id));
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const auto& io = ImGui::GetIO();

		char shown[64]{};
		if (a_spec.display)
			std::snprintf(shown, sizeof(shown), "%s", a_spec.display);
		else if (a_spec.integer)
			std::snprintf(shown, sizeof(shown), a_spec.format, static_cast<int>(std::lround(a_value)));
		else
			std::snprintf(shown, sizeof(shown), a_spec.format, static_cast<double>(a_value));

		Row row{};
		if (!BeginRow(a_text, LabelColumnFor(a_text.label), row, out))
			return out;
		const float height = row.p1.y - row.p0.y;
		const Reading reading = Read(shown);
		const float valueWidth = (std::max)(m.ValueColumn(), reading.width + 8.0f * s);
		const float x0 = row.control + 1.0f * s;
		const float x1 = row.p1.x - valueWidth - 4.0f * s;
		const float w = (std::max)(x1 - x0, 1.0f);

		ImGui::SetCursorScreenPos(ImVec2(x0 - 7.0f * s, row.p0.y));
		ImGui::InvisibleButton(a_text.id, ImVec2(w + 14.0f * s, height));
		const ImGuiID id = ImGui::GetItemID();
		const bool over = ImGui::IsItemHovered();
		const bool active = ImGui::IsItemActive();
		if (over || active)
			Hand();

		if (ImGui::IsItemActivated()) {
			const float handle = x0 + w * ToNorm(a_value, a_spec);
			g_drag = {};
			g_drag.id = id;
			g_drag.startMouse = io.MousePos.x;
			g_drag.grab = std::fabs(io.MousePos.x - handle) <= 7.0f * s ? handle - io.MousePos.x : 0.0f;
			g_drag.keepPanel = a_spec.keepPanel;
		}
		if (active && g_drag.id == id && !out.reset) {
			const float mouse = io.MousePos.x;
			g_drag.frame = ImGui::GetFrameCount();
			g_drag.moved |= std::fabs(mouse - g_drag.startMouse) > 3.0f * s;
			if (io.KeyShift != g_drag.fine) {
				g_drag.fine = io.KeyShift;
				g_drag.anchorMouse = mouse;
				g_drag.anchorNorm = ToNorm(a_value, a_spec);
				g_drag.grab = x0 + w * g_drag.anchorNorm - mouse;
			}
			const float norm = g_drag.fine ? g_drag.anchorNorm + (mouse - g_drag.anchorMouse) / w * 0.1f : (mouse + g_drag.grab - x0) / w;
			float next = FromNorm(norm, a_spec);
			// The default pulls the handle in, so it can be found again without reading numbers.
			if (!g_drag.fine && std::isfinite(a_spec.defaultValue) && std::fabs(norm - ToNorm(a_spec.defaultValue, a_spec)) * w < 4.0f * s)
				next = a_spec.defaultValue;
			if (next != a_value && (g_drag.moved || g_drag.grab == 0.0f)) {
				a_value = next;
				out.changed = true;
				g_dirty.insert(id);
			}
		}
		if (ImGui::IsItemDeactivated() && g_dirty.erase(id) > 0)
			out.completed = true;
		if (over && a_text.resettable && a_text.modified && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
			out.reset = true;
			g_dirty.erase(id);
		}

		if (row.hovered && !active && !io.WantTextInput && !IsDisabled()) {
			const int direction = (ImGui::IsKeyPressed(ImGuiKey_RightArrow, true) ? 1 : 0) - (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true) ? 1 : 0);
			if (direction != 0) {
				const float step = NudgeStep(a_spec, io.KeyShift);
				const float next = a_spec.logarithmic ? FromNorm(ToNorm(a_value, a_spec) + 0.01f * static_cast<float>(direction), a_spec) :
				                                        std::clamp(RoundTo(a_value + step * static_cast<float>(direction), a_spec.integer ? 0 : Precision(a_spec.format)), a_spec.min, a_spec.max);
				if (next != a_value) {
					a_value = next;
					out.changed = true;
					g_dirty.insert(id);
				}
			}
			if (ImGui::IsKeyReleased(ImGuiKey_RightArrow) || ImGui::IsKeyReleased(ImGuiKey_LeftArrow))
				out.completed |= g_dirty.erase(id) > 0;
		}

		const float origin = a_spec.min < 0.0f && a_spec.max > 0.0f && !a_spec.logarithmic ? ToNorm(0.0f, a_spec) : 0.0f;
		const float notch = std::isfinite(a_spec.defaultValue) ? ToNorm(a_spec.defaultValue, a_spec) : a_spec.defaultValue;
		const float held = Animate(row.id + 3, active ? 1.0f : 0.0f, 20.0f);
		DrawTrack(row.dl, x0, x1, row.cy, origin, ToNorm(a_value, a_spec), notch, (std::max)(held, row.hover * (over ? 1.0f : 0.5f)), held, row.dim);

		// The value: click it to type.
		ImGui::PushID(a_text.id);
		const ImVec2 v0(row.p1.x - valueWidth + 4.0f * s, row.cy - m.ControlHeight() * 0.5f);
		const ImVec2 v1(row.p1.x, row.cy + m.ControlHeight() * 0.5f);
		if (g_typing.id == id) {
			float typed = a_value;
			if (TypeNumber(v0, v1, typed)) {
				typed = std::clamp(a_spec.integer ? std::round(typed) : typed, a_spec.min, a_spec.max);
				if (typed != a_value) {
					a_value = typed;
					out.changed = true;
				}
				out.completed = true;
			}
		} else {
			const bool typeable = !a_spec.display && !IsDisabled();
			ImGui::SetCursorScreenPos(v0);
			const bool clicked = ImGui::InvisibleButton("##value", ImVec2(v1.x - v0.x, v1.y - v0.y));
			const bool overValue = typeable && ImGui::IsItemHovered();
			if (overValue) {
				ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
				Fill(row.dl, v1.x - reading.width, v1.y - 1.0f * s - Hair(), v1.x, v1.y - 1.0f * s, ToU32(Palette::TextSecondary));
			}
			if (clicked && typeable)
				BeginTyping(id, a_value, a_spec.integer ? 0 : Precision(a_spec.format));
			DrawReading(row.dl, v1.x, row.cy, reading, ValueInk(a_text.modified, row.hover, row.dim));
		}
		ImGui::PopID();
		EndRow(row);
		return out;
	}

	RowOutcome ChoiceRow(const RowText& a_text, std::span<const char* const> a_options, int& a_selected) noexcept
	{
		RowOutcome out{};
		if (a_options.empty())
			return out;
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const int count = static_cast<int>(a_options.size());

		// A few short options stand side by side at the right edge, each as wide as its words; others drop down.
		std::array<float, 5> widths{};
		const bool few = count > 1 && count <= static_cast<int>(widths.size());
		float words = 0.0f;
		for (int i = 0; few && i < count; ++i)
			words += widths[static_cast<std::size_t>(i)] = Measure(ctx.sans, m.FontValue(), a_options[static_cast<std::size_t>(i)]).x;
		const float room = (std::min)(ImGui::GetContentRegionAvail().x - Measure(ctx.sans, m.FontBody(), a_text.label).x - 28.0f * s, 300.0f * s);
		const float between = few ? Snap((std::min)((room - words) / static_cast<float>(count - 1), 24.0f * s)) : 0.0f;
		const bool abreast = few && between >= 14.0f * s;
		const float taken = words + between * static_cast<float>(count - 1);

		Row row{};
		if (!BeginRow(a_text, abreast ? ImGui::GetContentRegionAvail().x - taken : LabelColumnFor(a_text.label), row, out))
			return out;
		const int current = std::clamp(a_selected, 0, count - 1);
		const float width = row.p1.x - row.control;
		const theme::AlphaScope dim(theme::g_alpha * row.dim);
		ImGui::PushID(a_text.id);
		if (abreast) {
			float at = 0.0f;
			for (int i = 0; i < current; ++i)
				at += widths[static_cast<std::size_t>(i)] + between;
			DrawChosen(row.dl, ImGui::GetID("##chosen"), row.control, at, at + widths[static_cast<std::size_t>(current)], row.p0.y, row.p1.y, 0.0f, true);
			float x = row.control;
			for (int i = 0; i < count; ++i) {
				// The pointer finds an option from halfway to its neighbours.
				const float w = widths[static_cast<std::size_t>(i)];
				const ImVec2 lo(x - between * 0.5f, row.p0.y);
				const ImVec2 hi(x + w + (i + 1 == count ? 0.0f : between * 0.5f), row.p1.y);
				ImGui::SetCursorScreenPos(lo);
				ImGui::PushID(i);
				if (ImGui::InvisibleButton("##segment", ImVec2(hi.x - lo.x, hi.y - lo.y)) && i != current && !out.reset) {
					a_selected = i;
					out.changed = out.completed = true;
				}
				const ImGuiID id = ImGui::GetItemID();
				const bool over = ImGui::IsItemHovered();
				ImGui::PopID();
				if (over)
					Hand();
				DrawOption(row.dl, ImVec2(x, row.p0.y), ImVec2(x + w, row.p1.y), m.FontValue(), a_options[static_cast<std::size_t>(i)], i == current, over, id);
				x += w + between;
			}
		} else {
			ImGui::SetCursorScreenPos(ImVec2(row.control, row.p0.y));
			const bool pressed = ImGui::InvisibleButton("##box", ImVec2(width, row.p1.y - row.p0.y));
			const bool over = ImGui::IsItemHovered();
			if (over)
				Hand();
			const bool open = ImGui::IsPopupOpen("##list");
			const float lit = Animate(row.id + 3, over || open ? 1.0f : 0.0f, 18.0f);
			const float turn = Animate(row.id + 4, open ? 0.75f : 0.25f, 18.0f);
			const char* chosen = a_options[static_cast<std::size_t>(current)];
			const float most = width - 20.0f * s;
			const float shown = (std::min)(Measure(ctx.sans, m.FontValue(), chosen).x, most);
			Text(row.dl, ctx.sans, m.FontValue(), ImVec2(row.p1.x - 20.0f * s - shown, row.cy - m.FontValue() * 0.5f), ValueInk(a_text.modified, (std::max)(row.hover, lit), 1.0f), chosen, most);
			Chevron(row.dl, ImVec2(row.p1.x - 5.0f * s, row.cy), 3.8f * s, turn, ToU32(LerpColor(Palette::TextMuted, Palette::Bright, lit)));
			if (pressed && !out.reset)
				ImGui::OpenPopup("##list");

			const float item = 32.0f * s;
			const float pad = 6.0f * s;
			float listWidth = width;
			for (const char* option : a_options)
				listWidth = (std::max)(listWidth, Measure(ctx.sans, m.FontValue(), option).x + 40.0f * s);
			listWidth = (std::min)(listWidth, row.width);
			const float listHeight = (std::min)(item * static_cast<float>(count) + pad * 2.0f, 332.0f * s);
			const bool above = row.p1.y + listHeight > ctx.displaySize.y - 12.0f * s;
			ImGui::SetNextWindowPos(ImVec2(row.p1.x - listWidth, above ? row.p0.y - listHeight : row.p1.y));
			ImGui::SetNextWindowSize(ImVec2(listWidth, listHeight));
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, pad));
			if (ImGui::BeginPopup("##list", ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
				if (ImGui::IsWindowAppearing())
					g_anim[row.id + 5] = 0.0f;
				const theme::AlphaScope arriving(theme::g_alpha * Smooth(Animate(row.id + 5, 1.0f, 26.0f)));
				auto* dl = ImGui::GetWindowDrawList();
				const ImVec2 lo = ImGui::GetWindowPos();
				const ImVec2 hi(lo.x + listWidth, lo.y + listHeight);
				dl->PushClipRectFullScreen();
				Halo(dl, lo, hi, 22.0f * s, ImVec4(0.0f, 0.0f, 0.0f, 1.0f), 0.45f);
				dl->PopClipRect();
				Plate(dl, lo, hi, 0.93f);
				for (int i = 0; i < count; ++i) {
					const ImVec2 p = ImGui::GetCursorScreenPos();
					ImGui::PushID(i);
					if (ImGui::InvisibleButton("##item", ImVec2(listWidth, item))) {
						if (i != current) {
							a_selected = i;
							out.changed = out.completed = true;
						}
						ImGui::CloseCurrentPopup();
					}
					const ImGuiID id = ImGui::GetItemID();
					const bool overItem = ImGui::IsItemHovered();
					ImGui::PopID();
					if (overItem)
						Hand();
					const float hover = Animate(id + 1, overItem ? 1.0f : 0.0f, 22.0f);
					RowLight(dl, p, ImVec2(p.x + listWidth, p.y + item), hover, i == current ? 1.0f : 0.0f);
					Text(dl, ctx.sans, m.FontValue(), ImVec2(p.x + 16.0f * s, p.y + (item - m.FontValue()) * 0.5f),
						i == current ? Palette::Bright : LerpColor(Palette::TextBody, Palette::Bright, hover), a_options[static_cast<std::size_t>(i)], listWidth - 26.0f * s);
					if (i == current && ImGui::IsWindowAppearing())
						ImGui::SetScrollHereY(0.5f);
				}
				ImGui::EndPopup();
			}
			ImGui::PopStyleVar();
		}
		ImGui::PopID();
		EndRow(row);
		return out;
	}

	RowOutcome ChannelRow(const RowText& a_text, std::span<float> a_values, std::span<const ChannelSpec> a_channels, const char* a_format, bool a_swatch) noexcept
	{
		RowOutcome out{};
		const std::size_t count = (std::min)(a_values.size(), a_channels.size());
		if (count == 0)
			return out;
		const theme::AlphaScope lone(RowAlpha(a_text.id));
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const auto& io = ImGui::GetIO();
		Row row{};
		if (!BeginRow(a_text, LabelColumn(), row, out, false))
			return out;
		const float gap = 14.0f * s;
		float x = row.control;
		if (a_swatch) {
			float peak = 1.0f;
			for (std::size_t i = 0; i < (std::min)(count, std::size_t{ 3 }); ++i)
				peak = (std::max)(peak, a_values[i]);
			// An offset either way of nothing shows around grey.
			const auto part = [&](std::size_t a_index) {
				if (a_index >= count)
					return 0.0f;
				const auto& channel = a_channels[a_index];
				return channel.min < 0.0f && channel.max > 0.0f ? std::clamp(0.5f + 0.5f * a_values[a_index] / channel.max, 0.0f, 1.0f) : std::clamp(a_values[a_index] / peak, 0.0f, 1.0f);
			};
			const float size = Snap(12.0f * s);
			const ImVec2 lo(Snap(x - size - 12.0f * s), Snap(row.cy - size * 0.5f));
			const ImVec4 colour(part(0), part(1), part(2), 1.0f);
			Halo(row.dl, lo, ImVec2(lo.x + size, lo.y + size), 7.0f * s, colour, 0.22f * row.dim);
			row.dl->AddRectFilled(lo, ImVec2(lo.x + size, lo.y + size), ToU32(colour, row.dim));
			Frame(row.dl, lo, ImVec2(lo.x + size, lo.y + size), ToU32(Palette::LineStrong));
		}
		const float cell = (row.p1.x - x - gap * static_cast<float>(count - 1)) / static_cast<float>(count);
		ImGui::PushID(a_text.id);
		for (std::size_t i = 0; i < count; ++i) {
			const auto& channel = a_channels[i];
			const SliderSpec spec{ .min = channel.min, .max = channel.max, .format = a_format, .defaultValue = channel.defaultValue };
			const ImVec2 c0(Snap(x), Snap(row.cy - m.ControlHeight() * 0.5f));
			const ImVec2 c1(Snap(x + cell), Snap(row.cy + m.ControlHeight() * 0.5f));
			ImGui::PushID(static_cast<int>(i));
			const ImGuiID id = ImGui::GetID("##cell");
			if (g_typing.id == id) {
				float typed = a_values[i];
				if (TypeNumber(c0, c1, typed)) {
					typed = std::clamp(typed, spec.min, spec.max);
					out.changed |= typed != a_values[i];
					a_values[i] = typed;
					out.completed = true;
				}
			} else {
				ImGui::SetCursorScreenPos(c0);
				const bool released = ImGui::InvisibleButton("##cell", ImVec2(c1.x - c0.x, c1.y - c0.y));
				const bool over = ImGui::IsItemHovered();
				const bool active = ImGui::IsItemActive();
				if (over || active)
					ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
				if (ImGui::IsItemActivated()) {
					g_drag = {};
					// The row's id, so the whole row stays while the panel fades.
					g_drag.id = row.id;
					g_drag.startMouse = g_drag.anchorMouse = io.MousePos.x;
					g_drag.anchorNorm = ToNorm(a_values[i], spec);
					g_drag.fine = io.KeyShift;
				}
				if (active && g_drag.id == row.id) {
					g_drag.frame = ImGui::GetFrameCount();
					g_drag.moved |= std::fabs(io.MousePos.x - g_drag.startMouse) > 3.0f * s;
					if (io.KeyShift != g_drag.fine) {
						g_drag.fine = io.KeyShift;
						g_drag.anchorMouse = io.MousePos.x;
						g_drag.anchorNorm = ToNorm(a_values[i], spec);
					}
					if (g_drag.moved) {
						const float next = FromNorm(g_drag.anchorNorm + (io.MousePos.x - g_drag.anchorMouse) / (220.0f * s) * (g_drag.fine ? 0.1f : 1.0f), spec);
						if (next != a_values[i]) {
							a_values[i] = next;
							out.changed = true;
							g_dirty.insert(id);
						}
					}
				}
				if (ImGui::IsItemDeactivated() && g_dirty.erase(id) > 0)
					out.completed = true;
				if (released && !g_drag.moved && !IsDisabled())
					BeginTyping(id, a_values[i], Precision(a_format));
				if (over && a_values[i] != channel.defaultValue && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
					a_values[i] = channel.defaultValue;
					out.changed = out.completed = true;
				}
				const theme::AlphaScope dim(theme::g_alpha * row.dim);
				const float hover = Animate(id + 1, over || active ? 1.0f : 0.0f, 20.0f);
				const float held = Animate(id + 2, active ? 1.0f : 0.0f, 20.0f);
				// The number stands on its own little track.
				const float origin = spec.min < 0.0f && spec.max > 0.0f ? ToNorm(0.0f, spec) : 0.0f;
				const float at = ToNorm(a_values[i], spec);
				const float hair = Hair();
				const float base = c1.y - hair;
				const ImVec4 ink = LerpColor(Palette::Bright, Palette::Amber, held);
				row.dl->AddRectFilled(ImVec2(c0.x, base), c1, ToU32(Palette::Track));
				row.dl->AddRectFilled(ImVec2(Snap(c0.x + (c1.x - c0.x) * (std::min)(origin, at)), base - hair), ImVec2(Snap(c0.x + (c1.x - c0.x) * (std::max)(origin, at)), c1.y), ToU32(ink, 0.62f + 0.38f * hover));
				char number[32]{};
				std::snprintf(number, sizeof(number), a_format, static_cast<double>(a_values[i]));
				const float size = m.FontSmall();
				const float nw = Measure(ctx.digits, size, number).x;
				const float ty = row.cy - size * 0.5f - 1.0f * s;
				if (Measure(ctx.sans, m.FontMicro(), channel.name).x + nw + 8.0f * s < c1.x - c0.x)
					Text(row.dl, ctx.sans, m.FontMicro(), ImVec2(c0.x, row.cy - m.FontMicro() * 0.5f - 1.0f * s), Palette::TextMuted, channel.name);
				Text(row.dl, ctx.digits, size, ImVec2(c1.x - nw, ty), ValueInk(a_values[i] != channel.defaultValue, hover, 1.0f), number);
			}
			ImGui::PopID();
			x += cell + gap;
		}
		ImGui::PopID();
		EndRow(row);
		return out;
	}

	RowOutcome TextRow(const RowText& a_text, std::string& a_value) noexcept
	{
		RowOutcome out{};
		const auto& m = GetFrameContext().metrics;
		Row row{};
		if (!BeginRow(a_text, LabelColumnFor(a_text.label), row, out))
			return out;
		char buffer[512]{};
		std::snprintf(buffer, sizeof(buffer), "%s", a_value.c_str());
		const auto field = TextField(ImVec2(row.control, row.p0.y), row.p1, m.FontValue(), 2.0f * m.scale, false, [&] {
			if (ImGui::InputText(a_text.id, buffer, sizeof(buffer))) {
				a_value = buffer;
				out.changed = true;
			}
			out.completed = ImGui::IsItemDeactivatedAfterEdit();
		});
		Underline(row.dl, row.id + 3, row.control, row.p1.x, row.p1.y, field);
		EndRow(row);
		return out;
	}

	// ---- controls ----

	bool SegmentedBar(const char* a_id, std::span<const char* const> a_labels, int& a_selected, float a_height, bool a_allowReselect) noexcept
	{
		if (a_labels.empty())
			return false;
		const auto& m = GetFrameContext().metrics;
		const float s = m.scale;
		const float width = ImGui::GetContentRegionAvail().x;
		const float height = a_height > 0.0f ? a_height : 36.0f * s;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		auto* dl = ImGui::GetWindowDrawList();
		const float dim = IsDisabled() ? kDisabled : 1.0f;
		const theme::AlphaScope dimmed(theme::g_alpha * dim);
		bool changed = false;
		const int count = static_cast<int>(a_labels.size());
		const auto edge = [&](int a_index) { return Snap(width * static_cast<float>(a_index) / static_cast<float>(count)); };
		ImGui::PushID(a_id);
		Fill(dl, pos.x, pos.y + height - Hair(), pos.x + width, pos.y + height, ToU32(Palette::LineStrong, 0.85f));
		const bool any = a_selected >= 0 && a_selected < count;
		const bool tall = height > 40.0f * s;
		DrawChosen(dl, ImGui::GetID("##chosen"), pos.x, any ? edge(a_selected) : 0.0f, any ? edge(a_selected + 1) : 0.0f, pos.y + height * 0.15f, pos.y + height, tall ? 0.20f : 0.12f, any);
		for (int i = 0; i < count; ++i) {
			const ImVec2 lo(pos.x + edge(i), pos.y);
			const ImVec2 hi(pos.x + edge(i + 1), pos.y + height);
			ImGui::SetCursorScreenPos(lo);
			ImGui::PushID(i);
			if (ImGui::InvisibleButton("##segment", ImVec2(hi.x - lo.x, height)) && (a_selected != i || a_allowReselect)) {
				a_selected = i;
				changed = true;
			}
			const ImGuiID id = ImGui::GetItemID();
			const bool over = ImGui::IsItemHovered();
			ImGui::PopID();
			if (over)
				Hand();
			DrawOption(dl, lo, hi, tall ? m.FontBody() : m.FontValue(), a_labels[static_cast<std::size_t>(i)], i == a_selected, over, id);
		}
		ImGui::PopID();
		Advance(pos, width, height);
		return changed;
	}

	bool Button(const char* a_id, std::string_view a_label, bool a_primary, const ImVec2& a_size) noexcept
	{
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const float tw = Measure(ctx.sans, m.FontValue(), a_label).x;
		const ImVec2 size(a_size.x > 0.0f ? a_size.x : tw + 32.0f * s, a_size.y > 0.0f ? a_size.y : 32.0f * s);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton(a_id, size);
		const bool over = ImGui::IsItemHovered();
		const bool held = ImGui::IsItemActive();
		if (over)
			Hand();
		const float hover = Animate(ImGui::GetItemID() + 1, over ? 1.0f : 0.0f, 18.0f);
		const theme::AlphaScope dim(theme::g_alpha * (IsDisabled() ? kDisabled : 1.0f));
		auto* dl = ImGui::GetWindowDrawList();
		const ImVec2 lo(Snap(pos.x), Snap(pos.y));
		const ImVec2 hi(Snap(pos.x + size.x), Snap(pos.y + size.y));
		const ImVec4 accent = a_primary ? Palette::Amber : Palette::TextBody;
		dl->AddRectFilled(lo, hi, ToU32(accent, (a_primary ? 0.08f : 0.025f) + (held ? 0.10f : 0.0f)));
		if (hover > 0.01f || a_primary)
			Rise(dl, lo, hi, accent, (a_primary ? 0.16f : 0.0f) + 0.15f * hover);
		Frame(dl, lo, hi, ToU32(accent, (a_primary ? 0.62f : 0.26f) + 0.34f * hover));
		Text(dl, ctx.sans, m.FontValue(), ImVec2(lo.x + (size.x - (std::min)(tw, size.x - 10.0f * s)) * 0.5f, lo.y + (size.y - m.FontValue()) * 0.5f), LerpColor(a_primary ? LerpColor(Palette::Amber, Palette::Bright, 0.55f) : Palette::TextBody, Palette::Bright, hover), a_label, size.x - 10.0f * s);
		return clicked;
	}

	bool Link(const char* a_id, std::string_view a_label, bool a_active, float a_fontSize) noexcept
	{
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const float size = a_fontSize > 0.0f ? a_fontSize : m.FontSmall();
		const float tw = Measure(ctx.sans, size, a_label).x;
		const float height = size + 11.0f * s;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton(a_id, ImVec2(tw + 4.0f * s, height));
		const bool over = ImGui::IsItemHovered();
		if (over)
			Hand();
		const ImGuiID id = ImGui::GetItemID();
		const float hover = Animate(id + 1, over ? 1.0f : 0.0f, 18.0f);
		const float active = Animate(id + 2, a_active ? 1.0f : 0.0f, 16.0f);
		auto* dl = ImGui::GetWindowDrawList();
		Text(dl, ctx.sans, size, ImVec2(pos.x, pos.y + (height - size) * 0.5f), LerpColor(Palette::TextSecondary, Palette::Bright, (std::max)(hover, active)), a_label);
		// A line runs along under the pointer.
		if (hover > 0.01f && active < 0.99f)
			Fill(dl, pos.x, pos.y + height - 1.0f * s - Hair(), pos.x + tw * Smooth(hover), pos.y + height - 1.0f * s, ToU32(Palette::TextBody, 0.55f * (1.0f - active)));
		if (active > 0.01f)
			Stroke(dl, ImVec2(pos.x, pos.y + height), ImVec2(pos.x + tw, pos.y + height + Snap(2.0f * s)), Palette::Amber, active);
		return clicked;
	}

	bool ConfirmLink(const char* a_id, std::string_view a_label, std::string_view a_confirm, float a_fontSize) noexcept
	{
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const float size = a_fontSize > 0.0f ? a_fontSize : m.FontSmall();
		const ImGuiID id = ImGui::GetID(a_id);
		const bool armed = g_armed.id == id;
		const float width = (std::max)(Measure(ctx.sans, size, a_label).x, Measure(ctx.sans, size, a_confirm).x);
		const float height = size + 11.0f * s;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton(a_id, ImVec2(width + 4.0f * s, height));
		const bool over = ImGui::IsItemHovered();
		if (over)
			Hand();
		const float hover = Animate(id + 1, over ? 1.0f : 0.0f, 18.0f);
		const std::string_view text = armed ? a_confirm : a_label;
		const float tw = Measure(ctx.sans, size, text).x;
		const float left = pos.x + width - tw;
		auto* dl = ImGui::GetWindowDrawList();
		Text(dl, ctx.sans, size, ImVec2(left, pos.y + (height - size) * 0.5f), armed ? Palette::Amber : LerpColor(Palette::TextMuted, Palette::Bright, hover), text);
		if (hover > 0.01f || armed)
			Fill(dl, left, pos.y + height - 1.0f * s - Hair(), left + tw * (armed ? 1.0f : Smooth(hover)), pos.y + height - 1.0f * s, ToU32(armed ? Palette::Amber : Palette::TextBody, 0.55f));
		if (!clicked)
			return false;
		if (armed) {
			g_armed = {};
			return true;
		}
		g_armed = { id, ImGui::GetTime() + 3.0 };
		return false;
	}

	bool SearchInput(const char* a_id, const char* a_placeholder, char* a_buf, std::size_t a_bufSize, float a_width, bool a_focus, std::string_view a_keys) noexcept
	{
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const float width = a_width > 0.0f ? a_width : ImGui::GetContentRegionAvail().x;
		const float height = 36.0f * s;
		const ImVec2 lo = ImGui::GetCursorScreenPos();
		const ImVec2 hi(lo.x + width, lo.y + height);
		auto* dl = ImGui::GetWindowDrawList();
		const bool filled = a_buf[0] != '\0';
		const float indent = 27.0f * s;
		const float tail = filled ? 24.0f * s : 0.0f;
		bool changed = false;
		ImGui::PushID(a_id);
		const auto field = TextField(ImVec2(lo.x + indent, lo.y), ImVec2(hi.x - tail, hi.y), m.FontValue(), 0.0f, a_focus, [&] {
			changed = ImGui::InputTextWithHint("##text", a_placeholder, a_buf, a_bufSize);
		});
		const ImGuiID id = ImGui::GetID("##line");
		const float cy = lo.y + height * 0.5f;
		if (filled) {
			ImGui::SetCursorScreenPos(ImVec2(hi.x - tail, lo.y));
			if (ImGui::InvisibleButton("##clear", ImVec2(tail, height))) {
				a_buf[0] = '\0';
				changed = true;
			}
			const bool over = ImGui::IsItemHovered();
			if (over)
				Hand();
			const ImVec2 c(hi.x - 6.0f * s, cy);
			const float r = 4.0f * s;
			const ImU32 col = ToU32(over ? Palette::Bright : Palette::TextSecondary);
			dl->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), col, 1.25f * s);
			dl->AddLine(ImVec2(c.x - r, c.y + r), ImVec2(c.x + r, c.y - r), col, 1.25f * s);
		} else if (!a_keys.empty() && !field.active) {
			const float size = m.FontMicro();
			const float w = Tracked(nullptr, ctx.digits, size, {}, Palette::TextMuted, a_keys, 0.08f);
			(void)Tracked(dl, ctx.digits, size, ImVec2(hi.x - w, cy - size * 0.5f), Palette::TextMuted, a_keys, 0.08f);
		}
		const float lit = Animate(id + 3, field.active || filled ? 1.0f : 0.0f, 18.0f);
		const ImU32 ink = ToU32(LerpColor(Palette::TextSecondary, Palette::Bright, lit));
		const ImVec2 lens(lo.x + 6.5f * s, cy - 1.5f * s);
		dl->AddCircle(lens, 5.0f * s, ink, 32, 1.25f * s);
		dl->AddLine(ImVec2(lens.x + 3.7f * s, lens.y + 3.7f * s), ImVec2(lens.x + 8.0f * s, lens.y + 8.0f * s), ink, 1.35f * s);
		Underline(dl, id, lo.x, hi.x, hi.y, field);
		ImGui::PopID();
		Advance(lo, width, height);
		return changed;
	}

	bool NameInput(const char* a_id, const char* a_placeholder, char* a_buf, std::size_t a_bufSize, float a_width, bool a_focus, bool* a_deactivatedAfterEdit) noexcept
	{
		const auto& m = GetFrameContext().metrics;
		const float s = m.scale;
		const float width = a_width > 0.0f ? a_width : ImGui::GetContentRegionAvail().x;
		const float height = 32.0f * s;
		const ImVec2 lo = ImGui::GetCursorScreenPos();
		const ImVec2 hi(lo.x + width, lo.y + height);
		bool entered = false;
		bool deactivatedAfterEdit = false;
		const auto field = TextField(lo, hi, m.FontValue(), 2.0f * s, a_focus, [&] {
			entered = ImGui::InputTextWithHint(a_id, a_placeholder, a_buf, a_bufSize, ImGuiInputTextFlags_EnterReturnsTrue);
			deactivatedAfterEdit = ImGui::IsItemDeactivatedAfterEdit();
		});
		Underline(ImGui::GetWindowDrawList(), ImGui::GetID(a_id), lo.x, hi.x, hi.y, field);
		Advance(lo, width, height);
		if (a_deactivatedAfterEdit)
			*a_deactivatedAfterEdit = deactivatedAfterEdit;
		return entered;
	}

	bool MultilineInput(const char* a_id, const char* a_placeholder, char* a_buf, std::size_t a_bufSize, float a_height, float a_width, bool a_focus) noexcept
	{
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const float width = a_width > 0.0f ? a_width : ImGui::GetContentRegionAvail().x;
		const float height = (std::max)(a_height, 64.0f * s);
		const ImVec2 lo = ImGui::GetCursorScreenPos();
		const ImVec2 hi(lo.x + width, lo.y + height);
		auto* dl = ImGui::GetWindowDrawList();

		// Subtle dark field plate matching the panel's visual grammar.
		Plate(dl, lo, hi, 0.72f);

		ImGui::SetCursorScreenPos(lo);
		ImGui::PushFont(ctx.sans, m.FontValue());
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * s, 8.0f * s));
		ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
		if (a_focus)
			ImGui::SetKeyboardFocusHere();
		(void)ImGui::InputTextMultiline(a_id, a_buf, a_bufSize, ImVec2(width, height), ImGuiInputTextFlags_None);
		const Field field{ ImGui::IsItemActive(), ImGui::IsItemHovered() };
		if (field.over)
			ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
		const bool ctrlEnter = field.active && ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Enter, false);
		ImGui::PopStyleColor();
		ImGui::PopStyleVar();
		ImGui::PopFont();

		if (a_buf && a_buf[0] == '\0' && a_placeholder && a_placeholder[0] != '\0') {
			(void)Paragraph(dl, m.FontSmall(), ImVec2(lo.x + 11.0f * s, lo.y + 9.0f * s),
				ToU32(Palette::TextMuted), a_placeholder, width - 22.0f * s);
		}
		Underline(dl, ImGui::GetID(a_id), lo.x, hi.x, hi.y, field);
		Advance(lo, width, height);
		return ctrlEnter;
	}

	// ---- navigation ----

	bool NavItem(const char* a_id, std::string_view a_label, bool a_selected, std::string_view a_badge, float a_height) noexcept
	{
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const float width = ImGui::GetContentRegionAvail().x;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton(a_id, ImVec2(width, a_height));
		const bool over = ImGui::IsItemHovered();
		if (over)
			Hand();
		const ImGuiID id = ImGui::GetItemID();
		const float hover = Animate(id + 1, over ? 1.0f : 0.0f, 20.0f);
		const float chosen = Animate(id + 2, a_selected ? 1.0f : 0.0f, 16.0f);
		auto* dl = ImGui::GetWindowDrawList();
		const float cy = pos.y + a_height * 0.5f;
		if (hover > 0.01f && chosen < 0.99f)
			Ray(dl, pos, ImVec2(pos.x + width, pos.y + a_height), Palette::Beam, 0.8f * hover * (1.0f - chosen));
		const float size = m.FontNav();
		float room = width - m.NavInset();
		if (!a_badge.empty()) {
			const float bw = Measure(ctx.digits, m.FontMicro(), a_badge).x;
			Text(dl, ctx.digits, m.FontMicro(), ImVec2(pos.x + width - bw - 12.0f * s, cy - m.FontMicro() * 0.5f), Palette::Amber, a_badge);
			room -= bw + 18.0f * s;
		}
		Text(dl, ctx.sans, size, ImVec2(pos.x + m.NavInset() + 3.0f * s * hover * (1.0f - chosen), cy - size * 0.5f), LerpColor(Palette::TextSecondary, Palette::Bright, (std::max)(hover, chosen)), a_label, room);
		return clicked;
	}

	void NavGroup(std::string_view a_label, float a_height) noexcept
	{
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const float size = m.FontMicro();
		const ImVec2 at(pos.x + m.NavInset(), pos.y + a_height * (1.0f - 6.0f / 35.0f) - size);
		if (ctx.isChinese)
			(void)Tracked(ImGui::GetWindowDrawList(), ctx.sans, size, at, Palette::TextMuted, a_label, 0.24f);
		else
			(void)TrackedCapitals(ImGui::GetWindowDrawList(), size * 0.92f, at, Palette::TextMuted, a_label, 0.22f);
		ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, a_height));
	}

	void NavMarker(float a_offset, float a_height) noexcept
	{
		const float s = GetFrameContext().metrics.scale;
		const ImGuiID id = ImGui::GetID("##marker");
		const bool any = a_offset >= 0.0f;
		const float shown = Animate(id, any ? 1.0f : 0.0f, 18.0f);
		// Measured at the 1080p base, so a change of size does not send it travelling.
		if (any && shown < 0.02f)
			g_anim[id + 1] = a_offset / s;
		if (shown <= 0.01f)
			return;
		const float at = (any ? Animate(id + 1, a_offset / s, 20.0f) : g_anim[id + 1]) * s;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		RowLight(ImGui::GetWindowDrawList(), ImVec2(pos.x, pos.y + at), ImVec2(pos.x + ImGui::GetContentRegionAvail().x, pos.y + at + a_height), 0.0f, shown);
	}

	// ---- stills ----

	bool StyleCard(const StyleTile& a_tile) noexcept
	{
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const ImVec2 slot = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton(a_tile.id, ImVec2(a_tile.size.x, a_tile.size.y + 28.0f * s));
		const bool over = ImGui::IsItemHovered();
		if (over)
			Hand();
		const ImGuiID id = ImGui::GetItemID();
		const float hover = Animate(id + 1, over ? 1.0f : 0.0f, 14.0f);
		const float chosen = Animate(id + 2, a_tile.selected ? 1.0f : 0.0f, 14.0f);
		const float lift = a_tile.lift * chosen + (a_tile.lift > 0.0f ? 5.0f * s * hover * (1.0f - chosen) : 0.0f);
		const ImVec2 p0(Snap(slot.x), Snap(slot.y - lift));
		const ImVec2 p1(Snap(p0.x + a_tile.size.x), Snap(p0.y + a_tile.size.y));
		auto* dl = ImGui::GetWindowDrawList();
		if (chosen > 0.01f)
			Halo(dl, p0, p1, 11.0f * s, Palette::Amber, 0.20f * chosen);
		if (a_tile.srv) {
			// It comes a little closer under the pointer.
			const float zoom = 0.022f * hover;
			const ImVec2 inset((a_tile.uv1.x - a_tile.uv0.x) * zoom, (a_tile.uv1.y - a_tile.uv0.y) * zoom);
			dl->AddImage(ImTextureRef(reinterpret_cast<void*>(a_tile.srv)), p0, p1, ImVec2(a_tile.uv0.x + inset.x, a_tile.uv0.y + inset.y), ImVec2(a_tile.uv1.x - inset.x, a_tile.uv1.y - inset.y),
				theme::ImageTint(0.78f + 0.22f * (std::max)(hover, chosen)));
		} else {
			dl->AddRectFilled(p0, p1, ToU32(Palette::TextBody, 0.05f));
			Rise(dl, p0, p1, Palette::TextBody, 0.05f + 0.07f * hover);
			const float tw = Measure(ctx.sans, m.FontSmall(), a_tile.blank).x;
			Text(dl, ctx.sans, m.FontSmall(), ImVec2((p0.x + p1.x - tw) * 0.5f, (p0.y + p1.y - m.FontSmall()) * 0.5f), Palette::TextMuted, a_tile.blank);
		}
		Frame(dl, p0, p1, ToU32(LerpColor(LerpColor(Palette::LineStrong, Palette::TextSecondary, hover), Palette::Amber, chosen)), Hair() * (1.0f + chosen));

		const bool large = a_tile.lift > 0.0f && a_tile.selected;
		const float size = large ? m.FontHeading() : m.FontSmall();
		const float y = p1.y + (large ? 9.0f : 8.0f) * s;
		float room = p1.x - p0.x;
		if (!a_tile.tag.empty()) {
			const float tw = Measure(ctx.sans, m.FontMicro(), a_tile.tag).x;
			Text(dl, ctx.sans, m.FontMicro(), ImVec2(p1.x - tw, y + (size - m.FontMicro()) * 0.8f), Palette::TextMuted, a_tile.tag);
			room -= tw + 8.0f * s;
		}
		Text(dl, large ? ctx.serif : ctx.sans, size, ImVec2(p0.x, y), LerpColor(Palette::TextSecondary, Palette::Bright, (std::max)(hover, chosen)), a_tile.title, room);
		return clicked;
	}

	int StyleBanner(const StyleTile& a_tile) noexcept
	{
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const ImVec2 p0(Snap(pos.x), Snap(pos.y));
		const ImVec2 p1(Snap(pos.x + a_tile.size.x), Snap(pos.y + a_tile.size.y));
		const float arrow = 46.0f * s;
		int action = 0;
		ImGui::PushID(a_tile.id);
		ImGui::SetCursorScreenPos(ImVec2(p0.x + arrow, p0.y));
		if (ImGui::InvisibleButton("##picture", ImVec2(p1.x - p0.x - arrow * 2.0f, p1.y - p0.y)))
			action = 2;
		const bool over = ImGui::IsItemHovered();
		std::array<bool, 2> overArrow{};
		for (int i = 0; i < 2; ++i) {
			ImGui::SetCursorScreenPos(ImVec2(i == 0 ? p0.x : p1.x - arrow, p0.y));
			ImGui::PushID(i);
			if (ImGui::InvisibleButton("##arrow", ImVec2(arrow, p1.y - p0.y)))
				action = i == 0 ? -1 : 1;
			overArrow[static_cast<std::size_t>(i)] = ImGui::IsItemHovered();
			ImGui::PopID();
		}
		const bool any = over || overArrow[0] || overArrow[1];
		if (any)
			Hand();
		const ImGuiID id = ImGui::GetID("##hover");
		const float hover = Animate(id, any ? 1.0f : 0.0f, 14.0f);
		const std::array<float, 2> lit{ Animate(id + 1, overArrow[0] ? 1.0f : 0.0f, 18.0f), Animate(id + 2, overArrow[1] ? 1.0f : 0.0f, 18.0f) };
		ImGui::PopID();

		auto* dl = ImGui::GetWindowDrawList();
		if (a_tile.srv) {
			// The stills are 16:9; the banner shows the middle of one, a little closer under the pointer.
			const float aspect = (p1.x - p0.x) / (p1.y - p0.y);
			const float zoom = 0.012f * hover;
			const float du = (a_tile.uv1.x - a_tile.uv0.x) * zoom;
			const float keep = std::clamp((16.0f / 9.0f) / aspect, 0.2f, 1.0f) * (1.0f - 2.0f * zoom);
			const float dv = (a_tile.uv1.y - a_tile.uv0.y) * (1.0f - keep) * 0.5f;
			dl->AddImage(ImTextureRef(reinterpret_cast<void*>(a_tile.srv)), p0, p1, ImVec2(a_tile.uv0.x + du, a_tile.uv0.y + dv), ImVec2(a_tile.uv1.x - du, a_tile.uv1.y - dv), theme::ImageTint(0.86f + 0.14f * hover));
		} else {
			dl->AddRectFilled(p0, p1, ToU32(Palette::TextBody, 0.05f));
		}
		Rise(dl, ImVec2(p0.x, p0.y + (p1.y - p0.y) * 0.38f), p1, Palette::Ink, 0.90f);
		const ImU32 shade = ToU32(Palette::Ink, 0.62f * hover), clear = shade & ~IM_COL32_A_MASK;
		dl->AddRectFilledMultiColor(p0, ImVec2(p0.x + arrow * 1.7f, p1.y), shade, clear, clear, shade);
		dl->AddRectFilledMultiColor(ImVec2(p1.x - arrow * 1.7f, p0.y), p1, clear, shade, shade, clear);
		const float cy = (p0.y + p1.y) * 0.5f - 6.0f * s;
		for (int i = 0; i < 2; ++i) {
			const float on = lit[static_cast<std::size_t>(i)];
			const float x = i == 0 ? p0.x + (18.0f - 2.0f * on) * s : p1.x - (18.0f - 2.0f * on) * s;
			Chevron(dl, ImVec2(x, cy), 6.0f * s, i == 0 ? 0.5f : 0.0f, ToU32(LerpColor(Palette::TextBody, Palette::Bright, on), 0.50f + 0.50f * (std::max)(on, hover * 0.4f)));
		}
		const float base = p1.y - 13.0f * s;
		Text(dl, ctx.serif, m.FontHeading(), ImVec2(p0.x + 16.0f * s, base - m.FontHeading()), Palette::Bright, a_tile.title);
		if (!a_tile.tag.empty()) {
			const float tw = Measure(ctx.sans, m.FontSmall(), a_tile.tag).x;
			Text(dl, ctx.sans, m.FontSmall(), ImVec2(p1.x - 16.0f * s - tw, base - m.FontSmall() - 1.0f * s), LerpColor(Palette::TextBody, Palette::Bright, hover), a_tile.tag);
		}
		Frame(dl, p0, p1, ToU32(LerpColor(Palette::LineStrong, Palette::TextSecondary, hover)));
		Advance(pos, a_tile.size.x, a_tile.size.y);
		return action;
	}

	RowOutcome InlineSlider(const char* a_id, const char* a_label, float& a_value, float a_min, float a_max, const char* a_format, float a_totalWidth) noexcept
	{
		RowOutcome out{};
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const SliderSpec spec{ .min = a_min, .max = a_max, .format = a_format };
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const float height = 26.0f * s;
		const float cy = pos.y + height * 0.5f;
		char shown[32]{};
		std::snprintf(shown, sizeof(shown), a_format, static_cast<double>(a_value));
		const float x0 = pos.x + Measure(ctx.sans, m.FontValue(), a_label).x + 16.0f * s;
		const float x1 = pos.x + a_totalWidth - 54.0f * s;
		const float w = (std::max)(x1 - x0, 1.0f);
		ImGui::SetCursorScreenPos(ImVec2(x0 - 6.0f * s, pos.y));
		ImGui::InvisibleButton(a_id, ImVec2(w + 12.0f * s, height));
		const ImGuiID id = ImGui::GetItemID();
		const bool over = ImGui::IsItemHovered();
		const bool active = ImGui::IsItemActive();
		if (over || active)
			Hand();
		if (active) {
			const float next = FromNorm((ImGui::GetIO().MousePos.x - x0) / w, spec);
			if (next != a_value) {
				a_value = next;
				out.changed = true;
				g_dirty.insert(id);
			}
		}
		if (ImGui::IsItemDeactivated() && g_dirty.erase(id) > 0)
			out.completed = true;
		auto* dl = ImGui::GetWindowDrawList();
		const float hover = Animate(id + 1, over || active ? 1.0f : 0.0f, 20.0f);
		Text(dl, ctx.sans, m.FontValue(), ImVec2(pos.x, cy - m.FontValue() * 0.5f), Palette::TextSecondary, a_label);
		DrawTrack(dl, x0, x1, cy, 0.0f, ToNorm(a_value, spec), spec.defaultValue, hover, Animate(id + 2, active ? 1.0f : 0.0f, 20.0f), 1.0f);
		DrawReading(dl, pos.x + a_totalWidth, cy, Read(shown), Palette::TextBody);
		Advance(pos, a_totalWidth, height);
		return out;
	}

	bool DrawSplitScreenDivider(float& a_position01, const char* a_leftLabel, const char* a_rightLabel, bool a_interactive, float a_labelMinX, float a_labelMaxX) noexcept
	{
		const auto& ctx = GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const ImVec2 display = ctx.displaySize;
		if (display.x < 10.0f || display.y < 10.0f)
			return false;
		const float x = Snap(std::clamp(a_position01, 0.05f, 0.95f) * display.x);
		auto* dl = ImGui::GetBackgroundDrawList();
		const float hair = Hair();
		dl->AddRectFilled(ImVec2(x - hair * 2.0f, 0.0f), ImVec2(x + hair * 2.0f, display.y), IM_COL32(0, 0, 0, 70));
		dl->AddRectFilled(ImVec2(x - hair, 0.0f), ImVec2(x + hair, display.y), IM_COL32(255, 253, 248, 225));

		const auto badge = [&](const char* a_text, bool a_left, bool a_ours) {
			if (!a_text || !*a_text)
				return;
			const float size = m.FontSmall();
			const float w = Measure(ctx.sans, size, a_text).x + 32.0f * s;
			const float h = size + 16.0f * s;
			const float wanted = a_left ? x - 16.0f * s - w : x + 16.0f * s;
			const ImVec2 lo(std::clamp(wanted, a_labelMinX + 16.0f * s, (std::max)(a_labelMinX + 16.0f * s, a_labelMaxX - w - 16.0f * s)), 64.0f * s);
			// Both labels keep to their own side of the line.
			if (a_left ? lo.x + w > x : lo.x < x)
				return;
			Plate(dl, lo, ImVec2(lo.x + w, lo.y + h), 0.72f);
			Text(dl, ctx.sans, size, ImVec2(lo.x + 16.0f * s, lo.y + 8.0f * s), a_ours ? LerpColor(Palette::Amber, Palette::Bright, 0.25f) : Palette::TextBody, a_text);
		};
		badge(a_leftLabel, true, false);
		badge(a_rightLabel, false, true);
		if (!a_interactive)
			return false;

		bool dragged = false;
		const float cy = Snap(display.y * 0.44f);
		const float grip = 28.0f * s;
		const float pad = 6.0f * s;
		ImGui::SetNextWindowPos(ImVec2(x - grip * 0.5f - pad, cy - grip * 0.5f - pad));
		ImGui::SetNextWindowSize(ImVec2(grip + pad * 2.0f, grip + pad * 2.0f));
		if (ImGui::Begin("##cs_split_handle", nullptr,
				ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollbar)) {
			ImGui::InvisibleButton("##drag", ImVec2(grip + pad * 2.0f, grip + pad * 2.0f));
			const bool over = ImGui::IsItemHovered();
			const bool active = ImGui::IsItemActive();
			if (over || active)
				ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
			if (active) {
				const float next = std::clamp(ImGui::GetIO().MousePos.x / display.x, 0.05f, 0.95f);
				if (std::fabs(next - a_position01) > 0.0005f) {
					a_position01 = next;
					dragged = true;
				}
			}
			const float hover = Animate(ImGui::GetID("split_grip"), over || active ? 1.0f : 0.0f, 18.0f);
			auto* front = ImGui::GetWindowDrawList();
			const ImVec2 lo(Snap(x - grip * 0.5f), Snap(cy - grip * 0.5f));
			const ImVec2 hi(lo.x + Snap(grip), lo.y + Snap(grip));
			Plate(front, lo, hi, 0.86f);
			if (hover > 0.01f)
				Frame(front, lo, hi, ToU32(Palette::Amber, hover));
			const ImU32 ink = ToU32(LerpColor(Palette::Bright, Palette::Amber, hover));
			Chevron(front, ImVec2(x - 5.5f * s, cy), 3.9f * s, 0.5f, ink);
			Chevron(front, ImVec2(x + 5.5f * s, cy), 3.9f * s, 0.0f, ink);
		}
		ImGui::End();
		return dragged;
	}
}
