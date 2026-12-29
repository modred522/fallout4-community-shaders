#pragma once

#include "World/WeatherProfiles.h"

#include <algorithm>
#include <format>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cs::weather
{
	// A feature's several weather blocks as one set of overrides (the Weather page, step 3): one table per weather or
	// "@template" in [features.<feature>.weather], as for a single block, each block taking its own variables from it.
	// The blocks' variable keys must differ.
	class Group final : public Profiles
	{
	public:
		Group(std::initializer_list<Profiles*> a_parts) :
			_parts(a_parts) {}

		// Splits your edits by block; a variable no block has is dropped with a warning, an entry without variables (only
		// its `__enabled`) goes to the first block, and an entry that is not a table to the first block, which skips it.
		bool Configure(const toml::node* a_node, std::string& a_error) override
		{
			_warnings.clear();
			const auto* table = a_node ? a_node->as_table() : nullptr;
			if (!table) {
				for (std::size_t i = 0; i < _parts.size(); ++i) {
					if (!_parts[i]->Configure(i == 0 ? a_node : nullptr, a_error))
						return false;
				}
				return true;
			}
			std::vector<toml::table> split(_parts.size());
			for (const auto& [key, node] : *table) {
				const auto* values = node.as_table();
				if (!values) {
					if (!split.empty())
						split[0].insert(key, node);
					continue;
				}
				for (const auto& [field, value] : *values) {
					(void)value;
					if (field.str() != kEnabledKey && !Owner(field.str()))
						_warnings.push_back(std::format("weather.{}.{}: dropped, not a weather variable", key.str(), field.str()));
				}
				bool placed = false;
				for (std::size_t i = 0; i < _parts.size(); ++i) {
					auto part = Select(*values, *_parts[i]);
					if (HasVariables(part)) {
						split[i].insert(key, std::move(part));
						placed = true;
					}
				}
				if (!placed && !split.empty())
					split[0].insert(key, Select(*values, *_parts[0]));
			}
			for (std::size_t i = 0; i < _parts.size(); ++i) {
				if (!_parts[i]->Configure(&split[i], a_error))
					return false;
			}
			return true;
		}

		std::vector<std::string> Warnings() const override
		{
			auto warnings = _warnings;
			for (const auto* part : _parts) {
				const auto own = part->Warnings();
				warnings.insert(warnings.end(), own.begin(), own.end());
			}
			return warnings;
		}

		settings::SchemaView Variables() const override
		{
			settings::SchemaView variables;
			for (const auto* part : _parts) {
				const auto own = part->Variables();
				variables.insert(variables.end(), own.begin(), own.end());
			}
			return variables;
		}

		// The kind the block that has the variable gives it.
		VariableKind KindOf(std::string_view a_key) const override
		{
			for (const auto* part : _parts) {
				const auto own = part->Variables();
				if (std::ranges::find(own, a_key, &settings::FieldView::key) != own.end())
					return part->KindOf(a_key);
			}
			return VariableKind::kPhysical;
		}

		bool IsActive(std::string_view a_weather) const override
		{
			return std::ranges::any_of(_parts, [&](const Profiles* a_part) { return a_part->IsActive(a_weather); });
		}

		std::optional<toml::table> Get(std::string_view a_weather) const override
		{
			std::optional<toml::table> merged;
			for (const auto* part : _parts) {
				auto own = part->Get(a_weather);
				if (!own)
					continue;
				if (!merged)
					merged = std::move(*own);
				else
					Merge(*merged, *own);
			}
			return merged;
		}

		// All or nothing: a variable no block has fails the edit, and a block that refuses its share rolls the others back.
		bool Set(std::string_view a_weather, const toml::table* a_profile, std::string& a_error) override
		{
			if (a_profile) {
				for (const auto& [field, value] : *a_profile) {
					(void)value;
					if (field.str() != kEnabledKey && !Owner(field.str())) {
						a_error = std::format("weather.{}.{}: not a weather variable", a_weather, field.str());
						return false;
					}
				}
			}
			std::vector<std::optional<toml::table>> previous;
			previous.reserve(_parts.size());
			for (const auto* part : _parts)
				previous.push_back(part->Get(a_weather));
			const bool empty = a_profile && std::ranges::none_of(_parts, [&](const Profiles* a_part) { return HasVariables(Select(*a_profile, *a_part)); });
			for (std::size_t i = 0; i < _parts.size(); ++i) {
				std::optional<toml::table> part;
				if (a_profile) {
					part = Select(*a_profile, *_parts[i]);
					if (!HasVariables(*part) && !(empty && i == 0))
						part.reset();
				}
				if (_parts[i]->Set(a_weather, part ? &*part : nullptr, a_error))
					continue;
				for (std::size_t j = 0; j < i; ++j) {
					std::string ignored;
					static_cast<void>(_parts[j]->Set(a_weather, previous[j] ? &*previous[j] : nullptr, ignored));
				}
				return false;
			}
			return true;
		}

		toml::table Serialize() const override
		{
			toml::table merged;
			for (const auto* part : _parts) {
				for (const auto& [identity, node] : part->Serialize()) {
					const auto* values = node.as_table();
					if (!values)
						continue;
					if (auto* existing = merged.get_as<toml::table>(identity.str()))
						Merge(*existing, *values);
					else
						merged.insert(identity, *values);
				}
			}
			return merged;
		}

		std::optional<toml::table> Base(std::string_view a_weather) const override
		{
			std::optional<toml::table> merged;
			for (const auto* part : _parts) {
				auto own = part->Base(a_weather);
				if (!own)
					continue;
				if (!merged)
					merged = std::move(*own);
				else
					Merge(*merged, *own);
			}
			return merged;
		}

		std::vector<Origin> Origins(std::string_view a_weather, std::string_view a_skip = {}) const override
		{
			std::vector<Origin> origins;
			for (const auto* part : _parts) {
				auto own = part->Origins(a_weather, a_skip);
				origins.insert(origins.end(), std::make_move_iterator(own.begin()), std::make_move_iterator(own.end()));
			}
			return origins;
		}

	private:
		const Profiles* Owner(std::string_view a_key) const
		{
			for (const auto* part : _parts) {
				const auto variables = part->Variables();
				if (std::ranges::find(variables, a_key, &settings::FieldView::key) != variables.end())
					return part;
			}
			return nullptr;
		}

		// a_values' `__enabled` and a_part's own variables.
		static toml::table Select(const toml::table& a_values, const Profiles& a_part)
		{
			const auto variables = a_part.Variables();
			toml::table part;
			for (const auto& [field, value] : a_values) {
				if (field.str() == kEnabledKey || std::ranges::find(variables, field.str(), &settings::FieldView::key) != variables.end())
					part.insert(field, value);
			}
			return part;
		}

		static bool HasVariables(const toml::table& a_values)
		{
			return a_values.size() > (a_values.contains(kEnabledKey) ? 1u : 0u);
		}

		// Adds a_from's fields to a_to, keeping a_to's `__enabled`.
		static void Merge(toml::table& a_to, const toml::table& a_from)
		{
			for (const auto& [field, value] : a_from) {
				if (field.str() != kEnabledKey || !a_to.contains(kEnabledKey))
					a_to.insert_or_assign(field, value);
			}
		}

		std::vector<Profiles*> _parts;
		std::vector<std::string> _warnings;
	};
}
