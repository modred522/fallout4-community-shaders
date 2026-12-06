#include "WeatherOverrideEditor.h"
#include "WeatherPage.h"

#include "Feature.h"
#include "Host/HostClient.h"
#include "Menu/Menu.h"
#include "Menu/Section.h"
#include "Menu/SettingWidgets.h"
#include "World/EditorIDs.h"
#include "World/Weather.h"
#include "World/Weather/Core.h"
#include "World/WeatherProfiles.h"

#include "RE/T/TESWeather.h"

#include <DearModdingUI/UI.h>
#include <DearModdingUI/UI/Colors.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <functional>
#include <variant>
#include <vector>

namespace cs::weather_page
{
	namespace
	{
		template <class T>
		settings::Range<T> EditRange(const settings::FieldView& a_field)
		{
			const auto& min = a_field.editMinimum ? a_field.editMinimum : a_field.minimum;
			const auto& max = a_field.editMaximum ? a_field.editMaximum : a_field.maximum;
			settings::Range<T> range;
			if (min && std::holds_alternative<T>(*min))
				range.min = std::get<T>(*min);
			if (max && std::holds_alternative<T>(*max))
				range.max = std::get<T>(*max);
			return range;
		}

		// The variable's control; returns the edit and the possibly changed value.
		ui::EditResult EditValue(const settings::FieldView& a_field, settings::Value& a_value)
		{
			const ui::FieldSpec spec{ a_field.key };
			const std::string hidden = "##" + a_field.key;
			return std::visit([&](auto& a_v) -> ui::EditResult {
				using T = std::remove_cvref_t<decltype(a_v)>;
				if constexpr (std::same_as<T, std::string>) {
					// A choice field (a genus): its options in a dropdown.
					if (a_field.choices.empty()) {
						dmui::ui::TextDisabled("Not editable here");
						return {};
					}
					ui::EditResult result;
					dmui::ui::SetNextItemWidth(dmui::ui::GetContentRegionAvail().x);
					if (dmui::ui::BeginCombo(hidden.c_str(), a_v.c_str())) {
						for (const auto& choice : a_field.choices) {
							if (dmui::ui::Selectable(choice.c_str(), choice == a_v) && choice != a_v) {
								a_v = choice;
								result.changed = result.completed = true;
							}
						}
						dmui::ui::EndCombo();
					}
					return result;
				} else if constexpr (std::same_as<T, settings::Float2> || std::same_as<T, settings::StringList>) {
					dmui::ui::TextDisabled("Not editable here");
					return {};
				} else if constexpr (std::same_as<T, settings::Float3> || std::same_as<T, settings::Color4>) {
					return ui::EditControl(hidden.c_str(), spec, a_v, settings::Range<T>{});
				} else {
					return ui::EditControl(hidden.c_str(), spec, a_v, EditRange<T>(a_field));
				}
			},
				a_value);
		}

		settings::Value BaseValue(const settings::FieldView& a_field, const toml::table& a_base)
		{
			if (const auto* node = a_base.get(a_field.key)) {
				if (auto value = a_field.read(*node))
					return *value;
			}
			return a_field.defaultValue;
		}

		std::string Label(const settings::FieldView& a_variable)
		{
			return a_variable.description.empty() ? a_variable.key : a_variable.description;
		}

		// The page's groups (weather framework W3.7, weather::VariableKind): the physical model's parameters, the art on top
		// of it, and the old paths the physical sky's model chain replaces.
		constexpr std::array kKinds{ weather::VariableKind::kPhysical, weather::VariableKind::kArt, weather::VariableKind::kOldPath };

		const char* KindTitle(weather::VariableKind a_kind)
		{
			switch (a_kind) {
			case weather::VariableKind::kArt:
				return "Art parameters";
			case weather::VariableKind::kOldPath:
				return "Old paths";
			default:
				return "Physical parameters";
			}
		}

		const char* KindHelp(weather::VariableKind a_kind)
		{
			switch (a_kind) {
			case weather::VariableKind::kArt:
				return "Named art parameters, each acting in one place (a scale, a colour, the game's own look); at their defaults they change nothing";
			case weather::VariableKind::kOldPath:
				return "What the physical sky's model chain replaces (cloud deck, fog, ground sun and ambient from the model); removed when its defaults change";
			default:
				return "The physical model's parameters: the sky's clouds and air in the weather description, and the renderers' own models";
			}
		}

