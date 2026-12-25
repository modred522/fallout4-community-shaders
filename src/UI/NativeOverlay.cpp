#include "UI/NativeOverlay.h"

#include "Feature.h"
#include "Log.h"
#include "Menu/I18n.h"
#include "Menu/Menu.h"
#include "PostProcessing.h"
#include "Render/Annotation.h"
#include "Render/FrameDispatcher.h"
#include "Render/FrameProfiler.h"
#include "Render/ShaderCompileGate.h"
#include "Render/ShaderVariantCompilation.h"
#include "UI/Panel.h"
#include "UI/StyleGallery.h"
#include "UI/Widgets.h"

#include <DirectXTex.h>
#include <RE/B/BSInputDeviceManager.h>
#include <RE/C/ControlMap.h>
#include <detours/detours.h>
#include <dxgi1_4.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cfloat>
#include <cmath>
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

		[[nodiscard]] bool Held(int a_vk) noexcept { return ((GetKeyState(a_vk) | GetAsyncKeyState(a_vk)) & 0x8000) != 0; }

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
			std::string display{ "Shift+F2" };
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
				keyName = "Ins";
			} else if (rem == "DELETE" || rem == "DEL") {
				vk = VK_DELETE;
				keyName = "Del";
			} else if (rem == "HOME") {
				vk = VK_HOME;
				keyName = "Home";
			} else if (rem == "END") {
				vk = VK_END;
				keyName = "End";
			} else if (rem == "PAGEUP" || rem == "PGUP") {
				vk = VK_PRIOR;
				keyName = "PgUp";
			} else if (rem == "PAGEDOWN" || rem == "PGDN") {
				vk = VK_NEXT;
				keyName = "PgDn";
			} else if (rem == "PAUSE") {
				vk = VK_PAUSE;
				keyName = "Pause";
			} else if (rem == "SCROLLLOCK") {
				vk = VK_SCROLL;
				keyName = "ScrLk";
			} else if (rem == "BACKSPACE") {
				vk = VK_BACK;
				keyName = "Backspace";
			}

			if (vk == 0)
				return out;

			out.vk = vk;
			out.mods = mods;
			out.display.clear();
			if (mods & 2u)
				out.display += "Ctrl+";
			if (mods & 4u)
				out.display += "Alt+";
			if (mods & 1u)
				out.display += "Shift+";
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

		constexpr const wchar_t* kStyleAtlasRelPath =
			L"Data\\F4SE\\Plugins\\FO4CommunityShaders\\PostProcessing\\Previews\\styles_atlas.png";

		// Height of the style strip along the bottom, at the 1080p base.
		constexpr float kStripHeight = 330.0f;

		// A line of text on a small frosted plate, with a mark in the colour of its state.
		struct Badge
		{
			std::string text;
			ImVec4 mark;
			float alpha = 1.0f;
			bool gold = false;
			// 0..1 draws a progress line along the bottom.
			float progress = -1.0f;
			float wrap = 0.0f;
		};

		[[nodiscard]] ImVec2 BadgeSize(const Badge& a_badge)
		{
			const auto& ctx = widgets::GetFrameContext();
			const float s = ctx.metrics.scale;
			const float size = ctx.metrics.FontSmall();
			const float width = (std::min)(widgets::Measure(ctx.regularFont, size, a_badge.text).x, a_badge.wrap > 0.0f ? a_badge.wrap : FLT_MAX);
			const float height = widgets::Paragraph(nullptr, size, {}, 0, a_badge.text, width);
			return ImVec2(width + 42.0f * s, height + (a_badge.progress >= 0.0f ? 24.0f : 16.0f) * s);
		}

		void DrawBadge(ImDrawList* a_dl, const ImVec2& a_min, const Badge& a_badge)
		{
			const auto& ctx = widgets::GetFrameContext();
			const float s = ctx.metrics.scale;
			const float size = ctx.metrics.FontSmall();
			const ImVec2 box = BadgeSize(a_badge);
			const ImVec2 lo(std::floor(a_min.x), std::floor(a_min.y));
			const ImVec2 hi(lo.x + box.x, lo.y + box.y);
			widgets::DrawGlassPanel(a_dl, lo, hi, 0.66f, a_badge.gold, a_badge.alpha);
			a_dl->AddRectFilled(ImVec2(lo.x + 14.0f * s, lo.y + 8.0f * s + size * 0.18f), ImVec2(lo.x + 17.0f * s, lo.y + 8.0f * s + size * 0.96f), theme::ToU32(a_badge.mark, a_badge.alpha));
			widgets::Paragraph(a_dl, size, ImVec2(lo.x + 26.0f * s, lo.y + 8.0f * s), theme::ToU32(theme::Palette::TextPrimary, a_badge.alpha), a_badge.text, box.x - 42.0f * s);
			if (a_badge.progress >= 0.0f) {
				const float y = hi.y - 9.0f * s;
				const float x0 = lo.x + 14.0f * s;
				const float x1 = hi.x - 14.0f * s;
				a_dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, y + 2.0f * s), theme::ToU32(theme::Palette::TrackBg, a_badge.alpha));
				a_dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + (x1 - x0) * std::clamp(a_badge.progress, 0.0f, 1.0f), y + 2.0f * s), theme::ToU32(a_badge.mark, a_badge.alpha));
			}
		}
	}

	NativeOverlay& NativeOverlay::Get() noexcept
	{
		static NativeOverlay instance;
		return instance;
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
		io.MouseDrawCursor = false;  // DrawCursor draws ours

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
		L->info("NativeOverlay ready (press {} to open the panel, F10 for the performance readout).", GetToggleKeyLabel());
	}

	void NativeOverlay::LoadFonts() noexcept
	{
		auto& io = ImGui::GetIO();
		io.Fonts->Clear();
		const auto exists = [](const char* a_path) {
			std::error_code error;
			return std::filesystem::is_regular_file(a_path, error);
		};
		// Latin from the first font found, everything else from the first Chinese font found.
		const auto load = [&](std::initializer_list<const char*> a_latin, std::initializer_list<const char*> a_chinese) -> ImFont* {
			static constexpr ImWchar kLatin[] = { 0x0020, 0x007E, 0 };
			ImFontConfig config{};
			config.OversampleH = 2;
			config.OversampleV = 2;
			config.PixelSnapH = true;
			ImFont* font = nullptr;
			if (const auto latin = std::ranges::find_if(a_latin, exists); latin != a_latin.end())
				font = io.Fonts->AddFontFromFileTTF(*latin, 16.0f, &config);
			if (const auto chinese = std::ranges::find_if(a_chinese, exists); chinese != a_chinese.end()) {
				config.MergeMode = font != nullptr;
				config.GlyphExcludeRanges = font ? kLatin : nullptr;
				auto* added = io.Fonts->AddFontFromFileTTF(*chinese, 16.0f, &config);
				font = font ? font : added;
			}
			return font;
		};
		_fontRegular = load({ "C:\\Windows\\Fonts\\segoeui.ttf" }, { "C:\\Windows\\Fonts\\msyh.ttc", "C:\\Windows\\Fonts\\Deng.ttf" });
		if (!_fontRegular)
			_fontRegular = io.Fonts->AddFontDefault();
		_fontTitle = load({ "C:\\Windows\\Fonts\\seguisb.ttf", "C:\\Windows\\Fonts\\segoeui.ttf" }, { "C:\\Windows\\Fonts\\msyh.ttc", "C:\\Windows\\Fonts\\Deng.ttf" });
		if (!_fontTitle)
			_fontTitle = _fontRegular;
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
		// The panel draws its own pointer; two at once would show over borderless windows.
		if (a_visible)
			SetCursor(nullptr);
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
		if (Held(VK_SHIFT))
			curMods |= 1u;
		if (Held(VK_CONTROL))
			curMods |= 2u;
		if (Held(VK_MENU))
			curMods |= 4u;
		return curMods == wantMods;
	}

	// ---- state ----

	void NativeOverlay::SetOpen(bool a_open) noexcept
	{
		if (_open.exchange(a_open, std::memory_order_acq_rel) == a_open)
			return;
		_peek.store(false, std::memory_order_release);
		if (!a_open)
			Panel::CommitAllEdits();
		SyncInputIsolation(a_open);
	}

	void NativeOverlay::SetMode(Mode a_mode) noexcept
	{
		if (_mode.exchange(a_mode, std::memory_order_acq_rel) != a_mode && a_mode == Mode::kFilmstrip)
			StyleGallery::Get().ShowActive();
	}

	bool NativeOverlay::SelectPageById(std::string_view a_id) noexcept
	{
		if (a_id == "styles" || a_id == "filmstrip" || a_id == "presets") {
			SetMode(Mode::kFilmstrip);
			return true;
		}
		if (!Panel::Get().SelectPage(a_id))
			return false;
		SetMode(Mode::kDrawer);
		return true;
	}

	void NativeOverlay::ToggleGlobalBypass() noexcept
	{
		cs::render::PostToFrame([bypass = !cs::FeatureManager::Get().IsGlobalBypassActive()] {
			cs::FeatureManager::Get().SetGlobalBypass(bypass);
			NativeOverlay::Get().AddToast(bypass ? i18n::Tr("Showing the original game; settings are kept", "正在显示原版画面，设置已保留") : i18n::Tr("Community Shaders effects are back on", "Community Shaders 效果已恢复"),
				2.4, bypass ? ToastTone::kWarning : ToastTone::kSuccess);
		});
	}

	void NativeOverlay::AddToast(std::string a_text, double a_durationSec, ToastTone a_tone) noexcept
	{
		if (a_text.empty())
			return;
		std::scoped_lock lock(_toastMutex);
		if (_toasts.size() >= 4)
			_toasts.erase(_toasts.begin());
		const double duration = std::clamp(a_durationSec, 1.2, 8.0);
		_toasts.push_back(ToastItem{ std::move(a_text), a_tone, duration, duration });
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

	// ---- input ----

	bool NativeOverlay::OnKeyDown(WPARAM a_key) noexcept
	{
		if (MatchesToggleHotkey(a_key)) {
			ToggleOpen();
			return true;
		}
		if (a_key == VK_F10) {
			cs::render::PostToFrame([visible = !IsPerfHudVisible()] { cs::Menu::Get().SetPerformanceReadout(visible); });
			return true;
		}
		// The original game against ours, with the panel open or closed.
		if (a_key == VK_F3 && Held(VK_SHIFT) && !Held(VK_CONTROL) && !Held(VK_MENU)) {
			ToggleGlobalBypass();
			return true;
		}
		if (!IsOpen())
			return false;
		if (a_key == VK_ESCAPE) {
			// What is open inside the panel closes first; ImGui needs the key too, for a text field.
			if (_escapeClosesItem.load(std::memory_order_acquire)) {
				_escapePressed.store(true, std::memory_order_release);
				return false;
			}
			if (GetMode() == Mode::kFilmstrip)
				SetMode(Mode::kDrawer);
			else
				SetOpen(false);
			return true;
		}
		if (a_key == 'F' && Held(VK_CONTROL) && !Held(VK_MENU)) {
			SetMode(Mode::kDrawer);
			Panel::Get().FocusSearch();
			return true;
		}
		if (a_key == VK_SPACE && !_typing.load(std::memory_order_acquire)) {
			_peek.store(true, std::memory_order_release);
			return true;
		}
		return false;
	}

	LRESULT NativeOverlay::OnWndProc(HWND a_hwnd, UINT a_msg, WPARAM a_wParam, LPARAM a_lParam) noexcept
	{
		if (_ready.load(std::memory_order_acquire) && a_hwnd == _hwnd) {
			if (a_msg == kMsgSyncCursor) {
				ApplyOsCursorOnWndThread(a_wParam != 0);
				return 0;
			}
			const bool isRepeat = (a_lParam & (1LL << 30)) != 0;
			if ((a_msg == WM_KEYDOWN || a_msg == WM_SYSKEYDOWN) && !isRepeat && OnKeyDown(a_wParam))
				return 0;
			if (a_msg == WM_KEYUP && a_wParam == VK_SPACE && _peek.exchange(false, std::memory_order_acq_rel))
				return 0;

			if (_open.load(std::memory_order_acquire)) {
				if (a_msg == WM_SETCURSOR && LOWORD(a_lParam) == HTCLIENT) {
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

	// ---- the frame ----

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
		const bool open = _open.load(std::memory_order_acquire);
		const bool shown = open || _reveal > 0.0f;
		bool badges = _perfHudVisible.load(std::memory_order_acquire) || cs::FeatureManager::Get().IsGlobalBypassActive() || _compileState.phase != host::ShaderCompilePhase::kHidden;
		if (auto* post = cs::features::PostProcessing::GetSingleton(); post && post->IsEnabled())
			badges |= post->IsSplitCompareEnabled();
		{
			std::scoped_lock lock(_toastMutex);
			badges |= !_toasts.empty();
		}

		if (shown || badges) {
			std::scoped_lock lock(_renderMutex);
			if (EnsureBackBuffer(a_swapChain)) {
				const cs::render::annotation::ScopedEvent event("Interface::Panel");
				winrt::com_ptr<ID3D11Texture2D> backBuffer;
				ID3D11ShaderResourceView* blurSRV = nullptr;
				if (SUCCEEDED(a_swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.put()))) && backBuffer)
					blurSRV = _blur.Update(_device, _context, backBuffer.get());

				if (open)
					EnsureStyleAtlas();

				ID3D11RenderTargetView* savedRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
				ID3D11DepthStencilView* savedDSV = nullptr;
				_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRTVs, &savedDSV);

				ID3D11RenderTargetView* rtv = _backBufferRTV.get();
				_context->OMSetRenderTargets(1, &rtv, nullptr);

				ImGui::SetCurrentContext(_imguiCtx);
				auto& io = ImGui::GetIO();
				// Keys and buttons released while the panel was closed never reached ImGui.
				if (open && !_wasOpen) {
					io.ClearInputKeys();
					io.ClearInputMouse();
				}
				_wasOpen = open;
				ImGui_ImplDX11_NewFrame();
				ImGui_ImplWin32_NewFrame();
				io.DisplaySize = ImVec2(static_cast<float>(_bbWidth), static_cast<float>(_bbHeight));
				// Read the pointer directly, so it is right on the first frame and across focus changes.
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
		const auto& menu = cs::Menu::Get();
		const theme::Metrics metrics{ .scale = std::clamp(static_cast<float>(_bbHeight) / 1080.0f, 0.88f, 2.0f) * menu.GetInterfaceScale() };
		theme::ApplyImGuiStyle(metrics);
		widgets::SetFrameContext({ .metrics = metrics,
			.regularFont = _fontRegular,
			.titleFont = _fontTitle,
			.blurSRV = a_blurSRV,
			.displaySize = ImVec2(static_cast<float>(_bbWidth), static_cast<float>(_bbHeight)),
			.backdrop = menu.GetBackdrop(),
			.isChinese = i18n::IsChinese(),
			.fadeOnDrag = menu.FadesWhileDragging(),
			.deltaTime = a_dt });

		const bool open = _open.load(std::memory_order_acquire);
		if (_peek.load(std::memory_order_acquire) && !ImGui::IsMouseDown(ImGuiMouseButton_Left) && (GetAsyncKeyState(VK_SPACE) & 0x8000) == 0)
			_peek.store(false, std::memory_order_release);
		const bool peek = _peek.load(std::memory_order_acquire);
		const float target = open && !peek ? 1.0f : 0.0f;
		_reveal += (target - _reveal) * (1.0f - std::exp(-22.0f * std::clamp(a_dt, 0.0005f, 0.05f)));
		if (std::fabs(target - _reveal) < 0.02f)
			_reveal = target;

		const bool readout = _perfHudVisible.load(std::memory_order_acquire);
		if (readout || (open && Panel::Get().ShowsDeveloperPage()))
			cs::render::profiling::KeepActive(4);

		if (_escapePressed.exchange(false, std::memory_order_acq_rel)) {
			if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
				ImGui::ClosePopupToLevel(0, false);
			else if (!ImGui::GetIO().WantTextInput)
				Panel::Get().ClearSearch();
		}

		DrawSplitScreen();
		if (_reveal > 0.0f) {
			const theme::AlphaScope alpha(_reveal);
			if (GetMode() == Mode::kFilmstrip) {
				if (!StyleGallery::Get().DrawStrip(_styleAtlasSRV.get()))
					SetMode(Mode::kDrawer);
			} else {
				Panel::Get().Draw({ .fps = _smoothFps, .frameMs = _smoothFrameMs, .vramGB = _vramUsedGB, .vramKnown = _vramBudgetGB > 0.1f, .right = IsDrawerRight(), .styleAtlas = _styleAtlasSRV.get() });
			}
		}
		const bool typing = ImGui::GetIO().WantTextInput;
		_typing.store(typing, std::memory_order_release);
		_escapeClosesItem.store(typing || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) || (GetMode() == Mode::kDrawer && Panel::Get().IsSearching()), std::memory_order_release);

		if (!peek) {
			DrawStatusBadges(metrics, readout);
			DrawToasts(metrics, a_dt);
		}
		if (open && !peek)
			DrawCursor(metrics);
	}

	std::pair<float, float> NativeOverlay::FreeSpan(const theme::Metrics& a_m) const noexcept
	{
		const float width = static_cast<float>(_bbWidth);
		if (_reveal <= 0.0f || GetMode() == Mode::kFilmstrip)
			return { 0.0f, width };
		const float taken = (std::min)(a_m.PanelWidth() + a_m.PanelFade() * 0.6f, width * 0.6f);
		return IsDrawerRight() ? std::pair{ 0.0f, width - taken } : std::pair{ taken, width };
	}

	void NativeOverlay::DrawSplitScreen() noexcept
	{
		auto* post = cs::features::PostProcessing::GetSingleton();
		if (!post || !post->IsEnabled() || !post->IsSplitCompareEnabled())
			return;
		const bool zh = i18n::IsChinese();
		const auto info = post->SplitScreenState();
		float position = info ? info->position : post->GetSplitComparePosition();
		const auto style = StyleGallery::ShortName(post->CurrentSettings().colorStyle, zh, post->ActiveStyleDisplayName(zh));
		const auto [left, right] = FreeSpan(widgets::GetFrameContext().metrics);
		if (widgets::DrawSplitScreenDivider(position, i18n::Tr("Default ACES", "默认 ACES"), style.c_str(), _open.load(std::memory_order_acquire), left, right))
			post->SetSplitComparePosition(position);
	}

	void NativeOverlay::DrawStatusBadges(const theme::Metrics& a_m, bool a_readout) noexcept
	{
		using theme::Palette;
		auto* dl = ImGui::GetForegroundDrawList();
		const float s = a_m.scale;
		const float margin = 28.0f * s;
		const auto [left, right] = FreeSpan(a_m);
		const bool strip = _reveal > 0.0f && GetMode() == Mode::kFilmstrip;
		if (a_readout) {
			const Badge badge{ .text = _vramBudgetGB > 0.1f ? std::format("{:.0f} FPS      {:.1f} ms      {:.1f} GB", _smoothFps, _smoothFrameMs, _vramUsedGB) : std::format("{:.0f} FPS      {:.1f} ms", _smoothFps, _smoothFrameMs),
				.mark = _smoothFps >= 55.0f ? Palette::StatusOk : _smoothFps >= 35.0f ? Palette::StatusWarn :
				                                                                        Palette::StatusErr };
			DrawBadge(dl, ImVec2(IsDrawerRight() && _reveal > 0.0f ? left + margin : right - margin - BadgeSize(badge).x, margin), badge);
		}
		// The open panel says so itself.
		if (cs::FeatureManager::Get().IsGlobalBypassActive() && (_reveal <= 0.0f || strip)) {
			const Badge badge{ .text = i18n::Tr("Showing the original game      Shift+F3 to return", "正在显示原版画面      Shift+F3 恢复"), .mark = Palette::GoldAccent, .gold = true };
			DrawBadge(dl, ImVec2((left + right - BadgeSize(badge).x) * 0.5f, 24.0f * s), badge);
		}
		if (_compileState.phase != host::ShaderCompilePhase::kHidden) {
			const auto& batch = _compileState.batch;
			const bool done = _compileState.phase == host::ShaderCompilePhase::kReady;
			const auto finished = batch.FinishedTasks();
			const Badge badge{ .text = done ? std::format("{}      {}", i18n::Tr("Shaders ready", "着色器已就绪"), batch.totalTasks) : std::format("{}      {} / {}", i18n::Tr("Compiling shaders", "正在编译着色器"), finished, batch.totalTasks),
				.mark = done ? Palette::StatusOk : Palette::Accent,
				.progress = batch.totalTasks > 0u ? static_cast<float>(finished) / static_cast<float>(batch.totalTasks) : 1.0f };
			const ImVec2 size = BadgeSize(badge);
			DrawBadge(dl, ImVec2((left + right - size.x) * 0.5f, static_cast<float>(_bbHeight) - size.y - (strip ? kStripHeight : 32.0f) * s), badge);
		}
	}

	void NativeOverlay::DrawToasts(const theme::Metrics& a_m, float a_dt) noexcept
	{
		using theme::Palette;
		std::vector<ToastItem> toasts;
		{
			std::scoped_lock lock(_toastMutex);
			for (auto& toast : _toasts)
				toast.remainingSec -= a_dt;
			std::erase_if(_toasts, [](const ToastItem& a_toast) { return a_toast.remainingSec <= 0.0; });
			toasts = _toasts;
		}
		const float s = a_m.scale;
		const float margin = 28.0f * s;
		const auto [left, right] = FreeSpan(a_m);
		float y = static_cast<float>(_bbHeight) - margin - (_reveal > 0.0f && GetMode() == Mode::kFilmstrip ? kStripHeight * s : 0.0f);
		for (auto toast = toasts.rbegin(); toast != toasts.rend(); ++toast) {
			const float in = std::clamp(static_cast<float>((toast->totalSec - toast->remainingSec) / 0.16), 0.0f, 1.0f);
			const float out = std::clamp(static_cast<float>(toast->remainingSec / 0.25), 0.0f, 1.0f);
			const Badge badge{ .text = toast->text,
				.mark = toast->tone == ToastTone::kSuccess ? Palette::StatusOk : toast->tone == ToastTone::kWarning ? Palette::StatusWarn :
				                                                             toast->tone == ToastTone::kError       ? Palette::StatusErr :
				                                                                                                      Palette::Accent,
				.alpha = in * out,
				.wrap = 460.0f * s };
			const ImVec2 size = BadgeSize(badge);
			y -= size.y;
			DrawBadge(ImGui::GetForegroundDrawList(), ImVec2(IsDrawerRight() && _reveal > 0.0f ? left + margin : right - margin - size.x, y), badge);
			y -= 8.0f * s;
		}
	}

	void NativeOverlay::DrawCursor(const theme::Metrics& a_m) noexcept
	{
		const ImVec2 pos = ImGui::GetIO().MousePos;
		if (pos.x < -1000.0f || pos.y < -1000.0f)
			return;

		auto* dl = ImGui::GetForegroundDrawList();
		const float s = a_m.scale;
		const ImGuiMouseCursor cursor = ImGui::GetMouseCursor();

		if (cursor == ImGuiMouseCursor_ResizeEW) {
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

		// An ivory arrow with a dark outline.
		const bool isHand = (cursor == ImGuiMouseCursor_Hand);
		const ImVec2 tip = pos;
		const ImVec2 pLeft(tip.x, tip.y + 17.5f * s);
		const ImVec2 pNotch(tip.x + 4.6f * s, tip.y + 13.0f * s);
		const ImVec2 pRight(tip.x + 12.2f * s, tip.y + 12.6f * s);

		const ImVec2 triA[3]{ tip, pLeft, pNotch };
		const ImVec2 triB[3]{ tip, pNotch, pRight };
		const ImVec2 outline[4]{ tip, pLeft, pNotch, pRight };

		// The shadow keeps it visible over a bright sky.
		const ImVec2 sh(1.2f * s, 1.8f * s);
		const ImVec2 shA[3]{ ImVec2(tip.x + sh.x, tip.y + sh.y), ImVec2(pLeft.x + sh.x, pLeft.y + sh.y), ImVec2(pNotch.x + sh.x, pNotch.y + sh.y) };
		const ImVec2 shB[3]{ ImVec2(tip.x + sh.x, tip.y + sh.y), ImVec2(pNotch.x + sh.x, pNotch.y + sh.y), ImVec2(pRight.x + sh.x, pRight.y + sh.y) };
		dl->AddTriangleFilled(shA[0], shA[1], shA[2], IM_COL32(0, 0, 0, 125));
		dl->AddTriangleFilled(shB[0], shB[1], shB[2], IM_COL32(0, 0, 0, 125));

		const ImU32 fillCol = isHand ? theme::ToU32(theme::Palette::AccentHover) : theme::ToU32(theme::Palette::Accent);
		dl->AddTriangleFilled(triA[0], triA[1], triA[2], fillCol);
		dl->AddTriangleFilled(triB[0], triB[1], triB[2], fillCol);
		dl->AddPolyline(outline, 4, IM_COL32(8, 10, 14, 240), ImDrawFlags_Closed, 1.35f * s);
	}
}
