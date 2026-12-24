#pragma once

#include "UI/Theme.h"

#include <d3d11.h>
#include <imgui.h>

#include <cstdint>
#include <span>
#include <string_view>

namespace cs::ui::widgets
{
	struct Context
	{
		theme::Metrics metrics{};
		ImFont* regularFont{};
		ImFont* boldFont{};
		ID3D11ShaderResourceView* blurSRV{};
		ImVec2 displaySize{};
		float scrimIntensity = 1.0f;
		bool isChinese = false;
		float deltaTime = 1.0f / 60.0f;
	};

	void SetFrameContext(const Context& a_ctx) noexcept;
	[[nodiscard]] const Context& GetFrameContext() noexcept;

	// Smooth exponential interpolation keyed by ImGuiID.
	[[nodiscard]] float Animate(ImGuiID a_id, float a_target, float a_speed = 14.0f) noexcept;

	// Concept 1 frameless atmospheric edge scrims (seamless multi-stop fade, zero visible edges).
	void DrawLeftScrim(ImDrawList* a_dl, const ImVec2& a_displaySize, float a_intensity = 1.0f) noexcept;
	void DrawRightScrim(ImDrawList* a_dl, const ImVec2& a_displaySize, float a_intensity = 1.0f) noexcept;
	void DrawBottomScrim(ImDrawList* a_dl, const ImVec2& a_displaySize, float a_intensity = 1.0f) noexcept;

	// Minimal sharp-edged translucent utility surface (used only for small HUD badges, split pills, toasts).
	void DrawGlassPanel(
		ImDrawList* a_dl,
		const ImVec2& a_min,
		const ImVec2& a_max,
		float a_rounding = 0.0f,
		float a_opacityOverride = -1.0f,
		bool a_goldBorder = false) noexcept;

	// Subtle hover-only tooltip (delayed 0.40 s so panels stay calm and noise-free).
	void HoverTip(const char* a_text) noexcept;

	// Quiet wide-tracked editorial section eyebrow (zero clutter borders).
	void SectionLabel(const char* a_title) noexcept;

	// Collapsible minimal editorial header (returns true while expanded).
	[[nodiscard]] bool CollapsibleSection(const char* a_id, const char* a_title, bool a_defaultOpen = false) noexcept;

	// Frameless editorial toggle row: left label + hover vertical light bar, right diamond pip + ON/OFF text.
	[[nodiscard]] bool ToggleRow(
		const char* a_id,
		const char* a_label,
		bool& a_value,
		const char* a_tooltip = nullptr,
		bool a_modified = false,
		bool* a_resetPressed = nullptr) noexcept;

	// Frameless horizontal cycling selector row: `画质档位    ‹  高  ›` (zero boxes).
	[[nodiscard]] bool CycleRow(
		const char* a_id,
		const char* a_label,
		std::span<const char* const> a_labels,
		int& a_selected,
		bool a_pinnedFocus = false,
		const char* a_tooltip = nullptr) noexcept;

	// Hairline precision tick slider (1px track + 1.5px ivory fill + 2x13px vertical tick needle `|`).
	struct SliderOutcome
	{
		bool changed = false;
		bool completed = false;
		bool resetPressed = false;
	};

	[[nodiscard]] SliderOutcome SliderFloatRow(
		const char* a_id,
		const char* a_label,
		float& a_value,
		float a_min,
		float a_max,
		const char* a_format = "%.2f",
		const char* a_tooltip = nullptr,
		bool a_modified = false,
		bool a_logarithmic = false,
		const char* a_valueOverride = nullptr) noexcept;

	[[nodiscard]] SliderOutcome SliderIntRow(
		const char* a_id,
		const char* a_label,
		int& a_value,
		int a_min,
		int a_max,
		const char* a_format = "%d",
		const char* a_tooltip = nullptr,
		bool a_modified = false) noexcept;

	// Frameless bottom-hairline text filter input (for Weather search; zero grey box).
	[[nodiscard]] bool FramelessSearchInput(
		const char* a_id,
		const char* a_placeholder,
		char* a_buf,
		std::size_t a_bufSize) noexcept;

	// Compact inline hairline tick slider (for bottom gallery intensity control).
	[[nodiscard]] SliderOutcome InlineTickSlider(
		const char* a_id,
		const char* a_label,
		float& a_value,
		float a_min,
		float a_max,
		const char* a_format,
		float a_totalWidth) noexcept;

	// Frameless editorial text bar (active item pure ivory + crisp bottom underline, zero pill boxes).
	[[nodiscard]] bool SegmentedBar(
		const char* a_id,
		std::span<const char* const> a_labels,
		int& a_selected,
		float a_height = 0.0f) noexcept;

	// Concept 1 main editorial navigation: active tab renders large (26px) + 24px ivory underline;
	// inactive tabs sit quietly on the same baseline at 17px.
	[[nodiscard]] bool EditorialNavTabs(
		const char* a_id,
		std::span<const char* const> a_labels,
		int& a_selected) noexcept;

	// Sharp 0px 16:9 cinema still for Overview (title bottom-left, subtle arrow hint bottom-right).
	[[nodiscard]] bool HeroStyleStill(
		const char* a_id,
		const char* a_title,
		const char* a_hint,
		ID3D11ShaderResourceView* a_srv,
		const ImVec2& a_uv0,
		const ImVec2& a_uv1,
		const ImVec2& a_size) noexcept;

	// Concept 1 elevated gallery card: sharp 0px 16:9 still with caption cleanly BELOW image.
	// Active card elevates upward and frames with a crisp 1.5px pure white border + drop shadow.
	[[nodiscard]] bool GalleryStyleCard(
		const char* a_id,
		const char* a_title,
		const char* a_tag,
		ID3D11ShaderResourceView* a_srv,
		const ImVec2& a_uv0,
		const ImVec2& a_uv1,
		bool a_selected,
		const ImVec2& a_imgSize,
		float a_elevationY,
		const char* a_tooltip = nullptr) noexcept;

	// Sharp 0px hairline editorial button (used for secondary actions / preset rows).
	[[nodiscard]] bool GlassButton(
		const char* a_id,
		const char* a_label,
		bool a_primary = false,
		const ImVec2& a_size = ImVec2(0.0f, 0.0f)) noexcept;

	// Frameless inline text action link (used in gallery top ribbon & key hints footer).
	[[nodiscard]] bool EditorialLink(
		const char* a_id,
		const char* a_label,
		bool a_active = false,
		float a_fontSize = 0.0f) noexcept;

	// Frameless choice row (`‹  Selection  ›` with sharp popup dropdown on click).
	[[nodiscard]] bool ChoiceRow(
		const char* a_id,
		const char* a_label,
		std::span<const char* const> a_labels,
		int& a_selected,
		const char* a_tooltip = nullptr,
		bool a_modified = false,
		bool* a_resetPressed = nullptr) noexcept;

	// Interactive full-height live split-screen divider & sharp frosted top labels.
	[[nodiscard]] bool DrawSplitScreenDivider(
		float& a_position01,
		const char* a_leftLabel,
		const char* a_rightLabel,
		bool a_interactive) noexcept;
}
