#pragma once

#include "Host/ShaderCompileOverlay.h"
#include "UI/Backdrop.h"
#include "UI/ImeSupport.h"
#include "UI/Theme.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <d3d11.h>
#include <dxgi.h>
#include <imgui.h>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include <windows.h>
#include <winrt/base.h>

namespace cs::ui
{
	// The settings panel's host: hooks the swap chain's Present and ResizeBuffers (with any upscaler, on AE and OG), takes
	// the input while the panel is open, and draws the panel, the style strip, the status badges and the toasts.
	class NativeOverlay
	{
	public:
		enum class Mode : std::uint8_t
		{
			kDrawer = 0,     // the panel at the screen edge
			kFilmstrip = 1,  // the color styles along the bottom
		};

		enum class ToastTone : std::uint8_t
		{
			kInfo = 0,
			kSuccess = 1,
			kWarning = 2,
			kError = 3,
		};

		static NativeOverlay& Get() noexcept;

		NativeOverlay(const NativeOverlay&) = delete;
		NativeOverlay& operator=(const NativeOverlay&) = delete;

		void OnD3D11Ready(
			ID3D11Device* a_device,
			ID3D11DeviceContext* a_context,
			IDXGISwapChain* a_swapChain,
			HWND a_hwnd) noexcept;

		void Shutdown() noexcept;

		[[nodiscard]] bool IsReady() const noexcept { return _ready.load(std::memory_order_acquire); }
		[[nodiscard]] bool IsOpen() const noexcept { return _open.load(std::memory_order_acquire); }
		[[nodiscard]] bool IsTyping() const noexcept { return _typing.load(std::memory_order_acquire); }
		[[nodiscard]] HWND GetHwnd() const noexcept { return _hwnd; }
		[[nodiscard]] bool IsImeComposing() const noexcept { return _ime.IsComposing(); }
		[[nodiscard]] bool ShouldUseUnicodePump(DWORD a_threadId) const noexcept
		{
			return _ready.load(std::memory_order_acquire) &&
			       _open.load(std::memory_order_acquire) &&
			       a_threadId == _wndThreadId.load(std::memory_order_acquire);
		}
		void SetOpen(bool a_open) noexcept;
		void ToggleOpen() noexcept { SetOpen(!IsOpen()); }

		void SetMode(Mode a_mode) noexcept;
		[[nodiscard]] Mode GetMode() const noexcept { return _mode.load(std::memory_order_acquire); }

		// A page or module of the panel, or "styles" for the strip.
		bool SelectPageById(std::string_view a_id) noexcept;
		// Hides everything while Space or the mouse button is held.
		void HoldPeek() noexcept { _peek.store(true, std::memory_order_release); }
		void ToggleGlobalBypass() noexcept;
		void SetPerfHudVisible(bool a_visible) noexcept { _perfHudVisible.store(a_visible, std::memory_order_release); }
		[[nodiscard]] bool IsPerfHudVisible() const noexcept { return _perfHudVisible.load(std::memory_order_acquire); }

		void SetDrawerRight(bool a_right) noexcept { _drawerRight.store(a_right, std::memory_order_release); }
		[[nodiscard]] bool IsDrawerRight() const noexcept { return _drawerRight.load(std::memory_order_acquire); }

		void SetToggleKey(std::string_view a_spec) noexcept;
		[[nodiscard]] std::string GetToggleKeyLabel() const noexcept;

		[[nodiscard]] float GetBaseFps() const noexcept { return _smoothFps; }
		[[nodiscard]] float GetFgMultiplier() const noexcept { return _publishedFgMultiplier.load(std::memory_order_relaxed); }
		[[nodiscard]] float GetOutputFps() const noexcept { return _publishedOutputFps.load(std::memory_order_relaxed); }

		void AddToast(std::string a_text, double a_durationSec = 3.0, ToastTone a_tone = ToastTone::kInfo) noexcept;

		// Hooks invoked from Detours trampolines.
		HRESULT OnPresent(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags) noexcept;
		// The scene is drawn and nothing of the interface is on it yet.
		void OnTonemapped() noexcept;
		HRESULT OnResizeBuffers(
			IDXGISwapChain* a_swapChain,
			UINT a_bufferCount,
			UINT a_width,
			UINT a_height,
			DXGI_FORMAT a_newFormat,
			UINT a_flags) noexcept;
		LRESULT OnWndProc(HWND a_hwnd, UINT a_msg, WPARAM a_wParam, LPARAM a_lParam) noexcept;

	private:
		NativeOverlay() = default;

		struct ToastItem
		{
			std::string text;
			ToastTone tone{ ToastTone::kInfo };
			double remainingSec{ 3.0 };
			double totalSec{ 3.0 };
		};

