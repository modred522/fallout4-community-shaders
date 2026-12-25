#pragma once

#include "Menu/SettingField.h"
#include "Settings/SettingsSchema.h"
#include "UI/NativeWidgetsBridge.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace cs::ui
{
	inline void Tooltip(const char* a_text)
	{
		if (native::IsDrawing())
			native::DrawTooltip(a_text);
	}

	template <class... Args>
		requires(sizeof...(Args) > 0)
	void Tooltip(const char*, Args...)
	{}

	template <std::invocable Make>
	void Tooltip(Make&& a_make)
	{
		if (native::IsDrawing())
			native::DrawTooltip(std::string(a_make()).c_str());
	}

	namespace detail
	{
		template <class T>
		inline constexpr bool kIsFloatArray = std::same_as<T, settings::Float3> || std::same_as<T, settings::Color4>;
	}

	// One value as a field row with a Reset to a_default; a_edit bounds sliders.
	template <class T>
	EditResult EditSetting(const FieldSpec& a_spec, T& a_value, const T& a_default, const settings::Range<T>& a_edit = {})
	{
		if (!native::IsDrawing())
			return {};

		const std::string id = "##nf_" + std::string(a_spec.id);
		const bool modified = (a_value != a_default);
		native::FieldState st{};
		if constexpr (std::same_as<T, bool>) {
			st = native::DrawBoolField(id.c_str(), a_spec.look.label, a_spec.look.help, a_value, a_default, true, a_spec.nextLaunch);
		} else if constexpr (std::floating_point<T>) {
			float fv = static_cast<float>(a_value);
			const bool isLog = (static_cast<std::uint32_t>(a_spec.look.flags) &
								   static_cast<std::uint32_t>(SliderFlags::kLogarithmic)) != 0u;
			st = native::DrawFloatField(
				id.c_str(), a_spec.look.label, a_spec.look.help, fv, static_cast<float>(a_default),
				static_cast<float>(a_edit.min), static_cast<float>(a_edit.max),
				a_spec.look.scale, a_spec.look.format, true, isLog, a_spec.nextLaunch);
			if (st.changed)
				a_value = static_cast<T>(fv);
		} else if constexpr (std::integral<T>) {
			const auto bounded = [](auto a_number) { return static_cast<int>(std::clamp<std::int64_t>(static_cast<std::int64_t>(a_number), -1000000, 1000000)); };
			int iv = static_cast<int>(a_value);
			st = native::DrawIntField(
				id.c_str(), a_spec.look.label, a_spec.look.help, iv, static_cast<int>(a_default),
				bounded(a_edit.min), bounded(a_edit.max),
				a_spec.look.format, true, a_spec.nextLaunch);
			if (st.changed)
				a_value = static_cast<T>(iv);
		} else if constexpr (std::same_as<T, std::string>) {
			st = native::DrawStringField(id.c_str(), a_spec.look.label, a_spec.look.help, a_value, modified, true);
		} else if constexpr (std::same_as<T, settings::StringList>) {
			st = native::DrawStringListField(id.c_str(), a_spec.look.label, a_spec.look.help, a_value, modified, true);
		} else if constexpr (detail::kIsFloatArray<T>) {
			const bool isOklch = a_spec.id.starts_with("Oklch") && a_value.size() == 3;
			const bool hasValidRange = std::isfinite(a_edit.min[0]) && std::isfinite(a_edit.max[0]) &&
			                           (a_edit.max[0] > a_edit.min[0]) && ((a_edit.max[0] - a_edit.min[0]) < 1000.0f);
			const float lo = hasValidRange ? a_edit.min[0] : 0.0f;
			const float hi = hasValidRange ? a_edit.max[0] : 2.0f;
			const std::array<native::Channel, 4> rgba{ { { "R", "R", lo, hi }, { "G", "G", lo, hi }, { "B", "B", lo, hi }, { "A", "A", lo, hi } } };
			static constexpr std::array<native::Channel, 3> kOklch{ { { "Hue", "色相", -1.0f, 1.0f }, { "Vib", "鲜艳", 0.0f, 2.0f }, { "Luma", "明暗", -0.5f, 0.5f } } };
			st = native::DrawChannelField(
				id.c_str(), a_spec.look.label, a_spec.look.help, a_value, a_default,
				isOklch ? std::span<const native::Channel>(kOklch) : std::span<const native::Channel>(rgba),
				isOklch ? "%.2f" : "%.3f", !isOklch, a_spec.nextLaunch);
		}
		if (st.resetPressed) {
			a_value = a_default;
			return { true, true };
		}
		return { st.changed, st.completed };
	}

	// A dropdown field row; a_options may disable entries.
	template <class T>
	EditResult EditChoice(const FieldSpec& a_spec, T& a_value, const T& a_default,
		std::span<const ChoiceOption<std::type_identity_t<T>>> a_options)
	{
		if (!native::IsDrawing())
			return {};

		// An entry that cannot be picked shows only while it is the current one.
		std::vector<const char*> labels;
		std::vector<T> values;
		int selected = 0;
		int standard = -1;
		for (const auto& option : a_options) {
			if (!option.enabled && option.value != a_value)
				continue;
			if (option.value == a_value)
				selected = static_cast<int>(labels.size());
			if (option.value == a_default)
				standard = static_cast<int>(labels.size());
			labels.push_back(option.label.c_str());
			values.push_back(option.value);
		}
		const std::string id = "##nc_" + std::string(a_spec.id);
		const auto st = native::DrawChoiceField(
			id.c_str(), a_spec.look.label, a_spec.look.help,
			labels, selected, a_value != a_default, true, standard, a_spec.nextLaunch);
		if (st.resetPressed) {
			a_value = a_default;
			return { true, true };
		}
		if (st.changed && selected >= 0 && static_cast<std::size_t>(selected) < values.size()) {
			a_value = values[static_cast<std::size_t>(selected)];
			return { true, true };
		}
		return {};
	}

	// A dropdown field row without a Reset; the value picked this frame, if any.
	template <class T>
	std::optional<T> PickChoice(const FieldSpec& a_spec, const T& a_current,
		std::span<const ChoiceOption<std::type_identity_t<T>>> a_options)
	{
		if (!native::IsDrawing())
			return std::nullopt;

		std::vector<const char*> labels;
		labels.reserve(a_options.size());
		int selected = 0;
		for (std::size_t i = 0; i < a_options.size(); ++i) {
			labels.push_back(a_options[i].label.c_str());
			if (a_options[i].value == a_current)
				selected = static_cast<int>(i);
		}
		const std::string id = "##np_" + std::string(a_spec.id);
		const auto st = native::DrawChoiceField(
			id.c_str(), a_spec.look.label, a_spec.look.help,
			labels, selected, false, false);
		if (st.changed && selected >= 0 && static_cast<std::size_t>(selected) < a_options.size() &&
			a_options[static_cast<std::size_t>(selected)].enabled)
			return a_options[static_cast<std::size_t>(selected)].value;
		return std::nullopt;
	}

	template <class Field>
	FieldSpec SpecFor(const Field& a_field, const FieldOptions& a_options)
	{
		const auto help = !a_field.help.empty() || a_options.label.empty() ? a_field.help : a_field.description;
		FieldPresentation look = a_options;
		if (look.label.empty())
			look.label = a_field.description;
		if (look.help.empty())
			look.help = help;
		return { .id = a_field.key, .look = look, .restart = a_field.description, .nextLaunch = a_field.timing != settings::ApplyTiming::kImmediate };
	}

	// A schema value as a field row with a Reset to a_defaults.
	template <class Field, class Settings>
		requires requires(const Field& a_field) { a_field.member; a_field.help; }
	EditResult EditSetting(const Field& a_field, Settings& a_settings, const Settings& a_defaults, const FieldOptions& a_options)
	{
		using Value = typename Field::ValueType;
		settings::Range<Value> range{};
		if constexpr (detail::kIsFloatArray<Value>) {
			if constexpr (requires { a_field.accepted; }) {
				range.min.fill(a_field.accepted.min);
				range.max.fill(a_field.accepted.max);
			}
		} else if constexpr (requires { a_field.edit; }) {
			range = a_field.edit;
		}
		return EditSetting(SpecFor(a_field, a_options), a_settings.*a_field.member, a_defaults.*a_field.member, range);
	}

	// A schema value as a dropdown field row with a Reset to a_defaults.
	template <class Field, class Settings>
		requires requires(const Field& a_field) { a_field.member; a_field.help; }
	EditResult EditChoice(const Field& a_field, Settings& a_settings, const Settings& a_defaults,
		std::span<const ChoiceOption<typename Field::ValueType>> a_options, const FieldOptions& a_dropdown)
	{
		return EditChoice(SpecFor(a_field, a_dropdown), a_settings.*a_field.member, a_defaults.*a_field.member, a_options);
	}

	// A choice field's own choices as a dropdown row.
	template <class Field, class Settings>
		requires requires(const Field& a_field) { a_field.member; a_field.help; a_field.choices; }
	EditResult EditChoice(const Field& a_field, Settings& a_settings, const Settings& a_defaults, const FieldOptions& a_dropdown)
	{
		using Value = typename Field::ValueType;
		std::vector<ChoiceOption<Value>> options;
		for (const auto& choice : a_field.choices)
			options.push_back({ choice.value, std::string(choice.text), std::string(choice.text), true });
		return EditChoice(a_field, a_settings, a_defaults, std::span<const ChoiceOption<Value>>{ options }, a_dropdown);
	}
}
