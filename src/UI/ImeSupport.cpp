#include "UI/ImeSupport.h"

#include "Log.h"
#include "UI/Theme.h"
#include "UI/Widgets.h"

#include <imm.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

namespace cs::ui
{
	namespace
	{
		auto* L = cs::log::Get("cs.ui.ime");
		ImeSupport* g_activeIme = nullptr;

		[[nodiscard]] std::string WideToUtf8(const wchar_t* a_wide, std::size_t a_wchars)
		{
			if (!a_wide || a_wchars == 0)
				return {};
			const int needed = WideCharToMultiByte(
				CP_UTF8, 0, a_wide, static_cast<int>(a_wchars), nullptr, 0, nullptr, nullptr);
			if (needed <= 0)
				return {};
			std::string utf8(static_cast<std::size_t>(needed), '\0');
			WideCharToMultiByte(
				CP_UTF8, 0, a_wide, static_cast<int>(a_wchars), utf8.data(), needed, nullptr, nullptr);
			return utf8;
		}

		[[nodiscard]] std::string WideToUtf8(const wchar_t* a_zstr)
		{
			if (!a_zstr || a_zstr[0] == L'\0')
				return {};
			return WideToUtf8(a_zstr, std::wcslen(a_zstr));
		}

		[[nodiscard]] bool ReadCompositionStringW(HIMC a_himc, DWORD a_index, std::wstring& a_out)
		{
			a_out.clear();
			const LONG bytes = ImmGetCompositionStringW(a_himc, a_index, nullptr, 0);
			if (bytes <= 0)
				return false;
			const std::size_t count = static_cast<std::size_t>(bytes) / sizeof(wchar_t);
			a_out.resize(count);
			const LONG got = ImmGetCompositionStringW(a_himc, a_index, a_out.data(), static_cast<DWORD>(bytes));
			if (got <= 0) {
				a_out.clear();
				return false;
			}
			a_out.resize(static_cast<std::size_t>(got) / sizeof(wchar_t));
			while (!a_out.empty() && a_out.back() == L'\0')
				a_out.pop_back();
			return !a_out.empty();
		}
	}

	void ImeSupport::Initialize(HWND a_hwnd, ImGuiContext* a_imguiCtx) noexcept
	{
		_hwnd = a_hwnd;
		_imguiCtx = a_imguiCtx;
		g_activeIme = this;
		if (_imguiCtx) {
			ImGui::SetCurrentContext(_imguiCtx);
			ImGui::GetPlatformIO().Platform_SetImeDataFn = &ImeSupport::SetImeDataCallback;
		}
	}

	void ImeSupport::Shutdown() noexcept
	{
		if (g_activeIme == this)
			g_activeIme = nullptr;
		if (_imguiCtx) {
			ImGui::SetCurrentContext(_imguiCtx);
			auto& pio = ImGui::GetPlatformIO();
			if (pio.Platform_SetImeDataFn == &ImeSupport::SetImeDataCallback)
				pio.Platform_SetImeDataFn = nullptr;
		}
		if (_hwnd && _imeAttached) {
			if (HIMC himc = ImmGetContext(_hwnd)) {
				ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
				ImmReleaseContext(_hwnd, himc);
			}
			ImmAssociateContextEx(_hwnd, nullptr, 0);
			_imeAttached = false;
		}
		ClearCompositionState();
		_wantTextInput.store(false, std::memory_order_release);
		_hwnd = nullptr;
		_imguiCtx = nullptr;
	}

	void ImeSupport::SetBackBufferSize(std::uint32_t a_width, std::uint32_t a_height) noexcept
	{
		_bbWidth.store(a_width, std::memory_order_relaxed);
		_bbHeight.store(a_height, std::memory_order_relaxed);
	}

