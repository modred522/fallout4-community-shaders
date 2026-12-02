#ifndef FO4_ATMOSPHERE_SKY_HLSLI
#define FO4_ATMOSPHERE_SKY_HLSLI

// Sky shader consumer: the dome from the sky-view LUTs, the sun, moon and stars through the atmosphere's
// transmittance, and the 2D cloud layers relit by the same light. Needs FO4SharedData (b7) for the parameters.

#include "FO4/Atmosphere/Celestial.hlsli"
#include "FO4/Atmosphere/CloudHistory.hlsli"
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
		const Frame f = CurrentFrame();
		const float3 sun = SkyView(AtmosphereSkyView, LinearSampler, p, a_dir, f.skySun, 0.0) * f.sunIlluminance;
		const float3 moon = SkyView(AtmosphereSkyView, LinearSampler, p, a_dir, f.moonDirection, 1.0) * f.moonIlluminance;
		return (sun + moon) * f.skyRadianceScale + f.airglow;
	}

	// The volumetric clouds for the reflection cube, which PostForwardSky's composite does not reach: premultiplied
	// radiance and opacity, bound only while the host renders the cube (unbound, it reads as no cloud).
	TextureCube<float4> AtmosphereCloudCube : register(t99);
	// The volumetric clouds' own opacity over the main view (y; x is their depth), this frame's history: what lies beyond
	// the atmosphere stays behind it, while the composite lets distant clouds sink into the sky's haze. Unbound
	// elsewhere, where it reads as no cloud.
	Texture2D<float2> AtmosphereCloudMask : register(t100);

	float CloudVisibility(float3 a_dir, float2 a_uv)
	{
		return 1.0 - AtmosphereCloudMask.SampleLevel(LinearSampler, CloudHistoryUV(a_dir, a_uv, CurrentFrame().cloudUnjittered), 0).y;
	}

	float3 Dome(float3 a_dir, float2 a_uv, float3 a_authored)
	{
		// Below the horizon the physical sky turns to the dark ground; the dome there is only seen in reflections and the
		// sky cube (terrain hides it), where it streaked water dark. It keeps the horizon's color, as the stock sky does.
		float3 dir = a_dir;
		dir.z = max(dir.z, 0.01);
		dir = normalize(dir);
		float3 dome = FogSky(a_dir, a_uv, lerp(SkyRadiance(dir), a_authored, CurrentFrame().authoredShare));
		const float4 cloud = AtmosphereCloudCube.SampleLevel(LinearSampler, a_dir, 0);
		return dome * (1.0 - cloud.a) + cloud.rgb;
	}

	// Sun and moon billboards keep their authored brightness; the hue is the transmittance along the view. The volumetric
	// clouds hide them.
	float3 CelestialBody(float3 a_dir, float2 a_uv, float3 a_authored)
	{
		return Retint(a_authored, CameraTransmittance(a_dir)) * SkyFogTransmittance(a_dir, a_uv) * CloudVisibility(a_dir, a_uv);
	}

	float3 SunGlare(float3 a_dir, float2 a_uv, float3 a_authored)
	{
		// The sun the sky draws itself has no painted glow.
		[branch] if (CurrentFrame().celestialBodies) return 0.0;
		return CelestialBody(a_dir, a_uv, a_authored) * CurrentFrame().sunGlare;
	}

	// The sun and moon the sky draws itself (the W0.3 review, ATMOSPHERE_ROW_CELESTIAL z) on their billboards, which
	// blend additively (SRC_ALPHA, ONE) and keep the game's and Sky Sync's placement and fades in their alpha.
	bool DrawsCelestialBodies()
	{
		return CurrentFrame().celestialBodies;
	}

	// The limb-darkened disc at the measured sunlight's luminance, through the atmosphere's transmittance, the sky's fog
	// and the volumetric clouds. Not in the reflection cube: its surfaces take the sun's highlight from their lighting.
	float3 Sun(float3 a_dir, float2 a_uv, bool a_inReflection)
	{
		const Frame f = CurrentFrame();
		// Before any branch: the disc's edge takes the angle's screen derivative.
		const float3 disc = Celestial::Disc(a_dir, f.sunDisc, f.sunRadius);
		[branch] if (a_inReflection || !any(disc > 0.0)) return 0.0;
		return disc * f.sunLuminance * CameraTransmittance(a_dir) * SkyFogTransmittance(a_dir, a_uv) * CloudVisibility(a_dir, a_uv);
	}

	// The game's phase texture at the luminance of the moonlight the game casts, through the same atmosphere, fog and
	// clouds as the sun, without the glow the texture paints around its disc (alpha below a third there, one on the
	// disc). Not in the reflection cube.
	float3 Moon(float3 a_dir, float2 a_uv, float4 a_texel, bool a_inReflection)
	{
		// The vanilla full moon's mean over its disc (Textures\Sky\Secunda_full.dds), so the full moon averages the row's
		// luminance.
		const float kFullMoonTexel = 0.79;
		const float disc = smoothstep(0.4, 0.6, a_texel.a);
		[branch] if (a_inReflection || disc <= 0.0) return 0.0;
		const float luminance = CurrentFrame().moonLuminance * disc / kFullMoonTexel;
		return a_texel.rgb * luminance * CameraTransmittance(a_dir) * SkyFogTransmittance(a_dir, a_uv) * CloudVisibility(a_dir, a_uv);
	}

	// Stars are dimmed by the full extinction along the view.
	float3 Stars(float3 a_dir, float2 a_uv, float3 a_authored)
	{
		return a_authored * CameraTransmittance(a_dir) * CurrentFrame().starScale * SkyFogTransmittance(a_dir, a_uv) * CloudVisibility(a_dir, a_uv);
	}

	// Light reaching the clouds: the sun and moon through the atmosphere plus the sky's irradiance from above.
	float3 CloudLight()
	{
		const Params p = Current();
		const Frame f = CurrentFrame();
		const float r = CameraRadius(p);
		const float3 direct = f.sunIlluminance * SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, f.skySun.z) +
		                      f.moonIlluminance * SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, f.moonDirection.z);
		const float3 up = float3(0.0, 0.0, 1.0);
		const float3 sky = SkyView(AtmosphereSkyView, LinearSampler, p, up, f.skySun, 0.0) * f.sunIlluminance +
		                   SkyView(AtmosphereSkyView, LinearSampler, p, up, f.moonDirection, 1.0) * f.moonIlluminance;
		return direct + sky * PI;
	}

	float3 Cloud(float3 a_dir, float2 a_uv, float3 a_authored)
	{
		// Covered weathers keep their authored clouds with their authored sky.
		const Frame f = CurrentFrame();
		const float relight = f.cloudRelight * (1.0 - f.authoredShare);
		return FogSky(a_dir, a_uv, lerp(a_authored, Retint(a_authored, CloudLight()), relight));
	}
}

#endif
