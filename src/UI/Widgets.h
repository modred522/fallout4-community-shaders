#pragma once

#include "UI/Theme.h"

#include <d3d11.h>
#include <imgui.h>

#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>

namespace cs::ui::widgets
{
	struct Context
	{
		theme::Metrics metrics{};
		ImFont* regularFont{};
		ImFont* titleFont{};
		ID3D11ShaderResourceView* blurSRV{};
		ImVec2 displaySize{};
		float backdrop = 1.0f;
		bool isChinese = false;
		bool fadeOnDrag = true;
		float deltaTime = 1.0f / 60.0f;
	};

	void SetFrameContext(const Context& a_ctx) noexcept;
	[[nodiscard]] const Context& GetFrameContext() noexcept;

	// Smooth exponential interpolation keyed by ImGuiID.
	[[nodiscard]] float Animate(ImGuiID a_id, float a_target, float a_speed = 14.0f) noexcept;

	// 0 while the panel is fully shown, 1 while a slider drag hides everything but its own row.
	[[nodiscard]] float DragFade() noexcept;

	// ---- text ----
	[[nodiscard]] ImVec2 Measure(ImFont* a_font, float a_size, std::string_view a_text) noexcept;
	void Text(ImDrawList* a_dl, ImFont* a_font, float a_size, const ImVec2& a_pos, const ImVec4& a_col, std::string_view a_text, float a_maxWidth = 0.0f) noexcept;
	// Text over several lines, broken where Chinese and English allow it. Returns the height; draws nothing without a
	// draw list.
	float Paragraph(ImDrawList* a_dl, float a_size, const ImVec2& a_pos, ImU32 a_col, std::string_view a_text, float a_width) noexcept;
	// Small capitals with letter spacing; returns the drawn width.
	float TrackedText(ImDrawList* a_dl, float a_size, const ImVec2& a_pos, const ImVec4& a_col, std::string_view a_text, float a_tracking) noexcept;

	// ---- surfaces ----
	// The panel's frosted, darkened strip at the left or right screen edge, fading out at its inner edge.
	void DrawPanelBackdrop(ImDrawList* a_dl, bool a_right, float a_solidWidth, float a_fadeWidth) noexcept;
	void DrawBottomBackdrop(ImDrawList* a_dl, float a_solidHeight, float a_fadeHeight) noexcept;
	// Small sharp-edged frosted badge (HUD, split labels, toasts).
	void DrawGlassPanel(
		ImDrawList* a_dl,
		const ImVec2& a_min,
		const ImVec2& a_max,
		float a_opacity = 0.62f,
		bool a_goldBorder = false,
		float a_alpha = 1.0f) noexcept;

	// ---- the description strip ----
	// Rows report themselves while hovered; the panel shows the latest at a fixed place, so no tooltip covers a neighbour.
	struct HoverInfo
	{
		std::string title;
		std::string text;
		std::string meta;
		bool warn = false;
	};
	void ReportHover(std::string_view a_title, std::string_view a_text, std::string_view a_meta = {}, bool a_warn = false);
	[[nodiscard]] const HoverInfo* CurrentHover() noexcept;
	// Describes the last submitted item while it is hovered.
	void DescribeItem(std::string_view a_title, std::string_view a_text);
	// A tooltip at the cursor, for items that have no description strip (the bottom gallery).
	void HoverTip(const char* a_text) noexcept;

	// ---- structure ----
	void SectionHeader(const char* a_title) noexcept;
	// Returns true while expanded; the state is kept per id.
	[[nodiscard]] bool CollapsibleSection(const char* a_id, const char* a_title, bool a_defaultOpen = false) noexcept;
	void OpenSection(const char* a_id) noexcept;
	void Note(std::string_view a_text, bool a_warn = false) noexcept;

	struct ModuleHeaderResult
	{
		bool toggled = false;
		bool reset = false;
	};
	// A module's name with its switch at the control edge; a_enabled is null for modules without one. a_page sets the
	// name at the size of a page title.
	[[nodiscard]] ModuleHeaderResult ModuleHeader(
		const char* a_id,
		std::string_view a_name,
		std::string_view a_tag,
		std::string_view a_description,
		bool* a_enabled,
		bool a_canReset,
		bool a_page = false) noexcept;

	// The current scrolling window's handle in its right gutter, and the fade of its content at the edges; call it last
	// in the window.
	void ScrollHandle() noexcept;

	// ---- setting rows: one height, controls on one right edge ----
	struct RowText
	{
		const char* id = "";
		std::string_view label;
		std::string_view tip;
		// The default and range line of the description strip.
		std::string_view meta;
		bool modified = false;
		bool resettable = false;
	};

