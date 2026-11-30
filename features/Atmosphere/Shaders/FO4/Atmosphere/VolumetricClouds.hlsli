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
	// z the tops' scale, w the time of day's convection (0.35 at night, 1 in the afternoon).
	float4 CloudShape;
	// Cloud types: x the fragments between the bodies (scale of the fair-weather field's coverage there); the middle layer
	// (altocumulus): y its cloudlets' spacing (km), z the share of the sky its patches cover, w its rows (undulatus).
	float4 CloudTypes;
};

// The noise and weather textures tile: a wrapping sampler.
Texture3D<float4> CloudShapeNoise : register(t0);
Texture3D<float4> CloudDetailNoise : register(t1);
Texture2D<float4> CloudWeatherMap : register(t2);
// The cloud bodies' heights: R base offset, G convective strength (CloudNoiseCS.hlsl CS_CloudWeatherMap).
Texture2D<float4> CloudProfileMap : register(t10);
SamplerState CloudWrapSampler : register(s0);

namespace Clouds
{
	static const float PI = 3.14159265;
	// The noise textures' sizes (VolumetricClouds.h kShapeSize, kDetailSize).
	static const float kShapeSize = 128.0, kDetailSize = 32.0;
	// The shape noise's frequency on the cloud bodies, relative to its period.
	static const float kBodyShapeScale = 3.0;
	// The share of the sky the bodies' cells take: 1 - (1 - c)^5, none at no coverage, about 0.83 for fair weather (0.3)
	// and 0.92 when cloudy (0.4), so broken cloud keeps its gaps; the shape noise's erosion leaves well under half of it.
	float BodyShare(float a_coverage)
	{
		const float clear = 1.0 - saturate(a_coverage);
		return 1.0 - clear * clear * clear * clear * clear;
	}
	// The cloud bodies' layer: from the shell's bottom up to this many km (bases up to 0.5 km up, towers to about 5.5 km
	// deep), each body within its own base and top (the vertical profile method of Nubis, Schneider 2022).
	static const float kBodyLayerHeight = 6.0;

	// The top of the layer the trace marches (km above sea level).
	float LayerTop()
	{
		return CloudShape.x > 0.5 ? max(CloudShell.y, CloudShell.x + kBodyLayerHeight) : CloudShell.y;
	}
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
	// A body's own vertical range (km above the shell's bottom): x base, y depth (its envelope, about twice the visible
	// cloud: the coverage rises from a body's outline to its core and the profile falls toward the top, so only the core
	// reaches up and the clouds dome, Schneider 2015). Bases sit level within a group of clouds. The species follow the
	// cloud's size (a_profile.z, 0.1 for the smallest cells to 1 for the largest): small cells make low, flat humilis,
	// middle ones mediocris, and only the largest grow tall, towering (congestus) where the convection is strong; the
	// convection follows its field and the time of day (CloudShape.w: low in the morning, strongest in the afternoon,
	// flattening toward evening). Size-blind envelopes raised the small cells into a crowd of pillars.
	float2 BodyRange(float a_type, float a_variation, float3 a_profile)
	{
		const float base = 0.12 * a_profile.x;
		const float size = a_profile.z;
		const float convection = saturate(a_profile.y * (0.3 + 0.9 * CloudShape.w));
		const float stratus = lerp(0.4, 0.8, a_variation);
		const float stratocumulus = lerp(0.8, 1.8, 0.5 * (size + a_variation));
		const float tower = 1.0 + 0.7 * smoothstep(0.7, 1.0, convection) * smoothstep(0.75, 1.0, size) * smoothstep(0.6, 0.95, a_variation);
		const float cumulus = lerp(0.7, 3.2, size * lerp(0.6, 1.0, convection)) * lerp(0.85, 1.15, a_variation) * tower;
		const float depth = a_type < 0.5 ? lerp(stratus, stratocumulus, a_type * 2.0) : lerp(stratocumulus, cumulus, a_type * 2.0 - 1.0);
		return float2(base, depth * CloudShape.z);
	}