	void ImeSupport::SetPanelOpen(bool a_open) noexcept
	{
		if (_panelOpen.exchange(a_open, std::memory_order_acq_rel) == a_open)
			return;
		if (!a_open) {
			_wantTextInput.store(false, std::memory_order_release);
			ClearCompositionState();
		}
		if (_hwnd) {
			const bool shouldEnable = a_open && _wantTextInput.load(std::memory_order_acquire);
			if (GetCurrentThreadId() == GetWindowThreadProcessId(_hwnd, nullptr)) {
				SyncContextOnWindowThread(shouldEnable);
			} else {
				PostMessageW(_hwnd, kMsgSyncIme, shouldEnable ? 1u : 0u, 0);
			}
		}
	}

	void ImeSupport::SetImeDataCallback(ImGuiContext*, ImGuiViewport*, ImGuiPlatformImeData* a_data) noexcept
	{
		if (g_activeIme && a_data)
			g_activeIme->OnImGuiImeData(*a_data);
	}

	void ImeSupport::OnImGuiImeData(const ImGuiPlatformImeData& a_data) noexcept
	{
		const bool wantVisible = a_data.WantVisible || a_data.WantTextInput;
		const bool prevWant = _wantTextInput.exchange(wantVisible, std::memory_order_acq_rel);
		bool needSync = false;
		{
			std::scoped_lock lock(_mutex);
			const bool posMoved =
				std::fabs(_state.caretDisplayPos.x - a_data.InputPos.x) >= 2.0f ||
				std::fabs(_state.caretDisplayPos.y - a_data.InputPos.y) >= 2.0f ||
				std::fabs(_state.caretLineHeight - a_data.InputLineHeight) >= 2.0f;
			needSync = (wantVisible != prevWant) || (wantVisible != _state.wantVisible) || (wantVisible && posMoved);
			_state.wantVisible = wantVisible;
			_state.caretDisplayPos = a_data.InputPos;
			_state.caretLineHeight = a_data.InputLineHeight > 1.0f ? a_data.InputLineHeight : 20.0f;
		}
		if (needSync && _hwnd && _panelOpen.load(std::memory_order_acquire)) {
			// lParam=1 refreshes attachment (when focus changes) and caret coordinates while panel is open.
			PostMessageW(_hwnd, kMsgSyncIme, wantVisible ? 1u : 0u, 1);
		}
	}

	void ImeSupport::SyncContextOnWindowThread(bool a_enable) noexcept
	{
		if (!_hwnd)
			return;

		if (a_enable) {
			if (!_imeAttached) {
				// Re-associate the default IME context only when a text input is focused inside the open panel,
				// and cycle WM_IME_SETCONTEXT FALSE -> TRUE so Windows 10/11 TSF re-applies candidate UI.
				ImmAssociateContextEx(_hwnd, nullptr, IACE_DEFAULT);
				const LPARAM showUi = static_cast<LPARAM>(ISC_SHOWUIALL & ~ISC_SHOWUICOMPOSITIONWINDOW);
				DefWindowProcW(_hwnd, WM_IME_SETCONTEXT, FALSE, 0);
				DefWindowProcW(_hwnd, WM_IME_SETCONTEXT, TRUE, showUi);
				_imeAttached = true;
			}
			UpdateImmWindowPositionOnWindowThread();
			if (HIMC himc = ImmGetContext(_hwnd)) {
				RefreshImeStatus(himc);
				ImmReleaseContext(_hwnd, himc);
			}
		} else {
			if (HIMC himc = ImmGetContext(_hwnd)) {
				ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
				ImmReleaseContext(_hwnd, himc);
			}
			ClearCompositionState();
			_imeActive.store(false, std::memory_order_release);
			_lastSyncedWantVisible = false;
			// Detach IME from Fallout 4's HWND whenever the panel closes or no text field is focused
			// so CJK IME never intercepts `~` console, WASD, or gameplay hotkeys via VK_PROCESSKEY.
			ImmAssociateContextEx(_hwnd, nullptr, 0);
			DefWindowProcW(_hwnd, WM_IME_SETCONTEXT, TRUE, 0);
			_imeAttached = false;
		}
	}

