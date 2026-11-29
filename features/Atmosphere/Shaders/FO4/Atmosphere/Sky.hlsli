#ifndef FO4_ATMOSPHERE_SKY_HLSLI
#define FO4_ATMOSPHERE_SKY_HLSLI

// Sky shader consumer: the dome from the sky-view LUTs, the sun, moon and stars through the atmosphere's
// transmittance, and the 2D cloud layers relit by the same light. Needs FO4SharedData (b7) for the parameters.

#include "FO4/Atmosphere/Lut.hlsli"
#include "FO4/LinearSampler.hlsli"

Texture2D<float4> AtmosphereTransmittance : register(t92);
Texture2DArray<float4> AtmosphereSkyView : register(t93);

namespace Atmosphere
{
	bool Active()
	{
		return FO4SharedData::AtmosphereData[8].w == kProducedMarker;
	}

	Params Current()
	{
		return MakeParams(FO4SharedData::AtmosphereData);
	}

	float Luminance(float3 a_color)
	{
		return dot(a_color, float3(0.2126, 0.7152, 0.0722));
	}

	// The authored color's luminance in the physical hue.
	float3 Retint(float3 a_authored, float3 a_hue)
	{
		const float hue = Luminance(a_hue);
		return hue > 1e-8 ? a_hue * (Luminance(a_authored) / hue) : a_authored * 0.0;
	}

	float3 CameraTransmittance(float3 a_dir)
	{
		const Params p = Current();
		return Transmittance(AtmosphereTransmittance, LinearSampler, p, CameraRadius(p), a_dir.z);
	}

	// Sky radiance in FO4 units along a world direction, without the sun and moon discs.
	float3 SkyRadiance(float3 a_dir)
	{
		const Params p = Current();
		const float3 sun = SkyView(AtmosphereSkyView, LinearSampler, p, a_dir, FO4SharedData::AtmosphereData[6].xyz, 0.0) * FO4SharedData::AtmosphereData[7].rgb;
		const float3 moon = SkyView(AtmosphereSkyView, LinearSampler, p, a_dir, FO4SharedData::AtmosphereData[8].xyz, 1.0) * FO4SharedData::AtmosphereData[9].rgb;
		return (sun + moon) * FO4SharedData::AtmosphereData[9].w + FO4SharedData::AtmosphereData[11].rgb;
	}

	float3 Dome(float3 a_dir, float3 a_authored)
	{
		return lerp(SkyRadiance(a_dir), a_authored, FO4SharedData::AtmosphereData[10].x);
	}

	// Sun and moon billboards keep their authored brightness; the hue is the transmittance along the view.
	float3 CelestialBody(float3 a_dir, float3 a_authored)
	{
		return Retint(a_authored, CameraTransmittance(a_dir));
	}

	float3 SunGlare(float3 a_dir, float3 a_authored)
	{
		return CelestialBody(a_dir, a_authored) * FO4SharedData::AtmosphereData[10].z;
	}

	// Stars are dimmed by the full extinction along the view.
	float3 Stars(float3 a_dir, float3 a_authored)
	{
		return a_authored * CameraTransmittance(a_dir) * FO4SharedData::AtmosphereData[10].w;
	}

	// Light reaching the clouds: the sun and moon through the atmosphere plus the sky's irradiance from above.
	float3 CloudLight()
	{
		const Params p = Current();
		const float r = CameraRadius(p);
		const float3 sunDir = FO4SharedData::AtmosphereData[6].xyz;
		const float3 moonDir = FO4SharedData::AtmosphereData[8].xyz;
		const float3 direct = FO4SharedData::AtmosphereData[7].rgb * SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, sunDir.z) +
		                      FO4SharedData::AtmosphereData[9].rgb * SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, moonDir.z);
		const float3 up = float3(0.0, 0.0, 1.0);
		const float3 sky = SkyView(AtmosphereSkyView, LinearSampler, p, up, sunDir, 0.0) * FO4SharedData::AtmosphereData[7].rgb +
		                   SkyView(AtmosphereSkyView, LinearSampler, p, up, moonDir, 1.0) * FO4SharedData::AtmosphereData[9].rgb;
		return direct + sky * PI;
	}

	float3 Cloud(float3 a_authored)
	{
		return lerp(a_authored, Retint(a_authored, CloudLight()), FO4SharedData::AtmosphereData[10].y);
	}
}

#endif
