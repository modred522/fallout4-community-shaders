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
	// xy weather map offset (km, wind), zw detail noise offset (km).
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
	// Cloud bodies: x blend from the smooth coverage field to the cell map, y the coverage inside a body (fair weather),
	// z the tops' scale.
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
	// The shape noise's frequency on the cloud bodies, relative to its period.
	static const float kBodyShapeScale = 3.0;
	// The share of the sky the bodies' cells take, per unit of coverage.
	static const float kBodyCoverageScale = 2.0;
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

	// Cloud bodies' vertical profile: a flat base at the layer's bottom and a top that falls from the core to the
	// outline (a dome for cumulus, flat for stratus), each cloud taller or lower; the top's last 40 percent is a ramp the
	// shape noise carves, so the profile is an envelope, not the cloud's surface.
	float BodyGradient(float a_height, float a_type, float a_depth, float a_variation)
	{
		const float typeTop = a_type < 0.5 ? lerp(0.15, 0.35, a_type * 2.0) : lerp(0.35, 0.9, a_type * 2.0 - 1.0);
		const float domed = saturate(a_type * 2.0 - 1.0);
		// Cumulus rise with their depth (small clouds stay low, the cores of large ones tower); stratus stay flat.
		const float top = saturate(typeTop * CloudShape.z * lerp(0.7, 1.15, a_variation) * lerp(1.0, saturate(a_depth * (2.0 - a_depth)), domed));
		// The base: about level across the sky (the condensation level), a little higher or lower per cloud.
		const float bottom = 0.04 * a_variation;
		const float base = saturate(Remap(a_height, bottom, bottom + 0.05, 0.0, 1.0));
		const float h = saturate(a_height / max(top, 1e-3));
		// A soft fall from the base to the top (not a plateau): the noise erodes along all of it.
		return base * (1.0 - h * h);
	}

	// The column at a world position (km): x its coverage, y its type, z its depth into a cloud body, w the body's own
	// variation. The smooth field raises and lowers the weather's coverage so the sky has clearer stretches and denser
	// groups; the cell map (CloudShape.x) instead covers the coverage's share of the sky with distinct clouds, 0 at the
	// outlines and 1 at the cores. The noise erosion below applies the coverage once (Nubis).
	// The body field's quantiles (33 knots, SkinTests/c1_proto.py on noise_proto.weather_field, the same field as
	// CloudNoiseCS.hlsl BodyField): the field value above which the share q of the map lies is the knot at 1 - q.
	// Regenerate after any change to BodyField.
	static const float kBodyQuantiles[33] = { -0.0292, 0.1258, 0.1607, 0.1840, 0.2024, 0.2188, 0.2332, 0.2464, 0.2587, 0.2705, 0.2819, 0.2935, 0.3049, 0.3167, 0.3288, 0.3411, 0.3540, 0.3671, 0.3809, 0.3951, 0.4101, 0.4258, 0.4421, 0.4596, 0.4781, 0.4981, 0.5207, 0.5461, 0.5757, 0.6126, 0.6617, 0.7408, 1.1284 };

	float BodyThreshold(float a_coverage)
	{
		const float k = saturate(1.0 - a_coverage) * 32.0;
		const int i = min((int)k, 31);
		return lerp(kBodyQuantiles[i], kBodyQuantiles[i + 1], k - i);
	}

	float4 Column(float2 a_xy)
	{
		const float4 map = CloudWeatherMap.SampleLevel(CloudWrapSampler, (a_xy + CloudWind.xy) / CloudWeather.w, 0);
		const float coverage = g_coverage;
		const float field = saturate(coverage + (map.r - 0.5) * 0.7 * saturate(coverage * 3.0)) * saturate(coverage * 8.0);
		// Depth into a body: 0 at its outline (the field value that covers the coverage's share of the sky), 1 well
		// inside, linear in the field (about linear in the distance from the outline, so the tops dome).
		// The bodies' cells cover twice the coverage's share: the shape noise's erosion leaves about half of them.
		const float depth = saturate((map.b * 1.2 - 0.05 - BodyThreshold(saturate(coverage * kBodyCoverageScale))) / 0.35);
		// Inside the bodies the coverage stays below one (CloudShape.y, rising with the weather's coverage: cloudier skies
		// have more solid clouds), so the shape noise still carves every surface; it rises over the outer third and is
		// zero between the clouds.
		const float body = (CloudShape.y + 0.5 * saturate(coverage - 0.3)) * saturate(depth * 3.0);
		const float type = saturate(CloudWeather.y + (map.g - 0.5) * 0.6);
		return float4(lerp(field, body, CloudShape.x), type, depth, map.a);
	}

	// Density (0..1) at a world position (km) of height fraction a_height; a_footprint (km) is the width the sample stands
	// for, which picks each noise's mip (a texel per footprint); a_cheap skips the detail erosion.
	float Density(float3 a_position, float a_height, float a_footprint, bool a_cheap)
	{
		const float4 column = Column(a_position.xy);
		[branch] if (column.x <= 0.0) return 0.0;
		const float gradient = lerp(HeightGradient(a_height, column.y), BodyGradient(a_height, column.y, column.z, column.w), CloudShape.x);
		[branch] if (gradient <= 0.0) return 0.0;
		// The cloud bodies take the shape noise at a finer scale than their own (its billows inside each cloud); the smooth
		// field's clouds are the noise's own blobs.
		const float shapePeriod = CloudNoise.x / lerp(1.0, kBodyShapeScale, CloudShape.x);
		const float shapeMip = max(log2(a_footprint * kShapeSize / shapePeriod), 0.0);
		const float4 shape = CloudShapeNoise.SampleLevel(CloudWrapSampler, a_position / shapePeriod, shapeMip);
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
		return saturate(Remap(base, modifier * CloudNoise.z, 1.0, 0.0, 1.0));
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
