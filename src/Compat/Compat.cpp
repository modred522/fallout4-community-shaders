#include "Compat/Compat.h"

#include "Compat/PluginScan.h"
#include "Compat/Rules.h"
#include "ENB/ENBSeriesAPI.h"
#include "Feature.h"
#include "Log.h"
#include "Utils/CSUtil.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <format>
#include <ranges>
#include <vector>

namespace cs::compat
{
	namespace
	{
		auto* L = cs::log::Get("cs.compat");
		bool g_detected = false;
		std::vector<Finding> g_findings;

		constexpr std::string_view kF4SEPluginDirectory = "Data/F4SE/Plugins";

		struct Detector
		{
			std::vector<ScannedPlugin> plugins;
			bool enb{};

			std::optional<std::string> Match(const Rule& a_rule) const
			{
				switch (a_rule.identity.source) {
				case Source::kF4SEPlugin:
					{
						const auto found = std::ranges::find_if(plugins, [&](const ScannedPlugin& a_plugin) {
							return cs::util::EqualsIgnoreCase(a_plugin.name, a_rule.identity.id) ||
							       cs::util::EqualsIgnoreCase(a_plugin.file.stem().string(), a_rule.identity.id);
						});
						if (found != plugins.end()) {
							if (a_rule.exempt && a_rule.exempt(*found)) {
								L->info("{} detected ({} {}): it runs in a compatible mode, so nothing is turned off", a_rule.mod, found->name, found->version.string("."));
								return std::nullopt;
							}
							if (found->legacyQueryOnly)
								return std::format("{} [legacy OG] ({})", found->name, found->file.filename().string());
							return std::format("{} {} ({})", found->name, found->version.string("."), found->file.filename().string());
						}
						// OG plugins whose DLL filename differs from their F4SEPlugin_Query name can still be queried via F4SE.
						if (const auto* info = F4SE::GetPluginInfo(a_rule.identity.id)) {
							const std::string name = (info->name && info->name[0] != '\0') ? info->name : std::string(a_rule.identity.id);
							return std::format("{} (F4SE query version={:#x})", name, info->version);
						}
						return std::nullopt;
					}
				case Source::kGameFile:
					{
						std::error_code ec;
						if (!std::filesystem::exists(std::filesystem::path(a_rule.identity.id), ec))
							return std::nullopt;
						return std::string(a_rule.identity.id);
					}
				case Source::kENB:
					return enb ? std::optional<std::string>("ENB") : std::nullopt;
				}
				return std::nullopt;
			}
		};
	}

	bool Finding::Affects(const Feature& a_feature) const noexcept
	{
		return rule.features.empty() || std::ranges::any_of(rule.features, [&](FeatureRef a_ref) {
			return a_ref() == &a_feature;
		});
	}

	void Detect()
	{
		if (g_detected)
			return;
		g_detected = true;

		Detector detector;
		detector.plugins = ScanF4SEPlugins(kF4SEPluginDirectory);
		for (const auto& plugin : detector.plugins) {
			if (plugin.legacyQueryOnly)
				L->debug("{}: F4SE plugin {} [legacy F4SEPlugin_Query]", plugin.file.filename().string(), plugin.name);
			else
				L->debug("{}: F4SE plugin {} {}", plugin.file.filename().string(), plugin.name, plugin.version.string("."));
		}
		L->info("Scanned {} F4SE plugins", detector.plugins.size());
		detector.enb = ENB_API::RequestENBAPI() != nullptr;

		for (const auto& rule : Rules()) {
			auto source = detector.Match(rule);
			if (!source)
				continue;
			auto& finding = g_findings.emplace_back(Finding{ rule, std::move(*source) });
			L->warn("{} detected ({}): {}", rule.mod, finding.source, rule.reason);
		}
	}

	void LoadLegacyModuleMarker()
	{
		if (AllFeaturesDisabled() || ::GetModuleHandleW(L"FO4CommunityShaders.dll") != nullptr)
			return;

		HMODULE self = nullptr;
		if (!::GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&LoadLegacyModuleMarker),
				&self) ||
			!self) {
			return;
		}

		std::array<wchar_t, 4096> modulePath{};
		const DWORD length = ::GetModuleFileNameW(self, modulePath.data(), static_cast<DWORD>(modulePath.size()));
		if (length == 0 || length >= modulePath.size())
			return;

		const auto markerPath =
			std::filesystem::path(std::wstring_view(modulePath.data(), length)).parent_path() /
			L"CommonwealthShaders" / L"FO4CommunityShaders.dll";
		std::error_code ec;
		if (!std::filesystem::is_regular_file(markerPath, ec)) {
			L->info("Legacy CS compatibility module not present at {}; third-party plugins checking FO4CommunityShaders.dll will use fallback paths",
				markerPath.string());
			return;
		}

		if (::LoadLibraryW(markerPath.c_str()) != nullptr) {
			L->info("Loaded legacy CS compatibility module ({}) for third-party F4SE plugin detection", markerPath.string());
		} else {
			L->warn("Failed to load legacy CS compatibility module ({}): Win32 error {}", markerPath.string(), ::GetLastError());
		}
	}

	std::span<const Finding> Findings() noexcept
	{
		return g_findings;
	}

	bool AllFeaturesDisabled() noexcept
	{
		return std::ranges::any_of(g_findings, [](const Finding& a_finding) {
			return a_finding.rule.features.empty();
		});
	}

	const Finding* Find(const Feature& a_feature) noexcept
	{
		const auto found = std::ranges::find_if(g_findings, [&](const Finding& a_finding) {
			return a_finding.Affects(a_feature);
		});
		return found == g_findings.end() ? nullptr : &*found;
	}
}
