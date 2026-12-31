#ifndef FO4_ATMOSPHERE_SKY_HLSLI
#define FO4_ATMOSPHERE_SKY_HLSLI

// Sky shader consumer: the dome from the sky-view LUTs, the sun, moon and stars through the atmosphere's
// transmittance, and the 2D cloud layers relit by the same light. Needs FO4SharedData (b7) for the parameters.

#include "FO4/Atmosphere/Celestial.hlsli"
#include "FO4/Atmosphere/CloudHistory.hlsli"
#include "FO4/Atmosphere/Fog.hlsli"

namespace Atmosphere
{
	float3 CameraTransmittance(float3 a_dir)
	{
		const Params p = Current();
		return Transmittance(AtmosphereTransmittance, LinearSampler, p, CameraRadius(p), a_dir.z);
	}

	// The volumetric clouds for the reflection cube, which PostForwardSky's composite does not reach: premultiplied
	// radiance and opacity, bound only while the host renders the cube (unbound, it reads as no cloud).
	TextureCube<float4> AtmosphereCloudCube : register(t99);
	// The volumetric clouds' own opacity over the main view (y; x is their depth), this frame's history: what lies beyond
	// the atmosphere stays behind it, while the composite lets distant clouds sink into the sky's haze. Unbound
	// elsewhere, where it reads as no cloud.
	Texture2D<float2> AtmosphereCloudMask : register(t100);

	float CloudVisibility(float3 a_dir)
	{
		return 1.0 - SampleCloudHistory(AtmosphereCloudMask, LinearSampler, a_dir).y;
	}

	float3 Dome(float3 a_dir, float2 a_uv, float3 a_authored)
	{
		// Below the horizon the physical sky turns to the dark ground; the dome there is only seen in reflections and the
		// sky cube (terrain hides it), where it streaked water dark. It keeps the horizon's color, as the stock sky does.
		float3 dir = a_dir;
		dir.z = max(dir.z, 0.01);
		dir = normalize(dir);
		float3 clear = ClearSkyRadiance(dir);
		[branch] if (FarShaftsActive() && MainView(a_dir, a_uv))
		{
			uint sW, sH;
			AtmosphereSkyShadow.GetDimensions(sW, sH);
			if (sW > 0u && sH > 0u) {
				const float4 skyMod = AtmosphereSkyShadow.SampleLevel(LinearSampler, a_uv, 0);
				clear = max(clear * skyMod.a + skyMod.rgb, 0.0);
			}
		}
		const Frame f = CurrentFrame();
		const float3 physical = f.deckShare > 0.0 ? DeckSky(AtmosphereTransmittance, LinearSampler, Current(), f, dir, clear, LoadDeckUnder(AtmosphereAmbient)) : clear;
		// kShowSky interiors (e.g. Museum of Freedom) lower f.authoredShare to interiorFogVeilKeep for volumetric air,
		// while their sky dome must stay at full authored luminance rather than blending toward unbuilt interior sky LUTs.
		const float domeAuthoredShare = SharedData::InInterior ? 1.0 : f.authoredShare;
		float3 dome = FogSky(a_dir, a_uv, lerp(physical, a_authored, domeAuthoredShare));
		const float4 cloud = AtmosphereCloudCube.SampleLevel(LinearSampler, a_dir, 0);
		return dome * (1.0 - cloud.a) + cloud.rgb;
	}

	// Sun and moon billboards keep their authored brightness; the hue is the transmittance along the view. The volumetric
	// clouds and a cloud deck hide them.
	float3 CelestialBody(float3 a_dir, float2 a_uv, float3 a_authored)
	{
		return Retint(a_authored, CameraTransmittance(a_dir)) * SkyFogTransmittance(a_dir, a_uv) * CloudVisibility(a_dir) *
		       DeckVisibility(Current(), CurrentFrame(), a_dir);
	}

	float3 SunGlare(float3 a_dir, float2 a_uv, float3 a_authored)
	{
		// The sun the sky draws itself outdoors has no painted glow; glare is applied by PostProcessing GlareStrength.
		[branch] if (CurrentFrame().celestialBodies) return 0.0;
		return CelestialBody(a_dir, a_uv, a_authored);
	}

	// The sun and moon the sky draws itself outdoors (ATMOSPHERE_ROW_CELESTIAL z) on their billboards, which blend
	// additively (SRC_ALPHA, ONE) and keep the game's and Sky Sync's placement and fades in their alpha.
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
		return disc * f.sunLuminance * CameraTransmittance(a_dir) * SkyFogTransmittance(a_dir, a_uv) * CloudVisibility(a_dir) *
		       DeckVisibility(Current(), f, a_dir);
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
		const Frame f = CurrentFrame();
		const float luminance = f.moonLuminance * disc / kFullMoonTexel;
		return a_texel.rgb * luminance * CameraTransmittance(a_dir) * SkyFogTransmittance(a_dir, a_uv) * CloudVisibility(a_dir) *
		       DeckVisibility(Current(), f, a_dir);
	}

	// Stars are dimmed by the full extinction along the view.
	float3 Stars(float3 a_dir, float2 a_uv, float3 a_authored)
	{
		const Frame f = CurrentFrame();
		return a_authored * CameraTransmittance(a_dir) * f.starScale * SkyFogTransmittance(a_dir, a_uv) * CloudVisibility(a_dir) *
		       DeckVisibility(Current(), f, a_dir);
	}

	// The game's 2D cloud layers where they still draw (the weathers that keep their layers, and the fallbacks without
	// the volumetric clouds): as their author painted them (keep_layers is the one explicit authored look; CloudRelight's
	// partial relight went in W3's switch-over, review item 25).
	float3 Cloud(float3 a_dir, float2 a_uv, float3 a_authored)
	{
		return FogSky(a_dir, a_uv, a_authored);
	}
}

#endif
