#include "RemoteControlTools.h"

#include "Feature.h"
#include "Host/HostClient.h"
#include "Menu/I18n.h"
#include "Menu/Menu.h"
#include "Settings/LiveSettings.h"
#include "UI/NativeOverlay.h"

#include <RE/U/UIMessageQueue.h>

namespace cs::features::remote_control
{
	namespace
	{
		Json Apply(const std::string& a_action)
		{
			auto& manager = FeatureManager::Get();
			std::string error;
			const bool done = a_action == "save" ? manager.SaveAllSettings(error) :
			                  a_action == "load" ? manager.LoadAllSettings(error) :
			                                       manager.ResetAllSettings(error);
			if (!done)
				return Error("settings " + a_action + " failed", { { "action", a_action }, { "detail", error } });
			return { { "action", a_action }, { "done", true } };
		}

		Json ApplyMenu(const Json& a_args)
		{
			if (a_args.contains("language") && a_args["language"].is_string())
				Menu::Get().SetLanguageMode(a_args["language"].get<std::string>());
			if (a_args.contains("developerMode") && a_args["developerMode"].is_boolean())
				Menu::Get().SetDeveloperMode(a_args["developerMode"].get<bool>());
			if (a_args.contains("drawerSide") && a_args["drawerSide"].is_string())
				Menu::Get().SetDrawerSide(a_args["drawerSide"].get<std::string>());
			if (a_args.contains("globalBypass") && a_args["globalBypass"].is_boolean())
				FeatureManager::Get().SetGlobalBypass(a_args["globalBypass"].get<bool>());

			bool pageOk = true;
			const bool useNative = Menu::Get().UseNativeUI() && ui::NativeOverlay::Get().IsReady();
			if (useNative) {
				auto& overlay = ui::NativeOverlay::Get();
				if (a_args.contains("page") && a_args["page"].is_string())
					pageOk = overlay.SelectPageById(a_args["page"].get<std::string>());
				if (a_args.contains("mode") && a_args["mode"].is_string()) {
					const auto mode = a_args["mode"].get<std::string>();
					if (mode == "filmstrip")
						overlay.SetMode(ui::NativeOverlay::Mode::kFilmstrip);
					else if (mode == "drawer")
						overlay.SetMode(ui::NativeOverlay::Mode::kDrawer);
				}
				if (a_args.contains("perfHud") && a_args["perfHud"].is_boolean())
					overlay.SetPerfHudVisible(a_args["perfHud"].get<bool>());
				if (a_args.contains("open") && a_args["open"].is_boolean())
					overlay.SetOpen(a_args["open"].get<bool>());
			} else {
				if (a_args.contains("page") && a_args["page"].is_string())
					pageOk = host::HostClient::Get().SelectPageById(a_args["page"].get<std::string>());
				if (a_args.contains("open") && a_args["open"].is_boolean()) {
					if (auto* q = RE::UIMessageQueue::GetSingleton()) {
						q->AddMessage("DearModdingUI_Menu",
							a_args["open"].get<bool>() ? RE::UI_MESSAGE_TYPE::kShow : RE::UI_MESSAGE_TYPE::kHide);
					}
				}
			}
			return {
				{ "action", "menu" },
				{ "done", true },
				{ "native", useNative },
				{ "pageOk", pageOk },
				{ "language", i18n::GetLanguageMode() },
				{ "chinese", i18n::IsChinese() },
				{ "developerMode", Menu::Get().IsDeveloperMode() },
				{ "drawerSide", Menu::Get().GetDrawerSide() },
				{ "globalBypass", FeatureManager::Get().IsGlobalBypassActive() }
			};
		}

		Json Handle(const Json& a_args)
		{
			const auto action = a_args.value("action", std::string{});
			if (action == "menu")
				return OnFrame([args = a_args] { return ApplyMenu(args); });
			if (action != "save" && action != "load" && action != "reset") {
				return action.empty() ? Error("missing required parameter 'action'") :
				                        Error("unknown action (save|load|reset|menu)", { { "action", action } });
			}
			return OnFrame([action] { return Apply(action); });
		}
	}

	const Tool kSettingsTool{
		"communityshaders.settings",
		R"({"description":"Save, load, or reset the GLOBAL Community Shaders user configuration (FO4CommunityShaders.toml), or control the CS menu state (action=menu with optional open, page, mode, perfHud, language, developerMode, drawerSide, globalBypass) for isolated UI verification.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["save","load","reset","menu"]},"open":{"type":"boolean"},"page":{"type":"string"},"mode":{"type":"string"},"perfHud":{"type":"boolean"},"language":{"type":"string"},"developerMode":{"type":"boolean"},"drawerSide":{"type":"string","enum":["left","right"]},"globalBypass":{"type":"boolean"}},"required":["action"]}})",
		&Handle
	};
}
