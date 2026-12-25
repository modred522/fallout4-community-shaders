#pragma once

#include <span>
#include <string>
#include <string_view>

namespace cs::ui::native_i18n
{
	struct ResolvedText
	{
		std::string label;
		std::string tip;
	};

	// The setting's key behind a row's widget id ("##nf_CloudSteps" -> "CloudSteps").
	[[nodiscard]] std::string_view FieldKey(std::string_view a_id) noexcept;

	// A setting's label and description in one language; the caller's strings when the table has none. Settings of
	// two modules that share a key are listed as "Module/Key".
	[[nodiscard]] ResolvedText ResolveField(
		std::string_view a_feature,
		std::string_view a_id,
		std::string_view a_fallbackLabel,
		std::string_view a_fallbackHelp,
		bool a_zh) noexcept;

	// Resolves a section heading by its stable section ID or raw English title.
	[[nodiscard]] std::string ResolveSection(
		std::string_view a_id,
		std::string_view a_fallbackTitle,
		bool a_zh) noexcept;

	// Resolves a dropdown / choice option string (returns a_option.data() if no explicit translation needed).
	[[nodiscard]] std::string ResolveChoice(std::string_view a_option, bool a_zh) noexcept;

	// The names of a number that stands for a list of modes, from its lowest value up; empty for plain numbers.
	[[nodiscard]] std::span<const char* const> NumberNames(std::string_view a_feature, std::string_view a_id, bool a_zh) noexcept;

	// Resolves action button labels & inline status notes.
	[[nodiscard]] std::string ResolveMisc(std::string_view a_text, bool a_zh) noexcept;
}
