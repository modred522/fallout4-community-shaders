#pragma once

#include "UI/Theme.h"

#include <atomic>
#include <cstdint>
#include <imgui.h>
#include <mutex>
#include <string>
#include <vector>
#include <windows.h>

namespace cs::ui
{
	// Built-in CJK / Chinese IME host for Commonwealth Shaders' Native UI.
	//
	// Fallout 4 creates an ANSI window (RegisterClassA / CreateWindowExA), pumps messages with
	// PeekMessageA / DispatchMessageA, and strips WM_IME_SETCONTEXT lParam to 0 in its WinProc.
	// Together those break Chinese / Japanese / Korean input in both vanilla UI and DX11/DX12 overlays.
	//
	// While the Shift+F2 panel is open, NativeOverlay upgrades the window-thread message pump to
	// PeekMessageW / DispatchMessageW and routes WM_IME_* + WM_INPUTLANGCHANGE here so:
	//   1. Windows TSF (Microsoft Pinyin, WeType) & IMM32 (Sogou, Rime, QQ Pinyin) activate cleanly
	//      without needing Alt+Tab, and never hijack WASD once the panel closes.
	//   2. Committed text is read losslessly as UTF-16 via ImmGetCompositionStringW(GCS_RESULTSTR)
	//      and fed directly to ImGui (with zero ANSI/DBCS mangling and zero double-insertion).
	//   3. A crisp dark-plate composition & candidate preview bar draws inside the overlay right
	//      below the active text caret, remaining visible even under Fullscreen or DLSS-G Flip-Model.
	class ImeSupport
	{
	public:
		static constexpr UINT kMsgSyncIme = WM_APP + 0x5D;

		void Initialize(HWND a_hwnd, ImGuiContext* a_imguiCtx) noexcept;
		void Shutdown() noexcept;

		// Called when Shift+F2 panel opens or closes (any thread -> posts kMsgSyncIme to window thread).
		void SetPanelOpen(bool a_open) noexcept;

		// Called from NativeOverlay::OnPresent to record backbuffer size for caret coordinate mapping.
		void SetBackBufferSize(std::uint32_t a_width, std::uint32_t a_height) noexcept;

		// Called from NativeOverlay::OnWndProc on the window thread.
		// Returns true when the message was fully handled (a_outResult holds the LRESULT).
		[[nodiscard]] bool HandleWndProc(
			HWND a_hwnd,
			UINT a_msg,
			WPARAM a_wParam,
			LPARAM a_lParam,
			bool a_panelOpen,
			LRESULT& a_outResult) noexcept;

		// Renders the in-overlay inline composition string & candidate popup when composing.
		void DrawOverlay(const theme::Metrics& a_metrics) noexcept;

		[[nodiscard]] bool IsComposing() const noexcept { return _composing.load(std::memory_order_acquire); }
		[[nodiscard]] bool IsImeActive() const noexcept { return _imeActive.load(std::memory_order_acquire); }

		// Installed on ImGui::GetPlatformIO().Platform_SetImeDataFn.
		static void SetImeDataCallback(ImGuiContext* a_ctx, ImGuiViewport* a_viewport, ImGuiPlatformImeData* a_data) noexcept;

	private:
		struct Snapshot
		{
			std::string compUtf8;
			std::size_t compCursorBytes{ 0 };
			std::vector<std::string> candidates;
			std::uint32_t candSelection{ 0 };
			std::uint32_t candPageStart{ 0 };
			std::uint32_t candPageSize{ 0 };
			std::uint32_t candCount{ 0 };
			bool composing{ false };
			bool wantVisible{ false };
			bool imeOpen{ false };
			bool nativeMode{ false };
			ImVec2 caretDisplayPos{ 0.0f, 0.0f };
			float caretLineHeight{ 20.0f };
		};

		void SyncContextOnWindowThread(bool a_enable) noexcept;
		void UpdateImmWindowPositionOnWindowThread() noexcept;
		void RefreshCandidateList(HIMC a_himc) noexcept;
		void RefreshImeStatus(HIMC a_himc) noexcept;
		void ClearCompositionState() noexcept;
		void OnImGuiImeData(const ImGuiPlatformImeData& a_data) noexcept;

		HWND _hwnd{};
		ImGuiContext* _imguiCtx{};
		std::atomic_uint32_t _bbWidth{ 0 };
		std::atomic_uint32_t _bbHeight{ 0 };
		std::atomic_bool _panelOpen{ false };
		std::atomic_bool _wantTextInput{ false };
		std::atomic_bool _composing{ false };
		std::atomic_bool _imeActive{ false };
		bool _imeAttached{ false };
		bool _resultCommittedInComposition{ false };

		mutable std::mutex _mutex;
		Snapshot _state{};
		POINT _lastSyncedClientCaret{ -10000, -10000 };
		int _lastSyncedLineHeight{ 0 };
		bool _lastSyncedWantVisible{ false };
	};
}
