#pragma once

#include "UI/NativeWidgetsBridge.h"

#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace cs::ui
{
	enum class SliderFlags : std::uint32_t
	{
		kNone = 0u,
		kAlwaysClamp = 1u << 0,
		kLogarithmic = 1u << 1,
	};

	[[nodiscard]] constexpr SliderFlags operator|(SliderFlags a_lhs, SliderFlags a_rhs) noexcept
	{
		return static_cast<SliderFlags>(static_cast<std::uint32_t>(a_lhs) | static_cast<std::uint32_t>(a_rhs));
	}

	template <class T>
	struct ChoiceOption
	{
		T value{};
		std::string label;
		std::string key;
		bool enabled = true;
	};

	enum class ToastSeverity : std::uint8_t
	{
		kInfo,
		kSuccess,
		kWarning,
		kError,
	};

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
		// Tooltip / field description; the schema help when empty, or for a renamed field its description.
		std::string_view help;
		// Slider display format; null keeps the type's default.
		const char* format = nullptr;
		SliderFlags flags = SliderFlags::kNone;
		// Sliders show the stored value times this, for units like percent.
		float scale = 1.0f;
	};

	using FieldOptions = FieldPresentation;

	// Identity and presentation of one field row.
	struct FieldSpec
	{
		// Unique on the page; also the widget id behind the hidden label.
		std::string_view id;
		FieldPresentation look;
		// Names the setting in RestartPending(); the label when empty.
		std::string_view restart;
		// Read at launch only.
		bool nextLaunch = false;
	};

	// Per field id, a note its row shows (the current weather's override of the setting).
	using FieldNotes = std::map<std::string, std::string, std::less<>>;

	// Carries the restart-pending settings and the field notes of the page being drawn.
	class FieldPage
	{
	public:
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

		template <class Draw>
		FieldOutcome DrawFieldRow(const FieldSpec& a_spec, std::optional<bool>, Draw&& a_draw)
		{
			if (!native::IsDrawing())
				return {};
			const std::string hidden = "##" + std::string(a_spec.id);
			return FieldOutcome{ a_draw(hidden.c_str()), false };
		}
	}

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

	template <class Draw>
	EditResult DrawActionField(const FieldSpec& a_spec, Draw&& a_draw)
	{
		return detail::DrawFieldRow(a_spec, std::nullopt, std::forward<Draw>(a_draw)).edit;
	}
}
