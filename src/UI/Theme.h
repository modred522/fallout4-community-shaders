#pragma once

#include <imgui.h>

#include <algorithm>
#include <cstdint>

namespace cs::ui::theme
{
	// Concept 1: Frameless Cinematic Scrim (Ghost of Tsushima x Alan Wake 2 x Leica Gallery).
	// Zero floating black boxes, zero rounded SaaS buttons, zero iOS pill toggles.
	// Pure warm ivory monochrome hierarchy floating seamlessly over an atmospheric edge scrim.
	struct Palette
	{
		// Atmospheric scrim & subtle sharp-edged utility glass (split badges, F10 HUD, popups)
		static constexpr ImVec4 ScrimDark{ 0.024f, 0.027f, 0.035f, 1.00f };     // #060709
		static constexpr ImVec4 GlassBase{ 0.039f, 0.047f, 0.059f, 0.62f };     // #0A0C0F
		static constexpr ImVec4 GlassDeep{ 0.027f, 0.031f, 0.040f, 0.90f };     // #07080A
		static constexpr ImVec4 SurfaceCard{ 1.000f, 1.000f, 1.000f, 0.045f };  // whisper-thin hover tint
		static constexpr ImVec4 SurfaceHover{ 1.000f, 1.000f, 1.000f, 0.10f };
		static constexpr ImVec4 TrackBg{ 1.000f, 1.000f, 1.000f, 0.22f };
		static constexpr ImVec4 Hairline{ 1.000f, 1.000f, 1.000f, 0.08f };
		static constexpr ImVec4 HairlineHi{ 1.000f, 1.000f, 1.000f, 0.24f };
		static constexpr ImVec4 TopSheen{ 1.000f, 1.000f, 1.000f, 0.05f };

		// Primary editorial ink: pure warm ivory (monochrome Leica luxury)
		static constexpr ImVec4 Accent{ 0.980f, 0.976f, 0.961f, 1.00f };       // #FAF9F5
		static constexpr ImVec4 AccentHover{ 1.000f, 1.000f, 1.000f, 1.00f };  // #FFFFFF
		static constexpr ImVec4 AccentSoft{ 1.000f, 1.000f, 1.000f, 0.10f };
		static constexpr ImVec4 AccentGlow{ 1.000f, 1.000f, 1.000f, 0.26f };

		// Restrained warm champagne gold (only for split-compare right badge & subtle warnings)
		static constexpr ImVec4 GoldAccent{ 0.910f, 0.722f, 0.439f, 1.00f };  // #E8B870

		// Typography hierarchy (warm ivory ramp — crisp even over bright sunlit backgrounds)
		static constexpr ImVec4 TextPrimary{ 0.980f, 0.976f, 0.961f, 1.00f };    // #FAF9F5
		static constexpr ImVec4 TextBody{ 0.949f, 0.941f, 0.918f, 0.86f };       // rgba(242,240,234,0.86)
		static constexpr ImVec4 TextSecondary{ 0.949f, 0.941f, 0.918f, 0.68f };  // rgba(242,240,234,0.68)
		static constexpr ImVec4 TextMuted{ 0.949f, 0.941f, 0.918f, 0.50f };      // rgba(242,240,234,0.50)

		// Restrained semantic tones
		static constexpr ImVec4 StatusOk{ 0.540f, 0.840f, 0.660f, 1.00f };
		static constexpr ImVec4 StatusWarn{ 0.910f, 0.722f, 0.439f, 1.00f };
		static constexpr ImVec4 StatusErr{ 0.900f, 0.440f, 0.440f, 1.00f };
	};

	struct Metrics
	{
		float scale = 1.0f;

		// Editorial typographic scale (matched 1:1 to Concept 1 prototype at 1080p base)
		[[nodiscard]] float FontNavActive() const noexcept { return 26.0f * scale; }
		[[nodiscard]] float FontNav() const noexcept { return 17.0f * scale; }
		[[nodiscard]] float FontTitle() const noexcept { return 18.0f * scale; }
		[[nodiscard]] float FontHeading() const noexcept { return 16.0f * scale; }
		[[nodiscard]] float FontBody() const noexcept { return 15.0f * scale; }
		[[nodiscard]] float FontValue() const noexcept { return 13.5f * scale; }
		[[nodiscard]] float FontSmall() const noexcept { return 12.5f * scale; }
		[[nodiscard]] float FontMicro() const noexcept { return 11.0f * scale; }

