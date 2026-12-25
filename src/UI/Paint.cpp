#include "UI/Paint.h"

#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <iterator>
#include <utility>

namespace cs::ui::widgets
{
	using theme::Palette;
	using theme::ToU32;

	namespace
	{
		Context g_ctx{};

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

		template <class Each>
		void ForEachCharacter(std::string_view a_text, Each&& a_each)
		{
			const char* const end = a_text.data() + a_text.size();
			for (const char* at = a_text.data(); at < end;) {
				unsigned int code = 0;
				const int bytes = (std::max)(ImTextCharFromUtf8(&code, at, end), 1);
				a_each(at, at + bytes, code);
				at += bytes;
			}
		}

		// A fan whose colour runs from the centre to the rim.
		void Fan(ImDrawList* a_dl, const ImVec2& a_centre, float a_radius, float a_from, float a_to, int a_segments, ImU32 a_inner, ImU32 a_rim) noexcept
		{
			const ImVec2 uv = a_dl->_Data->TexUvWhitePixel;
			a_dl->PrimReserve(a_segments * 3, a_segments + 2);
			const auto first = static_cast<ImDrawIdx>(a_dl->_VtxCurrentIdx);
			a_dl->PrimWriteVtx(a_centre, uv, a_inner);
			for (int i = 0; i <= a_segments; ++i) {
				const float angle = a_from + (a_to - a_from) * static_cast<float>(i) / static_cast<float>(a_segments);
				a_dl->PrimWriteVtx(ImVec2(a_centre.x + std::cos(angle) * a_radius, a_centre.y + std::sin(angle) * a_radius), uv, a_rim);
			}
			for (int i = 0; i < a_segments; ++i) {
				a_dl->PrimWriteIdx(first);
				a_dl->PrimWriteIdx(static_cast<ImDrawIdx>(first + 1 + i));
				a_dl->PrimWriteIdx(static_cast<ImDrawIdx>(first + 2 + i));
			}
		}

		constexpr float kTurn = 6.2831853f;

		// ImGui adds up fractional advances, which leaves most characters between two pixels. Each is moved to the nearest
		// one, so it stays crisp while the spacing remains even over the line.
		void Glyphs(ImDrawList* a_dl, ImFont* a_font, float a_size, const ImVec2& a_pos, ImU32 a_col, const char* a_begin, const char* a_end) noexcept
		{
			const int first = a_dl->VtxBuffer.Size;
			a_dl->AddText(a_font, a_size, ImVec2(Snap(a_pos.x), Snap(a_pos.y)), a_col, a_begin, a_end);
			for (int i = first; i + 3 < a_dl->VtxBuffer.Size; i += 4) {
				const float shift = Snap(a_dl->VtxBuffer[i].pos.x) - a_dl->VtxBuffer[i].pos.x;
				for (int corner = i; corner < i + 4; ++corner)
					a_dl->VtxBuffer[corner].pos.x += shift;
			}
		}
	}

	void SetPaintContext(const Context& a_ctx) noexcept { g_ctx = a_ctx; }

	const Context& GetFrameContext() noexcept { return g_ctx; }

	float Snap(float a_value) noexcept { return std::floor(a_value + 0.5f); }

	float Hair() noexcept { return (std::max)(1.0f, std::floor(g_ctx.metrics.scale + 0.25f)); }

	float Smooth(float a_t) noexcept
	{
		const float t = std::clamp(a_t, 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	}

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
		const char* begin = a_text.data();
		const char* end = begin + a_text.size();
		if (a_maxWidth <= 0.0f || Measure(a_font, a_size, a_text).x <= a_maxWidth) {
			Glyphs(a_dl, a_font, a_size, a_pos, col, begin, end);
			return;
		}
		constexpr std::string_view kDots = "…";
		const float room = a_maxWidth - Measure(a_font, a_size, kDots).x;
		const char* cut = begin;
		const float used = a_font->CalcTextSizeA(a_size, (std::max)(room, 1.0f), 0.0f, begin, end, &cut).x;
		Glyphs(a_dl, a_font, a_size, a_pos, col, begin, cut);
		Glyphs(a_dl, a_font, a_size, ImVec2(a_pos.x + used, a_pos.y), col, kDots.data(), kDots.data() + kDots.size());
	}

