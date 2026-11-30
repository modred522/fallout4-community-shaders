#ifndef FO4_ATMOSPHERE_VOLUMETRIC_CLOUDS_HLSLI
#define FO4_ATMOSPHERE_VOLUMETRIC_CLOUDS_HLSLI

// Volumetric clouds: a 2.5D layer in the manner of Horizon Zero Dawn and Nubis (Schneider 2015, 2017, 2022). A tiling
// world-anchored weather map gives each column a cloud field and a cloud type; the weather's coverage thresholds the
// field, a vertical profile per type shapes the column, and 3D noise erodes it. Lighting follows Hillaire 2016
// (energy-conserving integration) with the Jendersie and d'Eon 2023 droplet phase function and a two-stream diffusion
// term for the multiply scattered light. Distances are km.

cbuffer VolumetricClouds : register(b0)
{
	// x trace width, y trace height (a ray per 2x2 block of the history), z history width, w history height (pixels).
	float4 CloudViewport;
	// x layer bottom (km above sea level), y layer top, z planet radius (km), w trace distance limit (km).
	float4 CloudShell;
	// x coverage, y cloud type (0 stratus .. 1 cumulus), z extinction (per km at density 1), w weather map extent (km).
	float4 CloudWeather;
	// xy weather map offset (km, wind), zw detail noise offset (km); each wrapped to its tile.
	float4 CloudWind;
	// x shape noise period (km), y detail noise period (km), z detail erosion, w frame index.
	float4 CloudNoise;
	// x primary steps, y light samples, z first light step (km), w multiple scattering strength.
	float4 CloudMarch;
	// xyz camera position (km, absolute world), w opacity (weathers that keep their authored sky fade the clouds out).
	float4 CloudCamera;
	// Jendersie and d'Eon phase: x HG g, y Draine g, z Draine alpha, w Draine weight.
	float4 CloudPhase;
	// x ambient scale, y light at the base relative to the top, z pull of the game's 2D layer coverage, w scale of the
	// noise filter's footprint (1: one history pixel).
	float4 CloudLighting;
	// xy this frame's traced texel within each 2x2 block of the history, z 1 while the history is valid, w the shadow
	// map's first row.
	float4 CloudTemporal;
	// The world shadow map: xy origin (km, absolute world), z extent (km); w the cloud cube's face this frame.
	float4 CloudShadowMapView;
	// xy this frame's wind drift (km; the clouds moved by minus it), zw the shape noise's wind offset (km).
	float4 CloudMotion;
	// x edge sharpening exponent (1 off; below 1 lifts thin density so edges rise faster), y lighting model (0 isotropic
	// diffusion, 1 octaves and powder, 2 Nubis profile field), z debug view (0 off), w powder strength.
	float4 CloudShape;
	// The profile field's lighting (model 2): x the sky light's floor in the core, y the multiple scattering's floor at
	// the surface, z its extinction toward the light (away from the sun), w inside, toward the sun (the inner glow).
	float4 CloudTuning;
	// Crepuscular rays over the sky: x strength, y the march's reach (km), z its steps, w the share of the sky's light
	// the march's single scattering stands for (the rest, multiple scattering and beyond the reach, stays lit).
	float4 CloudShafts;
};

// The noise and weather textures tile: a wrapping sampler.
Texture3D<float4> CloudShapeNoise : register(t0);
Texture3D<float4> CloudDetailNoise : register(t1);
Texture2D<float4> CloudWeatherMap : register(t2);
SamplerState CloudWrapSampler : register(s0);

namespace Clouds
{
	static const float PI = 3.14159265;
	// The noise textures' sizes (VolumetricClouds.h kShapeSize, kDetailSize).
	static const float kShapeSize = 128.0, kDetailSize = 128.0;
	// This frame's coverage (the weather's, steered by the game's 2D layers); the trace sets it once per thread.
	static float g_coverage = 0.0;
	// The dimensional profile (with the 3D lumps) at the last Density call, for the lighting.
	static float g_profile = 0.0;

	float Remap(float a_value, float a_low, float a_high, float a_newLow, float a_newHigh)
	{
		return a_newLow + (a_value - a_low) / max(a_high - a_low, 1e-5) * (a_newHigh - a_newLow);
	}

	// Ray against a sphere centred at the planet's centre: the distances to its entry and exit (negative: none).
	float2 Sphere(float3 a_origin, float3 a_dir, float a_radius)
	{
		const float b = dot(a_origin, a_dir);
		const float c = dot(a_origin, a_origin) - a_radius * a_radius;
		const float d = b * b - c;
		if (d < 0.0)
			return float2(-1.0, -1.0);
		const float s = sqrt(d);
		return float2(-b - s, -b + s);
	}

	// The column at a world position (km): x how deep the point lies inside a cloud's footprint (0 at its edge, 1 in its
	// core) under the weather's coverage (the map's field is equalized, so a coverage c covers c of the columns), y the
	// cloud type, z how far the clouds here tower, w the density's variation.
	float4 Column(float2 a_xy)
	{
		const float4 map = CloudWeatherMap.SampleLevel(CloudWrapSampler, (a_xy + CloudWind.xy) / CloudWeather.w, 0);
		const float coverage = g_coverage;
		const float inside = coverage > 0.0 ? saturate((map.r - (1.0 - coverage)) / coverage) : 0.0;
		const float type = saturate(CloudWeather.y + (map.g - 0.5) * 0.6);
		return float4(inside, type, map.b, map.a);
	}

