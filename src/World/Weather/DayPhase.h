#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

// The engine's time of day for the weather colors (plan W2 step 2). Sky::UpdateColors picks two of a weather's eight color
// times and their weights from the hour and the climate, and blends each color type through Sky::SetColor: colors 0 and 1
// are the current weather's two times, colors 2 and 3 the last weather's same two, each pair weighted by the transition.
// The core reads those calls back to learn the times and weights the engine used, so another weather (the clear-sky
// reference) can be blended at the same time of day.
namespace cs::weather
{
	inline constexpr std::size_t kColorTypes = 19;  // TESWeather::ColorTypes::kTotal, Sky::skyColor's size
	inline constexpr std::size_t kColorTimes = 8;   // TESWeather::ColorTime::kCount
	inline constexpr std::uint8_t kNoTime = 0xFF;

	// TESWeather::colorData: packed RGBA bytes (red in the low byte) by color type and time.
	using ColorTable = std::array<std::array<std::uint32_t, kColorTimes>, kColorTypes>;

	// The eight times (TESWeather::ColorTime) in the order of a day, from night.
	inline constexpr std::array<std::uint8_t, kColorTimes> kDayOrder{ 3, 4, 0, 5, 1, 6, 2, 7 };

	[[nodiscard]] constexpr std::string_view TimeName(std::uint8_t a_time)
	{
		constexpr std::array<std::string_view, kColorTimes> kNames{ "sunrise", "day", "sunset", "night", "early sunrise", "late sunrise", "early sunset", "late sunset" };
		return a_time < kColorTimes ? kNames[a_time] : std::string_view("none");
	}

	// One Sky::SetColor call of the engine's color update: the color type it wrote (Sky::skyColor's index) and its blend.
	struct ColorBlendCall
	{
		std::uint8_t type = 0;
		std::array<std::uint32_t, 4> colors{};
		std::array<float, 4> weights{};
	};

	struct DayPhase
	{
		// Two TESWeather::ColorTime values; the second is kNoTime when the first has all the weight.
		std::array<std::uint8_t, 2> times{ kNoTime, kNoTime };
		// Their weights, summing to 1.
		std::array<float, 2> weights{ 1.0f, 0.0f };
		// Several times hold the same colors in every type the engine blended, so the previous phase or the day's order chose.
		bool ambiguous = false;

		[[nodiscard]] bool Valid() const noexcept { return times[0] != kNoTime; }

		// The weight of one TESWeather::ColorTime in the blend; 0 when it is not one of the two.
		[[nodiscard]] constexpr float WeightOf(std::uint8_t a_time) const noexcept
		{
			float weight = 0.0f;
			for (std::size_t k = 0; k < times.size(); ++k) {
				if (times[k] == a_time)
					weight += weights[k];
			}
			return weight;
		}
	};

	namespace detail
	{
		[[nodiscard]] constexpr std::uint32_t TimesHolding(const ColorTable& a_table, std::size_t a_type, std::uint32_t a_color)
		{
			std::uint32_t mask = 0;
			for (std::size_t time = 0; time < kColorTimes; ++time) {
				if (a_table[a_type][time] == a_color)
					mask |= 1u << time;
			}
			return mask;
		}

		[[nodiscard]] constexpr std::size_t DayIndex(std::uint8_t a_time)
		{
			for (std::size_t i = 0; i < kDayOrder.size(); ++i) {
				if (kDayOrder[i] == a_time)
					return i;
			}
			return kDayOrder.size();
		}

		// One time out of a_candidates: the previous phase's where it is one, else the first in the day's order next to
		// a_neighbour (kNoTime: any), else the first in the day's order.
		[[nodiscard]] constexpr std::uint8_t Choose(std::uint32_t a_candidates, std::uint8_t a_previous, std::uint8_t a_neighbour)
		{
			if (a_previous < kColorTimes && (a_candidates & (1u << a_previous)))
				return a_previous;
			if (a_neighbour < kColorTimes) {
				const auto at = DayIndex(a_neighbour);
				for (const auto step : { std::size_t{ 1 }, kDayOrder.size() - 1 }) {
					const auto time = kDayOrder[(at + step) % kDayOrder.size()];
					if (a_candidates & (1u << time))
						return time;
				}
			}
			for (const auto time : kDayOrder) {
				if (a_candidates & (1u << time))
					return time;
			}
			return kNoTime;
		}
	}

	// The times the calls blended from the weathers' tables (a_current for colors 0 and 1, a_last for 2 and 3; either may be
	// null) and their weights. Invalid when a weighted color is in no time of its weather's table (the colors came from
	// elsewhere, such as a lighting template) or nothing carries weight. a_previous breaks ties.
	[[nodiscard]] constexpr DayPhase ResolveDayPhase(std::span<const ColorBlendCall> a_calls, const ColorTable* a_current, const ColorTable* a_last, const DayPhase& a_previous)
	{
		DayPhase phase;
		std::array<std::uint32_t, 2> candidates{ 0xFFu, 0xFFu };
		std::array<float, 2> weights{ 0.0f, 0.0f };
		bool any = false;
		for (const auto& call : a_calls) {
			if (call.type >= kColorTypes)
				continue;
			for (std::size_t k = 0; k < 2; ++k) {
				if (a_current && call.weights[k] > 0.0f)
					candidates[k] &= detail::TimesHolding(*a_current, call.type, call.colors[k]);
				if (a_last && call.weights[k + 2] > 0.0f)
					candidates[k] &= detail::TimesHolding(*a_last, call.type, call.colors[k + 2]);
			}
			if (!any) {
				// Every type shares the time and the transition, so the first call gives the weights.
				weights = { call.weights[0] + call.weights[2], call.weights[1] + call.weights[3] };
				any = true;
			}
		}
		const float total = weights[0] + weights[1];
		if (!any || !(total > 0.0f) || candidates[0] == 0 || candidates[1] == 0)
			return phase;
		// The weighted time first.
		const bool swap = !(weights[0] > 0.0f);
		const auto first = swap ? 1 : 0;
		const auto second = 1 - first;
		const float secondWeight = weights[second] / total;
		const std::uint8_t previousFirst = swap ? a_previous.times[1] : a_previous.times[0];
		const std::uint8_t previousSecond = swap ? a_previous.times[0] : a_previous.times[1];
		phase.ambiguous = std::popcount(candidates[first]) > 1 || (secondWeight > 0.0f && std::popcount(candidates[second]) > 1);
		if (secondWeight > 0.0f) {
			// A unique side anchors the other's choice next to it.
			if (std::popcount(candidates[first]) == 1 || std::popcount(candidates[second]) > 1) {
				phase.times[0] = detail::Choose(candidates[first], previousFirst, kNoTime);
				phase.times[1] = detail::Choose(candidates[second] & ~(1u << phase.times[0]) ? candidates[second] & ~(1u << phase.times[0]) : candidates[second], previousSecond, phase.times[0]);
			} else {
				phase.times[1] = detail::Choose(candidates[second], previousSecond, kNoTime);
				phase.times[0] = detail::Choose(candidates[first] & ~(1u << phase.times[1]) ? candidates[first] & ~(1u << phase.times[1]) : candidates[first], previousFirst, phase.times[1]);
			}
			phase.weights = { 1.0f - secondWeight, secondWeight };
		} else {
			phase.times[0] = detail::Choose(candidates[first], previousFirst, kNoTime);
			phase.weights = { 1.0f, 0.0f };
		}
		return phase;
	}
}