	float Paragraph(ImDrawList* a_dl, float a_size, const ImVec2& a_pos, ImU32 a_col, std::string_view a_text, float a_width) noexcept
	{
		auto* font = g_ctx.sans;
		if (!font || a_text.empty())
			return 0.0f;
		auto* glyphs = font->GetFontBaked(a_size);
		const float scale = a_size / glyphs->Size;
		const float pitch = Snap(a_size * 1.6f);
		const char* const end = a_text.data() + a_text.size();
		const char* line = a_text.data();
		const char* cut = nullptr;
		float height = 0.0f;
		const auto finish = [&](const char* a_end) {
			if (a_dl && a_end > line)
				Glyphs(a_dl, font, a_size, ImVec2(a_pos.x, a_pos.y + height), a_col, line, a_end);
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

	float Tracked(ImDrawList* a_dl, ImFont* a_font, float a_size, const ImVec2& a_pos, const ImVec4& a_col, std::string_view a_text, float a_tracking) noexcept
	{
		if (!a_font || a_text.empty())
			return 0.0f;
		auto* glyphs = a_font->GetFontBaked(a_size);
		const float scale = a_size / glyphs->Size;
		const ImU32 col = ToU32(a_col);
		float x = 0.0f;
		ForEachCharacter(a_text, [&](const char* a_begin, const char* a_end, unsigned int a_code) {
			if (a_dl && a_code != ' ')
				Glyphs(a_dl, a_font, a_size, ImVec2(a_pos.x + x, a_pos.y), col, a_begin, a_end);
			x += glyphs->GetCharAdvance(static_cast<ImWchar>(a_code)) * scale + a_tracking * a_size;
		});
		return x - a_tracking * a_size;
	}

	float TrackedCapitals(ImDrawList* a_dl, float a_size, const ImVec2& a_pos, const ImVec4& a_col, std::string_view a_text, float a_tracking) noexcept
	{
		std::array<char, 96> capitals{};
		const auto count = (std::min)(a_text.size(), capitals.size());
		std::transform(a_text.begin(), a_text.begin() + static_cast<std::ptrdiff_t>(count), capitals.begin(), [](char a_c) { return a_c >= 'a' && a_c <= 'z' ? static_cast<char>(a_c - 32) : a_c; });
		return Tracked(a_dl, g_ctx.digits, a_size, a_pos, a_col, { capitals.data(), count }, a_tracking);
	}

	// ---- light and lines ----

	void Fill(ImDrawList* a_dl, float a_x0, float a_y0, float a_x1, float a_y1, ImU32 a_col) noexcept
	{
		a_dl->AddRectFilled(ImVec2(Snap(a_x0), Snap(a_y0)), ImVec2(Snap(a_x1), Snap(a_y1)), a_col);
	}

	void Frame(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, ImU32 a_col, float a_thickness) noexcept
	{
		const float t = a_thickness > 0.0f ? (std::max)(Snap(a_thickness), 1.0f) : Hair();
		const float x0 = Snap(a_min.x), y0 = Snap(a_min.y), x1 = Snap(a_max.x), y1 = Snap(a_max.y);
		a_dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y0 + t), a_col);
		a_dl->AddRectFilled(ImVec2(x0, y1 - t), ImVec2(x1, y1), a_col);
		a_dl->AddRectFilled(ImVec2(x0, y0 + t), ImVec2(x0 + t, y1 - t), a_col);
		a_dl->AddRectFilled(ImVec2(x1 - t, y0 + t), ImVec2(x1, y1 - t), a_col);
	}

	void Ray(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, const ImVec4& a_col, float a_alpha) noexcept
	{
		const ImU32 lit = ToU32(a_col, a_alpha), clear = lit & ~IM_COL32_A_MASK;
		a_dl->AddRectFilledMultiColor(ImVec2(Snap(a_min.x), Snap(a_min.y)), ImVec2(Snap(a_max.x), Snap(a_max.y)), lit, clear, clear, lit);
	}

