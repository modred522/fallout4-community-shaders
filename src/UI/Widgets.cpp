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
#include <vector>

namespace cs::ui::widgets
{
	namespace
	{
		using theme::LerpColor;
		using theme::Palette;
		using theme::ToU32;

		Context g_ctx{};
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

		HoverInfo g_hover;
		double g_hoverTime = -100.0;

		[[nodiscard]] float Snap(float a_value) noexcept { return std::floor(a_value + 0.5f); }

		// Whether a line of text may end between two characters: after a space, and beside any Chinese character unless the
		// next line would start with a closing mark or this one end with an opening one.
		[[nodiscard]] bool MayBreak(char32_t a_left, char32_t a_right) noexcept
		{
			constexpr std::u32string_view kClosing = U"，。、；：！？）」』》〉】”’…—～·％°,.;:!?)]}%";
			constexpr std::u32string_view kOpening = U"（「『《〈【“‘([{";
			constexpr auto wide = [](char32_t a_c) { return (a_c >= 0x2E80 && a_c <= 0x9FFF) || (a_c >= 0xF900 && a_c <= 0xFAFF) || (a_c >= 0xFF00 && a_c <= 0xFFEF); };
			if (a_left == 0 || a_right == U' ' || kClosing.contains(a_right) || kOpening.contains(a_left))
				return false;
			return a_left == U' ' || wide(a_left) || wide(a_right);
		}
		[[nodiscard]] float Hair() noexcept { return (std::max)(1.0f, std::floor(g_ctx.metrics.scale + 0.25f)); }
		[[nodiscard]] bool IsDisabled() noexcept { return (ImGui::GetCurrentContext()->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0; }

		void Fill(ImDrawList* a_dl, float a_x0, float a_y0, float a_x1, float a_y1, ImU32 a_col) noexcept
		{
			a_dl->AddRectFilled(ImVec2(Snap(a_x0), Snap(a_y0)), ImVec2(Snap(a_x1), Snap(a_y1)), a_col);
		}

		// A crisp frame at whole pixels.
		void Frame(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, ImU32 a_col) noexcept
		{
			const float t = Hair();
			const float x0 = Snap(a_min.x), y0 = Snap(a_min.y), x1 = Snap(a_max.x), y1 = Snap(a_max.y);
			a_dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y0 + t), a_col);
			a_dl->AddRectFilled(ImVec2(x0, y1 - t), ImVec2(x1, y1), a_col);
			a_dl->AddRectFilled(ImVec2(x0, y0 + t), ImVec2(x0 + t, y1 - t), a_col);
			a_dl->AddRectFilled(ImVec2(x1 - t, y0 + t), ImVec2(x1, y1 - t), a_col);
		}

		void Diamond(ImDrawList* a_dl, const ImVec2& a_centre, float a_half, ImU32 a_col) noexcept
		{
			const ImVec2 points[4]{
				ImVec2(a_centre.x, a_centre.y - a_half),
				ImVec2(a_centre.x + a_half, a_centre.y),
				ImVec2(a_centre.x, a_centre.y + a_half),
				ImVec2(a_centre.x - a_half, a_centre.y),
			};
			a_dl->AddConvexPolyFilled(points, 4, a_col);
		}

		// Points right at 0 turns and down at a quarter turn.
		void Chevron(ImDrawList* a_dl, const ImVec2& a_centre, float a_size, float a_turn, ImU32 a_col) noexcept
		{
			const float angle = a_turn * 6.2831853f;
			const float c = std::cos(angle);
			const float s = std::sin(angle);
			const auto at = [&](float a_x, float a_y) {
				return ImVec2(a_centre.x + a_x * c - a_y * s, a_centre.y + a_x * s + a_y * c);
			};
			const ImVec2 points[3]{ at(-a_size * 0.5f, -a_size), at(a_size * 0.5f, 0.0f), at(-a_size * 0.5f, a_size) };
			a_dl->AddPolyline(points, 3, a_col, ImDrawFlags_None, 1.4f * g_ctx.metrics.scale);
		}

