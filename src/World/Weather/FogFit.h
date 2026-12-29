#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <mutex>

// A weather record's fog curve as a medium (weather framework W3.3; moved from Sky & Atmosphere's weather bridge, which
// fitted it in the renderer). The stock fog min(((d - near) / (far - near))^power, max) becomes a uniform extinction sigma
// (per km) plus a veil, a thin layer of optical depth `veil` between near and near + width (VeilWidth) in front of the
// camera, fitted in least squares over log-spaced distances between a_from and a_to (world units). Low powers are an
// immediate veil that then grows slowly (NAC's fog weather: power 0.08 is 60 percent at 30 m and 92 at 3 km); a lone
// exponential either misses the veil or walls off everything past 250 m. Powers of 1 and up fit no veil. The extinction
// is the curve's far part, the air's (the description's visibility, Analyzer.h ReadAirParameters); the veil its near part.
// Pure: the core reads the record's FNAM into the arguments.
namespace cs::weather::fog
{
	// World units per km (Bethesda's 70 units per metre).
	inline constexpr float kUnitsPerKm = 70000.0f;
	// The distances the fit spans: 30 m to 3 km.
	inline constexpr float kFitFrom = 2100.0f, kFitTo = 210000.0f;

	struct Fit
	{
		float sigma = 0.0f;  // per km
		float veil = 0.0f;   // optical depth
	};

	[[nodiscard]] inline float VeilWidth(float a_near, float a_from) { return (std::max)(a_near, a_from); }

	[[nodiscard]] inline Fit FitCurve(float a_near, float a_far, float a_power, float a_max, float a_from = kFitFrom, float a_to = kFitTo)
	{
		constexpr int kSamples = 12;
		std::array<float, kSamples> distance{}, target{}, ramp{};
		const float width = VeilWidth(a_near, a_from);
		for (int i = 0; i < kSamples; ++i) {
			distance[i] = a_from * std::pow(a_to / a_from, i / (kSamples - 1.0f));
			const float x = std::clamp((distance[i] - a_near) / (std::max)(a_far - a_near, 1.0f), 0.0f, 1.0f);
			target[i] = (std::min)(std::pow(x, a_power), a_max);
			ramp[i] = std::clamp((distance[i] - a_near) / width, 0.0f, 1.0f);
		}
		const auto error = [&](float a_logSigma, float a_veil) {
			const float sigma = std::exp(a_logSigma);
			float sum = 0.0f;
			for (int i = 0; i < kSamples; ++i) {
				const float fog = (std::min)(1.0f - std::exp(-a_veil * ramp[i] - sigma * distance[i] / kUnitsPerKm), a_max);
				sum += (fog - target[i]) * (fog - target[i]);
			}
			return sum;
		};
		Fit best;
		float bestError = (std::numeric_limits<float>::max)();
		for (int v = 0; v <= 60; ++v) {
			const float veil = 0.05f * v;
			float low = std::log(1e-4f), high = std::log(1e3f);
			for (int step = 0; step < 40; ++step) {
				const float a = low + (high - low) * 0.381966f, b = low + (high - low) * 0.618034f;
				if (error(a, veil) < error(b, veil))
					high = b;
				else
					low = a;
			}
			const float logSigma = 0.5f * (low + high);
			if (const float e = error(logSigma, veil); e < bestError) {
				bestError = e;
				best = { std::exp(logSigma), veil };
			}
		}
		return best;
	}

	// The fit runs once per distinct curve (a weather's day and night values are fitted apart; 16 recent curves kept).
	[[nodiscard]] inline Fit CachedFit(float a_near, float a_far, float a_power, float a_max, float a_from = kFitFrom, float a_to = kFitTo)
	{
		struct Entry
		{
			std::array<float, 6> key{};
			Fit fit;
		};
		static std::mutex mutex;
		static std::array<Entry, 16> cache{};
		static std::size_t used = 0, next = 0;
		const std::array<float, 6> key{ a_near, a_far, a_power, a_max, a_from, a_to };
		std::scoped_lock lock(mutex);
		for (std::size_t i = 0; i < used; ++i)
			if (cache[i].key == key)
				return cache[i].fit;
		const Fit fit = FitCurve(a_near, a_far, a_power, a_max, a_from, a_to);
		cache[next] = { key, fit };
		next = (next + 1) % cache.size();
		used = (std::min)(used + 1, cache.size());
		return fit;
	}

	// A record's FNAM (day near, day far, night near, night far, day power, night power, day max, night max, ...) at day
	// (a_night false) or night: the arguments the fit takes, as the renderer clamps them.
	struct Curve
	{
		float nearDistance = 0.0f, farDistance = 1.0f, power = 1.0f, maxOpacity = 1.0f;
	};

	[[nodiscard]] inline Curve CurveOf(const float* a_fog, bool a_night)
	{
		const int n = a_night ? 1 : 0;
		Curve curve;
		curve.nearDistance = a_fog[0 + 2 * n];
		curve.farDistance = (std::max)(a_fog[1 + 2 * n], curve.nearDistance + 1.0f);
		curve.power = (std::max)(a_fog[4 + n], 0.01f);
		curve.maxOpacity = std::clamp(a_fog[6 + n], 0.05f, 1.0f);
		return curve;
	}

	[[nodiscard]] inline Fit CachedFit(const Curve& a_curve)
	{
		return CachedFit(a_curve.nearDistance, a_curve.farDistance, a_curve.power, a_curve.maxOpacity);
	}
}
