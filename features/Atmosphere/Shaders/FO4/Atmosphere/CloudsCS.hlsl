// Cloud shadow map from the game's 2D cloud layers (the first cloud provider). Each texel is a ground point (absolute
// world XY on the camera's plane); its sun ray meets the cloud layer, and the camera-centred cloud occlusion cube that
// Cloud Shadows captures from the sky draws gives the layer's opacity there. Rows are written in slices (the provider
// contract), so heavier providers can spread their cost over frames.

#include "Common/Game.hlsli"

cbuffer CloudMap : register(b0)
{
	// xy map origin (absolute world units), z extent (world units), w texel count per side.
	float4 Map;
	// xy camera XY (absolute world units), z first row of this slice, w rows in this slice.
	float4 Slice;
	// xyz unit direction to the sun, w cloud opacity scale.
	float4 Sun;
};

TextureCube<float> CloudOcclusion : register(t0);
SamplerState LinearSampler : register(s0);
RWTexture2D<float> OutCloudShadow : register(u0);

static const float CloudHeight = 2e3 / GAME_UNIT_TO_M;
static const float PlanetRadius = 6371e3 / GAME_UNIT_TO_M;

// Upstream Cloud Shadows' lookup: from a camera-relative point along the sun to the cloud shell.
float3 CloudSampleDirection(float3 a_relative, float3 a_toSun)
{
	const float scale = 1.0 / (CloudHeight + PlanetRadius);
	const float3 p = (a_relative + float3(0.0, 0.0, PlanetRadius)) * scale;
	const float b = dot(p, a_toSun);
	const float t = -b + sqrt(max(b * b - dot(p, p) + 1.0, 0.0));
	return (p + a_toSun * t) * (CloudHeight + PlanetRadius) - float3(0.0, 0.0, PlanetRadius);
}

[numthreads(8, 8, 1)] void CS_CloudShadowFromLayers(uint2 a_id : SV_DispatchThreadID) {
	const uint size = (uint)Map.w;
	const uint row = (uint)Slice.z + a_id.y;
	if (a_id.x >= size || a_id.y >= (uint)Slice.w || row >= size)
		return;
	const float2 ground = Map.xy + ((float2(a_id.x, row) + 0.5) / size - 0.5) * Map.z;
	const float3 relative = float3(ground - Slice.xy, 0.0);
	float transmittance = 1.0;
	if (Sun.z > 0.02) {
		const float occlusion = CloudOcclusion.SampleLevel(LinearSampler, CloudSampleDirection(relative, Sun.xyz), 0);
		transmittance = saturate(1.0 - occlusion * Sun.w);
	}
	OutCloudShadow[uint2(a_id.x, row)] = transmittance;
}

