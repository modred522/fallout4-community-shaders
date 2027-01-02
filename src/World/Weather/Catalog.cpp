#include "World/Weather/Catalog.h"

#include <algorithm>
#include <charconv>
#include <expected>
#include <format>

namespace cs::weather
{
	namespace
	{
		constexpr int kMaxInheritDepth = 8;
		constexpr std::string_view kTemplatesPack = "templates.toml";

		std::string Lower(std::string_view a_text)
		{
			std::string text(a_text);
			for (auto& c : text)
				if (c >= 'A' && c <= 'Z')
					c = static_cast<char>(c + ('a' - 'A'));
			return text;
		}

		// The flags' templates when no pack gives them (the volumetric clouds' classes before W1 fell back the same way).
		const std::map<std::string, std::string, std::less<>>& DefaultFallback()
		{
			static const std::map<std::string, std::string, std::less<>> fallback{
				{ "rainy", "rain" }, { "snowy", "snow" }, { "cloudy", "cloudy" }, { "default", "fair" }
			};
			return fallback;
		}

		// The plugins a [pack] header requires. The header decides where its pack applies, so anything in it that cannot be
		// read fails closed: the error, and the pack is not used (a misspelled requires must not apply a weather mod's pack
		// to every game).
		std::expected<std::vector<std::string>, std::string> ReadRequires(const toml::node& a_header)
		{
			constexpr std::string_view kExpected = "pack.requires: expected \"Plugin.esp\" or a list of them";
			const auto* header = a_header.as_table();
			if (!header)
				return std::unexpected("expected a [pack] table");
			std::vector<std::string> required;
			for (const auto& [field, value] : *header) {
				if (field.str() != "requires")
					return std::unexpected(std::format("pack.{}: unknown field, [pack] has only requires", field.str()));
				if (const auto text = value.value<std::string>()) {
					required.push_back(*text);
					continue;
				}
				const auto* list = value.as_array();
				if (!list)
					return std::unexpected(std::string(kExpected));
				for (const auto& item : *list) {
					const auto plugin = item.value<std::string>();
					if (!plugin)
						return std::unexpected(std::string(kExpected));
					required.push_back(*plugin);
				}
			}
			return required;
		}
	}

	std::string Catalog::NormalizeWeatherKey(std::string_view a_key)
	{
		const auto separator = a_key.find('~');
		if (separator == std::string_view::npos || separator + 1 >= a_key.size())
			return {};
		auto id = a_key.substr(0, separator);
		if (id.starts_with("0x") || id.starts_with("0X"))
			id.remove_prefix(2);
		std::uint32_t value = 0;
		const auto [end, ec] = std::from_chars(id.data(), id.data() + id.size(), value, 16);
		if (id.empty() || ec != std::errc{} || end != id.data() + id.size() || value == 0 || value > 0xFFFFFF)
			return {};
		return Lower(std::format("0x{:X}~{}", value, a_key.substr(separator + 1)));
	}

	void Catalog::SortPacks(std::vector<PackSource>& a_packs)
	{
		std::ranges::stable_sort(a_packs, [](const PackSource& a_left, const PackSource& a_right) {
			const auto left = Lower(a_left.name), right = Lower(a_right.name);
			const bool leftFirst = left == kTemplatesPack, rightFirst = right == kTemplatesPack;
			if (leftFirst != rightFirst)
				return leftFirst;
			return left < right;
		});
	}

