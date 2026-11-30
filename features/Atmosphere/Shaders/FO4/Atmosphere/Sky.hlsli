#ifndef FO4_ATMOSPHERE_SKY_HLSLI
#define FO4_ATMOSPHERE_SKY_HLSLI

// Sky shader consumer: the dome from the sky-view LUTs, the sun, moon and stars through the atmosphere's
// transmittance, and the 2D cloud layers relit by the same light. Needs FO4SharedData (b7) for the parameters.

#include "FO4/Atmosphere/Fog.hlsli"

namespace Atmosphere
{
	float Luminance(float3 a_color)
	{
		return dot(a_color, float3(0.2126, 0.7152, 0.0722));
	}

	// The authored color's luminance in the physical hue.
	float3 Retint(float3 a_authored, float3 a_hue)
	{
		const float hue = Luminance(a_hue);
		// Unlit (the sun and moon both down) keeps the authored color: a hue of zero is no hue.
		return hue > 1e-8 ? a_hue * (Luminance(a_authored) / hue) : a_authored;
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

	// The volumetric clouds for the reflection cube, which PostForwardSky's composite does not reach: premultiplied
	// radiance and opacity, bound only while the host renders the cube (unbound, it reads as no cloud).
	TextureCube<float4> AtmosphereCloudCube : register(t99);
	// The volumetric clouds' own opacity over the main view (y; x is their depth), this frame's history: what lies beyond
	// the atmosphere stays behind it, while the composite lets distant clouds sink into the sky's haze. Unbound
	// elsewhere, where it reads as no cloud.
	Texture2D<float2> AtmosphereCloudMask : register(t100);

	float CloudVisibility(float2 a_uv)
	{
		return 1.0 - AtmosphereCloudMask.SampleLevel(LinearSampler, a_uv, 0).y;
	}

	float3 Dome(float3 a_dir, float2 a_uv, float3 a_authored)
	{
		// Below the horizon the physical sky turns to the dark ground; the dome there is only seen in reflections and the
		// sky cube (terrain hides it), where it streaked water dark. It keeps the horizon's color, as the stock sky does.
		float3 dir = a_dir;
		dir.z = max(dir.z, 0.01);
		dir = normalize(dir);
		float3 dome = FogSky(a_dir, a_uv, lerp(SkyRadiance(dir), a_authored, FO4SharedData::AtmosphereData[10].x));
		const float4 cloud = AtmosphereCloudCube.SampleLevel(LinearSampler, a_dir, 0);
		return dome * (1.0 - cloud.a) + cloud.rgb;
	}

	// Sun and moon billboards keep their authored brightness; the hue is the transmittance along the view. The volumetric
	// clouds hide them.
	float3 CelestialBody(float3 a_dir, float2 a_uv, float3 a_authored)
	{
		return Retint(a_authored, CameraTransmittance(a_dir)) * SkyFogTransmittance(a_dir, a_uv) * CloudVisibility(a_uv);
	}

	float3 SunGlare(float3 a_dir, float2 a_uv, float3 a_authored)
	{
		return CelestialBody(a_dir, a_uv, a_authored) * FO4SharedData::AtmosphereData[10].z;
	}

	// Stars are dimmed by the full extinction along the view.
	float3 Stars(float3 a_dir, float2 a_uv, float3 a_authored)
	{
		return a_authored * CameraTransmittance(a_dir) * FO4SharedData::AtmosphereData[10].w * SkyFogTransmittance(a_dir, a_uv) * CloudVisibility(a_uv);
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

	float3 Cloud(float3 a_dir, float2 a_uv, float3 a_authored)
	{
		// Covered weathers keep their authored clouds with their authored sky.
		const float relight = FO4SharedData::AtmosphereData[10].y * (1.0 - FO4SharedData::AtmosphereData[15].w);
		return FogSky(a_dir, a_uv, lerp(a_authored, Retint(a_authored, CloudLight()), relight));
	}
}

#endif
