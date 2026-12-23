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

	std::string LocalizedCategoryName(std::string_view a_category)
	{
		if (!IsChinese())
			return std::string(a_category);
		if (a_category == "General")
			return "常规";
		if (a_category == "Display")
			return "画面与调色";
		if (a_category == "Lighting")
			return "光照与大气";
		if (a_category == "Materials")
			return "材质与人物";
		if (a_category == "Landscape & Textures")
			return "地形与远景";
		if (a_category == "Water")
			return "水体与雨天";
		if (a_category == "Utility")
			return "实用工具";
		if (a_category == "Developer")
			return "开发者工具";
		if (a_category == "Weather")
			return "天气调试";
		if (a_category == "Unloaded")
			return "未加载模块";
		if (a_category == "Other")
			return "其他";
		return std::string(a_category);
	}

	std::string LocalizedPageName(std::string_view a_pageId, std::string_view a_fallbackEn)
	{
		if (!IsChinese())
			return std::string(a_fallbackEn);
		if (a_pageId == "home")
			return "首页";
		if (a_pageId == "presets")
			return "风格与预设";
		if (a_pageId == "advanced")
			return "高级设置";
		if (a_pageId == "profiling")
			return "性能分析";
		if (a_pageId == "changelog")
			return "更新日志";
		if (a_pageId == "weather")
			return "天气调试";
		return std::string(a_fallbackEn);
	}

	std::string LocalizedFeatureName(std::string_view a_featureName, std::string_view a_fallbackEn)
	{
		if (!IsChinese())
			return std::string(a_fallbackEn);
		if (a_featureName == "PostProcessing")
			return "后期与调色";
		if (a_featureName == "Atmosphere")
			return "天空与体积云";
		if (a_featureName == "SkySync")
			return "日月同步";
		if (a_featureName == "VolumetricShadows")
			return "体积光阴影";
		if (a_featureName == "PhysicalShadows")
			return "物理阴影";
		if (a_featureName == "ScreenSpaceShadows")
			return "屏幕空间接触阴影";
		if (a_featureName == "GlobalIllumination")
			return "全局光照 (GI)";
		if (a_featureName == "ScreenSpaceGI")
			return "环境光遮蔽 (XeGTAO)";
		if (a_featureName == "LightLimitFix")
			return "光源上限扩展";
		if (a_featureName == "ImageBasedLighting")
			return "环境光与反射 (IBL)";
		if (a_featureName == "DynamicCubemaps")
			return "动态环境贴图";
		if (a_featureName == "Skylighting")
			return "天空遮蔽光照";
		if (a_featureName == "ScreenSpaceReflections")
			return "屏幕空间反射 (SSR)";
		if (a_featureName == "VanillaPBR")
			return "材质与 PBR";
		if (a_featureName == "ExtendedMaterials")
			return "视差与高度混合";
		if (a_featureName == "Skin")
			return "皮肤与毛发";
		if (a_featureName == "HairSpecular")
			return "毛发高光";
		if (a_featureName == "TerrainVariation")
			return "地形与远景";
		if (a_featureName == "TerrainBlending")
			return "地形混合";
		if (a_featureName == "TerrainShadows")
			return "地形远景阴影";
		if (a_featureName == "LODBlending")
			return "远景 LOD 过渡";
		if (a_featureName == "GrassCollision")
			return "草地交互碰撞";
		if (a_featureName == "WaterEffects")
			return "水体与海洋";
		if (a_featureName == "UnifiedWater")
			return "远景统一水面";
		if (a_featureName == "WetnessEffects")
			return "雨滴与潮湿";
		if (a_featureName == "HDRDisplay")
			return "HDR 显示输出";
		if (a_featureName == "PerformanceOverlay")
			return "性能监测浮窗";
		if (a_featureName == "Screenshot")
			return "截图工具";
		if (a_featureName == "RenderDoc")
			return "RenderDoc 截帧";
		if (a_featureName == "RemoteControl")
			return "远程调试接口";
		return std::string(a_fallbackEn);
	}
}
