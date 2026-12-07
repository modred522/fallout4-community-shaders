// Volumetric cloud noise and weather textures, built once on the GPU (Schneider 2015, "The Real-Time Volumetric
// Cloudscapes of Horizon Zero Dawn"): every texture tiles, so the shapes repeat seamlessly over the world.
//   CS_CloudShapeNoise   128^3 RGBA8: R Perlin-Worley, GBA Worley fBm at rising frequencies (the base shape).
//   CS_CloudBillowNoise  128^3 R8: HDRP's Perlin-Worley (the cumulus' shape under CloudShapeNoise, W4.A1).
//   CS_CloudDetailNoise   64^3 RGBA8: RGB Worley fBm at rising frequencies (the edge erosion).
//   CS_CloudWeatherMap   512^2 RGBA8: R the smooth cloud field (coverage thresholds it), G the cloud type field, B the
//                        cloud bodies' cell field (raw), A each body's variation.

cbuffer CloudNoise : register(b0)
{
	// x texture size (texels per side), y seed, z first slice (the shape noise builds in slabs); w 1 (the weather map, the
	// W0 review's FixCloudCellSize) averages a cloud's size over the cells instead of taking the strongest cell's.
	float4 Params;
};

RWTexture3D<float4> OutNoise3D : register(u0);
RWTexture2D<float4> OutNoise2D : register(u1);
// The cloud bodies' heights (CS_CloudWeatherMap): R base offset, G convective strength, B the cloud's size; A the
// stratocumulus elements (ElementField, weather framework W4.3).
RWTexture2D<float4> OutProfile2D : register(u2);
// HDRP's Perlin-Worley (CS_CloudBillowNoise).
RWTexture3D<float> OutBillows3D : register(u3);

float3 Hash33Seed(float3 a_p, float a_seed)
{
	a_p = frac(a_p * float3(0.1031, 0.1030, 0.0973) + a_seed * 0.0137);
	a_p += dot(a_p, a_p.yxz + 33.33);
	return frac((a_p.xxy + a_p.yxx) * a_p.zyx);
}

float3 Hash33(float3 a_p)
{
	return Hash33Seed(a_p, Params.y);
}

// A positive modulo: lattice coordinates below zero wrap to the tile's far side.
float3 Wrap(float3 a_x, float a_period)
{
	return a_x - floor(a_x / a_period) * a_period;
}

// The squared distance to the nearest feature point in a grid of a_period cells per unit, wrapping at the period.
float WorleySquared(float3 a_p, float a_period)
{
	const float3 p = a_p * a_period;
	const float3 cell = floor(p);
	const float3 local = p - cell;
	float nearest = 1e9;
	[unroll] for (int z = -1; z <= 1; ++z)
	{
		[unroll] for (int y = -1; y <= 1; ++y)
		{
			[unroll] for (int x = -1; x <= 1; ++x)
			{
				const float3 offset = float3(x, y, z);
				const float3 wrapped = fmod(cell + offset + a_period, a_period);
				const float3 feature = offset + Hash33(wrapped) - local;
				nearest = min(nearest, dot(feature, feature));
			}
		}
	}
	return nearest;
}

// Worley distance to the nearest feature point.
float Worley(float3 a_p, float a_period)
{
	return saturate(sqrt(WorleySquared(a_p, a_period)));
}

float3 Fade(float3 a_t)
{
	return a_t * a_t * a_t * (a_t * (a_t * 6.0 - 15.0) + 10.0);
}

// Gradient noise in [0, 1], wrapping at a_period cells per unit.
float Perlin(float3 a_p, float a_period)
{
	const float3 p = a_p * a_period;
	const float3 cell = floor(p);
	const float3 local = p - cell;
	const float3 f = Fade(local);
	float corners[8];
	[unroll] for (int i = 0; i < 8; ++i)
	{
		const float3 offset = float3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
		const float3 gradient = normalize(Hash33(fmod(cell + offset, a_period)) * 2.0 - 1.0);
		corners[i] = dot(gradient, local - offset);
	}
	const float x0 = lerp(corners[0], corners[1], f.x), x1 = lerp(corners[2], corners[3], f.x);
	const float x2 = lerp(corners[4], corners[5], f.x), x3 = lerp(corners[6], corners[7], f.x);
	return lerp(lerp(x0, x1, f.y), lerp(x2, x3, f.y), f.z) * 0.5 + 0.5;
}

