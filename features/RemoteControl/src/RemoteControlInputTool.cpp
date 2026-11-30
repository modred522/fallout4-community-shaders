#include "RemoteControlTools.h"

#include "Log.h"

#include <atomic>
#include <filesystem>

namespace cs::features::remote_control
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.remotecontrol");

		// Test isolation: while set, the game stops polling the physical keyboard, mouse and gamepad, so a user working
		// on the same machine cannot move an automated camera or press keys into a running test. Input that tools inject
		// into the input event queue (DevBench's keyboard dispatch) does not come from polling and still arrives. The
		// game's window also stays out of the user's way: it never takes the focus (a click on it does not activate it),
		// sits under the user's windows and leaves the cursor alone (no clip, no recentring, no hiding).
		std::atomic<bool> g_isolated{ false };
		// A test session: DevBench is installed (the DevBench Test profile only), so the game starts isolated.
		std::atomic<bool> g_testSession{ false };
		// The game's main window, from its CreateWindowExA.
		std::atomic<HWND> g_window{ nullptr };

		// The game's own user32 imports, replaced while a test session runs (the originals they forward to).
		decltype(&::CreateWindowExA) g_createWindowExA = nullptr;
		decltype(&::ShowWindow) g_showWindow = nullptr;
		decltype(&::SetForegroundWindow) g_setForegroundWindow = nullptr;
		decltype(&::SetFocus) g_setFocus = nullptr;
		decltype(&::SetWindowPos) g_setWindowPos = nullptr;
		decltype(&::ClipCursor) g_clipCursor = nullptr;
		decltype(&::SetCursorPos) g_setCursorPos = nullptr;
		decltype(&::ShowCursor) g_showCursor = nullptr;

		bool Isolated() noexcept
		{
			return g_isolated.load(std::memory_order_acquire);
		}

		bool IsGameWindow(HWND a_window) noexcept
		{
			const HWND window = g_window.load(std::memory_order_acquire);
			return window && a_window == window;
		}

		// Under every other window, without taking the focus (our own user32 import, not the game's hooked one).
		void SendToBack(HWND a_window) noexcept
		{
			::SetWindowPos(a_window, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
		}

		HWND WINAPI CreateWindowExAHook(DWORD a_exStyle, LPCSTR a_class, LPCSTR a_name, DWORD a_style, int a_x, int a_y, int a_width, int a_height,
			HWND a_parent, HMENU a_menu, HINSTANCE a_instance, LPVOID a_param)
		{
			const bool topLevel = !a_parent && !(a_style & WS_CHILD);
			if (topLevel && Isolated())
				a_exStyle |= WS_EX_NOACTIVATE;
			const HWND window = g_createWindowExA(a_exStyle, a_class, a_name, a_style, a_x, a_y, a_width, a_height, a_parent, a_menu, a_instance, a_param);
			if (topLevel && window) {
				HWND expected = nullptr;
				if (g_window.compare_exchange_strong(expected, window, std::memory_order_acq_rel))
					L->info("Test isolation: the game's window {:#x} is created without activation", reinterpret_cast<std::uintptr_t>(window));
			}
			return window;
		}

		BOOL WINAPI ShowWindowHook(HWND a_window, int a_command)
		{
			if (!Isolated() || !IsGameWindow(a_window))
				return g_showWindow(a_window, a_command);
			const int requested = a_command;
			switch (a_command) {
			case SW_SHOWNORMAL:
			case SW_SHOW:
			case SW_SHOWDEFAULT:
			case SW_RESTORE:
			case SW_SHOWMAXIMIZED:
				a_command = SW_SHOWNOACTIVATE;
				break;
			case SW_SHOWMINIMIZED:
				a_command = SW_SHOWMINNOACTIVE;
				break;
			default:
				break;
			}
			const BOOL result = g_showWindow(a_window, a_command);
			if (a_command != SW_HIDE)
				SendToBack(a_window);
			L->info("Test isolation: the game's window shown without activation (ShowWindow {} -> {})", requested, a_command);
			return result;
		}

		BOOL WINAPI SetForegroundWindowHook(HWND a_window)
		{
			return Isolated() ? TRUE : g_setForegroundWindow(a_window);
		}

		HWND WINAPI SetFocusHook(HWND a_window)
		{
			return Isolated() ? ::GetFocus() : g_setFocus(a_window);
		}

		BOOL WINAPI SetWindowPosHook(HWND a_window, HWND a_after, int a_x, int a_y, int a_width, int a_height, UINT a_flags)
		{
			if (Isolated() && IsGameWindow(a_window)) {
				// Moved and sized as asked, but never raised or activated.
				a_flags |= SWP_NOACTIVATE;
				if (a_after == HWND_TOP || a_after == HWND_TOPMOST || a_after == HWND_NOTOPMOST)
					a_flags |= SWP_NOZORDER;
			}
			return g_setWindowPos(a_window, a_after, a_x, a_y, a_width, a_height, a_flags);
		}

		BOOL WINAPI ClipCursorHook(const RECT* a_rect)
		{
			return Isolated() ? TRUE : g_clipCursor(a_rect);
		}

		BOOL WINAPI SetCursorPosHook(int a_x, int a_y)
		{
			return Isolated() ? TRUE : g_setCursorPos(a_x, a_y);
		}

		// The game hides the cursor with loops like while (ShowCursor(FALSE) >= 0): the count it would reach ends them.
		int WINAPI ShowCursorHook(BOOL a_show)
		{
			return Isolated() ? (a_show ? 0 : -1) : g_showCursor(a_show);
		}

		// An already open window follows a change of isolation: not activatable, under the user's windows and with any
		// cursor clip the game set released while on; activatable again while off.
		void ApplyWindowIsolation(bool a_on) noexcept
		{
			const HWND window = g_window.load(std::memory_order_acquire);
			if (!window || !::IsWindow(window))
				return;
			const LONG_PTR style = ::GetWindowLongPtrW(window, GWL_EXSTYLE);
			::SetWindowLongPtrW(window, GWL_EXSTYLE, a_on ? (style | WS_EX_NOACTIVATE) : (style & ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE)));
			if (!a_on)
				return;
			if (::GetForegroundWindow() == window) {
				// The foreground process may hand the focus on: to the first visible window under the game's.
				for (HWND next = ::GetWindow(window, GW_HWNDNEXT); next; next = ::GetWindow(next, GW_HWNDNEXT)) {
					if (::IsWindowVisible(next) && !::IsIconic(next) && !(::GetWindowLongPtrW(next, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) {
						::SetForegroundWindow(next);
						break;
					}
				}
			}
			RECT clip{}, rect{};
			if (::GetClipCursor(&clip) && ::GetWindowRect(window, &rect) && clip.left >= rect.left && clip.top >= rect.top && clip.right <= rect.right &&
				clip.bottom <= rect.bottom)
				::ClipCursor(nullptr);
			SendToBack(window);
		}

		RE::BSInputDeviceManager* Devices() noexcept
		{
			return RE::BSInputDeviceManager::GetSingleton();
		}

		Json State()
		{
			const auto* devices = Devices();
			const HWND window = g_window.load(std::memory_order_acquire);
			return { { "isolated", g_isolated.load(std::memory_order_acquire) },
				{ "testSession", g_testSession.load(std::memory_order_acquire) },
				{ "pollingEnabled", devices ? Json(devices->pollingEnabled) : Json(nullptr) },
				{ "windowForeground", window ? Json(::GetForegroundWindow() == window) : Json(nullptr) } };
		}

		Json Isolate(bool a_on)
		{
			auto* devices = Devices();
			if (!devices)
				return Error("the game's input device manager is not available yet");
			g_isolated.store(a_on, std::memory_order_release);
			// Applied now; EnforceInputIsolation keeps it applied every frame (the game may re-enable polling, e.g. when
			// its window regains focus).
			devices->pollingEnabled = !a_on;
			ApplyWindowIsolation(a_on);
			return State();
		}

		Json Handle(const Json& a_args)
		{
			const auto action = a_args.value("action", std::string{ "state" });
			if (action == "state")
				return OnFrame([] { return State(); });
			if (action == "isolate") {
				const auto on = a_args.find("on");
				if (on == a_args.end() || !on->is_boolean())
					return Error("isolate needs on: boolean");
				return OnFrame([value = on->get<bool>()] { return Isolate(value); });
			}
			return Error("unknown action (isolate|state)", { { "action", action } });
		}
	}

	void InstallTestIsolation() noexcept
	{
		std::error_code ec;
		if (!std::filesystem::exists(L"Data/F4SE/Plugins/devbench.dll", ec))
			return;
		g_testSession.store(true, std::memory_order_release);
		g_isolated.store(true, std::memory_order_release);
		const auto& exe = REX::FModule::GetExecutingModule();
		std::size_t installed = 0;
		const auto hook = [&]<class F>(const char* a_name, F a_hook, F& a_original) {
			const auto previous = exe.SetImportFunctionAddress(a_name, "user32.dll", reinterpret_cast<std::uintptr_t>(a_hook));
			if (previous && previous != reinterpret_cast<std::uintptr_t>(a_hook)) {
				a_original = reinterpret_cast<F>(previous);
				++installed;
			} else {
				L->warn("Test isolation: the game's {} import could not be replaced", a_name);
			}
		};
		hook("CreateWindowExA", &CreateWindowExAHook, g_createWindowExA);
		hook("ShowWindow", &ShowWindowHook, g_showWindow);
		hook("SetForegroundWindow", &SetForegroundWindowHook, g_setForegroundWindow);
		hook("SetFocus", &SetFocusHook, g_setFocus);
		hook("SetWindowPos", &SetWindowPosHook, g_setWindowPos);
		hook("ClipCursor", &ClipCursorHook, g_clipCursor);
		hook("SetCursorPos", &SetCursorPosHook, g_setCursorPos);
		hook("ShowCursor", &ShowCursorHook, g_showCursor);
		L->info("Test session (DevBench installed): the game starts isolated from the user's input and desktop ({} of 8 window and cursor imports replaced)", installed);
	}

	void EnforceInputIsolation() noexcept
	{
		if (!g_isolated.load(std::memory_order_acquire))
			return;
		if (auto* devices = Devices(); devices && devices->pollingEnabled)
			devices->pollingEnabled = false;
	}

	const Tool kInputTool{
		"communityshaders.input",
		R"({"description":"Test isolation from the user's own input. isolate: params on (boolean); while on, the game stops polling the physical keyboard, mouse and gamepad (re-applied every frame), so the user's mouse and keys no longer reach a running test; input injected into the game's event queue (DevBench keyboard dispatch), console commands and camera control still work. The game window also stays out of the user's way while on: it never takes the focus (clicks do not activate it), sits under the other windows and leaves the cursor alone. Not persisted: off at every launch, except in a test session (DevBench installed), which starts isolated from before the window opens. state (default): {isolated, testSession, pollingEnabled, windowForeground}.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["isolate","state"]},"on":{"type":"boolean"}}}})",
		&Handle
	};
}
