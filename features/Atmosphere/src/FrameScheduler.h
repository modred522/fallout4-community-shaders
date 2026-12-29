#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace cs::features::atmosphere
{
	// Decides per frame which passes of the atmosphere system run. DX11 has no async compute, so the budget comes
	// from doing less: passes whose inputs change slowly run on change (rate limited during transitions), every N
	// frames, or one slice of N per frame, and the rest every frame.
	class FrameScheduler
	{
	public:
		enum class Policy : std::uint8_t
		{
			kEveryFrame,
			// Every `interval` frames, offset by `phase` so periodic tasks do not pile onto one frame.
			kInterval,
			// When the key changes, at most once per `interval` frames while it keeps changing.
			kOnChange,
			// One of `slices` slices per frame, round robin.
			kSliced
		};

		struct Task
		{
			std::string_view name;
			Policy policy = Policy::kEveryFrame;
			std::uint32_t interval = 1;
			std::uint32_t phase = 0;
			std::uint32_t slices = 1;
			// Scheduler state.
			std::uint64_t lastRun = ~0ull;
			std::size_t key = 0;
			bool dirty = true;
			std::uint32_t nextSlice = 0;
			std::uint64_t runs = 0;
		};

		void BeginFrame(std::uint64_t a_frame) noexcept { _frame = a_frame; }

		// Whether the task runs this frame; marks it run. `a_key` is the input hash for kOnChange tasks.
		bool Due(Task& a_task, std::size_t a_key = 0) noexcept
		{
			bool due = false;
			switch (a_task.policy) {
			case Policy::kEveryFrame:
			case Policy::kSliced:
				due = true;
				break;
			case Policy::kInterval:
				due = a_task.dirty || (_frame + a_task.phase) % (std::max)(a_task.interval, 1u) == 0;
				break;
			case Policy::kOnChange:
				if (a_key != a_task.key)
					a_task.dirty = true;
				due = a_task.dirty && (a_task.lastRun == ~0ull || _frame - a_task.lastRun >= (std::max)(a_task.interval, 1u));
				break;
			}
			if (due) {
				a_task.key = a_key;
				a_task.dirty = false;
				a_task.lastRun = _frame;
				++a_task.runs;
			}
			return due;
		}

		// The slice a kSliced task updates this frame; call after Due.
		std::uint32_t Slice(Task& a_task) noexcept
		{
			const std::uint32_t slice = a_task.nextSlice;
			a_task.nextSlice = (a_task.nextSlice + 1) % (std::max)(a_task.slices, 1u);
			return slice;
		}

		// Forces the task on its next Due (resources rebuilt, settings changed).
		static void Invalidate(Task& a_task) noexcept
		{
			a_task.dirty = true;
			a_task.lastRun = ~0ull;
			a_task.nextSlice = 0;
		}

	private:
		std::uint64_t _frame = 0;
	};
}
