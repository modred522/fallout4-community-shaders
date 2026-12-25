#include "Menu/I18n.h"

#include "Log.h"
#include "Utils/CSUtil.h"

#include <ShlObj.h>
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>

namespace cs::i18n
{
	namespace
	{
		auto* L = cs::log::Get("cs.i18n");

		std::mutex g_mutex;
		std::string g_mode{ kLangAuto };
		std::atomic_bool g_isChinese{ false };
		std::unordered_map<std::string, std::string> g_enTable;
		std::unordered_map<std::string, std::string> g_zhTable;
		bool g_tablesLoaded = false;

		std::string Trim(std::string_view a_sv)
		{
			std::size_t b = 0;
			while (b < a_sv.size() && std::isspace(static_cast<unsigned char>(a_sv[b])))
				++b;
			std::size_t e = a_sv.size();
			while (e > b && std::isspace(static_cast<unsigned char>(a_sv[e - 1])))
				--e;
			return std::string(a_sv.substr(b, e - b));
		}

		std::string ReadGameIniLanguage()
		{
			PWSTR docsPath = nullptr;
			if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docsPath)) || !docsPath)
				return {};
			const std::filesystem::path base = std::filesystem::path(docsPath) / L"My Games" / L"Fallout4";
			CoTaskMemFree(docsPath);

			// Check Fallout4Custom.ini first, then Fallout4.ini.
			for (const wchar_t* fileName : { L"Fallout4Custom.ini", L"Fallout4.ini" }) {
				std::ifstream in(base / fileName);
				if (!in)
					continue;
				bool inGeneral = false;
				std::string line;
				while (std::getline(in, line)) {
					const auto trimmed = Trim(line);
					if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#')
						continue;
					if (trimmed.front() == '[' && trimmed.back() == ']') {
						const auto sec = cs::util::ToLowerAscii(Trim(std::string_view(trimmed).substr(1, trimmed.size() - 2)));
						inGeneral = (sec == "general");
						continue;
					}
					if (!inGeneral)
						continue;
					const auto eq = trimmed.find('=');
					if (eq == std::string::npos)
						continue;
					const auto key = cs::util::ToLowerAscii(Trim(std::string_view(trimmed).substr(0, eq)));
					if (key == "slanguage")
						return cs::util::ToLowerAscii(Trim(std::string_view(trimmed).substr(eq + 1)));
				}
			}
			return {};
		}

		bool DetectChineseEnvironment()
		{
			const auto iniLang = ReadGameIniLanguage();
			if (iniLang == "cn" || iniLang == "zh" || iniLang == "zhcn" || iniLang == "zhhans" ||
				iniLang == "schinese" || iniLang == "tchinese" || iniLang == "zhhant") {
				return true;
			}
			// Many Chinese Fallout 4 players keep sLanguage=en with Chinese UI mods on Chinese Windows.
			const LANGID langId = GetUserDefaultUILanguage();
			return PRIMARYLANGID(langId) == LANG_CHINESE;
		}

		void LoadTranslationFile(const std::filesystem::path& a_path, std::unordered_map<std::string, std::string>& a_out)
		{
			a_out.clear();
			std::error_code ec;
			if (!std::filesystem::is_regular_file(a_path, ec))
				return;
			std::ifstream in(a_path, std::ios::binary);
			if (!in)
				return;
			std::string line;
			bool first = true;
			while (std::getline(in, line)) {
				if (first) {
					first = false;
					if (line.size() >= 3 &&
						static_cast<unsigned char>(line[0]) == 0xEF &&
						static_cast<unsigned char>(line[1]) == 0xBB &&
						static_cast<unsigned char>(line[2]) == 0xBF) {
						line.erase(0, 3);
					}
				}
				if (!line.empty() && line.back() == '\r')
					line.pop_back();
				if (line.empty() || line[0] == '#' || line[0] == ';')
					continue;
				const auto tab = line.find('\t');
				if (tab == std::string::npos)
					continue;
				const auto key = Trim(std::string_view(line).substr(0, tab));
				const auto val = Trim(std::string_view(line).substr(tab + 1));
				if (!key.empty() && !val.empty())
					a_out.insert_or_assign(key, val);
			}
		}

		void EnsureTablesLoadedLocked()
		{
			if (g_tablesLoaded)
				return;
			g_tablesLoaded = true;
			const std::filesystem::path root = L"Data\\Interface\\Translations";
			LoadTranslationFile(root / L"FO4CommunityShaders_en.txt", g_enTable);
			LoadTranslationFile(root / L"FO4CommunityShaders_cn.txt", g_zhTable);
		}

		std::string NormalizeMode(std::string_view a_mode)
		{
			const auto low = cs::util::ToLowerAscii(a_mode);
			if (low == "zh_cn" || low == "zh" || low == "cn" || low == "chinese")
				return std::string(kLangZhCN);
			if (low == "en" || low == "en_us" || low == "english")
				return std::string(kLangEn);
			return std::string(kLangAuto);
		}
	}

	void Initialize(std::string_view a_mode)
	{
		std::scoped_lock lock(g_mutex);
		EnsureTablesLoadedLocked();
		g_mode = NormalizeMode(a_mode);
		bool zh = false;
		if (g_mode == kLangZhCN)
			zh = true;
		else if (g_mode == kLangEn)
			zh = false;
		else
			zh = DetectChineseEnvironment();
		g_isChinese.store(zh, std::memory_order_release);
		L->info("Menu localization initialized: mode='{}', active='{}' (en_keys={}, cn_keys={})",
			g_mode, zh ? "zh_CN" : "en", g_enTable.size(), g_zhTable.size());
	}

	void SetLanguageMode(std::string_view a_mode)
	{
		std::scoped_lock lock(g_mutex);
		EnsureTablesLoadedLocked();
		g_mode = NormalizeMode(a_mode);
		bool zh = false;
		if (g_mode == kLangZhCN)
			zh = true;
		else if (g_mode == kLangEn)
			zh = false;
		else
			zh = DetectChineseEnvironment();
		g_isChinese.store(zh, std::memory_order_release);
	}

	std::string GetLanguageMode()
	{
		std::scoped_lock lock(g_mutex);
		return g_mode;
	}

	bool IsChinese() noexcept
	{
		return g_isChinese.load(std::memory_order_acquire);
	}

	const char* TrKey(std::string_view a_key, const char* a_en, const char* a_zh)
	{
		const bool zh = IsChinese();
		std::scoped_lock lock(g_mutex);
		const auto& tbl = zh ? g_zhTable : g_enTable;
		if (const auto it = tbl.find(std::string(a_key)); it != tbl.end())
			return it->second.c_str();
		return zh ? a_zh : a_en;
	}
}
