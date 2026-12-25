#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace cs::ui::search
{
	// Lowercase text followed by the full pinyin and the initials of any Chinese in it ("体积云" also reads
	// "tijiyun" and "tjy"). Cached per text; interface thread only.
	const std::string& Fold(std::string_view a_text);

	// Whether one name contains the other, whatever the case of their letters.
	[[nodiscard]] bool Overlap(std::string_view a_left, std::string_view a_right);

	// The words of a search box.
	class Query
	{
	public:
		Query() = default;
		explicit Query(std::string_view a_text);

		[[nodiscard]] bool Empty() const noexcept { return _words.empty(); }
		// Every word occurs in one of the folded texts, and at least one in a_own.
		[[nodiscard]] bool Matches(std::string_view a_own, std::string_view a_context = {}) const noexcept;

	private:
		std::vector<std::string> _words;
	};
}