	// A body's vertical profile over its own height fraction, by type: a flat base rising over at least 0.25 km (a sharper
	// floor bands into rings between the steps), then a fall to the top, 1 - h^p, the flatter the more stratiform (Nubis
	// blends type gradients, HDRP looks them up by type and height; WMO: cumulus dome, stratocumulus and stratus are flat
	// topped decks and sheets). Under the coverage's erosion the tops reach h = c^(1/p): with p = 2 (cumulus) only a
	// body's core reaches far up, so small clouds stay low and large ones dome; p of about 3.5 (stratocumulus) and 8
	// (stratus) keep the tops level across a body and round only its edges. A plateau (Nubis' trapezoids) raised small
	// clouds into pillars and large ones into mesas, as the coverage here rises from a body's outline to its core.
	float BodyGradient(float a_fraction, float a_depth, float a_type)
	{
		const float base = saturate(a_fraction * a_depth / max(0.08 * a_depth, 0.25));
		const float h = saturate(a_fraction);
		const float h2 = h * h, h4 = h2 * h2;
		const float stratocumulus = lerp(1.0 - h2, 1.0 - h4, 0.7);
		const float profile = a_type < 0.5 ? lerp(1.0 - h4 * h4, stratocumulus, a_type * 2.0) : lerp(stratocumulus, 1.0 - h2, a_type * 2.0 - 1.0);
		return base * profile;
	}

