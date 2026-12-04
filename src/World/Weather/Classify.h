#pragma once

#include "World/Weather/Catalog.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace cs::weather::classify
{
	inline float SmoothStep(float a_from, float a_to, float a_x)
	{
		const float t = std::clamp((a_x - a_from) / (a_to - a_from), 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	}

	// 1 for cloudy, rainy and snowy weathers (DATA flags 0x2, 0x4, 0x8): the clear-sky model cannot light a sky under cloud
	// cover or precipitation until volumetric clouds and fog exist, so those keep their authored sky. NAC flags its clear
	// weathers pleasant (0x1); its rain sky is teal, which the saturation test alone passes.
	inline float Covered(std::uint8_t a_flags)
	{
		return (a_flags & (flags::kCloudy | flags::kRainy | flags::kSnow)) ? 1.0f : 0.0f;
	}

	// How far a record color (r | g << 8 | b << 16) is tinted away from a sky's blue: skies and their haze sit around 215
	// degrees (cyan to violet-blue); 1 for a saturated color 40 degrees beyond that band.
	inline float Tint(std::uint32_t a_rgba)
	{
		const float r = (a_rgba & 0xFF) / 255.0f, g = ((a_rgba >> 8) & 0xFF) / 255.0f, b = ((a_rgba >> 16) & 0xFF) / 255.0f;
		const float high = (std::max)({ r, g, b }), low = (std::min)({ r, g, b });
		if (high < 1e-3f || high - low < 1e-3f)
			return 0.0f;
		float hue = high == r ? (g - b) / (high - low) : high == g ? 2.0f + (b - r) / (high - low) :
		                                                             4.0f + (r - g) / (high - low);
		hue = std::fmod(hue * 60.0f + 360.0f, 360.0f);
		const float away = (std::max)(std::abs(hue - 215.0f) - 45.0f, 0.0f);
		return SmoothStep(0.15f, 0.3f, (high - low) / high) * SmoothStep(10.0f, 40.0f, away);
	}

	// 1 for weathers whose daytime sky or fog is tinted away from blue (radiation fog and storms: yellow-green), which the
	// clear-sky model would paint blue. Read from the record's day colors, so a sunset's orange never counts.
	inline float Tinted(std::uint32_t a_daySkyUpper, std::uint32_t a_dayFogNear)
	{
		return (std::max)(Tint(a_daySkyUpper), Tint(a_dayFogNear));
	}

	// The distance (world units) at which a record's fog (FNAM: near, far, power) reaches half: the fog grows as
	// ((d - near) / (far - near))^power. NAC keeps far at 600000 and sets the density through the power.
	inline float FogHalfDistance(float a_near, float a_far, float a_power)
	{
		return a_near + (std::max)(a_far - a_near, 0.0f) * std::pow(0.5f, 1.0f / (std::max)(a_power, 0.01f));
	}

	// A fog half distance against the clear sky's (both FogHalfDistance, at the same time of day): 1 as clear as the clear
	// sky, lower for foggier. Each game sets its own fog scale (the base game's clear sky reaches half by 37000 units, NAC's
	// by 70000), so the ratio says how foggy a weather is, not the distance.
	inline float Visibility(float a_fogHalf, float a_referenceFogHalf)
	{
		return a_referenceFogHalf > 0.0f ? a_fogHalf / a_referenceFogHalf : 1.0f;
	}

	// 1 for fog weathers, whose daytime fog reaches half within 14000 units: their fog hides the sky, so they keep their
	// authored sky and 2D layers. NAC's fog, mist and snow weathers reach half by 6300-12200 units, its rain by 16600, its
	// cloudy and clear ones from 21000. The day decides, as for Tinted: many weathers bring the fog closer at night while
	// their night sky stays clear (NAC_HalfClear 21200 by day, 13250 at night). Yes or no, so a weather never shows the
	// volumetric clouds and its 2D layers half each; a transition still crossfades them.
	// The distance is NAC's scale: the base game's rain (7300) and Far Harbor's clear (7800) count as fog weathers. Not
	// recalibrated (W2.5 step 4): the physical fog hides the clouds by itself, so W3's fog block replaces this rule rather
	// than retuning it.
	inline float Foggy(float a_dayNear, float a_dayFar, float a_dayPower)
	{
		return FogHalfDistance(a_dayNear, a_dayFar, a_dayPower) < 14000.0f ? 1.0f : 0.0f;
	}

	// Saturation of the authored upper sky color the engine interpolated this frame. Weather flags cannot tell overcast
	// apart (NAC flags its clear weathers cloudy); a grey authored sky is the artist's overcast, rain or fog.
	inline float Saturation(float a_r, float a_g, float a_b)
	{
		const float high = (std::max)({ a_r, a_g, a_b });
		const float low = (std::min)({ a_r, a_g, a_b });
		return high > 1e-4f ? (high - low) / high : 0.0f;
	}
}
