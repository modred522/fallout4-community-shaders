#include "UI/NativeWidgetsBridge.h"

#include "UI/NativeI18n.h"
#include "UI/SearchText.h"
#include "UI/Widgets.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <optional>
#include <unordered_map>
#include <utility>

namespace cs::ui::native
{
	namespace
	{
		struct OpenSection
		{
			std::string id;
			std::string title;
			// kMatches: the module's and the section's folded names.
			std::string context;
			// kMatches: the search named the section itself, so all of its rows show.
			bool whole = false;
			bool headed = false;
		};

		struct State
		{
			bool drawing = false;
			PassSpec spec;
			std::vector<OpenSection> sections;
			bool looseHeaded = false;
			// kPage: whether the block has drawn anything yet.
			bool started = false;
		};
		thread_local State g_state;

		struct Jump
		{
			std::string feature;
			std::string section;
		};
		Jump g_jump;

		// The section a jump just reached; its heading glows briefly.
		struct Arrival
		{
			Jump at;
			double time = -10.0;
		};
		Arrival g_arrival;

		[[nodiscard]] bool Chinese() noexcept { return widgets::GetFrameContext().isChinese; }

		[[nodiscard]] bool Contains(std::span<const std::string_view> a_list, std::string_view a_item) noexcept
		{
			return std::ranges::find(a_list, a_item) != a_list.end();
		}

		// Draws the heading above the first row of a group in the search results or the changed list.
		void Head()
		{
			auto& headed = g_state.sections.empty() ? g_state.looseHeaded : g_state.sections.back().headed;
			if (std::exchange(headed, true) || !g_state.spec.heading)
				return;
			if (g_state.sections.empty())
				g_state.spec.heading({}, {});
			else
				g_state.spec.heading(g_state.sections.back().id, g_state.sections.back().title);
		}

		// What the search looks through for one row, in both languages.
		[[nodiscard]] const std::string& RowKeywords(const char* a_id, std::string_view a_label, std::string_view a_help, std::span<const char* const> a_options)
		{
			static std::unordered_map<std::string, std::string> cache;
			std::string key = std::string(g_state.spec.feature) + a_id;
			if (const auto found = cache.find(key); found != cache.end())
				return found->second;
			std::string text(native_i18n::FieldKey(a_id));
			std::ranges::transform(text, text.begin(), [](char a_char) { return a_char >= 'A' && a_char <= 'Z' ? static_cast<char>(a_char + 32) : a_char; });
			for (const bool zh : { true, false }) {
				text += '\n' + search::Fold(CleanShortLabel(native_i18n::ResolveField(g_state.spec.feature, a_id, a_label, a_help, zh).label));
				for (const char* option : a_options)
					text += '\n' + search::Fold(native_i18n::ResolveChoice(option ? option : "", zh));
			}
			return cache.emplace(std::move(key), std::move(text)).first->second;
		}

		// Whether the pass shows a row.
		[[nodiscard]] bool ShowRow(const char* a_id, std::string_view a_label, std::string_view a_help, bool a_modified, std::span<const char* const> a_options = {})
		{
			const auto& spec = g_state.spec;
			switch (spec.pass) {
			case Pass::kPage:
				if ((g_state.sections.empty() && !spec.home) || Contains(spec.hidden, native_i18n::FieldKey(a_id)))
					return false;
				break;
			case Pass::kPicked:
				if (!Contains(spec.picked, native_i18n::FieldKey(a_id)))
					return false;
				break;
			case Pass::kCount:
				if (a_modified && spec.rows)
					++*spec.rows;
				return false;
			case Pass::kChanged:
				if (!a_modified)
					return false;
				Head();
				break;
			case Pass::kMatches:
				if (!spec.query || (!(!g_state.sections.empty() && g_state.sections.back().whole) &&
									   !spec.query->Matches(RowKeywords(a_id, a_label, a_help, a_options), g_state.sections.empty() ? spec.context : std::string_view{ g_state.sections.back().context })))
					return false;
				Head();
				break;
			}
			if (spec.rows)
				++*spec.rows;
			g_state.started = true;
			return true;
		}

