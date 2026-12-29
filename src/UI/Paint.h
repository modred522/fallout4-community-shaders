#pragma once

#include "UI/Backdrop.h"
#include "UI/Theme.h"

#include <imgui.h>

#include <string_view>

// The strokes the panel is drawn with; Widgets.h builds the controls from them.
namespace cs::ui::widgets
{
	struct Context
	{
		theme::Metrics metrics{};
		ImFont* sans{};
		ImFont* serif{};
		// DIN figures and small capitals.
		ImFont* digits{};
		const Backdrop* backdrop{};
		ImVec2 displaySize{};
		// The user's background setting.
		float depth = 1.0f;
		bool isChinese = false;
		bool fadeOnDrag = true;
		float deltaTime = 1.0f / 60.0f;
	};

	void SetPaintContext(const Context& a_ctx) noexcept;
	[[nodiscard]] const Context& GetFrameContext() noexcept;

	[[nodiscard]] float Snap(float a_value) noexcept;
	// The thinnest line that stays crisp at this size.
	[[nodiscard]] float Hair() noexcept;
	[[nodiscard]] float Smooth(float a_t) noexcept;

	// ---- text ----
	[[nodiscard]] ImVec2 Measure(ImFont* a_font, float a_size, std::string_view a_text) noexcept;
	void Text(ImDrawList* a_dl, ImFont* a_font, float a_size, const ImVec2& a_pos, const ImVec4& a_col, std::string_view a_text, float a_maxWidth = 0.0f) noexcept;
	// Text over several lines, broken where Chinese and English allow it. Returns the height; draws nothing without a
	// draw list.
	float Paragraph(ImDrawList* a_dl, float a_size, const ImVec2& a_pos, ImU32 a_col, std::string_view a_text, float a_width) noexcept;
	// Text with wide letter spacing, in shares of its size. Returns the width; draws nothing without a draw list.
	float Tracked(ImDrawList* a_dl, ImFont* a_font, float a_size, const ImVec2& a_pos, const ImVec4& a_col, std::string_view a_text, float a_tracking) noexcept;
	// The same in capitals, for the Latin line beside a Chinese title.
	float TrackedCapitals(ImDrawList* a_dl, float a_size, const ImVec2& a_pos, const ImVec4& a_col, std::string_view a_text, float a_tracking) noexcept;

	// ---- light and lines ----
	void Fill(ImDrawList* a_dl, float a_x0, float a_y0, float a_x1, float a_y1, ImU32 a_col) noexcept;
	void Frame(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, ImU32 a_col, float a_thickness = 0.0f) noexcept;
	// Light that runs out to the right, and light that rises from below.
	void Ray(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, const ImVec4& a_col, float a_alpha = 1.0f) noexcept;
	void Rise(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, const ImVec4& a_col, float a_alpha = 1.0f) noexcept;
	void Glow(ImDrawList* a_dl, const ImVec2& a_centre, float a_radius, const ImVec4& a_col, float a_alpha) noexcept;
	// Light, or in black a shadow, around a rectangle.
	void Halo(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, float a_spread, const ImVec4& a_col, float a_alpha) noexcept;
	// An upright or level stroke of the accent with its glow: the mark of the chosen one.
	void Stroke(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, const ImVec4& a_col, float a_alpha) noexcept;
	// The small diamond that burns while something is on.
	void Lamp(ImDrawList* a_dl, const ImVec2& a_centre, float a_on, float a_hover = 0.0f, float a_size = 1.0f) noexcept;
	// Points right at 0 turns and down at a quarter turn.
	void Chevron(ImDrawList* a_dl, const ImVec2& a_centre, float a_size, float a_turn, ImU32 a_col) noexcept;

	// ---- surfaces ----
	void DrawPanelBackdrop(ImDrawList* a_dl, bool a_right) noexcept;
	void DrawBottomBackdrop(ImDrawList* a_dl, float a_height) noexcept;
	// A dark plate with a hairline edge, for what lies over the scene or over the panel.
	void Plate(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, float a_tint = 0.80f, float a_alpha = 1.0f) noexcept;
}
