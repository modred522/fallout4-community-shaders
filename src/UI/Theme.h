#pragma once

#include <imgui.h>

#include <algorithm>
#include <cstdint>

namespace cs::ui::theme
{
	// Frameless cinema panel: warm ivory ink on a frosted, darkened strip of the live scene that fades out at its inner
	// edge. Sharp corners, one accent (ivory) for state and one (gold) for "changed from default" and warnings.
	struct Palette
	{
		// Backing surfaces.
		static constexpr ImVec4 PanelInk{ 0.043f, 0.046f, 0.054f, 1.00f };      // #0B0C0E, the tint over the blurred scene
		static constexpr ImVec4 GlassBase{ 0.039f, 0.047f, 0.059f, 0.62f };     // HUD badges
		static constexpr ImVec4 GlassDeep{ 0.051f, 0.055f, 0.064f, 0.97f };     // popups
		static constexpr ImVec4 RowHover{ 0.980f, 0.976f, 0.961f, 0.055f };     // plate under the hovered row
		static constexpr ImVec4 ControlFill{ 0.980f, 0.976f, 0.961f, 0.065f };  // resting fill of framed controls
		static constexpr ImVec4 ControlOn{ 0.980f, 0.976f, 0.961f, 0.180f };    // selected segment
		static constexpr ImVec4 ControlEdge{ 0.980f, 0.976f, 0.961f, 0.200f };
		static constexpr ImVec4 ControlEdgeHi{ 0.980f, 0.976f, 0.961f, 0.480f };
		static constexpr ImVec4 TrackBg{ 0.980f, 0.976f, 0.961f, 0.240f };
		static constexpr ImVec4 Hairline{ 0.980f, 0.976f, 0.961f, 0.110f };
		static constexpr ImVec4 HairlineHi{ 0.980f, 0.976f, 0.961f, 0.240f };

		static constexpr ImVec4 Accent{ 0.980f, 0.976f, 0.961f, 1.00f };       // #FAF9F5
		static constexpr ImVec4 AccentHover{ 1.000f, 1.000f, 1.000f, 1.00f };  // #FFFFFF
		static constexpr ImVec4 GoldAccent{ 0.910f, 0.722f, 0.439f, 1.00f };   // #E8B870

		// Ink ramp; every step keeps at least 4.5:1 against the panel tint.
		static constexpr ImVec4 TextPrimary{ 0.980f, 0.976f, 0.961f, 1.00f };
		static constexpr ImVec4 TextBody{ 0.965f, 0.957f, 0.937f, 0.90f };
		static constexpr ImVec4 TextSecondary{ 0.965f, 0.957f, 0.937f, 0.70f };
		static constexpr ImVec4 TextMuted{ 0.965f, 0.957f, 0.937f, 0.54f };

		static constexpr ImVec4 StatusOk{ 0.540f, 0.840f, 0.660f, 1.00f };
		static constexpr ImVec4 StatusWarn{ 0.910f, 0.722f, 0.439f, 1.00f };
		static constexpr ImVec4 StatusErr{ 0.900f, 0.440f, 0.440f, 1.00f };
	};

	// Sizes at a 1080p base; scale carries the resolution and the user's interface size.
	struct Metrics
	{
		float scale = 1.0f;

		[[nodiscard]] float FontPage() const noexcept { return 26.0f * scale; }
		[[nodiscard]] float FontModule() const noexcept { return 17.5f * scale; }
		[[nodiscard]] float FontHeading() const noexcept { return 16.0f * scale; }
		[[nodiscard]] float FontBody() const noexcept { return 15.0f * scale; }
		[[nodiscard]] float FontNav() const noexcept { return 14.5f * scale; }
		[[nodiscard]] float FontValue() const noexcept { return 14.0f * scale; }
		[[nodiscard]] float FontSmall() const noexcept { return 13.0f * scale; }
		[[nodiscard]] float FontMicro() const noexcept { return 11.5f * scale; }

		// Panel columns: margin | navigation | gap | content | margin, then the fade into the scene.
		[[nodiscard]] float PanelMargin() const noexcept { return 28.0f * scale; }
		[[nodiscard]] float NavWidth() const noexcept { return 122.0f * scale; }
		[[nodiscard]] float NavGap() const noexcept { return 34.0f * scale; }
		[[nodiscard]] float NavRow() const noexcept { return 30.0f * scale; }
		[[nodiscard]] float NavGroupRow() const noexcept { return 34.0f * scale; }
		[[nodiscard]] float ContentWidth() const noexcept { return 440.0f * scale; }
		[[nodiscard]] float PanelWidth() const noexcept { return PanelMargin() * 2.0f + NavWidth() + NavGap() + ContentWidth(); }
		[[nodiscard]] float PanelFade() const noexcept { return 170.0f * scale; }
		// Room left and right of the content column for the changed marks and the hover plate.
		[[nodiscard]] float Gutter() const noexcept { return 20.0f * scale; }

		[[nodiscard]] float RowHeight() const noexcept { return 36.0f * scale; }
		[[nodiscard]] float ControlHeight() const noexcept { return 24.0f * scale; }
		[[nodiscard]] float LabelColumn() const noexcept { return 172.0f * scale; }
		[[nodiscard]] float ValueColumn() const noexcept { return 68.0f * scale; }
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
		style.ScrollbarRounding = 0.0f;
		style.GrabRounding = 0.0f;
		style.WindowBorderSize = 0.0f;
		style.ChildBorderSize = 0.0f;
		style.PopupBorderSize = 1.0f;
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
		c[ImGuiCol_Text] = Palette::TextPrimary;
		c[ImGuiCol_TextDisabled] = Palette::TextMuted;
		c[ImGuiCol_WindowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
		c[ImGuiCol_ChildBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
		c[ImGuiCol_PopupBg] = Palette::GlassDeep;
		c[ImGuiCol_Border] = Palette::HairlineHi;
		c[ImGuiCol_FrameBg] = ImVec4(1.0f, 1.0f, 1.0f, 0.05f);
		c[ImGuiCol_FrameBgHovered] = ImVec4(1.0f, 1.0f, 1.0f, 0.08f);
		c[ImGuiCol_FrameBgActive] = ImVec4(1.0f, 1.0f, 1.0f, 0.10f);
		c[ImGuiCol_TextSelectedBg] = ImVec4(Palette::GoldAccent.x, Palette::GoldAccent.y, Palette::GoldAccent.z, 0.34f);
		c[ImGuiCol_ScrollbarBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
		c[ImGuiCol_ScrollbarGrab] = ImVec4(1.0f, 1.0f, 1.0f, 0.16f);
		c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(1.0f, 1.0f, 1.0f, 0.38f);
		c[ImGuiCol_ScrollbarGrabActive] = Palette::TextPrimary;
		c[ImGuiCol_Separator] = Palette::Hairline;
		c[ImGuiCol_NavCursor] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
	}
}
