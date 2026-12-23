#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cs::ui::native
{
	[[nodiscard]] bool IsDrawing() noexcept;

	struct DrawScope
	{
		DrawScope() noexcept;
		~DrawScope() noexcept;
		DrawScope(const DrawScope&) = delete;
		DrawScope& operator=(const DrawScope&) = delete;

	private:
		bool _prev{};
	};

	// Native-mode disabled visual scope (gracefully dims widgets without touching DmUI).
	struct DisabledScope
	{
		explicit DisabledScope(bool a_disabled) noexcept;
		~DisabledScope() noexcept;
		DisabledScope(const DisabledScope&) = delete;
		DisabledScope& operator=(const DisabledScope&) = delete;

	private:
		bool _active{};
	};

	// Strips verbose parenthetical developer hints like "(0 Perf, 1 High, 2 Ultra)" from visible labels
	// while keeping the full original text for the subtle hover tooltip.
	[[nodiscard]] std::string CleanShortLabel(std::string_view a_raw) noexcept;

	void BeginSection(const char* a_id, const char* a_title) noexcept;
	[[nodiscard]] bool BeginCollapsibleSection(const char* a_id, const char* a_title, bool a_defaultOpen) noexcept;

	void DrawTooltip(const char* a_text) noexcept;
	void DrawNote(std::string_view a_text) noexcept;
	[[nodiscard]] bool DrawActionButton(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help = {},
		bool a_disabled = false) noexcept;

	struct FieldState
	{
		bool changed = false;
		bool completed = false;
		bool resetPressed = false;
	};

	[[nodiscard]] FieldState DrawBoolField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		bool& a_value,
		bool a_modified,
		bool a_hasReset) noexcept;

	[[nodiscard]] FieldState DrawFloatField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		float& a_value,
		float a_min,
		float a_max,
		float a_scale,
		const char* a_format,
		bool a_modified,
		bool a_hasReset,
		bool a_logarithmic = false) noexcept;

	[[nodiscard]] FieldState DrawIntField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		int& a_value,
		int a_min,
		int a_max,
		const char* a_format,
		bool a_modified,
		bool a_hasReset) noexcept;

	[[nodiscard]] FieldState DrawUIntField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		std::uint32_t& a_value,
		std::uint32_t a_min,
		std::uint32_t a_max,
		const char* a_format,
		bool a_modified,
		bool a_hasReset) noexcept;

	[[nodiscard]] FieldState DrawStringField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		std::string& a_value,
		bool a_modified,
		bool a_hasReset) noexcept;

	[[nodiscard]] FieldState DrawStringListField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		std::vector<std::string>& a_value,
		bool a_modified,
		bool a_hasReset) noexcept;

	[[nodiscard]] FieldState DrawChoiceField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		std::span<const char* const> a_options,
		int& a_selected,
		bool a_modified,
		bool a_hasReset) noexcept;
}
