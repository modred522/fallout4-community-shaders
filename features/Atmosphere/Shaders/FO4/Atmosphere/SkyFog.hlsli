#ifndef FO4_ATMOSPHERE_SKY_FOG_HLSLI
#define FO4_ATMOSPHERE_SKY_FOG_HLSLI

// The sky-matched fog cube (SkyFogCS.hlsl): the sky as drawn, blurred, in world directions.
//   17 y its share of the authored fog color (the kept weathers outdoors), z its share of the haze's ambient light
//      (clear weathers); both 0 indoors and fading out while the cube is missing. (w: the fog density setting.)

namespace Atmosphere
{
	// The sky along a direction, blurred more for nearer surfaces: their fog gathers light from a wider part of the sky,
	// while far surfaces fade into the sky right behind them (HDRP's near and far fog mips). Directions under the horizon
	// read the horizon, where the cube may hold terrain.
	float3 SkyFogColor(TextureCube<float4> a_cube, SamplerState a_sampler, float3 a_dir, float a_distanceKm)
	{
		float3 direction = a_dir;
		direction.z = max(direction.z, 0.035);
		direction = normalize(direction);
		static const float kNearKm = 0.03, kFarKm = 1.5, kNearMip = 4.0;
		const float t = saturate(log2(max(a_distanceKm, kNearKm) / kNearKm) / log2(kFarKm / kNearKm));
		return a_cube.SampleLevel(a_sampler, direction, lerp(kNearMip, 0.0, t)).rgb;
	}
}

#endif
