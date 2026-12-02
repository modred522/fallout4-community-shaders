#pragma once

#include "RE/N/NiPoint3.h"
#include "RE/S/Sky.h"
#include "RE/S/Sun.h"

namespace cs::engine
{
	// Places the disc and glare along a sky-local unit direction.
	void SetSunPosition(const RE::Sky& a_sky, const RE::NiPoint3& a_direction, float a_distance);

	// Sets disc and glare alpha, and the composite's disc alpha.
	void SetSunAlpha(const RE::Sun& a_sun, float a_disc, float a_glare);

	// Culls the glare until the next Sun::Update unculls it.
	void HideSunGlare(const RE::Sun& a_sun);

	// Holds back the sun's lens flare (TESWeather::sunGlareLensFlare) of the sky's weathers while a_suppress, for a sky
	// that draws its own sun with the camera's glare; false hands every held flare back. Once a frame, from any thread.
	void SuppressSunLensFlare(bool a_suppress) noexcept;

	// Points the sun and cloud lights away from a sky-local body direction.
	void SetSunLightDirection(const RE::Sky& a_sky, const RE::NiPoint3& a_towardsBody);
}
