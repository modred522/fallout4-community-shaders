#pragma once

#include "Host/HostClient.h"
#include "UI/NativeWidgetsBridge.h"

#include <DearModdingUI/Client.h>

#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace cs::ui
{
	struct EditResult
	{
		bool changed = false;
		// True once the edit is finished: a toggle, or a released slider or input.
		bool completed = false;
	};

	// How a field row reads; schema fields default each part and call sites override it.
	struct FieldPresentation
	{
		// The schema description when empty.
		std::string_view label;
		// Host field description; the schema help when empty, or for a renamed field its description.
		std::string_view help;
		// Slider display format; null keeps the type's default.
		const char* format = nullptr;
		dmui::ui::SliderFlags flags = dmui::ui::SliderFlags::kNone;
		// Sliders show the stored value times this, for units like percent.
		float scale = 1.0f;
	};

	using FieldOptions = FieldPresentation;

	// Identity and presentation of one host field row.
	struct FieldSpec
	{
		// Unique on the page; also the widget id behind the hidden label.
		std::string_view id;
		FieldPresentation look;
		// Names the setting in RestartPending(); the label when empty.
		std::string_view restart;
	};

	// Per field id, a note its row shows (the current weather's override of the setting).
	using FieldNotes = std::map<std::string, std::string, std::less<>>;

	// Carries the restart-pending settings and the field notes of the page being drawn.
	class FieldPage
	{
	public:
		// a_restart lists the settings (RestartPending) that need a restart; a_notes, if any, outlives the page.
		explicit FieldPage(std::span<const std::string_view> a_restart, const FieldNotes* a_notes = nullptr) noexcept :
			_restart(a_restart), _notes(a_notes), _previous(Slot())
		{
			Slot() = this;
		}

		~FieldPage() { Slot() = _previous; }

		FieldPage(const FieldPage&) = delete;
		FieldPage& operator=(const FieldPage&) = delete;

		[[nodiscard]] static const FieldPage* Current() noexcept { return Slot(); }

		[[nodiscard]] bool NeedsRestart(std::string_view a_name) const noexcept
		{
			for (const auto restart : _restart)
				if (restart == a_name)
					return true;
			return false;
		}

		[[nodiscard]] const std::string* Note(std::string_view a_id) const noexcept
		{
			if (!_notes)
				return nullptr;
			const auto found = _notes->find(a_id);
			return found != _notes->end() ? &found->second : nullptr;
		}

	private:
		static const FieldPage*& Slot() noexcept
		{
			static thread_local const FieldPage* current = nullptr;
			return current;
		}

		std::span<const std::string_view> _restart;
		const FieldNotes* _notes;
		const FieldPage* _previous;
	};

	namespace detail
	{
		struct FieldOutcome
		{
			EditResult edit;
			bool resetPressed = false;
		};

		// a_reset: no Reset when empty, else whether it is enabled.
		template <class Draw>
		FieldOutcome DrawFieldRow(const FieldSpec& a_spec, std::optional<bool> a_reset, Draw&& a_draw)
		{
			if (native::IsDrawing()) {
				// Fallback path for custom field rows in native mode (standard settings route via EditSetting/EditChoice).
				const std::string hidden = "##" + std::string(a_spec.id);
				return FieldOutcome{ a_draw(hidden.c_str()), false };
			}
			const std::string id(a_spec.id);
			const std::string label(a_spec.look.label);
			const std::string help(a_spec.look.help);
			dmui::FieldScope field{ host::HostClient::Get().Client(), id.c_str(), label.c_str(),
				help.empty() ? nullptr : help.c_str() };
			if (field.Result() != DMUI_RESULT_OK || !field.Visible())
				return {};

			const std::string hidden = "##" + id;
			FieldOutcome outcome{ a_draw(hidden.c_str()) };
			const auto* page = FieldPage::Current();
			if (page && page->NeedsRestart(a_spec.restart.empty() ? a_spec.look.label : a_spec.restart))
				static_cast<void>(field.SetFeedback(dmui::FieldFeedbackSeverity::kWarning, "Restart required"));
			else if (const auto* note = page ? page->Note(a_spec.id) : nullptr)
				static_cast<void>(field.SetFeedback(dmui::FieldFeedbackSeverity::kInfo, note->c_str()));
			const auto pressed = field.End(a_reset.has_value(), a_reset.value_or(false));
			outcome.resetPressed = pressed.value_or(false);
			return outcome;
		}
	}

	// Field row; Reset enabled while a_modified, a_reset restores the default.
	template <class Draw, class Reset>
	EditResult DrawField(const FieldSpec& a_spec, bool a_modified, Draw&& a_draw, Reset&& a_reset)
	{
		auto outcome = detail::DrawFieldRow(a_spec, a_modified, std::forward<Draw>(a_draw));
		if (outcome.resetPressed) {
			a_reset();
			outcome.edit.changed = outcome.edit.completed = true;
		}
		return outcome.edit;
	}

	// A labeled field row for an action control, without a Reset.
	template <class Draw>
	EditResult DrawActionField(const FieldSpec& a_spec, Draw&& a_draw)
	{
		return detail::DrawFieldRow(a_spec, std::nullopt, std::forward<Draw>(a_draw)).edit;
	}
}