		// Notes and buttons belong to the page alone.
		[[nodiscard]] bool OnPage() noexcept
		{
			return g_state.drawing && g_state.spec.pass == Pass::kPage && (g_state.spec.home || !g_state.sections.empty());
		}

		[[nodiscard]] native_i18n::ResolvedText Resolve(const char* a_id, std::string_view a_label, std::string_view a_help)
		{
			auto resolved = native_i18n::ResolveField(g_state.spec.feature, a_id, a_label, a_help, Chinese());
			resolved.label = CleanShortLabel(resolved.label);
			if (resolved.tip.empty() && a_label.contains('('))
				resolved.tip = std::string(a_label);
			return resolved;
		}

		// The shortest form of a number at the precision its row shows.
		[[nodiscard]] std::string Number(float a_value, const char* a_format)
		{
			int digits = 2;
			if (const char* point = a_format ? std::strchr(a_format, '.') : nullptr; point && point[1] >= '0' && point[1] <= '9')
				digits = point[1] - '0';
			auto text = std::format("{:.{}f}", a_value, digits);
			if (text.contains('.')) {
				while (text.back() == '0')
					text.pop_back();
				if (text.back() == '.')
					text.pop_back();
			}
			return text == "-0" ? "0" : text;
		}

		[[nodiscard]] std::string Meta(std::string a_default, std::string a_range, bool a_nextLaunch)
		{
			std::string text;
			const auto add = [&](std::string_view a_part) {
				if (!text.empty())
					text += "  ·  ";
				text += a_part;
			};
			if (!a_default.empty())
				add(Chinese() ? "默认 " + a_default : "Default " + a_default);
			if (!a_range.empty())
				add(Chinese() ? "范围 " + a_range : "Range " + a_range);
			if (a_nextLaunch)
				add(Chinese() ? "重启游戏后生效" : "Applies after a restart");
			return text;
		}

		// A number's format with its unit as the panel writes it.
		[[nodiscard]] const char* UnitFormat(const char* a_format)
		{
			struct Unit
			{
				std::string_view raw, en, zh;
			};
			static constexpr std::array kUnits{ Unit{ " deg", "°", "°" }, Unit{ " seconds", " s", " 秒" }, Unit{ " units", " units", " 单位" }, Unit{ " h", " h", " 小时" }, Unit{ " nits", " nits", " 尼特" } };
			if (!a_format)
				return nullptr;
			const std::string_view format(a_format);
			const auto unit = std::ranges::find_if(kUnits, [&](const Unit& a_unit) { return format.ends_with(a_unit.raw); });
			if (unit == kUnits.end())
				return a_format;
			static std::unordered_map<std::string, std::string> cache;
			auto text = std::string(format.substr(0, format.size() - unit->raw.size())) + std::string(Chinese() ? unit->zh : unit->en);
			auto key = text;
			return cache.try_emplace(std::move(key), std::move(text)).first->second.c_str();
		}

		[[nodiscard]] FieldState Outcome(const widgets::RowOutcome& a_row) noexcept { return { a_row.changed, a_row.completed, a_row.reset }; }

		// Options already in the interface language.
		[[nodiscard]] FieldState Choose(const char* a_id, const native_i18n::ResolvedText& a_text, std::span<const char* const> a_options, int& a_selected, int a_default, bool a_modified, bool a_hasReset, bool a_nextLaunch)
		{
			const auto meta = Meta(a_default >= 0 && a_default < static_cast<int>(a_options.size()) ? a_options[static_cast<std::size_t>(a_default)] : "", {}, a_nextLaunch);
			return Outcome(widgets::ChoiceRow({ a_id, a_text.label, a_text.tip, meta, a_modified, a_hasReset }, a_options, a_selected));
		}

