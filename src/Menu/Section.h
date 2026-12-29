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
		Section(const char* a_id, const char* a_title, char32_t = 0) :
			_begun(native::IsDrawing()), _open(_begun && native::BeginSection(a_id, a_title))
		{}

		Section(const char* a_id, const char* a_title, Collapsible a_collapsible, char32_t = 0) :
			_begun(native::IsDrawing()), _open(_begun && native::BeginCollapsibleSection(a_id, a_title, a_collapsible.expandedByDefault))
		{}

		~Section()
		{
			if (_begun)
				native::EndSection();
		}

		Section(const Section&) = delete;
		Section& operator=(const Section&) = delete;

		[[nodiscard]] explicit operator bool() const noexcept { return _open; }

	private:
		bool _begun{};
		bool _open{};
	};
}
