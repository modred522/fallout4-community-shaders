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
	// x edge sharpening exponent (1 off; below 1 lifts thin density so edges rise faster), yzw reserved.
	float4 CloudShape;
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
	static const float kShapeSize = 128.0, kDetailSize = 32.0;
	// This frame's coverage (the weather's, steered by the game's 2D layers); the trace sets it once per thread.
	static float g_coverage = 0.0;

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

	// The vertical profile of a cloud type over the layer's height fraction (HZD's density height gradients):
	// stratus a thin low sheet, stratocumulus a deeper band, cumulus a tall tower with a flat base.
	float HeightGradient(float a_height, float a_type)
	{
		const float stratus = saturate(Remap(a_height, 0.0, 0.08, 0.0, 1.0)) * saturate(Remap(a_height, 0.15, 0.25, 1.0, 0.0));
		const float stratocumulus = saturate(Remap(a_height, 0.0, 0.2, 0.0, 1.0)) * saturate(Remap(a_height, 0.4, 0.6, 1.0, 0.0));
		const float cumulus = saturate(Remap(a_height, 0.0, 0.1, 0.0, 1.0)) * saturate(Remap(a_height, 0.65, 0.95, 1.0, 0.0));
		return a_type < 0.5 ? lerp(stratus, stratocumulus, a_type * 2.0) : lerp(stratocumulus, cumulus, a_type * 2.0 - 1.0);
	}

	// The column's coverage and type at a world position (km): the weather's coverage, raised and lowered by the map's
	// field so the sky has clear stretches and denser groups; the noise erosion below applies it once (Nubis).
	float2 Column(float2 a_xy)
	{
		const float4 map = CloudWeatherMap.SampleLevel(CloudWrapSampler, (a_xy + CloudWind.xy) / CloudWeather.w, 0);
		const float coverage = g_coverage;
		const float column = saturate(coverage + (map.r - 0.5) * 0.7 * saturate(coverage * 3.0)) * saturate(coverage * 8.0);
		const float type = saturate(CloudWeather.y + (map.g - 0.5) * 0.6);
		return float2(column, type);
	}

	// Density (0..1) at a world position (km) of height fraction a_height; a_footprint (km) is the width the sample stands
	// for, which picks each noise's mip (a texel per footprint); a_cheap skips the detail erosion.
	float Density(float3 a_position, float a_height, float a_footprint, bool a_cheap)
	{
		const float2 column = Column(a_position.xy);
		[branch] if (column.x <= 0.0) return 0.0;
		const float gradient = HeightGradient(a_height, column.y);
		[branch] if (gradient <= 0.0) return 0.0;
		const float shapeMip = max(log2(a_footprint * kShapeSize / CloudNoise.x), 0.0);
		const float4 shape = CloudShapeNoise.SampleLevel(CloudWrapSampler, (a_position + float3(CloudMotion.zw, 0.0)) / CloudNoise.x, shapeMip);
		const float lowFrequency = shape.g * 0.625 + shape.b * 0.25 + shape.a * 0.125;
		float base = saturate(Remap(shape.r, -(1.0 - lowFrequency), 1.0, 0.0, 1.0)) * gradient;
		// Coverage erosion: thin cover keeps only the cores.
		base = saturate(Remap(base, 1.0 - column.x, 1.0, 0.0, 1.0)) * column.x;
		[branch] if (a_cheap || base <= 0.0) return base;
		const float detailMip = max(log2(a_footprint * kDetailSize / CloudNoise.y), 0.0);
		const float3 detail = CloudDetailNoise.SampleLevel(CloudWrapSampler, (a_position + float3(CloudWind.zw, 0.0)) / CloudNoise.y, detailMip).rgb;
		const float highFrequency = detail.r * 0.625 + detail.g * 0.25 + detail.b * 0.125;
		// Wispy at the base, billowy above.
		const float modifier = lerp(highFrequency, 1.0 - highFrequency, saturate(a_height * 8.0));
		// Nubis Cubed sharpens the eroded density with a power below one: thin margins fill in, so the outline rises
		// over a shorter distance and reads crisp at the trace's resolution.
		return pow(saturate(Remap(base, modifier * CloudNoise.z, 1.0, 0.0, 1.0)), CloudShape.x);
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