// Billowy cells: bright at the feature points, three octaves.
float WorleyFbm(float3 a_p, float a_period)
{
	return (1.0 - Worley(a_p, a_period)) * 0.625 + (1.0 - Worley(a_p, a_period * 2.0)) * 0.25 + (1.0 - Worley(a_p, a_period * 4.0)) * 0.125;
}

float PerlinFbm(float3 a_p, float a_period)
{
	float sum = 0.0, amplitude = 0.5, total = 0.0;
	[unroll] for (int i = 0; i < 4; ++i)
	{
		sum += Perlin(a_p, a_period) * amplitude;
		total += amplitude;
		amplitude *= 0.5;
		a_period *= 2.0;
	}
	return sum / total;
}

float Remap(float a_value, float a_low, float a_high, float a_newLow, float a_newHigh)
{
	return a_newLow + (a_value - a_low) / max(a_high - a_low, 1e-5) * (a_newHigh - a_newLow);
}

[numthreads(4, 4, 4)] void CS_CloudShapeNoise(uint3 a_dispatch : SV_DispatchThreadID) {
	// Built in slabs over frames: z the slab's first slice.
	const uint3 a_id = a_dispatch + uint3(0, 0, (uint)Params.z);
	const float size = Params.x;
	if (any(a_id >= (uint3)size))
		return;
	const float3 p = (a_id + 0.5) / size;
	// Perlin dilated by Worley: connected, billowy blobs (HZD's Perlin-Worley).
	const float worley = WorleyFbm(p, 4.0);
	const float perlinWorley = saturate(Remap(PerlinFbm(p, 4.0), 0.0, 1.0, worley, 1.0));
	OutNoise3D[a_id] = float4(perlinWorley, WorleyFbm(p, 4.0), WorleyFbm(p, 8.0), WorleyFbm(p, 16.0));
}

// Gradient noise of about -1 to 1 with unnormalised gradients, wrapping at a_period cells per unit (iq's, quintic fade; HDRP
// WorleyUtilities.hlsl GradientNoise, whose hash gradients are not normalised either).
float GradientNoise(float3 a_p, float a_period)
{
	const float3 p = a_p * a_period;
	const float3 cell = floor(p);
	const float3 local = p - cell;
	const float3 f = Fade(local);
	float corners[8];
	[unroll] for (int i = 0; i < 8; ++i)
	{
		const float3 offset = float3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
		corners[i] = dot(Hash33(fmod(cell + offset, a_period)) * 2.0 - 1.0, local - offset);
	}
	const float x0 = lerp(corners[0], corners[1], f.x), x1 = lerp(corners[2], corners[3], f.x);
	const float x2 = lerp(corners[4], corners[5], f.x), x3 = lerp(corners[6], corners[7], f.x);
	return lerp(lerp(x0, x1, f.y), lerp(x2, x3, f.y), f.z);
}

// HDRP's Perlin-Worley (W4.A1; Unity HDRP Editor/Lighting/VolumetricClouds/WorleyEvaluator.compute
// PerlinWorleyNoiseEvaluator, WorleyUtilities.hlsl): the absolute value of a 4-octave Perlin fBm, unnormalised, with a gain
// of 2^-0.85 (billowy), over a Worley fBm of squared distances (4, 8 and 16 cells, weights 0.625, 0.25, 0.125):
// remap(perlin, 0, 1, worley, 1), clamped by the UNorm store. No second remap by the Worley fBm (HZD's), which narrowed
// CS_CloudShapeNoise's composite to 0.77-0.89 (5th to 95th percentile); this one spreads 0.54-0.91, as HDRP's own
// (SkinTests/shape_noise_a1.py, a line-by-line replica of this function).
[numthreads(4, 4, 4)] void CS_CloudBillowNoise(uint3 a_dispatch : SV_DispatchThreadID) {
	const uint3 a_id = a_dispatch + uint3(0, 0, (uint)Params.z);
	const float size = Params.x;
	if (any(a_id >= (uint3)size))
		return;
	const float3 p = (a_id + 0.5) / size;
	float perlin = 0.0, amplitude = 1.0, period = 4.0;
	[unroll] for (int i = 0; i < 4; ++i)
	{
		perlin += amplitude * GradientNoise(p, period);
		period *= 2.0;
		amplitude *= exp2(-0.85);
	}
	perlin = abs(perlin);
	const float worley = (1.0 - WorleySquared(p, 4.0)) * 0.625 + (1.0 - WorleySquared(p, 8.0)) * 0.25 + (1.0 - WorleySquared(p, 16.0)) * 0.125;
	OutBillows3D[a_id] = saturate(worley + perlin * (1.0 - worley));
}