	void ImeSupport::UpdateImmWindowPositionOnWindowThread() noexcept
	{
		if (!_hwnd)
			return;

		ImVec2 displayPos{};
		float displayLineH = 20.0f;
		bool wantVisible = false;
		{
			std::scoped_lock lock(_mutex);
			displayPos = _state.caretDisplayPos;
			displayLineH = _state.caretLineHeight;
			wantVisible = _state.wantVisible;
		}
		if (!wantVisible) {
			_lastSyncedWantVisible = false;
			return;
		}

		RECT rc{};
		POINT clientCaret{ static_cast<LONG>(std::lround(displayPos.x)), static_cast<LONG>(std::lround(displayPos.y)) };
		int clientLineH = (std::max)(12, static_cast<int>(std::lround(displayLineH)));
		const std::uint32_t bbW = _bbWidth.load(std::memory_order_relaxed);
		const std::uint32_t bbH = _bbHeight.load(std::memory_order_relaxed);
		if (GetClientRect(_hwnd, &rc) && rc.right > 0 && rc.bottom > 0 && bbW > 0 && bbH > 0) {
			const float sx = static_cast<float>(rc.right) / static_cast<float>(bbW);
			const float sy = static_cast<float>(rc.bottom) / static_cast<float>(bbH);
			clientCaret.x = static_cast<LONG>(std::lround(displayPos.x * sx));
			clientCaret.y = static_cast<LONG>(std::lround(displayPos.y * sy));
			clientLineH = (std::max)(12, static_cast<int>(std::lround(displayLineH * sy)));
		}

		if (_lastSyncedWantVisible &&
			std::abs(clientCaret.x - _lastSyncedClientCaret.x) < 2 &&
			std::abs(clientCaret.y - _lastSyncedClientCaret.y) < 2 &&
			std::abs(clientLineH - _lastSyncedLineHeight) < 2) {
			return;
		}
		_lastSyncedWantVisible = true;
		_lastSyncedClientCaret = clientCaret;
		_lastSyncedLineHeight = clientLineH;

		HIMC himc = ImmGetContext(_hwnd);
		if (!himc)
			return;

		COMPOSITIONFORM cf{};
		cf.dwStyle = CFS_FORCE_POSITION;
		cf.ptCurrentPos = clientCaret;
		ImmSetCompositionWindow(himc, &cf);

		CANDIDATEFORM cand{};
		cand.dwIndex = 0;
		cand.dwStyle = CFS_EXCLUDE;
		cand.ptCurrentPos = POINT{ clientCaret.x, clientCaret.y + clientLineH + 4 };
		cand.rcArea = RECT{ clientCaret.x, clientCaret.y, clientCaret.x + 1, clientCaret.y + clientLineH + 6 };
		ImmSetCandidateWindow(himc, &cand);

		LOGFONTW lf{};
		lf.lfHeight = -clientLineH;
		lf.lfWeight = FW_NORMAL;
		lf.lfCharSet = DEFAULT_CHARSET;
		wcsncpy_s(lf.lfFaceName, LF_FACESIZE, L"Microsoft YaHei UI", _TRUNCATE);
		ImmSetCompositionFontW(himc, &lf);

		RefreshImeStatus(himc);
		ImmReleaseContext(_hwnd, himc);
	}

	void ImeSupport::RefreshImeStatus(HIMC a_himc) noexcept
	{
		if (!a_himc)
			return;
		const bool open = ImmGetOpenStatus(a_himc) != FALSE;
		DWORD conv = 0;
		DWORD sent = 0;
		const bool hasConv = ImmGetConversionStatus(a_himc, &conv, &sent) != FALSE;
		const bool nativeMode = open && hasConv && ((conv & IME_CMODE_NATIVE) != 0);
		_imeActive.store(nativeMode, std::memory_order_release);
		std::scoped_lock lock(_mutex);
		_state.imeOpen = open;
		_state.nativeMode = nativeMode;
	}

