#pragma once

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace cs::ui::theme
{
	// The panel's look, after the title cards and menus of film-like games: the scene goes dark and out of focus, warm
	// ivory type stands on it, hairlines give the order, and small amber lamps show what is on. Nothing sits in a box.
	struct Palette
	{
		static constexpr ImVec4 Ink{ 0.039f, 0.039f, 0.047f, 1.00f };     // #0A0A0C, what the scene sinks into
		static constexpr ImVec4 Bright{ 1.000f, 0.992f, 0.973f, 1.00f };  // #FFFDF8, titles, handles and what the pointer is on
		static constexpr ImVec4 Amber{ 0.925f, 0.667f, 0.361f, 1.00f };   // #ECAA5C, lamps, the choice made, changed values

		// Ink ramp; every step keeps at least 4.5:1 against the dark.
		static constexpr ImVec4 TextBody{ 0.965f, 0.953f, 0.925f, 0.90f };
		static constexpr ImVec4 TextSecondary{ 0.965f, 0.953f, 0.925f, 0.70f };
		static constexpr ImVec4 TextMuted{ 0.965f, 0.953f, 0.925f, 0.50f };

		static constexpr ImVec4 Line{ 0.965f, 0.953f, 0.925f, 0.075f };        // between rows
		static constexpr ImVec4 LineStrong{ 0.965f, 0.953f, 0.925f, 0.180f };  // under fields and around plates
		static constexpr ImVec4 Track{ 0.965f, 0.953f, 0.925f, 0.240f };
		static constexpr ImVec4 Beam{ 0.965f, 0.953f, 0.925f, 0.095f };  // the light on the row under the pointer

		static constexpr ImVec4 StatusOk{ 0.560f, 0.820f, 0.640f, 1.00f };
		static constexpr ImVec4 StatusWarn = Amber;
		static constexpr ImVec4 StatusErr{ 0.910f, 0.430f, 0.380f, 1.00f };
	};

	// Sizes at a 1080p base; scale carries the resolution and the user's interface size.
	struct Metrics
	{
		float scale = 1.0f;

		// The layout puts every row on a whole pixel, so rows are whole pixels high.
		[[nodiscard]] float Whole(float a_size) const noexcept { return std::floor(a_size * scale + 0.5f); }

		// A size is the size of a Chinese character.
		[[nodiscard]] float FontPage() const noexcept { return 33.0f * scale; }
		[[nodiscard]] float FontModule() const noexcept { return 20.0f * scale; }
		[[nodiscard]] float FontHeading() const noexcept { return 18.0f * scale; }
		[[nodiscard]] float FontBody() const noexcept { return 15.0f * scale; }
		[[nodiscard]] float FontNav() const noexcept { return 15.0f * scale; }
		[[nodiscard]] float FontValue() const noexcept { return 14.0f * scale; }
		[[nodiscard]] float FontDigits() const noexcept { return 14.5f * scale; }
		[[nodiscard]] float FontSmall() const noexcept { return 13.0f * scale; }
		[[nodiscard]] float FontGroup() const noexcept { return 12.0f * scale; }
		[[nodiscard]] float FontMicro() const noexcept { return 11.5f * scale; }

		// Panel columns: margin | navigation | rule | content | margin.
		[[nodiscard]] float PanelMargin() const noexcept { return 28.0f * scale; }
		[[nodiscard]] float NavWidth() const noexcept { return 152.0f * scale; }
		[[nodiscard]] float NavInset() const noexcept { return 16.0f * scale; }
		[[nodiscard]] float NavGap() const noexcept { return 38.0f * scale; }
		[[nodiscard]] float NavRow() const noexcept { return Whole(30.0f); }
		[[nodiscard]] float NavGroupRow() const noexcept { return Whole(35.0f); }
		[[nodiscard]] float ContentWidth() const noexcept { return 456.0f * scale; }
		[[nodiscard]] float PanelWidth() const noexcept { return PanelMargin() * 2.0f + NavWidth() + NavGap() + ContentWidth(); }
		// Where the dark beside the panel has thinned enough for labels over the scene.
		[[nodiscard]] float PanelReach() const noexcept { return PanelWidth() * 1.24f; }
		// Room left and right of the content column for the changed marks and the light under the pointer.
		[[nodiscard]] float Gutter() const noexcept { return 20.0f * scale; }

		[[nodiscard]] float RowHeight() const noexcept { return Whole(38.0f); }
		[[nodiscard]] float GridRow() const noexcept { return Whole(34.0f); }
		[[nodiscard]] float ControlHeight() const noexcept { return 26.0f * scale; }
		[[nodiscard]] float LabelColumn() const noexcept { return 176.0f * scale; }
		[[nodiscard]] float ValueColumn() const noexcept { return 70.0f * scale; }
	};

	// The panel's fade while a slider is dragged; every widget colour goes through ToU32.
	inline float g_alpha = 1.0f;

	struct AlphaScope
	{
		explicit AlphaScope(float a_alpha) noexcept : _previous(g_alpha) { g_alpha = a_alpha; }
		~AlphaScope() noexcept { g_alpha = _previous; }
		AlphaScope(const AlphaScope&) = delete;
		AlphaScope& operator=(const AlphaScope&) = delete;

	private:
		float _previous;
	};

	[[nodiscard]] inline ImU32 ToU32(const ImVec4& a_col, float a_alphaMul = 1.0f) noexcept
	{
		return ImGui::ColorConvertFloat4ToU32(ImVec4(a_col.x, a_col.y, a_col.z, std::clamp(a_col.w * a_alphaMul * g_alpha, 0.0f, 1.0f)));
	}

	// Tint for images, following the panel's fade.
	[[nodiscard]] inline ImU32 ImageTint(float a_brightness = 1.0f) noexcept
	{
		return ImGui::ColorConvertFloat4ToU32(ImVec4(a_brightness, a_brightness, a_brightness, std::clamp(g_alpha, 0.0f, 1.0f)));
	}

	[[nodiscard]] inline ImVec4 LerpColor(const ImVec4& a_a, const ImVec4& a_b, float a_t) noexcept
	{
		const float t = std::clamp(a_t, 0.0f, 1.0f);
		return ImVec4(
			a_a.x + (a_b.x - a_a.x) * t,
			a_a.y + (a_b.y - a_a.y) * t,
			a_a.z + (a_b.z - a_a.z) * t,
			a_a.w + (a_b.w - a_a.w) * t);
	}

	inline void ApplyImGuiStyle(const Metrics& a_m) noexcept
	{
		auto& style = ImGui::GetStyle();
		style = ImGuiStyle{};
		style.WindowRounding = 0.0f;
		style.ChildRounding = 0.0f;
		style.FrameRounding = 0.0f;
		style.PopupRounding = 0.0f;
		style.WindowBorderSize = 0.0f;
		style.ChildBorderSize = 0.0f;
		style.PopupBorderSize = 0.0f;  // popups draw their own plate
		style.FrameBorderSize = 0.0f;
		style.WindowPadding = ImVec2(0.0f, 0.0f);
		style.FramePadding = ImVec2(10.0f * a_m.scale, 6.0f * a_m.scale);
		style.ItemSpacing = ImVec2(8.0f * a_m.scale, 0.0f);
		style.ItemInnerSpacing = ImVec2(6.0f * a_m.scale, 4.0f * a_m.scale);
		style.ScrollbarSize = 3.0f * a_m.scale;
		style.DisabledAlpha = 1.0f;  // rows dim themselves
		style.AntiAliasedLines = true;
		style.AntiAliasedFill = true;

		auto* c = style.Colors;
		constexpr ImVec4 kClear{ 0.0f, 0.0f, 0.0f, 0.0f };
		c[ImGuiCol_Text] = Palette::Bright;
		c[ImGuiCol_TextDisabled] = Palette::TextMuted;
		c[ImGuiCol_WindowBg] = kClear;
		c[ImGuiCol_ChildBg] = kClear;
		c[ImGuiCol_PopupBg] = kClear;
		c[ImGuiCol_Border] = kClear;
		c[ImGuiCol_FrameBg] = kClear;
		c[ImGuiCol_FrameBgHovered] = kClear;
		c[ImGuiCol_FrameBgActive] = kClear;
		c[ImGuiCol_InputTextCursor] = Palette::Amber;
		c[ImGuiCol_TextSelectedBg] = ImVec4(Palette::Amber.x, Palette::Amber.y, Palette::Amber.z, 0.32f);
		c[ImGuiCol_ScrollbarBg] = kClear;
		c[ImGuiCol_ScrollbarGrab] = ImVec4(1.0f, 1.0f, 1.0f, 0.16f);
		c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(1.0f, 1.0f, 1.0f, 0.38f);
		c[ImGuiCol_ScrollbarGrabActive] = Palette::Bright;
		c[ImGuiCol_NavCursor] = kClear;
	}
}