	struct RowOutcome
	{
		bool changed = false;
		bool completed = false;
		bool reset = false;
	};

	[[nodiscard]] RowOutcome ToggleRow(const RowText& a_row, bool& a_value) noexcept;

	struct SliderSpec
	{
		float min = 0.0f;
		float max = 1.0f;
		const char* format = "%.2f";
		// NaN draws no default notch.
		float defaultValue = std::numeric_limits<float>::quiet_NaN();
		bool logarithmic = false;
		bool integer = false;
		// Replaces the formatted number, and turns typed entry off.
		const char* display = nullptr;
		// Settings of the panel itself stay visible while dragged.
		bool keepPanel = false;
	};
	[[nodiscard]] RowOutcome SliderRow(const RowText& a_row, float& a_value, const SliderSpec& a_spec) noexcept;

	// Segments when the options fit, a dropdown otherwise.
	[[nodiscard]] RowOutcome ChoiceRow(const RowText& a_row, std::span<const char* const> a_options, int& a_selected) noexcept;

	struct ChannelSpec
	{
		std::string_view name;
		float min = 0.0f;
		float max = 1.0f;
		float defaultValue = 0.0f;
	};
	// One row for a colour or a three-part value: drag a cell, or click it and type.
	[[nodiscard]] RowOutcome ChannelRow(const RowText& a_row, std::span<float> a_values, std::span<const ChannelSpec> a_channels, const char* a_format, bool a_swatch) noexcept;

	[[nodiscard]] RowOutcome TextRow(const RowText& a_row, std::string& a_value) noexcept;

	// ---- controls ----
	// Full-width equal segments (filters, quality tiers).
	[[nodiscard]] bool SegmentedBar(const char* a_id, std::span<const char* const> a_labels, int& a_selected, float a_height = 0.0f) noexcept;
	[[nodiscard]] bool Button(const char* a_id, std::string_view a_label, bool a_primary = false, const ImVec2& a_size = ImVec2(0.0f, 0.0f)) noexcept;
	[[nodiscard]] bool Link(const char* a_id, std::string_view a_label, bool a_active = false, float a_fontSize = 0.0f) noexcept;
	// Asks for a second click within three seconds before it returns true.
	[[nodiscard]] bool ConfirmLink(const char* a_id, std::string_view a_label, std::string_view a_confirm, float a_fontSize = 0.0f) noexcept;
	// A width of 0 fills the line.
	[[nodiscard]] bool SearchInput(const char* a_id, const char* a_placeholder, char* a_buf, std::size_t a_bufSize, float a_width = 0.0f, bool a_focus = false) noexcept;
	// Returns true when Enter confirms the text.
	[[nodiscard]] bool NameInput(const char* a_id, const char* a_placeholder, char* a_buf, std::size_t a_bufSize, float a_width = 0.0f, bool a_focus = false) noexcept;
	void DrawSwitch(ImDrawList* a_dl, const ImVec2& a_rightCentre, float a_on, float a_hover, float a_size = 1.0f) noexcept;

	// A navigation entry; a_badge (a count) sits at the right edge.
	// a_fit squeezes the rows of a list that is taller than its place.
	[[nodiscard]] bool NavItem(const char* a_id, std::string_view a_label, bool a_selected, std::string_view a_badge = {}, float a_fit = 1.0f) noexcept;
	void NavGroup(std::string_view a_label, float a_fit = 1.0f) noexcept;

	// Style preview with its caption below.
	struct StyleTile
	{
		const char* id = "";
		std::string_view title;
		std::string_view tag;
		ID3D11ShaderResourceView* srv{};
		// Shown on the plate of a style without a picture.
		std::string_view blank;
		ImVec2 uv0{ 0.0f, 0.0f };
		ImVec2 uv1{ 1.0f, 1.0f };
		ImVec2 size{};
		bool selected = false;
		float lift = 0.0f;
	};
	[[nodiscard]] bool StyleCard(const StyleTile& a_tile) noexcept;
	// The style in use as a wide still; returns -1 or 1 for the arrows and 2 for the picture.
	[[nodiscard]] int StyleBanner(const StyleTile& a_tile) noexcept;

	// Compact inline slider for the bottom gallery.
	[[nodiscard]] RowOutcome InlineSlider(const char* a_id, const char* a_label, float& a_value, float a_min, float a_max, const char* a_format, float a_totalWidth) noexcept;

	// Interactive full-height live split-screen divider and its labels.
	[[nodiscard]] bool DrawSplitScreenDivider(float& a_position01, const char* a_leftLabel, const char* a_rightLabel, bool a_interactive, float a_labelMinX, float a_labelMaxX) noexcept;
}
