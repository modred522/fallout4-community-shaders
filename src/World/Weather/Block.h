#pragma once

#include "Settings/SettingsSchema.h"
#include "World/Weather/Catalog.h"
#include "World/WeatherProfiles.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace cs::weather
{
	// What a block's settings type adds to the straight blend of a transition (Block::Evaluate), found next to the type:
	// FinishBlend(from, to, factor, result) after every field has blended (Description.h: the wind turns the short way).
	template <class T>
	concept FinishesBlend = requires(const T& a_from, float a_factor, T& a_result) { FinishBlend(a_from, a_from, a_factor, a_result); };

	// A feature's weather parameter block (plan 四.3, 四.8). A weather's values are layered from low to high: the feature's
	// global values; the record level, when the block has one (W3.1: what the weather's own record gives); each template of
	// the weather's chain (outermost first) as the data packs give it, then your edits of that template ("@name"); the
	// weather's own pack entry; your edits of the weather. Your edits keep the [features.<feature>.weather] format: a table
	// per identity with `__enabled` and the edited fields.
	template <class Schema>
	class Block final : public Profiles
	{
	public:
		using Settings = typename Schema::SettingsType;

		// What the block needs from the weather core for the editor's base values (null outside the game).
		struct Context
		{
			std::function<Settings()> base;
			// A weather key or "@template" resolved through the packs, with the catalog's generation.
			std::function<std::optional<std::pair<Resolved, std::size_t>>(std::string_view)> resolve;
		};

		// The record level: sets what a weather's record gives (a weather key; never a template) into the values and returns
		// those variables' keys, none for a weather it cannot read.
		using RecordLevel = std::function<std::vector<std::string_view>(std::string_view a_identity, Settings& a_values)>;

		constexpr Block(std::string_view a_name, const Schema& a_schema, std::span<const std::string_view> a_keys, VariableKinds a_kinds = {}) :
			_name(a_name), _schema(a_schema), _keys(a_keys), _kinds(a_kinds)
		{}

		[[nodiscard]] std::string_view Name() const noexcept { return _name; }
		void SetContext(Context a_context) { _context = std::move(a_context); }
		// Once, before the block is evaluated.
		void SetRecordLevel(RecordLevel a_record) { _record = std::move(a_record); }

		// Your edits. A bad entry never fails the feature: it is skipped (an unknown variable only drops that variable) and
		// the reason is kept in Warnings() for the feature's log.
		bool Configure(const toml::node* a_node, std::string&) override
		{
			std::map<std::string, Override, std::less<>> candidate;
			std::vector<std::string> warnings;
			if (a_node) {
				if (const auto* table = a_node->as_table()) {
					for (const auto& [key, node] : *table) {
						const auto identity = ParseIdentity(key.str());
						const auto* values = node.as_table();
						if (identity.empty() || !values) {
							warnings.push_back("weather." + std::string(key.str()) + ": skipped, expected '0xLocalFormID~Plugin.ext' or '@template' and a settings table");
							continue;
						}
						if (candidate.contains(identity)) {
							warnings.push_back("weather." + std::string(key.str()) + ": skipped, the same weather as an earlier entry (" + identity + ")");
							continue;
						}
						Override value;
						std::string error;
						if (!ParseOverride(*values, value, error, &warnings)) {
							warnings.push_back("weather." + std::string(key.str()) + ": skipped, " + error);
							continue;
						}
						candidate.emplace(identity, std::move(value));
					}
				} else {
					warnings.push_back("weather: ignored, expected a table keyed by '0xLocalFormID~Plugin.ext' or '@template'");
				}
			}
			const std::scoped_lock lock(_mutex);
			_overrides = std::move(candidate);
			_warnings = std::move(warnings);
			_initialized = false;
			return true;
		}

		// Your edits' skipped entries, then the packs' skipped fields for this block.
		std::vector<std::string> Warnings() const override
		{
			const std::scoped_lock lock(_mutex);
			auto warnings = _warnings;
			warnings.insert(warnings.end(), _packWarnings.begin(), _packWarnings.end());
			return warnings;
		}

		// Eagerly parses every template and weather level in a_catalog for this block and returns all pack warnings.
		std::vector<std::string> ValidatePacks(const Catalog& a_catalog) const
		{
			const std::scoped_lock lock(_mutex);
			const auto generation = a_catalog.Generation();
			if (generation != _patchGeneration) {
				_packPatches.clear();
				_packWarnings.clear();
				_patchGeneration = generation;
			}
			for (const auto& level : a_catalog.AllLevels())
				static_cast<void>(PackPatch(level, generation));
			return _packWarnings;
		}

		// The weather's (or "@template"'s) values through its levels, then your edits of a_identity. a_skip leaves out your
		// edits of that identity, for the editor's base values.
		Settings Layer(const Settings& a_base, const Resolved& a_resolved, std::string_view a_identity, std::size_t a_generation, std::string_view a_skip = {}) const
		{
			const std::scoped_lock lock(_mutex);
			return LayerLocked(a_base, a_resolved, a_identity, a_generation, a_skip);
		}

		// The previous and the current weather's values blended through the transition. A transition starts from what
		// is shown: the live values, mid-blend when it interrupts another one. Only the first evaluation (a load
		// mid-transition) starts from the previous weather's own values.
		Settings Evaluate(const Settings& a_base, const Resolved* a_previous, std::string_view a_previousKey,
			const Resolved* a_current, std::string_view a_currentKey, float a_factor, std::size_t a_generation)
		{
			const std::scoped_lock lock(_mutex);
			static const Resolved kNone{};
			const Settings to = !a_currentKey.empty() || a_current ? LayerLocked(a_base, a_current ? *a_current : kNone, a_currentKey, a_generation, {}) : a_base;
			const bool begin = !_initialized || a_currentKey != _current || a_previousKey != _previous || a_factor < _factor;
			if (begin)
				_start = _initialized ? _live : (!a_previousKey.empty() || a_previous ? LayerLocked(a_base, a_previous ? *a_previous : kNone, a_previousKey, a_generation, {}) : to);
			Settings result = to;
			std::apply([&](const auto&... fields) {
				const auto blend = [&](const auto& field) {
					// Only the variables follow the weather; the other settings are the base's as they are now, so an edit of
					// one applies at once, mid-transition too.
					if (std::ranges::find(_keys, field.key) == _keys.end())
						return;
					const auto& first = _start.*field.member;
					const auto& last = to.*field.member;
					auto& value = result.*field.member;
					using T = typename std::remove_cvref_t<decltype(field)>::ValueType;
					if constexpr (std::same_as<T, settings::Float3> || std::same_as<T, settings::Color4>) {
						for (std::size_t i = 0; i < value.size(); ++i)
							value[i] = std::lerp(first[i], last[i], a_factor);
					} else if constexpr (std::floating_point<T>) {
						value = std::lerp(first, last, a_factor);
					} else {
						value = a_factor > 0.5f ? last : first;
					}
				};
				(blend(fields), ...);
			},
				_schema.fields);
			if constexpr (FinishesBlend<Settings>)
				FinishBlend(_start, to, a_factor, result);
			_previous = a_previousKey;
			_current = a_currentKey;
			_factor = a_factor;
			_initialized = true;
			_live = result;
			return result;
		}

		// Your edits alone, without data packs (weathers by key).
		Settings Evaluate(const Settings& a_base, std::string_view a_previousKey, std::string_view a_currentKey, float a_factor)
		{
			return Evaluate(a_base, nullptr, ParseIdentity(a_previousKey), nullptr, ParseIdentity(a_currentKey), a_factor, 0);
		}

		settings::SchemaView Variables() const override
		{
			const auto all = settings::MakeSchemaView(_schema);
			settings::SchemaView result;
			for (const auto key : _keys) {
				if (const auto found = std::ranges::find(all, key, &settings::FieldView::key); found != all.end())
					result.push_back(*found);
			}
			return result;
		}

		VariableKind KindOf(std::string_view a_key) const override { return _kinds.Of(a_key); }

		bool IsActive(std::string_view a_weather) const override
		{
			const auto identity = ParseIdentity(a_weather);
			const std::scoped_lock lock(_mutex);
			return Find(identity) != nullptr;
		}

		std::optional<toml::table> Get(std::string_view a_weather) const override
		{
			const auto identity = ParseIdentity(a_weather);
			const std::scoped_lock lock(_mutex);
			const auto found = _overrides.find(identity);
			if (found == _overrides.end())
				return std::nullopt;
			return SerializeOverride(found->second);
		}

		bool Set(std::string_view a_weather, const toml::table* a_profile, std::string& a_error) override
		{
			const auto identity = ParseIdentity(a_weather);
			if (identity.empty()) {
				a_error = "weather." + std::string(a_weather) + ": expected '0xLocalFormID~Plugin.ext' or '@template'";
				return false;
			}
			std::optional<Override> value;
			if (a_profile) {
				value.emplace();
				if (!ParseOverride(*a_profile, *value, a_error)) {
					a_error = "weather." + identity + "." + a_error;
					return false;
				}
			}
			const std::scoped_lock lock(_mutex);
			if (value)
				_overrides.insert_or_assign(identity, std::move(*value));
			else
				_overrides.erase(identity);
			return true;
		}

		toml::table Serialize() const override
		{
			const std::scoped_lock lock(_mutex);
			toml::table table;
			for (const auto& [identity, value] : _overrides)
				table.insert(identity, SerializeOverride(value));
			return table;
		}

		std::optional<toml::table> Base(std::string_view a_weather) const override
		{
			if (!_context.base || !_context.resolve)
				return std::nullopt;
			const auto identity = ParseIdentity(a_weather);
			const auto resolved = _context.resolve(identity);
			if (identity.empty() || !resolved)
				return std::nullopt;
			const auto values = Layer(_context.base(), resolved->first, identity, resolved->second, identity);
			toml::table table;
			std::apply([&](const auto&... fields) { (fields.Write(table, values), ...); }, _schema.fields);
			return table;
		}

		std::vector<Origin> Origins(std::string_view a_weather, std::string_view a_skip = {}) const override
		{
			if (!_context.base || !_context.resolve)
				return {};
			const auto identity = ParseIdentity(a_weather);
			const auto skip = a_skip.empty() ? std::string{} : ParseIdentity(a_skip);
			const auto resolved = identity.empty() ? std::nullopt : _context.resolve(identity);
			if (!resolved)
				return {};
			const auto base = _context.base();
			const std::scoped_lock lock(_mutex);
			// The same walk as LayerLocked; each layer that sets a key becomes its top layer. The record level is the weather's
			// own, from its record.
			std::map<std::string, Origin, std::less<>> top;
			if (_record && !identity.starts_with('@')) {
				auto values = base;
				for (const auto key : _record(identity, values))
					top.insert_or_assign(std::string(key), Origin{ std::string(key), identity, std::string(kRecordOrigin), {} });
			}
			const auto mark = [&](const Patch& a_patch, const std::string& a_identity, const Level* a_level) {
				for (const auto& key : a_patch.keys) {
					std::string pack;
					if (a_level) {
						const auto found = a_level->fieldPacks.find(std::format("{}.{}", _name, key));
						pack = found != a_level->fieldPacks.end() ? found->second : std::string("a data pack");
					}
					top.insert_or_assign(key, Origin{ key, a_identity, std::move(pack), {} });
				}
			};
			for (const auto& level : resolved->first.levels) {
				mark(PackPatch(level, resolved->second), level.identity, &level);
				if (level.identity.starts_with('@') && level.identity != identity && level.identity != skip) {
					if (const auto* edit = Find(level.identity))
						mark(*edit, level.identity, nullptr);
				}
			}
			if (identity != skip) {
				if (const auto* edit = Find(identity))
					mark(*edit, identity, nullptr);
			}
			const auto values = LayerLocked(base, resolved->first, identity, resolved->second, skip);
			toml::table table;
			std::apply([&](const auto&... fields) { (fields.Write(table, values), ...); }, _schema.fields);
			std::vector<Origin> result;
			for (const auto& variable : Variables()) {
				const auto found = top.find(variable.key);
				if (found == top.end())
					continue;
				auto origin = std::move(found->second);
				if (const auto* node = table.get(variable.key)) {
					if (const auto value = variable.read(*node))
						origin.value = settings::FormatValue(*value);
				}
				result.push_back(std::move(origin));
			}
			return result;
		}

		// Normalizes "0xID~Plugin.ext" and "@template"; empty when malformed.
		static std::string ParseIdentity(std::string_view a_text)
		{
			if (a_text.starts_with('@')) {
				std::string name(a_text.substr(1));
				for (auto& c : name) {
					if (c >= 'A' && c <= 'Z')
						c = static_cast<char>(c + ('a' - 'A'));
					if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
						return {};
				}
				return name.empty() ? std::string{} : "@" + name;
			}
			return Catalog::NormalizeWeatherKey(a_text);
		}

	private:
		struct Patch
		{
			Settings values;
			std::set<std::string, std::less<>> keys;
		};
		struct Override : Patch
		{
			bool enabled = false;
		};

		static void Apply(Settings& a_target, const Patch& a_patch, const Schema& a_schema)
		{
			std::apply([&](const auto&... fields) {
				const auto apply = [&](const auto& field) {
					if (a_patch.keys.contains(field.key))
						a_target.*field.member = a_patch.values.*field.member;
				};
				(apply(fields), ...);
			},
				a_schema.fields);
		}

		// The pack values of one level for this block, parsed once per catalog generation.
		const Patch& PackPatch(const Level& a_level, std::size_t a_generation) const
		{
			if (a_generation != _patchGeneration) {
				_packPatches.clear();
				_packWarnings.clear();
				_patchGeneration = a_generation;
			}
			if (const auto found = _packPatches.find(a_level.identity); found != _packPatches.end())
				return found->second;
			Patch patch;
			if (const auto* table = a_level.blocks[_name].as_table()) {
				for (const auto& [key, node] : *table) {
					const auto field = key.str();
					if (std::ranges::find(_keys, field) == _keys.end()) {
						_packWarnings.push_back(std::format("{}.{}.{}: skipped, not a weather variable of this block", a_level.identity, _name, field));
						continue;
					}
					toml::table single;
					single.insert(field, node);
					std::string error;
					if (!settings::ParseTable(_schema, single, patch.values, error)) {
						_packWarnings.push_back(std::format("{}.{}.{}: skipped, {}", a_level.identity, _name, field, error));
						continue;
					}
					CheckPackRange(a_level.identity, field, node);
					patch.keys.emplace(field);
				}
			}
			return _packPatches.emplace(a_level.identity, std::move(patch)).first->second;
		}

		// Emits a clear pack warning whenever a pack value was clamped to its field's accepted safety range (e.g. writing
		// Temperature = 6500 instead of 65, or a negative RGB gain that would produce LUT NaNs).
		void CheckPackRange(std::string_view a_identity, std::string_view a_field, const toml::node& a_node) const
		{
			std::apply([&](const auto&... fields) {
				const auto check = [&](const auto& field) {
					if (field.key != a_field)
						return;
					using FieldType = std::remove_cvref_t<decltype(field)>;
					if constexpr (requires { field.accepted.min; field.accepted.max; }) {
						if constexpr (requires { typename FieldType::ValueType; } && !std::is_arithmetic_v<typename FieldType::ValueType> && !std::is_enum_v<typename FieldType::ValueType>) {
							// FloatArrayField: check each element against accepted range.
							if (const auto* arr = a_node.as_array()) {
								for (std::size_t i = 0; i < arr->size(); ++i) {
									float raw = 0.0f;
									if (feature_config::ReadFloat((*arr)[i], raw) == feature_config::ScalarReadStatus::kValid &&
										(raw < field.accepted.min || raw > field.accepted.max)) {
										_packWarnings.push_back(std::format("{}.{}.{}[{}]: {} clamped to [{}, {}]",
											a_identity, _name, a_field, i, raw, field.accepted.min, field.accepted.max));
									}
								}
							}
						} else if constexpr (std::floating_point<typename FieldType::ValueType>) {
							float raw = 0.0f;
							if (feature_config::ReadFloat(a_node, raw) == feature_config::ScalarReadStatus::kValid &&
								(raw < static_cast<float>(field.accepted.min) || raw > static_cast<float>(field.accepted.max))) {
								_packWarnings.push_back(std::format("{}.{}.{}: {} clamped to [{}, {}]",
									a_identity, _name, a_field, raw, field.accepted.min, field.accepted.max));
							}
						} else if constexpr (std::integral<typename FieldType::ValueType> && !std::same_as<typename FieldType::ValueType, bool>) {
							if (const auto* iv = a_node.as_integer()) {
								const auto raw = iv->get();
								const auto lo = static_cast<std::int64_t>(field.accepted.min);
								const auto hi = static_cast<std::int64_t>(field.accepted.max);
								if (raw < lo || raw > hi) {
									_packWarnings.push_back(std::format("{}.{}.{}: {} clamped to [{}, {}]",
										a_identity, _name, a_field, raw, lo, hi));
								}
							}
						}
					}
				};
				(check(fields), ...);
			},
				_schema.fields);
		}

		// The record level, each level's pack values, your edits of each template level, then your edits of the identity
		// itself (a weather needs no pack entry to be edited).
		Settings LayerLocked(const Settings& a_base, const Resolved& a_resolved, std::string_view a_identity, std::size_t a_generation, std::string_view a_skip) const
		{
			Settings values = a_base;
			if (_record && !a_identity.empty() && !a_identity.starts_with('@'))
				_record(a_identity, values);
			for (const auto& level : a_resolved.levels) {
				Apply(values, PackPatch(level, a_generation), _schema);
				if (level.identity.starts_with('@') && level.identity != a_identity && level.identity != a_skip) {
					if (const auto* edit = Find(level.identity))
						Apply(values, *edit, _schema);
				}
			}
			if (!a_identity.empty() && a_identity != a_skip) {
				if (const auto* edit = Find(a_identity))
					Apply(values, *edit, _schema);
			}
			return values;
		}

		// With a_warnings (loading a file) an unknown variable is dropped with a warning; without (an edit) it is an error.
		bool ParseOverride(const toml::table& a_values, Override& a_value, std::string& a_error, std::vector<std::string>* a_warnings = nullptr) const
		{
			if (const auto* enabled = a_values.get(kEnabledKey)) {
				if (!enabled->is_boolean()) {
					a_error = std::string(kEnabledKey) + ": expected boolean";
					return false;
				}
				a_value.enabled = enabled->value<bool>().value();
			}
			auto settingsTable = a_values;
			settingsTable.erase(kEnabledKey);
			std::vector<std::string> unknown;
			for (const auto& [name, entry] : settingsTable) {
				(void)entry;
				if (std::ranges::find(_keys, name.str()) == _keys.end()) {
					if (!a_warnings) {
						a_error = std::string(name.str()) + ": not a weather variable";
						return false;
					}
					unknown.emplace_back(name.str());
					continue;
				}
				a_value.keys.emplace(name.str());
			}
			for (const auto& name : unknown) {
				settingsTable.erase(name);
				a_warnings->push_back(name + ": dropped, not a weather variable");
			}
			return settings::ParseTable(_schema, settingsTable, a_value.values, a_error);
		}

		toml::table SerializeOverride(const Override& a_value) const
		{
			toml::table table;
			table.insert(kEnabledKey, a_value.enabled);
			std::apply([&](const auto&... fields) {
				const auto write = [&](const auto& field) {
					if (a_value.keys.contains(field.key))
						field.Write(table, a_value.values);
				};
				(write(fields), ...);
			},
				_schema.fields);
			return table;
		}

		const Override* Find(std::string_view a_id) const
		{
			const auto found = _overrides.find(a_id);
			return found != _overrides.end() && found->second.enabled ? &found->second : nullptr;
		}

		std::string_view _name;
		const Schema& _schema;
		std::span<const std::string_view> _keys;
		VariableKinds _kinds;
		Context _context;
		RecordLevel _record;
		mutable std::mutex _mutex;
		std::map<std::string, Override, std::less<>> _overrides;
		std::vector<std::string> _warnings;
		mutable std::map<std::string, Patch, std::less<>> _packPatches;
		mutable std::vector<std::string> _packWarnings;
		mutable std::size_t _patchGeneration = SIZE_MAX;
		Settings _start{}, _live{};
		std::string _previous, _current;
		float _factor = 1;
		bool _initialized = false;
	};
}
