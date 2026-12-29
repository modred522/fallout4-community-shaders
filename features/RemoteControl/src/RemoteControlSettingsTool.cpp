#include "RemoteControlTools.h"

#include "Diagnostics/BugReport.h"
#include "Feature.h"
#include "Menu/I18n.h"
#include "Menu/Menu.h"
#include "Settings/LiveSettings.h"
#include "UI/NativeOverlay.h"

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
			const bool useNative = ui::NativeOverlay::Get().IsReady();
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

		Json HandleBugReport(const Json& a_args)
		{
			auto& reporter = diagnostics::BugReport::Get();
			if (a_args.value("statusOnly", false)) {
				const auto st = reporter.GetStatus();
				return {
					{ "action", "bugReport" },
					{ "busy", st.busy },
					{ "succeeded", st.succeeded },
					{ "lastFolder", st.lastFolder },
					{ "lastScreenshot", st.lastScreenshot },
					{ "lastError", st.lastError },
					{ "lastTimestamp", st.lastTimestamp }
				};
			}
			diagnostics::BugReportRequest req{
				.category = a_args.value("category", std::string("General")),
				.description = a_args.value("description", std::string{}),
				.outputDirectory = a_args.value("outputDirectory", Menu::Get().GetBugReportDirectory()),
				.includeScreenshot = a_args.value("includeScreenshot", true),
				.includeConfigAndLog = a_args.value("includeConfigAndLog", true),
				.copyPathToClipboard = a_args.value("copyPathToClipboard", false)
			};
			const bool queued = reporter.RequestReport(std::move(req));
			return {
				{ "action", "bugReport" },
				{ "queued", queued }
			};
		}

		Json Handle(const Json& a_args)
		{
			const auto action = a_args.value("action", std::string{});
			if (action == "menu")
				return OnFrame([args = a_args] { return ApplyMenu(args); });
			if (action == "bugReport")
				return HandleBugReport(a_args);
			if (action != "save" && action != "load" && action != "reset") {
				return action.empty() ? Error("missing required parameter 'action'") :
				                        Error("unknown action (save|load|reset|menu|bugReport)", { { "action", action } });
			}
			return OnFrame([action] { return Apply(action); });
		}
	}

	const Tool kSettingsTool{
		"communityshaders.settings",
		R"({"description":"Save, load, or reset the GLOBAL Commonwealth Shaders user configuration (CommonwealthShaders.toml), control the CS menu state (action=menu), or trigger/query a one-click diagnostic bug report bundle (action=bugReport with optional description, category, outputDirectory, includeScreenshot, includeConfigAndLog, statusOnly).","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["save","load","reset","menu","bugReport"]},"open":{"type":"boolean"},"page":{"type":"string"},"mode":{"type":"string"},"perfHud":{"type":"boolean"},"language":{"type":"string"},"developerMode":{"type":"boolean"},"drawerSide":{"type":"string","enum":["left","right"]},"globalBypass":{"type":"boolean"},"description":{"type":"string"},"category":{"type":"string"},"outputDirectory":{"type":"string"},"includeScreenshot":{"type":"boolean"},"includeConfigAndLog":{"type":"boolean"},"copyPathToClipboard":{"type":"boolean"},"statusOnly":{"type":"boolean"}},"required":["action"]}})",
		&Handle
	};
}
