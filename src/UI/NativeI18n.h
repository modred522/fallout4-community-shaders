#pragma once

#include <string>
#include <string_view>

namespace cs::ui::native_i18n
{
	struct ResolvedText
	{
		std::string label;
		std::string tip;
	};

	// Resolves a schema setting field (including Float3/Color4 channel suffixes like _R/_G/_B/_Hue/_Vibrance/_Luma)
	// into concise bilingual (label, hover tooltip). Falls back gracefully to caller strings when absent.
	[[nodiscard]] ResolvedText ResolveField(
		std::string_view a_key,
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

	// Resolves a graphics module's player-facing name (e.g. "ImageBasedLighting" -> "基于图像的光照 (IBL)").
	[[nodiscard]] const char* ResolveFeatureName(
		std::string_view a_featureName,
		std::string_view a_fallback,
		bool a_zh) noexcept;

	// Resolves action button labels & inline status notes.
	[[nodiscard]] std::string ResolveMisc(std::string_view a_text, bool a_zh) noexcept;
}
