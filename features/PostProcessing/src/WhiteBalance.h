#pragma once

#include <algorithm>
#include <array>
#include <cmath>

namespace cs::features::post_processing
{
	// The source white (CIE xy) a white balance corrects from, as upstream ColorGrading picks it (colorgrading.hlsl
	// GetWhiteBalanceMatrix): CIE daylight from 4000 K, the Planckian locus (Krystek 1985) below, shifted by the tint.
	// FO4: the tint moves along the isotherm, perpendicular to the locus as Duv is defined, where upstream (after UE4)
	// moves perpendicular to the uv position; 1 is a Duv of 0.05 toward green.
	inline std::array<float, 2> WhiteBalanceSource(float a_kelvin, float a_tint)
	{
		const float t = a_kelvin;
		const float u = (0.860117757f + 1.54118254e-4f * t + 1.28641212e-7f * t * t) / (1.0f + 8.42420235e-4f * t + 7.08145163e-7f * t * t);
		const float v = (0.317398726f + 4.22806245e-5f * t + 4.20481691e-8f * t * t) / (1.0f - 2.89741816e-5f * t + 1.61456053e-7f * t * t);
		// The locus's direction (du/dT, dv/dT up to a common scale); its normal toward green is (dv, -du).
		const float du = (-1.13758118e9f - 1.91615621e6f * t - 1.53177f * t * t) / std::pow(1.41213984e6f + 1189.62f * t + t * t, 2.0f);
		const float dv = (1.97471536e9f - 705674.0f * t - 308.607f * t * t) / std::pow(6.19363586e6f - 179.456f * t + t * t, 2.0f);
		const float length = (std::max)(std::sqrt(du * du + dv * dv), 1e-30f);
		const auto toXY = [](float a_u, float a_v) {
			const float d = 2.0f * a_u - 8.0f * a_v + 4.0f;
			return std::array<float, 2>{ 3.0f * a_u / d, 2.0f * a_v / d };
		};
		const auto planckian = toXY(u, v);
		const auto shifted = toXY(u + dv / length * a_tint * 0.05f, v - du / length * a_tint * 0.05f);
		auto source = planckian;
		if (t >= 4000.0f) {
			const float k = t * (1.4388f / 1.438f);
			const float x = k <= 7000.0f ? 0.244063f + (0.09911e3f + (2.9678e6f - 4.6070e9f / k) / k) / k :
			                               0.237040f + (0.24748e3f + (1.9018e6f - 2.0064e9f / k) / k) / k;
			source = { x, -3.0f * x * x + 2.87f * x - 0.275f };
		}
		return { source[0] + shifted[0] - planckian[0], source[1] + shifted[1] - planckian[1] };
	}

	// Whether a source white is within 0.001 of D65 in x and y, where upstream skips the white balance.
	inline bool NearD65(const std::array<float, 2>& a_white)
	{
		return std::abs(a_white[0] - 0.3127f) < 0.001f && std::abs(a_white[1] - 0.3290f) < 0.001f;
	}
}
