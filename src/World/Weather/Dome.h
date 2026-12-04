#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

// The engine's sky dome (W2.5 night, B): Meshes\Sky\Atmosphere.nif drawn by the Sky shader. Each vertex blends the three
// dome colors the engine interpolated this frame (Sky::skyColor's horizon, sky lower and sky upper) by its vertex color's
// red, green and blue (Sky.hlsl's vertex shader), and the pixel shader scales the blend by the imagespace's HDR sky scale
// (PParams.y). Game-independent, so the tests can check it.
namespace cs::weather::dome
{
	using Rgb = std::array<float, 3>;

	// The dome this frame: its colors as the engine interpolated them (gamma, 0 to 1) and the current imagespace's HDR sky
	// scale.
	struct Colors
	{
		Rgb horizon{}, lower{}, upper{};
		float skyScale = 1.0f;
	};

	// A ring of the mesh's vertices: its elevation in degrees, seen from the mesh's origin (where the engine keeps the
	// camera), and the vertex color all its vertices share, which weights the horizon, lower and upper colors.
	struct Ring
	{
		float elevation;
		std::uint8_t horizon, lower, upper;
	};

	// From below the horizon to the zenith: the horizon color is all but gone by 11 degrees and gone by 13, the lower color
	// peaks near 8 and ends at 74, the upper color takes the rest. The weights sum to 254 or 255.
	inline constexpr std::array<Ring, 19> kRings{ {
		{ -0.47f, 255, 0, 0 },
		{ 0.58f, 200, 54, 0 },
		{ 1.67f, 155, 99, 0 },
		{ 2.83f, 118, 136, 0 },
		{ 4.08f, 88, 166, 0 },
		{ 5.46f, 63, 191, 0 },
		{ 6.99f, 42, 212, 0 },
		{ 8.71f, 23, 214, 18 },
		{ 10.72f, 4, 198, 52 },
		{ 13.06f, 0, 156, 98 },
		{ 15.87f, 0, 118, 136 },
		{ 19.31f, 0, 86, 168 },
		{ 23.62f, 0, 61, 193 },
		{ 29.14f, 0, 41, 213 },
		{ 36.38f, 0, 25, 229 },
		{ 45.94f, 0, 13, 241 },
		{ 58.37f, 0, 5, 249 },
		{ 73.57f, 0, 0, 255 },
		{ 90.0f, 0, 0, 255 },
	} };

	struct Weights
	{
		float horizon = 0.0f, lower = 0.0f, upper = 0.0f;
	};

	// The blend weights in a direction a_elevation radians up: linear in elevation between the rings (the triangles
	// interpolate along their edges; 15 degrees up the two differ by 0.002), the end rings' beyond them.
	[[nodiscard]] inline Weights WeightsAt(float a_elevation)
	{
		const float degrees = a_elevation * (180.0f / 3.14159265f);
		const auto above = std::ranges::upper_bound(kRings, degrees, {}, &Ring::elevation);
		const Ring& high = above == kRings.end() ? kRings.back() : *above;
		const Ring& low = above == kRings.begin() ? kRings.front() : *(above - 1);
		const float t = high.elevation > low.elevation ? std::clamp((degrees - low.elevation) / (high.elevation - low.elevation), 0.0f, 1.0f) : 0.0f;
		const auto mix = [t](std::uint8_t a_low, std::uint8_t a_high) { return std::lerp(static_cast<float>(a_low), static_cast<float>(a_high), t) / 255.0f; };
		return { mix(low.horizon, high.horizon), mix(low.lower, high.lower), mix(low.upper, high.upper) };
	}

	// The dome's luminance (Rec. 709) in a direction a_elevation radians up, in the HDR buffer as the Sky shader draws it:
	// the colors as light (pow 2.2, as the engine hands its lights to the deferred sun pass) blended by the mesh's
	// weights, times the HDR sky scale.
	[[nodiscard]] inline float Luminance(const Colors& a_dome, float a_elevation)
	{
		const Weights w = WeightsAt(a_elevation);
		const auto light = [](float a_value) { return std::pow((std::max)(a_value, 0.0f), 2.2f); };
		constexpr std::array<float, 3> kRec709{ 0.2126f, 0.7152f, 0.0722f };
		float luminance = 0.0f;
		for (std::size_t k = 0; k < kRec709.size(); ++k)
			luminance += kRec709[k] * (w.horizon * light(a_dome.horizon[k]) + w.lower * light(a_dome.lower[k]) + w.upper * light(a_dome.upper[k]));
		return a_dome.skyScale * luminance;
	}
}