	void ImeSupport::RefreshCandidateList(HIMC a_himc) noexcept
	{
		if (!a_himc)
			return;
		std::vector<std::string> items;
		std::uint32_t selection = 0;
		std::uint32_t pageStart = 0;
		std::uint32_t pageSize = 0;
		std::uint32_t count = 0;

		const DWORD bytes = ImmGetCandidateListW(a_himc, 0, nullptr, 0);
		if (bytes >= sizeof(CANDIDATELIST)) {
			std::vector<std::uint8_t> buf(bytes);
			auto* list = reinterpret_cast<CANDIDATELIST*>(buf.data());
			if (ImmGetCandidateListW(a_himc, 0, list, bytes) >= sizeof(CANDIDATELIST) && list->dwCount > 0) {
				count = list->dwCount;
				selection = list->dwSelection;
				pageStart = list->dwPageStart;
				pageSize = list->dwPageSize > 0 ? list->dwPageSize : 9u;
				const std::uint32_t end = (std::min)(count, pageStart + (std::min)(pageSize, 9u));
				items.reserve(end > pageStart ? (end - pageStart) : 0u);
				for (std::uint32_t i = pageStart; i < end; ++i) {
					const DWORD offset = list->dwOffset[i];
					if (offset < bytes) {
						const auto* str = reinterpret_cast<const wchar_t*>(buf.data() + offset);
						items.push_back(WideToUtf8(str));
					}
				}
			}
		}

		std::scoped_lock lock(_mutex);
		_state.candidates = std::move(items);
		_state.candSelection = selection;
		_state.candPageStart = pageStart;
		_state.candPageSize = pageSize;
		_state.candCount = count;
	}

	void ImeSupport::ClearCompositionState() noexcept
	{
		_composing.store(false, std::memory_order_release);
		_resultCommittedInComposition = false;
		std::scoped_lock lock(_mutex);
		_state.compUtf8.clear();
		_state.compCursorBytes = 0;
		_state.candidates.clear();
		_state.candSelection = 0;
		_state.candPageStart = 0;
		_state.candPageSize = 0;
		_state.candCount = 0;
		_state.composing = false;
	}

