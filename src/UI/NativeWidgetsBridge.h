#pragma once

#include <cstdint>
#include <functional>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cs::ui::search
{
	class Query;
}

// Draws the rows a feature's DrawSettings asks for. The same call also serves the search results, the list of
// changed settings and the changed count: the pass decides which rows appear.
namespace cs::ui::native
{
	enum class Pass : std::uint8_t
	{
		kPage,     // the sections a page block shows
		kPicked,   // the rows named in picked, without headings
		kMatches,  // the rows matching the search text, under a heading per section
		kChanged,  // the rows that differ from their default, under the same headings
		kCount,    // draws nothing; counts the rows that differ from their default
	};

	struct PassSpec
	{
		Pass pass = Pass::kPage;
		std::string_view feature;
		// kPage. The heading drawn just above; a first section of the same name does without its own.
		std::string_view name;
		// kPage. A home block shows every section but these, and the rows outside sections; any other block only these.
		std::span<const std::string_view> sections;
		bool home = true;
		// kPage. Opens collapsible sections by default.
		bool expanded = false;
		// kPage. Rows the page shows in another form.
		std::span<const std::string_view> hidden;
		// kPicked. The rows shown, by setting name.
		std::span<const std::string_view> picked;
		// kMatches. The query, and the module's folded names.
		const search::Query* query = nullptr;
		std::string_view context;
		// kMatches, kChanged. Draws the heading before a section's first row.
		std::function<void(std::string_view a_sectionId, std::string_view a_title)> heading;
		// Counts the rows shown, or for kCount the changed rows.
		int* rows = nullptr;
	};

	[[nodiscard]] bool IsDrawing() noexcept;

	class DrawScope
	{
	public:
		DrawScope();
		explicit DrawScope(const PassSpec& a_spec);
		~DrawScope();
		DrawScope(const DrawScope&) = delete;
		DrawScope& operator=(const DrawScope&) = delete;

	private:
		struct Saved;
		Saved* _saved;
	};

	// Scrolls to a section the next time its page draws, and opens it.
	void JumpTo(std::string_view a_feature, std::string_view a_sectionId);

	// Dims the rows inside and ignores input to them.
	struct DisabledScope
	{
		explicit DisabledScope(bool a_disabled) noexcept;
		~DisabledScope() noexcept;
		DisabledScope(const DisabledScope&) = delete;
		DisabledScope& operator=(const DisabledScope&) = delete;

	private:
		bool _active{};
	};

	// Strips developer hints like "(0 Perf, 1 High, 2 Ultra)" from a label; the description keeps the full text.
	[[nodiscard]] std::string CleanShortLabel(std::string_view a_raw) noexcept;

	// Return whether the caller draws the section's rows; each call pairs with EndSection.
	[[nodiscard]] bool BeginSection(const char* a_id, const char* a_title) noexcept;
	[[nodiscard]] bool BeginCollapsibleSection(const char* a_id, const char* a_title, bool a_defaultOpen) noexcept;
	void EndSection() noexcept;

	void DrawTooltip(const char* a_text) noexcept;
	void DrawNote(std::string_view a_text, bool a_warn = false) noexcept;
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
		bool a_default,
		bool a_hasReset,
		bool a_nextLaunch = false) noexcept;

	[[nodiscard]] FieldState DrawFloatField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		float& a_value,
		float a_default,
		float a_min,
		float a_max,
		float a_scale,
		const char* a_format,
		bool a_hasReset,
		bool a_logarithmic = false,
		bool a_nextLaunch = false) noexcept;

	[[nodiscard]] FieldState DrawIntField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		int& a_value,
		int a_default,
		int a_min,
		int a_max,
		const char* a_format,
		bool a_hasReset,
		bool a_nextLaunch = false) noexcept;

	// One part of a colour or a three-part value.
	struct Channel
	{
		const char* nameEn = "";
		const char* nameZh = "";
		float min = 0.0f;
		float max = 1.0f;
	};

	[[nodiscard]] FieldState DrawChannelField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		std::span<float> a_values,
		std::span<const float> a_defaults,
		std::span<const Channel> a_channels,
		const char* a_format,
		bool a_swatch,
		bool a_nextLaunch = false) noexcept;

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
		bool a_hasReset,
		int a_default = -1,
		bool a_nextLaunch = false) noexcept;
}