	void Catalog::MergeEntry(Entry& a_entry, const toml::table& a_source, std::string_view a_pack, std::string_view a_where)
	{
		for (const auto& [key, node] : a_source) {
			const auto name = key.str();
			if (name == "inherit") {
				if (const auto text = node.value<std::string>(); text && !text->empty()) {
					a_entry.inherit = *text;
					a_entry.inheritPack = a_pack;
				} else {
					_warnings.push_back(std::format("{}: {}.inherit: expected a template name", a_pack, a_where));
				}
				continue;
			}
			if (name == "stage") {
				if (const auto text = node.value<std::string>(); text && !text->empty()) {
					a_entry.stage = Lower(*text);
				} else {
					_warnings.push_back(std::format("{}: {}.stage: expected a non-empty stage name", a_pack, a_where));
				}
				continue;
			}
			const auto* block = node.as_table();
			if (!block) {
				_warnings.push_back(std::format("{}: {}.{}: skipped, expected a block table", a_pack, a_where, name));
				continue;
			}
			auto* target = a_entry.blocks[name].as_table();
			if (!target) {
				a_entry.blocks.insert_or_assign(name, toml::table{});
				target = a_entry.blocks[name].as_table();
			}
			for (const auto& [field, value] : *block) {
				// Allow scalar values and flat scalar arrays (e.g. Float3 RGB gains like ShadowsGain = [1.0, 1.0, 1.0]);
				// nested tables and nested arrays are rejected.
				const auto* arr = value.as_array();
				const bool flatArray = arr && std::ranges::none_of(*arr, [](const toml::node& a_item) { return a_item.is_table() || a_item.is_array(); });
				if (value.is_table() || (arr && !flatArray)) {
					_warnings.push_back(std::format("{}: {}.{}.{}: skipped, expected a value", a_pack, a_where, name, field.str()));
					continue;
				}
				target->insert_or_assign(field.str(), value);
				a_entry.fieldPacks.insert_or_assign(std::format("{}.{}", name, field.str()), std::string(a_pack));
			}
		}
	}

