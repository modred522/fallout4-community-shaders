#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Pure zero-engine-dependency meteorological continuity engine (CW-0):
// Guides natural engine weather transitions inside the active TESRegion / TESClimate candidate pool using
// pack-declared Markov stage affinities and smooth diurnal (time-of-day) curves, without Papyrus scripts,
// hardcoded weather FormIDs, or quest/override interference.
namespace cs::weather
{
	struct DiurnalWindow
	{
		float startHour = 0.0f;  // [0, 24)
		float endHour = 24.0f;   // [0, 24]; endHour < startHour wraps across midnight (e.g. 22.0 -> 6.5)
		float weight = 1.0f;     // multiplier inside the window (> 0)
	};

	struct ContinuityConfig
	{
		bool active = false;
		float defaultAffinity = 0.25f;
		float diurnalStrength = 1.0f;
		float minHoldHours = 1.25f;
		// fromStage -> (toStage -> affinity multiplier)
		std::map<std::string, std::map<std::string, float, std::less<>>, std::less<>> transitions;
		// stage -> diurnal multiplier windows
		std::map<std::string, std::vector<DiurnalWindow>, std::less<>> diurnal;
	};

	struct ContinuityCandidate
	{
		std::string_view key;
		std::string_view stage;
		float baseWeight = 0.0f;
	};

	namespace continuity
	{
		inline constexpr float kRampHours = 0.75f;
		inline constexpr float kPi = 3.14159265358979323846f;

		[[nodiscard]] inline float WrapHour(float a_hour) noexcept
		{
			if (!std::isfinite(a_hour))
				return 12.0f;
			float h = std::fmod(a_hour, 24.0f);
			if (h < 0.0f)
				h += 24.0f;
			return h;
		}

		// Shortest signed circular distance in hours from a_hour to the nearest endpoint of [start, end)
		// (0 inside the window, positive outside).
		[[nodiscard]] inline float DistanceOutsideWindow(float a_hour, float a_start, float a_end) noexcept
		{
			const float h = WrapHour(a_hour);
			const float s = WrapHour(a_start);
			const float e = a_end >= 24.0f ? 24.0f : WrapHour(a_end);
			if (std::abs(e - s) < 1e-4f || (s <= 1e-4f && e >= 23.9999f))
				return 0.0f;
			const bool wraps = e < s;
			const bool inside = wraps ? (h >= s || h <= e) : (h >= s && h <= e);
			if (inside)
				return 0.0f;
			const auto circDist = [](float a_a, float a_b) noexcept {
				const float d = std::abs(a_a - a_b);
				return (std::min)(d, 24.0f - d);
			};
			return (std::min)(circDist(h, s), circDist(h, e));
		}

		[[nodiscard]] inline float EvaluateWindowBlend(float a_hour, const DiurnalWindow& a_window) noexcept
		{
			const float dist = DistanceOutsideWindow(a_hour, a_window.startHour, a_window.endHour);
			if (dist <= 0.0f)
				return 1.0f;
			if (dist >= kRampHours)
				return 0.0f;
			const float u = dist / kRampHours;
			return 0.5f * (1.0f + std::cos(kPi * u));
		}

		[[nodiscard]] inline float EvaluateDiurnal(const ContinuityConfig& a_config, std::string_view a_stage, float a_gameHour) noexcept
		{
			if (!a_config.active || a_stage.empty() || !(a_config.diurnalStrength > 0.0f))
				return 1.0f;
			const auto it = a_config.diurnal.find(a_stage);
			if (it == a_config.diurnal.end() || it->second.empty())
				return 1.0f;
			float logMult = 0.0f;
			for (const auto& w : it->second) {
				const float blend = EvaluateWindowBlend(a_gameHour, w);
				if (blend > 0.0f) {
					const float safeW = std::clamp(w.weight, 0.01f, 10.0f);
					logMult += blend * std::log(safeW);
				}
			}
			const float strength = std::clamp(a_config.diurnalStrength, 0.0f, 2.0f);
			return std::clamp(std::exp(logMult * strength), 0.01f, 10.0f);
		}

		[[nodiscard]] inline float EvaluateAffinity(const ContinuityConfig& a_config, std::string_view a_fromStage, std::string_view a_toStage) noexcept
		{
			if (!a_config.active || a_fromStage.empty() || a_toStage.empty())
				return 1.0f;
			const auto fromIt = a_config.transitions.find(a_fromStage);
			if (fromIt == a_config.transitions.end())
				return 1.0f;
			const auto toIt = fromIt->second.find(a_toStage);
			if (toIt != fromIt->second.end())
				return (std::max)(toIt->second, 0.0f);
			return (std::max)(a_config.defaultAffinity, 0.0f);
		}

		// Evaluates posterior weights P(i) proportional to baseWeight * affinity(from -> stage_i) * diurnal(stage_i, hour)
		// and draws a deterministic index using a_uniform01 in [0, 1). Falls back cleanly to raw baseWeight if all
		// continuity-weighted probabilities collapse to 0.
		[[nodiscard]] inline std::optional<std::size_t> ChooseNextIndex(
			const ContinuityConfig& a_config,
			std::string_view a_fromStage,
			float a_gameHour,
			std::span<const ContinuityCandidate> a_candidates,
			float a_uniform01)
		{
			if (a_candidates.empty())
				return std::nullopt;
			std::vector<float> weights(a_candidates.size(), 0.0f);
			double total = 0.0;
			for (std::size_t i = 0; i < a_candidates.size(); ++i) {
				const float base = (std::max)(a_candidates[i].baseWeight, 0.0f);
				if (!(base > 0.0f))
					continue;
				const float aff = EvaluateAffinity(a_config, a_fromStage, a_candidates[i].stage);
				const float diu = EvaluateDiurnal(a_config, a_candidates[i].stage, a_gameHour);
				const float w = base * aff * diu;
				if (std::isfinite(w) && w > 0.0f) {
					weights[i] = w;
					total += static_cast<double>(w);
				}
			}
			if (!(total > 1e-9)) {
				total = 0.0;
				for (std::size_t i = 0; i < a_candidates.size(); ++i) {
					const float base = (std::max)(a_candidates[i].baseWeight, 0.0f);
					weights[i] = base;
					total += static_cast<double>(base);
				}
			}
			if (!(total > 1e-9))
				return 0u;
			const double u = static_cast<double>(std::clamp(a_uniform01, 0.0f, 0.999999f)) * total;
			double acc = 0.0;
			std::size_t lastPositive = 0u;
			for (std::size_t i = 0; i < weights.size(); ++i) {
				if (weights[i] > 0.0f)
					lastPositive = i;
				acc += static_cast<double>(weights[i]);
				if (u < acc)
					return i;
			}
			return lastPositive;
		}
	}
}
