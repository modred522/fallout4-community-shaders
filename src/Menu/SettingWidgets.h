#pragma once

#include "Log.h"
#include "Menu/SettingField.h"
#include "Settings/SettingsSchema.h"
#include "UI/NativeWidgetsBridge.h"

#include <DearModdingUI/Presentation.h>
#include <DearModdingUI/UI.h>

#include <cmath>
#include <concepts>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace cs::ui
{
	// The one item-tooltip path: the host's hover delay and gamepad focus apply.
	inline void Tooltip(const char* a_text)
	{
		if (native::IsDrawing()) {
			native::DrawTooltip(a_text);
			return;
		}
		if (dmui::ui::IsItemHovered(dmui::ui::HoveredFlags::kForTooltip))
			dmui::ui::SetTooltip("%s", a_text);
	}

	template <class... Args>
		requires(sizeof...(Args) > 0)
	void Tooltip(const char* a_format, Args... a_args)
	{
		if (native::IsDrawing())
			return;
		if (dmui::ui::IsItemHovered(dmui::ui::HoveredFlags::kForTooltip))
			dmui::ui::SetTooltip(a_format, a_args...);
	}

	// Builds the text only while the tooltip shows.
	template <std::invocable Make>
	void Tooltip(Make&& a_make)
	{
		if (native::IsDrawing()) {
			native::DrawTooltip(std::string(a_make()).c_str());
			return;
		}
		if (dmui::ui::IsItemHovered(dmui::ui::HoveredFlags::kForTooltip))
			dmui::ui::SetTooltip("%s", std::string(a_make()).c_str());
	}

	namespace detail
	{
		template <class T>
		inline constexpr bool kIsFloatArray = std::same_as<T, settings::Float3> || std::same_as<T, settings::Color4>;
	}

	// The control alone, for custom field bodies; the field supplies the label.
	template <class T>
	EditResult EditControl(const char* a_label, const FieldSpec& a_spec, T& a_value, const settings::Range<T>& a_edit)
	{
		EditResult result;
		if constexpr (std::same_as<T, settings::StringList>) {
			// One removable row per entry, then a text box that appends on Add.
			static std::unordered_map<std::string, std::string> pending;
			const std::string id(a_spec.id);
			for (std::size_t i = 0; i < a_value.size(); ++i) {
				const std::string remove = "X##" + id + std::to_string(i);
				dmui::ui::Text("%s", a_value[i].c_str());
				dmui::ui::SameLine();
				if (dmui::ui::Button(remove.c_str())) {
					a_value.erase(a_value.begin() + static_cast<std::ptrdiff_t>(i));
					result.changed = result.completed = true;
					break;
				}
			}
			auto& entry = pending[id];
			char buffer[128]{};
			entry.copy(buffer, sizeof(buffer) - 1);
			if (dmui::ui::InputText(("##add" + id).c_str(), buffer, sizeof(buffer)))
				entry = buffer;
			dmui::ui::SameLine();
			if (dmui::ui::Button(("Add##add" + id).c_str()) && !entry.empty()) {
				a_value.push_back(entry);
				entry.clear();
				result.changed = result.completed = true;
			}
		} else if constexpr (detail::kIsFloatArray<T>) {
			// The forwarding ABI exposes scalar inputs but no vector or color editor.
			constexpr const char* components[]{ "R", "G", "B", "A" };
			constexpr const char* axes[]{ "X", "Y", "Z" };
			for (std::size_t i = 0; i < a_value.size(); ++i) {
				const char* name = std::same_as<T, settings::Color4> ? components[i] : axes[i];
				const std::string component = std::string(name) + "##" + std::string(a_spec.id);
				float candidate = a_value[i];
				if (dmui::ui::InputScalar(component.c_str(), &candidate)) {
					if (std::isfinite(candidate)) {
						a_value[i] = candidate;
						result.changed = true;
					} else {
						log::Get("cs.menu")->warn("Rejected non-finite {} component {}", a_spec.id, name);
					}
				}
				result.completed |= dmui::ui::IsItemDeactivatedAfterEdit();
			}
		} else if constexpr (std::same_as<T, std::string>) {
			char buffer[512]{};
			strncpy_s(buffer, a_value.c_str(), _TRUNCATE);
			if (dmui::ui::InputText(a_label, buffer, sizeof(buffer))) {
				a_value = buffer;
				result.changed = true;
			}
			result.completed = dmui::ui::IsItemDeactivatedAfterEdit();
		} else if constexpr (std::same_as<T, bool>) {
			result.changed = result.completed = dmui::ui::Checkbox(a_label, &a_value);
		} else if constexpr (std::unsigned_integral<T>) {
			if (a_edit.min == 0 && a_edit.max == 1) {
				bool enabled = a_value != 0;
				result.changed = result.completed = dmui::ui::Checkbox(a_label, &enabled);
				if (result.changed)
					a_value = enabled ? 1 : 0;
			} else {
				result.changed = dmui::ui::SliderScalar(a_label, &a_value, &a_edit.min, &a_edit.max, a_spec.look.format ? a_spec.look.format : "%u", a_spec.look.flags);
				result.completed = dmui::ui::IsItemDeactivatedAfterEdit();
			}
		} else if constexpr (std::floating_point<T>) {
			const T scale = static_cast<T>(a_spec.look.scale);
			T shown = a_value * scale;
			const T minimum = a_edit.min * scale, maximum = a_edit.max * scale;
			result.changed = dmui::ui::SliderScalar(a_label, &shown, &minimum, &maximum, a_spec.look.format, a_spec.look.flags);
			if (result.changed)
				a_value = shown / scale;
			result.completed = dmui::ui::IsItemDeactivatedAfterEdit();
		} else {
			result.changed = dmui::ui::SliderScalar(a_label, &a_value, &a_edit.min, &a_edit.max, a_spec.look.format, a_spec.look.flags);
			result.completed = dmui::ui::IsItemDeactivatedAfterEdit();
		}
		return result;
	}

	// One value as a field row with a Reset to a_default; a_edit bounds sliders.
	template <class T>
	EditResult EditSetting(const FieldSpec& a_spec, T& a_value, const T& a_default, const settings::Range<T>& a_edit = {})
	{
		if (native::IsDrawing()) {
			const std::string id = "##nf_" + std::string(a_spec.id);
			const bool modified = (a_value != a_default);
			native::FieldState st{};
			if constexpr (std::same_as<T, bool>) {
				st = native::DrawBoolField(id.c_str(), a_spec.look.label, a_spec.look.help, a_value, modified, true);
			} else if constexpr (std::floating_point<T>) {
				float fv = static_cast<float>(a_value);
				const bool isLog = (static_cast<std::uint32_t>(a_spec.look.flags) &
									   static_cast<std::uint32_t>(dmui::ui::SliderFlags::kLogarithmic)) != 0u;
				st = native::DrawFloatField(
					id.c_str(), a_spec.look.label, a_spec.look.help, fv,
					static_cast<float>(a_edit.min), static_cast<float>(a_edit.max),
					a_spec.look.scale, a_spec.look.format, modified, true, isLog);
				if (st.changed)
					a_value = static_cast<T>(fv);
			} else if constexpr (std::unsigned_integral<T>) {
				std::uint32_t uv = static_cast<std::uint32_t>(a_value);
				st = native::DrawUIntField(
					id.c_str(), a_spec.look.label, a_spec.look.help, uv,
					static_cast<std::uint32_t>(a_edit.min), static_cast<std::uint32_t>(a_edit.max),
					a_spec.look.format, modified, true);
				if (st.changed)
					a_value = static_cast<T>(uv);
			} else if constexpr (std::signed_integral<T>) {
				int iv = static_cast<int>(a_value);
				st = native::DrawIntField(
					id.c_str(), a_spec.look.label, a_spec.look.help, iv,
					static_cast<int>(a_edit.min), static_cast<int>(a_edit.max),
					a_spec.look.format, modified, true);
				if (st.changed)
					a_value = static_cast<T>(iv);
			} else if constexpr (std::same_as<T, std::string>) {
				st = native::DrawStringField(id.c_str(), a_spec.look.label, a_spec.look.help, a_value, modified, true);
			} else if constexpr (std::same_as<T, settings::StringList>) {
				st = native::DrawStringListField(id.c_str(), a_spec.look.label, a_spec.look.help, a_value, modified, true);
			} else if constexpr (detail::kIsFloatArray<T>) {
				const bool isOklch = a_spec.id.starts_with("Oklch");
				constexpr const char* rgbaSuffixes[]{ "R", "G", "B", "A" };
				constexpr const char* oklchSuffixes[]{ "Hue", "Vibrance", "Luma" };
				constexpr float oklchMins[]{ -1.0f, 0.0f, -0.5f };
				constexpr float oklchMaxs[]{ 1.0f, 2.0f, 0.5f };
				const bool hasValidRange = std::isfinite(a_edit.min[0]) && std::isfinite(a_edit.max[0]) &&
				                           (a_edit.max[0] > a_edit.min[0]) && ((a_edit.max[0] - a_edit.min[0]) < 1000.0f);
				const float defaultMin = hasValidRange ? a_edit.min[0] : 0.0f;
				const float defaultMax = hasValidRange ? a_edit.max[0] : 2.0f;
				for (std::size_t i = 0; i < a_value.size(); ++i) {
					const char* suffix = (isOklch && i < 3) ? oklchSuffixes[i] : rgbaSuffixes[i];
					const float lo = (isOklch && i < 3) ? oklchMins[i] : defaultMin;
					const float hi = (isOklch && i < 3) ? oklchMaxs[i] : defaultMax;
					const std::string cid = id + "_" + suffix;
					const std::string clabel = std::string(a_spec.look.label) + " " + suffix;
					float fv = a_value[i];
					const auto cst = native::DrawFloatField(
						cid.c_str(), clabel, a_spec.look.help, fv,
						lo, hi, 1.0f, "%.3f", a_value[i] != a_default[i], true, false);
					if (cst.changed) {
						a_value[i] = fv;
						st.changed = true;
					}
					if (cst.resetPressed) {
						a_value[i] = a_default[i];
						st.changed = st.completed = true;
					}
					st.completed |= cst.completed;
				}
			}
			if (st.resetPressed) {
				a_value = a_default;
				return { true, true };
			}
			return { st.changed, st.completed };
		}
		return DrawField(
			a_spec, a_value != a_default,
			[&](const char* a_label) { return EditControl(a_label, a_spec, a_value, a_edit); },
			[&] { a_value = a_default; });
	}

	// The dropdown control for a field body; the value picked this frame, if any.
	template <class T>
	std::optional<T> DrawPick(std::string_view a_id, const T& a_current,
		std::span<const dmui::ChoiceOption<std::type_identity_t<T>>> a_options)
	{
		const auto pick = dmui::DrawChoice<T>(a_id, a_current, a_options);
		return pick.changed ? pick.selected : std::nullopt;
	}

	// A dropdown field row; a_options may disable entries.
	template <class T>
	EditResult EditChoice(const FieldSpec& a_spec, T& a_value, const T& a_default,
		std::span<const dmui::ChoiceOption<std::type_identity_t<T>>> a_options)
	{
		if (native::IsDrawing()) {
			std::vector<const char*> labels;
			labels.reserve(a_options.size());
			int selected = 0;
			for (std::size_t i = 0; i < a_options.size(); ++i) {
				labels.push_back(a_options[i].label.c_str());
				if (a_options[i].value == a_value)
					selected = static_cast<int>(i);
			}
			const std::string id = "##nc_" + std::string(a_spec.id);
			const auto st = native::DrawChoiceField(
				id.c_str(), a_spec.look.label, a_spec.look.help,
				labels, selected, a_value != a_default, true);
			if (st.resetPressed) {
				a_value = a_default;
				return { true, true };
			}
			if (st.changed && selected >= 0 && static_cast<std::size_t>(selected) < a_options.size()) {
				a_value = a_options[static_cast<std::size_t>(selected)].value;
				return { true, true };
			}
			return {};
		}
		return DrawField(
			a_spec, a_value != a_default,
			[&](const char*) {
				EditResult result;
				if (const auto pick = DrawPick<T>(a_spec.id, a_value, a_options)) {
					a_value = *pick;
					result.changed = result.completed = true;
				}
				return result;
			},
			[&] { a_value = a_default; });
	}

	// A dropdown field row without a Reset; the value picked this frame, if any.
	template <class T>
	std::optional<T> PickChoice(const FieldSpec& a_spec, const T& a_current,
		std::span<const dmui::ChoiceOption<std::type_identity_t<T>>> a_options)
	{
		if (native::IsDrawing()) {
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
			if (st.changed && selected >= 0 && static_cast<std::size_t>(selected) < a_options.size())
				return a_options[static_cast<std::size_t>(selected)].value;
			return std::nullopt;
		}
		std::optional<T> picked;
		DrawActionField(a_spec, [&](const char*) {
			picked = DrawPick<T>(a_spec.id, a_current, a_options);
			return EditResult{};
		});
		return picked;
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
		return { .id = a_field.key, .look = look, .restart = a_field.description };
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
		std::span<const dmui::ChoiceOption<typename Field::ValueType>> a_options, const FieldOptions& a_dropdown)
	{
		return EditChoice(SpecFor(a_field, a_dropdown), a_settings.*a_field.member, a_defaults.*a_field.member, a_options);
	}

	// A choice field's own choices as a dropdown row.
	template <class Field, class Settings>
		requires requires(const Field& a_field) { a_field.member; a_field.help; a_field.choices; }
	EditResult EditChoice(const Field& a_field, Settings& a_settings, const Settings& a_defaults, const FieldOptions& a_dropdown)
	{
		using Value = typename Field::ValueType;
		std::vector<dmui::ChoiceOption<Value>> options;
		for (const auto& choice : a_field.choices)
			options.push_back({ choice.value, std::string(choice.text), std::string(choice.text), true });
		return EditChoice(a_field, a_settings, a_defaults, std::span<const dmui::ChoiceOption<Value>>{ options }, a_dropdown);
	}
}