		// Enters a section; true when the caller draws its rows.
		[[nodiscard]] bool Enter(const char* a_id, const char* a_title, std::optional<bool> a_collapsible)
		{
			const std::string_view id = a_id ? a_id : "";
			const std::string_view raw = a_title ? a_title : "";
			const auto& spec = g_state.spec;
			const bool nested = !g_state.sections.empty();
			OpenSection section{ .id = std::string(id), .title = CleanShortLabel(native_i18n::ResolveSection(id, raw, Chinese())) };
			if (spec.pass == Pass::kMatches) {
				const auto& zh = search::Fold(native_i18n::ResolveSection(id, raw, true));
				const auto& en = search::Fold(native_i18n::ResolveSection(id, raw, false));
				section.context = std::string(spec.context) + '\n' + zh + '\n' + en;
				section.whole = spec.query && spec.query->Matches(zh + '\n' + en, spec.context);
				g_state.sections.push_back(std::move(section));
				return true;
			}
			if (spec.pass != Pass::kPage) {
				g_state.sections.push_back(std::move(section));
				return true;
			}

			const bool shown = nested || Contains(spec.sections, id) != spec.home;
			if (!shown) {
				g_state.sections.push_back(std::move(section));
				return false;
			}
			const bool reached = g_jump.section == id && g_jump.feature == spec.feature && !id.empty();
			if (reached && a_collapsible)
				widgets::OpenSection(a_id);
			bool open = true;
			const bool repeats = !std::exchange(g_state.started, true) && search::Overlap(section.title, spec.name);
			if (a_collapsible)
				open = widgets::CollapsibleSection(a_id, section.title.c_str(), *a_collapsible || spec.expanded);
			else if (repeats)
				ImGui::Dummy(ImVec2(0.0f, 4.0f * widgets::GetFrameContext().metrics.scale));
			else
				widgets::SectionHeader(section.title.c_str());
			if (reached) {
				ImGui::SetScrollHereY(0.04f);
				g_arrival = { std::exchange(g_jump, {}), ImGui::GetTime() };
			}
			if (const auto age = ImGui::GetTime() - g_arrival.time; age < 1.6 && g_arrival.at.section == id && g_arrival.at.feature == spec.feature) {
				const float gutter = widgets::GetFrameContext().metrics.Gutter();
				const ImVec2 lo = ImGui::GetItemRectMin();
				const ImVec2 hi = ImGui::GetItemRectMax();
				widgets::Ray(ImGui::GetWindowDrawList(), ImVec2(lo.x - gutter, lo.y), ImVec2(hi.x + gutter * 0.6f, hi.y), theme::Palette::Amber, 0.34f * static_cast<float>(1.0 - age / 1.6));
			}
			g_state.sections.push_back(std::move(section));
			return open;
		}
	}

	struct DrawScope::Saved
	{
		State state;
	};

	DrawScope::DrawScope() :
		DrawScope(PassSpec{})
	{}

	DrawScope::DrawScope(const PassSpec& a_spec) :
		_saved(new Saved{ std::exchange(g_state, State{ .drawing = true, .spec = a_spec }) })
	{}

	DrawScope::~DrawScope()
	{
		g_state = std::move(_saved->state);
		delete _saved;
	}

	bool IsDrawing() noexcept { return g_state.drawing; }

	void JumpTo(std::string_view a_feature, std::string_view a_sectionId)
	{
		g_jump = { std::string(a_feature), std::string(a_sectionId) };
	}

	DisabledScope::DisabledScope(bool a_disabled) noexcept :
		_active(a_disabled && g_state.drawing && g_state.spec.pass != Pass::kCount)
	{
		if (_active)
			ImGui::BeginDisabled(true);
	}

	DisabledScope::~DisabledScope() noexcept
	{
		if (_active)
			ImGui::EndDisabled();
	}