	void Catalog::Load(std::span<const PackSource> a_packs, const PluginLookup& a_plugins)
	{
		_templates.clear();
		_weathers.clear();
		_fallback = DefaultFallback();
		_packs.clear();
		_skipped.clear();
		_review.clear();
		_continuity = {};
		_clearReferences.clear();
		_clearReferencePack.clear();
		_warnings.clear();
		++_generation;
		// Every pack is read first: those whose [pack] requires names plugins apply after the others, in the load order of
		// the last plugin each names (see Load in the header).
		struct Parsed
		{
			const PackSource* source = nullptr;
			toml::table root;
			bool forPlugins = false;
			std::uint32_t place = 0;
		};
		std::vector<Parsed> parsed;
		parsed.reserve(a_packs.size());
		for (const auto& pack : a_packs) {
			Parsed entry{ .source = &pack };
			try {
				entry.root = toml::parse(pack.text, pack.name);
			} catch (const toml::parse_error& error) {
				_warnings.push_back(std::format("{}: skipped, {} (line {})", pack.name, error.description(), error.source().begin.line));
				continue;
			}
			if (const auto* header = entry.root.get("pack")) {
				const auto required = ReadRequires(*header);
				if (!required) {
					_warnings.push_back(std::format("{}: skipped, {}", pack.name, required.error()));
					continue;
				}
				std::string missing;
				for (const auto& plugin : *required) {
					const auto place = a_plugins ? a_plugins(plugin) : std::optional<std::uint32_t>(0);
					if (place)
						entry.place = std::max(entry.place, *place);
					else
						missing += (missing.empty() ? "" : ", ") + plugin;
				}
				if (!missing.empty()) {
					_skipped.push_back({ .name = pack.name, .missing = std::move(missing) });
					continue;
				}
				entry.forPlugins = !required->empty();
			}
			parsed.push_back(std::move(entry));
		}
		std::ranges::stable_sort(parsed, [](const Parsed& a_left, const Parsed& a_right) {
			if (a_left.forPlugins != a_right.forPlugins)
				return a_right.forPlugins;
			return a_left.place < a_right.place;
		});
		for (const auto& read : parsed) {
			const auto& pack = *read.source;
			const auto& root = read.root;
			_packs.push_back(pack.name);
			for (const auto& [section, node] : root) {
				const auto name = section.str();
				if (name == "pack")
					continue;
				if (name == "review") {
					const auto* stops = node.as_array();
					if (!stops) {
						_warnings.push_back(std::format("{}: review: skipped, expected [[review]] tables", pack.name));
						continue;
					}
					for (std::size_t i = 0; i < stops->size(); ++i) {
						const auto* stop = stops->get(i)->as_table();
						const auto weather = stop ? NormalizeWeatherKey((*stop)["weather"].value_or(std::string{})) : std::string{};
						const auto hour = stop ? (*stop)["hour"].value<double>() : std::nullopt;
						if (weather.empty() || !hour || *hour < 0.0 || *hour >= 24.0) {
							_warnings.push_back(std::format("{}: review {}: skipped, expected weather = \"0xLocalFormID~Plugin.ext\" and hour = 0-24", pack.name, i + 1));
							continue;
						}
						_review.push_back({ .label = (*stop)["label"].value_or(std::string{}), .weather = weather, .hour = static_cast<float>(*hour), .pack = pack.name });
					}
					continue;
				}
				const auto* table = node.as_table();
				if (!table) {
					_warnings.push_back(std::format("{}: {}: skipped, expected a table", pack.name, name));
					continue;
				}
				if (name == "templates") {
					for (const auto& [templateName, entry] : *table) {
						if (const auto* values = entry.as_table())
							MergeEntry(_templates[std::string(templateName.str())], *values, pack.name, std::format("templates.{}", templateName.str()));
						else
							_warnings.push_back(std::format("{}: templates.{}: skipped, expected a table", pack.name, templateName.str()));
					}
				} else if (name == "weathers") {
					for (const auto& [weatherKey, entry] : *table) {
						const auto key = NormalizeWeatherKey(weatherKey.str());
						const auto* values = entry.as_table();
						if (key.empty() || !values) {
							_warnings.push_back(std::format("{}: weathers.{}: skipped, expected '0xLocalFormID~Plugin.ext' and a table", pack.name, weatherKey.str()));
							continue;
						}
						MergeEntry(_weathers[key], *values, pack.name, std::format("weathers.{}", weatherKey.str()));
					}
				} else if (name == "fallback") {
					for (const auto& [flag, value] : *table) {
						const auto text = value.value<std::string>();
						if (!text || !DefaultFallback().contains(flag.str())) {
							_warnings.push_back(std::format("{}: fallback.{}: skipped, expected rainy, snowy, cloudy or default = \"<template>\"", pack.name, flag.str()));
							continue;
						}
						_fallback.insert_or_assign(std::string(flag.str()), *text);
					}
				} else if (name == "reference") {
					for (const auto& [field, value] : *table) {
						// One key or a list of keys, the first loaded one counting.
						std::vector<std::string> keys;
						bool valid = field.str() == "clear";
						if (const auto text = value.value<std::string>()) {
							keys.push_back(NormalizeWeatherKey(*text));
						} else if (const auto* list = value.as_array()) {
							for (const auto& item : *list)
								keys.push_back(NormalizeWeatherKey(item.value_or(std::string{})));
						} else {
							valid = false;
						}
						if (!valid || keys.empty() || std::ranges::any_of(keys, &std::string::empty)) {
							_warnings.push_back(std::format("{}: reference.{}: skipped, expected clear = \"0xLocalFormID~Plugin.ext\" or a list of them", pack.name, field.str()));
							continue;
						}
						_clearReferences = std::move(keys);
						_clearReferencePack = pack.name;
					}
				} else if (name == "continuity") {
					bool anyValid = false;
					for (const auto& [field, value] : *table) {
						const auto fname = field.str();
						if (fname == "default_affinity") {
							if (const auto v = value.value<double>(); v && *v >= 0.0 && *v <= 10.0) {
								_continuity.defaultAffinity = static_cast<float>(*v);
								anyValid = true;
							} else {
								_warnings.push_back(std::format("{}: continuity.default_affinity: expected number in [0, 10]", pack.name));
							}
						} else if (fname == "diurnal_strength") {
							if (const auto v = value.value<double>(); v && *v >= 0.0 && *v <= 2.0) {
								_continuity.diurnalStrength = static_cast<float>(*v);
								anyValid = true;
							} else {
								_warnings.push_back(std::format("{}: continuity.diurnal_strength: expected number in [0, 2]", pack.name));
							}
						} else if (fname == "min_hold_hours") {
							if (const auto v = value.value<double>(); v && *v >= 0.0 && *v <= 24.0) {
								_continuity.minHoldHours = static_cast<float>(*v);
								anyValid = true;
							} else {
								_warnings.push_back(std::format("{}: continuity.min_hold_hours: expected number in [0, 24]", pack.name));
							}
						} else if (fname == "transitions") {
							const auto* trans = value.as_table();
							if (!trans) {
								_warnings.push_back(std::format("{}: continuity.transitions: expected table of stage transition tables", pack.name));
								continue;
							}
							for (const auto& [fromKey, fromNode] : *trans) {
								const auto* targets = fromNode.as_table();
								if (!targets) {
									_warnings.push_back(std::format("{}: continuity.transitions.{}: expected a table", pack.name, fromKey.str()));
									continue;
								}
								auto& dst = _continuity.transitions[Lower(fromKey.str())];
								for (const auto& [toKey, toNode] : *targets) {
									if (const auto w = toNode.value<double>(); w && *w >= 0.0 && *w <= 100.0) {
										dst.insert_or_assign(Lower(toKey.str()), static_cast<float>(*w));
										anyValid = true;
									} else {
										_warnings.push_back(std::format("{}: continuity.transitions.{}.{}: expected weight in [0, 100]", pack.name, fromKey.str(), toKey.str()));
									}
								}
							}
						} else if (fname == "diurnal") {
							const auto* windows = value.as_array();
							if (!windows) {
								_warnings.push_back(std::format("{}: continuity.diurnal: expected [[continuity.diurnal]] array of tables", pack.name));
								continue;
							}
							for (std::size_t i = 0; i < windows->size(); ++i) {
								const auto* wtbl = windows->get(i)->as_table();
								const auto stage = wtbl ? (*wtbl)["stage"].value<std::string>() : std::nullopt;
								const auto startH = wtbl ? (*wtbl)["start"].value<double>() : std::nullopt;
								const auto endH = wtbl ? (*wtbl)["end"].value<double>() : std::nullopt;
								const auto weight = wtbl ? (*wtbl)["weight"].value<double>() : std::nullopt;
								if (!stage || stage->empty() || !startH || !endH || !weight ||
									*startH < 0.0 || *startH > 24.0 || *endH < 0.0 || *endH > 24.0 || *weight <= 0.0 || *weight > 10.0) {
									_warnings.push_back(std::format("{}: continuity.diurnal {}: skipped, expected stage, start/end (0-24), weight (0-10]", pack.name, i + 1));
									continue;
								}
								_continuity.diurnal[Lower(*stage)].push_back({ .startHour = static_cast<float>(*startH),
									.endHour = static_cast<float>(*endH),
									.weight = static_cast<float>(*weight) });
								anyValid = true;
							}
						} else {
							_warnings.push_back(std::format("{}: continuity.{}: skipped, unknown field", pack.name, fname));
						}
					}
					if (anyValid)
						_continuity.active = true;
				} else {
					_warnings.push_back(std::format("{}: [{}]: skipped, expected [pack], [templates], [weathers], [fallback], [reference], [continuity] or [[review]]", pack.name, name));
				}
			}
		}
		// Every name a weather, a template or the fallback points at must exist, and no template may inherit itself.
		for (const auto& [name, entry] : _templates) {
			std::string_view next = entry.inherit;
			for (int depth = 0; !next.empty(); ++depth) {
				const auto found = _templates.find(next);
				if (found == _templates.end()) {
					_warnings.push_back(std::format("templates.{}: inherits '{}', which no pack defines", name, next));
					break;
				}
				if (depth >= kMaxInheritDepth || found->first == name) {
					_warnings.push_back(std::format("templates.{}: inheritance loops or runs deeper than {}", name, kMaxInheritDepth));
					break;
				}
				next = found->second.inherit;
			}
		}
		for (const auto& [key, entry] : _weathers) {
			if (!entry.inherit.empty() && !_templates.contains(entry.inherit))
				_warnings.push_back(std::format("weathers.{}: inherits '{}', which no pack defines; its flags pick the template", key, entry.inherit));
		}
		for (const auto& [flag, name] : _fallback) {
			if (!_templates.contains(name))
				_warnings.push_back(std::format("fallback.{}: '{}' is not a template", flag, name));
		}
	}

