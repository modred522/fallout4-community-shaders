#ifndef FO4_ATMOSPHERE_CLOUDS_HLSLI
#define FO4_ATMOSPHERE_CLOUDS_HLSLI

// Cloud shadow map consumers. The map is top-down, anchored in world XY (origin and extent: Frame.cloudMap,
// FO4/Atmosphere/Rows.hlsli ATMOSPHERE_ROW_CLOUD_MAP), and holds the transmittance of the sun's ray from a ground point
// through the clouds, written by the active cloud provider (CloudsCS.hlsl for the game's 2D layers; a volumetric
// provider writes the same map). A point above the ground moves down its sun ray to the ground plane before the lookup.

namespace Atmosphere
{
	// a_cloudMap: Frame.cloudMap; a_strength: Frame.cloudShadowStrength; a_relative: camera-relative world position;
	// a_cameraXY: CameraPosAdjust.
	float CloudShadow(Texture2D<float> a_map, SamplerState a_sampler, float4 a_cloudMap, float a_strength, float3 a_relative, float2 a_cameraXY, float3 a_sunDir)
	{
		[branch] if (a_cloudMap.w < 0.5 || a_sunDir.z <= 0.02) return 1.0;
		// Down the sun ray to the camera's plane, where the map was projected.
		const float2 ground = a_relative.xy - a_sunDir.xy * (a_relative.z / a_sunDir.z) + a_cameraXY;
		const float2 uv = (ground - a_cloudMap.xy) / a_cloudMap.z + 0.5;
		if (any(uv < 0.0) || any(uv > 1.0))
			return 1.0;
		const float transmittance = a_map.SampleLevel(a_sampler, uv, 0);
		return lerp(1.0, transmittance, a_strength);
	}
}

#endif
