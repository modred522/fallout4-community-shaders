#pragma once

#include "Settings/FeatureConfig.h"
#include "Settings/SettingsMetadata.h"

#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <toml++/toml.hpp>

namespace cs::weather
{
	inline constexpr std::string_view kEnabledKey = "__enabled";
	// Origin::pack for a value the weather's own record gives (a block's record level, W3.1).
	inline constexpr std::string_view kRecordOrigin = "its record";

	// What a weather variable is (weather framework W3.7), as the Weather page groups them: a parameter of the physical
	// model (the description's clouds and air, a renderer's own model), a named art parameter that acts in one place and
	// at its default changes nothing (UE's SkyAtmosphere "Art Direction", HDRP's physically based sky "Artistic
	// Overrides"), or an old path the W3 model chain replaces, removed when its defaults change.
	enum class VariableKind
	{
		kPhysical,
		kArt,
		kOldPath
	};

	// A block's kinds: the variables it lists as art or as old paths, the rest `rest`.
	struct VariableKinds
	{
		VariableKind rest = VariableKind::kPhysical;
		std::span<const std::string_view> art{};
		std::span<const std::string_view> oldPaths{};

		[[nodiscard]] constexpr VariableKind Of(std::string_view a_key) const
		{
			if (std::ranges::find(oldPaths, a_key) != oldPaths.end())
				return VariableKind::kOldPath;
			if (std::ranges::find(art, a_key) != art.end())
				return VariableKind::kArt;
			return rest;
		}
	};

	// Where a variable's value for one weather (or "@template") comes from: the top layer that sets it.
	struct Origin
	{
		std::string key;
		// The layer: "@template" or the weather key.
		std::string identity;
		// The data pack that set it; empty for your override.
		std::string pack;
		// The value through every layer, as the settings file writes it.
		std::string value;
	};

	// A feature's per-weather overrides, keyed by engine::WeatherKey.
	class Profiles
	{
	public:
		virtual ~Profiles() = default;

		// Reads your overrides from the feature's weather table; a bad entry is skipped, never failing the feature, and the
		// reason kept for Warnings().
		virtual bool Configure(const toml::node* a_node, std::string& a_error) = 0;
		// What Configure skipped, then the data packs' skipped fields.
		virtual std::vector<std::string> Warnings() const = 0;
		// The overridable variables, in registration order.
		virtual settings::SchemaView Variables() const = 0;
		// True when the weather has an enabled override.
		virtual bool IsActive(std::string_view a_weather) const = 0;
		// The weather's `__enabled` flag and overridden variables, as written to TOML.
		virtual std::optional<toml::table> Get(std::string_view a_weather) const = 0;
		// Validates and applies live; a null profile removes the weather's override.
		virtual bool Set(std::string_view a_weather, const toml::table* a_profile, std::string& a_error) = 0;
		// Every override, as written to [features.<key>.weather].
		virtual toml::table Serialize() const = 0;
		// The values a weather (or "@template") shows without your edits of it, when the block layers data packs over the
		// feature's settings; nullopt reads the feature's live settings instead.
		virtual std::optional<toml::table> Base(std::string_view) const { return std::nullopt; }
		// The variables a weather's (or "@template"'s) layers set, the data packs and your enabled overrides, each with its
		// top layer, in registration order; a_skip leaves out your overrides of that identity. Empty without the weather core.
		virtual std::vector<Origin> Origins(std::string_view, std::string_view = {}) const { return {}; }
		// What a variable is (VariableKind); physical unless the block says otherwise.
		virtual VariableKind KindOf(std::string_view) const { return VariableKind::kPhysical; }
	};

	// Persists the feature's overrides to its weather table.
	feature_config::WriteResult Save(std::string_view a_featureKey, const Profiles& a_profiles);
}
