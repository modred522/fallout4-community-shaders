#pragma once

#include "UI/Paint.h"

#include <d3d11.h>
#include <imgui.h>

#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>

namespace cs::ui::widgets
{
	void BeginFrame(const Context& a_ctx) noexcept;

	// Smooth exponential interpolation keyed by ImGuiID.
	[[nodiscard]] float Animate(ImGuiID a_id, float a_target, float a_speed = 14.0f) noexcept;

	// 0 while the panel is fully shown, 1 while a slider drag hides everything but its own row.
	[[nodiscard]] float DragFade() noexcept;

	// ---- the description strip ----
	// Rows report themselves while hovered; the panel shows the latest at a fixed place, so no tooltip covers a neighbour.
	struct HoverInfo
	{
		std::string title;
		std::string text;
		std::string meta;
	};
	void ReportHover(std::string_view a_title, std::string_view a_text, std::string_view a_meta = {});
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
	struct ModuleHeaderText
	{
		std::string_view name;
		// Beside the name in small capitals: a page's English name, a module's technique.
		std::string_view caption;
		std::string_view description;
		// Beside the lamp instead of on and off, with what it does and its key.
		std::string_view state;
		std::string_view stateTip;
		std::string_view stateKey;
		// Softens the state label and lamp when the user's switch is still on but another module is currently handling its work.
		bool stateSubdued = false;
		float stateLampLevel = 1.0f;
	};
	// A name with its lamp at the right; a_enabled is null for modules without a switch. a_page sets it as a page title.
	[[nodiscard]] ModuleHeaderResult ModuleHeader(const char* a_id, const ModuleHeaderText& a_text, bool* a_enabled, bool a_canReset, bool a_page = false) noexcept;

	// The current scrolling window's handle in its right gutter, and the fade of its content at the edges; call it last
	// in the window.
	void ScrollHandle() noexcept;
	// The same for a window scrolled sideways, along its foot between two margins.
	void ScrollHandleAcross(float a_margin) noexcept;

	// ---- setting rows: one height, a line under each, controls on one right edge ----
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

	// The options side by side when they fit, a list otherwise.
	[[nodiscard]] RowOutcome ChoiceRow(const RowText& a_row, std::span<const char* const> a_options, int& a_selected) noexcept;

	struct ChannelSpec
	{
		std::string_view name;
		float min = 0.0f;
		float max = 1.0f;
		float defaultValue = 0.0f;
	};
	// One row for a colour or a three-part value: drag a number, or click it and type.
	[[nodiscard]] RowOutcome ChannelRow(const RowText& a_row, std::span<float> a_values, std::span<const ChannelSpec> a_channels, const char* a_format, bool a_swatch) noexcept;

	[[nodiscard]] RowOutcome TextRow(const RowText& a_row, std::string& a_value) noexcept;

	// ---- controls ----
	// Full-width equal choices (filters, quality tiers) with the accent under the one made.
	[[nodiscard]] bool SegmentedBar(const char* a_id, std::span<const char* const> a_labels, int& a_selected, float a_height = 0.0f, bool a_allowReselect = false) noexcept;
	[[nodiscard]] bool Button(const char* a_id, std::string_view a_label, bool a_primary = false, const ImVec2& a_size = ImVec2(0.0f, 0.0f)) noexcept;
	[[nodiscard]] bool Link(const char* a_id, std::string_view a_label, bool a_active = false, float a_fontSize = 0.0f) noexcept;
	// Asks for a second click within three seconds before it returns true.
	[[nodiscard]] bool ConfirmLink(const char* a_id, std::string_view a_label, std::string_view a_confirm, float a_fontSize = 0.0f) noexcept;
	// A width of 0 fills the line; a_keys shows at the right while the field is empty.
	[[nodiscard]] bool SearchInput(const char* a_id, const char* a_placeholder, char* a_buf, std::size_t a_bufSize, float a_width = 0.0f, bool a_focus = false, std::string_view a_keys = {}) noexcept;
	// Returns true when Enter confirms the text; optionally reports deactivation after editing before trailing layout Dummy.
	[[nodiscard]] bool NameInput(const char* a_id, const char* a_placeholder, char* a_buf, std::size_t a_bufSize, float a_width = 0.0f, bool a_focus = false, bool* a_deactivatedAfterEdit = nullptr) noexcept;
	// Multi-line text area styled to match the panel; returns true on Ctrl+Enter submit.
	[[nodiscard]] bool MultilineInput(const char* a_id, const char* a_placeholder, char* a_buf, std::size_t a_bufSize, float a_height, float a_width = 0.0f, bool a_focus = false) noexcept;

	// The light behind a row under the pointer, or in the accent behind the chosen one, with its mark at the left.
	void RowLight(ImDrawList* a_dl, const ImVec2& a_min, const ImVec2& a_max, float a_hover, float a_chosen = 0.0f) noexcept;
	// The lamp and what it says, ending at a_right; returns its left end. An empty text says on or off.
	float LampState(ImDrawList* a_dl, float a_right, float a_cy, bool a_value, float a_on, float a_hover, std::string_view a_text = {}) noexcept;

	// A measured value and its unit, set as on an instrument.
	struct Figure
	{
		std::string value;
		std::string_view unit;
	};
	// Returns the width; draws nothing without a draw list.
	float Figures(ImDrawList* a_dl, const ImVec2& a_pos, float a_size, std::span<const Figure> a_figures) noexcept;

	// A navigation entry; a_badge (a count) sits at the right edge.
	// a_fit squeezes the rows of a list that is taller than its place.
	[[nodiscard]] bool NavItem(const char* a_id, std::string_view a_label, bool a_selected, std::string_view a_badge, float a_height) noexcept;
	void NavGroup(std::string_view a_label, float a_height) noexcept;
	// The mark behind the open page's entry, which glides from one to the next; a_offset is from the cursor, negative for
	// none. Draw it before the entries.
	void NavMarker(float a_offset, float a_height) noexcept;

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