		bool InstallHooks(IDXGISwapChain* a_swapChain, HWND a_hwnd) noexcept;
		void ReleaseBackBuffer() noexcept;
		bool EnsureBackBuffer(IDXGISwapChain* a_swapChain) noexcept;
		void LoadFonts() noexcept;
		void EnsureStyleAtlas() noexcept;
		void SyncInputIsolation(bool a_capture) noexcept;
		void ReassertInputIsolationOnFrame() noexcept;
		void ApplyOsCursorOnWndThread(bool a_visible) noexcept;
		[[nodiscard]] bool MatchesToggleHotkey(WPARAM a_vk) const noexcept;
		void QueryVramUsage(float& a_usedGB, float& a_budgetGB) noexcept;
		void UpdateFramerate(float a_dt) noexcept;
		void ObservePresentedFrames(IDXGISwapChain* a_swapChain, float a_dt, UINT a_flags, HRESULT a_presentResult) noexcept;
		void ResetPresentMultiplier() noexcept;

		// Returns whether the key was ours alone.
		[[nodiscard]] bool OnKeyDown(WPARAM a_key) noexcept;

		void DrawFrame(float a_dt) noexcept;
		// Left and right end of the screen the panel leaves free.
		[[nodiscard]] std::pair<float, float> FreeSpan(const theme::Metrics& a_m) const noexcept;
		void DrawSplitScreen() noexcept;
		void DrawStatusBadges(const theme::Metrics& a_m, bool a_readout) noexcept;
		void DrawToasts(const theme::Metrics& a_m, float a_dt) noexcept;
		void DrawCursor(const theme::Metrics& a_m) noexcept;

		std::mutex _renderMutex;
		std::atomic_bool _ready{ false };
		std::atomic_bool _open{ false };
		std::atomic_bool _perfHudVisible{ false };
		std::atomic_bool _drawerRight{ false };
		std::atomic<Mode> _mode{ Mode::kDrawer };
		std::atomic_bool _peek{ false };
		// Whether a text field has the keyboard, and whether Escape has something to close inside the panel.
		std::atomic_bool _typing{ false };
		std::atomic_bool _escapeClosesItem{ false };
		std::atomic_bool _escapePressed{ false };

		ID3D11Device* _device{};
		ID3D11DeviceContext* _context{};
		IDXGISwapChain* _swapChain{};
		HWND _hwnd{};
		WNDPROC _origWndProc{};
		std::atomic<DWORD> _wndThreadId{ 0 };
		ImeSupport _ime;

		winrt::com_ptr<ID3D11RenderTargetView> _backBufferRTV;
		winrt::com_ptr<ID3D11ShaderResourceView> _styleAtlasSRV;
		bool _styleAtlasAttempted{};

		ImGuiContext* _imguiCtx{};
		// The font files stay in memory while ImGui draws from them.
		std::unordered_map<std::string_view, std::vector<char>> _fontFiles;
		ImFont* _fontSans{};
		ImFont* _fontSerif{};
		ImFont* _fontDigits{};
		Backdrop _backdrop;
		// Whether the frame being drawn has to keep its scene for the backdrop.
		std::atomic_bool _sceneWanted{ false };
		bool _sceneHooked{};

		std::uint32_t _bbWidth{};
		std::uint32_t _bbHeight{};
		std::chrono::steady_clock::time_point _lastTick{};
		float _smoothFps{ 60.0f };
		float _smoothFrameMs{ 16.67f };
		float _smoothFgMultiplier{ 1.0f };
		bool _hasLastPresentCount{ false };
		UINT _lastPresentCount{ 0 };
		double _smoothDxgiPresented{ 0.0 };
		double _smoothDxgiBasePresents{ 0.0 };
		bool _hasInternalFgBaseline{ false };
		std::uint64_t _lastInternalPresented{ 0 };
		std::uint64_t _lastInternalDispatches{ 0 };
		double _smoothInternalPresented{ 0.0 };
		double _smoothInternalDispatches{ 0.0 };
		std::atomic<float> _publishedFgMultiplier{ 1.0f };
		std::atomic<float> _publishedOutputFps{ 60.0f };
		float _vramUsedGB{};
		float _vramBudgetGB{};
		double _vramPollAccum{ 10.0 };
		std::atomic_bool _inputIsolated{ false };
		std::atomic_bool _reassertQueued{ false };
		bool _frameIsolationActive{ false };
		bool _prevPollingEnabled{ true };
		bool _prevIgnoreKeyboardMouse{ false };
		// 0 hidden, 1 fully shown.
		float _reveal{};
		bool _wasOpen{};

		std::atomic<std::uint32_t> _toggleVk{ VK_F2 };
		std::atomic<std::uint8_t> _toggleMods{ 1 };  // bit 0: Shift, bit 1: Ctrl, bit 2: Alt
		mutable std::mutex _hotkeyMutex;
		std::string _toggleKeyLabel{ "Shift+F2" };

		host::ShaderCompileOverlayModel _compileModel;
		host::ShaderCompilePresentation _compileState;

		std::mutex _toastMutex;
		std::vector<ToastItem> _toasts;
	};
}
