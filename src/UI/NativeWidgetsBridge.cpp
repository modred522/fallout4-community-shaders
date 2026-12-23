#include "UI/NativeWidgetsBridge.h"

#include "UI/NativeI18n.h"
#include "UI/Widgets.h"

#include <imgui.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace cs::ui::native
{
	namespace
	{
		thread_local bool g_isDrawingNative = false;

		[[nodiscard]] native_i18n::ResolvedText Resolve(
			const char* a_id,
			std::string_view a_rawLabel,
			std::string_view a_help) noexcept
		{
			const bool zh = widgets::GetFrameContext().isChinese;
			auto resolved = native_i18n::ResolveField(a_id ? std::string_view(a_id) : std::string_view{}, a_rawLabel, a_help, zh);
			resolved.label = CleanShortLabel(resolved.label);
			if (resolved.tip.empty()) {
				const auto paren = a_rawLabel.find('(');
				if (paren != std::string_view::npos)
					resolved.tip = std::string(a_rawLabel);
			}
			return resolved;
		}
	}

	bool IsDrawing() noexcept
	{
		return g_isDrawingNative;
	}

	DrawScope::DrawScope() noexcept :
		_prev(g_isDrawingNative)
	{
		g_isDrawingNative = true;
	}

	DrawScope::~DrawScope() noexcept
	{
		g_isDrawingNative = _prev;
	}

	DisabledScope::DisabledScope(bool a_disabled) noexcept :
		_active(a_disabled && g_isDrawingNative)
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
		// Trim verbose parenthetical hints like " (0 Perf / 1 High)" so rows stay crisp while full text lives in tooltip.
		std::string s(a_raw);
		const auto trimTrailing = [&](std::string_view a_open) {
			if (const auto pos = s.find(a_open); pos != std::string::npos && pos >= 4) {
				s.resize(pos);
			}
		};
		trimTrailing(" (");
		trimTrailing("(");
		trimTrailing("（");
		while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == ':'))
			s.pop_back();
		return s.empty() ? std::string(a_raw) : s;
	}

	void BeginSection(const char* a_id, const char* a_title) noexcept
	{
		const bool zh = widgets::GetFrameContext().isChinese;
		const std::string title = native_i18n::ResolveSection(
			a_id ? std::string_view(a_id) : std::string_view{},
			a_title ? std::string_view(a_title) : std::string_view{},
			zh);
		const std::string clean = CleanShortLabel(title);
		widgets::SectionLabel(clean.c_str());
	}

	bool BeginCollapsibleSection(const char* a_id, const char* a_title, bool a_defaultOpen) noexcept
	{
		const bool zh = widgets::GetFrameContext().isChinese;
		const std::string title = native_i18n::ResolveSection(
			a_id ? std::string_view(a_id) : std::string_view{},
			a_title ? std::string_view(a_title) : std::string_view{},
			zh);
		const std::string clean = CleanShortLabel(title);
		return widgets::CollapsibleSection(a_id, clean.c_str(), a_defaultOpen);
	}

	void DrawTooltip(const char* a_text) noexcept
	{
		if (!a_text || !*a_text)
			return;
		const bool zh = widgets::GetFrameContext().isChinese;
		const std::string tr = native_i18n::ResolveMisc(a_text, zh);
		widgets::HoverTip(tr.c_str());
	}

	void DrawNote(std::string_view a_text) noexcept
	{
		if (a_text.empty())
			return;
		const auto& ctx = widgets::GetFrameContext();
		const std::string tr = native_i18n::ResolveMisc(a_text, ctx.isChinese);
		ImGui::Dummy(ImVec2(0.0f, 4.0f * ctx.metrics.scale));
		ImGui::PushFont(ctx.regularFont, ctx.metrics.FontSmall());
		ImGui::PushStyleColor(ImGuiCol_Text, theme::Palette::TextMuted);
		ImGui::TextWrapped("%s", tr.c_str());
		ImGui::PopStyleColor();
		ImGui::PopFont();
		ImGui::Dummy(ImVec2(0.0f, 4.0f * ctx.metrics.scale));
	}

	bool DrawActionButton(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		bool a_disabled) noexcept
	{
		const auto& ctx = widgets::GetFrameContext();
		const std::string trLabel = native_i18n::ResolveMisc(a_label, ctx.isChinese);
		const std::string trHelp = a_help.empty() ? std::string{} : native_i18n::ResolveMisc(a_help, ctx.isChinese);
		DisabledScope dis(a_disabled);
		ImGui::Dummy(ImVec2(0.0f, 6.0f * ctx.metrics.scale));
		const bool clicked = widgets::GlassButton(
			a_id, trLabel.c_str(), false,
			ImVec2(ImGui::GetContentRegionAvail().x, 32.0f * ctx.metrics.scale));
		if (!trHelp.empty())
			widgets::HoverTip(trHelp.c_str());
		return clicked && !a_disabled;
	}

	FieldState DrawBoolField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		bool& a_value,
		bool a_modified,
		bool a_hasReset) noexcept
	{
		const auto text = Resolve(a_id, a_label, a_help);
		FieldState out{};
		bool rst = false;
		out.changed = widgets::ToggleRow(
			a_id, text.label.c_str(), a_value,
			text.tip.empty() ? nullptr : text.tip.c_str(),
			a_hasReset && a_modified,
			a_hasReset ? &rst : nullptr);
		out.completed = out.changed;
		out.resetPressed = rst;
		return out;
	}

	FieldState DrawFloatField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		float& a_value,
		float a_min,
		float a_max,
		float a_scale,
		const char* a_format,
		bool a_modified,
		bool a_hasReset,
		bool a_logarithmic) noexcept
	{
		const auto text = Resolve(a_id, a_label, a_help);
		const float sc = (a_scale > 0.0f) ? a_scale : 1.0f;
		float shown = a_value * sc;
		const float lo = a_min * sc;
		const float hi = a_max * sc;
		const auto res = widgets::SliderFloatRow(
			a_id, text.label.c_str(), shown, lo, hi,
			a_format ? a_format : "%.2f",
			text.tip.empty() ? nullptr : text.tip.c_str(),
			a_hasReset && a_modified,
			a_logarithmic);
		if (res.changed)
			a_value = shown / sc;
		return { res.changed, res.completed, res.resetPressed };
	}

	FieldState DrawIntField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		int& a_value,
		int a_min,
		int a_max,
		const char* a_format,
		bool a_modified,
		bool a_hasReset) noexcept
	{
		const auto text = Resolve(a_id, a_label, a_help);
		const auto res = widgets::SliderIntRow(
			a_id, text.label.c_str(), a_value, a_min, a_max,
			a_format ? a_format : "%d",
			text.tip.empty() ? nullptr : text.tip.c_str(),
			a_hasReset && a_modified);
		return { res.changed, res.completed, res.resetPressed };
	}

	FieldState DrawUIntField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		std::uint32_t& a_value,
		std::uint32_t a_min,
		std::uint32_t a_max,
		const char* a_format,
		bool a_modified,
		bool a_hasReset) noexcept
	{
		if (a_min == 0u && a_max == 1u) {
			bool flag = (a_value != 0u);
			auto st = DrawBoolField(a_id, a_label, a_help, flag, a_modified, a_hasReset);
			if (st.changed)
				a_value = flag ? 1u : 0u;
			return st;
		}
		int iv = static_cast<int>(a_value);
		auto st = DrawIntField(
			a_id, a_label, a_help, iv,
			static_cast<int>(a_min),
			static_cast<int>((std::min)(a_max, 1000000u)),
			a_format, a_modified, a_hasReset);
		if (st.changed)
			a_value = static_cast<std::uint32_t>((std::max)(iv, 0));
		return st;
	}

	FieldState DrawStringField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		std::string& a_value,
		bool a_modified,
		bool a_hasReset) noexcept
	{
		(void)a_modified;
		(void)a_hasReset;
		const auto& m = widgets::GetFrameContext().metrics;
		const auto text = Resolve(a_id, a_label, a_help);
		FieldState out{};

		ImGui::PushFont(widgets::GetFrameContext().regularFont, m.FontSmall());
		ImGui::TextColored(theme::Palette::TextSecondary, "%s", text.label.c_str());
		ImGui::PopFont();

		char buf[512]{};
		strncpy_s(buf, a_value.c_str(), _TRUNCATE);
		if (widgets::FramelessSearchInput(a_id, "", buf, sizeof(buf))) {
			a_value = buf;
			out.changed = true;
		}
		if (ImGui::IsItemDeactivatedAfterEdit())
			out.completed = true;
		widgets::HoverTip(text.tip.empty() ? nullptr : text.tip.c_str());
		return out;
	}

	FieldState DrawStringListField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		std::vector<std::string>& a_value,
		bool a_modified,
		bool a_hasReset) noexcept
	{
		(void)a_modified;
		(void)a_hasReset;
		const auto& ctx = widgets::GetFrameContext();
		const auto& m = ctx.metrics;
		const auto text = Resolve(a_id, a_label, a_help);
		FieldState out{};

		static std::unordered_map<std::string, std::string> pending;
		const std::string idStr(a_id ? a_id : "");

		ImGui::Dummy(ImVec2(0.0f, 4.0f * m.scale));
		ImGui::PushFont(ctx.regularFont, m.FontSmall());
		ImGui::TextColored(theme::Palette::TextSecondary, "%s", text.label.c_str());
		widgets::HoverTip(text.tip.empty() ? nullptr : text.tip.c_str());
		if (a_value.empty()) {
			ImGui::TextColored(theme::Palette::TextMuted, "%s", ctx.isChinese ? "（空）" : "(Empty)");
		} else {
			for (std::size_t i = 0; i < a_value.size(); ++i) {
				char rmId[128];
				std::snprintf(rmId, sizeof(rmId), "%s##rm_%zu", idStr.c_str(), i);
				ImGui::TextColored(theme::Palette::TextBody, "%s", a_value[i].c_str());
				ImGui::SameLine();
				if (widgets::EditorialLink(rmId, ctx.isChinese ? "移除" : "Remove", false, m.FontMicro())) {
					a_value.erase(a_value.begin() + static_cast<std::ptrdiff_t>(i));
					out.changed = out.completed = true;
					break;
				}
			}
		}
		ImGui::PopFont();

		auto& entry = pending[idStr];
		char buf[128]{};
		strncpy_s(buf, entry.c_str(), _TRUNCATE);
		const std::string addInputId = idStr + "##add_in";
		if (widgets::FramelessSearchInput(addInputId.c_str(), ctx.isChinese ? "输入 Editor ID 后点击添加..." : "Enter Editor ID...", buf, sizeof(buf))) {
			entry = buf;
		}
		const std::string addBtnId = idStr + "##add_btn";
		if (widgets::GlassButton(addBtnId.c_str(), ctx.isChinese ? "添加项" : "Add Entry", false, ImVec2(ImGui::GetContentRegionAvail().x, 28.0f * m.scale)) && !entry.empty()) {
			a_value.push_back(entry);
			entry.clear();
			out.changed = out.completed = true;
		}
		return out;
	}

	FieldState DrawChoiceField(
		const char* a_id,
		std::string_view a_label,
		std::string_view a_help,
		std::span<const char* const> a_options,
		int& a_selected,
		bool a_modified,
		bool a_hasReset) noexcept
	{
		const bool zh = widgets::GetFrameContext().isChinese;
		const auto text = Resolve(a_id, a_label, a_help);

		std::vector<std::string> translated;
		std::vector<const char*> ptrs;
		translated.reserve(a_options.size());
		ptrs.reserve(a_options.size());
		for (const char* opt : a_options) {
			translated.push_back(native_i18n::ResolveChoice(opt ? std::string_view(opt) : std::string_view{}, zh));
		}
		for (const auto& s : translated)
			ptrs.push_back(s.c_str());

		FieldState out{};
		bool rst = false;
		out.changed = widgets::ChoiceRow(
			a_id, text.label.c_str(), ptrs, a_selected,
			text.tip.empty() ? nullptr : text.tip.c_str(),
			a_hasReset && a_modified,
			a_hasReset ? &rst : nullptr);
		out.completed = out.changed;
		out.resetPressed = rst;
		return out;
	}
}
