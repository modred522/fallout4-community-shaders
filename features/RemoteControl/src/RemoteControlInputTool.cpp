#include "RemoteControlTools.h"

#include <atomic>

namespace cs::features::remote_control
{
	namespace
	{
		// Test isolation: while set, the game stops polling the physical keyboard, mouse and gamepad, so a user working
		// on the same machine cannot move an automated camera or press keys into a running test. Input that tools inject
		// into the input event queue (DevBench's keyboard dispatch) does not come from polling and still arrives.
		std::atomic<bool> g_isolated{ false };

		RE::BSInputDeviceManager* Devices() noexcept
		{
			return RE::BSInputDeviceManager::GetSingleton();
		}

		Json State()
		{
			const auto* devices = Devices();
			return { { "isolated", g_isolated.load(std::memory_order_acquire) },
				{ "pollingEnabled", devices ? Json(devices->pollingEnabled) : Json(nullptr) } };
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

	void EnforceInputIsolation() noexcept
	{
		if (!g_isolated.load(std::memory_order_acquire))
			return;
		if (auto* devices = Devices(); devices && devices->pollingEnabled)
			devices->pollingEnabled = false;
	}

	const Tool kInputTool{
		"communityshaders.input",
		R"({"description":"Test isolation from the user's own input. isolate: params on (boolean); while on, the game stops polling the physical keyboard, mouse and gamepad (re-applied every frame), so the user's mouse and keys no longer reach a running test; input injected into the game's event queue (DevBench keyboard dispatch), console commands and camera control still work. Not persisted: off at every launch. state (default): {isolated, pollingEnabled}.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["isolate","state"]},"on":{"type":"boolean"}}}})",
		&Handle
	};
}