	std::string CleanShortLabel(std::string_view a_raw) noexcept
	{
		std::string text(a_raw);
		for (const std::string_view open : { " (", "(", "（" })
			if (const auto at = text.find(open); at != std::string::npos && at >= 4)
				text.resize(at);
		while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == ':'))
			text.pop_back();
		return text.empty() ? std::string(a_raw) : text;
	}

	bool BeginSection(const char* a_id, const char* a_title) noexcept { return Enter(a_id, a_title, std::nullopt); }

	bool BeginCollapsibleSection(const char* a_id, const char* a_title, bool a_defaultOpen) noexcept { return Enter(a_id, a_title, a_defaultOpen); }

	void EndSection() noexcept
	{
		if (!g_state.sections.empty())
			g_state.sections.pop_back();
	}

	void DrawTooltip(const char* a_text) noexcept
	{
		if (a_text && *a_text && OnPage())
			widgets::DescribeItem({}, native_i18n::ResolveMisc(a_text, Chinese()));
	}

	void DrawNote(std::string_view a_text, bool a_warn) noexcept
	{
		if (!a_text.empty() && OnPage())
			widgets::Note(native_i18n::ResolveMisc(a_text, Chinese()), a_warn);
	}

	bool DrawActionButton(const char* a_id, std::string_view a_label, std::string_view a_help, bool a_disabled) noexcept
	{
		if (g_state.spec.pass == Pass::kPage ? !OnPage() : g_state.spec.pass != Pass::kMatches || !ShowRow(a_id, a_label, a_help, false))
			return false;
		const auto& ctx = widgets::GetFrameContext();
		const auto& m = ctx.metrics;
		const auto label = native_i18n::ResolveMisc(a_label, ctx.isChinese);
		const DisabledScope disabled(a_disabled);
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		const float width = ImGui::GetContentRegionAvail().x;
		// Lines up with the controls of the rows around it.
		ImGui::SetCursorScreenPos(ImVec2(origin.x + m.LabelColumn(), origin.y + 7.0f * m.scale));
		const bool clicked = widgets::Button(a_id, label, false, ImVec2(width - m.LabelColumn(), 30.0f * m.scale));
		if (!a_help.empty())
			widgets::DescribeItem(label, native_i18n::ResolveMisc(a_help, ctx.isChinese));
		ImGui::SetCursorScreenPos(origin);
		ImGui::Dummy(ImVec2(width, 44.0f * m.scale));
		return clicked && !a_disabled;
	}

	FieldState DrawBoolField(const char* a_id, std::string_view a_label, std::string_view a_help, bool& a_value, bool a_default, bool a_hasReset, bool a_nextLaunch) noexcept
	{
		const bool modified = a_hasReset && a_value != a_default;
		if (!ShowRow(a_id, a_label, a_help, modified))
			return {};
		const auto text = Resolve(a_id, a_label, a_help);
		const auto meta = Meta(!a_hasReset ? "" : a_default ? (Chinese() ? "开启" : "on") :
															  (Chinese() ? "关闭" : "off"),
			{}, a_nextLaunch);
		return Outcome(widgets::ToggleRow({ a_id, text.label, text.tip, meta, modified, a_hasReset }, a_value));
	}

	FieldState DrawFloatField(const char* a_id, std::string_view a_label, std::string_view a_help, float& a_value, float a_default, float a_min, float a_max, float a_scale, const char* a_format, bool a_hasReset, bool a_logarithmic, bool a_nextLaunch) noexcept
	{
		const bool modified = a_hasReset && a_value != a_default;
		if (!ShowRow(a_id, a_label, a_help, modified))
			return {};
		const auto text = Resolve(a_id, a_label, a_help);
		const float scale = a_scale > 0.0f ? a_scale : 1.0f;
		const char* format = a_format ? UnitFormat(a_format) : "%.2f";
		float shown = a_value * scale;
		const widgets::SliderSpec spec{
			.min = a_min * scale,
			.max = a_max * scale,
			.format = format,
			.defaultValue = a_hasReset ? a_default * scale : std::numeric_limits<float>::quiet_NaN(),
			.logarithmic = a_logarithmic,
		};
		const auto meta = Meta(a_hasReset ? Number(spec.defaultValue, format) : "", Number(spec.min, format) + " – " + Number(spec.max, format), a_nextLaunch);
		const auto row = widgets::SliderRow({ a_id, text.label, text.tip, meta, modified, a_hasReset }, shown, spec);
		if (row.changed)
			a_value = shown == spec.defaultValue ? a_default : shown / scale;
		return Outcome(row);
	}

	FieldState DrawIntField(const char* a_id, std::string_view a_label, std::string_view a_help, int& a_value, int a_default, int a_min, int a_max, const char* a_format, bool a_hasReset, bool a_nextLaunch) noexcept
	{
		const bool modified = a_hasReset && a_value != a_default;
		const auto names = native_i18n::NumberNames(g_state.spec.feature, a_id, Chinese());
		if (!names.empty() && a_max - a_min + 1 == static_cast<int>(names.size())) {
			if (!ShowRow(a_id, a_label, a_help, modified, names))
				return {};
			int selected = a_value - a_min;
			const auto state = Choose(a_id, Resolve(a_id, a_label, a_help), names, selected, a_default - a_min, modified, a_hasReset, a_nextLaunch);
			if (state.changed)
				a_value = selected + a_min;
			return state;
		}
		if (a_min == 0 && a_max == 1) {
			bool on = a_value != 0;
			const auto state = DrawBoolField(a_id, a_label, a_help, on, a_default != 0, a_hasReset, a_nextLaunch);
			if (state.changed)
				a_value = on ? 1 : 0;
			return state;
		}
		if (!ShowRow(a_id, a_label, a_help, modified))
			return {};
		const auto text = Resolve(a_id, a_label, a_help);
		float shown = static_cast<float>(a_value);
		const widgets::SliderSpec spec{
			.min = static_cast<float>(a_min),
			.max = static_cast<float>(a_max),
			.format = a_format ? UnitFormat(a_format) : "%d",
			.defaultValue = a_hasReset ? static_cast<float>(a_default) : std::numeric_limits<float>::quiet_NaN(),
			.integer = true,
		};
		const auto meta = Meta(a_hasReset ? std::to_string(a_default) : "", std::format("{} – {}", a_min, a_max), a_nextLaunch);
		const auto row = widgets::SliderRow({ a_id, text.label, text.tip, meta, modified, a_hasReset }, shown, spec);
		if (row.changed)
			a_value = static_cast<int>(std::lround(shown));
		return Outcome(row);
	}

	FieldState DrawChannelField(const char* a_id, std::string_view a_label, std::string_view a_help, std::span<float> a_values, std::span<const float> a_defaults, std::span<const Channel> a_channels, const char* a_format, bool a_swatch, bool a_nextLaunch) noexcept
	{
		const bool modified = !std::ranges::equal(a_values, a_defaults);
		if (!ShowRow(a_id, a_label, a_help, modified))
			return {};
		const bool zh = Chinese();
		const auto text = Resolve(a_id, a_label, a_help);
		std::array<widgets::ChannelSpec, 4> channels{};
		std::string defaults;
		const auto count = (std::min)({ a_values.size(), a_defaults.size(), a_channels.size(), channels.size() });
		for (std::size_t i = 0; i < count; ++i) {
			channels[i] = { zh ? a_channels[i].nameZh : a_channels[i].nameEn, a_channels[i].min, a_channels[i].max, a_defaults[i] };
			defaults += (i ? " / " : "") + Number(a_defaults[i], a_format);
		}
		const auto meta = Meta(defaults, Number(channels[0].min, a_format) + " – " + Number(channels[0].max, a_format), a_nextLaunch);
		return Outcome(widgets::ChannelRow({ a_id, text.label, text.tip, meta, modified, true }, a_values.first(count), std::span(channels).first(count), a_format, a_swatch));
	}

	FieldState DrawStringField(const char* a_id, std::string_view a_label, std::string_view a_help, std::string& a_value, bool a_modified, bool a_hasReset) noexcept
	{
		if (!ShowRow(a_id, a_label, a_help, a_modified && a_hasReset))
			return {};
		const auto text = Resolve(a_id, a_label, a_help);
		return Outcome(widgets::TextRow({ a_id, text.label, text.tip, {}, a_modified && a_hasReset, a_hasReset }, a_value));
	}

	FieldState DrawStringListField(const char* a_id, std::string_view a_label, std::string_view a_help, std::vector<std::string>& a_value, bool a_modified, bool a_hasReset) noexcept
	{
		if (!ShowRow(a_id, a_label, a_help, a_modified && a_hasReset))
			return {};
		const auto& ctx = widgets::GetFrameContext();
		const float s = ctx.metrics.scale;
		const bool zh = ctx.isChinese;
		const auto text = Resolve(a_id, a_label, a_help);
		static std::unordered_map<std::string, std::string> pending;
		auto& entry = pending[a_id];
		FieldState out{};

		ImGui::PushID(a_id);
		auto row = widgets::TextRow({ "##entry", text.label, text.tip, zh ? "输入 Editor ID 后点添加" : "Enter an Editor ID, then add it", a_modified && a_hasReset, a_hasReset }, entry);
		out.resetPressed = row.reset;
		const float left = ctx.metrics.LabelColumn();
		const auto indent = [&] { ImGui::SetCursorPosX(ImGui::GetCursorPosX() + left); };
		ImGui::Dummy(ImVec2(0.0f, 7.0f * s));
		indent();
		if (widgets::Button("##add", zh ? "添加" : "Add", false, ImVec2(96.0f * s, 30.0f * s)) && !entry.empty()) {
			a_value.push_back(std::exchange(entry, {}));
			out.changed = out.completed = true;
		}
		ImGui::Dummy(ImVec2(0.0f, 4.0f * s));
		if (a_value.empty()) {
			indent();
			widgets::Note(zh ? "列表为空。" : "The list is empty.");
		}
		for (std::size_t i = 0; i < a_value.size(); ++i) {
			ImGui::PushID(static_cast<int>(i));
			indent();
			const auto label = std::format("{}   ×", a_value[i]);
			if (widgets::Link("##remove", label)) {
				a_value.erase(a_value.begin() + static_cast<std::ptrdiff_t>(i));
				out.changed = out.completed = true;
				ImGui::PopID();
				break;
			}
			widgets::DescribeItem(text.label, zh ? "点击移除这一项。" : "Click to remove this entry.");
			ImGui::PopID();
		}
		ImGui::PopID();
		return out;
	}

	FieldState DrawChoiceField(const char* a_id, std::string_view a_label, std::string_view a_help, std::span<const char* const> a_options, int& a_selected, bool a_modified, bool a_hasReset, int a_default, bool a_nextLaunch) noexcept
	{
		const bool modified = a_modified && a_hasReset;
		if (!ShowRow(a_id, a_label, a_help, modified, a_options))
			return {};
		std::vector<std::string> translated;
		translated.reserve(a_options.size());
		for (const char* option : a_options)
			translated.push_back(native_i18n::ResolveChoice(option ? option : "", Chinese()));
		std::vector<const char*> options;
		options.reserve(translated.size());
		for (const auto& option : translated)
			options.push_back(option.c_str());
		return Choose(a_id, Resolve(a_id, a_label, a_help), options, a_selected, a_default, modified, a_hasReset, a_nextLaunch);
	}
}
