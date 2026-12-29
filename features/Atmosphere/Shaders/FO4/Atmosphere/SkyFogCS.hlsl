// Sky-matched fog color: the sky as drawn (the host's sky reflection cube) box-filtered into a small cube in world
// directions whose mips blur further. The fog consumers read it along the view, so far surfaces fade into the sky
// behind them (after Unity HDRP's sky-colored fog and Unreal's inscattering cubemap). The sun disc is clamped out:
// the fog's sun and moon scattering has its own term.

cbuffer SkyFogCube : register(b0)
{
	// x the brightest tap kept (FO4 radiance), y the engine cube's direction sign, z the output face size, w unused.
	float4 Params;
};

TextureCube<float4> SkyCube : register(t0);
SamplerState LinearSampler : register(s0);
RWTexture2DArray<float4> OutSkyFog : register(u0);

// The D3D cube face convention: the direction through (u, v) in [-1, 1] on a face.
float3 FaceDirection(uint a_face, float2 a_uv)
{
	switch (a_face) {
	case 0:
		return float3(1.0, -a_uv.y, -a_uv.x);
	case 1:
		return float3(-1.0, -a_uv.y, a_uv.x);
	case 2:
		return float3(a_uv.x, 1.0, a_uv.y);
	case 3:
		return float3(a_uv.x, -1.0, -a_uv.y);
	case 4:
		return float3(a_uv.x, -a_uv.y, 1.0);
	default:
		return float3(-a_uv.x, -a_uv.y, -1.0);
	}
}

[numthreads(8, 8, 1)] void CS_SkyFogCube(uint3 a_id : SV_DispatchThreadID) {
	const uint size = (uint)Params.z;
	if (a_id.x >= size || a_id.y >= size || a_id.z >= 6)
		return;
	// 4x4 bilinear taps cover the 8x8 source texels under each texel of a 32^2 face from a 256^2 cube.
	float3 sum = 0.0;
	[unroll] for (uint y = 0; y < 4; ++y)
	{
		[unroll] for (uint x = 0; x < 4; ++x)
		{
			const float2 uv = (float2(a_id.xy) + (float2(x, y) + 0.5) / 4.0) / size * 2.0 - 1.0;
			const float3 direction = normalize(FaceDirection(a_id.z, uv));
			float3 color = max(SkyCube.SampleLevel(LinearSampler, direction * Params.y, 0).rgb, 0.0);
			const float luminance = dot(color, float3(0.2126, 0.7152, 0.0722));
			color *= min(1.0, Params.x / max(luminance, 1e-6));
			sum += color;
		}
	}
	OutSkyFog[a_id] = float4(sum / 16.0, 1.0);
}