	std::string Catalog::FallbackTemplate(std::uint8_t a_flags) const
	{
		const auto pick = [this](std::string_view a_flag) {
			const auto found = _fallback.find(a_flag);
			return found != _fallback.end() ? found->second : std::string{};
		};
		if (a_flags & flags::kRainy)
			return pick("rainy");
		if (a_flags & flags::kSnow)
			return pick("snowy");
		if (a_flags & flags::kCloudy)
			return pick("cloudy");
		return pick("default");
	}

	Level Catalog::MakeLevel(std::string a_identity, const Entry& a_entry)
	{
		return { .identity = std::move(a_identity), .blocks = a_entry.blocks, .fieldPacks = a_entry.fieldPacks };
	}

	void Catalog::AppendChain(std::string_view a_template, std::vector<Level>& a_levels) const
	{
		// The chain innermost first, up to a missing template, a loop or the depth limit; the levels outermost first.
		std::vector<const std::pair<const std::string, Entry>*> chain;
		for (std::string_view next = a_template; !next.empty() && chain.size() <= kMaxInheritDepth;) {
			const auto found = _templates.find(next);
			if (found == _templates.end() || std::ranges::any_of(chain, [&](const auto* a_link) { return a_link->first == found->first; }))
				break;
			chain.push_back(&*found);
			next = found->second.inherit;
		}
		for (auto link = chain.rbegin(); link != chain.rend(); ++link)
			a_levels.push_back(MakeLevel("@" + (*link)->first, (*link)->second));
	}

