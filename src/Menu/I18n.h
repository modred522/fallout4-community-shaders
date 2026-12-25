#pragma once

#include <string>
#include <string_view>

namespace cs::i18n
{
	inline constexpr std::string_view kLangAuto = "auto";
	inline constexpr std::string_view kLangZhCN = "zh_CN";
	inline constexpr std::string_view kLangEn = "en";

	// Initialize localization from saved menu.language ("auto", "zh_CN", or "en").
	// Loads optional UTF-8 translation override files under Data\Interface\Translations\.
	void Initialize(std::string_view a_mode);

	// Change language mode at runtime ("auto", "zh_CN", or "en"); the interface follows on the next frame.
	void SetLanguageMode(std::string_view a_mode);

	[[nodiscard]] std::string GetLanguageMode();
	[[nodiscard]] bool IsChinese() noexcept;

	// Fast zero-allocation inline bilingual helper for UI labels, tooltips and descriptions.
	[[nodiscard]] inline const char* Tr(const char* a_en, const char* a_zh) noexcept
	{
		return IsChinese() ? a_zh : a_en;
	}

	// Lookup key in external translation table (FO4CommunityShaders_cn.txt / _en.txt),
	// falling back cleanly to the built-in English/Chinese literals when absent.
	[[nodiscard]] const char* TrKey(std::string_view a_key, const char* a_en, const char* a_zh);
}