		// Frameless architectural geometry (zero rounded web boxes)
		[[nodiscard]] float ColumnLeft() const noexcept { return 76.0f * scale; }
		[[nodiscard]] float ColumnTop() const noexcept { return 58.0f * scale; }
		[[nodiscard]] float ColumnBottom() const noexcept { return 42.0f * scale; }
		[[nodiscard]] float ColumnWidth() const noexcept { return 424.0f * scale; }
		[[nodiscard]] float FocusGutter() const noexcept { return 24.0f * scale; }

		[[nodiscard]] float PadX() const noexcept { return 0.0f; }
		[[nodiscard]] float PadY() const noexcept { return 0.0f; }
		[[nodiscard]] float GapSection() const noexcept { return 26.0f * scale; }
		[[nodiscard]] float GapItem() const noexcept { return 0.0f; }
		[[nodiscard]] float RowHeight() const noexcept { return 42.0f * scale; }
		[[nodiscard]] float SliderRowHeight() const noexcept { return 44.0f * scale; }
		[[nodiscard]] float RadiusPanel() const noexcept { return 0.0f; }
		[[nodiscard]] float RadiusCard() const noexcept { return 0.0f; }
		[[nodiscard]] float RadiusPill() const noexcept { return 0.0f; }
		[[nodiscard]] float MarginOuter() const noexcept { return 26.0f * scale; }
	};

	[[nodiscard]] inline ImU32 ToU32(const ImVec4& a_col, float a_alphaMul = 1.0f) noexcept
	{
		return ImGui::ColorConvertFloat4ToU32(ImVec4(a_col.x, a_col.y, a_col.z, std::clamp(a_col.w * a_alphaMul, 0.0f, 1.0f)));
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
		style.ScrollbarRounding = 0.0f;
		style.GrabRounding = 0.0f;
		style.WindowBorderSize = 0.0f;
		style.ChildBorderSize = 0.0f;
		style.PopupBorderSize = 1.0f;
		style.FrameBorderSize = 1.0f;
		style.WindowPadding = ImVec2(0.0f, 0.0f);
		style.FramePadding = ImVec2(10.0f * a_m.scale, 6.0f * a_m.scale);
		style.ItemSpacing = ImVec2(8.0f * a_m.scale, 4.0f * a_m.scale);
		style.ItemInnerSpacing = ImVec2(6.0f * a_m.scale, 4.0f * a_m.scale);
		style.ScrollbarSize = 3.0f * a_m.scale;
		style.AntiAliasedLines = true;
		style.AntiAliasedFill = true;

		auto* c = style.Colors;
		c[ImGuiCol_Text] = Palette::TextPrimary;
		c[ImGuiCol_TextDisabled] = Palette::TextMuted;
		c[ImGuiCol_WindowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
		c[ImGuiCol_ChildBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
		c[ImGuiCol_PopupBg] = Palette::GlassDeep;
		c[ImGuiCol_Border] = Palette::HairlineHi;
		c[ImGuiCol_FrameBg] = ImVec4(1.0f, 1.0f, 1.0f, 0.05f);
		c[ImGuiCol_FrameBgHovered] = ImVec4(1.0f, 1.0f, 1.0f, 0.10f);
		c[ImGuiCol_FrameBgActive] = ImVec4(1.0f, 1.0f, 1.0f, 0.14f);
		c[ImGuiCol_Button] = ImVec4(1.0f, 1.0f, 1.0f, 0.06f);
		c[ImGuiCol_ButtonHovered] = ImVec4(1.0f, 1.0f, 1.0f, 0.14f);
		c[ImGuiCol_ButtonActive] = ImVec4(1.0f, 1.0f, 1.0f, 0.20f);
		c[ImGuiCol_Header] = ImVec4(1.0f, 1.0f, 1.0f, 0.12f);
		c[ImGuiCol_HeaderHovered] = ImVec4(1.0f, 1.0f, 1.0f, 0.18f);
		c[ImGuiCol_HeaderActive] = ImVec4(1.0f, 1.0f, 1.0f, 0.24f);
		c[ImGuiCol_ScrollbarBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
		c[ImGuiCol_ScrollbarGrab] = ImVec4(1.0f, 1.0f, 1.0f, 0.14f);
		c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(1.0f, 1.0f, 1.0f, 0.34f);
		c[ImGuiCol_ScrollbarGrabActive] = Palette::TextPrimary;
		c[ImGuiCol_CheckMark] = Palette::TextPrimary;
		c[ImGuiCol_SliderGrab] = Palette::TextPrimary;
		c[ImGuiCol_SliderGrabActive] = Palette::TextPrimary;
		c[ImGuiCol_Separator] = Palette::Hairline;
	}
}
