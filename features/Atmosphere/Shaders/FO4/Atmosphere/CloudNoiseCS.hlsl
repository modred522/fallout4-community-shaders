// Volumetric cloud noise and weather textures, built once on the GPU (Schneider 2015, "The Real-Time Volumetric
// Cloudscapes of Horizon Zero Dawn"): every texture tiles, so the shapes repeat seamlessly over the world.
//   CS_CloudShapeNoise   128^3 RGBA8: R Perlin-Worley, GBA Worley fBm at rising frequencies (the base shape).
//   CS_CloudDetailNoise   32^3 RGBA8: RGB Worley fBm at rising frequencies (the edge erosion).
//   CS_CloudWeatherMap   512^2 RGBA8: R the cloud field (coverage thresholds it), G the cloud type field, B variation.

cbuffer CloudNoise : register(b0)
{
	// x texture size (texels per side), y seed, z first slice (the shape noise builds in slabs), w unused.
	float4 Params;
};

RWTexture3D<float4> OutNoise3D : register(u0);
RWTexture2D<float4> OutNoise2D : register(u1);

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

	[numthreads(4, 4, 4)] void CS_CloudDetailNoise(uint3 a_id : SV_DispatchThreadID)
{
	const float size = Params.x;
	if (any(a_id >= (uint3)size))
		return;
	const float3 p = (a_id + 0.5) / size;
	OutNoise3D[a_id] = float4(WorleyFbm(p, 2.0), WorleyFbm(p, 4.0), WorleyFbm(p, 8.0), 1.0);
}

[numthreads(8, 8, 1)] void CS_CloudWeatherMap(uint2 a_id : SV_DispatchThreadID) {
	const float size = Params.x;
	if (any(a_id >= (uint2)size))
		return;
	// A slice of 3D noise is a tiling 2D field.
	const float3 p = float3((a_id + 0.5) / size, 0.37);
	const float field = saturate(Remap(PerlinFbm(p, 6.0), 0.25, 0.75, 0.0, 1.0) * 0.7 + WorleyFbm(p, 6.0) * 0.3);
	const float type = saturate(Remap(PerlinFbm(p + 0.31, 3.0), 0.3, 0.7, 0.0, 1.0));
	const float variation = PerlinFbm(p + 0.63, 12.0);
	OutNoise2D[a_id] = float4(field, type, variation, 1.0);
}
