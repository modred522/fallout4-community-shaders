#pragma once

#include "UI/NativeWidgetsBridge.h"

#include <cstddef>

namespace cs::ui
{
	struct Collapsible
	{
		std::size_t count{};
		bool expandedByDefault{};
		bool framed{ true };
	};

	class Section
	{
	public:
		Section(const char* a_id, const char* a_title, char32_t = 0)
		{
			if (native::IsDrawing()) {
				native::BeginSection(a_id, a_title);
				_open = true;
			}
		}

		Section(const char* a_id, const char* a_title, Collapsible a_collapsible, char32_t = 0)
		{
			if (native::IsDrawing())
				_open = native::BeginCollapsibleSection(a_id, a_title, a_collapsible.expandedByDefault);
		}

		[[nodiscard]] explicit operator bool() const noexcept { return _open; }

	private:
		bool _open{};
	};
}