	bool ImeSupport::HandleWndProc(
		HWND a_hwnd,
		UINT a_msg,
		WPARAM a_wParam,
		LPARAM a_lParam,
		bool a_panelOpen,
		LRESULT& a_outResult) noexcept
	{
		if (a_msg == kMsgSyncIme) {
			const bool shouldEnable = a_panelOpen && (a_wParam != 0) && _wantTextInput.load(std::memory_order_acquire);
			if (a_lParam == 1) {
				if (shouldEnable != _imeAttached) {
					SyncContextOnWindowThread(shouldEnable);
				} else if (shouldEnable) {
					UpdateImmWindowPositionOnWindowThread();
				}
			} else {
				SyncContextOnWindowThread(shouldEnable);
			}
			a_outResult = 0;
			return true;
		}

		if (a_msg == WM_KILLFOCUS || (a_msg == WM_ACTIVATE && LOWORD(a_wParam) == WA_INACTIVE)) {
			if (_composing.load(std::memory_order_acquire) || _imeAttached) {
				if (HIMC himc = ImmGetContext(a_hwnd)) {
					ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
					ImmReleaseContext(a_hwnd, himc);
				}
				ClearCompositionState();
			}
			return false;
		}

		if (!a_panelOpen)
			return false;

		switch (a_msg) {
		case WM_IME_SETCONTEXT:
			{
				// Preserve candidate UI only while an overlay text input is focused; hide legacy OS composition box.
				const LPARAM filtered = _wantTextInput.load(std::memory_order_acquire) ?
				                            (a_lParam & ~static_cast<LPARAM>(ISC_SHOWUICOMPOSITIONWINDOW)) :
				                            0;
				a_outResult = DefWindowProcW(a_hwnd, a_msg, a_wParam, filtered);
				return true;
			}

		case WM_IME_STARTCOMPOSITION:
			{
				_composing.store(true, std::memory_order_release);
				_resultCommittedInComposition = false;
				UpdateImmWindowPositionOnWindowThread();
				{
					std::scoped_lock lock(_mutex);
					_state.composing = true;
				}
				a_outResult = DefWindowProcW(a_hwnd, a_msg, a_wParam, a_lParam);
				return true;
			}

		case WM_IME_COMPOSITION:
			{
				HIMC himc = ImmGetContext(a_hwnd);
				if (himc) {
					if ((a_lParam & GCS_RESULTSTR) != 0) {
						std::wstring resultW;
						if (ReadCompositionStringW(himc, GCS_RESULTSTR, resultW) && _imguiCtx) {
							ImGui::SetCurrentContext(_imguiCtx);
							auto& io = ImGui::GetIO();
							for (wchar_t wc : resultW) {
								if (wc != L'\0')
									io.AddInputCharacterUTF16(static_cast<ImWchar16>(wc));
							}
							_resultCommittedInComposition = true;
						}
						std::scoped_lock lock(_mutex);
						_state.compUtf8.clear();
						_state.compCursorBytes = 0;
						_state.candidates.clear();
						_state.candCount = 0;
					}

					if ((a_lParam & GCS_COMPSTR) != 0) {
						std::wstring compW;
						const bool hasComp = ReadCompositionStringW(himc, GCS_COMPSTR, compW);
						std::size_t cursorBytes = 0;
						std::string compUtf8;
						if (hasComp) {
							const LONG rawCursor = ImmGetCompositionStringW(himc, GCS_CURSORPOS, nullptr, 0);
							const std::size_t cursorW = rawCursor >= 0 ? (std::min)(static_cast<std::size_t>(rawCursor), compW.size()) : compW.size();
							compUtf8 = WideToUtf8(compW.data(), compW.size());
							cursorBytes = WideToUtf8(compW.data(), cursorW).size();
						}
						{
							std::scoped_lock lock(_mutex);
							_state.compUtf8 = std::move(compUtf8);
							_state.compCursorBytes = cursorBytes;
							_state.composing = !_state.compUtf8.empty();
						}
						_composing.store(hasComp, std::memory_order_release);
						RefreshCandidateList(himc);
						UpdateImmWindowPositionOnWindowThread();
					} else if (a_lParam == 0) {
						ClearCompositionState();
					} else if ((a_lParam & GCS_RESULTSTR) != 0) {
						_composing.store(false, std::memory_order_release);
						std::scoped_lock lock(_mutex);
						_state.composing = false;
					}

					RefreshImeStatus(himc);
					ImmReleaseContext(a_hwnd, himc);
				}

				// Strip GCS_RESULTSTR before DefWindowProcW so Windows does not emit duplicate WM_IME_CHAR / WM_CHAR.
				const LPARAM remaining = a_lParam & ~static_cast<LPARAM>(GCS_RESULTSTR);
				a_outResult = remaining != 0 ? DefWindowProcW(a_hwnd, a_msg, a_wParam, remaining) : 0;
				return true;
			}

		case WM_IME_ENDCOMPOSITION:
			{
				ClearCompositionState();
				a_outResult = DefWindowProcW(a_hwnd, a_msg, a_wParam, a_lParam);
				return true;
			}

		case WM_IME_NOTIFY:
			{
				if (HIMC himc = ImmGetContext(a_hwnd)) {
					switch (a_wParam) {
					case IMN_OPENCANDIDATE:
					case IMN_CHANGECANDIDATE:
						RefreshCandidateList(himc);
						UpdateImmWindowPositionOnWindowThread();
						break;
					case IMN_CLOSECANDIDATE:
						{
							std::scoped_lock lock(_mutex);
							_state.candidates.clear();
							_state.candCount = 0;
						}
						break;
					case IMN_SETOPENSTATUS:
					case IMN_SETCONVERSIONMODE:
						RefreshImeStatus(himc);
						break;
					default:
						break;
					}
					ImmReleaseContext(a_hwnd, himc);
				}
				a_outResult = DefWindowProcW(a_hwnd, a_msg, a_wParam, a_lParam);
				return true;
			}

		case WM_IME_CHAR:
			{
				// Already committed as lossless UTF-16 in WM_IME_COMPOSITION(GCS_RESULTSTR).
				// Fallback only when a non-standard IME sends WM_IME_CHAR directly without GCS_RESULTSTR.
				if (!_resultCommittedInComposition && _imguiCtx && a_wParam > 0 && a_wParam < 0x10000) {
					ImGui::SetCurrentContext(_imguiCtx);
					ImGui::GetIO().AddInputCharacterUTF16(static_cast<ImWchar16>(a_wParam));
				}
				a_outResult = 0;
				return true;
			}

		case WM_IME_REQUEST:
		case WM_INPUTLANGCHANGEREQUEST:
			a_outResult = DefWindowProcW(a_hwnd, a_msg, a_wParam, a_lParam);
			return true;

		case WM_INPUTLANGCHANGE:
			{
				if (HIMC himc = ImmGetContext(a_hwnd)) {
					RefreshImeStatus(himc);
					ImmReleaseContext(a_hwnd, himc);
				}
				a_outResult = DefWindowProcW(a_hwnd, a_msg, a_wParam, a_lParam);
				return true;
			}

		case WM_CHAR:
			{
				// Always feed UTF-16 directly to ImGui instead of ImGui_ImplWin32_WndProcHandler's
				// IsWindowUnicode(hwnd) branch, which drops high bytes whenever an outer third-party
				// subclass (such as Upscaling.dll) uses SetWindowLongPtrA on Fallout 4's HWND.
				if (_imguiCtx && a_wParam > 0 && a_wParam < 0x10000) {
					ImGui::SetCurrentContext(_imguiCtx);
					ImGui::GetIO().AddInputCharacterUTF16(static_cast<ImWchar16>(a_wParam));
				}
				a_outResult = 0;
				return true;
			}

		case WM_UNICHAR:
			{
				if (a_wParam == UNICODE_NOCHAR) {
					a_outResult = TRUE;
					return true;
				}
				if (_imguiCtx && a_wParam > 0) {
					ImGui::SetCurrentContext(_imguiCtx);
					ImGui::GetIO().AddInputCharacter(static_cast<unsigned int>(a_wParam));
				}
				a_outResult = 0;
				return true;
			}

		default:
			return false;
		}
	}