		bool MatchesSearch(std::string_view a_text, std::string_view a_search)
		{
			const auto lower = [](char a_c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(a_c))); };
			return a_search.empty() || std::ranges::search(a_text, a_search, {}, lower, lower).begin() != a_text.end();
		}

		const weather::Origin* FindOrigin(const std::vector<weather::Origin>& a_origins, std::string_view a_key)
		{
			const auto found = std::ranges::find(a_origins, a_key, &weather::Origin::key);
			return found != a_origins.end() ? &*found : nullptr;
		}

		// Where a value comes from, as seen from a_identity (the weather or "@template" shown); a_none names the source's own
		// value, where no level sets it.
		std::string DescribeOrigin(const weather::Origin* a_origin, std::string_view a_identity, std::string_view a_none = "the feature's setting")
		{
			if (!a_origin)
				return std::string(a_none);
			if (a_origin->pack == weather::kRecordOrigin)
				return "read from its record";
			const bool own = a_origin->identity == a_identity;
			if (a_origin->pack.empty())
				return own ? std::string("your override") : std::format("your override of {}", a_origin->identity);
			return own ? std::format("its entry in {}", a_origin->pack) : std::format("{} in {}", a_origin->identity, a_origin->pack);
		}

		// One source's side of the identity shown (the weather core's description, then each feature with a weather block):
		// its overridable settings, your overrides, and the values without them.
		struct FeatureView
		{
			std::string name;
			std::string display;
			// Writes the source's overrides to its table of the settings file.
			std::function<feature_config::WriteResult()> save;
			// A value no level sets: the feature's setting, or the description's default.
			std::string none = "the feature's setting";
			weather::Profiles* profiles = nullptr;
			settings::SchemaView variables;
			std::optional<toml::table> stored;
			toml::table base;
			// The top layer of each value the identity inherits (the packs, your overrides of its templates).
			std::vector<weather::Origin> origins;
		};
	}

	void WeatherOverrideEditor::Draw(const RE::TESWeather* a_weather)
	{
		const auto weatherKey = engine::WeatherKey(a_weather);
		if (weatherKey.empty()) {
			dmui::ui::TextDisabled("No weather selected, or the weather has no source plugin.");
			return;
		}
		// The weather or its template: the template's overrides reach every weather that uses it, below each weather's own.
		const auto traits = weather::TraitsOf(a_weather);
		const std::string templateName = traits ? traits->resolved.templateName : std::string{};
		std::size_t users = 0;
		for (const auto& [listed, name] : weather::GetCatalog()->Weathers())
			users += name == templateName;
		dmui::ui::Text("Weather: %s", engine::DescribeWeather(a_weather).c_str());
		dmui::ui::TextDisabled("%s", std::format("Template: {} ({}); {} weather(s) in the packs name it.", templateName.empty() ? std::string("none") : templateName,
										 traits && traits->resolved.templateOrigin == "flags" ? std::string("picked by the record's flags") : traits && traits->resolved.templateOrigin == "inferred" ? std::string("inferred from the record") :
																																																		"from " + (traits ? traits->resolved.templateOrigin : std::string{}),
										 users)
										 .c_str());
		if (templateName.empty())
			_editTemplate = false;
		{
			// FO4: DmUI has no RadioButton; a two-button toggle picks what is edited.
			const dmui::DisabledScope disabled{ templateName.empty() };
			const auto option = [this](const std::string& a_label, bool a_template) {
				const bool selected = _editTemplate == a_template;
				dmui::ui::PushStyleColor(dmui::ui::Color::kButton, dmui::ui::GetStyleColor(selected ? dmui::ui::Color::kButtonActive : dmui::ui::Color::kFrameBg));
				if (dmui::ui::Button(a_label.c_str()))
					_editTemplate = a_template;
				dmui::ui::PopStyleColor();
			};
			option("Edit this weather##weather-overrides-scope", false);
			dmui::ui::SameLine();
			option(std::format("Edit its template ({})##weather-overrides-scope", templateName), true);
		}
		const std::string key = _editTemplate ? "@" + templateName : weatherKey;
		const char* scope = _editTemplate ? "template" : "weather";
		dmui::ui::TextDisabled("%s", std::format("Your overrides of this {} apply outdoors, over the data packs, through the weather transition.", scope).c_str());
		if (!_error.empty())
			dmui::ui::TextColored(dmui::ui::GetThemeColor(&DMUI_ThemeColors::statusError), "%s", _error.c_str());

		std::vector<FeatureView> views;
		{
			// The weather core's description ([weather.description]): the clouds by slot and the authored sky.
			auto& block = weather::GetDescriptionBlock();
			FeatureView view{ .name = "WeatherDescription", .display = "Weather description", .save = [] { return weather::SaveDescription(); }, .none = "the default", .profiles = &block, .variables = block.Variables(), .stored = block.Get(key) };
			view.base = block.Base(key).value_or(settings::DefaultValues(view.variables));
			view.origins = block.Origins(key, key);
			views.push_back(std::move(view));
		}
		for (auto* feature : FeatureManager::Get().GetAll()) {
			auto* profiles = feature->GetWeatherProfiles();
			if (!profiles)
				continue;
			const std::string configKey(feature->GetConfigKey());
			FeatureView view{ .name = std::string(feature->GetName()), .display = std::string(feature->GetDisplayName()), .save = [configKey, profiles] { return weather::Save(configKey, *profiles); }, .profiles = profiles, .variables = profiles->Variables(), .stored = profiles->Get(key) };
			// A block on the weather core gives the values without this identity's overrides; otherwise the feature's settings.
			view.base = profiles->Base(key).value_or(FeatureManager::Get().SnapshotLiveSettings(*feature).value_or(toml::table{}));
			view.origins = profiles->Origins(key, key);
			views.push_back(std::move(view));
		}

		// Applies a feature's changed overrides live; writes them once an edit completes (a released slider completes on a
		// later frame than its last change).
		const auto commit = [&](FeatureView& a_view, const toml::table* a_profile, bool a_changed, bool a_completed) {
			const std::string& name = a_view.name;
			if (a_changed) {
				std::string error;
				if (!a_view.profiles->Set(key, a_profile, error)) {
					_error = std::format("{}: {}", a_view.display, error);
					return;
				}
				_error.clear();
				_unsaved.emplace(name);
			}
			if (!a_completed || !_unsaved.contains(name))
				return;
			if (const auto saved = a_view.save(); saved)
				_unsaved.erase(name);
			else
				Menu::ShowToast(saved.error, 6.0, DMUI_STATUS_SEVERITY_ERROR, a_view.display);
		};

		// Your overrides, per feature: each a row whose Reset removes it.
		std::size_t listed = 0;
		for (auto& view : views) {
			if (!view.stored)
				continue;
			++listed;
			auto profile = *view.stored;
			const auto id = std::format("weather-overrides-{}", view.name);
			const std::string& display = view.display;
			dmui::ui::Spacing();
			dmui::ui::TextColored(dmui::ui::GetThemeColor(&DMUI_ThemeColors::statusInfo), "%s", display.c_str());
			dmui::ui::SameLine();
			bool changed = false, completed = false, clear = false;
			bool enabled = profile[weather::kEnabledKey].value_or(false);
			if (dmui::ui::Checkbox(std::format("Apply##{}-enabled", id).c_str(), &enabled)) {
				profile.insert_or_assign(weather::kEnabledKey, enabled);
				changed = completed = true;
			}
			ui::Tooltip("Off keeps these overrides but shows the weather without them, to compare");
			dmui::ui::SameLine();
			if (dmui::ui::Button(std::format("Remove all##{}-clear", id).c_str()))
				clear = true;
			ui::Tooltip([&] { return std::format("Removes every override of this {} for {}", scope, display); });

			// Each row's note says what removing it goes back to.
			ui::FieldNotes notes;
			for (const auto& variable : view.variables) {
				if (profile.contains(variable.key))
					notes.emplace(id + "-" + variable.key, std::format("Without it: {} ({})", settings::FormatValue(BaseValue(variable, view.base)), DescribeOrigin(FindOrigin(view.origins, variable.key), key, view.none)));
			}
			const ui::FieldPage page{ {}, &notes };
			// By kind, each under its title where this source's overrides hold more than one.
			const auto kindOf = [&](const settings::FieldView& a_variable) { return view.profiles->KindOf(a_variable.key); };
			const auto kindsShown = std::ranges::count_if(kKinds, [&](weather::VariableKind a_kind) {
				return std::ranges::any_of(view.variables, [&](const settings::FieldView& a_variable) { return profile.contains(a_variable.key) && kindOf(a_variable) == a_kind; });
			});
			for (const auto kind : kKinds) {
				bool titled = false;
				for (const auto& variable : view.variables) {
					if (!profile.contains(variable.key) || kindOf(variable) != kind)
						continue;
					if (!titled && kindsShown > 1) {
						dmui::ui::TextDisabled("%s", KindTitle(kind));
						ui::Tooltip(KindHelp(kind));
						titled = true;
					}
					auto value = BaseValue(variable, view.base);
					if (auto parsed = variable.read(*profile.get(variable.key)))
						value = *parsed;
					bool removed = false;
					const auto edit = ui::DrawField(
						{ id + "-" + variable.key, { .label = Label(variable), .help = variable.help } }, true,
						[&](const char*) { return EditValue(variable, value); },
						[&] { removed = true; });
					if (removed) {
						profile.erase(variable.key);
						changed = completed = true;
						continue;
					}
					if (edit.changed) {
						settings::WriteValue(profile, variable.key, value);
						changed = true;
					}
					completed |= edit.completed;
				}
			}
			const bool none = std::ranges::none_of(view.variables, [&](const settings::FieldView& a_variable) { return profile.contains(a_variable.key); });
			if (none)
				dmui::ui::TextDisabled("No settings overridden.");
			// The last override removed: the identity leaves the file.
			if (changed && none)
				clear = true;
			commit(view, clear ? nullptr : &profile, changed || clear, completed || clear);
		}
		if (listed == 0)
			dmui::ui::TextDisabled("%s", std::format("No overrides of this {} yet.", scope).c_str());

		// Add override: a setting not overridden here yet, starting from its current value.
		dmui::ui::Spacing();
		dmui::ui::SetNextItemWidth(dmui::ui::GetContentRegionAvail().x * 0.55f);
		if (dmui::ui::BeginCombo("##weather-overrides-add", "Add override...")) {
			static_cast<void>(host::HostClient::Get().Client().DrawSearchInput("##weather-overrides-search", "Search", _search));
			dmui::ui::Separator();
			bool added = false;
			// By kind, each under its title.
			for (const auto kind : kKinds) {
				bool titled = false;
				for (auto& view : views) {
					const std::string& display = view.display;
					for (const auto& variable : view.variables) {
						if (added)
							break;
						if (view.profiles->KindOf(variable.key) != kind || (view.stored && view.stored->contains(variable.key)))
							continue;
						const auto label = std::format("{}: {}", display, Label(variable));
						if (!MatchesSearch(label, _search) && !MatchesSearch(variable.key, _search))
							continue;
						if (!titled) {
							dmui::ui::TextDisabled("%s", KindTitle(kind));
							ui::Tooltip(KindHelp(kind));
							titled = true;
						}
						if (dmui::ui::Selectable(std::format("{}##add-{}-{}", label, view.name, variable.key).c_str(), false)) {
							auto profile = view.stored.value_or(toml::table{ { weather::kEnabledKey, true } });
							settings::WriteValue(profile, variable.key, BaseValue(variable, view.base));
							commit(view, &profile, true, true);
							_search.clear();
							added = true;
							break;
						}
						ui::Tooltip([&] {
							return std::format("Now {} ({}){}{}", settings::FormatValue(BaseValue(variable, view.base)), DescribeOrigin(FindOrigin(view.origins, variable.key), key, view.none),
								variable.help.empty() ? "" : "\n\n", variable.help);
						});
					}
				}
			}
			dmui::ui::EndCombo();
		} else {
			_search.clear();
		}
		ui::Tooltip([&] { return std::format("Overrides one more setting for this {}, starting from its current value", scope); });

		// What the identity takes from the packs and your template overrides, read-only.
		std::size_t inherited = 0;
		for (const auto& view : views)
			inherited += view.origins.size();
		if (inherited == 0)
			return;
		const ui::Section section{ "weather-overrides-inherited", "Inherited values", ui::Collapsible{ .count = inherited, .framed = false } };
		if (!section)
			return;
		for (const auto& view : views) {
			for (const auto& origin : view.origins) {
				const auto variable = std::ranges::find(view.variables, origin.key, &settings::FieldView::key);
				dmui::ui::Text("- %s", std::format("{}: {} = {} ({})", view.display, variable != view.variables.end() ? Label(*variable) : origin.key, origin.value, DescribeOrigin(&origin, key)).c_str());
			}
		}
	}

	ui::FieldNotes OverrideNotes(Feature& a_feature)
	{
		ui::FieldNotes notes;
		const auto* profiles = a_feature.GetWeatherProfiles();
		if (!profiles)
			return notes;
		const auto moment = weather::Current();
		const auto traits = moment.interior ? weather::TraitsPtr{} : weather::TraitsOf(moment.current);
		if (!traits || traits->key.empty())
			return notes;
		const auto editorID = engine::GetEditorID(moment.current);
		const std::string name = editorID.empty() ? traits->key : std::string(editorID);
		for (const auto& origin : profiles->Origins(traits->key))
			notes.emplace(origin.key, std::format("Weather {}: {} ({})", name, origin.value, DescribeOrigin(&origin, traits->key)));
		return notes;
	}
}
