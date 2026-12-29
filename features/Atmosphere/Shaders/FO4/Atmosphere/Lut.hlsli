#ifndef FO4_ATMOSPHERE_LUT_HLSLI
#define FO4_ATMOSPHERE_LUT_HLSLI

#include "FO4/Atmosphere/Model.hlsli"

namespace Atmosphere
{
	// The ambient pass's 64 directions over the upper hemisphere (LutCS.hlsl CS_SkyAmbient), 8 by 8 even strata of the
	// zenith cosine and the azimuth, each a 32nd of pi in solid angle; the sheets drawn into it (CloudTraceCS.hlsl
	// CS_SheetSky) take the same ones. kAmbientStratum: a stratum's angular width, sqrt(2 pi / 64).
	static const float kAmbientStratum = 0.3133;
	float3 AmbientDirection(uint a_index)
	{
		const float cosTheta = ((a_index / 8) + 0.5) / 8.0;
		const float sinTheta = sqrt(max(1.0 - cosTheta * cosTheta, 0.0));
		const float phi = 2.0 * PI * ((a_index % 8) + 0.5) / 8.0;
		return float3(sinTheta * cos(phi), sinTheta * sin(phi), cosTheta);
	}

	// Transmittance from a point at radius r along zenith cosine mu to the top of the atmosphere; zero below the
	// horizon, where the ray meets the ground.
	float3 Transmittance(Texture2D<float4> a_lut, SamplerState a_sampler, Params p, float a_r, float a_mu)
	{
		const float horizonMu = -sqrt(max(1.0 - (p.bottomRadius * p.bottomRadius) / (a_r * a_r), 0.0));
		if (a_mu < horizonMu)
			return 0.0;
		return a_lut.SampleLevel(a_sampler, TransmittanceUv(p, a_r, a_mu), 0).rgb;
	}

	// Sunlight reaching a point: the transmittance with a soft planet shadow. A hard ground test draws the terminator
	// as a line across twilight skies; the sun's disc, refraction and forward scattering blur it over about a degree.
	float3 SunTransmittance(Texture2D<float4> a_lut, SamplerState a_sampler, Params p, float a_r, float a_mu)
	{
		const float horizonMu = -sqrt(max(1.0 - (p.bottomRadius * p.bottomRadius) / (a_r * a_r), 0.0));
		const float visibility = smoothstep(horizonMu - 0.02, horizonMu + 0.02, a_mu);
		return a_lut.SampleLevel(a_sampler, TransmittanceUv(p, a_r, max(a_mu, horizonMu)), 0).rgb * visibility;
	}

	float3 MultiScattering(Texture2D<float4> a_lut, SamplerState a_sampler, Params p, float a_r, float a_lightMu)
	{
		return a_lut.SampleLevel(a_sampler, MultiScatteringUv(p, a_r, a_lightMu), 0).rgb;
	}

	// Sky radiance per unit light illuminance seen from the camera along a world direction, from one sky-view slice.
	float3 SkyView(Texture2DArray<float4> a_lut, SamplerState a_sampler, Params p, float3 a_view, float3 a_light, float a_slice)
	{
		const float r = CameraRadius(p);
		const float zenith = acos(clamp(a_view.z, -1.0, 1.0));
		const float2 uv = SkyViewUv(p, r, zenith, RelativeAzimuth(a_view, a_light));
		return a_lut.SampleLevel(a_sampler, float3(uv, a_slice), 0).rgb;
	}
}

#endif