	void ImeSupport::DrawOverlay(const theme::Metrics& a_metrics) noexcept
	{
		Snapshot snap;
		{
			std::scoped_lock lock(_mutex);
			if (!_state.composing && _state.compUtf8.empty() && _state.candidates.empty())
				return;
			snap = _state;
		}
		if (snap.compUtf8.empty() && snap.candidates.empty())
			return;

		const auto& ctx = widgets::GetFrameContext();
		auto* dl = ImGui::GetForegroundDrawList();
		if (!dl || !ctx.sans)
			return;

		const float s = a_metrics.scale;
		const float fontSize = a_metrics.FontValue();
		const float candSize = a_metrics.FontSmall();
		const float padX = 12.0f * s;
		const float padY = 8.0f * s;
		const float gapY = 6.0f * s;

		// Measure pre-edit composition line + optional IMM32 candidate row.
		const std::string tag = snap.nativeMode ? "中" : "IME";
		const ImVec2 tagSz = widgets::Measure(ctx.sans, candSize, tag);
		const ImVec2 compSz = widgets::Measure(ctx.sans, fontSize, snap.compUtf8.empty() ? " " : snap.compUtf8);
		float boxW = padX * 2.0f + tagSz.x + 10.0f * s + compSz.x + 8.0f * s;
		float boxH = padY * 2.0f + (std::max)(fontSize, candSize);

		struct CandLayout
		{
			std::string label;
			float width{ 0.0f };
			bool selected{ false };
		};
		std::vector<CandLayout> cands;
		float candRowW = 0.0f;
		if (!snap.candidates.empty()) {
			cands.reserve(snap.candidates.size());
			for (std::size_t i = 0; i < snap.candidates.size(); ++i) {
				std::string lbl = std::format("{}.{}", i + 1, snap.candidates[i]);
				const float w = widgets::Measure(ctx.sans, candSize, lbl).x;
				const bool sel = (snap.candPageStart + static_cast<std::uint32_t>(i)) == snap.candSelection;
				cands.push_back(CandLayout{ std::move(lbl), w, sel });
				candRowW += w + 14.0f * s;
			}
			boxW = (std::max)(boxW, padX * 2.0f + candRowW);
			boxH += gapY + candSize + 4.0f * s;
		}

		// Anchor directly below the active text caret, clamped cleanly inside the viewport.
		const float margin = 12.0f * s;
		float x = snap.caretDisplayPos.x;
		float y = snap.caretDisplayPos.y + snap.caretLineHeight + 6.0f * s;
		if (x + boxW > ctx.displaySize.x - margin)
			x = (std::max)(margin, ctx.displaySize.x - margin - boxW);
		if (y + boxH > ctx.displaySize.y - margin)
			y = (std::max)(margin, snap.caretDisplayPos.y - boxH - 6.0f * s);

		const ImVec2 lo(std::floor(x), std::floor(y));
		const ImVec2 hi(std::floor(x + boxW), std::floor(y + boxH));
		widgets::Plate(dl, lo, hi, 0.94f);
		widgets::Stroke(dl, ImVec2(lo.x, hi.y - widgets::Hair() * 2.0f), hi, theme::Palette::Amber, 0.85f);

		// Language badge ("中" / "IME")
		const ImVec2 tagPos(lo.x + padX, lo.y + padY + (fontSize - candSize) * 0.5f);
		dl->AddText(ctx.sans, candSize, tagPos, theme::ToU32(theme::Palette::Amber), tag.c_str());

		// Live composition string + cursor caret
		const ImVec2 compPos(tagPos.x + tagSz.x + 10.0f * s, lo.y + padY);
		if (!snap.compUtf8.empty()) {
			dl->AddText(ctx.sans, fontSize, compPos, theme::ToU32(theme::Palette::Bright), snap.compUtf8.c_str());
			const std::size_t clampedBytes = (std::min)(snap.compCursorBytes, snap.compUtf8.size());
			const float caretOff = clampedBytes > 0 ? widgets::Measure(ctx.sans, fontSize, std::string_view(snap.compUtf8.data(), clampedBytes)).x : 0.0f;
			const float cx = std::floor(compPos.x + caretOff);
			dl->AddLine(
				ImVec2(cx, compPos.y + 1.0f * s),
				ImVec2(cx, compPos.y + fontSize - 1.0f * s),
				theme::ToU32(theme::Palette::Amber),
				(std::max)(1.5f, 1.5f * s));
		}

		// Optional IMM32 candidate row (Sogou / Rime / QQ Pinyin / Fullscreen fallback)
		if (!cands.empty()) {
			const float cy = lo.y + padY + (std::max)(fontSize, candSize) + gapY;
			widgets::Stroke(dl, ImVec2(lo.x + padX, cy - gapY * 0.5f), ImVec2(hi.x - padX, cy - gapY * 0.5f), theme::Palette::Line, 0.55f);
			float cx = lo.x + padX;
			for (const auto& c : cands) {
				const ImU32 col = theme::ToU32(c.selected ? theme::Palette::Amber : theme::Palette::TextBody);
				dl->AddText(ctx.sans, candSize, ImVec2(cx, cy), col, c.label.c_str());
				cx += c.width + 14.0f * s;
			}
		}
	}
}
