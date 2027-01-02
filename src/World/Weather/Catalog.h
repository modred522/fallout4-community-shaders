#pragma once

#include "World/Weather/Continuity.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <toml++/toml.hpp>

namespace cs::weather
{
	// One data pack: its file name and text (Data/F4SE/Plugins/CommonwealthShaders/Weather/*.toml).
	struct PackSource
	{
		std::string name;
		std::string text;
	};

	// The record's DATA flags the fallback reads (TESWeather::WeatherDataFlags).
	namespace flags
	{
		inline constexpr std::uint8_t kPleasant = 0x1;
		inline constexpr std::uint8_t kCloudy = 0x2;
		inline constexpr std::uint8_t kRainy = 0x4;
		inline constexpr std::uint8_t kSnow = 0x8;
	}

	// One level of a weather's description: a template or the weather's own entry, with the pack it came from.
	struct Level
	{
		// "@name" for a template, the weather key for the weather's own entry.
		std::string identity;
		// Block name -> the fields this level sets.
		toml::table blocks;
		// "block.field" -> the pack that set it.
		std::map<std::string, std::string, std::less<>> fieldPacks;
	};

	// A pack not used because a plugin its [pack] requires names is not loaded (W2.5 step 3).
	struct SkippedPack
	{
		std::string name;
		std::string missing;  // the plugins not loaded, comma-separated
	};

	// A plugin's place in the load order, or nullopt when it is not loaded (Catalog::Load).
	using PluginLookup = std::function<std::optional<std::uint32_t>(std::string_view)>;

	// One stop of the review sequence ([[review]] in a pack), stepped through on the Weather page.
	struct ReviewStop
	{
		std::string label;
		std::string weather;  // a weather key
		float hour = 12.0f;
		std::string pack;
	};

	// A weather resolved through the packs: its levels from the outermost template to the weather's own entry.
	struct Resolved
	{
		std::string templateName;
		// The pack that named the template, "inferred" when the inferrer read it from the record (Analyzer.h), or "flags"
		// when the record's flags picked it.
		std::string templateOrigin;
		std::vector<Level> levels;
	};

	// The weather descriptions the packs give (plan 四.7): templates with `inherit`, weathers keyed by
	// engine::WeatherKey with `inherit = "<template>"` and their own block values, for weathers no pack lists the
	// inferrer's template or else the record's flags', the review sequence and the clear-sky reference. Later packs
	// override earlier ones field by field. A bad entry never fails the load: it is skipped and the reason kept in
	// Warnings().
	class Catalog
	{
	public:
		// Reads the packs in the given order (see SortPacks). A pack may start with [pack] requires = "Plugin.esp" (or a list):
		// it applies only when every plugin it names is loaded, so a weather mod's pack (NAC.toml) can also retemplate the
		// base game's records the mod overrides without touching a game without the mod. Such packs apply after the packs
		// without [pack], in the load order of the last plugin each names (ties in name order): a weather mod's pack
		// overrides the base game's packs whatever its file is called, its review stops come after theirs, and of two mods
		// the one later in the load order wins, as its records do. a_plugins gives the load order; without it every plugin
		// counts as loaded, at one place. A [pack] that cannot be read (not a table, a field other than requires, a
		// requires that is not plugin names) skips its pack with a warning: it fails closed.
		void Load(std::span<const PackSource> a_packs, const PluginLookup& a_plugins = {});

		[[nodiscard]] Resolved Resolve(std::string_view a_weatherKey, std::uint8_t a_flags) const;
		// As above, with the inferrer's template (Analyzer.h) for a weather no pack gives one; the flags' fallback when it
		// names no template.
		[[nodiscard]] Resolved Resolve(std::string_view a_weatherKey, std::uint8_t a_flags, std::string_view a_inferred) const;
		// Whether a pack names the weather's template.
		[[nodiscard]] bool Lists(std::string_view a_weatherKey) const;
		// A template's own chain, for editing "@name".
		[[nodiscard]] Resolved ResolveTemplate(std::string_view a_name) const;
		// The template the flags pick when no pack lists the weather.
		[[nodiscard]] std::string FallbackTemplate(std::uint8_t a_flags) const;

		[[nodiscard]] bool HasTemplate(std::string_view a_name) const { return _templates.contains(a_name); }
		[[nodiscard]] std::vector<std::string> TemplateNames() const;
		// The weather keys the packs list, with their template.
		[[nodiscard]] std::vector<std::pair<std::string, std::string>> Weathers() const;
		// Every template ("@name") and weather entry level defined across the loaded packs, for eager block validation.
		[[nodiscard]] std::vector<Level> AllLevels() const;
		// Checks every level's block table names against the registered block names (catching typos and wrong casing).
		[[nodiscard]] std::vector<std::string> ValidateBlockNames(std::span<const std::string_view> a_knownBlocks) const;
		// The packs in use, in the order they applied.
		[[nodiscard]] std::span<const std::string> Packs() const { return _packs; }
		// The packs [pack] requires kept out, with the plugins missing.
		[[nodiscard]] std::span<const SkippedPack> Skipped() const { return _skipped; }
		// Every pack's [[review]] stops, in pack order.
		[[nodiscard]] std::span<const ReviewStop> Review() const { return _review; }
		// Pack-declared meteorological continuity configuration ([continuity], CW-0); inactive when no pack declares it.
		[[nodiscard]] const ContinuityConfig& Continuity() const noexcept { return _continuity; }
		// Meteorological stage of a weather key (explicit weather stage -> template chain stage -> templateName).
		[[nodiscard]] std::string StageOf(std::string_view a_weatherKey, std::string_view a_templateName) const;
		// [reference] clear: the clear-sky reference weathers by key, the first loaded one counting (W2 step 2); the last pack
		// that sets it wins. Empty: the core picks one from the climate.
		[[nodiscard]] std::span<const std::string> ClearReferences() const { return _clearReferences; }
		[[nodiscard]] const std::string& ClearReferencePack() const { return _clearReferencePack; }
		[[nodiscard]] std::span<const std::string> Warnings() const { return _warnings; }
		// Increments on every Load, so cached resolutions can tell they are stale.
		[[nodiscard]] std::size_t Generation() const noexcept { return _generation; }

		// Templates.toml first, then the rest by name (case-insensitive).
		static void SortPacks(std::vector<PackSource>& a_packs);
		// Lowercase "0x<id>~<plugin>" for a key written in any case or with leading zeros; empty when malformed.
		[[nodiscard]] static std::string NormalizeWeatherKey(std::string_view a_key);

	private:
		struct Entry
		{
			std::string inherit;
			std::string inheritPack;
			std::string stage;
			toml::table blocks;
			// The pack each block field came from ("block.field" -> pack).
			std::map<std::string, std::string, std::less<>> fieldPacks;
		};

		void MergeEntry(Entry& a_entry, const toml::table& a_source, std::string_view a_pack, std::string_view a_where);
		void AppendChain(std::string_view a_template, std::vector<Level>& a_levels) const;
		static Level MakeLevel(std::string a_identity, const Entry& a_entry);

		std::map<std::string, Entry, std::less<>> _templates;
		std::map<std::string, Entry, std::less<>> _weathers;
		std::map<std::string, std::string, std::less<>> _fallback;
		std::vector<std::string> _packs;
		std::vector<SkippedPack> _skipped;
		std::vector<ReviewStop> _review;
		ContinuityConfig _continuity;
		std::vector<std::string> _clearReferences;
		std::string _clearReferencePack;
		std::vector<std::string> _warnings;
		std::size_t _generation = 0;
	};
}
