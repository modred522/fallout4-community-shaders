// Volumetric cloud noise and weather textures, built once on the GPU (Schneider 2015, "The Real-Time Volumetric
// Cloudscapes of Horizon Zero Dawn"): every texture tiles, so the shapes repeat seamlessly over the world.
//   CS_CloudShapeNoise   128^3 RGBA8: R Perlin-Worley, GBA Worley fBm at rising frequencies (the base shape).
//   CS_CloudDetailNoise  128^3 RGBA8 (Nubis Cubed's up-res noise): R billows at low and G at high frequency (Alligator
//     noise), B wisps at low and A at high frequency (inverted Alligator noise over a domain warp).
//   CS_CloudWeatherField, CS_CloudWeatherHistogram, CS_CloudWeatherMap   512^2 RGBA8 in three passes: R the cloud
//     field (clouds of varied size in clusters, equalized so a coverage c covers c of the map), G the cloud type, B how far
//     the clouds tower, A the density's variation.

cbuffer CloudNoise : register(b0)
{
	// x texture size (texels per side), y seed, z first slice (the shape noise builds in slabs), w unused.
	float4 Params;
};

RWTexture3D<float4> OutNoise3D : register(u0);
RWTexture2D<float4> OutNoise2D : register(u1);
// The weather map's raw field and its histogram (the equalization's input).
RWTexture2D<float> WeatherField : register(u2);
RWStructuredBuffer<uint> WeatherHistogram : register(u3);

float3 Hash33(float3 a_p)
{
	a_p = frac(a_p * float3(0.1031, 0.1030, 0.0973) + Params.y * 0.0137);
	a_p += dot(a_p, a_p.yxz + 33.33);
	return frac((a_p.xxy + a_p.yxx) * a_p.zyx);
}

// Worley distance to the nearest feature point in a grid of a_period cells per unit, wrapping at the period.
float Worley(float3 a_p, float a_period)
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
	return saturate(sqrt(nearest));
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

// Alligator noise (SideFX's description, as Nubis Cubed uses it): each feature point (one per cell, a random weight)
// contributes its weight times (1 - d^2)^3 within a cell; the value is the gap between the two strongest, which leaves
// rounded cells of varied size separated by creases. a_seed decorrelates the layers.
float Alligator(float3 a_p, float a_period, float a_seed)
{
	const float3 p = a_p * a_period;
	const float3 cell = floor(p);
	const float3 local = p - cell;
	float first = 0.0, second = 0.0;
	[unroll] for (int z = -1; z <= 1; ++z)
	{
		[unroll] for (int y = -1; y <= 1; ++y)
		{
			[unroll] for (int x = -1; x <= 1; ++x)
			{
				const float3 offset = float3(x, y, z);
				const float3 wrapped = fmod(cell + offset + a_period, a_period);
				const float3 feature = offset + Hash33(wrapped + a_seed) - local;
				const float d2 = dot(feature, feature);
				const float value = d2 < 1.0 ? pow(1.0 - d2, 3.0) * Hash33(wrapped + a_seed + 17.31).x : 0.0;
				second = value > first ? first : max(second, value);
				first = max(first, value);
			}
		}
	}
	return first - second;
}

// Built in slabs over frames: z the slab's first slice.
[numthreads(4, 4, 4)] void CS_CloudDetailNoise(uint3 a_dispatch : SV_DispatchThreadID) {
	const uint3 a_id = a_dispatch + uint3(0, 0, (uint)Params.z);
	const float size = Params.x;
	if (any(a_id >= (uint3)size))
		return;
	const float3 p = (a_id + 0.5) / size;
	const float billowLow = Alligator(p, 4.0, 0.0) * 0.6 + Alligator(p, 8.0, 0.0) * 0.3 + Alligator(p, 16.0, 0.0) * 0.1;
	const float billowHigh = Alligator(p, 12.0, 0.0) * 0.7 + Alligator(p, 24.0, 0.0) * 0.3;
	// Wisps: the creases' web, curled by a domain warp.
	const float3 warp = float3(PerlinFbm(p, 4.0), PerlinFbm(p + 0.31, 4.0), PerlinFbm(p + 0.62, 4.0)) - 0.5;
	const float3 curled = p + warp * 0.25;
	const float wispLow = 1.0 - (Alligator(curled, 4.0, 5.0) * 0.6 + Alligator(curled, 8.0, 5.0) * 0.4);
	const float wispHigh = 1.0 - (Alligator(curled, 12.0, 5.0) * 0.6 + Alligator(curled, 24.0, 5.0) * 0.4);
	// Normalized by their measured ranges (billows peak near 0.55 and 0.65, wisps sit above 0.4).
	OutNoise3D[a_id] = saturate(float4(billowLow / 0.55, billowHigh / 0.65, (wispLow - 0.4) / 0.6, (wispHigh - 0.4) / 0.6));
}

