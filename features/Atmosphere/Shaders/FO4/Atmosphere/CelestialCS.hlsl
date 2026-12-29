// The sun's and moon's light that reaches the camera this frame, for the camera's glare (Render/BrightSources.h, read
// by Post Processing): each disc's illuminance above the atmosphere through the atmosphere's transmittance and the
// sky's fog, times the share of the disc that the scene, the volumetric clouds and the game's 2D cloud layers leave in
// view, each as the sky draws it (FO4/Atmosphere/Sky.hlsli Sun), eased over a few frames. Needs the substrate
// (FO4SharedData, FrameBuffer) and the sky consumers' textures at their slots.

#include "FO4/Atmosphere/Sky.hlsli"

cbuffer CelestialSources : register(b0)
{
	// xyz the source's direction, w its angular radius (radians).
	float4 Source[2];
	// x its illuminance above the atmosphere (FO4 units) times its billboard's fade, y 1 while it shines, zw unused.
	float4 SourceLight[2];
	// x the new value's share of the eased result, y 1 while the volumetric clouds' history and mask are bound, z 1 while
	// Cloud Shadows' cube is bound (CS_CelestialLayers), w unused.
	float4 Options;
};

// CS_CelestialLayers: Cloud Shadows' cube, the game's 2D cloud layers' opacity toward each direction from the camera as
// the sky draws them (their alpha times the layers' visibility), before the volumetric clouds' surface shadows take it
// over later in the frame.
TextureCube<float> CloudLayerOcclusion : register(t3);
RWStructuredBuffer<float4> OutLayers : register(u1);

// CS_CelestialSources.
Texture2D<float> SceneDepth : register(t0);
// The volumetric clouds' history (premultiplied radiance, transmittance): the composite's share of the dimming.
Texture2D<float4> CloudHistory : register(t1);
// CS_CelestialLayers' result this frame (x the layers' opacity toward the source); unbound, no layer hides it.
StructuredBuffer<float4> Layers : register(t2);
RWStructuredBuffer<float4> OutSources : register(u0);

groupshared float g_visible[64];

// One thread per source.
[numthreads(2, 1, 1)] void CS_CelestialLayers(uint a_index : SV_GroupIndex) {
	const float opacity = Options.z > 0.5 ? CloudLayerOcclusion.SampleLevel(LinearSampler, Source[a_index].xyz, 0) : 0.0;
	OutLayers[a_index] = float4(saturate(opacity), 0.0, 0.0, 0.0);
}

// The point a_index of 64 spread evenly over the unit disc (Vogel's spiral).
float2 DiscPoint(uint a_index)
{
	const float radius = sqrt((a_index + 0.5) / 64.0);
	const float angle = a_index * 2.39996323;
	return radius * float2(cos(angle), sin(angle));
}

// One group of 64 threads per source, each a point of the disc.
[numthreads(64, 1, 1)] void CS_CelestialSources(uint a_index : SV_GroupIndex, uint3 a_group : SV_GroupID) {
	const uint source = a_group.x;
	const float3 center = Source[source].xyz;
	const float radius = Source[source].w;
	const bool shines = SourceLight[source].y > 0.5;

	// The point's direction: the disc's center turned by the point's offset in the plane across it.
	const float3 side = normalize(cross(abs(center.z) < 0.99 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0), center));
	const float3 up = cross(center, side);
	const float2 offset = DiscPoint(a_index) * tan(radius);
	const float3 dir = normalize(center + side * offset.x + up * offset.y);

	float visible = 0.0;
	const float4 clip = mul(FrameBuffer::CameraViewProj, float4(dir, 0.0));
	if (shines && clip.w > 0.0) {
		// Where the sky draws this direction (the geometry's jitter included), as Sky.hlsli's lookups take it.
		const float2 uv = clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
		if (all(uv >= 0.0) && all(uv <= 1.0)) {
			uint width, height;
			SceneDepth.GetDimensions(width, height);
			const float2 renderSize = max(float2(width, height) * FrameBuffer::DynamicResolutionParams1.xy, float2(1.0, 1.0));
			const int2 texel = clamp(int2(uv * renderSize), int2(0, 0), min(int2(renderSize) - 1, int2(width, height) - 1));
			// Only the sky lies at the far plane.
			if (SceneDepth.Load(int3(texel, 0)) >= 1.0) {
				visible = 1.0;
				if (Options.y > 0.5) {
					const float composite = Atmosphere::SampleCloudHistory(CloudHistory, LinearSampler, dir).a;
					visible = composite * Atmosphere::CloudVisibility(dir);
				}
				// A cloud deck past the volumetric clouds' reach (FO4/Atmosphere/Deck.hlsli).
				visible *= Atmosphere::DeckVisibility(Atmosphere::Current(), Atmosphere::CurrentFrame(), dir);
			}
		}
	}
	g_visible[a_index] = visible;
	GroupMemoryBarrierWithGroupSync();
	[unroll] for (uint stride = 32; stride > 0; stride >>= 1)
	{
		if (a_index < stride)
			g_visible[a_index] += g_visible[a_index + stride];
		GroupMemoryBarrierWithGroupSync();
	}
	if (a_index != 0)
		return;

	float4 result = 0.0;
	if (shines) {
		// The 2D layers draw over the disc, which they dim by their opacity.
		const float share = g_visible[0] / 64.0 * (1.0 - Layers[source].x);
		// The disc's center stands for its fog and the atmosphere along the view.
		const float4 centerClip = mul(FrameBuffer::CameraViewProj, float4(center, 0.0));
		const float2 centerUV = centerClip.w > 0.0 ? centerClip.xy / centerClip.w * float2(0.5, -0.5) + 0.5 : 0.5;
		const float3 light = SourceLight[source].x * Atmosphere::CameraTransmittance(center) * Atmosphere::SkyFogTransmittance(center, centerUV);
		result = float4(light * share, share);
	}
	OutSources[source] = lerp(OutSources[source], result, Options.x);
}