// HDRP's default erosion noise (W4 restart, CloudHdrpReplica; Unity HDRP WorleyEvaluator.compute, shipped as
// PerlinNoise32RGB.png): an 8-octave Perlin fBm from 4 cells per tile, gain 2^-0.85, unnormalised, as lerp(1, fbm, 0.5) =
// 0.5 + 0.5 fbm, at the 32^3 texel centres (its octaves past 16 cells alias, as HDRP's). SkinTests check of this function:
// p5/p50/p95 0.302/0.499/0.701, the shipped texture 0.298/0.498/0.706.
[numthreads(4, 4, 4)] void CS_CloudErosionNoise(uint3 a_id : SV_DispatchThreadID) {
	const float size = Params.x;
	if (any(a_id >= (uint3)size))
		return;
	const float3 p = (a_id + 0.5) / size;
	float fbm = 0.0, amplitude = 1.0, period = 4.0;
	[unroll] for (int i = 0; i < 8; ++i)
	{
		fbm += amplitude * GradientNoise(p, period);
		period *= 2.0;
		amplitude *= exp2(-0.85);
	}
	OutBillows3D[a_id] = saturate(0.5 + 0.5 * fbm);
}

	[numthreads(4, 4, 4)] void CS_CloudDetailNoise(uint3 a_id : SV_DispatchThreadID)
{
	const float size = Params.x;
	if (any(a_id >= (uint3)size))
		return;
	const float3 p = (a_id + 0.5) / size;
	OutNoise3D[a_id] = float4(WorleyFbm(p, 2.0), WorleyFbm(p, 4.0), WorleyFbm(p, 8.0), 1.0);
}

// Gradient noise on the z = 0.37 slice with an explicit seed, wrapping at a_period cells per unit (any position).
float PerlinSeed(float2 a_uv, float a_period, float a_seed)
{
	const float3 p = float3(a_uv, 0.37) * a_period;
	const float3 cell = floor(p);
	const float3 local = p - cell;
	const float3 f = Fade(local);
	float corners[8];
	[unroll] for (int i = 0; i < 8; ++i)
	{
		const float3 offset = float3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
		const float3 gradient = normalize(Hash33Seed(Wrap(cell + offset, a_period), a_seed) * 2.0 - 1.0);
		corners[i] = dot(gradient, local - offset);
	}
	const float x0 = lerp(corners[0], corners[1], f.x), x1 = lerp(corners[2], corners[3], f.x);
	const float x2 = lerp(corners[4], corners[5], f.x), x3 = lerp(corners[6], corners[7], f.x);
	return lerp(lerp(x0, x1, f.y), lerp(x2, x3, f.y), f.z) * 0.5 + 0.5;
}

float PerlinFbmSeed(float2 a_uv, float a_period, float a_seed, int a_octaves)
{
	float sum = 0.0, amplitude = 0.5, total = 0.0;
	for (int i = 0; i < a_octaves; ++i) {
		sum += PerlinSeed(a_uv, a_period, a_seed) * amplitude;
		total += amplitude;
		amplitude *= 0.5;
		a_period *= 2.0;
	}
	return sum / total;
}

