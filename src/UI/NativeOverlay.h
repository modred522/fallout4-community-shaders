#pragma once

#include "Host/ShaderCompileOverlay.h"
#include "UI/NativeBlur.h"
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
#include <vector>
#include <windows.h>
#include <winrt/base.h>

namespace cs
{
	class Feature;
}

namespace cs::ui
{
	// Standalone zero-DmUI modern native UI overlay for Fallout 4 Community Shaders.
	// Hooks the final IDXGISwapChain::Present & ResizeBuffers via Detours (compatible with
	// Upscaling Custom / DLSS / FSR / XeSS / FG on both AE and OG 1.10.163), renders
	// real-time Kawase frosted-glass panels with an editorial minimalist aesthetic.
	class NativeOverlay
	{
	public:
		enum class Mode : std::uint8_t
		{
			kDrawer = 0,     // Sleek left frosted glass drawer (~21% width, 79% live game visible)
			kFilmstrip = 1,  // Immersive bottom horizontal color style strip (~19% height, 81% visible)
		};

		enum class Tab : std::uint8_t
		{
			kOverview = 0,
			kStyles = 1,
			kWeather = 2,
			kGraphics = 3,
			kSettings = 4,
			kDeveloper = 5,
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
		void SetOpen(bool a_open) noexcept;
		void ToggleOpen() noexcept { SetOpen(!IsOpen()); }

		void SetMode(Mode a_mode) noexcept;
		[[nodiscard]] Mode GetMode() const noexcept { return _mode.load(std::memory_order_acquire); }

		bool SelectPageById(std::string_view a_id) noexcept;
		void SetPerfHudVisible(bool a_visible) noexcept { _perfHudVisible.store(a_visible, std::memory_order_release); }
		[[nodiscard]] bool IsPerfHudVisible() const noexcept { return _perfHudVisible.load(std::memory_order_acquire); }

		void SetGlassOpacity(float a_opacity) noexcept;
		[[nodiscard]] float GetGlassOpacity() const noexcept { return _glassOpacity.load(std::memory_order_acquire); }

		void SetDrawerRight(bool a_right) noexcept { _drawerRight.store(a_right, std::memory_order_release); }
		[[nodiscard]] bool IsDrawerRight() const noexcept { return _drawerRight.load(std::memory_order_acquire); }

		void SetToggleKey(std::string_view a_spec) noexcept;
		[[nodiscard]] std::string GetToggleKeyLabel() const noexcept;

		void AddToast(std::string a_text, double a_durationSec = 3.0, ToastTone a_tone = ToastTone::kInfo) noexcept;

		// Hooks invoked from Detours trampolines.
		HRESULT OnPresent(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags) noexcept;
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
		void ApplyOsCursorOnWndThread(bool a_visible) noexcept;
		[[nodiscard]] bool MatchesToggleHotkey(WPARAM a_vk) const noexcept;
		void QueryVramUsage(float& a_usedGB, float& a_budgetGB) noexcept;
		void UpdateFramerate(float a_dt) noexcept;

		void DrawFrame(float a_dt, ID3D11ShaderResourceView* a_blurSRV) noexcept;
		void DrawLeftDrawer(const theme::Metrics& a_m) noexcept;
		void DrawBottomFilmstrip(const theme::Metrics& a_m) noexcept;
		void DrawOverviewTab(const theme::Metrics& a_m) noexcept;
		void DrawWeatherTab(const theme::Metrics& a_m) noexcept;
		void DrawGraphicsTab(const theme::Metrics& a_m) noexcept;
		void DrawSettingsTab(const theme::Metrics& a_m) noexcept;
		void DrawDeveloperTab(const theme::Metrics& a_m) noexcept;
		void DrawFeatureBlock(cs::Feature& a_feature, bool a_zh, bool a_showReset) noexcept;
		void FlushAllFeatureEdits() noexcept;
		void DrawPerfCapsule(const theme::Metrics& a_m) noexcept;
		void DrawBypassCapsule(const theme::Metrics& a_m) noexcept;
		void DrawShaderCompileCapsule(const theme::Metrics& a_m) noexcept;
		void ToggleGlobalBypassLive() noexcept;
		void DrawToasts(const theme::Metrics& a_m, float a_dt) noexcept;
		void DrawEditorialCursor(const theme::Metrics& a_m) noexcept;
		void DrawInteractiveSplitScreen() noexcept;