	// How much the shape noise shapes a type (x) and how much the detail erodes it (y), relative to cumulus (HDRP's
	// presets, shape and erosion factors: sparse 0.95 and 0.8, cloudy 0.9 and 0.8, overcast 0.5 and 0.5, the shape factor
	// taken to 0.1..1): stratus are smoother, more even sheets.
	float2 TypeShaping(float a_type)
	{
		return a_type < 0.5 ? lerp(float2(0.58, 0.62), float2(0.95, 1.0), a_type * 2.0) : lerp(float2(0.95, 1.0), float2(1.0, 1.0), a_type * 2.0 - 1.0);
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

	float4 Column(float2 a_xy, out float a_field)
	{
		const float4 map = CloudWeatherMap.SampleLevel(CloudWrapSampler, (a_xy + CloudWind.xy) / CloudWeather.w, 0);
		const float coverage = g_coverage;
		const float field = saturate(coverage + (map.r - 0.5) * 0.7 * saturate(coverage * 3.0)) * saturate(coverage * 8.0);
		// Depth into a body: 0 at its outline (the field value that covers the coverage's share of the sky), 1 well
		// inside, linear in the field (about linear in the distance from the outline) and rising over most of a large
		// body, so its top domes instead of levelling off into a mesa.
		const float depth = saturate((map.b * 1.2 - 0.05 - BodyThreshold(BodyShare(coverage))) / 0.5);
		// Inside the bodies the coverage stays below one (CloudShape.y, rising with the weather's coverage: cloudier skies
		// have more solid clouds), so the shape noise still carves every surface; it rises smoothly from the outline to
		// the core (the clouds dome) and is zero between them.
		const float body = (CloudShape.y + 0.5 * saturate(coverage - 0.3)) * smoothstep(0.0, 1.0, depth);
		const float type = saturate(CloudWeather.y + (map.g - 0.5) * 0.6);
		// The fragments between the bodies take the fair-weather field (its coverage at most 0.3) whatever the weather:
		// cloudier skies add and fill bodies, not a deck of fragments (the full field closed toward overcast).
		const float fair = min(coverage, 0.3);
		a_field = saturate(fair + (map.r - 0.5) * 0.7 * saturate(fair * 3.0)) * saturate(fair * 8.0);
		return float4(lerp(field, body, CloudShape.x), type, depth, map.a);
	}

	float3 ColumnProfile(float2 a_xy)
	{
		return CloudProfileMap.SampleLevel(CloudWrapSampler, (a_xy + CloudWind.xy) / CloudWeather.w, 0).rgb;
	}

	// The shape noise at a period (km) over a profile, eroded by a coverage (Schneider 2015): thin cover keeps only the
	// noise's cores.
	float ShapeBase(float3 a_position, float a_footprint, float a_period, float a_gradient, float a_coverage, float a_shapeFactor)
	{
		const float mip = max(log2(a_footprint * kShapeSize / a_period), 0.0);
		const float4 shape = CloudShapeNoise.SampleLevel(CloudWrapSampler, a_position / a_period, mip);
		const float lowFrequency = shape.g * 0.625 + shape.b * 0.25 + shape.a * 0.125;
		// The shape factor fades the noise toward 1 (HDRP): smoother, more even clouds.
		const float noise = lerp(1.0, saturate(Remap(shape.r, -(1.0 - lowFrequency), 1.0, 0.0, 1.0)), a_shapeFactor);
		const float base = noise * a_gradient;
		return saturate(Remap(base, 1.0 - a_coverage, 1.0, 0.0, 1.0)) * a_coverage;
	}

	// The middle layer (altocumulus, 2 to 6 km): a thin layer of small cloudlets, regular but not a lattice, in rows or
	// waves, in patches; thin and translucent (WMO's International Cloud Atlas). Following the references: Nubis (2015)
	// and HDRP draw the middle and high clouds apart from the low layer's volume; the cloudlets are placed by a cellular
	// pattern in noise space (jittered F1 cells, Houdini's sky field patterns), sized by their angular width (1 to 5
	// degrees above 30 degrees elevation: 0.15 to 0.7 km at this height), their positions warped by low-frequency noise
	// so no lattice or polygon shows, and only their edges eroded. Each cloudlet is a flattened ellipsoid, flat below and
	// domed above, larger where its patch is denser, so a patch's core closes into a sheet with cracks (stratiformis,
	// perlucidus) and its edges break into scattered small cloudlets (floccus).
	static const float kMidBase = 4.1, kMidDepth = 0.45;  // km above sea level, km
	static const float kMidDensity = 0.15;                // thin, translucent: an optical depth of a few through a cloudlet
	static const float kMidRowCells = 3.0;                // the rows' wavelength in cloudlets (1 to 2 km, WMO undulatus)

	// A hash of a 2D lattice point (Hoskins' hash without sine): three values in 0..1.
	float3 Hash32(float2 a_p)
	{
		float3 p = frac(a_p.xyx * float3(0.1031, 0.1030, 0.0973));
		p += dot(p, p.yxz + 33.33);
		return frac((p.xxy + p.yzz) * p.zyx);
	}

	float MidLayer(float3 a_position, float a_footprint, float a_fraction)
	{
		// The layer drifts with the wind's map offset, which wraps at the map's extent: so do its lattice and noise.
		const float2 xy = a_position.xy + CloudWind.xy;
		const float patch = CloudWeatherMap.SampleLevel(CloudWrapSampler, xy / CloudWeather.w + float2(0.37, 0.61), 0).r;
		const float cover = saturate((patch - (1.0 - CloudTypes.z)) / 0.15);
		[branch] if (cover <= 0.0) return 0.0;
		const float cells = max(round(CloudWeather.w / CloudTypes.y), 1.0);
		const float cell = CloudWeather.w / cells;
		const float warpPeriod = CloudWeather.w / 10.0;
		const float4 shape = CloudShapeNoise.SampleLevel(CloudWrapSampler, float3(xy, a_position.z) / warpPeriod, max(log2(a_footprint * kShapeSize / warpPeriod), 0.0));
		const float2 q = xy / cell + (shape.gb - 0.5) * 1.2;
		// The rows' wave vector in whole waves per map extent, so they wrap with it: about kMidRowCells cloudlets apart.
		const float2 rowWaves = round(float2(0.8, 0.6) * cells / kMidRowCells);
		const float2 base = floor(q), local = q - base;
		float best = 0.0;
		[unroll] for (int y = -1; y <= 1; ++y)
		{
			[unroll] for (int x = -1; x <= 1; ++x)
			{
				const float2 index = base + float2(x, y);
				const float3 h = Hash32(index - cells * floor(index / cells) + 17.0);
				const float2 center = float2(x, y) + 0.5 + (h.xy - 0.5) * 0.8;
				// In rows: the cloudlets swell along the crests and shrink between them.
				const float row = 0.5 + 0.5 * cos(2.0 * PI * dot(base + center, rowWaves) / cells);
				const float radius = lerp(0.35, 0.55, h.z) * lerp(0.5, 1.3, cover) * lerp(1.0, lerp(0.1, 1.25, row * row), CloudTypes.w);
				// Flattened: half as thick as wide, the base flatter than the top; bases vary a little.
				const float halfHeight = radius * cell * 0.5 / kMidDepth;
				const float centre = 0.3 + (h.x - 0.5) * 0.15;
				const float dz = (a_fraction - centre) / (halfHeight * (a_fraction < centre ? 0.6 : 1.0));
				const float d = length(float2(length(center - local) / radius, dz));
				best = max(best, saturate(1.0 - d * d));
			}
		}
		// Lumpy: the shape noise's Perlin-Worley carves the cloudlets a little.
		return saturate(Remap(best, 0.35 * (1.0 - shape.r), 1.0, 0.0, 1.0)) * sqrt(cover);
	}

	// Density (0..1) at a world position (km) of height fraction a_height (the smooth field's shell); a_footprint (km) is
	// the width the sample stands for, which picks each noise's mip (a texel per footprint); a_cheap skips the detail
	// erosion.
	float Density(float3 a_position, float a_height, float a_footprint, bool a_cheap)
	{
		float field;
		const float4 column = Column(a_position.xy, field);
		const float2 shaping = TypeShaping(column.y);
		float base = 0.0, scale = 1.0, height = a_height, erosionScale = 1.0, detailPeriod = CloudNoise.y;
		[branch] if (CloudShape.x < 0.5)
		{
			[branch] if (column.x <= 0.0) return 0.0;
			const float gradient = HeightGradient(a_height, column.y);
			[branch] if (gradient <= 0.0) return 0.0;
			base = ShapeBase(a_position, a_footprint, CloudNoise.x, gradient, column.x, 1.0);
		}
		else
		{
			// The bodies, within their own vertical range; the detail's wisps and billows follow its height fraction.
			[branch] if (column.x > 0.0)
			{
				const float3 profile = ColumnProfile(a_position.xy);
				const float2 range = BodyRange(column.y, column.w, profile);
				const float h = (a_position.z - CloudShell.x - range.x) / max(range.y, 1e-3);
				[branch] if (h >= 0.0 && h < 1.0)
				{
					// The bodies take the shape noise at a finer scale than their own (its billows inside each cloud).
					base = ShapeBase(a_position, a_footprint, CloudNoise.x / kBodyShapeScale, BodyGradient(h, range.y, column.y), column.x, shaping.x);
					erosionScale = shaping.y;
					height = h;
					// Small clouds are thinner too (a solid little block otherwise).
					scale = lerp(0.6, 1.0, saturate((profile.z - 0.15) / 0.6));
				}
			}
			// The fragments between and about the bodies (cumulus humilis and fractus): the smooth coverage field and the
			// shape noise at its own scale over the old layer's type profile, as the clouds were before the bodies. HDRP's
			// sparse preset and Nubis make fragments the same way, from the main shape noise at low coverage; a separate
			// thin layer of them read as a decal, and the bodies' finer noise in a thin domed layer as messy bits.
			[branch] if (CloudTypes.x > 0.0 && base * scale < 1.0)
			{
				const float legacy = (a_position.z - CloudShell.x) / max(CloudShell.y - CloudShell.x, 1e-3);
				[branch] if (legacy > 0.0 && legacy < 1.0)
				{
					const float fragment = ShapeBase(a_position, a_footprint, CloudNoise.x, HeightGradient(legacy, column.y), saturate(field * CloudTypes.x), 1.0);
					if (fragment > base * scale) {
						base = fragment;
						scale = 1.0;
						height = legacy;
						erosionScale = 1.0;
					}
				}
			}
			// The middle layer, eroded at its edges by a finer detail.
			[branch] if (CloudTypes.z > 0.0)
			{
				const float m = (a_position.z - kMidBase) / kMidDepth;
				[branch] if (m > 0.0 && m < 1.0)
				{
					const float mid = MidLayer(a_position, a_footprint, m);
					if (mid * kMidDensity > base * scale) {
						base = mid;
						scale = kMidDensity;
						height = m;
						erosionScale = 0.5;
						detailPeriod = CloudNoise.y * 0.5;
					}
				}
			}
		}
		[branch] if (a_cheap || base <= 0.0) return base * scale;
		const float detailMip = max(log2(a_footprint * kDetailSize / detailPeriod), 0.0);
		const float3 detail = CloudDetailNoise.SampleLevel(CloudWrapSampler, (a_position + float3(CloudWind.zw, 0.0)) / detailPeriod, detailMip).rgb;
		const float highFrequency = detail.r * 0.625 + detail.g * 0.25 + detail.b * 0.125;
		// Wispy at the base, billowy above; the erosion is stronger toward the base, so the undersides break up into ragged
		// wisps instead of one smooth floor.
		const float modifier = lerp(highFrequency, 1.0 - highFrequency, saturate(height * 8.0));
		const float erosion = CloudNoise.z * erosionScale * (1.0 + 0.8 * (1.0 - saturate(height * 6.0)));
		return saturate(Remap(base, modifier * erosion, 1.0, 0.0, 1.0)) * scale;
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