		// Registers an item's footprint after custom drawing moved the cursor.
		void Advance(const ImVec2& a_origin, float a_width, float a_height, float a_gap = 0.0f) noexcept
		{
			ImGui::SetCursorScreenPos(a_origin);
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, a_gap));
			ImGui::Dummy(ImVec2(a_width, a_height));
			ImGui::PopStyleVar();
		}

		void Hand() noexcept { ImGui::SetMouseCursor(ImGuiMouseCursor_Hand); }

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

		// The text field that replaces a number while it is typed; true when a number was entered.
		bool TypeNumber(const ImVec2& a_min, const ImVec2& a_max, float& a_value) noexcept
		{
			const auto& m = g_ctx.metrics;
			auto* dl = ImGui::GetWindowDrawList();
			dl->AddRectFilled(a_min, a_max, ToU32(Palette::PanelInk, 0.9f));
			Frame(dl, a_min, a_max, ToU32(Palette::GoldAccent, 0.85f));
			ImGui::SetCursorScreenPos(ImVec2(a_min.x, a_min.y));
			ImGui::PushFont(g_ctx.regularFont, m.FontValue());
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f * m.scale, (a_max.y - a_min.y - m.FontValue()) * 0.5f));
			ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
			ImGui::SetNextItemWidth(a_max.x - a_min.x);
			if (g_typing.focus) {
				ImGui::SetKeyboardFocusHere();
				g_typing.focus = false;
			}
			const bool entered = ImGui::InputText("##type", g_typing.text, sizeof(g_typing.text),
				ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CharsScientific);
			const bool left = ImGui::IsItemDeactivated();
			const bool edited = ImGui::IsItemDeactivatedAfterEdit();
			ImGui::PopStyleColor();
			ImGui::PopStyleVar();
			ImGui::PopFont();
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

		// Lays the row out and draws its plate, mark and label; false when it is scrolled out of view.
		bool BeginRow(const RowText& a_text, float a_labelColumn, Row& a_row, RowOutcome& a_out, bool a_rightClickResets = true) noexcept
		{
			const auto& m = g_ctx.metrics;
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
			a_row.dim = disabled ? 0.42f : 1.0f;
			const bool held = g_drag.id == a_row.id;
			a_row.hovered = held || (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(plate0, plate1));
			a_row.hover = Animate(a_row.id + 1, a_row.hovered ? 1.0f : 0.0f, 20.0f);

			const float lone = g_fadeRow == a_row.id ? g_fade : 0.0f;
			if (lone > 0.01f)
				DrawGlassPanel(a_row.dl, plate0, plate1, 0.72f, false, lone);
			else if (a_row.hover > 0.01f)
				a_row.dl->AddRectFilled(plate0, plate1, ToU32(Palette::RowHover, a_row.hover));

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
				Diamond(a_row.dl, ImVec2(a_row.p0.x - 10.0f * s, a_row.cy), (3.1f + 1.5f * grow) * s, ToU32(LerpColor(Palette::GoldAccent, Palette::AccentHover, grow * 0.6f)));
				if (a_rightClickResets && a_row.hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
					a_out.reset = true;
			}

			const ImVec4 ink = LerpColor(Palette::TextBody, Palette::TextPrimary, a_row.hover);
			Text(a_row.dl, g_ctx.regularFont, m.FontBody(), ImVec2(a_row.p0.x, a_row.cy - m.FontBody() * 0.5f),
				ImVec4(ink.x, ink.y, ink.z, ink.w * a_row.dim), a_text.label, a_labelColumn - 12.0f * s);

			if (a_row.hovered)
				ReportHover(a_text.label, a_text.tip, a_text.meta);
			ImGui::SetCursorScreenPos(a_row.p0);
			return true;
		}

		void EndRow(const Row& a_row) noexcept { Advance(a_row.p0, a_row.width, a_row.p1.y - a_row.p0.y); }

		// The label column widens for a long label instead of cutting it.
		[[nodiscard]] float LabelColumnFor(std::string_view a_label) noexcept
		{
			const auto& m = g_ctx.metrics;
			const float wanted = Measure(g_ctx.regularFont, m.FontBody(), a_label).x + 16.0f * m.scale;
			return std::clamp(wanted, m.LabelColumn(), m.LabelColumn() + 60.0f * m.scale);
		}

		// The dragged row draws at full strength while the rest of the panel fades.
		[[nodiscard]] float RowAlpha(const char* a_id) noexcept
		{
			return g_fade > 0.0f && g_fadeRow == ImGui::GetID(a_id) ? 1.0f : theme::g_alpha;
		}

		void DrawTrack(ImDrawList* a_dl, float a_x0, float a_x1, float a_cy, float a_origin, float a_norm, float a_default, bool a_modified, float a_hover, float a_dim) noexcept
		{
			const float s = g_ctx.metrics.scale;
			const float w = a_x1 - a_x0;
			const float half = (std::max)(1.0f, Snap(s));
			const float y0 = Snap(a_cy) - half * 0.5f;
			a_dl->AddRectFilled(ImVec2(a_x0, y0), ImVec2(a_x1, y0 + half), ToU32(Palette::TrackBg, a_dim));
			const float at = a_x0 + w * a_norm;
			const float from = a_x0 + w * a_origin;
			const float thick = half + (std::max)(1.0f, Snap(s * 0.6f));
			if (std::fabs(at - from) > 0.5f)
				a_dl->AddRectFilled(ImVec2((std::min)(at, from), y0 - (thick - half) * 0.5f), ImVec2((std::max)(at, from), y0 - (thick - half) * 0.5f + thick), ToU32(Palette::Accent, 0.92f * a_dim));
			if (std::isfinite(a_default)) {
				const float x = Snap(a_x0 + w * a_default);
				a_dl->AddRectFilled(ImVec2(x - half * 0.5f, Snap(a_cy + 4.0f * s)), ImVec2(x + half * 0.5f, Snap(a_cy + 9.0f * s)),
					ToU32(a_modified ? Palette::GoldAccent : Palette::TextMuted, (a_modified ? 0.95f : 0.8f) * a_dim));
			}
			const float hw = Snap((2.0f + 0.6f * a_hover) * s);
			const float hh = Snap((7.0f + 1.0f * a_hover) * s);
			const float hx = Snap(at);
			a_dl->AddRectFilled(ImVec2(hx - hw - Hair(), a_cy - hh), ImVec2(hx + hw + Hair(), a_cy + hh), ToU32(Palette::PanelInk, 0.85f * a_dim));
			a_dl->AddRectFilled(ImVec2(hx - hw, a_cy - hh), ImVec2(hx + hw, a_cy + hh), ToU32(LerpColor(Palette::Accent, Palette::AccentHover, a_hover), a_dim));
		}

		// Horizontal strips of the blurred scene and the tint, sharing one alpha ramp.
		void DrawFadingQuad(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, float a_alpha0, float a_alpha1, bool a_vertical, float a_tint) noexcept
		{
			const ImVec2 display = g_ctx.displaySize;
			const auto colours = [&](const ImVec4& a_col, float a_mul) {
				const ImU32 first = ToU32(a_col, a_alpha0 * a_mul);
				const ImU32 last = ToU32(a_col, a_alpha1 * a_mul);
				return a_vertical ? std::array<ImU32, 4>{ first, first, last, last } : std::array<ImU32, 4>{ first, last, last, first };
			};
			if (g_ctx.blurSRV) {
				const auto col = colours(ImVec4(1.0f, 1.0f, 1.0f, 1.0f), 1.0f);
				const ImVec2 corners[4]{ a_min, ImVec2(a_max.x, a_min.y), a_max, ImVec2(a_min.x, a_max.y) };
				a_dl->PushTexture(ImTextureRef(reinterpret_cast<void*>(g_ctx.blurSRV)));
				a_dl->PrimReserve(6, 4);
				const auto first = static_cast<ImDrawIdx>(a_dl->_VtxCurrentIdx);
				for (const int i : { 0, 1, 2, 0, 2, 3 })
					a_dl->PrimWriteIdx(static_cast<ImDrawIdx>(first + i));
				for (int i = 0; i < 4; ++i)
					a_dl->PrimWriteVtx(corners[i], ImVec2(corners[i].x / display.x, corners[i].y / display.y), col[i]);
				a_dl->PopTexture();
			}
			const auto ink = colours(Palette::PanelInk, a_tint);
			a_dl->AddRectFilledMultiColor(a_min, a_max, ink[0], ink[1], ink[2], ink[3]);
		}

		[[nodiscard]] float SmoothStep(float a_t) noexcept
		{
			const float t = std::clamp(a_t, 0.0f, 1.0f);
			return t * t * (3.0f - 2.0f * t);
		}
	}

	void SetFrameContext(const Context& a_ctx) noexcept
	{
		g_ctx = a_ctx;
		const int frame = ImGui::GetFrameCount();
		if (g_drag.id != 0 && frame - g_drag.frame > 1)
			g_drag.id = 0;
		const bool fading = g_ctx.fadeOnDrag && g_drag.id != 0 && g_drag.moved && !g_drag.keepPanel;
		if (fading)
			g_fadeRow = g_drag.id;
		const float dt = std::clamp(g_ctx.deltaTime, 0.0005f, 0.05f);
		g_fade += ((fading ? 1.0f : 0.0f) - g_fade) * (1.0f - std::exp(-(fading ? 14.0f : 9.0f) * dt));
		if (!fading && g_fade < 0.01f) {
			g_fade = 0.0f;
			g_fadeRow = 0;
		}
		if (g_armed.id != 0 && ImGui::GetTime() > g_armed.until)
			g_armed = {};
	}

	const Context& GetFrameContext() noexcept { return g_ctx; }

	float Animate(ImGuiID a_id, float a_target, float a_speed) noexcept
	{
		auto [it, inserted] = g_anim.try_emplace(a_id, a_target);
		if (inserted)
			return a_target;
		const float dt = std::clamp(g_ctx.deltaTime, 0.0005f, 0.05f);
		it->second += (a_target - it->second) * (1.0f - std::exp(-a_speed * dt));
		if (std::fabs(a_target - it->second) < 0.002f)
			it->second = a_target;
		return it->second;
	}

	float DragFade() noexcept { return g_fade; }

	// ---- text ----

	ImVec2 Measure(ImFont* a_font, float a_size, std::string_view a_text) noexcept
	{
		if (!a_font || a_text.empty())
			return ImVec2(0.0f, a_size);
		const ImVec2 size = a_font->CalcTextSizeA(a_size, FLT_MAX, 0.0f, a_text.data(), a_text.data() + a_text.size());
		return ImVec2(std::ceil(size.x), size.y);
	}

	void Text(ImDrawList* a_dl, ImFont* a_font, float a_size, const ImVec2& a_pos, const ImVec4& a_col, std::string_view a_text, float a_maxWidth) noexcept
	{
		if (!a_dl || !a_font || a_text.empty())
			return;
		const ImU32 col = ToU32(a_col);
		const ImVec2 pos(Snap(a_pos.x), Snap(a_pos.y));
		const char* begin = a_text.data();
		const char* end = begin + a_text.size();
		if (a_maxWidth <= 0.0f || Measure(a_font, a_size, a_text).x <= a_maxWidth) {
			a_dl->AddText(a_font, a_size, pos, col, begin, end);
			return;
		}
		constexpr std::string_view kDots = "…";
		const float room = a_maxWidth - Measure(a_font, a_size, kDots).x;
		const char* cut = begin;
		const float used = a_font->CalcTextSizeA(a_size, (std::max)(room, 1.0f), 0.0f, begin, end, &cut).x;
		a_dl->AddText(a_font, a_size, pos, col, begin, cut);
		a_dl->AddText(a_font, a_size, ImVec2(pos.x + used, pos.y), col, kDots.data(), kDots.data() + kDots.size());
	}

	float Paragraph(ImDrawList* a_dl, float a_size, const ImVec2& a_pos, ImU32 a_col, std::string_view a_text, float a_width) noexcept
	{
		auto* font = g_ctx.regularFont;
		if (!font || a_text.empty())
			return 0.0f;
		auto* glyphs = font->GetFontBaked(a_size);
		const float scale = a_size / glyphs->Size;
		const float pitch = a_size + Snap(4.0f * g_ctx.metrics.scale);
		const char* const end = a_text.data() + a_text.size();
		const char* line = a_text.data();
		const char* cut = nullptr;
		float height = 0.0f;
		const auto finish = [&](const char* a_end) {
			if (a_dl && a_end > line)
				a_dl->AddText(font, a_size, ImVec2(Snap(a_pos.x), Snap(a_pos.y + height)), a_col, line, a_end);
			height += pitch;
		};
		float x = 0.0f;
		char32_t left = 0;
		for (const char* at = line; at < end;) {
			unsigned int code = 0;
			const int bytes = (std::max)(ImTextCharFromUtf8(&code, at, end), 1);
			if (code == '\n') {
				finish(at);
				line = at += bytes;
				cut = nullptr;
				x = 0.0f;
				left = 0;
				continue;
			}
			if (MayBreak(left, code))
				cut = at;
			const float advance = glyphs->GetCharAdvance(static_cast<ImWchar>(code)) * scale;
			if (x + advance > a_width && at > line && code != ' ') {
				// A single word wider than the line is cut where it overflows.
				const char* const next = cut ? cut : at;
				const char* shown = next;
				while (shown > line && shown[-1] == ' ')
					--shown;
				finish(shown);
				line = at = next;
				cut = nullptr;
				x = 0.0f;
				left = 0;
				continue;
			}
			x += advance;
			left = code;
			at += bytes;
		}
		finish(end);
		return height - pitch + a_size;
	}

	float TrackedText(ImDrawList* a_dl, float a_size, const ImVec2& a_pos, const ImVec4& a_col, std::string_view a_text, float a_tracking) noexcept
	{
		float x = Snap(a_pos.x);
		const float start = x;
		for (std::size_t i = 0; i < a_text.size(); ++i) {
			const std::string_view one = a_text.substr(i, 1);
			a_dl->AddText(g_ctx.titleFont, a_size, ImVec2(x, Snap(a_pos.y)), ToU32(a_col), one.data(), one.data() + 1);
			x += g_ctx.titleFont->CalcTextSizeA(a_size, FLT_MAX, 0.0f, one.data(), one.data() + 1).x + a_tracking;
		}
		return x - start;
	}

	// ---- surfaces ----

	void DrawPanelBackdrop(ImDrawList* a_dl, bool a_right, float a_solidWidth, float a_fadeWidth) noexcept
	{
		if (!a_dl)
			return;
		const ImVec2 display = g_ctx.displaySize;
		const float tint = std::clamp(0.80f * g_ctx.backdrop, 0.35f, 0.98f);
		const auto quad = [&](float a_x0, float a_x1, float a_alpha0, float a_alpha1) {
			if (a_right)
				DrawFadingQuad(a_dl, ImVec2(display.x - a_x1, 0.0f), ImVec2(display.x - a_x0, display.y), a_alpha1, a_alpha0, false, tint);
			else
				DrawFadingQuad(a_dl, ImVec2(a_x0, 0.0f), ImVec2(a_x1, display.y), a_alpha0, a_alpha1, false, tint);
		};
		const float solid = Snap(a_solidWidth);
		quad(0.0f, solid, 1.0f, 1.0f);
		constexpr int kSteps = 12;
		for (int i = 0; i < kSteps; ++i) {
			const float t0 = static_cast<float>(i) / kSteps;
			const float t1 = static_cast<float>(i + 1) / kSteps;
			quad(Snap(solid + a_fadeWidth * t0), Snap(solid + a_fadeWidth * t1), 1.0f - SmoothStep(t0), 1.0f - SmoothStep(t1));
		}
	}

	void DrawBottomBackdrop(ImDrawList* a_dl, float a_solidHeight, float a_fadeHeight) noexcept
	{
		if (!a_dl)
			return;
		const ImVec2 display = g_ctx.displaySize;
		const float tint = std::clamp(0.80f * g_ctx.backdrop, 0.35f, 0.98f);
		const float solid = Snap(display.y - a_solidHeight);
		DrawFadingQuad(a_dl, ImVec2(0.0f, solid), display, 1.0f, 1.0f, true, tint);
		constexpr int kSteps = 12;
		for (int i = 0; i < kSteps; ++i) {
			const float t0 = static_cast<float>(i) / kSteps;
			const float t1 = static_cast<float>(i + 1) / kSteps;
			DrawFadingQuad(a_dl, ImVec2(0.0f, Snap(solid - a_fadeHeight * t1)), ImVec2(display.x, Snap(solid - a_fadeHeight * t0)),
				1.0f - SmoothStep(t1), 1.0f - SmoothStep(t0), true, tint);
		}
	}

	void DrawGlassPanel(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, float a_opacity, bool a_goldBorder, float a_alpha) noexcept
	{
		if (!a_dl || a_alpha <= 0.0f)
			return;
		const ImVec2 lo(Snap(a_min.x), Snap(a_min.y));
		const ImVec2 hi(Snap(a_max.x), Snap(a_max.y));
		if (g_ctx.blurSRV && g_ctx.displaySize.x > 1.0f && g_ctx.displaySize.y > 1.0f) {
			const ImVec2 uv0(std::clamp(lo.x / g_ctx.displaySize.x, 0.0f, 1.0f), std::clamp(lo.y / g_ctx.displaySize.y, 0.0f, 1.0f));
			const ImVec2 uv1(std::clamp(hi.x / g_ctx.displaySize.x, 0.0f, 1.0f), std::clamp(hi.y / g_ctx.displaySize.y, 0.0f, 1.0f));
			a_dl->AddImage(ImTextureRef(reinterpret_cast<void*>(g_ctx.blurSRV)), lo, hi, uv0, uv1, ToU32(ImVec4(1.0f, 1.0f, 1.0f, 1.0f), a_alpha));
		}
		a_dl->AddRectFilled(lo, hi, ToU32(ImVec4(Palette::GlassBase.x, Palette::GlassBase.y, Palette::GlassBase.z, std::clamp(a_opacity, 0.25f, 0.97f)), a_alpha));
		Frame(a_dl, lo, hi, a_goldBorder ? ToU32(Palette::GoldAccent, 0.58f * a_alpha) : ToU32(Palette::HairlineHi, 0.85f * a_alpha));
	}

	// ---- the description strip ----

	void ReportHover(std::string_view a_title, std::string_view a_text, std::string_view a_meta, bool a_warn)
	{
		g_hoverTime = ImGui::GetTime();
		if (g_hover.title == a_title && g_hover.text == a_text && g_hover.meta == a_meta)
			return;
		g_hover = { std::string(a_title), std::string(a_text), std::string(a_meta), a_warn };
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
		const auto& m = g_ctx.metrics;
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * m.scale, 9.0f * m.scale));
		if (ImGui::BeginTooltip()) {
			const float size = m.FontSmall();
			const float width = (std::min)(Measure(g_ctx.regularFont, size, a_text).x, 320.0f * m.scale);
			ImGui::Dummy(ImVec2(width, Paragraph(ImGui::GetWindowDrawList(), size, ImGui::GetCursorScreenPos(), ToU32(Palette::TextPrimary), a_text, width)));
			ImGui::EndTooltip();
		}
		ImGui::PopStyleVar();
	}

	// ---- structure ----

	void SectionHeader(const char* a_title) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		ImGui::Dummy(ImVec2(0.0f, 16.0f * s));
		const float width = ImGui::GetContentRegionAvail().x;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const float height = 26.0f * s;
		auto* dl = ImGui::GetWindowDrawList();
		const float cy = pos.y + height * 0.5f;
		Text(dl, g_ctx.titleFont, m.FontSmall(), ImVec2(pos.x, cy - m.FontSmall() * 0.5f), Palette::TextSecondary, a_title, width);
		const float from = pos.x + Measure(g_ctx.titleFont, m.FontSmall(), a_title).x + 14.0f * s;
		if (from < pos.x + width)
			Fill(dl, from, cy, pos.x + width, cy + Hair(), ToU32(Palette::Hairline));
		Advance(pos, width, height, 2.0f * s);
	}

	bool CollapsibleSection(const char* a_id, const char* a_title, bool a_defaultOpen) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		const ImGuiID id = ImGui::GetID(a_id);
		bool& open = g_open.try_emplace(id, a_defaultOpen).first->second;
		ImGui::Dummy(ImVec2(0.0f, 8.0f * s));
		const float width = ImGui::GetContentRegionAvail().x;
		const float height = 32.0f * s;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		ImGui::SetCursorScreenPos(ImVec2(pos.x - m.Gutter(), pos.y));
		if (ImGui::InvisibleButton(a_id, ImVec2(width + m.Gutter(), height)))
			open = !open;
		const bool hovered = ImGui::IsItemHovered();
		if (hovered)
			Hand();
		const float hover = Animate(id + 1, hovered ? 1.0f : 0.0f, 20.0f);
		const float turn = Animate(id + 2, open ? 0.25f : 0.0f, 18.0f);
		auto* dl = ImGui::GetWindowDrawList();
		if (hover > 0.01f)
			dl->AddRectFilled(ImVec2(pos.x - m.Gutter(), pos.y), ImVec2(pos.x + width + m.Gutter() * 0.6f, pos.y + height), ToU32(Palette::RowHover, hover));
		const float cy = pos.y + height * 0.5f;
		const ImVec4 ink = LerpColor(Palette::TextSecondary, Palette::TextPrimary, (std::max)(hover, open ? 0.35f : 0.0f));
		Chevron(dl, ImVec2(pos.x - 10.0f * s, cy), 3.4f * s, turn, ToU32(ink));
		Text(dl, g_ctx.titleFont, m.FontSmall(), ImVec2(pos.x, cy - m.FontSmall() * 0.5f), ink, a_title, width);
		const float from = pos.x + Measure(g_ctx.titleFont, m.FontSmall(), a_title).x + 14.0f * s;
		if (from < pos.x + width)
			Fill(dl, from, cy, pos.x + width, cy + Hair(), ToU32(Palette::Hairline));
		Advance(pos, width, height, open ? 2.0f * s : 0.0f);
		return open;
	}

	void OpenSection(const char* a_id) noexcept { g_open[ImGui::GetID(a_id)] = true; }

	void Note(std::string_view a_text, bool a_warn) noexcept
	{
		if (a_text.empty())
			return;
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		const float width = ImGui::GetContentRegionAvail().x;
		const float indent = a_warn ? 12.0f * s : 0.0f;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const float top = pos.y + 5.0f * s;
		const float size = m.FontSmall();
		auto* dl = ImGui::GetWindowDrawList();
		const float height = Paragraph(dl, size, ImVec2(pos.x + indent, top), ToU32(a_warn ? Palette::GoldAccent : Palette::TextMuted, a_warn ? 1.0f : 1.15f), a_text, width - indent);
		if (a_warn)
			Fill(dl, pos.x, top, pos.x + 2.0f * s, top + height, ToU32(Palette::GoldAccent));
		Advance(pos, width, height + 10.0f * s);
	}

	void DrawSwitch(ImDrawList* a_dl, const ImVec2& a_rightCentre, float a_on, float a_hover, float a_size) noexcept
	{
		const float s = g_ctx.metrics.scale * a_size;
		const float w = Snap(34.0f * s);
		const float h = Snap(16.0f * s);
		const ImVec2 lo(Snap(a_rightCentre.x - w), Snap(a_rightCentre.y - h * 0.5f));
		const ImVec2 hi(lo.x + w, lo.y + h);
		// Only the knob is bright, so a column of switches does not outshine the text.
		a_dl->AddRectFilled(lo, hi, ToU32(Palette::TextPrimary, 0.04f + (0.24f + 0.10f * a_hover) * a_on));
		Frame(a_dl, lo, hi, ToU32(Palette::TextPrimary, 0.30f + 0.32f * a_on + 0.22f * a_hover));
		const float pad = Hair() + Snap(2.0f * s);
		const float knob = Snap(13.0f * s);
		const float x = Snap(lo.x + pad + (w - pad * 2.0f - knob) * a_on);
		a_dl->AddRectFilled(ImVec2(x, lo.y + pad), ImVec2(x + knob, hi.y - pad), ToU32(Palette::AccentHover, 0.36f + 0.64f * a_on + 0.24f * a_hover * (1.0f - a_on)));
	}

	ModuleHeaderResult ModuleHeader(const char* a_id, std::string_view a_name, std::string_view a_tag, std::string_view a_description, bool* a_enabled, bool a_canReset, bool a_page) noexcept
	{
		ModuleHeaderResult out{};
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		const bool zh = g_ctx.isChinese;
		ImGui::PushID(a_id);
		const float width = ImGui::GetContentRegionAvail().x;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const float height = (a_page ? 42.0f : 34.0f) * s;
		const float cy = pos.y + height * 0.5f;
		auto* dl = ImGui::GetWindowDrawList();

		float right = pos.x + width;
		if (a_enabled) {
			ImGui::SetCursorScreenPos(ImVec2(right - 44.0f * s, pos.y));
			if (ImGui::InvisibleButton("##on", ImVec2(44.0f * s, height))) {
				*a_enabled = !*a_enabled;
				out.toggled = true;
			}
			const bool hovered = ImGui::IsItemHovered();
			if (hovered) {
				Hand();
				ReportHover(a_name, a_description, *a_enabled ? (zh ? "点击关闭此模块" : "Click to turn this module off") : (zh ? "点击开启此模块" : "Click to turn this module on"));
			}
			DrawSwitch(dl, ImVec2(right, cy), Animate(ImGui::GetID("##on") + 1, *a_enabled ? 1.0f : 0.0f, 20.0f), Animate(ImGui::GetID("##on") + 2, hovered ? 1.0f : 0.0f, 20.0f));
			right -= 50.0f * s;
		}
		if (a_canReset) {
			const char* label = zh ? "恢复默认" : "Reset";
			const char* confirm = zh ? "确认恢复？" : "Reset all?";
			const float w = (std::max)(Measure(g_ctx.regularFont, m.FontSmall(), label).x, Measure(g_ctx.regularFont, m.FontSmall(), confirm).x);
			ImGui::SetCursorScreenPos(ImVec2(right - w - 4.0f * s, cy - 12.0f * s));
			if (ConfirmLink("##reset", label, confirm))
				out.reset = true;
			right -= w + 14.0f * s;
		}

		const float nameSize = a_page ? m.FontPage() : m.FontModule();
		const float nameWidth = Measure(g_ctx.titleFont, nameSize, a_name).x;
		Text(dl, g_ctx.titleFont, nameSize, ImVec2(pos.x, cy - nameSize * 0.5f), Palette::TextPrimary, a_name, right - pos.x);
		if (!a_tag.empty()) {
			const float x = pos.x + nameWidth + 10.0f * s;
			if (x + Measure(g_ctx.regularFont, m.FontMicro(), a_tag).x < right)
				Text(dl, g_ctx.regularFont, m.FontMicro(), ImVec2(x, cy - nameSize * 0.5f + (nameSize - m.FontMicro()) * 0.78f), Palette::TextMuted, a_tag);
		}
		ImGui::PopID();
		Advance(pos, width, height);
		if (!a_description.empty()) {
			const ImVec2 at = ImGui::GetCursorScreenPos();
			Advance(at, width, Paragraph(dl, m.FontSmall(), at, ToU32(Palette::TextMuted), a_description, width) + 6.0f * s);
		}
		return out;
	}

	void ScrollHandle() noexcept
	{
		const float most = ImGui::GetScrollMaxY();
		if (most <= 0.0f)
			return;
		const float s = g_ctx.metrics.scale;
		// What runs on past an edge fades there. The vertices carry the fade, so the glass behind stays as it is.
		{
			const float length = 30.0f * s;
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
		const ImVec2 lo = ImGui::GetWindowPos();
		const ImVec2 size = ImGui::GetWindowSize();
		const float length = (std::max)(size.y * size.y / (size.y + most), 36.0f * s);
		const float travel = size.y - length;
		const float x = lo.x + size.x - 6.0f * s;
		const float y = lo.y + travel * std::clamp(ImGui::GetScrollY() / most, 0.0f, 1.0f);
		ImGui::SetCursorScreenPos(ImVec2(x - 5.0f * s, y));
		ImGui::InvisibleButton("##scroll", ImVec2(11.0f * s, length));
		const bool active = ImGui::IsItemActive();
		const bool over = ImGui::IsItemHovered();
		if (active && travel > 0.0f)
			ImGui::SetScrollY(std::clamp(ImGui::GetScrollY() + ImGui::GetIO().MouseDelta.y * most / travel, 0.0f, most));
		const float hover = Animate(ImGui::GetItemID() + 1, active || over ? 1.0f : 0.0f, 18.0f);
		Fill(ImGui::GetWindowDrawList(), x, y, x + (2.0f + 1.0f * hover) * s, y + length, ToU32(Palette::TextPrimary, 0.16f + 0.30f * hover));
		ImGui::SetCursorPos(at);
		ImGui::Dummy(ImVec2(0.0f, 0.0f));
	}

	// ---- setting rows ----

	RowOutcome ToggleRow(const RowText& a_text, bool& a_value) noexcept
	{
		RowOutcome out{};
		Row row{};
		const float width = ImGui::GetContentRegionAvail().x;
		if (!BeginRow(a_text, width - 44.0f * g_ctx.metrics.scale, row, out))
			return out;
		if (ImGui::InvisibleButton(a_text.id, ImVec2(row.width, row.p1.y - row.p0.y)) && !out.reset) {
			a_value = !a_value;
			out.changed = out.completed = true;
		}
		if (ImGui::IsItemHovered())
			Hand();
		const theme::AlphaScope dim(theme::g_alpha * row.dim);
		DrawSwitch(row.dl, ImVec2(row.p1.x, row.cy), Animate(row.id + 3, a_value ? 1.0f : 0.0f, 22.0f), row.hover);
		EndRow(row);
		return out;
	}

	RowOutcome SliderRow(const RowText& a_text, float& a_value, const SliderSpec& a_spec) noexcept
	{
		RowOutcome out{};
		const theme::AlphaScope lone(RowAlpha(a_text.id));
		const auto& m = g_ctx.metrics;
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
		const float valueWidth = (std::max)(m.ValueColumn(), Measure(g_ctx.regularFont, m.FontValue(), shown).x + 8.0f * s);
		const float x0 = row.control + 3.0f * s;
		const float x1 = row.p1.x - valueWidth - 8.0f * s;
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
		DrawTrack(row.dl, x0, x1, row.cy, origin, ToNorm(a_value, a_spec), notch, a_text.modified, active ? 1.0f : row.hover * (over ? 1.0f : 0.5f), row.dim);

		// The value: click it to type.
		ImGui::PushID(a_text.id);
		const ImVec2 v0(row.p1.x - valueWidth, row.cy - m.ControlHeight() * 0.5f);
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
				row.dl->AddRectFilled(v0, v1, ToU32(Palette::ControlFill));
				Frame(row.dl, v0, v1, ToU32(Palette::ControlEdge));
			}
			if (clicked && typeable)
				BeginTyping(id, a_value, a_spec.integer ? 0 : Precision(a_spec.format));
			const float textWidth = Measure(g_ctx.regularFont, m.FontValue(), shown).x;
			const ImVec4 ink = LerpColor(Palette::TextBody, Palette::AccentHover, (std::max)(row.hover, a_text.modified ? 0.6f : 0.0f));
			Text(row.dl, g_ctx.regularFont, m.FontValue(), ImVec2(v1.x - textWidth - (overValue ? 6.0f * s : 0.0f), row.cy - m.FontValue() * 0.5f), ImVec4(ink.x, ink.y, ink.z, ink.w * row.dim), shown);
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
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		Row row{};
		if (!BeginRow(a_text, LabelColumnFor(a_text.label), row, out))
			return out;
		const int count = static_cast<int>(a_options.size());
		const int current = std::clamp(a_selected, 0, count - 1);
		const float width = row.p1.x - row.control;
		const ImVec2 b0(Snap(row.control), Snap(row.cy - m.ControlHeight() * 0.5f));
		const ImVec2 b1(Snap(row.p1.x), Snap(row.cy + m.ControlHeight() * 0.5f));
		const theme::AlphaScope dim(theme::g_alpha * row.dim);

		std::array<float, 5> widths{};
		float total = 0.0f;
		for (int i = 0; i < count && i < static_cast<int>(widths.size()); ++i)
			total += widths[static_cast<std::size_t>(i)] = Measure(g_ctx.regularFont, m.FontValue(), a_options[static_cast<std::size_t>(i)]).x + 14.0f * s;
		ImGui::PushID(a_text.id);
		if (count <= static_cast<int>(widths.size()) && total <= width) {
			row.dl->AddRectFilled(b0, b1, ToU32(Palette::ControlFill));
			const float extra = (width - total) / static_cast<float>(count);
			float x = b0.x;
			for (int i = 0; i < count; ++i) {
				const float next = i + 1 == count ? b1.x : Snap(x + widths[static_cast<std::size_t>(i)] + extra);
				ImGui::SetCursorScreenPos(ImVec2(x, row.p0.y));
				ImGui::PushID(i);
				if (ImGui::InvisibleButton("##segment", ImVec2(next - x, row.p1.y - row.p0.y)) && i != current && !out.reset) {
					a_selected = i;
					out.changed = out.completed = true;
				}
				const bool over = ImGui::IsItemHovered();
				ImGui::PopID();
				if (over)
					Hand();
				const bool selected = i == current;
				if (selected)
					row.dl->AddRectFilled(ImVec2(x, b0.y), ImVec2(next, b1.y), ToU32(Palette::ControlOn));
				else if (over)
					row.dl->AddRectFilled(ImVec2(x, b0.y), ImVec2(next, b1.y), ToU32(Palette::RowHover));
				const char* label = a_options[static_cast<std::size_t>(i)];
				const float tw = Measure(g_ctx.regularFont, m.FontValue(), label).x;
				Text(row.dl, g_ctx.regularFont, m.FontValue(), ImVec2(x + (next - x - tw) * 0.5f, row.cy - m.FontValue() * 0.5f),
					selected ? Palette::TextPrimary : over ? Palette::TextBody :
															 Palette::TextSecondary,
					label);
				if (i > 0 && i != current && i != current + 1)
					Fill(row.dl, x, b0.y + 6.0f * s, x + Hair(), b1.y - 6.0f * s, ToU32(Palette::Hairline));
				x = next;
			}
			Frame(row.dl, b0, b1, ToU32(Palette::ControlEdge, 0.8f + 0.4f * row.hover));
		} else {
			ImGui::SetCursorScreenPos(ImVec2(b0.x, row.p0.y));
			const bool pressed = ImGui::InvisibleButton("##box", ImVec2(b1.x - b0.x, row.p1.y - row.p0.y));
			const bool over = ImGui::IsItemHovered();
			if (over)
				Hand();
			const bool open = ImGui::IsPopupOpen("##list");
			row.dl->AddRectFilled(b0, b1, ToU32(Palette::ControlFill, over || open ? 1.6f : 1.0f));
			Frame(row.dl, b0, b1, ToU32(over || open ? Palette::ControlEdgeHi : Palette::ControlEdge));
			Text(row.dl, g_ctx.regularFont, m.FontValue(), ImVec2(b0.x + 10.0f * s, row.cy - m.FontValue() * 0.5f), Palette::TextPrimary, a_options[static_cast<std::size_t>(current)], b1.x - b0.x - 34.0f * s);
			Chevron(row.dl, ImVec2(b1.x - 13.0f * s, row.cy), 3.4f * s, 0.25f, ToU32(over || open ? Palette::TextPrimary : Palette::TextSecondary));
			if (pressed && !out.reset)
				ImGui::OpenPopup("##list");

			const float itemHeight = 30.0f * s;
			const float pad = 5.0f * s;
			const float listHeight = (std::min)(itemHeight * static_cast<float>(count) + pad * 2.0f, 330.0f * s);
			const bool above = b1.y + listHeight > g_ctx.displaySize.y - 12.0f * s;
			ImGui::SetNextWindowPos(ImVec2(b0.x, above ? b0.y - listHeight - 2.0f * s : b1.y + 2.0f * s));
			ImGui::SetNextWindowSize(ImVec2(b1.x - b0.x, listHeight));
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, pad));
			if (ImGui::BeginPopup("##list", ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
				auto* dl = ImGui::GetWindowDrawList();
				for (int i = 0; i < count; ++i) {
					const ImVec2 p = ImGui::GetCursorScreenPos();
					const float iw = ImGui::GetContentRegionAvail().x;
					ImGui::PushID(i);
					if (ImGui::InvisibleButton("##item", ImVec2(iw, itemHeight))) {
						if (i != current) {
							a_selected = i;
							out.changed = out.completed = true;
						}
						ImGui::CloseCurrentPopup();
					}
					const bool overItem = ImGui::IsItemHovered();
					ImGui::PopID();
					if (overItem) {
						Hand();
						dl->AddRectFilled(p, ImVec2(p.x + iw, p.y + itemHeight), ToU32(Palette::RowHover, 1.5f));
					}
					if (i == current)
						Fill(dl, p.x, p.y + 7.0f * s, p.x + 2.0f * s, p.y + itemHeight - 7.0f * s, ToU32(Palette::Accent));
					Text(dl, g_ctx.regularFont, m.FontValue(), ImVec2(p.x + 12.0f * s, p.y + (itemHeight - m.FontValue()) * 0.5f),
						i == current || overItem ? Palette::TextPrimary : Palette::TextBody, a_options[static_cast<std::size_t>(i)], iw - 20.0f * s);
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
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		const auto& io = ImGui::GetIO();
		Row row{};
		if (!BeginRow(a_text, m.LabelColumn(), row, out, false))
			return out;
		const float gap = 6.0f * s;
		float x = row.control;
		if (a_swatch) {
			float peak = 1.0f;
			for (std::size_t i = 0; i < (std::min)(count, std::size_t{ 3 }); ++i)
				peak = (std::max)(peak, a_values[i]);
			const auto part = [&](std::size_t a_index) { return a_index < count ? std::clamp(a_values[a_index] / peak, 0.0f, 1.0f) : 0.0f; };
			const float size = 14.0f * s;
			const ImVec2 lo(Snap(x - size - 8.0f * s), Snap(row.cy - size * 0.5f));
			row.dl->AddRectFilled(lo, ImVec2(lo.x + Snap(size), lo.y + Snap(size)), ToU32(ImVec4(part(0), part(1), part(2), 1.0f), row.dim));
			Frame(row.dl, lo, ImVec2(lo.x + Snap(size), lo.y + Snap(size)), ToU32(Palette::ControlEdge));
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
				row.dl->AddRectFilled(c0, c1, ToU32(Palette::ControlFill, over || active ? 1.6f : 1.0f));
				const float origin = spec.min < 0.0f && spec.max > 0.0f ? ToNorm(0.0f, spec) : 0.0f;
				const float at = ToNorm(a_values[i], spec);
				const float base = c1.y - Snap(2.0f * s);
				row.dl->AddRectFilled(ImVec2(c0.x, base), c1, ToU32(Palette::TrackBg, 0.7f));
				row.dl->AddRectFilled(ImVec2(c0.x + (c1.x - c0.x) * (std::min)(origin, at), base), ImVec2(c0.x + (c1.x - c0.x) * (std::max)(origin, at), c1.y), ToU32(Palette::Accent, 0.9f));
				char number[32]{};
				std::snprintf(number, sizeof(number), a_format, static_cast<double>(a_values[i]));
				const float size = m.FontSmall();
				const float nw = Measure(g_ctx.regularFont, size, number).x;
				const float ty = row.cy - size * 0.5f - 1.0f * s;
				const bool changed = a_values[i] != channel.defaultValue;
				if (Measure(g_ctx.regularFont, m.FontMicro(), channel.name).x + nw + 14.0f * s < c1.x - c0.x)
					Text(row.dl, g_ctx.regularFont, m.FontMicro(), ImVec2(c0.x + 6.0f * s, row.cy - m.FontMicro() * 0.5f - 1.0f * s), Palette::TextMuted, channel.name);
				Text(row.dl, g_ctx.regularFont, size, ImVec2(c1.x - nw - 6.0f * s, ty), changed ? Palette::GoldAccent : Palette::TextBody, number);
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
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		Row row{};
		if (!BeginRow(a_text, LabelColumnFor(a_text.label), row, out))
			return out;
		const ImVec2 b0(Snap(row.control), Snap(row.cy - m.ControlHeight() * 0.5f - 1.0f * s));
		const ImVec2 b1(Snap(row.p1.x), Snap(row.cy + m.ControlHeight() * 0.5f + 1.0f * s));
		char buffer[512]{};
		std::snprintf(buffer, sizeof(buffer), "%s", a_value.c_str());
		row.dl->AddRectFilled(b0, b1, ToU32(Palette::ControlFill));
		ImGui::SetCursorScreenPos(b0);
		ImGui::PushFont(g_ctx.regularFont, m.FontValue());
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * s, (b1.y - b0.y - m.FontValue()) * 0.5f));
		ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
		ImGui::SetNextItemWidth(b1.x - b0.x);
		if (ImGui::InputText(a_text.id, buffer, sizeof(buffer))) {
			a_value = buffer;
			out.changed = true;
		}
		out.completed = ImGui::IsItemDeactivatedAfterEdit();
		const bool active = ImGui::IsItemActive();
		if (ImGui::IsItemHovered())
			ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
		ImGui::PopStyleColor();
		ImGui::PopStyleVar();
		ImGui::PopFont();
		Frame(row.dl, b0, b1, ToU32(active ? Palette::ControlEdgeHi : Palette::ControlEdge));
		EndRow(row);
		return out;
	}

	// ---- controls ----

	bool SegmentedBar(const char* a_id, std::span<const char* const> a_labels, int& a_selected, float a_height) noexcept
	{
		if (a_labels.empty())
			return false;
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		const float width = ImGui::GetContentRegionAvail().x;
		const float height = a_height > 0.0f ? a_height : 30.0f * s;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		auto* dl = ImGui::GetWindowDrawList();
		const ImVec2 lo(Snap(pos.x), Snap(pos.y));
		const ImVec2 hi(Snap(pos.x + width), Snap(pos.y + height));
		dl->AddRectFilled(lo, hi, ToU32(Palette::ControlFill));
		const float dim = IsDisabled() ? 0.42f : 1.0f;
		bool changed = false;
		const int count = static_cast<int>(a_labels.size());
		ImGui::PushID(a_id);
		for (int i = 0; i < count; ++i) {
			const float x0 = Snap(lo.x + (hi.x - lo.x) * static_cast<float>(i) / static_cast<float>(count));
			const float x1 = Snap(lo.x + (hi.x - lo.x) * static_cast<float>(i + 1) / static_cast<float>(count));
			ImGui::SetCursorScreenPos(ImVec2(x0, lo.y));
			ImGui::PushID(i);
			if (ImGui::InvisibleButton("##segment", ImVec2(x1 - x0, height)) && a_selected != i) {
				a_selected = i;
				changed = true;
			}
			const bool over = ImGui::IsItemHovered();
			ImGui::PopID();
			if (over)
				Hand();
			const bool selected = i == a_selected;
			if (selected || over)
				dl->AddRectFilled(ImVec2(x0, lo.y), ImVec2(x1, hi.y), ToU32(selected ? Palette::ControlOn : Palette::RowHover));
			if (i > 0 && !selected && i != a_selected + 1)
				Fill(dl, x0, lo.y + 8.0f * s, x0 + Hair(), hi.y - 8.0f * s, ToU32(Palette::Hairline));
			const std::string_view label = a_labels[static_cast<std::size_t>(i)];
			const float tw = (std::min)(Measure(g_ctx.regularFont, m.FontValue(), label).x, x1 - x0 - 6.0f * s);
			const ImVec4 ink = selected ? Palette::TextPrimary : over ? Palette::TextBody :
			                                                            Palette::TextSecondary;
			Text(dl, g_ctx.regularFont, m.FontValue(), ImVec2(x0 + (x1 - x0 - tw) * 0.5f, lo.y + (height - m.FontValue()) * 0.5f), ImVec4(ink.x, ink.y, ink.z, ink.w * dim), label, x1 - x0 - 6.0f * s);
		}
		ImGui::PopID();
		Frame(dl, lo, hi, ToU32(Palette::ControlEdge));
		Advance(pos, width, height);
		return changed;
	}

	bool Button(const char* a_id, std::string_view a_label, bool a_primary, const ImVec2& a_size) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		const float tw = Measure(g_ctx.regularFont, m.FontValue(), a_label).x;
		const ImVec2 size(a_size.x > 0.0f ? a_size.x : tw + 28.0f * s, a_size.y > 0.0f ? a_size.y : 30.0f * s);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton(a_id, size);
		const bool over = ImGui::IsItemHovered();
		const bool held = ImGui::IsItemActive();
		if (over)
			Hand();
		const float hover = Animate(ImGui::GetItemID() + 1, over ? 1.0f : 0.0f, 20.0f);
		const theme::AlphaScope dim(theme::g_alpha * (IsDisabled() ? 0.42f : 1.0f));
		auto* dl = ImGui::GetWindowDrawList();
		const ImVec2 lo(Snap(pos.x), Snap(pos.y));
		const ImVec2 hi(Snap(pos.x + size.x), Snap(pos.y + size.y));
		ImVec4 ink = LerpColor(Palette::TextBody, Palette::AccentHover, hover);
		if (a_primary) {
			dl->AddRectFilled(lo, hi, ToU32(Palette::Accent, held ? 0.78f : 0.88f + 0.12f * hover));
			ink = Palette::PanelInk;
		} else {
			dl->AddRectFilled(lo, hi, ToU32(Palette::ControlFill, 1.0f + (held ? 1.8f : 1.0f * hover)));
			Frame(dl, lo, hi, ToU32(LerpColor(Palette::ControlEdge, Palette::ControlEdgeHi, hover)));
		}
		Text(dl, g_ctx.regularFont, m.FontValue(), ImVec2(lo.x + (size.x - tw) * 0.5f, lo.y + (size.y - m.FontValue()) * 0.5f), ink, a_label, size.x - 8.0f * s);
		return clicked;
	}

	bool Link(const char* a_id, std::string_view a_label, bool a_active, float a_fontSize) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		const float size = a_fontSize > 0.0f ? a_fontSize : m.FontSmall();
		const float tw = Measure(g_ctx.regularFont, size, a_label).x;
		const float height = size + 11.0f * s;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton(a_id, ImVec2(tw + 4.0f * s, height));
		const bool over = ImGui::IsItemHovered();
		if (over)
			Hand();
		const float hover = Animate(ImGui::GetItemID() + 1, over ? 1.0f : 0.0f, 20.0f);
		auto* dl = ImGui::GetWindowDrawList();
		Text(dl, g_ctx.regularFont, size, ImVec2(pos.x, pos.y + (height - size) * 0.5f), a_active ? Palette::AccentHover : LerpColor(Palette::TextSecondary, Palette::AccentHover, hover), a_label);
		if (a_active)
			Fill(dl, pos.x, pos.y + height - 1.5f * s, pos.x + tw, pos.y + height, ToU32(Palette::Accent));
		return clicked;
	}

	bool ConfirmLink(const char* a_id, std::string_view a_label, std::string_view a_confirm, float a_fontSize) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		const float size = a_fontSize > 0.0f ? a_fontSize : m.FontSmall();
		const ImGuiID id = ImGui::GetID(a_id);
		const bool armed = g_armed.id == id;
		const float width = (std::max)(Measure(g_ctx.regularFont, size, a_label).x, Measure(g_ctx.regularFont, size, a_confirm).x);
		const float height = size + 11.0f * s;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton(a_id, ImVec2(width + 4.0f * s, height));
		const bool over = ImGui::IsItemHovered();
		if (over)
			Hand();
		const float hover = Animate(id + 1, over ? 1.0f : 0.0f, 20.0f);
		const std::string_view text = armed ? a_confirm : a_label;
		const float tw = Measure(g_ctx.regularFont, size, text).x;
		Text(ImGui::GetWindowDrawList(), g_ctx.regularFont, size, ImVec2(pos.x + width - tw, pos.y + (height - size) * 0.5f),
			armed ? Palette::GoldAccent : LerpColor(Palette::TextSecondary, Palette::AccentHover, hover), text);
		if (!clicked)
			return false;
		if (armed) {
			g_armed = {};
			return true;
		}
		g_armed = { id, ImGui::GetTime() + 3.0 };
		return false;
	}

	bool SearchInput(const char* a_id, const char* a_placeholder, char* a_buf, std::size_t a_bufSize, float a_width, bool a_focus) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		const float width = a_width > 0.0f ? a_width : ImGui::GetContentRegionAvail().x;
		const float height = 32.0f * s;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const ImVec2 lo(Snap(pos.x), Snap(pos.y));
		const ImVec2 hi(Snap(pos.x + width), Snap(pos.y + height));
		auto* dl = ImGui::GetWindowDrawList();
		dl->AddRectFilled(lo, hi, ToU32(Palette::ControlFill));
		const bool filled = a_buf[0] != '\0';
		const float cross = filled ? 26.0f * s : 0.0f;
		ImGui::PushID(a_id);
		ImGui::SetCursorScreenPos(ImVec2(lo.x + 28.0f * s, lo.y));
		ImGui::PushFont(g_ctx.regularFont, m.FontValue());
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f * s, (height - m.FontValue()) * 0.5f));
		ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
		ImGui::SetNextItemWidth(width - 28.0f * s - cross);
		if (a_focus)
			ImGui::SetKeyboardFocusHere();
		bool changed = ImGui::InputTextWithHint("##text", a_placeholder, a_buf, a_bufSize);
		const bool active = ImGui::IsItemActive();
		const bool over = ImGui::IsItemHovered();
		if (over)
			ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
		ImGui::PopStyleColor();
		ImGui::PopStyleVar();
		ImGui::PopFont();
		if (filled) {
			ImGui::SetCursorScreenPos(ImVec2(hi.x - cross, lo.y));
			if (ImGui::InvisibleButton("##clear", ImVec2(cross, height))) {
				a_buf[0] = '\0';
				changed = true;
			}
			const bool overClear = ImGui::IsItemHovered();
			if (overClear)
				Hand();
			const ImVec2 c(hi.x - 13.0f * s, lo.y + height * 0.5f);
			const float r = 3.6f * s;
			const ImU32 col = ToU32(overClear ? Palette::TextPrimary : Palette::TextSecondary);
			dl->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), col, 1.4f * s);
			dl->AddLine(ImVec2(c.x - r, c.y + r), ImVec2(c.x + r, c.y - r), col, 1.4f * s);
		}
		ImGui::PopID();
		const ImU32 icon = ToU32(active || filled ? Palette::TextPrimary : Palette::TextSecondary);
		const ImVec2 lens(lo.x + 14.5f * s, lo.y + height * 0.5f - 1.2f * s);
		dl->AddCircle(lens, 4.6f * s, icon, 24, 1.4f * s);
		dl->AddLine(ImVec2(lens.x + 3.3f * s, lens.y + 3.3f * s), ImVec2(lens.x + 7.0f * s, lens.y + 7.0f * s), icon, 1.5f * s);
		Frame(dl, lo, hi, ToU32(active ? Palette::ControlEdgeHi : Palette::ControlEdge, over && !active ? 1.5f : 1.0f));
		Advance(pos, width, height);
		return changed;
	}

	bool NameInput(const char* a_id, const char* a_placeholder, char* a_buf, std::size_t a_bufSize, float a_width, bool a_focus) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		const float width = a_width > 0.0f ? a_width : ImGui::GetContentRegionAvail().x;
		const float height = 32.0f * s;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const ImVec2 lo(Snap(pos.x), Snap(pos.y));
		const ImVec2 hi(Snap(pos.x + width), Snap(pos.y + height));
		auto* dl = ImGui::GetWindowDrawList();
		dl->AddRectFilled(lo, hi, ToU32(Palette::ControlFill));
		ImGui::PushFont(g_ctx.regularFont, m.FontValue());
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * s, (height - m.FontValue()) * 0.5f));
		ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
		ImGui::SetNextItemWidth(width);
		if (a_focus)
			ImGui::SetKeyboardFocusHere();
		const bool entered = ImGui::InputTextWithHint(a_id, a_placeholder, a_buf, a_bufSize, ImGuiInputTextFlags_EnterReturnsTrue);
		const bool active = ImGui::IsItemActive();
		if (ImGui::IsItemHovered())
			ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
		ImGui::PopStyleColor();
		ImGui::PopStyleVar();
		ImGui::PopFont();
		Frame(dl, lo, hi, ToU32(active ? Palette::ControlEdgeHi : Palette::ControlEdge));
		Advance(pos, width, height);
		return entered;
	}

	bool NavItem(const char* a_id, std::string_view a_label, bool a_selected, std::string_view a_badge, float a_fit) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		const float width = ImGui::GetContentRegionAvail().x;
		const float height = m.NavRow() * a_fit;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton(a_id, ImVec2(width, height));
		const bool over = ImGui::IsItemHovered();
		if (over)
			Hand();
		const ImGuiID id = ImGui::GetItemID();
		const float hover = Animate(id + 1, over ? 1.0f : 0.0f, 20.0f);
		const float chosen = Animate(id + 2, a_selected ? 1.0f : 0.0f, 20.0f);
		auto* dl = ImGui::GetWindowDrawList();
		const float inset = 12.0f * s;
		const float cy = pos.y + height * 0.5f;
		if (hover > 0.01f || chosen > 0.01f)
			dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + height), ToU32(Palette::RowHover, (std::max)(hover, chosen * 1.5f)));
		if (chosen > 0.01f)
			Fill(dl, pos.x, cy - 8.0f * s * chosen, pos.x + 2.0f * s, cy + 8.0f * s * chosen, ToU32(Palette::Accent, chosen));
		const float size = m.FontNav();
		Text(dl, a_selected ? g_ctx.titleFont : g_ctx.regularFont, size, ImVec2(pos.x + inset, cy - size * 0.5f), LerpColor(Palette::TextSecondary, Palette::TextPrimary, (std::max)(hover, chosen)), a_label, width - inset);
		if (!a_badge.empty()) {
			const float bw = Measure(g_ctx.regularFont, m.FontMicro(), a_badge).x;
			Text(dl, g_ctx.regularFont, m.FontMicro(), ImVec2(pos.x + width - bw - 8.0f * s, cy - m.FontMicro() * 0.5f), Palette::GoldAccent, a_badge);
		}
		return clicked;
	}

	void NavGroup(std::string_view a_label, float a_fit) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const float height = m.NavGroupRow() * a_fit;
		Text(ImGui::GetWindowDrawList(), g_ctx.regularFont, m.FontMicro(), ImVec2(pos.x + 12.0f * s, pos.y + height - m.FontMicro() - 5.0f * s * a_fit), Palette::TextMuted, a_label);
		ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, height));
	}

	bool StyleCard(const StyleTile& a_tile) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		const ImVec2 slot = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton(a_tile.id, ImVec2(a_tile.size.x, a_tile.size.y + 25.0f * s));
		const bool over = ImGui::IsItemHovered();
		if (over)
			Hand();
		const ImGuiID id = ImGui::GetItemID();
		const float hover = Animate(id + 1, over ? 1.0f : 0.0f, 16.0f);
		const float chosen = Animate(id + 2, a_tile.selected ? 1.0f : 0.0f, 14.0f);
		const float lift = a_tile.lift * chosen + (a_tile.lift > 0.0f ? 5.0f * s * hover * (1.0f - chosen) : 0.0f);
		const ImVec2 p0(Snap(slot.x), Snap(slot.y - lift));
		const ImVec2 p1(Snap(p0.x + a_tile.size.x), Snap(p0.y + a_tile.size.y));
		auto* dl = ImGui::GetWindowDrawList();
		if (a_tile.srv) {
			const float zoom = 0.015f * hover;
			const ImVec2 inset((a_tile.uv1.x - a_tile.uv0.x) * zoom, (a_tile.uv1.y - a_tile.uv0.y) * zoom);
			dl->AddImage(ImTextureRef(reinterpret_cast<void*>(a_tile.srv)), p0, p1, ImVec2(a_tile.uv0.x + inset.x, a_tile.uv0.y + inset.y), ImVec2(a_tile.uv1.x - inset.x, a_tile.uv1.y - inset.y),
				theme::ImageTint(std::clamp(0.88f + 0.12f * (std::max)(hover, chosen), 0.0f, 1.0f)));
		} else {
			dl->AddRectFilled(p0, p1, ToU32(Palette::ControlFill, 1.0f + 0.8f * hover));
			const float tw = Measure(g_ctx.regularFont, m.FontSmall(), a_tile.blank).x;
			Text(dl, g_ctx.regularFont, m.FontSmall(), ImVec2((p0.x + p1.x - tw) * 0.5f, (p0.y + p1.y - m.FontSmall()) * 0.5f), Palette::TextMuted, a_tile.blank);
		}
		if (a_tile.selected) {
			const float t = Hair();
			Frame(dl, p0, p1, ToU32(Palette::AccentHover));
			Frame(dl, ImVec2(p0.x + t, p0.y + t), ImVec2(p1.x - t, p1.y - t), ToU32(Palette::AccentHover));
		} else {
			Frame(dl, p0, p1, ToU32(LerpColor(Palette::Hairline, Palette::ControlEdgeHi, hover)));
		}
		const float size = a_tile.lift > 0.0f && a_tile.selected ? m.FontHeading() : m.FontSmall();
		const float y = p1.y + 6.0f * s;
		float room = p1.x - p0.x;
		if (!a_tile.tag.empty()) {
			const float tw = Measure(g_ctx.regularFont, m.FontMicro(), a_tile.tag).x;
			Text(dl, g_ctx.regularFont, m.FontMicro(), ImVec2(p1.x - tw, y + (size - m.FontMicro()) * 0.7f), Palette::TextMuted, a_tile.tag);
			room -= tw + 6.0f * s;
		}
		Text(dl, g_ctx.regularFont, size, ImVec2(p0.x, y), LerpColor(Palette::TextSecondary, Palette::TextPrimary, (std::max)(hover, chosen)), a_tile.title, room);
		return clicked;
	}

	int StyleBanner(const StyleTile& a_tile) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const ImVec2 p0(Snap(pos.x), Snap(pos.y));
		const ImVec2 p1(Snap(pos.x + a_tile.size.x), Snap(pos.y + a_tile.size.y));
		const float arrow = 40.0f * s;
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
		if (over || overArrow[0] || overArrow[1])
			Hand();
		const float hover = Animate(ImGui::GetID("##hover"), over ? 1.0f : 0.0f, 16.0f);
		ImGui::PopID();

		auto* dl = ImGui::GetWindowDrawList();
		if (a_tile.srv) {
			// The stills are 16:9; the banner shows the middle of one.
			const float aspect = (p1.x - p0.x) / (p1.y - p0.y);
			const float keep = std::clamp((16.0f / 9.0f) / aspect, 0.2f, 1.0f);
			const float dv = (a_tile.uv1.y - a_tile.uv0.y) * (1.0f - keep) * 0.5f;
			dl->AddImage(ImTextureRef(reinterpret_cast<void*>(a_tile.srv)), p0, p1, ImVec2(a_tile.uv0.x, a_tile.uv0.y + dv), ImVec2(a_tile.uv1.x, a_tile.uv1.y - dv), theme::ImageTint(0.88f + 0.12f * hover));
		} else {
			dl->AddRectFilled(p0, p1, ToU32(Palette::GlassDeep));
		}
		const ImU32 clear = ToU32(ImVec4(Palette::PanelInk.x, Palette::PanelInk.y, Palette::PanelInk.z, 0.0f));
		const ImU32 dark = ToU32(Palette::PanelInk, 0.82f);
		dl->AddRectFilledMultiColor(ImVec2(p0.x, p0.y + (p1.y - p0.y) * 0.45f), p1, clear, clear, dark, dark);
		const float cy = (p0.y + p1.y) * 0.5f;
		for (int i = 0; i < 2; ++i) {
			const bool hot = overArrow[static_cast<std::size_t>(i)];
			const ImVec2 centre(i == 0 ? p0.x + arrow * 0.5f : p1.x - arrow * 0.5f, cy);
			const float half = 13.0f * s;
			dl->AddRectFilled(ImVec2(centre.x - half, centre.y - half), ImVec2(centre.x + half, centre.y + half), ToU32(Palette::PanelInk, hot ? 0.82f : 0.52f));
			Chevron(dl, centre, 4.4f * s, i == 0 ? 0.5f : 0.0f, ToU32(hot ? Palette::AccentHover : Palette::TextBody));
		}
		const float base = p1.y - 11.0f * s;
		Text(dl, g_ctx.titleFont, m.FontHeading(), ImVec2(p0.x + 14.0f * s, base - m.FontHeading()), Palette::AccentHover, a_tile.title);
		if (!a_tile.tag.empty()) {
			const float tw = Measure(g_ctx.regularFont, m.FontSmall(), a_tile.tag).x;
			Text(dl, g_ctx.regularFont, m.FontSmall(), ImVec2(p1.x - 14.0f * s - tw, base - m.FontSmall() - 1.0f * s), LerpColor(Palette::TextBody, Palette::AccentHover, hover), a_tile.tag);
		}
		Frame(dl, p0, p1, ToU32(LerpColor(Palette::ControlEdge, Palette::ControlEdgeHi, hover)));
		Advance(pos, a_tile.size.x, a_tile.size.y);
		return action;
	}

	RowOutcome InlineSlider(const char* a_id, const char* a_label, float& a_value, float a_min, float a_max, const char* a_format, float a_totalWidth) noexcept
	{
		RowOutcome out{};
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		const SliderSpec spec{ .min = a_min, .max = a_max, .format = a_format };
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const float height = 26.0f * s;
		const float cy = pos.y + height * 0.5f;
		char shown[32]{};
		std::snprintf(shown, sizeof(shown), a_format, static_cast<double>(a_value));
		const float x0 = pos.x + Measure(g_ctx.regularFont, m.FontValue(), a_label).x + 12.0f * s;
		const float x1 = pos.x + a_totalWidth - 48.0f * s;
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
		Text(dl, g_ctx.regularFont, m.FontValue(), ImVec2(pos.x, cy - m.FontValue() * 0.5f), Palette::TextSecondary, a_label);
		DrawTrack(dl, x0, x1, cy, 0.0f, ToNorm(a_value, spec), spec.defaultValue, false, hover, 1.0f);
		const float tw = Measure(g_ctx.regularFont, m.FontValue(), shown).x;
		Text(dl, g_ctx.regularFont, m.FontValue(), ImVec2(pos.x + a_totalWidth - tw, cy - m.FontValue() * 0.5f), Palette::TextPrimary, shown);
		Advance(pos, a_totalWidth, height);
		return out;
	}

	bool DrawSplitScreenDivider(float& a_position01, const char* a_leftLabel, const char* a_rightLabel, bool a_interactive, float a_labelMinX, float a_labelMaxX) noexcept
	{
		const auto& m = g_ctx.metrics;
		const float s = m.scale;
		const ImVec2 display = g_ctx.displaySize;
		if (display.x < 10.0f || display.y < 10.0f)
			return false;
		const float x = std::clamp(a_position01, 0.05f, 0.95f) * display.x;
		auto* dl = ImGui::GetBackgroundDrawList();
		dl->AddLine(ImVec2(x, 0.0f), ImVec2(x, display.y), IM_COL32(0, 0, 0, 115), 3.0f * s);
		dl->AddLine(ImVec2(x, 0.0f), ImVec2(x, display.y), IM_COL32(255, 255, 255, 210), 1.4f * s);

		const auto badge = [&](const char* a_text, bool a_left, bool a_gold) {
			if (!a_text || !*a_text)
				return;
			const float size = m.FontSmall();
			const ImVec2 text = Measure(g_ctx.regularFont, size, a_text);
			const float w = text.x + 28.0f * s;
			const float h = size + 13.0f * s;
			const float wanted = a_left ? x - 16.0f * s - w : x + 16.0f * s;
			const ImVec2 lo(std::clamp(wanted, a_labelMinX + 16.0f * s, (std::max)(a_labelMinX + 16.0f * s, a_labelMaxX - w - 16.0f * s)), 64.0f * s);
			// Both labels keep to their own side of the line.
			if (a_left ? lo.x + w > x : lo.x < x)
				return;
			DrawGlassPanel(dl, lo, ImVec2(lo.x + w, lo.y + h), 0.58f, a_gold);
			Text(dl, g_ctx.regularFont, size, ImVec2(lo.x + 14.0f * s, lo.y + 6.5f * s), a_gold ? Palette::GoldAccent : Palette::TextPrimary, a_text);
		};
		badge(a_leftLabel, true, false);
		badge(a_rightLabel, false, true);
		if (!a_interactive)
			return false;

		bool dragged = false;
		const float cy = display.y * 0.44f;
		const float grip = 26.0f * s;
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
			const ImVec2 lo(x - grip * 0.5f, cy - grip * 0.5f);
			const ImVec2 hi(x + grip * 0.5f, cy + grip * 0.5f);
			front->AddRectFilled(lo, hi, ToU32(Palette::GlassDeep, 0.72f + 0.22f * hover));
			Frame(front, lo, hi, ToU32(LerpColor(Palette::HairlineHi, Palette::AccentHover, hover)));
			Chevron(front, ImVec2(x - 5.0f * s, cy), 3.6f * s, 0.5f, ToU32(Palette::AccentHover));
			Chevron(front, ImVec2(x + 5.0f * s, cy), 3.6f * s, 0.0f, ToU32(Palette::AccentHover));
		}
		ImGui::End();
		return dragged;
	}
}
