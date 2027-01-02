#pragma once

#include "AtmosphereSettings.h"

#include <DirectXMath.h>
#include <d3d11.h>

#include <algorithm>
#include <array>

// What the Sky & Atmosphere sources share (Atmosphere.cpp and the AtmosphereSky, AtmosphereWeather, AtmosphereFog,
// AtmosphereClouds and AtmosphereMenu parts); not the feature's interface.
namespace cs::features::atmosphere::detail
{
	inline constexpr float kPi = 3.14159265f;
	// FO4 world units: 1 unit is 1.428 cm, so 70000 units make a kilometre.
	inline constexpr float kUnitsToKm = 1.0f / 70000.0f;
	// Earth (Hillaire 2020 defaults), km.
	inline constexpr float kBottomRadius = 6360.0f;
	inline constexpr float kTopRadius = 6460.0f;

	inline UINT Groups(UINT a_size, UINT a_group)
	{
		return (a_size + a_group - 1) / a_group;
	}

	inline float Luminance(float a_r, float a_g, float a_b)
	{
		return 0.2126f * a_r + 0.7152f * a_g + 0.0722f * a_b;
	}

	inline float Dot(const DirectX::XMFLOAT3& a_a, const DirectX::XMFLOAT3& a_b)
	{
		return a_a.x * a_b.x + a_a.y * a_b.y + a_a.z * a_b.z;
	}

	inline float SmoothStep(float a_from, float a_to, float a_x)
	{
		const float t = std::clamp((a_x - a_from) / (a_to - a_from), 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	}

	// The atmosphere's medium: the one source of the parameter rows 1-5 (the shaders' MakeParams) and of the CPU twins
	// of the LUTs below, so a medium the weather drives reaches the calibration and the brightness match too.
	struct Medium
	{
		float rayleigh[3];  // scattering per km
		float rayleighScaleHeight;
		float mieScattering[3];  // per km, per channel
		float mieAbsorption[3];  // per km, per channel
		float mieScaleHeight, mieG;
		float ozone[3];  // absorption per km
		float ozoneCenter, ozoneHalfWidth;
		float groundAlbedo;
	};

	// Without an aerosol (Aerosol, AtmosphereSettings.h), the former constants (albedo 0.9, g 0.8, grey).
	Medium MakeMedium(float a_haze, float a_ozone, float a_groundAlbedo, const Aerosol* a_aerosol = nullptr);
	// The medium the settings give at a weather's haze (UpdateInputs' weatherHaze; 1 the clear-sky reference's): Haze from
	// weather scales the settings' haze by it.
	inline Medium MakeMedium(const Settings& a_settings, float a_weatherHaze, const Aerosol* a_aerosol = nullptr)
	{
		return MakeMedium(a_settings.haze * (a_settings.weatherHaze ? a_weatherHaze : 1.0f), a_settings.ozone, a_settings.groundAlbedo, a_aerosol);
	}
	// CPU twin of the transmittance LUT, for calibrating the sun and moon illuminance: per channel, and its luminance.
	std::array<float, 3> TransmittanceRgb(float a_altitudeKm, float a_mu, const Medium& a_medium);
	float TransmittanceLuminance(float a_altitudeKm, float a_mu, const Medium& a_medium);
}
