#include "UI/SearchText.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <unordered_map>
#include <utility>

namespace cs::ui::search
{
	namespace
	{
		// The Han to Latin transliterator of the ICU library that ships with Windows 10 1903 and later. Without it,
		// Chinese still matches as typed.
		class Pinyin
		{
		public:
			static const Pinyin& Get()
			{
				static const Pinyin instance;
				return instance;
			}

			[[nodiscard]] std::wstring Read(std::wstring a_text) const
			{
				if (!_handle)
					return {};
				auto length = static_cast<std::int32_t>(a_text.size());
				auto limit = length;
				const auto capacity = length * 8 + 16;
				a_text.resize(static_cast<std::size_t>(capacity));
				int status = 0;
				_transform(_handle, a_text.data(), &length, capacity, 0, &limit, &status);
				if (status > 0)
					return {};
				a_text.resize(static_cast<std::size_t>(length));
				return a_text;
			}

		private:
			using OpenFn = void* (*)(const wchar_t*, std::int32_t, int, const wchar_t*, std::int32_t, void*, int*);
			using TransformFn = void (*)(const void*, wchar_t*, std::int32_t*, std::int32_t, std::int32_t, std::int32_t*, int*);

			Pinyin()
			{
				const auto library = LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
				if (!library)
					return;
				const auto open = reinterpret_cast<OpenFn>(reinterpret_cast<void*>(GetProcAddress(library, "utrans_openU")));
				_transform = reinterpret_cast<TransformFn>(reinterpret_cast<void*>(GetProcAddress(library, "utrans_transUChars")));
				if (!open || !_transform)
					return;
				int status = 0;
				_handle = open(L"Han-Latin", -1, 0, nullptr, 0, nullptr, &status);
				if (status > 0)
					_handle = nullptr;
			}

			void* _handle = nullptr;
			TransformFn _transform = nullptr;
		};

		struct Reading
		{
			std::wstring_view word;
			std::wstring_view pinyin;
		};

		// Words the transliterator reads with a character's other pronunciation.
		constexpr std::array kReadings{
			Reading{ L"重建", L" chong jian " },
			Reading{ L"重复", L" chong fu " },
			Reading{ L"重置", L" chong zhi " },
			Reading{ L"重启", L" chong qi " },
			Reading{ L"重新", L" chong xin " },
			Reading{ L"调色", L" tiao se " },
			Reading{ L"调整", L" tiao zheng " },
			Reading{ L"调试", L" tiao shi " },
			Reading{ L"调节", L" tiao jie " },
			Reading{ L"调优", L" tiao you " },
			Reading{ L"微调", L" wei tiao " },
			Reading{ L"曝光", L" bao guang " },
			Reading{ L"着色", L" zhuo se " },
			Reading{ L"角色", L" jue se " },
			Reading{ L"长草", L" chang cao " },
			Reading{ L"长度", L" chang du " },
			Reading{ L"弹射", L" tan she " },
			Reading{ L"反弹", L" fan tan " },
			Reading{ L"弹性", L" tan xing " },
			Reading{ L"单薄", L" dan bao " },
			Reading{ L"薄肤", L" bao fu " },
			Reading{ L"行走", L" xing zou " },
		};

		[[nodiscard]] std::wstring Widen(std::string_view a_text)
		{
			const auto size = MultiByteToWideChar(CP_UTF8, 0, a_text.data(), static_cast<int>(a_text.size()), nullptr, 0);
			std::wstring out(static_cast<std::size_t>((std::max)(size, 0)), L'\0');
			MultiByteToWideChar(CP_UTF8, 0, a_text.data(), static_cast<int>(a_text.size()), out.data(), size);
			return out;
		}

		// A letter without its tone mark; ü reads v, as on a Chinese keyboard. Zero for anything else.
		[[nodiscard]] char BaseLetter(wchar_t a_char) noexcept
		{
			if (a_char < 0x80)
				return a_char >= L'A' && a_char <= L'Z' ? static_cast<char>(a_char - L'A' + 'a') : static_cast<char>(a_char);
			constexpr std::array<std::pair<std::wstring_view, char>, 8> kMarks{ {
				{ L"āáǎà", 'a' },
				{ L"ēéěèê", 'e' },
				{ L"īíǐì", 'i' },
				{ L"ōóǒò", 'o' },
				{ L"ūúǔù", 'u' },
				{ L"ǖǘǚǜü", 'v' },
				{ L"ńňǹ", 'n' },
				{ L"ḿ", 'm' },
			} };
			for (const auto& [letters, base] : kMarks)
				if (letters.find(a_char) != std::wstring_view::npos)
					return base;
			return 0;
		}

		[[nodiscard]] char Lower(char a_char) noexcept { return a_char >= 'A' && a_char <= 'Z' ? static_cast<char>(a_char - 'A' + 'a') : a_char; }
	}

	bool Overlap(std::string_view a_left, std::string_view a_right)
	{
		std::string left(a_left), right(a_right);
		std::ranges::transform(left, left.begin(), Lower);
		std::ranges::transform(right, right.begin(), Lower);
		return !left.empty() && !right.empty() && (left.contains(right) || right.contains(left));
	}

	const std::string& Fold(std::string_view a_text)
	{
		static std::unordered_map<std::string, std::string> cache;
		std::string key(a_text);
		if (const auto found = cache.find(key); found != cache.end())
			return found->second;

		std::string folded = key;
		std::ranges::transform(folded, folded.begin(), Lower);
		if (std::ranges::any_of(key, [](char a_char) { return static_cast<unsigned char>(a_char) >= 0xE0; })) {
			auto wide = Widen(key);
			for (const auto& reading : kReadings)
				for (auto at = wide.find(reading.word); at != std::wstring::npos; at = wide.find(reading.word, at + reading.pinyin.size()))
					wide.replace(at, reading.word.size(), reading.pinyin);
			std::string full;
			std::string initials;
			bool start = true;
			for (const auto wideChar : Pinyin::Get().Read(std::move(wide))) {
				const char letter = BaseLetter(wideChar);
				const bool word = (letter >= 'a' && letter <= 'z') || (letter >= '0' && letter <= '9');
				if (!word) {
					start = true;
					continue;
				}
				full += letter;
				if (std::exchange(start, false))
					initials += letter;
			}
			if (!full.empty())
				folded += '\n' + full + '\n' + initials;
		}
		return cache.emplace(std::move(key), std::move(folded)).first->second;
	}

	Query::Query(std::string_view a_text)
	{
		std::string word;
		for (const char c : a_text) {
			if (c != ' ' && c != '\t') {
				word += Lower(c);
			} else if (!word.empty()) {
				_words.push_back(std::move(word));
				word.clear();
			}
		}
		if (!word.empty())
			_words.push_back(std::move(word));
	}

	bool Query::Matches(std::string_view a_own, std::string_view a_context) const noexcept
	{
		bool own = false;
		for (const auto& word : _words) {
			if (a_own.find(word) != std::string_view::npos)
				own = true;
			else if (a_context.find(word) == std::string_view::npos)
				return false;
		}
		return own;
	}
}