	void Rise(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, const ImVec4& a_col, float a_alpha) noexcept
	{
		const ImU32 lit = ToU32(a_col, a_alpha), clear = lit & ~IM_COL32_A_MASK;
		a_dl->AddRectFilledMultiColor(ImVec2(Snap(a_min.x), Snap(a_min.y)), ImVec2(Snap(a_max.x), Snap(a_max.y)), clear, clear, lit, lit);
	}

	void Glow(ImDrawList* a_dl, const ImVec2& a_centre, float a_radius, const ImVec4& a_col, float a_alpha) noexcept
	{
		// Two fans make the falloff round instead of a cone.
		const ImU32 rim = ToU32(a_col, 0.0f);
		Fan(a_dl, a_centre, a_radius, 0.0f, kTurn, 28, ToU32(a_col, a_alpha * 0.45f), rim);
		Fan(a_dl, a_centre, a_radius * 0.55f, 0.0f, kTurn, 20, ToU32(a_col, a_alpha * 0.55f), rim);
	}

	void Halo(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, float a_spread, const ImVec4& a_col, float a_alpha) noexcept
	{
		const ImU32 dark = ToU32(a_col, a_alpha), clear = dark & ~IM_COL32_A_MASK;
		const float s = a_spread;
		a_dl->AddRectFilledMultiColor(ImVec2(a_min.x, a_min.y - s), ImVec2(a_max.x, a_min.y), clear, clear, dark, dark);
		a_dl->AddRectFilledMultiColor(ImVec2(a_min.x, a_max.y), ImVec2(a_max.x, a_max.y + s), dark, dark, clear, clear);
		a_dl->AddRectFilledMultiColor(ImVec2(a_min.x - s, a_min.y), ImVec2(a_min.x, a_max.y), clear, dark, dark, clear);
		a_dl->AddRectFilledMultiColor(ImVec2(a_max.x, a_min.y), ImVec2(a_max.x + s, a_max.y), dark, clear, clear, dark);
		Fan(a_dl, a_min, s, kTurn * 0.5f, kTurn * 0.75f, 8, dark, clear);
		Fan(a_dl, ImVec2(a_max.x, a_min.y), s, kTurn * 0.75f, kTurn, 8, dark, clear);
		Fan(a_dl, a_max, s, 0.0f, kTurn * 0.25f, 8, dark, clear);
		Fan(a_dl, ImVec2(a_min.x, a_max.y), s, kTurn * 0.25f, kTurn * 0.5f, 8, dark, clear);
	}

	void Stroke(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, const ImVec4& a_col, float a_alpha) noexcept
	{
		if (a_alpha <= 0.004f || a_max.x <= a_min.x || a_max.y <= a_min.y)
			return;
		const ImVec2 lo(Snap(a_min.x), Snap(a_min.y)), hi((std::max)(Snap(a_max.x), lo.x + 1.0f), (std::max)(Snap(a_max.y), lo.y + 1.0f));
		// Two layers of glow, a tight one in a wide one, fall off without an edge.
		const bool upright = hi.y - lo.y >= hi.x - lo.x;
		for (const auto& [reach, strength] : { std::pair{ 11.0f, 0.11f }, std::pair{ 4.0f, 0.20f } }) {
			const float spread = reach * g_ctx.metrics.scale;
			const ImU32 lit = ToU32(a_col, a_alpha * strength), clear = lit & ~IM_COL32_A_MASK;
			if (upright) {
				a_dl->AddRectFilledMultiColor(ImVec2(lo.x - spread, lo.y), ImVec2(lo.x, hi.y), clear, lit, lit, clear);
				a_dl->AddRectFilledMultiColor(ImVec2(hi.x, lo.y), ImVec2(hi.x + spread, hi.y), lit, clear, clear, lit);
			} else {
				a_dl->AddRectFilledMultiColor(ImVec2(lo.x, lo.y - spread), ImVec2(hi.x, lo.y), clear, clear, lit, lit);
				a_dl->AddRectFilledMultiColor(ImVec2(lo.x, hi.y), ImVec2(hi.x, hi.y + spread * 0.6f), lit, lit, clear, clear);
			}
		}
		a_dl->AddRectFilled(lo, hi, ToU32(a_col, a_alpha));
	}

