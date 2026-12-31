#include "UI/NativeOverlay.h"

#include "Diagnostics/BugReport.h"
#include "Feature.h"
#include "Log.h"
#include "Menu/I18n.h"
#include "Menu/Menu.h"
#include "PostProcessing.h"
#include "Render/Annotation.h"
#include "Render/FrameDispatcher.h"
#include "Render/FrameProfiler.h"
#include "Render/RenderHooks.h"
#include "Render/ShaderCompileGate.h"
#include "Render/ShaderVariantCompilation.h"
#include "Render/TemporalPipeline.h"
#include "TacticalOptics.h"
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
#include <fstream>
#include <iterator>
#include <span>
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
		using PeekMessageAFn = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
		using DispatchMessageAFn = LRESULT(WINAPI*)(const MSG*);

		constexpr UINT kMsgSyncCursor = WM_APP + 0x5C;

		PresentFn g_origPresent = nullptr;
		ResizeBuffersFn g_origResizeBuffers = nullptr;
		ShowCursorFn g_origShowCursor = nullptr;
		SetCursorPosFn g_origSetCursorPos = nullptr;
		ClipCursorFn g_origClipCursor = nullptr;
		PeekMessageAFn g_origPeekMessageA = nullptr;
		DispatchMessageAFn g_origDispatchMessageA = nullptr;
		thread_local bool t_lastPeekWasUnicode = false;
		std::atomic_bool g_inPresent{ false };

		BOOL WINAPI PeekMessageADetour(LPMSG a_msg, HWND a_hwnd, UINT a_min, UINT a_max, UINT a_remove)
		{
			const bool unicode = NativeOverlay::Get().ShouldUseUnicodePump(GetCurrentThreadId());
			const BOOL ok = unicode ?
			                    PeekMessageW(a_msg, a_hwnd, a_min, a_max, a_remove) :
			                    (g_origPeekMessageA ? g_origPeekMessageA(a_msg, a_hwnd, a_min, a_max, a_remove) : FALSE);
			if (ok && (a_remove & PM_REMOVE) != 0)
				t_lastPeekWasUnicode = unicode;
			return ok;
		}

		[[nodiscard]] bool IsUnicodeTextOrImeMessage(UINT a_msg) noexcept
		{
			switch (a_msg) {
			case WM_CHAR:
			case WM_UNICHAR:
			case WM_IME_STARTCOMPOSITION:
			case WM_IME_ENDCOMPOSITION:
			case WM_IME_COMPOSITION:
			case WM_IME_SETCONTEXT:
			case WM_IME_NOTIFY:
			case WM_IME_CONTROL:
			case WM_IME_COMPOSITIONFULL:
			case WM_IME_SELECT:
			case WM_IME_CHAR:
			case WM_IME_REQUEST:
			case WM_IME_KEYDOWN:
			case WM_IME_KEYUP:
			case WM_INPUTLANGCHANGE:
			case WM_INPUTLANGCHANGEREQUEST:
				return true;
			default:
				return false;
			}
		}

		LRESULT WINAPI DispatchMessageADetour(const MSG* a_msg)
		{
			if (t_lastPeekWasUnicode) {
				t_lastPeekWasUnicode = false;
				auto& overlay = NativeOverlay::Get();
				if (a_msg && overlay.IsOpen() && (overlay.IsTyping() || overlay.IsImeComposing()) &&
					a_msg->hwnd == overlay.GetHwnd() && IsUnicodeTextOrImeMessage(a_msg->message)) {
					// Route UTF-16 text/IME messages straight into NativeOverlay only while actively typing
					// inside our panel, bypassing outer ANSI subclasses without hijacking external overlays.
					return overlay.OnWndProc(a_msg->hwnd, a_msg->message, a_msg->wParam, a_msg->lParam);
				}
				return DispatchMessageW(a_msg);
			}
			return g_origDispatchMessageA ? g_origDispatchMessageA(a_msg) : 0;
		}

		[[nodiscard]] bool Held(int a_vk) noexcept { return ((GetKeyState(a_vk) | GetAsyncKeyState(a_vk)) & 0x8000) != 0; }

		int WINAPI ShowCursorDetour(BOOL a_show)
		{
			if (!a_show && NativeOverlay::Get().IsOpen()) {
				return -1;  // Keep cursor visible while preventing while(ShowCursor(FALSE) >= 0) spin-locks.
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
			L"Data\\F4SE\\Plugins\\CommonwealthShaders\\PostProcessing\\Previews\\styles_atlas.png";

		// Height of the style strip along the bottom, at the 1080p base.
		constexpr float kStripHeight = 330.0f;

		constexpr const char* kSansFile = "Data\\F4SE\\Plugins\\CommonwealthShaders\\Fonts\\PanelSans.ttf";
		constexpr const char* kSerifFile = "Data\\F4SE\\Plugins\\CommonwealthShaders\\Fonts\\PanelSerif.ttf";
		// Windows' own: the figures (Bahnschrift, a DIN), and YaHei for characters the two above leave out.
		constexpr const char* kDigitsFile = "C:\\Windows\\Fonts\\bahnschrift.ttf";
		constexpr const char* kSystemFile = "C:\\Windows\\Fonts\\msyh.ttc";

		// A line on a small dark plate, with a lamp in the colour of its state.
		struct Badge
		{
			std::string text;
			// Shown instead of the text.
			std::span<const widgets::Figure> figures{};
			ImVec4 mark;
			float alpha = 1.0f;
			// 0..1 draws a progress line along the bottom.
			float progress = -1.0f;
			float wrap = 0.0f;
		};

		[[nodiscard]] ImVec2 BadgeSize(const Badge& a_badge)
		{
			const auto& ctx = widgets::GetFrameContext();
			const float s = ctx.metrics.scale;
			const float size = ctx.metrics.FontSmall();
			if (!a_badge.figures.empty())
				return ImVec2(widgets::Figures(nullptr, {}, size, a_badge.figures) + 48.0f * s, size + 20.0f * s);
			const float width = (std::min)(widgets::Measure(ctx.sans, size, a_badge.text).x, a_badge.wrap > 0.0f ? a_badge.wrap : FLT_MAX);
			return ImVec2(width + 50.0f * s, widgets::Paragraph(nullptr, size, {}, 0, a_badge.text, width) + 20.0f * s);
		}

		void DrawBadge(ImDrawList* a_dl, const ImVec2& a_min, const Badge& a_badge)
		{
			const auto& ctx = widgets::GetFrameContext();
			const theme::AlphaScope alpha(a_badge.alpha);
			const float s = ctx.metrics.scale;
			const float size = ctx.metrics.FontSmall();
			const ImVec2 box = BadgeSize(a_badge);
			const ImVec2 lo(std::floor(a_min.x), std::floor(a_min.y));
			const ImVec2 hi(lo.x + box.x, lo.y + box.y);
			widgets::Plate(a_dl, lo, hi, 0.80f);
			const ImVec2 mark(lo.x + 18.0f * s, lo.y + 10.0f * s + size * 0.5f);
			const float half = 3.4f * s;
			const ImVec2 points[4]{ ImVec2(mark.x, mark.y - half), ImVec2(mark.x + half, mark.y), ImVec2(mark.x, mark.y + half), ImVec2(mark.x - half, mark.y) };
			widgets::Glow(a_dl, mark, 12.0f * s, a_badge.mark, 0.45f);
			a_dl->AddConvexPolyFilled(points, 4, theme::ToU32(a_badge.mark));
			const ImVec2 text(lo.x + 33.0f * s, lo.y + 10.0f * s);
			if (!a_badge.figures.empty())
				(void)widgets::Figures(a_dl, text, size, a_badge.figures);
			else
				(void)widgets::Paragraph(a_dl, size, text, theme::ToU32(theme::Palette::TextBody), a_badge.text, box.x - 50.0f * s + 1.0f);
			if (a_badge.progress >= 0.0f)
				widgets::Stroke(a_dl, ImVec2(lo.x, hi.y - widgets::Hair() * 2.0f), ImVec2(lo.x + box.x * std::clamp(a_badge.progress, 0.0f, 1.0f), hi.y), a_badge.mark, 1.0f);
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
		_wndThreadId.store(GetWindowThreadProcessId(_hwnd, nullptr), std::memory_order_release);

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
		_ime.Initialize(_hwnd, _imguiCtx);

		(void)_backdrop.Initialize(_device);
		if (!std::exchange(_sceneHooked, true) && !cs::engine::RegisterPostTonemap([this] { OnTonemapped(); }, cs::engine::HookPriority::EnclosingPost))
			L->warn("The scene cannot be taken before the interface; under some upscalers the panel's backdrop stays plain dark.");

		if (!InstallHooks(_swapChain, _hwnd)) {
			L->error("NativeOverlay Present/WndProc hook installation failed.");
			Shutdown();
			return;
		}

		_lastTick = std::chrono::steady_clock::now();
		_ready.store(true, std::memory_order_release);
		L->info("NativeOverlay ready (press {} to open the panel).", GetToggleKeyLabel());
	}

	void NativeOverlay::LoadFonts() noexcept
	{
		auto& fonts = *ImGui::GetIO().Fonts;
		fonts.Clear();
		constexpr float kUnit = 16.0f;
		// a_em brings a face to one em per line box, which is what the panel's own fonts have; a_drop moves it down, in ems.
		const auto add = [&](const char* a_path, float a_em = 1.0f, float a_drop = 0.0f, bool a_merge = false) -> ImFont* {
			auto [file, fresh] = _fontFiles.try_emplace(a_path);
			if (fresh)
				if (std::ifstream in(a_path, std::ios::binary); in)
					file->second.assign(std::istreambuf_iterator<char>(in), {});
			if (file->second.empty())
				return nullptr;
			ImFontConfig config{};
			config.FontDataOwnedByAtlas = false;
			config.MergeMode = a_merge;
			// Every character sits on whole pixels (Paint.cpp), so no blur from oversampling is needed.
			config.OversampleH = config.OversampleV = 1;
			config.ExtraSizeScale = a_em;
			config.GlyphOffset.y = a_drop * kUnit;
			return fonts.AddFontFromMemoryTTF(file->second.data(), static_cast<int>(file->second.size()), kUnit, &config);
		};
		constexpr float kSystemEm = 1.32f;
		constexpr float kSystemDrop = 0.04f;
		const auto text = [&](const char* a_path) {
			ImFont* font = add(a_path);
			if (font)
				(void)add(kSystemFile, kSystemEm, 0.0f, true);
			return font;
		};
		_fontSans = text(kSansFile);
		if (!_fontSans) {
			L->warn("The panel's fonts are missing; it uses the system's.");
			_fontSans = add(kSystemFile, kSystemEm, kSystemDrop);
		}
		if (!_fontSans)
			_fontSans = fonts.AddFontDefault();
		_fontSerif = text(kSerifFile);
		if (!_fontSerif)
			_fontSerif = _fontSans;
		// Figures are as tall as a capital, so they stand a little lower to centre on the Chinese beside them.
		constexpr float kDigitsDrop = 0.066f;
		_fontDigits = add(kDigitsFile, 1.0f, kDigitsDrop);
		if (_fontDigits)
			(void)add(kSansFile, 1.0f, kDigitsDrop, true);
		else
			_fontDigits = _fontSans;
		ImGui::GetIO().FontDefault = _fontSans;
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
		g_origPeekMessageA = &::PeekMessageA;
		g_origDispatchMessageA = &::DispatchMessageA;

		DetourTransactionBegin();
		DetourUpdateThread(GetCurrentThread());
		DetourAttach(&reinterpret_cast<PVOID&>(g_origPresent), reinterpret_cast<PVOID>(&PresentDetour));
		DetourAttach(&reinterpret_cast<PVOID&>(g_origResizeBuffers), reinterpret_cast<PVOID>(&ResizeBuffersDetour));
		DetourAttach(&reinterpret_cast<PVOID&>(g_origShowCursor), reinterpret_cast<PVOID>(&ShowCursorDetour));
		DetourAttach(&reinterpret_cast<PVOID&>(g_origSetCursorPos), reinterpret_cast<PVOID>(&SetCursorPosDetour));
		DetourAttach(&reinterpret_cast<PVOID&>(g_origClipCursor), reinterpret_cast<PVOID>(&ClipCursorDetour));
		DetourAttach(&reinterpret_cast<PVOID&>(g_origPeekMessageA), reinterpret_cast<PVOID>(&PeekMessageADetour));
		DetourAttach(&reinterpret_cast<PVOID&>(g_origDispatchMessageA), reinterpret_cast<PVOID>(&DispatchMessageADetour));
		const LONG err = DetourTransactionCommit();
		if (err != NO_ERROR) {
			L->error("NativeOverlay Detours commit failed (error {}).", err);
			g_origPresent = nullptr;
			g_origResizeBuffers = nullptr;
			g_origShowCursor = nullptr;
			g_origSetCursorPos = nullptr;
			g_origClipCursor = nullptr;
			g_origPeekMessageA = nullptr;
			g_origDispatchMessageA = nullptr;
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
		_ime.SetPanelOpen(false);
		SyncInputIsolation(false);
		cs::diagnostics::BugReport::Get().Shutdown();

		if (_hwnd && _origWndProc) {
			if (GetWindowLongPtrW(_hwnd, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(&WndProcThunk)) {
				SetWindowLongPtrW(_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(_origWndProc));
				_origWndProc = nullptr;
			}
		}
		if (g_origPresent || g_origResizeBuffers || g_origShowCursor || g_origSetCursorPos || g_origClipCursor || g_origPeekMessageA || g_origDispatchMessageA) {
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
			if (g_origPeekMessageA)
				DetourDetach(&reinterpret_cast<PVOID&>(g_origPeekMessageA), reinterpret_cast<PVOID>(&PeekMessageADetour));
			if (g_origDispatchMessageA)
				DetourDetach(&reinterpret_cast<PVOID&>(g_origDispatchMessageA), reinterpret_cast<PVOID>(&DispatchMessageADetour));
			DetourTransactionCommit();
			g_origPresent = nullptr;
			g_origResizeBuffers = nullptr;
			g_origShowCursor = nullptr;
			g_origSetCursorPos = nullptr;
			g_origClipCursor = nullptr;
			g_origPeekMessageA = nullptr;
			g_origDispatchMessageA = nullptr;
		}
		_ime.Shutdown();
		ReleaseBackBuffer();
		_styleAtlasSRV = nullptr;
		_backdrop.Shutdown();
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
		_backdrop.ReleaseTargets();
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
		if (_inputIsolated.exchange(a_capture, std::memory_order_acq_rel) == a_capture)
			return;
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
			auto clearDevices = [](RE::BSInputDeviceManager* a_dm) noexcept {
				if (!a_dm)
					return;
				for (auto* dev : a_dm->devices) {
					if (dev)
						dev->ClearInputState();
				}
			};
			auto* ctrl = RE::ControlMap::GetSingleton();
			auto* dm = RE::BSInputDeviceManager::GetSingleton();
			if (capture) {
				if (!_frameIsolationActive) {
					_frameIsolationActive = true;
					if (ctrl)
						_prevIgnoreKeyboardMouse = ctrl->ignoreKeyboardMouse;
					if (dm)
						_prevPollingEnabled = dm->pollingEnabled;
				}
				if (ctrl)
					ctrl->SetIgnoreKeyboardMouse(true);
				if (dm) {
					clearDevices(dm);
					dm->pollingEnabled = false;
				}
			} else {
				if (dm) {
					clearDevices(dm);
					if (_frameIsolationActive)
						dm->pollingEnabled = _prevPollingEnabled;
				}
				if (ctrl && _frameIsolationActive)
					ctrl->SetIgnoreKeyboardMouse(_prevIgnoreKeyboardMouse);
				_frameIsolationActive = false;
			}
		});
	}

	void NativeOverlay::ReassertInputIsolationOnFrame() noexcept
	{
		if (_reassertQueued.exchange(true, std::memory_order_acq_rel))
			return;
		cs::render::PostToFrame([this] {
			_reassertQueued.store(false, std::memory_order_release);
			if (!_open.load(std::memory_order_acquire))
				return;
			if (auto* ctrl = RE::ControlMap::GetSingleton()) {
				ctrl->SetIgnoreKeyboardMouse(true);
			}
			if (auto* dm = RE::BSInputDeviceManager::GetSingleton()) {
				for (auto* dev : dm->devices) {
					if (dev)
						dev->ClearInputState();
				}
				dm->pollingEnabled = false;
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
		_ime.SetPanelOpen(a_open);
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
			NativeOverlay::Get().AddToast(bypass ? i18n::Tr("Showing the original game; settings are kept", "正在显示原版画面，设置已保留") : i18n::Tr("Commonwealth Shaders effects are back on", "Commonwealth Shaders 效果已恢复"),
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

	void NativeOverlay::ResetPresentMultiplier() noexcept
	{
		_hasLastPresentCount = false;
		_lastPresentCount = 0;
		_smoothDxgiPresented = 0.0;
		_smoothDxgiBasePresents = 0.0;
		_hasInternalFgBaseline = false;
		_lastInternalPresented = 0;
		_lastInternalDispatches = 0;
		_smoothInternalPresented = 0.0;
		_smoothInternalDispatches = 0.0;
		_smoothFgMultiplier = 1.0f;
		_publishedFgMultiplier.store(1.0f, std::memory_order_relaxed);
	}

	void NativeOverlay::ObservePresentedFrames(
		IDXGISwapChain* a_swapChain,
		float a_dt,
		UINT a_flags,
		HRESULT a_presentResult) noexcept
	{
		if ((a_flags & DXGI_PRESENT_TEST) != 0 || FAILED(a_presentResult) || a_presentResult == DXGI_STATUS_OCCLUDED) {
			return;
		}
		const float clamped = std::clamp(a_dt, 0.001f, 0.25f);
		const double decay = std::exp(-static_cast<double>(clamped) / 0.6);

		// 1. Generic DXGI hardware present count (covers external Upscaling.dll / FSR3 / XeSS-FG and CS built-in D3D12 FG proxies).
		float dxgiMultiplier = 1.0f;
		if (a_swapChain) {
			UINT count = 0;
			if (SUCCEEDED(a_swapChain->GetLastPresentCount(&count))) {
				if (_hasLastPresentCount) {
					const UINT delta = count - _lastPresentCount;
					if (delta >= 1u && delta <= 8u) {
						_smoothDxgiPresented = _smoothDxgiPresented * decay + static_cast<double>(delta);
						_smoothDxgiBasePresents = _smoothDxgiBasePresents * decay + 1.0;
					} else if (delta > 8u) {
						_smoothDxgiPresented = 0.0;
						_smoothDxgiBasePresents = 0.0;
					}
				}
				_lastPresentCount = count;
				_hasLastPresentCount = true;
				if (_smoothDxgiBasePresents > 1.0) {
					dxgiMultiplier = std::clamp(
						static_cast<float>(_smoothDxgiPresented / _smoothDxgiBasePresents),
						1.0f,
						8.0f);
				}
			}
		}

		// 2. Authoritative provider count when CS's own built-in FrameGeneration is active.
		float internalMultiplier = 1.0f;
		const auto fgDiag = cs::render::TemporalPipeline::Get().GetFrameGenerationDiagnostics(false);
		const bool internalMeasured = fgDiag.active && fgDiag.providerPresentedFrameCountAvailable;
		if (internalMeasured) {
			if (_hasInternalFgBaseline &&
				fgDiag.providerPresentedFrames >= _lastInternalPresented &&
				fgDiag.dispatches >= _lastInternalDispatches) {
				const auto presDelta = fgDiag.providerPresentedFrames - _lastInternalPresented;
				const auto dispDelta = fgDiag.dispatches - _lastInternalDispatches;
				if (dispDelta > 0u && presDelta <= dispDelta * 8u) {
					_smoothInternalPresented = _smoothInternalPresented * decay + static_cast<double>(presDelta);
					_smoothInternalDispatches = _smoothInternalDispatches * decay + static_cast<double>(dispDelta);
				}
			} else {
				_smoothInternalPresented = 0.0;
				_smoothInternalDispatches = 0.0;
			}
			_lastInternalPresented = fgDiag.providerPresentedFrames;
			_lastInternalDispatches = fgDiag.dispatches;
			_hasInternalFgBaseline = true;
			if (_smoothInternalDispatches > 1.0) {
				internalMultiplier = std::clamp(
					static_cast<float>(_smoothInternalPresented / _smoothInternalDispatches),
					1.0f,
					8.0f);
			}
		} else {
			_hasInternalFgBaseline = false;
			_smoothInternalPresented = 0.0;
			_smoothInternalDispatches = 0.0;
		}

		const float targetMult = internalMeasured ? (std::max)(internalMultiplier, dxgiMultiplier) : dxgiMultiplier;
		const float alpha = 1.0f - std::exp(-5.0f * clamped);
		_smoothFgMultiplier += (targetMult - _smoothFgMultiplier) * alpha;
		if (_smoothFgMultiplier < 1.02f) {
			_smoothFgMultiplier = 1.0f;
		}
		const float effectiveMult = _smoothFgMultiplier >= 1.15f ? _smoothFgMultiplier : 1.0f;
		_publishedFgMultiplier.store(_smoothFgMultiplier, std::memory_order_relaxed);
		_publishedOutputFps.store(_smoothFps * effectiveMult, std::memory_order_relaxed);
	}

	void NativeOverlay::UpdateFramerate(float a_dt) noexcept
	{
		const float clamped = std::clamp(a_dt, 0.001f, 0.25f);
		const float alpha = 1.0f - std::exp(-6.0f * clamped);
		_smoothFrameMs += (clamped * 1000.0f - _smoothFrameMs) * alpha;
		_smoothFps = (_smoothFrameMs > 0.01f) ? (1000.0f / _smoothFrameMs) : 0.0f;
		const float effectiveMult = _smoothFgMultiplier >= 1.15f ? _smoothFgMultiplier : 1.0f;
		_publishedOutputFps.store(_smoothFps * effectiveMult, std::memory_order_relaxed);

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
			ResetPresentMultiplier();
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
		if (!IsOpen()) {
			if (auto* optics = cs::features::TacticalOptics::GetSingleton(); optics && optics->OnKeyDown(a_key))
				return true;
			return false;
		}
		if (a_key == VK_ESCAPE) {
			// While IME is composing, Escape cancels the IME composition instead of closing the panel.
			if (_ime.IsComposing())
				return false;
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
		if (a_key == 'F' && Held(VK_CONTROL) && !Held(VK_MENU) && !_ime.IsComposing()) {
			SetMode(Mode::kDrawer);
			Panel::Get().FocusSearch();
			return true;
		}
		if (a_key == VK_SPACE && !_typing.load(std::memory_order_acquire) && !_ime.IsComposing()) {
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
			const bool panelOpen = _open.load(std::memory_order_acquire);
			LRESULT imeResult = 0;
			if (_ime.HandleWndProc(a_hwnd, a_msg, a_wParam, a_lParam, panelOpen, imeResult))
				return imeResult;

			const bool isRepeat = (a_lParam & (1LL << 30)) != 0;
			if ((a_msg == WM_KEYDOWN || a_msg == WM_SYSKEYDOWN) && !isRepeat && OnKeyDown(a_wParam))
				return 0;
			if (a_msg == WM_KEYUP && a_wParam == VK_SPACE && _peek.exchange(false, std::memory_order_acq_rel))
				return 0;

			if (panelOpen) {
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
					// Let Windows process Alt+Shift keyboard-layout switching via DefWindowProcW without reaching Fallout 4.
					if (a_wParam == VK_SHIFT || a_wParam == VK_MENU || a_wParam == VK_CONTROL)
						return DefWindowProcW(a_hwnd, a_msg, a_wParam, a_lParam);
					return 0;
				case WM_SYSKEYDOWN:
				case WM_SYSKEYUP:
					// Never swallow system shortcuts (Alt+F4, Alt+Space, Alt+Enter, Alt+Shift).
					return DefWindowProcW(a_hwnd, a_msg, a_wParam, a_lParam);
				case WM_CHAR:
				case WM_INPUT:
					return 0;
				case WM_ACTIVATE:
				case WM_ACTIVATEAPP:
				case WM_SETFOCUS:
					{
						const LRESULT res = _origWndProc ? CallWindowProcW(_origWndProc, a_hwnd, a_msg, a_wParam, a_lParam) : DefWindowProcW(a_hwnd, a_msg, a_wParam, a_lParam);
						// Fallout 4's Main::SetActive re-enables BSInputDeviceManager::pollingEnabled on Alt-Tab return;
						// re-assert isolation on the main thread so gameplay/controller input cannot bleed behind the open panel.
						if (_open.load(std::memory_order_acquire))
							ReassertInputIsolationOnFrame();
						return res;
					}
				default:
					break;
				}
			}
		}
		return _origWndProc ? CallWindowProcW(_origWndProc, a_hwnd, a_msg, a_wParam, a_lParam) : DefWindowProcW(a_hwnd, a_msg, a_wParam, a_lParam);
	}

	// ---- the frame ----

	void NativeOverlay::OnTonemapped() noexcept
	{
		if (!_ready.load(std::memory_order_acquire) || !_sceneWanted.load(std::memory_order_acquire))
			return;
		std::scoped_lock lock(_renderMutex);
		const cs::render::annotation::ScopedEvent event("Interface::Scene");
		_backdrop.TakeScene(_device, _context);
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
		const bool open = _open.load(std::memory_order_acquire);
		if (open) {
			if (const auto* dm = RE::BSInputDeviceManager::GetSingleton(); dm && dm->pollingEnabled) {
				ReassertInputIsolationOnFrame();
			}
		}
		const bool shown = open || _reveal > 0.0f;
		bool badges = _perfHudVisible.load(std::memory_order_acquire) || cs::FeatureManager::Get().IsGlobalBypassActive() || _compileState.phase != host::ShaderCompilePhase::kHidden;
		if (auto* post = cs::features::PostProcessing::GetSingleton(); post && post->IsEnabled())
			badges |= post->IsSplitCompareEnabled();
		{
			std::scoped_lock lock(_toastMutex);
			badges |= !_toasts.empty();
		}

		// The full-screen frosted backdrop is only visible while the panel itself is open or animating out;
		// corner badges (FPS readout, toasts, split-screen divider) draw directly on a crisp dark plate
		// without copying the 4K backbuffer twice or dispatching the 6-level BackdropCS blur pyramid.
		// One-shot bug reports also request the tonemapped scene for 1 frame so Upscaling.dll HUD-only
		// backbuffers can be composited cleanly over the rendered world scene.
		const bool pendingBugReport = cs::diagnostics::BugReport::Get().HasPendingRequest();
		const bool needScene = shown || pendingBugReport;
		const bool hadScene = _sceneWanted.exchange(needScene, std::memory_order_acq_rel);
		if (pendingBugReport && hadScene) {
			std::scoped_lock lock(_renderMutex);
			winrt::com_ptr<ID3D11Texture2D> backBuffer;
			if (SUCCEEDED(a_swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.put()))) && backBuffer) {
				D3D11_TEXTURE2D_DESC bbDesc{};
				backBuffer->GetDesc(&bbDesc);
				QueryVramUsage(_vramUsedGB, _vramBudgetGB);
				const auto sceneSnap = _backdrop.FreshScene();
				cs::diagnostics::BugReport::Get().CaptureOnPresent(
					_device,
					_context,
					backBuffer.get(),
					bbDesc.Width,
					bbDesc.Height,
					sceneSnap.texture,
					sceneSnap.format,
					_smoothFps,
					_smoothFrameMs,
					_vramUsedGB,
					_vramBudgetGB);
			}
		}
		if (!shown && !cs::diagnostics::BugReport::Get().HasPendingRequest() && _backdrop.HasTargets()) {
			std::scoped_lock lock(_renderMutex);
			_backdrop.ReleaseTargets();
		}

		const bool drawOverlay = (shown && hadScene) || badges;
		if (drawOverlay) {
			std::scoped_lock lock(_renderMutex);
			if (EnsureBackBuffer(a_swapChain)) {
				const cs::render::annotation::ScopedEvent event("Interface::Panel");
				if (shown) {
					winrt::com_ptr<ID3D11Texture2D> backBuffer;
					if (SUCCEEDED(a_swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.put()))) && backBuffer) {
						const auto& menu = cs::Menu::Get();
						const theme::Metrics m{ .scale = std::clamp(static_cast<float>(_bbHeight) / 1080.0f, 0.88f, 2.0f) * menu.GetInterfaceScale() };
						Backdrop::CropRect crop{};
						if (GetMode() == Mode::kFilmstrip) {
							const auto stripH = (std::min)(_bbHeight, static_cast<std::uint32_t>(std::ceil(330.0f * m.scale * 1.55f)) + 32u);
							crop = { 0u, _bbHeight > stripH ? (_bbHeight - stripH) : 0u, _bbWidth, stripH };
						} else {
							const auto stripW = (std::min)(_bbWidth, static_cast<std::uint32_t>(std::ceil(m.PanelWidth() * 1.55f)) + 32u);
							crop = IsDrawerRight() ? Backdrop::CropRect{ _bbWidth > stripW ? (_bbWidth - stripW) : 0u, 0u, stripW, _bbHeight } : Backdrop::CropRect{ 0u, 0u, stripW, _bbHeight };
						}
						(void)_backdrop.Update(_device, _context, backBuffer.get(), crop);
					}
				} else {
					_backdrop.ClearLive();
				}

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
				_ime.SetBackBufferSize(_bbWidth, _bbHeight);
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

				DrawFrame(dt);

				ImGui::Render();
				{
					const Backdrop::StateGuard guard(_context);
					ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
				}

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
		const HRESULT presentResult = g_origPresent ? g_origPresent(a_swapChain, a_syncInterval, a_flags) : E_FAIL;
		ObservePresentedFrames(a_swapChain, dt, a_flags, presentResult);
		return presentResult;
	}

	void NativeOverlay::DrawFrame(float a_dt) noexcept
	{
		const auto& menu = cs::Menu::Get();
		const theme::Metrics metrics{ .scale = std::clamp(static_cast<float>(_bbHeight) / 1080.0f, 0.88f, 2.0f) * menu.GetInterfaceScale() };
		theme::ApplyImGuiStyle(metrics);
		widgets::BeginFrame({ .metrics = metrics,
			.sans = _fontSans,
			.serif = _fontSerif,
			.digits = _fontDigits,
			.backdrop = &_backdrop,
			.displaySize = ImVec2(static_cast<float>(_bbWidth), static_cast<float>(_bbHeight)),
			.depth = menu.GetBackdrop(),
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
		if (readout || (open && (Panel::Get().ShowsDeveloperPage() || Panel::Get().ShowsBugReportPage())))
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
				Panel::Get().Draw({ .fps = _smoothFps, .frameMs = _smoothFrameMs, .fgMultiplier = _smoothFgMultiplier, .vramGB = _vramUsedGB, .vramKnown = _vramBudgetGB > 0.1f, .right = IsDrawerRight(), .reveal = _reveal, .styleAtlas = _styleAtlasSRV.get() });
			}
		}
		const bool typing = ImGui::GetIO().WantTextInput;
		_typing.store(typing, std::memory_order_release);
		_escapeClosesItem.store(typing || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) || (GetMode() == Mode::kDrawer && Panel::Get().IsSearching()), std::memory_order_release);

		if (!peek) {
			DrawStatusBadges(metrics, readout);
			DrawToasts(metrics, a_dt);
		}
		if (open && !peek) {
			_ime.DrawOverlay(metrics);
			DrawCursor(metrics);
		}
	}

	std::pair<float, float> NativeOverlay::FreeSpan(const theme::Metrics& a_m) const noexcept
	{
		const float width = static_cast<float>(_bbWidth);
		if (_reveal <= 0.0f || GetMode() == Mode::kFilmstrip)
			return { 0.0f, width };
		const float taken = (std::min)(a_m.PanelReach(), width * 0.6f);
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
			const float outputFps = _smoothFgMultiplier >= 1.15f ? (_smoothFps * _smoothFgMultiplier) : _smoothFps;
			const auto figures = PanelStatus{ .fps = _smoothFps, .frameMs = _smoothFrameMs, .fgMultiplier = _smoothFgMultiplier, .vramGB = _vramUsedGB, .vramKnown = _vramBudgetGB > 0.1f }.Figures();
			const Badge badge{ .figures = figures,
				.mark = outputFps >= 55.0f ? Palette::StatusOk : outputFps >= 35.0f ? Palette::StatusWarn :
				                                                                      Palette::StatusErr };
			DrawBadge(dl, ImVec2(IsDrawerRight() && _reveal > 0.0f ? left + margin : right - margin - BadgeSize(badge).x, margin), badge);
		}
		// The open panel says so itself.
		if (cs::FeatureManager::Get().IsGlobalBypassActive() && (_reveal <= 0.0f || strip)) {
			const Badge badge{
				.text = i18n::IsChinese() ? std::format("正在显示原版画面      按 {} 打开面板恢复", GetToggleKeyLabel()) : std::format("Showing the original game      Press {} to return", GetToggleKeyLabel()),
				.mark = Palette::Amber
			};
			DrawBadge(dl, ImVec2((left + right - BadgeSize(badge).x) * 0.5f, 24.0f * s), badge);
		}
		if (_compileState.phase != host::ShaderCompilePhase::kHidden) {
			const auto& batch = _compileState.batch;
			const bool done = _compileState.phase == host::ShaderCompilePhase::kReady;
			const auto finished = batch.FinishedTasks();
			const Badge badge{ .text = done ? std::format("{}      {}", i18n::Tr("Shaders ready", "着色器已就绪"), batch.totalTasks) : std::format("{}      {} / {}", i18n::Tr("Compiling shaders", "正在编译着色器"), finished, batch.totalTasks),
				.mark = done ? Palette::StatusOk : Palette::Amber,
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
				                                                                                                      Palette::TextBody,
				.alpha = in * out,
				.wrap = 460.0f * s };
			const ImVec2 size = BadgeSize(badge);
			y -= size.y;
			// Comes in from the edge it stands at.
			const float slide = (1.0f - widgets::Smooth(in)) * 14.0f * s;
			DrawBadge(ImGui::GetForegroundDrawList(), ImVec2(IsDrawerRight() && _reveal > 0.0f ? left + margin - slide : right - margin - size.x + slide, y), badge);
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
		const ImU32 ivory = theme::ToU32(theme::Palette::Bright);
		constexpr ImU32 kDark = IM_COL32(8, 8, 10, 225);
		// Ivory over a dark edge, which keeps it visible against a bright sky.
		const auto strokes = [&](std::span<const ImVec4> a_lines) {
			for (const bool edge : { true, false })
				for (const auto& line : a_lines)
					dl->AddLine(ImVec2(pos.x + line.x * s, pos.y + line.y * s), ImVec2(pos.x + line.z * s, pos.y + line.w * s), edge ? kDark : ivory, (edge ? 3.6f : 1.5f) * s);
		};
		switch (ImGui::GetMouseCursor()) {
		case ImGuiMouseCursor_ResizeEW:
			{
				static constexpr std::array kLines{ ImVec4(0.0f, -7.0f, 0.0f, 7.0f), ImVec4(-10.0f, 0.0f, -5.0f, -5.0f), ImVec4(-10.0f, 0.0f, -5.0f, 5.0f), ImVec4(10.0f, 0.0f, 5.0f, -5.0f), ImVec4(10.0f, 0.0f, 5.0f, 5.0f) };
				strokes(kLines);
				break;
			}
		case ImGuiMouseCursor_TextInput:
			{
				static constexpr std::array kLines{ ImVec4(0.0f, -8.5f, 0.0f, 8.5f), ImVec4(-3.5f, -8.5f, 3.5f, -8.5f), ImVec4(-3.5f, 8.5f, 3.5f, 8.5f) };
				strokes(kLines);
				break;
			}
		default:
			{
				const auto arrow = [&](float a_dx, float a_dy) {
					const ImVec2 tip(pos.x + a_dx * s, pos.y + a_dy * s);
					return std::array{ tip, ImVec2(tip.x + 12.0f * s, tip.y + 12.2f * s), ImVec2(tip.x + 4.8f * s, tip.y + 12.9f * s), ImVec2(tip.x, tip.y + 17.4f * s) };
				};
				const auto shadow = arrow(1.2f, 1.8f);
				dl->AddConcavePolyFilled(shadow.data(), static_cast<int>(shadow.size()), IM_COL32(0, 0, 0, 110));
				const auto shape = arrow(0.0f, 0.0f);
				dl->AddConcavePolyFilled(shape.data(), static_cast<int>(shape.size()), ivory);
				dl->AddPolyline(shape.data(), static_cast<int>(shape.size()), kDark, ImDrawFlags_Closed, 1.3f * s);
				break;
			}
		}
	}
}
