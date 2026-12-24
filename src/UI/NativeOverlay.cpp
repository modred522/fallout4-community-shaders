#include "UI/NativeOverlay.h"

#include "Compat/Compat.h"
#include "Feature.h"
#include "Log.h"
#include "Menu/I18n.h"
#include "Menu/Menu.h"
#include "PostProcessing.h"
#include "Render/FrameDispatcher.h"
#include "Render/FrameProfiler.h"
#include "Render/ShaderCacheClear.h"
#include "Render/ShaderCompileGate.h"
#include "Render/ShaderVariantCompilation.h"
#include "Settings/FeatureConfig.h"
#include "Settings/PresetManager.h"
#include "UI/NativeI18n.h"
#include "UI/NativeWidgetsBridge.h"
#include "UI/Widgets.h"
#include "World/EditorIDs.h"
#include "World/GameTime.h"
#include "World/Weather.h"
#include "World/Weather/Core.h"
#include "World/WeatherControl.h"

#include <DirectXTex.h>
#include <RE/B/BSInputDeviceManager.h>
#include <RE/C/ControlMap.h>
#include <RE/S/Sky.h>
#include <RE/T/TESWeather.h>
#include <detours/detours.h>
#include <dxgi1_4.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <format>
#include <utility>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace cs::ui
{
	namespace
	{
		auto* L = cs::log::Get("cs.ui.native");

		using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
		using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
		using ShowCursorFn = int(WINAPI*)(BOOL);
		using SetCursorPosFn = BOOL(WINAPI*)(int, int);
		using ClipCursorFn = BOOL(WINAPI*)(const RECT*);

		constexpr UINT kMsgSyncCursor = WM_APP + 0x5C;

		PresentFn g_origPresent = nullptr;
		ResizeBuffersFn g_origResizeBuffers = nullptr;
		ShowCursorFn g_origShowCursor = nullptr;
		SetCursorPosFn g_origSetCursorPos = nullptr;
		ClipCursorFn g_origClipCursor = nullptr;
		std::atomic_bool g_inPresent{ false };

		int WINAPI ShowCursorDetour(BOOL a_show)
		{
			if (!a_show && NativeOverlay::Get().IsOpen()) {
				return 0;  // Keep cursor visible while Native UI is open.
			}
			return g_origShowCursor ? g_origShowCursor(a_show) : 0;
		}

		BOOL WINAPI SetCursorPosDetour(int a_x, int a_y)
		{
			if (NativeOverlay::Get().IsOpen()) {
				return TRUE;  // Prevent Fallout 4 from recentering cursor every frame.
			}
			return g_origSetCursorPos ? g_origSetCursorPos(a_x, a_y) : FALSE;
		}

		BOOL WINAPI ClipCursorDetour(const RECT* a_rect)
		{
			if (a_rect != nullptr && NativeOverlay::Get().IsOpen()) {
				return TRUE;  // Keep cursor free across the window while Native UI is open.
			}
			return g_origClipCursor ? g_origClipCursor(a_rect) : FALSE;
		}

		struct ParsedHotkey
		{
			std::uint32_t vk{ VK_F2 };
			std::uint8_t mods{ 1 };  // 1=Shift, 2=Ctrl, 4=Alt
			std::string display{ "SHIFT+F2" };
		};

		[[nodiscard]] ParsedHotkey ParseHotkeySpec(std::string_view a_raw) noexcept
		{
			ParsedHotkey out{};
			std::string upper;
			upper.reserve(a_raw.size());
			for (char c : a_raw) {
				if (c != ' ' && c != '\t')
					upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
			}
			if (upper.empty())
				return out;

			std::uint8_t mods = 0;
			std::string_view rem = upper;
			while (true) {
				if (rem.starts_with("SHIFT+")) {
					mods |= 1u;
					rem.remove_prefix(6);
				} else if (rem.starts_with("CTRL+")) {
					mods |= 2u;
					rem.remove_prefix(5);
				} else if (rem.starts_with("ALT+")) {
					mods |= 4u;
					rem.remove_prefix(4);
				} else {
					break;
				}
			}

			std::uint32_t vk = 0;
			std::string keyName;
			if (rem.size() >= 2 && rem[0] == 'F') {
				int fn = 0;
				bool ok = true;
				for (std::size_t i = 1; i < rem.size(); ++i) {
					if (rem[i] < '0' || rem[i] > '9') {
						ok = false;
						break;
					}
					fn = fn * 10 + (rem[i] - '0');
				}
				if (ok && fn >= 1 && fn <= 12) {
					vk = static_cast<std::uint32_t>(VK_F1 + (fn - 1));
					keyName = "F" + std::to_string(fn);
				}
			} else if (rem == "INSERT" || rem == "INS") {
				vk = VK_INSERT;
				keyName = "INS";
			} else if (rem == "DELETE" || rem == "DEL") {
				vk = VK_DELETE;
				keyName = "DEL";
			} else if (rem == "HOME") {
				vk = VK_HOME;
				keyName = "HOME";
			} else if (rem == "END") {
				vk = VK_END;
				keyName = "END";
			} else if (rem == "PAGEUP" || rem == "PGUP") {
				vk = VK_PRIOR;
				keyName = "PGUP";
			} else if (rem == "PAGEDOWN" || rem == "PGDN") {
				vk = VK_NEXT;
				keyName = "PGDN";
			} else if (rem == "PAUSE") {
				vk = VK_PAUSE;
				keyName = "PAUSE";
			} else if (rem == "SCROLLLOCK") {
				vk = VK_SCROLL;
				keyName = "SCRLK";
			} else if (rem == "BACKSPACE") {
				vk = VK_BACK;
				keyName = "BKSP";
			}

			if (vk == 0)
				return out;

			out.vk = vk;
			out.mods = mods;
			out.display.clear();
			if (mods & 2u)
				out.display += "CTRL+";
			if (mods & 4u)
				out.display += "ALT+";
			if (mods & 1u)
				out.display += "SHIFT+";
			out.display += keyName;
			return out;
		}

		HRESULT STDMETHODCALLTYPE PresentDetour(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags)
		{
			return NativeOverlay::Get().OnPresent(a_swapChain, a_syncInterval, a_flags);
		}

		HRESULT STDMETHODCALLTYPE ResizeBuffersDetour(
			IDXGISwapChain* a_swapChain,
			UINT a_bufferCount,
			UINT a_width,
			UINT a_height,
			DXGI_FORMAT a_newFormat,
			UINT a_flags)
		{
			return NativeOverlay::Get().OnResizeBuffers(
				a_swapChain, a_bufferCount, a_width, a_height, a_newFormat, a_flags);
		}

		LRESULT CALLBACK WndProcThunk(HWND a_hwnd, UINT a_msg, WPARAM a_wParam, LPARAM a_lParam)
		{
			return NativeOverlay::Get().OnWndProc(a_hwnd, a_msg, a_wParam, a_lParam);
		}

		constexpr std::array<std::string_view, 15> kAtlasStyleIds{
			"natural_aces",
			"wasteland_cinema",
			"boston_autumn",
			"bleach_bypass",
			"crisp_photography",
			"classic_commonwealth",
			"nordic_overcast",
			"vibrant_nextgen",
			"lut_kodak_2383",
			"lut_fuji_3513",
			"lut_classic_chrome",
			"lut_portra_400",
			"lut_fuji_velvia",
			"lut_fuji_superia",
			"lut_trix_400",
		};

		constexpr const wchar_t* kStyleAtlasRelPath =
			L"Data\\F4SE\\Plugins\\FO4CommunityShaders\\PostProcessing\\Previews\\styles_atlas.png";

		struct QuickModuleEntry
		{
			std::string_view featureName;
			const char* labelEn;
			const char* labelZh;
			const char* tipEn;
			const char* tipZh;
		};

		constexpr std::array<QuickModuleEntry, 6> kQuickModules{
			QuickModuleEntry{ "PhysicalShadows", "Physical Shadows", "物理阴影",
				"Contact-hardening physical PCSS shadows, local light PCF, and edge-preserving denoise.",
				"基于太阳视张角的物理接触硬化软阴影、局部光源软阴影与边缘保持降噪。" },
			QuickModuleEntry{ "GlobalIllumination", "Global Illumination", "全局光照",
				"Real-time world-space DDGI bounce, local light bounce, and near-field screen-space color bleeding.",
				"世界空间实时全局光照（三级 DDGI 无限多弹射、夜间局部灯反弹与 0–2.5 m 近场色渗）。" },
			QuickModuleEntry{ "Atmosphere", "Sky & Volumetric Clouds", "天空与体积云",
				"Physically based atmospheric sky, 3D volumetric clouds, height fog, godrays, and storm lightning.",
				"物理大气散射天空、3D 体积云、高度雾、体积丁达尔光与雷暴闪电。" },
			QuickModuleEntry{ "WaterEffects", "Realistic Water", "真实水体",
				"FFT ocean waves, 3D tessellation, FluidFlux river optics/foam, wading ripples, and 3D splashes.",
				"物理 FFT 海浪、3D 海面起伏、清澈溪流光学泡沫、涉水交互涟漪与 3D 水花。" },
			QuickModuleEntry{ "WetnessEffects", "Surface Wetness", "地面湿润",
				"3D refracted rain streaks, impact splashes, rain curtains, porous surface wetness, and puddles.",
				"3D 折射雨丝、雨滴溅射、远景雨幕、多孔材质潮湿与动态积水涟漪。" },
			QuickModuleEntry{ "ScreenSpaceReflections", "Screen Reflections", "屏幕反射",
				"Unified Hi-Z screen-space reflections on water, puddles, wet ground, and smooth surfaces.",
				"水体、积水、潮湿路面与光滑金属材质的统一 Hi-Z 实时屏幕空间反射。" },
		};

		struct GraphicsGroup
		{
			const char* labelEn;
			const char* labelZh;
			std::string_view primaryFeature;
			std::array<std::string_view, 8> extraFeatures;
		};

		constexpr std::array<GraphicsGroup, 8> kGraphicsGroups{
			GraphicsGroup{ "Color", "后期", "PostProcessing", { "HDRDisplay", "Upscaling", "FrameGeneration" } },
			GraphicsGroup{ "Sky", "天空", "Atmosphere", { "SkySync" } },
			GraphicsGroup{ "Shadows", "阴影", "PhysicalShadows", { "ScreenSpaceShadows", "TerrainShadows" } },
			GraphicsGroup{ "Lighting", "光照", "GlobalIllumination", { "ScreenSpaceGI", "LightLimitFix", "ImageBasedLighting", "Skylighting", "DynamicCubemaps" } },
			GraphicsGroup{ "Reflect", "反射", "ScreenSpaceReflections", {} },
			GraphicsGroup{ "Water", "水体", "WaterEffects", { "UnifiedWater" } },
			GraphicsGroup{ "Wetness", "雨湿", "WetnessEffects", {} },
			GraphicsGroup{ "Material", "材质", "VanillaPBR", { "ExtendedMaterials", "Foliage", "Skin", "HairSpecular", "TerrainVariation", "TerrainBlending", "LODBlending", "GrassCollision" } },
		};

		[[nodiscard]] std::uint8_t WeatherFlagsOf(const RE::TESWeather& a_weather) noexcept
		{
			return static_cast<std::uint8_t>(
				a_weather.weatherData[static_cast<std::size_t>(RE::TESWeather::WeatherData::kFlags)]);
		}

		[[nodiscard]] const char* WeatherCategoryLabel(std::uint8_t a_flags, bool a_zh) noexcept
		{
			using F = RE::TESWeather::WeatherDataFlags;
			if (a_flags & static_cast<std::uint8_t>(F::kRainy))
				return a_zh ? "雨天" : "Rain";
			if (a_flags & (static_cast<std::uint8_t>(F::kPermAurora) | static_cast<std::uint8_t>(F::kAuroraFollowsSun)))
				return a_zh ? "辐射" : "Rad";
			if (a_flags & static_cast<std::uint8_t>(F::kSnow))
				return a_zh ? "沙尘" : "Dust";
			if (a_flags & static_cast<std::uint8_t>(F::kCloudy))
				return a_zh ? "多云" : "Cloudy";
			if (a_flags & static_cast<std::uint8_t>(F::kPleasant))
				return a_zh ? "晴朗" : "Clear";
			return a_zh ? "特殊" : "Other";
		}

		[[nodiscard]] bool WeatherMatchesCategory(std::uint8_t a_flags, int a_cat) noexcept
		{
			using F = RE::TESWeather::WeatherDataFlags;
			switch (a_cat) {
			case 0:
				return true;
			case 1:
				return (a_flags & static_cast<std::uint8_t>(F::kPleasant)) != 0;
			case 2:
				return (a_flags & static_cast<std::uint8_t>(F::kCloudy)) != 0;
			case 3:
				return (a_flags & static_cast<std::uint8_t>(F::kRainy)) != 0;
			case 4:
				return (a_flags & (static_cast<std::uint8_t>(F::kPermAurora) | static_cast<std::uint8_t>(F::kAuroraFollowsSun))) != 0;
			case 5:
				return (a_flags & static_cast<std::uint8_t>(F::kSnow)) != 0;
			default:
				return true;
			}
		}

		[[nodiscard]] bool ContainsCaseInsensitive(std::string_view a_haystack, std::string_view a_needle) noexcept
		{
			if (a_needle.empty())
				return true;
			auto eq = [](char a, char b) {
				return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
			};
			return std::search(a_haystack.begin(), a_haystack.end(), a_needle.begin(), a_needle.end(), eq) != a_haystack.end();
		}

		[[nodiscard]] std::string FormatClockHHMM(float a_hour) noexcept
		{
			const float wrapped = std::fmod(std::fmod(a_hour, 24.0f) + 24.0f, 24.0f);
			const int totalMin = static_cast<int>(std::lround(wrapped * 60.0f)) % (24 * 60);
			char buf[16]{};
			std::snprintf(buf, sizeof(buf), "%02d:%02d", totalMin / 60, totalMin % 60);
			return std::string(buf);
		}

		[[nodiscard]] std::string ShortWeatherName(const RE::TESWeather* a_weather) noexcept
		{
			if (!a_weather)
				return {};
			const auto edid = cs::engine::GetEditorID(a_weather);
			if (!edid.empty())
				return std::string(edid);
			char buf[24]{};
			std::snprintf(buf, sizeof(buf), "0x%08X", a_weather->GetFormID());
			return std::string(buf);
		}

		[[nodiscard]] cs::Feature* FindFeatureByName(std::string_view a_name) noexcept
		{
			for (auto* f : cs::FeatureManager::Get().GetAll()) {
				if (f && f->GetName() == a_name)
					return f;
			}
			return nullptr;
		}

		[[nodiscard]] cs::Feature* FindRegisteredFeatureByName(std::string_view a_name) noexcept
		{
			for (auto* f : cs::FeatureManager::Get().GetRegisteredFeatures()) {
				if (f && f->GetName() == a_name)
					return f;
			}
			return nullptr;
		}
	}

	NativeOverlay& NativeOverlay::Get() noexcept
	{
		static NativeOverlay instance;
		return instance;
	}

	void NativeOverlay::DrawStyleTileUV(std::string_view a_styleId, ImVec2& a_uv0, ImVec2& a_uv1) noexcept
	{
		constexpr int kCols = 5;
		constexpr int kRows = 3;
		constexpr float kAtlasW = 1600.0f;
		constexpr float kAtlasH = 540.0f;
		constexpr float kHalfPxU = 0.5f / kAtlasW;
		constexpr float kHalfPxV = 0.5f / kAtlasH;

		int idx = 0;
		for (int i = 0; i < static_cast<int>(kAtlasStyleIds.size()); ++i) {
			if (kAtlasStyleIds[i] == a_styleId) {
				idx = i;
				break;
			}
		}
		const int col = idx % kCols;
		const int row = idx / kCols;
		a_uv0 = ImVec2(static_cast<float>(col) / static_cast<float>(kCols) + kHalfPxU,
			static_cast<float>(row) / static_cast<float>(kRows) + kHalfPxV);
		a_uv1 = ImVec2(static_cast<float>(col + 1) / static_cast<float>(kCols) - kHalfPxU,
			static_cast<float>(row + 1) / static_cast<float>(kRows) - kHalfPxV);
	}

	const char* NativeOverlay::ShortStyleName(std::string_view a_id, bool a_zh, const std::string& a_fallback) noexcept
	{
		struct NamePair
		{
			std::string_view id;
			const char* en;
			const char* zh;
		};
		static constexpr std::array<NamePair, 15> kNames{
			NamePair{ "natural_aces", "Natural ACES", "自然写实" },
			NamePair{ "wasteland_cinema", "Wasteland Cinema", "废土电影" },
			NamePair{ "boston_autumn", "Boston Autumn", "波士顿秋日" },
			NamePair{ "bleach_bypass", "Bleach Bypass", "银盐跳漂" },
			NamePair{ "crisp_photography", "Crisp Photo", "写实摄影" },
			NamePair{ "classic_commonwealth", "Commonwealth", "辐射复古" },
			NamePair{ "nordic_overcast", "Nordic Noir", "北欧冷冽" },
			NamePair{ "vibrant_nextgen", "Vibrant", "鲜活次世代" },
			NamePair{ "lut_kodak_2383", "Kodak 2383", "柯达 2383" },
			NamePair{ "lut_fuji_3513", "Fuji 3513", "富士 3513" },
			NamePair{ "lut_classic_chrome", "Classic Chrome", "经典克罗姆" },
			NamePair{ "lut_portra_400", "Portra 400", "柯达 Portra" },
			NamePair{ "lut_fuji_velvia", "Velvia 50", "富士 Velvia" },
			NamePair{ "lut_fuji_superia", "Superia 400", "富士 Superia" },
			NamePair{ "lut_trix_400", "Tri-X 400", "柯达黑白" },
		};
		for (const auto& entry : kNames) {
			if (entry.id == a_id)
				return a_zh ? entry.zh : entry.en;
		}
		return a_fallback.c_str();
	}

	const char* NativeOverlay::ShortStyleTag(std::string_view a_id, bool a_isLut, std::int32_t a_tonemapper) noexcept
	{
		if (a_id == "natural_aces")
			return "DEFAULT";
		if (a_id == "lut_trix_400")
			return "B&W";
		if (a_isLut)
			return "FILM LUT";
		if (a_tonemapper == 10)
			return "OpenDRT";
		if (a_tonemapper == 1)
			return "AgX";
		return "GRADE";
	}

	void NativeOverlay::OnD3D11Ready(
		ID3D11Device* a_device,
		ID3D11DeviceContext* a_context,
		IDXGISwapChain* a_swapChain,
		HWND a_hwnd) noexcept
	{
		std::scoped_lock lock(_renderMutex);
		if (_ready.load(std::memory_order_acquire))
			return;
		if (!a_device || !a_context || !a_swapChain || !a_hwnd)
			return;

		_device = a_device;
		_context = a_context;
		_swapChain = a_swapChain;
		_hwnd = a_hwnd;

		IMGUI_CHECKVERSION();
		_imguiCtx = ImGui::CreateContext();
		ImGui::SetCurrentContext(_imguiCtx);

		auto& io = ImGui::GetIO();
		io.IniFilename = nullptr;
		io.LogFilename = nullptr;
		io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;

		LoadFonts();

		if (!ImGui_ImplWin32_Init(_hwnd) || !ImGui_ImplDX11_Init(_device, _context)) {
			L->error("NativeOverlay ImGui backend initialization failed.");
			Shutdown();
			return;
		}

		(void)_blur.Initialize(_device);

		if (!InstallHooks(_swapChain, _hwnd)) {
			L->error("NativeOverlay Present/WndProc hook installation failed.");
			Shutdown();
			return;
		}

		_lastTick = std::chrono::steady_clock::now();
		_ready.store(true, std::memory_order_release);
		L->info("NativeOverlay ready (Concept 1 Frameless Cinematic Scrim UI active; press {} to toggle, F10 for Perf HUD).", GetToggleKeyLabel());
	}

	void NativeOverlay::LoadFonts() noexcept
	{
		auto& io = ImGui::GetIO();
		io.Fonts->Clear();

		// Exclude basic Latin from merged CJK fonts so Bahnschrift (DIN 1451) renders all digits & English cleanly.
		static constexpr ImWchar kExcludeLatin[] = { 0x0020, 0x007E, 0 };

		auto fileExists = [](const char* a_path) noexcept {
			std::error_code ec;
			return std::filesystem::is_regular_file(a_path, ec);
		};

		auto buildEditorialFont = [&](const char* a_latinPath, const char* a_cjkPrimary, const char* a_cjkFallback) -> ImFont* {
			ImFont* font = nullptr;
			if (fileExists(a_latinPath)) {
				ImFontConfig latinCfg{};
				latinCfg.OversampleH = 2;
				latinCfg.OversampleV = 2;
				latinCfg.PixelSnapH = true;
				font = io.Fonts->AddFontFromFileTTF(a_latinPath, 16.0f, &latinCfg);
			}
			const char* cjkPath = fileExists(a_cjkPrimary) ? a_cjkPrimary : (fileExists(a_cjkFallback) ? a_cjkFallback : nullptr);
			if (cjkPath) {
				ImFontConfig cjkCfg{};
				cjkCfg.OversampleH = 2;
				cjkCfg.OversampleV = 2;
				cjkCfg.PixelSnapH = true;
				if (font) {
					cjkCfg.MergeMode = true;
					cjkCfg.GlyphExcludeRanges = kExcludeLatin;
					io.Fonts->AddFontFromFileTTF(cjkPath, 16.0f, &cjkCfg);
				} else {
					font = io.Fonts->AddFontFromFileTTF(cjkPath, 16.0f, &cjkCfg);
				}
			}
			return font;
		};

		// Light editorial pairing: Bahnschrift (DIN 1451) + DengXian Light (Dengl.ttf, fallback msyhl.ttc / msyh.ttc).
		_fontRegular = buildEditorialFont(
			"C:\\Windows\\Fonts\\bahnschrift.ttf",
			"C:\\Windows\\Fonts\\Dengl.ttf",
			"C:\\Windows\\Fonts\\msyhl.ttc");
		if (!_fontRegular)
			_fontRegular = buildEditorialFont("C:\\Windows\\Fonts\\segoeui.ttf", "C:\\Windows\\Fonts\\Deng.ttf", "C:\\Windows\\Fonts\\msyh.ttc");
		if (!_fontRegular)
			_fontRegular = io.Fonts->AddFontDefault();

		// Medium/emphasis pairing: Bahnschrift + DengXian Regular (clean stroke contrast, never heavy/chunky).
		_fontBold = buildEditorialFont(
			"C:\\Windows\\Fonts\\bahnschrift.ttf",
			"C:\\Windows\\Fonts\\Deng.ttf",
			"C:\\Windows\\Fonts\\msyh.ttc");
		if (!_fontBold)
			_fontBold = _fontRegular;
	}

	bool NativeOverlay::InstallHooks(IDXGISwapChain* a_swapChain, HWND a_hwnd) noexcept
	{
		if (!a_swapChain || !a_hwnd)
			return false;
		auto** vtable = *reinterpret_cast<void***>(a_swapChain);
		if (!vtable || !vtable[8] || !vtable[13])
			return false;

		g_origPresent = reinterpret_cast<PresentFn>(vtable[8]);
		g_origResizeBuffers = reinterpret_cast<ResizeBuffersFn>(vtable[13]);
		g_origShowCursor = &::ShowCursor;
		g_origSetCursorPos = &::SetCursorPos;
		g_origClipCursor = &::ClipCursor;

		DetourTransactionBegin();
		DetourUpdateThread(GetCurrentThread());
		DetourAttach(&reinterpret_cast<PVOID&>(g_origPresent), reinterpret_cast<PVOID>(&PresentDetour));
		DetourAttach(&reinterpret_cast<PVOID&>(g_origResizeBuffers), reinterpret_cast<PVOID>(&ResizeBuffersDetour));
		DetourAttach(&reinterpret_cast<PVOID&>(g_origShowCursor), reinterpret_cast<PVOID>(&ShowCursorDetour));
		DetourAttach(&reinterpret_cast<PVOID&>(g_origSetCursorPos), reinterpret_cast<PVOID>(&SetCursorPosDetour));
		DetourAttach(&reinterpret_cast<PVOID&>(g_origClipCursor), reinterpret_cast<PVOID>(&ClipCursorDetour));
		const LONG err = DetourTransactionCommit();
		if (err != NO_ERROR) {
			L->error("NativeOverlay Detours commit failed (error {}).", err);
			g_origPresent = nullptr;
			g_origResizeBuffers = nullptr;
			g_origShowCursor = nullptr;
			g_origSetCursorPos = nullptr;
			g_origClipCursor = nullptr;
			return false;
		}

		_origWndProc = reinterpret_cast<WNDPROC>(
			SetWindowLongPtrW(a_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&WndProcThunk)));
		return _origWndProc != nullptr;
	}

	void NativeOverlay::Shutdown() noexcept
	{
		_ready.store(false, std::memory_order_release);
		_open.store(false, std::memory_order_release);
		SyncInputIsolation(false);

		if (_hwnd && _origWndProc) {
			SetWindowLongPtrW(_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(_origWndProc));
			_origWndProc = nullptr;
		}
		if (g_origPresent || g_origResizeBuffers || g_origShowCursor || g_origSetCursorPos || g_origClipCursor) {
			DetourTransactionBegin();
			DetourUpdateThread(GetCurrentThread());
			if (g_origPresent)
				DetourDetach(&reinterpret_cast<PVOID&>(g_origPresent), reinterpret_cast<PVOID>(&PresentDetour));
			if (g_origResizeBuffers)
				DetourDetach(&reinterpret_cast<PVOID&>(g_origResizeBuffers), reinterpret_cast<PVOID>(&ResizeBuffersDetour));
			if (g_origShowCursor)
				DetourDetach(&reinterpret_cast<PVOID&>(g_origShowCursor), reinterpret_cast<PVOID>(&ShowCursorDetour));
			if (g_origSetCursorPos)
				DetourDetach(&reinterpret_cast<PVOID&>(g_origSetCursorPos), reinterpret_cast<PVOID>(&SetCursorPosDetour));
			if (g_origClipCursor)
				DetourDetach(&reinterpret_cast<PVOID&>(g_origClipCursor), reinterpret_cast<PVOID>(&ClipCursorDetour));
			DetourTransactionCommit();
			g_origPresent = nullptr;
			g_origResizeBuffers = nullptr;
			g_origShowCursor = nullptr;
			g_origSetCursorPos = nullptr;
			g_origClipCursor = nullptr;
		}
		ReleaseBackBuffer();
		_styleAtlasSRV = nullptr;
		_blur.Shutdown();
		if (_imguiCtx) {
			ImGui::SetCurrentContext(_imguiCtx);
			ImGui_ImplDX11_Shutdown();
			ImGui_ImplWin32_Shutdown();
			ImGui::DestroyContext(_imguiCtx);
			_imguiCtx = nullptr;
		}
	}

	void NativeOverlay::ReleaseBackBuffer() noexcept
	{
		_backBufferRTV = nullptr;
		_bbWidth = 0;
		_bbHeight = 0;
		_blur.ReleaseTargets();
	}

	bool NativeOverlay::EnsureBackBuffer(IDXGISwapChain* a_swapChain) noexcept
	{
		if (!a_swapChain || !_device)
			return false;
		winrt::com_ptr<ID3D11Texture2D> backBuffer;
		if (FAILED(a_swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.put()))) || !backBuffer)
			return false;
		D3D11_TEXTURE2D_DESC desc{};
		backBuffer->GetDesc(&desc);
		if (_backBufferRTV && _bbWidth == desc.Width && _bbHeight == desc.Height)
			return true;

		_backBufferRTV = nullptr;
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
		rtvDesc.Format = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_R8G8B8A8_UNORM : desc.Format;
		rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		if (FAILED(_device->CreateRenderTargetView(backBuffer.get(), &rtvDesc, _backBufferRTV.put()))) {
			if (FAILED(_device->CreateRenderTargetView(backBuffer.get(), nullptr, _backBufferRTV.put())))
				return false;
		}
		_bbWidth = desc.Width;
		_bbHeight = desc.Height;
		return true;
	}

	void NativeOverlay::EnsureStyleAtlas() noexcept
	{
		if (_styleAtlasSRV || _styleAtlasAttempted || !_device)
			return;
		_styleAtlasAttempted = true;
		std::error_code ec;
		if (!std::filesystem::is_regular_file(kStyleAtlasRelPath, ec))
			return;

		DirectX::ScratchImage img;
		if (FAILED(DirectX::LoadFromWICFile(kStyleAtlasRelPath, DirectX::WIC_FLAGS_IGNORE_SRGB, nullptr, img)))
			return;
		if (FAILED(DirectX::CreateShaderResourceView(
				_device, img.GetImages(), img.GetImageCount(), img.GetMetadata(), _styleAtlasSRV.put()))) {
			_styleAtlasSRV = nullptr;
		}
	}

	void NativeOverlay::SyncInputIsolation(bool a_capture) noexcept
	{
		if (_inputIsolated == a_capture)
			return;
		_inputIsolated = a_capture;
		if (a_capture) {
			if (g_origClipCursor)
				g_origClipCursor(nullptr);
			else
				ClipCursor(nullptr);
		}
		if (_hwnd) {
			if (GetCurrentThreadId() == GetWindowThreadProcessId(_hwnd, nullptr)) {
				ApplyOsCursorOnWndThread(a_capture);
			} else {
				PostMessageW(_hwnd, kMsgSyncCursor, a_capture ? 1 : 0, 0);
			}
		}
		cs::render::PostToFrame([this, capture = a_capture] {
			if (auto* ctrl = RE::ControlMap::GetSingleton()) {
				ctrl->SetIgnoreKeyboardMouse(capture);
			}
			if (auto* dm = RE::BSInputDeviceManager::GetSingleton()) {
				if (capture) {
					_prevPollingEnabled = dm->pollingEnabled;
					dm->pollingEnabled = false;
				} else {
					dm->pollingEnabled = _prevPollingEnabled;
				}
			}
		});
	}

	void NativeOverlay::ApplyOsCursorOnWndThread(bool a_visible) noexcept
	{
		// Hide the flaky OS cursor over the client area while our crisp 4K D3D11 editorial cursor is active
		// so there is never a double cursor or invisible cursor across borderless/exclusive fullscreen modes.
		if (a_visible) {
			SetCursor(nullptr);
		}
		if (_osCursorForcedCount > 0 && g_origShowCursor) {
			while (_osCursorForcedCount > 0) {
				g_origShowCursor(FALSE);
				--_osCursorForcedCount;
			}
		}
	}

	void NativeOverlay::SetToggleKey(std::string_view a_spec) noexcept
	{
		const auto parsed = ParseHotkeySpec(a_spec);
		_toggleVk.store(parsed.vk, std::memory_order_release);
		_toggleMods.store(parsed.mods, std::memory_order_release);
		std::scoped_lock lock(_hotkeyMutex);
		_toggleKeyLabel = parsed.display;
	}

	std::string NativeOverlay::GetToggleKeyLabel() const noexcept
	{
		std::scoped_lock lock(_hotkeyMutex);
		return _toggleKeyLabel;
	}

	bool NativeOverlay::MatchesToggleHotkey(WPARAM a_vk) const noexcept
	{
		if (static_cast<std::uint32_t>(a_vk) != _toggleVk.load(std::memory_order_acquire))
			return false;
		const std::uint8_t wantMods = _toggleMods.load(std::memory_order_acquire);
		std::uint8_t curMods = 0;
		if (((GetKeyState(VK_SHIFT) | GetAsyncKeyState(VK_SHIFT)) & 0x8000) != 0)
			curMods |= 1u;
		if (((GetKeyState(VK_CONTROL) | GetAsyncKeyState(VK_CONTROL)) & 0x8000) != 0)
			curMods |= 2u;
		if (((GetKeyState(VK_MENU) | GetAsyncKeyState(VK_MENU)) & 0x8000) != 0)
			curMods |= 4u;
		return curMods == wantMods;
	}

	void NativeOverlay::SetOpen(bool a_open) noexcept
	{
		const bool prev = _open.exchange(a_open, std::memory_order_acq_rel);
		if (prev != a_open) {
			_holdPeekHide = false;
			if (!a_open)
				FlushAllFeatureEdits();
			SyncInputIsolation(a_open);
		}
	}

	void NativeOverlay::FlushAllFeatureEdits() noexcept
	{
		for (auto* f : cs::FeatureManager::Get().GetAll()) {
			if (f && f->IsActive() && f->GetLiveSettings())
				cs::FeatureManager::Get().CommitEdits(*f, true);
		}
	}

	void NativeOverlay::SetMode(Mode a_mode) noexcept
	{
		_mode.store(a_mode, std::memory_order_release);
		if (a_mode == Mode::kFilmstrip) {
			_activeTab.store(Tab::kStyles, std::memory_order_release);
			_filmstripScrollDirty = true;
		} else if (_activeTab.load(std::memory_order_acquire) == Tab::kStyles) {
			_activeTab.store(Tab::kOverview, std::memory_order_release);
		}
	}

	bool NativeOverlay::SelectPageById(std::string_view a_id) noexcept
	{
		if (a_id == "home" || a_id == "overview") {
			_mode.store(Mode::kDrawer, std::memory_order_release);
			_activeTab.store(Tab::kOverview, std::memory_order_release);
			return true;
		}
		if (a_id == "presets" || a_id == "styles" || a_id == "filmstrip") {
			_mode.store(Mode::kFilmstrip, std::memory_order_release);
			_activeTab.store(Tab::kStyles, std::memory_order_release);
			_filmstripScrollDirty = true;
			return true;
		}
		if (a_id == "weather" || a_id == "time" || a_id == "climate") {
			_mode.store(Mode::kDrawer, std::memory_order_release);
			_activeTab.store(Tab::kWeather, std::memory_order_release);
			return true;
		}
		if (a_id == "graphics" || a_id == "features") {
			_mode.store(Mode::kDrawer, std::memory_order_release);
			_activeTab.store(Tab::kGraphics, std::memory_order_release);
			return true;
		}
		if (a_id == "settings" || a_id == "advanced") {
			_mode.store(Mode::kDrawer, std::memory_order_release);
			_activeTab.store(Tab::kSettings, std::memory_order_release);
			return true;
		}
		if (a_id == "dev" || a_id == "developer" || a_id == "profiling") {
			_mode.store(Mode::kDrawer, std::memory_order_release);
			_activeTab.store(Tab::kDeveloper, std::memory_order_release);
			return true;
		}
		for (int i = 0; i < static_cast<int>(kGraphicsGroups.size()); ++i) {
			bool matched = (kGraphicsGroups[i].primaryFeature == a_id);
			if (!matched) {
				for (const auto extra : kGraphicsGroups[i].extraFeatures) {
					if (!extra.empty() && extra == a_id) {
						matched = true;
						break;
					}
				}
			}
			if (matched) {
				_selectedGraphicsIdx = i;
				_mode.store(Mode::kDrawer, std::memory_order_release);
				_activeTab.store(Tab::kGraphics, std::memory_order_release);
				return true;
			}
		}
		return false;
	}

	void NativeOverlay::SetGlassOpacity(float a_opacity) noexcept
	{
		_glassOpacity.store(std::clamp(a_opacity, 0.50f, 1.35f), std::memory_order_release);
	}

	void NativeOverlay::AddToast(std::string a_text, double a_durationSec, ToastTone a_tone) noexcept
	{
		if (a_text.empty())
			return;
		std::scoped_lock lock(_toastMutex);
		if (_toasts.size() >= 4)
			_toasts.erase(_toasts.begin());
		const double dur = std::clamp(a_durationSec, 1.2, 8.0);
		_toasts.push_back(ToastItem{ std::move(a_text), a_tone, dur, dur });
	}

	void NativeOverlay::QueryVramUsage(float& a_usedGB, float& a_budgetGB) noexcept
	{
		if (!_device)
			return;
		winrt::com_ptr<IDXGIDevice> dxgiDev;
		winrt::com_ptr<IDXGIAdapter> adapter;
		winrt::com_ptr<IDXGIAdapter3> adapter3;
		if (SUCCEEDED(_device->QueryInterface(IID_PPV_ARGS(dxgiDev.put()))) &&
			SUCCEEDED(dxgiDev->GetAdapter(adapter.put())) &&
			SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(adapter3.put())))) {
			DXGI_QUERY_VIDEO_MEMORY_INFO info{};
			if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
				constexpr double kInvGB = 1.0 / (1024.0 * 1024.0 * 1024.0);
				a_usedGB = static_cast<float>(static_cast<double>(info.CurrentUsage) * kInvGB);
				a_budgetGB = static_cast<float>(static_cast<double>(info.Budget) * kInvGB);
			}
		}
	}

	void NativeOverlay::UpdateFramerate(float a_dt) noexcept
	{
		const float clamped = std::clamp(a_dt, 0.001f, 0.25f);
		const float alpha = 1.0f - std::exp(-6.0f * clamped);
		_smoothFrameMs += (clamped * 1000.0f - _smoothFrameMs) * alpha;
		_smoothFps = (_smoothFrameMs > 0.01f) ? (1000.0f / _smoothFrameMs) : 0.0f;

		_vramPollAccum += clamped;
		if (_vramPollAccum >= 0.75) {
			_vramPollAccum = 0.0;
			QueryVramUsage(_vramUsedGB, _vramBudgetGB);
		}
	}

	HRESULT NativeOverlay::OnResizeBuffers(
		IDXGISwapChain* a_swapChain,
		UINT a_bufferCount,
		UINT a_width,
		UINT a_height,
		DXGI_FORMAT a_newFormat,
		UINT a_flags) noexcept
	{
		if (a_swapChain == _swapChain) {
			std::scoped_lock lock(_renderMutex);
			ReleaseBackBuffer();
		}
		return g_origResizeBuffers ? g_origResizeBuffers(a_swapChain, a_bufferCount, a_width, a_height, a_newFormat, a_flags) : E_FAIL;
	}

	LRESULT NativeOverlay::OnWndProc(HWND a_hwnd, UINT a_msg, WPARAM a_wParam, LPARAM a_lParam) noexcept
	{
		if (_ready.load(std::memory_order_acquire) && a_hwnd == _hwnd) {
			if (a_msg == kMsgSyncCursor) {
				ApplyOsCursorOnWndThread(a_wParam != 0);
				return 0;
			}
			const bool isRepeat = (a_lParam & (1LL << 30)) != 0;
			if ((a_msg == WM_KEYDOWN || a_msg == WM_SYSKEYDOWN) && !isRepeat) {
				if (MatchesToggleHotkey(a_wParam)) {
					ToggleOpen();
					return 0;
				}
				if (a_wParam == VK_F10) {
					_perfHudVisible.store(!_perfHudVisible.load(std::memory_order_acquire), std::memory_order_release);
					return 0;
				}
				// Shift+F3 toggles CS Master Bypass (instant live Vanilla vs CS comparison) whether menu is open or closed.
				if (a_wParam == VK_F3 &&
					((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0) &&
					((GetAsyncKeyState(VK_CONTROL) & 0x8000) == 0) &&
					((GetAsyncKeyState(VK_MENU) & 0x8000) == 0)) {
					ToggleGlobalBypassLive();
					return 0;
				}
				if (a_wParam == VK_ESCAPE && _open.load(std::memory_order_acquire)) {
					if (_mode.load(std::memory_order_acquire) == Mode::kFilmstrip) {
						SetMode(Mode::kDrawer);
					} else {
						SetOpen(false);
					}
					return 0;
				}
				// Hold Space to temporarily hide UI & inspect pure scene (just like AAA Photo Mode).
				if (a_wParam == VK_SPACE && _open.load(std::memory_order_acquire)) {
					bool wantText = false;
					if (_imguiCtx) {
						ImGui::SetCurrentContext(_imguiCtx);
						wantText = ImGui::GetIO().WantTextInput;
					}
					if (!wantText) {
						_holdPeekHide = true;
						return 0;
					}
				}
			}
			if (a_msg == WM_KEYUP && a_wParam == VK_SPACE && _holdPeekHide) {
				_holdPeekHide = false;
				return 0;
			}

			if (_open.load(std::memory_order_acquire)) {
				if (a_msg == WM_SETCURSOR && LOWORD(a_lParam) == HTCLIENT) {
					// Suppress OS cursor inside game client area; DrawEditorialCursor draws our crisp 4K pointer.
					SetCursor(nullptr);
					return TRUE;
				}

				if (_imguiCtx) {
					ImGui::SetCurrentContext(_imguiCtx);
					ImGui_ImplWin32_WndProcHandler(a_hwnd, a_msg, a_wParam, a_lParam);
				}

				switch (a_msg) {
				case WM_MOUSEMOVE:
				case WM_LBUTTONDOWN:
				case WM_LBUTTONUP:
				case WM_LBUTTONDBLCLK:
				case WM_RBUTTONDOWN:
				case WM_RBUTTONUP:
				case WM_MBUTTONDOWN:
				case WM_MBUTTONUP:
				case WM_MOUSEWHEEL:
				case WM_MOUSEHWHEEL:
				case WM_KEYDOWN:
				case WM_KEYUP:
				case WM_SYSKEYDOWN:
				case WM_SYSKEYUP:
				case WM_CHAR:
				case WM_INPUT:
					return 0;
				default:
					break;
				}
			}
		}
		return _origWndProc ? CallWindowProcW(_origWndProc, a_hwnd, a_msg, a_wParam, a_lParam) : DefWindowProcW(a_hwnd, a_msg, a_wParam, a_lParam);
	}

	HRESULT NativeOverlay::OnPresent(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags) noexcept
	{
		if (!_ready.load(std::memory_order_acquire) || a_swapChain != _swapChain || g_inPresent.exchange(true, std::memory_order_acq_rel)) {
			return g_origPresent ? g_origPresent(a_swapChain, a_syncInterval, a_flags) : E_FAIL;
		}

		const auto now = std::chrono::steady_clock::now();
		const float dt = std::chrono::duration<float>(now - _lastTick).count();
		_lastTick = now;
		UpdateFramerate(dt);

		_compileState = _compileModel.Update(cs::engine::GetShaderCompileBatch(), now);
		const bool compileVisible = (_compileState.phase != host::ShaderCompilePhase::kHidden);
		const bool open = _open.load(std::memory_order_acquire);
		ImGui::GetIO().MouseDrawCursor = false;  // Rendered crisply at native DPI by DrawEditorialCursor().

		const bool perfVisible = _perfHudVisible.load(std::memory_order_acquire);
		const bool bypassVisible = cs::FeatureManager::Get().IsGlobalBypassActive();
		bool splitVisible = false;
		if (auto* pp = cs::features::PostProcessing::GetSingleton(); pp && pp->IsEnabled()) {
			splitVisible = pp->IsSplitCompareEnabled();
		}
		bool hasToasts = false;
		{
			std::scoped_lock tlock(_toastMutex);
			hasToasts = !_toasts.empty();
		}

		if (open || perfVisible || bypassVisible || compileVisible || splitVisible || hasToasts) {
			std::scoped_lock lock(_renderMutex);
			if (EnsureBackBuffer(a_swapChain)) {
				// Run Kawase blur only when subtle frosted badges (split pills / F10 HUD / bypass pill / compile bar / toasts) are visible.
				winrt::com_ptr<ID3D11Texture2D> backBuffer;
				ID3D11ShaderResourceView* blurSRV = nullptr;
				if ((perfVisible || bypassVisible || compileVisible || splitVisible || hasToasts) &&
					SUCCEEDED(a_swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.put()))) && backBuffer) {
					blurSRV = _blur.Update(_device, _context, backBuffer.get());
				}

				if (open)
					EnsureStyleAtlas();

				ID3D11RenderTargetView* savedRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
				ID3D11DepthStencilView* savedDSV = nullptr;
				_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRTVs, &savedDSV);

				ID3D11RenderTargetView* rtv = _backBufferRTV.get();
				_context->OMSetRenderTargets(1, &rtv, nullptr);

				ImGui::SetCurrentContext(_imguiCtx);
				ImGui_ImplDX11_NewFrame();
				ImGui_ImplWin32_NewFrame();
				auto& io = ImGui::GetIO();
				io.DisplaySize = ImVec2(static_cast<float>(_bbWidth), static_cast<float>(_bbHeight));
				// Always sync client cursor position directly via GetCursorPos so movement works immediately
				// even on the opening frame or when game window focus transitions.
				if (open && _hwnd) {
					POINT pt{};
					if (GetCursorPos(&pt) && ScreenToClient(_hwnd, &pt)) {
						RECT rc{};
						if (GetClientRect(_hwnd, &rc) && rc.right > 0 && rc.bottom > 0) {
							const float sx = static_cast<float>(_bbWidth) / static_cast<float>(rc.right);
							const float sy = static_cast<float>(_bbHeight) / static_cast<float>(rc.bottom);
							io.AddMousePosEvent(static_cast<float>(pt.x) * sx, static_cast<float>(pt.y) * sy);
						} else {
							io.AddMousePosEvent(static_cast<float>(pt.x), static_cast<float>(pt.y));
						}
					}
				}
				ImGui::NewFrame();

				DrawFrame(dt, blurSRV);

				ImGui::Render();
				ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

				_context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRTVs, savedDSV);
				for (auto* r : savedRTVs) {
					if (r)
						r->Release();
				}
				if (savedDSV)
					savedDSV->Release();
			}
		}

		g_inPresent.store(false, std::memory_order_release);
		return g_origPresent ? g_origPresent(a_swapChain, a_syncInterval, a_flags) : E_FAIL;
	}

	void NativeOverlay::DrawFrame(float a_dt, ID3D11ShaderResourceView* a_blurSRV) noexcept
	{
		theme::Metrics metrics{};
		metrics.scale = std::clamp(static_cast<float>(_bbHeight) / 1080.0f, 0.88f, 2.0f);
		theme::ApplyImGuiStyle(metrics);

		widgets::Context wctx{};
		wctx.metrics = metrics;
		wctx.regularFont = _fontRegular;
		wctx.boldFont = _fontBold;
		wctx.blurSRV = a_blurSRV;
		wctx.displaySize = ImVec2(static_cast<float>(_bbWidth), static_cast<float>(_bbHeight));
		wctx.scrimIntensity = _glassOpacity.load(std::memory_order_acquire);
		wctx.isChinese = i18n::IsChinese();
		wctx.deltaTime = a_dt;
		widgets::SetFrameContext(wctx);

		const bool open = _open.load(std::memory_order_acquire);
		ImGui::GetIO().MouseDrawCursor = false;  // Rendered crisply at native DPI by DrawEditorialCursor().

		const bool perfVisible = _perfHudVisible.load(std::memory_order_acquire);
		if (perfVisible || (open && _activeTab.load(std::memory_order_acquire) == Tab::kDeveloper)) {
			cs::render::profiling::KeepActive(4);
		}

		DrawInteractiveSplitScreen();

		if (open) {
			if (!_holdPeekHide) {
				if (_mode.load(std::memory_order_acquire) == Mode::kFilmstrip) {
					DrawBottomFilmstrip(metrics);
				} else {
					DrawLeftDrawer(metrics);
				}
			} else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) && !(GetAsyncKeyState(VK_SPACE) & 0x8000)) {
				_holdPeekHide = false;
			}
		}

		if (perfVisible && !_holdPeekHide)
			DrawPerfCapsule(metrics);
		if (cs::FeatureManager::Get().IsGlobalBypassActive() && !open && !_holdPeekHide)
			DrawBypassCapsule(metrics);
		if (_compileState.phase != host::ShaderCompilePhase::kHidden)
			DrawShaderCompileCapsule(metrics);
		DrawToasts(metrics, a_dt);
		if (open && !_holdPeekHide)
			DrawEditorialCursor(metrics);
	}

	void NativeOverlay::DrawInteractiveSplitScreen() noexcept
	{
		auto* pp = cs::features::PostProcessing::GetSingleton();
		if (!pp || !pp->IsEnabled() || !pp->IsSplitCompareEnabled())
			return;

		const bool zh = i18n::IsChinese();
		const auto info = pp->SplitScreenState();
		float pos = info ? info->position : pp->GetSplitComparePosition();
		const char* leftLabel = zh ? "原画 ACES" : "DEFAULT ACES";
		const std::string rightText = ShortStyleName(pp->CurrentSettings().colorStyle, zh, pp->ActiveStyleDisplayName(zh));
		if (widgets::DrawSplitScreenDivider(pos, leftLabel, rightText.c_str(), _open.load(std::memory_order_acquire))) {
			pp->SetSplitComparePosition(pos);
		}
	}

	void NativeOverlay::ToggleGlobalBypassLive() noexcept
	{
		const bool nextBypass = !cs::FeatureManager::Get().IsGlobalBypassActive();
		const bool zh = i18n::IsChinese();
		cs::render::PostToFrame([nextBypass, zh] {
			cs::FeatureManager::Get().SetGlobalBypass(nextBypass);
			NativeOverlay::Get().AddToast(
				nextBypass ?
					(zh ? "原版对比模式：CS 效果已暂停（配置已保留）" : "Vanilla Compare: CS effects paused (settings preserved)") :
					(zh ? "Community Shaders 渲染效果已恢复" : "Community Shaders effects resumed"),
				2.4,
				nextBypass ? ToastTone::kWarning : ToastTone::kSuccess);
		});
	}

	void NativeOverlay::DrawLeftDrawer(const theme::Metrics& a_m) noexcept
	{
		const bool zh = i18n::IsChinese();
		const float scrimK = _glassOpacity.load(std::memory_order_acquire);
		const bool right = _drawerRight.load(std::memory_order_acquire);

		// 1. Seamless atmospheric edge scrim melting into the live 4K world (left or right docked, ZERO box borders!).
		if (right) {
			widgets::DrawRightScrim(
				ImGui::GetBackgroundDrawList(),
				ImVec2(static_cast<float>(_bbWidth), static_cast<float>(_bbHeight)),
				scrimK);
		} else {
			widgets::DrawLeftScrim(
				ImGui::GetBackgroundDrawList(),
				ImVec2(static_cast<float>(_bbWidth), static_cast<float>(_bbHeight)),
				scrimK);
		}

		// 2. Frameless editorial canvas with left focus gutter so the 2px vertical hover bar never clips.
		const float gutter = a_m.FocusGutter();
		const float winX = right ?
		                       (static_cast<float>(_bbWidth) - a_m.ColumnLeft() - a_m.ColumnWidth() - gutter) :
		                       (a_m.ColumnLeft() - gutter);
		const float winY = a_m.ColumnTop();
		const float winW = a_m.ColumnWidth() + gutter + 14.0f * a_m.scale;
		const float winH = static_cast<float>(_bbHeight) - winY - a_m.ColumnBottom();

		ImGui::SetNextWindowPos(ImVec2(winX, winY), ImGuiCond_Always);
		ImGui::SetNextWindowSize(ImVec2(winW, winH), ImGuiCond_Always);

		constexpr ImGuiWindowFlags kFlags =
			ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
			ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar;

		if (!ImGui::Begin("##cs_native_drawer", nullptr, kFlags)) {
			ImGui::End();
			return;
		}

		// === Top Editorial Eyebrow (Brand + quiet telemetry, zero chrome) ===
		ImGui::SetCursorPos(ImVec2(gutter, 0.0f));
		char eyebrow[128]{};
		if (_vramBudgetGB > 0.1f) {
			std::snprintf(eyebrow, sizeof(eyebrow), "COMMUNITY SHADERS   ·   %.0f FPS   ·   %.1f MS   ·   %.1f GB",
				static_cast<double>(_smoothFps), static_cast<double>(_smoothFrameMs), static_cast<double>(_vramUsedGB));
		} else {
			std::snprintf(eyebrow, sizeof(eyebrow), "COMMUNITY SHADERS   ·   %.0f FPS   ·   %.1f MS",
				static_cast<double>(_smoothFps), static_cast<double>(_smoothFrameMs));
		}
		ImGui::PushFont(_fontRegular, a_m.FontMicro());
		ImGui::TextColored(theme::Palette::TextMuted, "%s", eyebrow);
		ImGui::PopFont();
		ImGui::Dummy(ImVec2(0.0f, 10.0f * a_m.scale));

		// === Large Baseline Editorial Navigation (Active 26px + crisp 24px ivory underline) ===
		const bool devMode = cs::Menu::Get().IsDeveloperMode();
		int tabIdx = static_cast<int>(_activeTab.load(std::memory_order_acquire));
		if (!devMode && tabIdx == static_cast<int>(Tab::kDeveloper))
			tabIdx = static_cast<int>(Tab::kOverview);

		std::array<const char*, 6> labelsEn{ "Overview", "Styles", "Weather", "Graphics", "Settings", "Dev" };
		std::array<const char*, 6> labelsZh{ "概览", "调色", "天气", "画面", "设置", "开发" };
		const std::size_t tabCount = devMode ? 6u : 5u;
		const std::span<const char* const> tabLabels(zh ? labelsZh.data() : labelsEn.data(), tabCount);

		ImGui::SetCursorPosX(gutter);
		if (widgets::EditorialNavTabs("##drawer_tabs", tabLabels, tabIdx)) {
			FlushAllFeatureEdits();
			const auto nextTab = static_cast<Tab>(tabIdx);
			_activeTab.store(nextTab, std::memory_order_release);
			if (nextTab == Tab::kStyles) {
				_mode.store(Mode::kFilmstrip, std::memory_order_release);
				_filmstripScrollDirty = true;
			}
		}

		// === Scrollable Frameless Content Column (reserves clean space for bottom AAA key hints) ===
		const float footerH = 34.0f * a_m.scale;
		const float bodyH = (std::max)(ImGui::GetContentRegionAvail().y - footerH, 80.0f);

		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(gutter, 2.0f * a_m.scale));
		if (ImGui::BeginChild("##drawer_scroll", ImVec2(winW, bodyH), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground)) {
			// Constrain content cleanly to exact ColumnWidth so right values align vertically with zero wobble.
			ImGui::PushItemWidth(a_m.ColumnWidth());
			switch (_activeTab.load(std::memory_order_acquire)) {
			case Tab::kOverview:
				DrawOverviewTab(a_m);
				break;
			case Tab::kWeather:
				DrawWeatherTab(a_m);
				break;
			case Tab::kGraphics:
				DrawGraphicsTab(a_m);
				break;
			case Tab::kSettings:
				DrawSettingsTab(a_m);
				break;
			case Tab::kDeveloper:
				DrawDeveloperTab(a_m);
				break;
			case Tab::kStyles:
				DrawOverviewTab(a_m);
				break;
			}
			ImGui::PopItemWidth();
		}
		ImGui::EndChild();
		ImGui::PopStyleVar();

		// === Bottom AAA Key Hints Footer (clickable, quiet, zero buttons/chrome) ===
		ImGui::SetCursorPos(ImVec2(gutter, winH - 24.0f * a_m.scale));
		auto drawKeyHint = [&](const char* a_id, const char* a_key, const char* a_desc, bool a_holdAction) -> bool {
			const ImVec2 hp = ImGui::GetCursorScreenPos();
			ImGui::PushFont(_fontBold, a_m.FontSmall());
			const ImVec2 ksz = ImGui::CalcTextSize(a_key);
			ImGui::PopFont();
			ImGui::PushFont(_fontRegular, a_m.FontSmall());
			const ImVec2 dsz = ImGui::CalcTextSize(a_desc);
			ImGui::PopFont();
			const float totalW = ksz.x + 6.0f * a_m.scale + dsz.x;
			const float totalH = (std::max)(ksz.y, dsz.y) + 4.0f * a_m.scale;

			const bool clicked = ImGui::InvisibleButton(a_id, ImVec2(totalW, totalH));
			const bool hov = ImGui::IsItemHovered();
			if (hov)
				ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			if (a_holdAction && ImGui::IsItemActive())
				_holdPeekHide = true;

			auto* dl = ImGui::GetWindowDrawList();
			ImGui::PushFont(_fontBold, a_m.FontSmall());
			dl->AddText(hp, theme::ToU32(hov ? theme::Palette::AccentHover : theme::Palette::TextBody), a_key);
			ImGui::PopFont();
			ImGui::PushFont(_fontRegular, a_m.FontSmall());
			dl->AddText(ImVec2(hp.x + ksz.x + 6.0f * a_m.scale, hp.y), theme::ToU32(hov ? theme::Palette::TextPrimary : theme::Palette::TextMuted), a_desc);
			ImGui::PopFont();
			ImGui::SameLine(0.0f, 14.0f * a_m.scale);
			return clicked;
		};

		const std::string toggleLbl = GetToggleKeyLabel();
		if (drawKeyHint("##hint_close", toggleLbl.c_str(), zh ? "收起" : "Close", false))
			SetOpen(false);
		(void)drawKeyHint("##hint_peek", "SPACE", zh ? "原画" : "Peek", true);
		const bool bypassed = cs::FeatureManager::Get().IsGlobalBypassActive();
		if (widgets::EditorialLink("##hint_vanilla",
				bypassed ? (zh ? "● 原版对比" : "● Vanilla") : (zh ? "原版对比" : "Vanilla"),
				bypassed, a_m.FontSmall())) {
			ToggleGlobalBypassLive();
		}
		ImGui::SameLine(0.0f, 14.0f * a_m.scale);
		if (widgets::EditorialLink("##hint_side",
				right ? (zh ? "← 靠左" : "← Left") : (zh ? "靠右 →" : "Right →"),
				false, a_m.FontSmall())) {
			cs::Menu::Get().SetDrawerSide(right ? "left" : "right");
		}
		ImGui::SameLine(0.0f, 14.0f * a_m.scale);
		if (widgets::EditorialLink("##hint_lang", zh ? "中/EN" : "EN/中", false, a_m.FontSmall()))
			cs::Menu::Get().SetLanguageMode(zh ? "en" : "zh_CN");

		ImGui::End();
	}

	void NativeOverlay::DrawOverviewTab(const theme::Metrics& a_m) noexcept
	{
		const bool zh = i18n::IsChinese();

		// 0. Master Community Shaders Effect Toggle (instant non-destructive CS vs Stock Vanilla comparison).
		bool csActive = !cs::FeatureManager::Get().IsGlobalBypassActive();
		if (widgets::ToggleRow("##ov_master_cs",
				zh ? "CS 渲染总控" : "CS Master Effects",
				csActive,
				zh ? "一键开关所有 CS 渲染效果以实时对比辐射 4 原版画面（快捷键 Shift+F3，不会修改你的个人配置）" :
					 "Instantly toggle all Community Shaders rendering effects to compare against stock vanilla Fallout 4 (Hotkey: Shift+F3; preserves saved config)")) {
			const bool nextBypass = !csActive;
			cs::render::PostToFrame([nextBypass, zh] {
				cs::FeatureManager::Get().SetGlobalBypass(nextBypass);
				NativeOverlay::Get().AddToast(
					nextBypass ?
						(zh ? "原版对比模式：CS 效果已暂停" : "Vanilla Compare: CS effects paused") :
						(zh ? "Community Shaders 渲染效果已恢复" : "Community Shaders effects resumed"),
					2.2,
					nextBypass ? ToastTone::kWarning : ToastTone::kSuccess);
			});
		}
		if (!csActive) {
			ImGui::PushFont(_fontRegular, a_m.FontMicro());
			ImGui::TextColored(theme::Palette::GoldAccent, "%s",
				zh ? "当前显示原版画面 · 个人配置已完整保留 (Shift+F3 快速切换)" :
					 "Showing stock vanilla rendering · settings preserved (Shift+F3 to toggle)");
			ImGui::PopFont();
			ImGui::Dummy(ImVec2(0.0f, 4.0f * a_m.scale));
		}

		// 1. Quality tier editorial cycle row (`画质档位    ‹  高  ›`, pinned left ivory focus bar).
		auto& pm = cs::PresetManager::Get();
		if (pm.List().empty())
			pm.Refresh();
		static constexpr std::array<const char*, 3> kTierNames{ "Ultra", "High", "Performance" };
		int tierIdx = -1;
		for (int i = 0; i < 3; ++i) {
			if (pm.activeName == kTierNames[i])
				tierIdx = i;
		}
		int shownTier = tierIdx >= 0 ? tierIdx : 1;
		const std::array<const char*, 3> tierLabels = zh ?
		                                                  std::array<const char*, 3>{ "极致", "高", "性能" } :
		                                                  std::array<const char*, 3>{ "Ultra", "High", "Performance" };
		if (widgets::CycleRow("##ov_tier", zh ? "画质档位" : "Quality Preset", tierLabels, shownTier, true,
				zh ? "一键切换全局画质档位（极致 / 高 / 性能），立即生效" : "Switch overall graphics quality tier (Ultra / High / Performance)")) {
			if (const auto* meta = pm.FindByName(kTierNames[shownTier])) {
				const auto chosen = *meta;
				const bool keepStyle = _keepColorStyleOnPreset;
				const std::string label = tierLabels[shownTier];
				cs::render::PostToFrame([chosen, keepStyle, label] {
					std::string err;
					if (cs::PresetManager::Get().Apply(chosen, err, keepStyle))
						NativeOverlay::Get().AddToast(label, 1.8, ToastTone::kSuccess);
					else
						NativeOverlay::Get().AddToast(err, 3.5, ToastTone::kError);
				});
			}
		}

		// 2. Sharp 0px 16:9 Active Color Style Cinema Still (click opens frameless bottom gallery).
		if (auto* pp = cs::features::PostProcessing::GetSingleton(); pp && pp->IsEnabled()) {
			ImGui::Dummy(ImVec2(0.0f, 10.0f * a_m.scale));
			const auto& cur = pp->CurrentSettings();
			const float stillW = ImGui::GetContentRegionAvail().x;
			const float stillH = std::round(138.0f * a_m.scale);
			ImVec2 uv0(0.0f, 0.0f), uv1(1.0f, 1.0f);
			DrawStyleTileUV(cur.colorStyle, uv0, uv1);
			const char* title = ShortStyleName(cur.colorStyle, zh, pp->ActiveStyleDisplayName(zh));
			const char* hint = zh ? "15 款调色风格 →" : "15 Color Styles →";
			if (widgets::HeroStyleStill("##ov_style_hero", title, hint, _styleAtlasSRV.get(), uv0, uv1, ImVec2(stillW, stillH))) {
				SetMode(Mode::kFilmstrip);
			}

			// 3. Optical fine-tuning (single-row hairline tick sliders matching Concept 1 prototype).
			widgets::SectionLabel(zh ? "光学微调" : "OPTICAL FINE TUNE");
			const auto& draft = pp->CurrentSettings();
			float exposure = draft.exposureCompensation;
			float strengthPct = draft.styleStrength * 100.0f;
			float sharp = draft.sharpening;
			float vignette = draft.vignetteIntensity;
			float grain = draft.filmGrain;
			bool split = draft.splitCompare;

			auto commitQuick = [pp](std::string_view a_key, auto a_val) {
				toml::table tbl;
				tbl.insert(a_key, a_val);
				cs::render::PostToFrame([pp, tbl = std::move(tbl)] {
					std::string err;
					(void)cs::FeatureManager::Get().CommitLiveSettings(
						*pp, tbl, settings::Scope::kImmediate,
						settings::Persist::kNow, "NativeUI::Quick", err);
				});
			};

			if (auto r = widgets::SliderFloatRow("##q_exp", zh ? "曝光补偿" : "Exposure", exposure, -2.0f, 2.0f, "%+.2f EV",
					zh ? "在自动测光基础上手动增减画面整体亮度（单位 EV，双击滑块恢复 0.0）" : "Exposure stops added on top of auto metering (double-click to reset)",
					std::fabs(exposure) > 0.005f);
				r.changed || r.resetPressed) {
				commitQuick("ExposureCompensation", r.resetPressed ? 0.0f : exposure);
			}
			if (auto r = widgets::SliderFloatRow("##q_str", zh ? "风格强度" : "Intensity", strengthPct, 0.0f, 100.0f, "%.0f%%",
					zh ? "控制当前调色风格与默认中性 ACES 画面的混合比例" : "Blend strength of the active Color Style against default ACES",
					std::fabs(strengthPct - 100.0f) > 1.0f);
				r.changed || r.resetPressed) {
				commitQuick("StyleStrength", r.resetPressed ? 1.0f : (strengthPct * 0.01f));
			}
			if (auto r = widgets::SliderFloatRow("##q_cas", zh ? "画面锐化" : "Sharpness", sharp, 0.0f, 1.0f, "%.2f",
					zh ? "AMD FidelityFX CAS 对比度自适应锐化（如已开启 Upscaling Custom 锐化建议保持 0）" : "AMD FidelityFX CAS adaptive sharpening (keep 0 if Upscaling Custom sharpens)",
					sharp > 0.005f);
				r.changed || r.resetPressed) {
				commitQuick("Sharpening", r.resetPressed ? 0.0f : sharp);
			}
			if (auto r = widgets::SliderFloatRow("##q_vig", zh ? "镜头暗角" : "Vignette", vignette, 0.0f, 1.0f, "%.2f",
					zh ? "物理相机镜头边缘自然压暗效果（0 为关闭）" : "Physical optical lens corner darkening (0 off)",
					vignette > 0.005f);
				r.changed || r.resetPressed) {
				commitQuick("VignetteIntensity", r.resetPressed ? 0.0f : vignette);
			}
			if (auto r = widgets::SliderFloatRow("##q_grn", zh ? "胶片颗粒" : "Film Grain", grain, 0.0f, 1.0f, "%.2f",
					zh ? "亮度加权的动态有机胶片颗粒（0 为关闭）" : "Luminance-weighted dynamic organic film grain (0 off)",
					grain > 0.005f);
				r.changed || r.resetPressed) {
				commitQuick("FilmGrain", r.resetPressed ? 0.0f : grain);
			}
			if (widgets::ToggleRow("##q_split", zh ? "实时分屏对比" : "Split Compare", split,
					zh ? "画面左右实时对比：左侧默认 ACES 原画，右侧当前调色与镜头光学" : "Live split-screen compare: Default ACES left vs active style right")) {
				pp->SetSplitCompareEnabled(split);
			}
		}

		// 4. Core rendering toggles (clean diamond pips + ON/OFF typography, zero iOS switches).
		widgets::SectionLabel(zh ? "核心渲染" : "CORE RENDERING");
		for (const auto& mod : kQuickModules) {
			if (auto* f = FindFeatureByName(mod.featureName); f && f->IsActive() && f->SupportsEnableToggle()) {
				bool enabled = f->IsSwitchedOn();
				char tid[64];
				std::snprintf(tid, sizeof(tid), "##qmod_%.*s", static_cast<int>(mod.featureName.size()), mod.featureName.data());
				if (widgets::ToggleRow(tid, zh ? mod.labelZh : mod.labelEn, enabled, zh ? mod.tipZh : mod.tipEn)) {
					cs::render::PostToFrame([f, enabled] {
						std::string err;
						if (!cs::FeatureManager::Get().CommitLiveSettings(
								*f, toml::table{ { "enabled", enabled } },
								settings::Scope::kImmediate, settings::Persist::kNow,
								"NativeUI::Toggle", err)) {
							NativeOverlay::Get().AddToast(err, 3.0, ToastTone::kError);
						}
					});
				}
			}
		}
	}

	void NativeOverlay::DrawWeatherTab(const theme::Metrics& a_m) noexcept
	{
		const bool zh = i18n::IsChinese();
		auto* sky = RE::Sky::GetSingleton();
		const auto moment = cs::weather::Current();
		const bool hasSky = sky && sky->mode.get() == RE::Sky::Mode::kFull && !moment.interior;
		auto* currentWeather = hasSky ? sky->currentWeather : nullptr;
		auto* lockedWeather = cs::engine::GetLockedWeather();

		// === Quiet Editorial Atmospheric Status Header (zero boxes) ===
		const float availW = ImGui::GetContentRegionAvail().x;
		auto* dl = ImGui::GetWindowDrawList();
		{
			const ImVec2 hp0 = ImGui::GetCursorScreenPos();
			const std::string wName = currentWeather ? ShortWeatherName(currentWeather) :
			                                           std::string(zh ? "室内空间" : "Interior Cell");
			const char* catStr = currentWeather ? WeatherCategoryLabel(WeatherFlagsOf(*currentWeather), zh) :
			                                      (zh ? "无室外天空" : "NO SKY");
			const bool isLocked = (lockedWeather != nullptr);

			ImGui::PushFont(_fontRegular, a_m.FontHeading());
			const ImVec2 nsz = ImGui::CalcTextSize(wName.c_str());
			dl->AddText(hp0, theme::ToU32(theme::Palette::AccentHover), wName.c_str());
			ImGui::PopFont();

			ImGui::PushFont(_fontRegular, a_m.FontMicro());
			char badge[64]{};
			if (isLocked)
				std::snprintf(badge, sizeof(badge), "%s · %s", catStr, zh ? "已锁定" : "LOCKED");
			else
				std::snprintf(badge, sizeof(badge), "%s", catStr);
			const ImVec2 bsz = ImGui::CalcTextSize(badge);
			dl->AddText(
				ImVec2(hp0.x + availW - bsz.x, hp0.y + (nsz.y - bsz.y) * 0.5f),
				theme::ToU32(isLocked ? theme::Palette::GoldAccent : theme::Palette::TextMuted),
				badge);
			ImGui::PopFont();

			// Second quiet line: live clock + timescale + transition info.
			const auto liveHour = cs::engine::GetGameHour();
			const auto liveScale = cs::engine::GetTimeScale();
			const bool paused = cs::engine::IsGameTimePaused();
			std::string sub = liveHour ? FormatClockHHMM(*liveHour) : std::string("--:--");
			if (paused) {
				sub += zh ? "   ·   时间已暂停" : "   ·   PAUSED";
			} else if (liveScale) {
				char sbuf[32]{};
				std::snprintf(sbuf, sizeof(sbuf), "   ·   %.1fx", static_cast<double>(*liveScale));
				sub += sbuf;
			}
			if (hasSky && moment.previous && sky->currentWeatherPct < 0.995f) {
				char tbuf[64]{};
				std::snprintf(tbuf, sizeof(tbuf), zh ? "   ·   过渡 %.0f%%" : "   ·   %.0f%%",
					static_cast<double>(std::clamp(sky->currentWeatherPct, 0.0f, 1.0f) * 100.0f));
				sub += tbuf;
			}

			ImGui::PushFont(_fontRegular, a_m.FontSmall());
			const ImVec2 ssz = ImGui::CalcTextSize(sub.c_str());
			dl->AddText(ImVec2(hp0.x, hp0.y + nsz.y + 4.0f * a_m.scale), theme::ToU32(theme::Palette::TextMuted), sub.c_str());
			ImGui::PopFont();

			const float headerH = nsz.y + ssz.y + 14.0f * a_m.scale;
			dl->AddLine(
				ImVec2(hp0.x, hp0.y + headerH - 1.0f),
				ImVec2(hp0.x + availW, hp0.y + headerH - 1.0f),
				theme::ToU32(theme::Palette::HairlineHi), 1.0f);
			ImGui::Dummy(ImVec2(availW, headerH));
		}

		// === Section 1: Time of Day ===
		widgets::SectionLabel(zh ? "时间控制" : "TIME OF DAY");
		const auto hourOpt = cs::engine::GetGameHour();
		const auto scaleOpt = cs::engine::GetTimeScale();
		if (!hourOpt || !scaleOpt) {
			native::DrawNote(zh ? "当前存档时间尚未就绪。" : "Game time is not available yet.");
		} else {
			if (!_weatherHourDragging)
				_weatherHourDraft = *hourOpt;
			const std::string clockStr = FormatClockHHMM(_weatherHourDraft);
			const auto hr = widgets::SliderFloatRow(
				"##wt_hour", zh ? "当前时刻" : "Time of Day",
				_weatherHourDraft, 0.0f, 23.99f, "%.2f",
				zh ? "拖动实时调整游戏时刻，太阳方位、天空散射与云层光影同步跟随" : "Drag to set live game hour; sun, sky, and cloud lighting follow immediately",
				false, false, clockStr.c_str());
			_weatherHourDragging = ImGui::IsItemActive();
			if (hr.changed) {
				const float targetHour = _weatherHourDraft;
				cs::render::PostToFrame([targetHour] { cs::engine::SetGameHour(targetHour); });
			}

			// 6 Climate-accurate frameless editorial time preset links on one balanced row.
			const float riseB = moment.climate ? moment.sunriseBegin : 5.0f;
			const float riseE = moment.climate ? moment.sunriseEnd : 9.0f;
			const float setB = moment.climate ? moment.sunsetBegin : 17.0f;
			const float setE = moment.climate ? moment.sunsetEnd : 21.0f;
			struct TimePreset
			{
				const char* zh;
				const char* en;
				float hour;
			};
			const std::array<TimePreset, 6> presets{
				TimePreset{ "日出", "Dawn", (riseB + riseE) * 0.5f },
				TimePreset{ "清晨", "Morning", riseE },
				TimePreset{ "正午", "Noon", (riseE + setB) * 0.5f },
				TimePreset{ "日落", "Sunset", (setB + setE) * 0.5f },
				TimePreset{ "黄昏", "Dusk", setE },
				TimePreset{ "午夜", "Midnight", 0.0f },
			};

			ImGui::Dummy(ImVec2(0.0f, 4.0f * a_m.scale));
			const float cellW = availW / static_cast<float>(presets.size());
			const ImVec2 rowP0 = ImGui::GetCursorScreenPos();
			const float rowH = 30.0f * a_m.scale;
			for (int i = 0; i < static_cast<int>(presets.size()); ++i) {
				const auto& p = presets[i];
				const float diff = std::fabs(_weatherHourDraft - p.hour);
				const bool nearNow = (std::min)(diff, 24.0f - diff) < 0.65f;
				const char* lbl = zh ? p.zh : p.en;
				ImGui::PushFont(_fontRegular, a_m.FontSmall());
				const ImVec2 tsz = ImGui::CalcTextSize(lbl);
				ImGui::PopFont();
				const float px = rowP0.x + static_cast<float>(i) * cellW + (cellW - tsz.x) * 0.5f;
				ImGui::SetCursorScreenPos(ImVec2(rowP0.x + static_cast<float>(i) * cellW, rowP0.y));
				char pid[32];
				std::snprintf(pid, sizeof(pid), "##wt_pre_%d", i);
				const bool clicked = ImGui::InvisibleButton(pid, ImVec2(cellW, rowH));
				const bool hov = ImGui::IsItemHovered();
				if (hov) {
					ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
					const std::string tip = std::format("{}  ({})", lbl, FormatClockHHMM(p.hour));
					widgets::HoverTip(tip.c_str());
				}
				if (clicked) {
					_weatherHourDraft = p.hour;
					const float targetHour = p.hour;
					cs::render::PostToFrame([targetHour] { cs::engine::SetGameHour(targetHour); });
				}
				const ImVec4 col = nearNow ? theme::Palette::AccentHover :
				                   hov     ? theme::Palette::TextPrimary :
				                             theme::Palette::TextSecondary;
				ImGui::PushFont(_fontRegular, a_m.FontSmall());
				dl->AddText(ImVec2(px, rowP0.y + (rowH - tsz.y) * 0.5f - 2.0f * a_m.scale), theme::ToU32(col), lbl);
				ImGui::PopFont();
				if (nearNow) {
					dl->AddRectFilled(
						ImVec2(px, rowP0.y + rowH - 3.0f * a_m.scale),
						ImVec2(px + tsz.x, rowP0.y + rowH - 1.5f * a_m.scale),
						theme::ToU32(theme::Palette::Accent));
				}
			}
			dl->AddLine(ImVec2(rowP0.x, rowP0.y + rowH - 1.0f), ImVec2(rowP0.x + availW, rowP0.y + rowH - 1.0f),
				theme::ToU32(theme::Palette::Hairline), 1.0f);
			ImGui::SetCursorScreenPos(rowP0);
			ImGui::Dummy(ImVec2(availW, rowH));

			// Pause Time toggle.
			bool paused = cs::engine::IsGameTimePaused();
			if (widgets::ToggleRow("##wt_pause", zh ? "暂停时间" : "Pause Time", paused,
					zh ? "冻结游戏内时间流动，便于定格黄金时刻光影与调色" : "Freeze game clock to hold lighting and shadows steady")) {
				cs::render::PostToFrame([paused] {
					if (paused)
						cs::engine::PauseGameTime();
					else
						cs::engine::ResumeGameTime();
				});
			}

			// Logarithmic Time Scale slider (0.1x .. 1000x, vanilla 20x).
			if (!ImGui::IsAnyItemActive()) {
				const float liveTs = std::clamp(*scaleOpt, 0.1f, 1000.0f);
				if (std::fabs(liveTs - _weatherTimeScaleDraft) > 0.05f)
					_weatherTimeScaleDraft = liveTs;
			}
			const bool isVanillaTs = std::fabs(_weatherTimeScaleDraft - cs::engine::kVanillaTimeScale) < 0.35f;
			char tsBuf[32]{};
			if (isVanillaTs)
				std::snprintf(tsBuf, sizeof(tsBuf), zh ? "20x (原版)" : "20x (Vanilla)");
			else
				std::snprintf(tsBuf, sizeof(tsBuf), "%.1fx", static_cast<double>(_weatherTimeScaleDraft));
			{
				native::DisabledScope dis(paused);
				const auto tsr = widgets::SliderFloatRow(
					"##wt_scale", zh ? "时间流速" : "Time Speed",
					_weatherTimeScaleDraft, 0.1f, 1000.0f, "%.1fx",
					zh ? "对数调节游戏时间流逝倍率（原版为 20x，双击滑块或点金点恢复原版流速）" : "Logarithmic game timescale (vanilla 20x; double-click or reset diamond restores 20x)",
					!isVanillaTs, true, tsBuf);
				if (tsr.resetPressed) {
					_weatherTimeScaleDraft = cs::engine::kVanillaTimeScale;
					cs::render::PostToFrame([] { cs::engine::ResetTimeScale(); });
				} else if (tsr.changed) {
					const float nextTs = _weatherTimeScaleDraft;
					cs::render::PostToFrame([nextTs] { cs::engine::SetTimeScale(nextTs); });
				}
			}
		}

		// === Section 2: Weather Switching ===
		widgets::SectionLabel(zh ? "天气切换" : "WEATHER");
		if (!hasSky) {
			native::DrawNote(zh ? "当前位于室内或无天空单元，天气切换在室外生效。" : "Indoors / no sky here. Weather controls activate outdoors.");
			return;
		}

		// Ensure weather list is populated safely on the frame thread once.
		auto allWeathers = cs::engine::GetAllWeathers();
		if (allWeathers.empty()) {
			cs::render::PostToFrame([] {
				if (cs::engine::GetAllWeathers().empty())
					cs::engine::LoadWeatherList();
			});
		}

		// Category filter bar.
		const std::array<const char*, 6> catLabels = zh ?
		                                                 std::array<const char*, 6>{ "全部", "晴朗", "多云", "雨天", "辐射", "沙尘" } :
		                                                 std::array<const char*, 6>{ "All", "Clear", "Cloudy", "Rain", "Rad", "Dust" };
		(void)widgets::SegmentedBar("##wt_cat", catLabels, _weatherCategory, 28.0f * a_m.scale);

		// Instant switch & Lock Weather diamond toggles.
		(void)widgets::ToggleRow("##wt_instant", zh ? "立即切换" : "Instant Switch", _weatherInstant,
			zh ? "选中天气后立刻切换生效，跳过游戏缓慢渐变过渡" : "Apply picked weather immediately without gradual transition");
		bool held = (lockedWeather != nullptr);
		if (widgets::ToggleRow("##wt_lock", zh ? "锁定当前天气" : "Lock Weather", held,
				zh ? "锁定当前天气，防止游戏气候循环或脚本自动切换天气；切换新天气时锁定自动跟随" : "Hold the active weather so climate and scripts cannot change it")) {
			RE::TESWeather* target = currentWeather;
			cs::render::PostToFrame([held, target] {
				if (held && target)
					cs::engine::LockWeather(target);
				else
					cs::engine::UnlockWeather();
			});
		}

		// Frameless search filter input.
		ImGui::Dummy(ImVec2(0.0f, 6.0f * a_m.scale));
		(void)widgets::FramelessSearchInput(
			"##wt_search",
			zh ? "搜索天气名称或 FormID..." : "Search weather name or FormID...",
			_weatherSearchBuf, sizeof(_weatherSearchBuf));
		ImGui::Dummy(ImVec2(0.0f, 6.0f * a_m.scale));

		// Scrollable Concept 1 frameless weather list.
		const std::string_view searchSv(_weatherSearchBuf);
		const float listH = (std::max)(210.0f * a_m.scale, ImGui::GetContentRegionAvail().y - 46.0f * a_m.scale);
		if (ImGui::BeginChild("##wt_list", ImVec2(availW, listH), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground)) {
			auto* listDl = ImGui::GetWindowDrawList();
			const float listAvailW = ImGui::GetContentRegionAvail().x;
			const float itemH = 34.0f * a_m.scale;
			int shownCount = 0;

			for (auto* w : allWeathers) {
				if (!w)
					continue;
				const auto flags = WeatherFlagsOf(*w);
				if (!WeatherMatchesCategory(flags, _weatherCategory))
					continue;

				const std::string shortName = ShortWeatherName(w);
				char fidBuf[16]{};
				std::snprintf(fidBuf, sizeof(fidBuf), "%08X", w->GetFormID());
				if (!searchSv.empty() && !ContainsCaseInsensitive(shortName, searchSv) && !ContainsCaseInsensitive(fidBuf, searchSv))
					continue;

				++shownCount;
				const bool isCurrent = (w == currentWeather);
				const bool isLockedThis = (w == lockedWeather);

				const ImVec2 p0 = ImGui::GetCursorScreenPos();
				const ImVec2 p1(p0.x + listAvailW, p0.y + itemH);
				const float cy = (p0.y + p1.y) * 0.5f;

				char wid[48];
				std::snprintf(wid, sizeof(wid), "##witem_%08X", w->GetFormID());
				const bool clicked = ImGui::InvisibleButton(wid, ImVec2(listAvailW, itemH));
				const bool hov = ImGui::IsItemHovered();
				if (hov) {
					ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
					const std::string tip = std::format("{}\nFormID: 0x{}\n{}: {}",
						cs::engine::DescribeWeather(w), fidBuf,
						zh ? "分类" : "Type", WeatherCategoryLabel(flags, zh));
					widgets::HoverTip(tip.c_str());
				}
				if (clicked) {
					const bool instant = _weatherInstant;
					const std::string toastName = shortName;
					cs::render::PostToFrame([w, instant, toastName] {
						cs::engine::ApplyWeather(w, instant);
						NativeOverlay::Get().AddToast(toastName, 1.8, ToastTone::kInfo);
					});
				}

				const float hovT = widgets::Animate(ImGui::GetItemID() + 90, (hov || isCurrent) ? 1.0f : 0.0f, 18.0f);
				listDl->AddLine(ImVec2(p0.x, p1.y - 1.0f), ImVec2(p1.x, p1.y - 1.0f), theme::ToU32(theme::Palette::Hairline), 1.0f);

				// Subtle left focus accent bar inside row when hovered or active.
				if (hovT > 0.02f) {
					listDl->AddRectFilled(
						ImVec2(p0.x, p0.y + 7.0f * a_m.scale),
						ImVec2(p0.x + 2.0f * a_m.scale, p1.y - 7.0f * a_m.scale),
						theme::ToU32(isLockedThis ? theme::Palette::GoldAccent : theme::Palette::Accent, isCurrent ? 1.0f : hovT));
				}

				const char* catLbl = WeatherCategoryLabel(flags, zh);
				ImGui::PushFont(_fontRegular, a_m.FontMicro());
				const ImVec2 csz = ImGui::CalcTextSize(catLbl);
				const float catX = p1.x - csz.x - 4.0f * a_m.scale;
				listDl->AddText(ImVec2(catX, cy - csz.y * 0.5f),
					theme::ToU32(isCurrent ? theme::Palette::TextSecondary : theme::Palette::TextMuted), catLbl);
				ImGui::PopFont();

				// Active diamond pip before name when active.
				float nameX = p0.x + 8.0f * a_m.scale + 3.0f * a_m.scale * hovT;
				if (isCurrent) {
					const float pr = 2.8f * a_m.scale;
					const ImVec2 pc(nameX + pr, cy);
					const ImVec2 dpts[4]{ ImVec2(pc.x, pc.y - pr), ImVec2(pc.x + pr, pc.y), ImVec2(pc.x, pc.y + pr), ImVec2(pc.x - pr, pc.y) };
					listDl->AddConvexPolyFilled(dpts, 4, theme::ToU32(isLockedThis ? theme::Palette::GoldAccent : theme::Palette::AccentHover));
					nameX += 11.0f * a_m.scale;
				}

				ImGui::PushFont(_fontRegular, a_m.FontSmall());
				const ImVec2 nsz = ImGui::CalcTextSize(shortName.c_str());
				const ImVec4 ncol = isCurrent ? theme::Palette::AccentHover :
				                    hov       ? theme::Palette::TextPrimary :
				                                theme::Palette::TextBody;
				listDl->PushClipRect(ImVec2(nameX, p0.y), ImVec2(catX - 10.0f * a_m.scale, p1.y), true);
				listDl->AddText(ImVec2(nameX, cy - nsz.y * 0.5f), theme::ToU32(ncol), shortName.c_str());
				listDl->PopClipRect();
				ImGui::PopFont();
			}

			if (shownCount == 0) {
				native::DrawNote(zh ? "没有匹配的天气。" : "No matching weathers.");
			}
		}
		ImGui::EndChild();

		// Restore natural climate hairline action.
		ImGui::Dummy(ImVec2(0.0f, 8.0f * a_m.scale));
		if (widgets::GlassButton("##wt_reset", zh ? "恢复自然气候" : "Restore Natural Climate", false,
				ImVec2(availW, 32.0f * a_m.scale))) {
			const bool isZh = zh;
			cs::render::PostToFrame([isZh] {
				cs::engine::UnlockWeather();
				cs::engine::ResetWeather();
				NativeOverlay::Get().AddToast(isZh ? "已恢复自然气候" : "Natural climate restored", 2.0, ToastTone::kInfo);
			});
		}
		widgets::HoverTip(zh ? "解除天气锁定并恢复当前地区气候的自然天气轮换" : "Release weather lock and return to the climate's natural weather");
	}

	void NativeOverlay::DrawBottomFilmstrip(const theme::Metrics& a_m) noexcept
	{
		auto* pp = cs::features::PostProcessing::GetSingleton();
		if (!pp || !pp->IsEnabled()) {
			SetMode(Mode::kDrawer);
			return;
		}

		const bool zh = i18n::IsChinese();
		const float scrimK = _glassOpacity.load(std::memory_order_acquire);

		// 1. Frameless full-width atmospheric bottom scrim fading smoothly into the live 4K world (ZERO black box!).
		widgets::DrawBottomScrim(
			ImGui::GetBackgroundDrawList(),
			ImVec2(static_cast<float>(_bbWidth), static_cast<float>(_bbHeight)),
			scrimK);

		const float outerX = a_m.ColumnLeft();
		const float outerBottom = 34.0f * a_m.scale;
		const float barW = static_cast<float>(_bbWidth) - outerX * 2.0f;
		const float barH = 310.0f * a_m.scale;

		ImGui::SetNextWindowPos(ImVec2(outerX, static_cast<float>(_bbHeight) - barH - outerBottom), ImGuiCond_Always);
		ImGui::SetNextWindowSize(ImVec2(barW, barH), ImGuiCond_Always);

		constexpr ImGuiWindowFlags kFlags =
			ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
			ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar;

		if (!ImGui::Begin("##cs_native_filmstrip", nullptr, kFlags)) {
			ImGui::End();
			return;
		}

		const ImVec2 winPos = ImGui::GetWindowPos();

		// === Top Editorial Gallery Ribbon (pure typography, zero dark pill boxes!) ===
		const float topY = 12.0f * a_m.scale;
		ImGui::SetCursorPos(ImVec2(0.0f, topY));
		const std::array<const char*, 4> filtLabels = zh ?
		                                                  std::array<const char*, 4>{ "全部", "调色", "胶片", "自定义" } :
		                                                  std::array<const char*, 4>{ "All", "Grade", "Film", "Custom" };
		for (int i = 0; i < 4; ++i) {
			char fid[32];
			std::snprintf(fid, sizeof(fid), "##fs_cat_%d", i);
			const bool isSel = (_styleFilter == i);
			if (widgets::EditorialLink(fid, filtLabels[i], isSel, isSel ? a_m.FontTitle() : a_m.FontBody())) {
				_styleFilter = i;
				_filmstripScrollDirty = true;
			}
			ImGui::SameLine(0.0f, 30.0f * a_m.scale);
		}

		// Right-aligned minimal typography actions: Inline intensity tick slider, Split Compare, Save, Back to Overview.
		const char* backLabel = zh ? "‹ 返回概览" : "‹ Overview";
		const char* saveLabel = zh ? "+ 保存风格" : "+ Save";
		const bool splitOn = pp->IsSplitCompareEnabled();
		const char* splitLabel = zh ? (splitOn ? "分屏对比 · 开启" : "分屏对比 · 关闭") : (splitOn ? "Split · ON" : "Split · OFF");

		auto measureLink = [&](const char* s) {
			ImGui::PushFont(_fontRegular, a_m.FontValue());
			const float w = ImGui::CalcTextSize(s).x + 6.0f * a_m.scale;
			ImGui::PopFont();
			return w;
		};

		const float backW = measureLink(backLabel);
		const float saveW = measureLink(saveLabel);
		const float splitW = measureLink(splitLabel);
		const float strW = 196.0f * a_m.scale;
		const float gap = 28.0f * a_m.scale;

		float rx = barW;
		rx -= backW;
		ImGui::SetCursorPos(ImVec2(rx, topY + 2.0f * a_m.scale));
		if (widgets::EditorialLink("##fs_back", backLabel, false, a_m.FontValue()))
			SetMode(Mode::kDrawer);

		rx -= (saveW + gap);
		ImGui::SetCursorPos(ImVec2(rx, topY + 2.0f * a_m.scale));
		if (widgets::EditorialLink("##fs_save", saveLabel, false, a_m.FontValue())) {
			_saveNameBuf[0] = '\0';
			ImGui::OpenPopup("##save_style_popup");
		}

		rx -= (splitW + gap);
		ImGui::SetCursorPos(ImVec2(rx, topY + 2.0f * a_m.scale));
		if (widgets::EditorialLink("##fs_split", splitLabel, splitOn, a_m.FontValue()))
			pp->SetSplitCompareEnabled(!splitOn);

		rx -= (strW + gap);
		ImGui::SetCursorPos(ImVec2(rx, topY));
		float strengthPct = pp->CurrentSettings().styleStrength * 100.0f;
		if (auto r = widgets::InlineTickSlider("##fs_str", zh ? "强度" : "Strength", strengthPct, 0.0f, 100.0f, "%.0f%%", strW);
			r.changed) {
			toml::table tbl;
			tbl.insert("StyleStrength", strengthPct * 0.01f);
			cs::render::PostToFrame([pp, tbl = std::move(tbl)] {
				std::string err;
				(void)cs::FeatureManager::Get().CommitLiveSettings(
					*pp, tbl, settings::Scope::kImmediate,
					settings::Persist::kNow, "NativeUI::Filmstrip", err);
			});
		}

		// Save style sharp popup.
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * a_m.scale, 12.0f * a_m.scale));
		ImGui::PushStyleColor(ImGuiCol_PopupBg, theme::Palette::GlassDeep);
		ImGui::PushStyleColor(ImGuiCol_Border, theme::Palette::HairlineHi);
		if (ImGui::BeginPopup("##save_style_popup")) {
			ImGui::PushFont(_fontRegular, a_m.FontValue());
			ImGui::TextColored(theme::Palette::TextPrimary, "%s", zh ? "保存自定义风格" : "Save Custom Style");
			ImGui::Dummy(ImVec2(0.0f, 6.0f * a_m.scale));
			ImGui::SetNextItemWidth(220.0f * a_m.scale);
			ImGui::InputText("##style_name_in", _saveNameBuf, sizeof(_saveNameBuf));
			ImGui::Dummy(ImVec2(0.0f, 6.0f * a_m.scale));
			if (widgets::GlassButton("##style_save_ok", zh ? "保存" : "Save", true, ImVec2(100.0f * a_m.scale, 30.0f * a_m.scale))) {
				std::string err;
				if (pp->SaveCurrentAsCustomStyle(_saveNameBuf, err)) {
					AddToast(zh ? "风格已保存" : "Style saved", 2.4, ToastTone::kSuccess);
					ImGui::CloseCurrentPopup();
				} else {
					AddToast(err, 3.5, ToastTone::kError);
				}
			}
			ImGui::PopFont();
			ImGui::EndPopup();
		}
		ImGui::PopStyleColor(2);
		ImGui::PopStyleVar();

		// === Elevated Floating 0px 16:9 Cinema Stills Gallery (bottom-aligned, selected card rises + enlarges!) ===
		const float galleryY = 58.0f * a_m.scale;
		const float galleryH = barH - galleryY;
		const float normW = 248.0f * a_m.scale;
		const float normH = std::round(normW * 9.0f / 16.0f);  // 140px at 1080p
		const float selW = 342.0f * a_m.scale;
		const float selH = std::round(selW * 9.0f / 16.0f);  // 192px at 1080p
		const float elevation = 14.0f * a_m.scale;
		const float cardGap = 22.0f * a_m.scale;
		const float baselineTopY = galleryH - 36.0f * a_m.scale;

		ImGui::SetCursorScreenPos(ImVec2(winPos.x, winPos.y + galleryY));
		if (ImGui::BeginChild("##fs_cards", ImVec2(barW, galleryH), ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar | ImGuiWindowFlags_NoBackground)) {
			if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) {
				const float wheel = ImGui::GetIO().MouseWheel;
				if (std::fabs(wheel) > 0.001f) {
					ImGui::SetScrollX(ImGui::GetScrollX() - wheel * normW * 0.78f);
				}
			}

			const auto styles = pp->GetColorStyles();
			const std::string& activeId = pp->CurrentSettings().colorStyle;

			// Build visible filtered list first so we can compute exact centered layout or auto-scroll cleanly.
			using StyleEntry = std::remove_cvref_t<decltype(styles)>::value_type;
			std::vector<const StyleEntry*> visible;
			visible.reserve(styles.size());
			int activeVisIdx = -1;
			for (const auto& s : styles) {
				if (_styleFilter == 1 && (s.isLutBacked || !s.isBuiltin))
					continue;
				if (_styleFilter == 2 && !s.isLutBacked)
					continue;
				if (_styleFilter == 3 && s.isBuiltin)
					continue;
				if (s.id == activeId)
					activeVisIdx = static_cast<int>(visible.size());
				visible.push_back(&s);
			}

			// Compute total width to center if fewer cards than barW, or auto-scroll active card to dead center.
			float totalStripW = 0.0f;
			float activeCenterX = 0.0f;
			for (int i = 0; i < static_cast<int>(visible.size()); ++i) {
				const float w = (i == activeVisIdx) ? selW : normW;
				if (i == activeVisIdx)
					activeCenterX = totalStripW + w * 0.5f;
				totalStripW += w + (i + 1 < static_cast<int>(visible.size()) ? cardGap : 0.0f);
			}

			const float startPadX = (totalStripW < barW) ? ((barW - totalStripW) * 0.5f) : 0.0f;
			if (_filmstripScrollDirty || _lastFilmstripActiveId != activeId) {
				if (activeVisIdx >= 0 && totalStripW > barW) {
					const float targetScroll = std::clamp(activeCenterX - barW * 0.5f, 0.0f, totalStripW - barW);
					ImGui::SetScrollX(targetScroll);
				} else {
					ImGui::SetScrollX(0.0f);
				}
				_lastFilmstripActiveId = activeId;
				_filmstripScrollDirty = false;
			}

			float cursorX = startPadX;
			for (int i = 0; i < static_cast<int>(visible.size()); ++i) {
				const auto& s = *visible[i];
				const bool isSel = (i == activeVisIdx);
				const float cw = isSel ? selW : normW;
				const float ch = isSel ? selH : normH;
				// Align bottom edge of all stills along the same gallery horizon so active card rises heroically above!
				const float cy = (std::max)(elevation + 6.0f * a_m.scale, baselineTopY - ch);

				ImGui::SetCursorPos(ImVec2(cursorX, cy));
				ImVec2 uv0(0.0f, 0.0f), uv1(1.0f, 1.0f);
				DrawStyleTileUV(s.id, uv0, uv1);
				const char* shortName = ShortStyleName(s.id, zh, zh ? s.nameZh : s.nameEn);
				const char* tag = ShortStyleTag(s.id, s.isLutBacked, s.preferredTonemapper);
				const std::string& tip = zh ? s.descZh : s.descEn;
				char cid[96];
				std::snprintf(cid, sizeof(cid), "##card_%s", s.id.c_str());

				if (widgets::GalleryStyleCard(
						cid, shortName, tag,
						_styleAtlasSRV.get(), uv0, uv1,
						isSel,
						ImVec2(cw, ch),
						elevation,
						tip.empty() ? nullptr : tip.c_str())) {
					if (pp->ApplyColorStyleId(s.id)) {
						_filmstripScrollDirty = true;
						AddToast(shortName, 1.6, ToastTone::kInfo);
					}
				}
				cursorX += cw + cardGap;
			}
			// Explicitly register full horizontal content extent for ImGui 1.92 cleanly.
			ImGui::SetCursorPos(ImVec2(startPadX, 0.0f));
			ImGui::Dummy(ImVec2((std::max)(totalStripW, 1.0f), galleryH - 8.0f * a_m.scale));
		}
		ImGui::EndChild();

		ImGui::End();
	}

	void NativeOverlay::DrawFeatureBlock(cs::Feature& a_feature, bool a_zh, bool a_showReset) noexcept
	{
		const auto& m = widgets::GetFrameContext().metrics;
		if (a_feature.SupportsEnableToggle()) {
			bool enabled = a_feature.IsSwitchedOn();
			char tid[96];
			std::snprintf(tid, sizeof(tid), "##gfx_en_%.*s", static_cast<int>(a_feature.GetName().size()), a_feature.GetName().data());
			if (widgets::ToggleRow(tid, a_zh ? "启用此模块" : "Enabled", enabled,
					a_zh ? "开启或关闭该渲染模块的实时效果" : "Toggle this rendering module live")) {
				cs::Feature* featPtr = &a_feature;
				cs::render::PostToFrame([featPtr, enabled] {
					std::string err;
					if (!cs::FeatureManager::Get().CommitLiveSettings(
							*featPtr, toml::table{ { "enabled", enabled } },
							settings::Scope::kImmediate, settings::Persist::kNow,
							"NativeUI::ModuleToggle", err))
						NativeOverlay::Get().AddToast(err, 3.0, ToastTone::kError);
				});
			}
		}

		{
			native::DrawScope scope;
			if (auto* live = a_feature.GetLiveSettings())
				live->BeginDraft();
			a_feature.DrawSettings();
			cs::FeatureManager::Get().CommitEdits(a_feature, false);
		}

		if (a_showReset && a_feature.HasModifiedSettings()) {
			ImGui::Dummy(ImVec2(0.0f, 10.0f * m.scale));
			char rid[96];
			std::snprintf(rid, sizeof(rid), "##gfx_rst_%.*s", static_cast<int>(a_feature.GetName().size()), a_feature.GetName().data());
			if (widgets::GlassButton(rid, a_zh ? "恢复此模块默认" : "Restore Module Defaults", false,
					ImVec2(ImGui::GetContentRegionAvail().x, 32.0f * m.scale))) {
				cs::Feature* featPtr = &a_feature;
				const bool isZh = a_zh;
				cs::render::PostToFrame([featPtr, isZh] {
					std::string err;
					if (cs::FeatureManager::Get().RestoreDefaults(*featPtr, err))
						NativeOverlay::Get().AddToast(isZh ? "已恢复默认" : "Defaults restored", 2.0, ToastTone::kInfo);
					else
						NativeOverlay::Get().AddToast(err, 3.5, ToastTone::kError);
				});
			}
		}
	}

	void NativeOverlay::DrawGraphicsTab(const theme::Metrics& a_m) noexcept
	{
		const bool zh = i18n::IsChinese();

		// Clean 2-row x 4-column frameless editorial module grid (8 logical categories, zero squeezing).
		const float availW = ImGui::GetContentRegionAvail().x;
		const float rowH = 30.0f * a_m.scale;
		const float colW = availW * 0.25f;
		auto* dl = ImGui::GetWindowDrawList();
		const int prevIdx = _selectedGraphicsIdx;

		for (int row = 0; row < 2; ++row) {
			const ImVec2 rp0 = ImGui::GetCursorScreenPos();
			dl->AddLine(ImVec2(rp0.x, rp0.y + rowH - 1.0f), ImVec2(rp0.x + availW, rp0.y + rowH - 1.0f),
				theme::ToU32(theme::Palette::Hairline), 1.0f);
			ImGui::PushFont(_fontRegular, a_m.FontValue());
			for (int col = 0; col < 4; ++col) {
				const int idx = row * 4 + col;
				const auto& grp = kGraphicsGroups[static_cast<std::size_t>(idx)];
				const char* lbl = zh ? grp.labelZh : grp.labelEn;
				const ImVec2 cMin(rp0.x + static_cast<float>(col) * colW, rp0.y);
				ImGui::SetCursorScreenPos(cMin);
				char gid[32];
				std::snprintf(gid, sizeof(gid), "##gfx_cat_%d", idx);
				if (ImGui::InvisibleButton(gid, ImVec2(colW, rowH))) {
					_selectedGraphicsIdx = idx;
				}
				const bool hov = ImGui::IsItemHovered();
				if (hov)
					ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
				const bool isSel = (_selectedGraphicsIdx == idx);
				const ImVec2 tsz = ImGui::CalcTextSize(lbl);
				const ImVec4 tcol = isSel ? theme::Palette::AccentHover :
				                    hov   ? theme::Palette::TextPrimary :
				                            theme::Palette::TextMuted;
				dl->AddText(
					ImVec2(cMin.x + (colW - tsz.x) * 0.5f, cMin.y + (rowH - tsz.y) * 0.5f - 2.0f * a_m.scale),
					theme::ToU32(tcol), lbl);
				if (isSel) {
					const float indPad = colW * 0.20f;
					dl->AddRectFilled(
						ImVec2(cMin.x + indPad, rp0.y + rowH - 2.0f * a_m.scale),
						ImVec2(cMin.x + colW - indPad, rp0.y + rowH - 0.5f),
						theme::ToU32(theme::Palette::Accent));
				}
			}
			ImGui::PopFont();
			ImGui::SetCursorScreenPos(rp0);
			ImGui::Dummy(ImVec2(availW, rowH + (row == 0 ? 2.0f : 8.0f) * a_m.scale));
		}

		if (_selectedGraphicsIdx != prevIdx) {
			FlushAllFeatureEdits();
		}

		const auto& group = kGraphicsGroups[static_cast<std::size_t>(std::clamp(_selectedGraphicsIdx, 0, static_cast<int>(kGraphicsGroups.size()) - 1))];
		auto* primary = FindFeatureByName(group.primaryFeature);
		if (primary && primary->IsActive()) {
			DrawFeatureBlock(*primary, zh, true);
		} else {
			native::DrawNote(zh ? "主模块当前未激活" : "Primary module inactive");
		}

		// Secondary / hosted modules in this category presented in clean collapsible blocks (zero clutter, 100% reachable).
		for (const auto extraName : group.extraFeatures) {
			if (extraName.empty())
				continue;
			auto* extra = FindFeatureByName(extraName);
			if (!extra || !extra->IsActive())
				continue;
			const char* title = native_i18n::ResolveFeatureName(extra->GetName(), extra->GetDisplayName(), zh);
			char sid[96];
			std::snprintf(sid, sizeof(sid), "##gfx_sub_%.*s", static_cast<int>(extra->GetName().size()), extra->GetName().data());
			if (widgets::CollapsibleSection(sid, title, false)) {
				DrawFeatureBlock(*extra, zh, true);
			}
		}
	}

	void NativeOverlay::DrawSettingsTab(const theme::Metrics& a_m) noexcept
	{
		const bool zh = i18n::IsChinese();

		widgets::SectionLabel(zh ? "语言" : "LANGUAGE");
		const std::string curLang = i18n::GetLanguageMode();
		int langIdx = (curLang == "zh_CN") ? 1 : ((curLang == "en") ? 2 : 0);
		const std::array<const char*, 3> langLabels = zh ?
		                                                  std::array<const char*, 3>{ "自动", "简体中文", "English" } :
		                                                  std::array<const char*, 3>{ "Auto", "简体中文", "English" };
		if (widgets::SegmentedBar("##set_lang", langLabels, langIdx)) {
			static constexpr std::array<const char*, 3> kLangCodes{ "auto", "zh_CN", "en" };
			cs::Menu::Get().SetLanguageMode(kLangCodes[langIdx]);
		}

		widgets::SectionLabel(zh ? "界面" : "INTERFACE");
		int sideIdx = _drawerRight.load(std::memory_order_acquire) ? 1 : 0;
		const std::array<const char*, 2> sideLabels = zh ?
		                                                  std::array<const char*, 2>{ "靠左停靠", "靠右停靠" } :
		                                                  std::array<const char*, 2>{ "Dock Left", "Dock Right" };
		if (widgets::SegmentedBar("##set_drawer_side", sideLabels, sideIdx)) {
			cs::Menu::Get().SetDrawerSide(sideIdx == 1 ? "right" : "left");
		}
		ImGui::Dummy(ImVec2(0.0f, 6.0f * a_m.scale));
		static constexpr std::array<const char*, 10> kHotkeySpecs{
			"Shift+F2", "F2", "F3", "F4", "PageDown", "PageUp", "Insert", "ScrollLock", "Shift+End", "End"
		};
		const std::string curHotkey = cs::Menu::Get().GetToggleKey();
		int hkIdx = 0;
		for (int i = 0; i < static_cast<int>(kHotkeySpecs.size()); ++i) {
			if (_stricmp(curHotkey.c_str(), kHotkeySpecs[i]) == 0) {
				hkIdx = i;
				break;
			}
		}
		if (widgets::ChoiceRow("##set_hotkey", zh ? "呼出快捷键" : "Toggle Hotkey", kHotkeySpecs, hkIdx,
				zh ? "修改面板呼出快捷键，立即生效并保存" : "Change overlay toggle hotkey (saved immediately)")) {
			cs::Menu::Get().SetToggleKey(kHotkeySpecs[hkIdx]);
		}
		float scrimPct = _glassOpacity.load(std::memory_order_acquire) * 100.0f;
		if (auto r = widgets::SliderFloatRow("##set_glass", zh ? "暗幕浓度" : "Scrim Depth", scrimPct, 50.0f, 135.0f, "%.0f%%",
				zh ? "调节无界边缘暗幕的渐暗浓度，提升强光场景下的文字清晰度" : "Adjust atmospheric edge scrim opacity for text legibility",
				std::fabs(scrimPct - 100.0f) > 1.0f);
			r.changed || r.resetPressed) {
			SetGlassOpacity(r.resetPressed ? 1.00f : (scrimPct * 0.01f));
		}
		bool perfHud = _perfHudVisible.load(std::memory_order_acquire);
		if (widgets::ToggleRow("##set_perf", zh ? "性能监控 (F10)" : "Performance HUD (F10)", perfHud,
				zh ? "在屏幕右上角显示轻量 FPS、帧耗时与显存占用条" : "Show lightweight FPS, frame time, and VRAM bar at top-right")) {
			_perfHudVisible.store(perfHud, std::memory_order_release);
		}
		(void)widgets::ToggleRow("##set_keep_style", zh ? "切画质保留调色" : "Keep Style on Preset", _keepColorStyleOnPreset,
			zh ? "切换高/极致/性能画质档位时保留你当前的调色风格预设" : "Preserve your active Color Style when switching quality presets");

		// Built-in Upscaling & Frame Generation: completely hidden when an external upscaler (e.g. Upscaling Custom) is present.
		if (auto* upscaling = FindRegisteredFeatureByName("Upscaling"); upscaling && cs::compat::Find(*upscaling) == nullptr) {
			widgets::SectionLabel(zh ? "超分辨率与帧生成" : "UPSCALING & FRAME GEN");
			const auto cfg = feature_config::GetFeature("Upscaling");
			bool bootLoad = cfg && feature_config::ParseActivation(*cfg);
			if (widgets::ToggleRow("##set_upscaling_load",
					zh ? "启动时加载内置超分与帧生成" : "Load Built-in Upscaling & FG on Startup",
					bootLoad,
					zh ? "未安装独立 Upscaling Custom 时启用 CS 内置 DLSS/FSR 超分与帧生成（修改后需重启游戏生效）" :
						 "Enable CS built-in DLSS/FSR upscaling and frame generation when no standalone upscaler is installed (requires restart)")) {
				const bool wanted = bootLoad;
				const bool isZh = zh;
				cs::render::PostToFrame([wanted, isZh] {
					const auto r1 = feature_config::UpdateFeatureLoad("Upscaling", wanted);
					const auto r2 = feature_config::UpdateFeatureLoad("FrameGeneration", wanted);
					if (r1 && r2) {
						NativeOverlay::Get().AddToast(
							isZh ? "已保存超分启动项，重启游戏后生效" : "Upscaling boot setting saved (restart required)",
							2.8, ToastTone::kInfo);
					} else {
						NativeOverlay::Get().AddToast(!r1 ? r1.error : r2.error, 3.5, ToastTone::kError);
					}
				});
			}
			if (upscaling->IsActive()) {
				DrawFeatureBlock(*upscaling, zh, true);
				if (auto* fg = FindFeatureByName("FrameGeneration"); fg && fg->IsActive()) {
					if (widgets::CollapsibleSection("##set_fg_sub", zh ? "帧生成 (Frame Generation)" : "Frame Generation", true)) {
						DrawFeatureBlock(*fg, zh, true);
					}
				}
			} else if (bootLoad) {
				native::DrawNote(zh ? "已开启启动加载，重启游戏后可在此调节 DLSS / FSR 与帧生成。" :
									  "Enabled for next launch. Restart the game to configure DLSS / FSR and Frame Generation here.");
			}
		}

		widgets::SectionLabel(zh ? "预设管理" : "PRESETS");
		auto& pm = cs::PresetManager::Get();
		if (pm.List().empty())
			pm.Refresh();
		for (const auto& entry : pm.List()) {
			const bool isAct = (entry.identity == pm.activeIdentity);
			char pid[96];
			std::snprintf(pid, sizeof(pid), "##preset_%s", entry.identity.c_str());
			if (widgets::GlassButton(pid, entry.name.c_str(), isAct, ImVec2(ImGui::GetContentRegionAvail().x, 34.0f * a_m.scale))) {
				const auto chosen = entry;
				const bool keepStyle = _keepColorStyleOnPreset;
				cs::render::PostToFrame([chosen, keepStyle] {
					std::string err;
					if (cs::PresetManager::Get().Apply(chosen, err, keepStyle))
						NativeOverlay::Get().AddToast(chosen.name, 2.0, ToastTone::kSuccess);
					else
						NativeOverlay::Get().AddToast(err, 3.5, ToastTone::kError);
				});
			}
			ImGui::Dummy(ImVec2(0.0f, 4.0f * a_m.scale));
		}

		ImGui::Dummy(ImVec2(0.0f, 6.0f * a_m.scale));
		if (widgets::GlassButton("##set_save_preset", zh ? "+ 保存当前预设" : "+ Save Current Preset", false, ImVec2(ImGui::GetContentRegionAvail().x, 34.0f * a_m.scale))) {
			_saveNameBuf[0] = '\0';
			ImGui::OpenPopup("##save_preset_popup");
		}
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * a_m.scale, 12.0f * a_m.scale));
		ImGui::PushStyleColor(ImGuiCol_PopupBg, theme::Palette::GlassDeep);
		ImGui::PushStyleColor(ImGuiCol_Border, theme::Palette::HairlineHi);
		if (ImGui::BeginPopup("##save_preset_popup")) {
			ImGui::PushFont(_fontRegular, a_m.FontValue());
			ImGui::TextColored(theme::Palette::TextPrimary, "%s", zh ? "预设名称" : "Preset Name");
			ImGui::Dummy(ImVec2(0.0f, 6.0f * a_m.scale));
			ImGui::SetNextItemWidth(220.0f * a_m.scale);
			ImGui::InputText("##preset_name_in", _saveNameBuf, sizeof(_saveNameBuf));
			ImGui::Dummy(ImVec2(0.0f, 6.0f * a_m.scale));
			if (widgets::GlassButton("##preset_save_ok", zh ? "保存" : "Save", true, ImVec2(100.0f * a_m.scale, 30.0f * a_m.scale))) {
				std::string err;
				const auto path = std::filesystem::path("Data\\F4SE\\Plugins\\FO4CommunityShaders\\Presets") / (std::string(_saveNameBuf) + ".toml");
				if (pm.Save(path, _saveNameBuf, err, true)) {
					pm.Refresh();
					AddToast(zh ? "预设已保存" : "Preset saved", 2.4, ToastTone::kSuccess);
					ImGui::CloseCurrentPopup();
				} else {
					AddToast(err, 3.5, ToastTone::kError);
				}
			}
			ImGui::PopFont();
			ImGui::EndPopup();
		}
		ImGui::PopStyleColor(2);
		ImGui::PopStyleVar();

		widgets::SectionLabel(zh ? "高级" : "ADVANCED");
		bool dev = cs::Menu::Get().IsDeveloperMode();
		if (widgets::ToggleRow("##set_dev", zh ? "开发者模式" : "Developer Mode", dev,
				zh ? "显示 GPU 耗时分析与着色器缓存工具" : "Show GPU profiler & shader cache tools")) {
			cs::Menu::Get().SetDeveloperMode(dev);
		}
	}

	void NativeOverlay::DrawDeveloperTab(const theme::Metrics& a_m) noexcept
	{
		const bool zh = i18n::IsChinese();

		widgets::SectionLabel(zh ? "缓存工具" : "CACHE");
		if (widgets::GlassButton("##dev_clear_cache", zh ? "清空着色器缓存" : "Clear Shader Cache", false, ImVec2(ImGui::GetContentRegionAvail().x, 34.0f * a_m.scale))) {
			cs::render::PostToFrame([] {
				if (const auto r = cs::engine::ClearShaderCache(cs::engine::ShaderCacheScope::kMemoryAndDisk); r.succeeded)
					NativeOverlay::Get().AddToast("Shader cache cleared", 2.5, ToastTone::kSuccess);
				else
					NativeOverlay::Get().AddToast(r.error, 3.5, ToastTone::kError);
			});
		}

		widgets::SectionLabel(zh ? "GPU PASS 耗时" : "GPU PASSES");
		auto results = cs::render::profiling::GetProfiler().GetResults();
		std::sort(results.begin(), results.end(), [](const auto& a, const auto& b) {
			return a.gpuTimeMs > b.gpuTimeMs;
		});

		const float availW = ImGui::GetContentRegionAvail().x;
		auto* dl = ImGui::GetWindowDrawList();
		int shown = 0;
		for (const auto& r : results) {
			if (!r.valid || r.gpuTimeMs <= 0.001f || shown >= 14)
				continue;
			++shown;
			const ImVec2 p0 = ImGui::GetCursorScreenPos();
			const float rowH = 26.0f * a_m.scale;

			char msBuf[24];
			std::snprintf(msBuf, sizeof(msBuf), "%.2f ms", static_cast<double>(r.gpuTimeMs));
			ImGui::PushFont(_fontRegular, a_m.FontSmall());
			const ImVec2 msz = ImGui::CalcTextSize(msBuf);
			dl->AddText(p0, theme::ToU32(theme::Palette::TextBody), r.name.c_str());
			dl->AddText(ImVec2(p0.x + availW - msz.x, p0.y), theme::ToU32(theme::Palette::TextPrimary), msBuf);
			ImGui::PopFont();

			const float frac = std::clamp(r.gpuTimeMs / 3.0f, 0.0f, 1.0f);
			const float barY = p0.y + 18.0f * a_m.scale;
			dl->AddLine(ImVec2(p0.x, barY), ImVec2(p0.x + availW, barY), theme::ToU32(theme::Palette::TrackBg), 1.0f * a_m.scale);
			dl->AddLine(ImVec2(p0.x, barY), ImVec2(p0.x + availW * frac, barY), theme::ToU32(theme::Palette::Accent), 1.5f * a_m.scale);
			ImGui::Dummy(ImVec2(availW, rowH));
		}
	}

	void NativeOverlay::DrawPerfCapsule(const theme::Metrics& a_m) noexcept
	{
		const float margin = 28.0f * a_m.scale;
		char text[96]{};
		if (_vramBudgetGB > 0.1f) {
			std::snprintf(text, sizeof(text), "%.0f FPS   ·   %.1f MS   ·   %.1f GB",
				static_cast<double>(_smoothFps), static_cast<double>(_smoothFrameMs), static_cast<double>(_vramUsedGB));
		} else {
			std::snprintf(text, sizeof(text), "%.0f FPS   ·   %.1f MS",
				static_cast<double>(_smoothFps), static_cast<double>(_smoothFrameMs));
		}

		ImGui::PushFont(_fontRegular, a_m.FontSmall());
		const ImVec2 tsz = ImGui::CalcTextSize(text);
		ImGui::PopFont();

		const float padX = 16.0f * a_m.scale;
		const float padY = 8.0f * a_m.scale;
		const float w = tsz.x + padX * 2.0f + 12.0f * a_m.scale;
		const float h = tsz.y + padY * 2.0f;

		const bool dockLeft = _open.load(std::memory_order_acquire) &&
		                      _mode.load(std::memory_order_acquire) == Mode::kDrawer &&
		                      _drawerRight.load(std::memory_order_acquire);
		const float posX = dockLeft ? margin : (static_cast<float>(_bbWidth) - w - margin);
		ImGui::SetNextWindowPos(ImVec2(posX, margin), ImGuiCond_Always);
		ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
		if (ImGui::Begin("##cs_perf_capsule", nullptr,
				ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings |
					ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoInputs)) {
			const ImVec2 p0 = ImGui::GetWindowPos();
			const ImVec2 p1(p0.x + w, p0.y + h);
			auto* dl = ImGui::GetWindowDrawList();
			widgets::DrawGlassPanel(dl, p0, p1, 0.0f, 0.56f, false);

			const ImVec4 dotCol = _smoothFps >= 55.0f ? theme::Palette::StatusOk :
			                      _smoothFps >= 35.0f ? theme::Palette::StatusWarn :
			                                            theme::Palette::StatusErr;
			const ImVec2 c(p0.x + padX, (p0.y + p1.y) * 0.5f);
			const float r = 3.2f * a_m.scale;
			const ImVec2 pts[4]{ ImVec2(c.x, c.y - r), ImVec2(c.x + r, c.y), ImVec2(c.x, c.y + r), ImVec2(c.x - r, c.y) };
			dl->AddConvexPolyFilled(pts, 4, theme::ToU32(dotCol));

			ImGui::PushFont(_fontRegular, a_m.FontSmall());
			dl->AddText(ImVec2(p0.x + padX + 10.0f * a_m.scale, p0.y + padY), theme::ToU32(theme::Palette::TextPrimary), text);
			ImGui::PopFont();
		}
		ImGui::End();
		ImGui::PopStyleVar();
	}

	void NativeOverlay::DrawBypassCapsule(const theme::Metrics& a_m) noexcept
	{
		const bool zh = i18n::IsChinese();
		const char* text = zh ? "原版画面对比  ·  CS 已暂停   (SHIFT+F3 恢复)" : "VANILLA COMPARE  ·  CS PAUSED   (SHIFT+F3)";
		ImGui::PushFont(_fontRegular, a_m.FontSmall());
		const ImVec2 tsz = ImGui::CalcTextSize(text);
		ImGui::PopFont();

		const float padX = 16.0f * a_m.scale;
		const float padY = 7.0f * a_m.scale;
		const float w = tsz.x + padX * 2.0f + 12.0f * a_m.scale;
		const float h = tsz.y + padY * 2.0f;
		const float x = (static_cast<float>(_bbWidth) - w) * 0.5f;
		const float y = 24.0f * a_m.scale;

		ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Always);
		ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
		if (ImGui::Begin("##cs_bypass_capsule", nullptr,
				ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings |
					ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoInputs)) {
			const ImVec2 p0 = ImGui::GetWindowPos();
			const ImVec2 p1(p0.x + w, p0.y + h);
			auto* dl = ImGui::GetWindowDrawList();
			widgets::DrawGlassPanel(dl, p0, p1, 0.0f, 0.62f, true);

			const ImVec2 c(p0.x + padX, (p0.y + p1.y) * 0.5f);
			const float r = 3.2f * a_m.scale;
			const ImVec2 pts[4]{ ImVec2(c.x, c.y - r), ImVec2(c.x + r, c.y), ImVec2(c.x, c.y + r), ImVec2(c.x - r, c.y) };
			dl->AddConvexPolyFilled(pts, 4, theme::ToU32(theme::Palette::GoldAccent));

			ImGui::PushFont(_fontRegular, a_m.FontSmall());
			dl->AddText(ImVec2(p0.x + padX + 10.0f * a_m.scale, p0.y + padY), theme::ToU32(theme::Palette::TextPrimary), text);
			ImGui::PopFont();
		}
		ImGui::End();
		ImGui::PopStyleVar();
	}

	void NativeOverlay::DrawShaderCompileCapsule(const theme::Metrics& a_m) noexcept
	{
		const bool zh = i18n::IsChinese();
		const auto& b = _compileState.batch;
		const bool ready = (_compileState.phase == host::ShaderCompilePhase::kReady);
		const std::uint32_t finished = b.FinishedTasks();
		const float frac = (b.totalTasks > 0u) ? std::clamp(static_cast<float>(finished) / static_cast<float>(b.totalTasks), 0.0f, 1.0f) : 1.0f;

		char msg[128]{};
		if (ready) {
			std::snprintf(msg, sizeof(msg), zh ? "着色器已就绪  (%u)" : "SHADERS READY  (%u)", b.totalTasks);
		} else {
			std::snprintf(msg, sizeof(msg), zh ? "正在编译着色器   %u / %u" : "COMPILING SHADERS   %u / %u", finished, b.totalTasks);
		}

		const float w = 280.0f * a_m.scale;
		const float h = 44.0f * a_m.scale;
		const float x = (static_cast<float>(_bbWidth) - w) * 0.5f;
		const float y = static_cast<float>(_bbHeight) - h - 32.0f * a_m.scale;

		ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Always);
		ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
		if (ImGui::Begin("##cs_compile_capsule", nullptr,
				ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings |
					ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoInputs)) {
			const ImVec2 p0 = ImGui::GetWindowPos();
			const ImVec2 p1(p0.x + w, p0.y + h);
			auto* dl = ImGui::GetWindowDrawList();
			widgets::DrawGlassPanel(dl, p0, p1, 0.0f, 0.68f, false);

			ImGui::PushFont(_fontRegular, a_m.FontSmall());
			const ImVec2 tsz = ImGui::CalcTextSize(msg);
			dl->AddText(ImVec2(p0.x + (w - tsz.x) * 0.5f, p0.y + 10.0f * a_m.scale), theme::ToU32(theme::Palette::TextPrimary), msg);
			ImGui::PopFont();

			const float barPad = 18.0f * a_m.scale;
			const float barY = p1.y - 10.0f * a_m.scale;
			const float barW = w - barPad * 2.0f;
			dl->AddLine(ImVec2(p0.x + barPad, barY), ImVec2(p0.x + barPad + barW, barY), theme::ToU32(theme::Palette::TrackBg), 1.0f * a_m.scale);
			dl->AddLine(
				ImVec2(p0.x + barPad, barY),
				ImVec2(p0.x + barPad + barW * frac, barY),
				theme::ToU32(ready ? theme::Palette::StatusOk : theme::Palette::Accent),
				1.5f * a_m.scale);
		}
		ImGui::End();
		ImGui::PopStyleVar();
	}

	void NativeOverlay::DrawToasts(const theme::Metrics& a_m, float a_dt) noexcept
	{
		std::vector<ToastItem> snapshot;
		{
			std::scoped_lock lock(_toastMutex);
			for (auto& t : _toasts)
				t.remainingSec -= a_dt;
			std::erase_if(_toasts, [](const ToastItem& t) { return t.remainingSec <= 0.0; });
			snapshot = _toasts;
		}
		if (snapshot.empty())
			return;

		auto* dl = ImGui::GetForegroundDrawList();
		const float margin = 28.0f * a_m.scale;
		float y = static_cast<float>(_bbHeight) - margin;
		if (_open.load(std::memory_order_acquire) && _mode.load(std::memory_order_acquire) == Mode::kFilmstrip) {
			y -= 340.0f * a_m.scale;
		}

		for (auto it = snapshot.rbegin(); it != snapshot.rend(); ++it) {
			const float fadeIn = std::clamp(static_cast<float>((it->totalSec - it->remainingSec) / 0.16), 0.0f, 1.0f);
			const float fadeOut = std::clamp(static_cast<float>(it->remainingSec / 0.25), 0.0f, 1.0f);
			const float alpha = fadeIn * fadeOut;

			ImGui::PushFont(_fontRegular, a_m.FontSmall());
			const ImVec2 tsz = ImGui::CalcTextSize(it->text.c_str());
			const float padX = 16.0f * a_m.scale;
			const float padY = 8.0f * a_m.scale;
			const float w = tsz.x + padX * 2.0f + 10.0f * a_m.scale;
			const float h = tsz.y + padY * 2.0f;
			y -= h;

			const bool toastLeft = _open.load(std::memory_order_acquire) &&
			                       _mode.load(std::memory_order_acquire) == Mode::kDrawer &&
			                       _drawerRight.load(std::memory_order_acquire);
			const ImVec2 p0(toastLeft ? margin : (static_cast<float>(_bbWidth) - margin - w), y);
			const ImVec2 p1(p0.x + w, p0.y + h);
			widgets::DrawGlassPanel(dl, p0, p1, 0.0f, 0.68f * alpha, false);

			const ImVec4 dotCol = it->tone == ToastTone::kSuccess ? theme::Palette::StatusOk :
			                      it->tone == ToastTone::kWarning ? theme::Palette::StatusWarn :
			                      it->tone == ToastTone::kError   ? theme::Palette::StatusErr :
			                                                        theme::Palette::Accent;
			dl->AddRectFilled(p0, ImVec2(p0.x + 2.0f * a_m.scale, p1.y), theme::ToU32(dotCol, alpha));
			dl->AddText(ImVec2(p0.x + padX, p0.y + padY), theme::ToU32(theme::Palette::TextPrimary, alpha), it->text.c_str());
			ImGui::PopFont();
			y -= 8.0f * a_m.scale;
		}
	}

	void NativeOverlay::DrawEditorialCursor(const theme::Metrics& a_m) noexcept
	{
		const ImVec2 pos = ImGui::GetIO().MousePos;
		if (pos.x < -1000.0f || pos.y < -1000.0f)
			return;

		auto* dl = ImGui::GetForegroundDrawList();
		const float s = a_m.scale;
		const ImGuiMouseCursor cursor = ImGui::GetMouseCursor();

		if (cursor == ImGuiMouseCursor_ResizeEW) {
			// Crisp split-screen horizontal drag arrows `< | >`
			const ImU32 dark = IM_COL32(6, 7, 9, 220);
			const ImU32 ivory = theme::ToU32(theme::Palette::AccentHover);
			const float w = 10.0f * s;
			const float h = 5.0f * s;
			dl->AddLine(ImVec2(pos.x, pos.y - 7.0f * s), ImVec2(pos.x, pos.y + 7.0f * s), dark, 3.6f * s);
			dl->AddLine(ImVec2(pos.x, pos.y - 7.0f * s), ImVec2(pos.x, pos.y + 7.0f * s), ivory, 1.6f * s);
			dl->AddLine(ImVec2(pos.x - w, pos.y), ImVec2(pos.x - 4.0f * s, pos.y - h), ivory, 1.6f * s);
			dl->AddLine(ImVec2(pos.x - w, pos.y), ImVec2(pos.x - 4.0f * s, pos.y + h), ivory, 1.6f * s);
			dl->AddLine(ImVec2(pos.x + w, pos.y), ImVec2(pos.x + 4.0f * s, pos.y - h), ivory, 1.6f * s);
			dl->AddLine(ImVec2(pos.x + w, pos.y), ImVec2(pos.x + 4.0f * s, pos.y + h), ivory, 1.6f * s);
			return;
		}

		if (cursor == ImGuiMouseCursor_TextInput) {
			const ImU32 dark = IM_COL32(6, 7, 9, 210);
			const ImU32 ivory = theme::ToU32(theme::Palette::AccentHover);
			const float h = 8.5f * s;
			dl->AddLine(ImVec2(pos.x, pos.y - h), ImVec2(pos.x, pos.y + h), dark, 3.4f * s);
			dl->AddLine(ImVec2(pos.x, pos.y - h), ImVec2(pos.x, pos.y + h), ivory, 1.5f * s);
			dl->AddLine(ImVec2(pos.x - 3.5f * s, pos.y - h), ImVec2(pos.x + 3.5f * s, pos.y - h), ivory, 1.5f * s);
			dl->AddLine(ImVec2(pos.x - 3.5f * s, pos.y + h), ImVec2(pos.x + 3.5f * s, pos.y + h), ivory, 1.5f * s);
			return;
		}

		// Razor-sharp Concept 1 geometric arrow pointer (pure warm ivory with crisp obsidian shadow outline).
		const bool isHand = (cursor == ImGuiMouseCursor_Hand);
		const ImVec2 tip = pos;
		const ImVec2 pLeft(tip.x, tip.y + 17.5f * s);
		const ImVec2 pNotch(tip.x + 4.6f * s, tip.y + 13.0f * s);
		const ImVec2 pRight(tip.x + 12.2f * s, tip.y + 12.6f * s);

		const ImVec2 triA[3]{ tip, pLeft, pNotch };
		const ImVec2 triB[3]{ tip, pNotch, pRight };
		const ImVec2 outline[4]{ tip, pLeft, pNotch, pRight };

		// Soft offset shadow for effortless visibility over both bright sky and dark forest.
		const ImVec2 sh(1.2f * s, 1.8f * s);
		const ImVec2 shA[3]{ ImVec2(tip.x + sh.x, tip.y + sh.y), ImVec2(pLeft.x + sh.x, pLeft.y + sh.y), ImVec2(pNotch.x + sh.x, pNotch.y + sh.y) };
		const ImVec2 shB[3]{ ImVec2(tip.x + sh.x, tip.y + sh.y), ImVec2(pNotch.x + sh.x, pNotch.y + sh.y), ImVec2(pRight.x + sh.x, pRight.y + sh.y) };
		dl->AddTriangleFilled(shA[0], shA[1], shA[2], IM_COL32(0, 0, 0, 125));
		dl->AddTriangleFilled(shB[0], shB[1], shB[2], IM_COL32(0, 0, 0, 125));

		const ImU32 fillCol = isHand ? theme::ToU32(theme::Palette::AccentHover) : theme::ToU32(theme::Palette::Accent);
		dl->AddTriangleFilled(triA[0], triA[1], triA[2], fillCol);
		dl->AddTriangleFilled(triB[0], triB[1], triB[2], fillCol);
		dl->AddPolyline(outline, 4, IM_COL32(8, 10, 14, 240), ImDrawFlags_Closed, 1.35f * s);

		// Subtle warm gold micro-diamond accent next to pointer when hovering an interactive control.
		if (isHand) {
			const ImVec2 dc(tip.x + 11.5f * s, tip.y + 18.0f * s);
			const float dr = 2.4f * s;
			const ImVec2 dpts[4]{ ImVec2(dc.x, dc.y - dr), ImVec2(dc.x + dr, dc.y), ImVec2(dc.x, dc.y + dr), ImVec2(dc.x - dr, dc.y) };
			dl->AddConvexPolyFilled(dpts, 4, theme::ToU32(theme::Palette::GoldAccent));
		}
	}
}