	void Lamp(ImDrawList* a_dl, const ImVec2& a_centre, float a_on, float a_hover, float a_size) noexcept
	{
		const float s = g_ctx.metrics.scale * a_size;
		// It swells for a moment while it lights up or goes out.
		const float swell = 4.0f * a_on * (1.0f - a_on);
		const float half = (4.7f + 0.5f * a_hover + 1.3f * swell) * s;
		const ImVec2 centre(Snap(a_centre.x * 2.0f) * 0.5f, Snap(a_centre.y * 2.0f) * 0.5f);
		const ImVec2 points[4]{
			ImVec2(centre.x, centre.y - half),
			ImVec2(centre.x + half, centre.y),
			ImVec2(centre.x, centre.y + half),
			ImVec2(centre.x - half, centre.y),
		};
		if (a_on < 0.99f)
			a_dl->AddPolyline(points, 4, ToU32(Palette::TextBody, (0.42f + 0.36f * a_hover) * (1.0f - a_on)), ImDrawFlags_Closed, 1.1f * s);
		if (a_on > 0.01f) {
			Glow(a_dl, centre, 12.0f * s, Palette::Amber, (0.46f + 0.22f * a_hover + 0.35f * swell) * a_on);
			a_dl->AddConvexPolyFilled(points, 4, ToU32(theme::LerpColor(Palette::Amber, Palette::Bright, 0.12f + 0.20f * a_hover), a_on));
		}
	}

	void Chevron(ImDrawList* a_dl, const ImVec2& a_centre, float a_size, float a_turn, ImU32 a_col) noexcept
	{
		const float angle = a_turn * kTurn;
		const float c = std::cos(angle);
		const float s = std::sin(angle);
		const auto at = [&](float a_x, float a_y) {
			return ImVec2(a_centre.x + a_x * c - a_y * s, a_centre.y + a_x * s + a_y * c);
		};
		const ImVec2 points[3]{ at(-a_size * 0.5f, -a_size), at(a_size * 0.5f, 0.0f), at(-a_size * 0.5f, a_size) };
		a_dl->AddPolyline(points, 3, a_col, ImDrawFlags_None, 1.25f * g_ctx.metrics.scale);
	}

	// ---- surfaces ----

	void DrawPanelBackdrop(ImDrawList* a_dl, bool a_right) noexcept
	{
		if (g_ctx.backdrop)
			g_ctx.backdrop->DrawEdge(a_dl, a_right ? Backdrop::Edge::kRight : Backdrop::Edge::kLeft, g_ctx.metrics.PanelWidth(), g_ctx.metrics.scale, g_ctx.depth, 1.0f);
	}

	void DrawBottomBackdrop(ImDrawList* a_dl, float a_height) noexcept
	{
		if (g_ctx.backdrop)
			g_ctx.backdrop->DrawEdge(a_dl, Backdrop::Edge::kBottom, a_height, g_ctx.metrics.scale, g_ctx.depth, 1.0f);
	}

	void Plate(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, float a_tint, float a_alpha) noexcept
	{
		if (!a_dl || !g_ctx.backdrop || a_alpha <= 0.0f)
			return;
		const ImVec2 lo(Snap(a_min.x), Snap(a_min.y)), hi(Snap(a_max.x), Snap(a_max.y));
		g_ctx.backdrop->DrawPlate(a_dl, lo, hi, g_ctx.metrics.scale, a_tint, a_alpha);
		// Light from above: the plate's upper edge catches more of it.
		Frame(a_dl, lo, hi, ToU32(Palette::LineStrong, 0.75f * a_alpha));
		Fill(a_dl, lo.x, lo.y, hi.x, lo.y + Hair(), ToU32(Palette::LineStrong, 0.75f * a_alpha));
	}
}