		static void DrawStyleTileUV(std::string_view a_styleId, ImVec2& a_uv0, ImVec2& a_uv1) noexcept;
		static const char* ShortStyleName(std::string_view a_id, bool a_zh, const std::string& a_fallback) noexcept;
		static const char* ShortStyleTag(std::string_view a_id, bool a_isLut, std::int32_t a_tonemapper) noexcept;

		std::mutex _renderMutex;
		std::atomic_bool _ready{ false };
		std::atomic_bool _open{ false };
		std::atomic_bool _perfHudVisible{ false };
		std::atomic_bool _drawerRight{ false };
		std::atomic<Mode> _mode{ Mode::kDrawer };
		std::atomic<Tab> _activeTab{ Tab::kOverview };
		std::atomic<float> _glassOpacity{ 1.00f };  // Scrim opacity intensity multiplier (0.50..1.35)

		ID3D11Device* _device{};
		ID3D11DeviceContext* _context{};
		IDXGISwapChain* _swapChain{};
		HWND _hwnd{};
		WNDPROC _origWndProc{};

		winrt::com_ptr<ID3D11RenderTargetView> _backBufferRTV;
		winrt::com_ptr<ID3D11ShaderResourceView> _styleAtlasSRV;
		bool _styleAtlasAttempted{};

		ImGuiContext* _imguiCtx{};
		ImFont* _fontRegular{};
		ImFont* _fontBold{};
		NativeBlur _blur;

		std::uint32_t _bbWidth{};
		std::uint32_t _bbHeight{};
		std::chrono::steady_clock::time_point _lastTick{};
		float _smoothFps{ 60.0f };
		float _smoothFrameMs{ 16.67f };
		float _vramUsedGB{};
		float _vramBudgetGB{};
		double _vramPollAccum{ 10.0 };
		bool _inputIsolated{};
		bool _prevPollingEnabled{ true };
		int _osCursorForcedCount{};
		bool _holdPeekHide{};

		std::atomic<std::uint32_t> _toggleVk{ VK_F2 };
		std::atomic<std::uint8_t> _toggleMods{ 1 };  // bit 0: Shift, bit 1: Ctrl, bit 2: Alt
		mutable std::mutex _hotkeyMutex;
		std::string _toggleKeyLabel{ "SHIFT+F2" };

		int _styleFilter{ 0 };  // 0 All, 1 Builtin, 2 Film LUT, 3 Custom
		int _selectedGraphicsIdx{ 0 };
		int _weatherCategory{ 0 };  // 0 All, 1 Pleasant, 2 Cloudy, 3 Rainy, 4 Radstorm, 5 Dusty
		bool _weatherInstant{ true };
		float _weatherHourDraft{ 12.0f };
		bool _weatherHourDragging{ false };
		float _weatherTimeScaleDraft{ 20.0f };
		char _weatherSearchBuf[96]{};
		std::string _lastFilmstripActiveId;
		bool _filmstripScrollDirty{ true };
		bool _keepColorStyleOnPreset{ true };
		bool _perfExpanded{ false };
		bool _showSaveStylePopup{ false };
		bool _showSavePresetPopup{ false };
		char _saveNameBuf[64]{};

		host::ShaderCompileOverlayModel _compileModel;
		host::ShaderCompilePresentation _compileState;

		std::mutex _toastMutex;
		std::vector<ToastItem> _toasts;
	};
}