// Cells of varied radius on a 2D tile: 1 at a feature point falling to 0 at its radius (cell units), the strongest of
// the neighbours. a_seed decorrelates the layers.
float Cells(float2 a_p, float a_period, float a_seed, float a_minRadius)
{
	const float2 p = a_p * a_period;
	const float2 cell = floor(p);
	const float2 local = p - cell;
	float best = 0.0;
	[unroll] for (int y = -1; y <= 1; ++y)
	{
		[unroll] for (int x = -1; x <= 1; ++x)
		{
			const float2 offset = float2(x, y);
			const float2 wrapped = fmod(cell + offset + a_period, a_period);
			const float3 h = Hash33(float3(wrapped, a_seed));
			const float2 feature = offset + h.xy - local;
			const float radius = lerp(a_minRadius, 1.0, h.z);
			best = max(best, saturate(1.0 - length(feature) / radius));
		}
	}
	return best;
}

float PerlinFbm2(float2 a_p, float a_period, float a_slice)
{
	return PerlinFbm(float3(frac(a_p), a_slice), a_period);
}

// Where the clouds cluster (0 thin, 1 dense), from a slow field.
float Region(float2 a_p)
{
	const float region = saturate((PerlinFbm2(a_p, 3.0, 0.11) - 0.3) / 0.4);
	return region * region * (3.0 - 2.0 * region);
}

// The weather map's histogram bins span the raw field's range.
static const float kFieldLow = -0.25, kFieldHigh = 1.4;
static const uint kFieldBins = 256;

// The raw cloud field: three sizes of cells (cumulus of a few kilometres down to fractus), a two-scale domain warp so
// their outlines are irregular, ragged edges, and denser clusters.
[numthreads(8, 8, 1)] void CS_CloudWeatherField(uint2 a_id : SV_DispatchThreadID) {
	const float size = Params.x;
	if (any(a_id >= (uint2)size))
		return;
	const float2 p = (a_id + 0.5) / size;
	const float2 warp = float2(PerlinFbm2(p, 5.0, 0.23), PerlinFbm2(p + 0.31, 5.0, 0.29)) - 0.5;
	const float2 fine = float2(PerlinFbm2(p, 16.0, 0.41), PerlinFbm2(p + 0.53, 16.0, 0.47)) - 0.5;
	const float2 w = p + warp * 0.10 + fine * 0.02;
	const float region = Region(p);
	// Cumulus of up to about 2 km, 1 km and 0.5 km across (the tile is 32 km).
	const float big = Cells(w, 16.0, 11.0, 0.45);
	const float mid = Cells(w + 0.13, 32.0, 13.0, 0.4);
	const float small = Cells(w + 0.37, 64.0, 17.0, 0.35);
	float field = max(big * (0.5 + 0.6 * region), max(mid * (0.4 + 0.5 * region), small * (0.35 + 0.25 * region)));
	field += (PerlinFbm2(w, 24.0, 0.59) - 0.5) * 0.35;
	WeatherField[a_id] = field * (0.65 + 0.45 * region);
}

uint FieldBin(float a_field, out float a_within)
{
	const float x = saturate((a_field - kFieldLow) / (kFieldHigh - kFieldLow)) * kFieldBins;
	const uint bin = min((uint)x, kFieldBins - 1);
	a_within = saturate(x - bin);
	return bin;
}

groupshared uint g_bins[kFieldBins];

// The raw field's histogram (the buffer is cleared before).
[numthreads(16, 16, 1)] void CS_CloudWeatherHistogram(uint2 a_id : SV_DispatchThreadID, uint a_index : SV_GroupIndex) {
	g_bins[a_index] = 0;
	GroupMemoryBarrierWithGroupSync();
	const float size = Params.x;
	if (all(a_id < (uint2)size)) {
		float within;
		InterlockedAdd(g_bins[FieldBin(WeatherField[a_id], within)], 1);
	}
	GroupMemoryBarrierWithGroupSync();
	if (g_bins[a_index] > 0)
		InterlockedAdd(WeatherHistogram[a_index], g_bins[a_index]);
}

groupshared uint g_cdf[kFieldBins];

// The map: the field equalized through its histogram (a coverage c then covers c of the map), the cloud type, the
// tower factor (higher in the clusters) and the density's variation.
[numthreads(8, 8, 1)] void CS_CloudWeatherMap(uint2 a_id : SV_DispatchThreadID, uint a_index : SV_GroupIndex) {
	if (a_index == 0) {
		uint sum = 0;
		for (uint i = 0; i < kFieldBins; ++i) {
			g_cdf[i] = sum;
			sum += WeatherHistogram[i];
		}
	}
	GroupMemoryBarrierWithGroupSync();
	const float size = Params.x;
	if (any(a_id >= (uint2)size))
		return;
	const float2 p = (a_id + 0.5) / size;
	float within;
	const uint bin = FieldBin(WeatherField[a_id], within);
	const float total = size * size;
	const float field = (g_cdf[bin] + within * WeatherHistogram[bin]) / total;
	const float type = saturate(Remap(PerlinFbm2(p + 0.31, 3.0, 0.67), 0.3, 0.7, 0.0, 1.0));
	const float tower = saturate(Region(p) * 0.6 + PerlinFbm2(p, 8.0, 0.71) * 0.8 - 0.3);
	const float variation = PerlinFbm2(p + 0.63, 12.0, 0.79);
	OutNoise2D[a_id] = float4(field, type, tower, variation);
}