// Clouds of varied radius on a jittered grid: 1 at a cloud's centre falling to 0 at its radius (cells, a_minRadius to
// 1), the strongest neighbour; a_variation takes that cloud's own random value. a_sizeSum gathers every cell's size
// weighted by its strength to the fourth (a soft maximum).
float Cells(float2 a_uv, float a_period, float a_seed, float a_minRadius, inout float a_best, inout float a_variation, inout float a_size, inout float2 a_sizeSum, float a_weight, float a_scale)
{
	const float2 q = a_uv * a_period;
	const float2 cell = floor(q);
	const float2 local = q - cell;
	float best = 0.0;
	[unroll] for (int y = -1; y <= 1; ++y)
	{
		[unroll] for (int x = -1; x <= 1; ++x)
		{
			const float2 offset = float2(x, y);
			const float2 wrapped = Wrap(float3(cell + offset, 0.0), a_period).xy;
			const float3 h = Hash33Seed(float3(wrapped, a_seed), 3.0);
			const float2 feature = offset + h.xy - local;
			const float radius = a_minRadius + (1.0 - a_minRadius) * h.z;
			const float value = saturate(1.0 - length(feature) / radius);
			best = max(best, value);
			if (value * a_weight > a_best) {
				a_best = value * a_weight;
				a_variation = frac(h.x * 7.13 + h.y * 3.71);
				// The cloud's own size: its grid's scale times its radius (cumulus species follow it).
				a_size = a_scale * radius;
			}
			const float strength = value * a_weight;
			const float share = (strength * strength) * (strength * strength);
			a_sizeSum += float2(share * a_scale * radius, share);
		}
	}
	return best;
}

// The cloud bodies' field (SkinTests/noise_proto.py weather_field): large, middle and small clouds on a warped plane,
// grouped by a slow cluster field, with ragged outlines.
float BodyField(float2 a_uv, out float a_variation, out float a_size)
{
	const float cluster = PerlinFbmSeed(a_uv, 3.0, 3.0, 3);
	const float2 warp = float2(PerlinFbmSeed(a_uv, 5.0, 5.0, 3), PerlinFbmSeed(a_uv + 0.31, 5.0, 7.0, 3)) - 0.5;
	const float2 warp2 = float2(PerlinFbmSeed(a_uv, 16.0, 6.0, 2), PerlinFbmSeed(a_uv + 0.53, 16.0, 8.0, 2)) - 0.5;
	const float2 w = a_uv + warp * 0.10 + warp2 * 0.02;
	float region = saturate((cluster - 0.3) / 0.4);
	region = region * region * (3.0 - 2.0 * region);
	float strongest = 0.0;
	a_variation = 0.5;
	a_size = 0.0;
	float2 sizeSum = 0.0;
	const float bigWeight = 0.5 + 0.6 * region, midWeight = 0.4 + 0.5 * region, smallWeight = 0.35 + 0.25 * region;
	const float big = Cells(w, 9.0, 11.0, 0.45, strongest, a_variation, a_size, sizeSum, bigWeight, 1.0);
	const float mid = Cells(w + 0.13, 20.0, 13.0, 0.4, strongest, a_variation, a_size, sizeSum, midWeight, 0.55);
	const float small = Cells(w + 0.37, 44.0, 17.0, 0.35, strongest, a_variation, a_size, sizeSum, smallWeight, 0.28);
	// The W0 review (FixCloudCellSize): the size averaged over the cells by the soft maximum of their strength. The
	// strongest cell's alone jumps where two cells' strengths cross, and the bodies' heights follow the size, so a cloud
	// spanning two cells stepped there into blocks with straight sides (from the parked WIP, 1981995c).
	if (Params.w > 0.5 && sizeSum.y > 1e-8)
		a_size = sizeSum.x / sizeSum.y;
	float field = max(max(big * bigWeight, mid * midWeight), small * smallWeight);
	field += (PerlinFbmSeed(w, 24.0, 9.0, 3) - 0.5) * 0.35;
	return field * (0.65 + 0.45 * region);
}

// Stratocumulus elements (weather framework W4.3): closed cells, kElements across the tile (0.5 km apart over its 32 km,
// VolumetricClouds.h kElementsPerTile), as iq's Voronoi border distance: 1 at a cell's core, falling to 0 on the border with
// its neighbour within a fifth of a cell, each cell's own strength 0.7 to 1 (cloud_types_research.md section 2). The plane
// is warped twice: slowly, which moves whole cells, and at the cells' own scale by a quarter of one, so they are not
// convex polygons; and a slow field closes part of the seams, so neighbouring elements merge into larger masses (real
// stratocumulus masses vary in size and merge, run 20261206-222851_w43_cells2 against the Commons photographs). The seam's
// width, the strengths, the warps and the merging are estimates; the field's mean is CloudDeck.h kMeanElements.
static const float kElements = 64.0;