	Resolved Catalog::Resolve(std::string_view a_weatherKey, std::uint8_t a_flags) const
	{
		return Resolve(a_weatherKey, a_flags, {});
	}

	bool Catalog::Lists(std::string_view a_weatherKey) const
	{
		const auto found = _weathers.find(a_weatherKey);
		return found != _weathers.end() && !found->second.inherit.empty() && _templates.contains(found->second.inherit);
	}

	Resolved Catalog::Resolve(std::string_view a_weatherKey, std::uint8_t a_flags, std::string_view a_inferred) const
	{
		Resolved result;
		const auto found = _weathers.find(a_weatherKey);
		if (Lists(a_weatherKey)) {
			result.templateName = found->second.inherit;
			result.templateOrigin = found->second.inheritPack;
		} else if (!a_inferred.empty() && _templates.contains(a_inferred)) {
			result.templateName = a_inferred;
			result.templateOrigin = "inferred";
		} else {
			result.templateName = FallbackTemplate(a_flags);
			result.templateOrigin = "flags";
		}
		AppendChain(result.templateName, result.levels);
		if (found != _weathers.end())
			result.levels.push_back(MakeLevel(std::string(a_weatherKey), found->second));
		return result;
	}

	Resolved Catalog::ResolveTemplate(std::string_view a_name) const
	{
		Resolved result{ .templateName = std::string(a_name), .templateOrigin = "template" };
		AppendChain(a_name, result.levels);
		return result;
	}

	std::vector<std::string> Catalog::TemplateNames() const
	{
		std::vector<std::string> names;
		for (const auto& [name, entry] : _templates)
			names.push_back(name);
		return names;
	}

	std::vector<std::pair<std::string, std::string>> Catalog::Weathers() const
	{
		std::vector<std::pair<std::string, std::string>> result;
		for (const auto& [key, entry] : _weathers)
			result.emplace_back(key, entry.inherit);
		return result;
	}

	std::string Catalog::StageOf(std::string_view a_weatherKey, std::string_view a_templateName) const
	{
		if (const auto found = _weathers.find(a_weatherKey); found != _weathers.end() && !found->second.stage.empty())
			return found->second.stage;
		std::string_view next = a_templateName;
		for (int depth = 0; !next.empty() && depth <= kMaxInheritDepth; ++depth) {
			const auto found = _templates.find(next);
			if (found == _templates.end())
				break;
			if (!found->second.stage.empty())
				return found->second.stage;
			next = found->second.inherit;
		}
		return Lower(a_templateName);
	}

	std::vector<Level> Catalog::AllLevels() const
	{
		std::vector<Level> levels;
		levels.reserve(_templates.size() + _weathers.size());
		for (const auto& [name, entry] : _templates)
			levels.push_back(MakeLevel("@" + name, entry));
		for (const auto& [key, entry] : _weathers)
			levels.push_back(MakeLevel(key, entry));
		return levels;
	}

	std::vector<std::string> Catalog::ValidateBlockNames(std::span<const std::string_view> a_knownBlocks) const
	{
		std::vector<std::string> warnings;
		std::string expected;
		for (const auto name : a_knownBlocks)
			expected += (expected.empty() ? "" : ", ") + std::string(name);
		const auto check = [&](std::string_view a_identity, const Entry& a_entry) {
			for (const auto& [key, node] : a_entry.blocks) {
				(void)node;
				const auto name = key.str();
				if (std::ranges::find(a_knownBlocks, name) != a_knownBlocks.end())
					continue;
				const auto lower = Lower(name);
				if (std::ranges::find(a_knownBlocks, lower) != a_knownBlocks.end()) {
					warnings.push_back(std::format("{}.{}: skipped, block names are lowercase (use '{}')", a_identity, name, lower));
				} else {
					warnings.push_back(std::format("{}.{}: skipped, unknown block (expected one of: {})", a_identity, name, expected));
				}
			}
		};
		for (const auto& [name, entry] : _templates)
			check("@" + name, entry);
		for (const auto& [key, entry] : _weathers)
			check(key, entry);
		return warnings;
	}
}
