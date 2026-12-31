#pragma once

#include <span>
#include <string>
#include <string_view>

#include "Compat/PluginScan.h"

namespace cs
{
	class Feature;
}

namespace cs::compat
{
	enum class Source
	{
		kF4SEPlugin,  // id: plugin name from F4SEPlugin_Version
		kGameFile,    // id: path relative to the game directory
		kENB          // id unused
	};

	struct Identity
	{
		Source source;
		std::string_view id = {};
	};

	// Singleton accessor: a renamed feature breaks the build.
	using FeatureRef = Feature* (*)() noexcept;

	struct Rule
	{
		std::string_view mod;
		Identity identity;
		// Features kept inactive; empty means every feature.
		std::span<const FeatureRef> features;
		// Shown to users as is.
		std::string_view reason;
		// kF4SEPlugin only: true skips the rule for a compatible plugin mode.
		bool (*exempt)(const ScannedPlugin& a_plugin) = nullptr;
	};

	struct Finding
	{
		const Rule& rule;
		// What was detected, e.g. "FO4Isotope 1.4.0 (FO4Isotope.dll)".
		std::string source;

		bool Affects(const Feature& a_feature) const noexcept;
	};

	// One-shot detection. Call from F4SEPlugin_Load after the logger is attached.
	void Detect();

	// Loads the private non-F4SE FO4CommunityShaders.dll compatibility marker when active so
	// third-party plugins probing GetModuleHandleW(L"FO4CommunityShaders.dll") detect CS.
	void LoadLegacyModuleMarker();

	std::span<const Finding> Findings() noexcept;

	// True when a detected conflict (e.g. ENB or official FO4CommunityShaders.dll) disables every feature.
	bool AllFeaturesDisabled() noexcept;

	// First finding that deactivates the feature; null if none.
	const Finding* Find(const Feature& a_feature) noexcept;
}