float ElementField(float2 a_uv)
{
	const float2 warp = float2(PerlinFbmSeed(a_uv, 16.0, 31.0, 2), PerlinFbmSeed(a_uv + 0.41, 16.0, 37.0, 2)) - 0.5;
	const float2 fine = float2(PerlinFbmSeed(a_uv, kElements, 53.0, 2), PerlinFbmSeed(a_uv + 0.29, kElements, 59.0, 2)) - 0.5;
	const float2 q = a_uv * kElements + warp * (kElements / 16.0) * 0.67 + fine * 0.5;
	const float2 cell = floor(q);
	const float2 local = q - cell;
	// The nearest feature point, then the distance to the border with every other (iq).
	float best = 1e9;
	float2 nearest = 0.0, nearestCell = 0.0;
	[unroll] for (int y = -1; y <= 1; ++y)
	{
		[unroll] for (int x = -1; x <= 1; ++x)
		{
			const float2 offset = float2(x, y);
			const float2 wrapped = Wrap(float3(cell + offset, 0.0), kElements).xy;
			const float2 r = offset + Hash33Seed(float3(wrapped, 41.0), 3.0).xy - local;
			const float d = dot(r, r);
			if (d < best) {
				best = d;
				nearest = r;
				nearestCell = wrapped;
			}
		}
	}
	float border = 1e9;
	[unroll] for (int j = -2; j <= 2; ++j)
	{
		[unroll] for (int i = -2; i <= 2; ++i)
		{
			const float2 offset = float2(i, j);
			const float2 wrapped = Wrap(float3(cell + offset, 0.0), kElements).xy;
			const float2 r = offset + Hash33Seed(float3(wrapped, 41.0), 3.0).xy - local;
			const float2 diff = r - nearest;
			if (dot(diff, diff) > 1e-10)
				border = min(border, dot(0.5 * (nearest + r), normalize(diff)));
		}
	}
	const float strength = 0.7 + 0.3 * Hash33Seed(float3(nearestCell, 43.0), 3.0).z;
	// Where the slow field is low the seams close (about four elements across a patch, a fifth of the sky; at half of it
	// the elements all but vanished, run 20261206-223251_w43_cells3).
	const float open = smoothstep(0.25, 0.5, PerlinFbmSeed(a_uv, kElements / 4.0, 61.0, 2));
	return (1.0 - (1.0 - smoothstep(0.0, 0.2, border)) * open) * strength;
}

[numthreads(8, 8, 1)] void CS_CloudWeatherMap(uint2 a_id : SV_DispatchThreadID) {
	const float size = Params.x;
	if (any(a_id >= (uint2)size))
		return;
	// A slice of 3D noise is a tiling 2D field.
	const float3 p = float3((a_id + 0.5) / size, 0.37);
	const float field = saturate(Remap(PerlinFbm(p, 6.0), 0.25, 0.75, 0.0, 1.0) * 0.7 + WorleyFbm(p, 6.0) * 0.3);
	const float type = saturate(Remap(PerlinFbm(p + 0.31, 3.0), 0.3, 0.7, 0.0, 1.0));
	float variation, cellSize;
	// Stored raw (-0.05 .. 1.15 in the 8 bits); the trace thresholds it by its quantiles (VolumetricClouds.hlsli).
	const float bodies = saturate((BodyField(p.xy, variation, cellSize) + 0.05) / 1.2);
	OutNoise2D[a_id] = float4(field, type, bodies, variation);
	// Bases: level within a group of clouds and up to 0.3 km apart between groups, changing gradually (8 to 10 km fields).
	const float baseOffset = saturate((PerlinFbmSeed(p.xy, 3.0, 21.0, 2) - 0.25) * 2.0);
	// Convective strength: where cumulus grow tall, and a few into towers (5 to 8 km fields, higher contrast).
	const float convection = smoothstep(0.3, 0.75, PerlinFbmSeed(p.xy + 0.17, 4.0, 23.0, 3));
	OutProfile2D[a_id] = float4(baseOffset, convection, cellSize, ElementField(p.xy));
}