	// The dimensional profile (Nubis): how much cloud a point holds before the noise erodes it. Bases are flat; the top
	// rises with the depth into the footprint, so each cloud is a dome, highest for cumulus where the clouds tower;
	// stratus stays a thin sheet. a_height is the layer's height fraction.
	float Profile(float4 a_column, float a_height)
	{
		const float inside = a_column.x;
		[branch] if (inside <= 0.0) return 0.0;
		const float type = a_column.y;
		// The type's top as a layer fraction: stratus 0.12, stratocumulus 0.3, cumulus 0.5; towering cumulus grow to
		// 0.8 of the layer.
		const float typeTop = type < 0.5 ? lerp(0.12, 0.3, type * 2.0) : lerp(0.3, 0.5, type * 2.0 - 1.0);
		const float tower = 1.0 + 0.6 * saturate(a_column.z) * saturate(type * 2.0 - 1.0);
		const float top = min(typeTop * tower * lerp(0.4, 1.0, inside), 1.0);
		const float base = saturate(a_height / 0.04);
		const float h = saturate(a_height / max(top, 1e-3));
		// A soft gradient from the core to the edge (not a plateau): the noise erodes along all of it, which is where
		// the billows come from.
		return inside * base * (1.0 - h * h);
	}

	// Density (0..1) at a world position (km) of height fraction a_height; a_footprint (km) is the width the sample stands
	// for, which picks each noise's mip (a texel per footprint); a_cheap skips the detail erosion.
	float Density(float3 a_position, float a_height, float a_footprint, bool a_cheap)
	{
		const float4 column = Column(a_position.xy);
		const float profile = Profile(column, a_height);
		g_profile = 0.0;
		[branch] if (profile <= 0.0) return 0.0;
		// Lumps over the profile from the shape noise's billowy Worley fBm, so the domes bulge in 3D.
		const float shapeMip = max(log2(a_footprint * kShapeSize / CloudNoise.x), 0.0);
		const float4 shape = CloudShapeNoise.SampleLevel(CloudWrapSampler, (a_position + float3(CloudMotion.zw, 0.0)) / CloudNoise.x, shapeMip);
		const float lumps = shape.g * 0.625 + shape.b * 0.25 + shape.a * 0.125;
		const float base = saturate(profile * lerp(0.55, 1.3, lumps));
		g_profile = base;
		const float scale = lerp(0.75, 1.25, column.w);
		// Without the detail, the erosion's mean stands in for it.
		[branch] if (a_cheap || base <= 0.0) return pow(saturate(Remap(base, 0.7 * CloudNoise.z, 1.0, 0.0, 1.0)), CloudShape.x) * scale;
		const float detailMip = max(log2(a_footprint * kDetailSize / CloudNoise.y), 0.0);
		const float4 detail = CloudDetailNoise.SampleLevel(CloudWrapSampler, (a_position + float3(CloudWind.zw, 0.0)) / CloudNoise.y, detailMip);
		// Nubis Cubed's composite: billows rounder (lower frequency) toward the edge, wisps finer toward it; cumulus
		// above their base billow, bases and stratus are wispy.
		const float billows = lerp(detail.r, detail.g, pow(base, 0.25));
		const float wisps = lerp(detail.a, detail.b, base);
		const float noise = lerp(wisps, billows, saturate((column.y - 0.25) * 2.0) * saturate(a_height * 8.0));
		// Erosion (Schneider 2015): the noise's low values eat the profile's thin parts. Nubis Cubed then sharpens the
		// density with a power below one: thin margins fill in, so the outline rises over a shorter distance and reads
		// crisp at the trace's resolution.
		return pow(saturate(Remap(base, (1.0 - noise) * CloudNoise.z, 1.0, 0.0, 1.0)), CloudShape.x) * scale;
	}

	float HenyeyGreenstein(float a_g, float a_cos)
	{
		const float g2 = a_g * a_g;
		return (1.0 - g2) / (4.0 * PI * pow(max(1.0 + g2 - 2.0 * a_g * a_cos, 1e-4), 1.5));
	}

	// Jendersie and d'Eon 2023: a Henyey-Greenstein lobe for the forward peak and Draine's for the rest.
	float Phase(float a_cos, float a_gScale)
	{
		const float gHG = CloudPhase.x * a_gScale, gD = CloudPhase.y * a_gScale, alpha = CloudPhase.z, weight = CloudPhase.w;
		const float g2 = gD * gD;
		const float draine = (1.0 - g2) / (4.0 * PI * pow(max(1.0 + g2 - 2.0 * gD * a_cos, 1e-4), 1.5)) *
		                     (1.0 + alpha * a_cos * a_cos) / (1.0 + alpha * (1.0 + 2.0 * g2) / 3.0);
		return lerp(HenyeyGreenstein(gHG, a_cos), draine, weight);
	}
}

#endif
