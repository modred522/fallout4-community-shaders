#ifndef FO4_ATMOSPHERE_CLOUDS_HLSLI
#define FO4_ATMOSPHERE_CLOUDS_HLSLI

// Cloud shadow map consumers. The map is top-down, anchored in world XY (origin and extent: Frame.cloudMap,
// FO4/Atmosphere/Rows.hlsli ATMOSPHERE_ROW_CLOUD_MAP), and holds the transmittance of the sun's ray from a ground point
// through the clouds, written by the active cloud provider (CloudsCS.hlsl for the game's 2D layers; a volumetric
// provider writes the same map). A point above the ground moves down its sun ray to the ground plane before the lookup.

namespace Atmosphere
{
	// a_cloudMap: Frame.cloudMap; a_strength: Frame.cloudShadowStrength; a_relative: camera-relative world position;
	// a_cameraXY: CameraPosAdjust; a_beyond: the shadow where the map does not reach (1, or a cloud deck's mean,
	// FO4/Atmosphere/Deck.hlsli DeckShadow).
	float CloudShadow(Texture2D<float> a_map, SamplerState a_sampler, float4 a_cloudMap, float a_strength, float3 a_relative, float2 a_cameraXY, float3 a_sunDir, float a_beyond)
	{
		[branch] if (a_cloudMap.w < 0.5 || a_sunDir.z <= 0.02) return a_beyond;
		// Down the sun ray to the camera's plane, where the map was projected.
		const float2 ground = a_relative.xy - a_sunDir.xy * (a_relative.z / a_sunDir.z) + a_cameraXY;
		const float2 uv = (ground - a_cloudMap.xy) / a_cloudMap.z + 0.5;
		if (any(uv < 0.0) || any(uv > 1.0))
			return a_beyond;
		const float transmittance = a_map.SampleLevel(a_sampler, uv, 0);
		return lerp(1.0, transmittance, a_strength);
	}

	float CloudShadow(Texture2D<float> a_map, SamplerState a_sampler, float4 a_cloudMap, float a_strength, float3 a_relative, float2 a_cameraXY, float3 a_sunDir)
	{
		return CloudShadow(a_map, a_sampler, a_cloudMap, a_strength, a_relative, a_cameraXY, a_sunDir, 1.0);
	}

	// Light-space orthographic 3-channel Beer Shadow Map (UE 5.6 VolumetricCloudCommon.ush GetCloudVolumetricShadow):
	//   bsm.x = frontDepthKm along -sunDir from light-space near plane
	//   bsm.y = mean extinction (per km) inside the 3D volumetric cloud layer
	//   bsm.z = max accumulated peak-free optical depth across the cloud layer
	// Never divides by sunDir.z (crisp down to 0.3 deg sunrise/sunset) and automatically keeps air above clouds unshadowed.
	// Outputs the peak-free optical depth a_cloudTau (0 outside map / above clouds) so callers can evaluate conservative
	// multi-scattered cloud forward transmission alongside direct beam attenuation exp(-a_cloudTau).
	float BeerCloudShadow(Texture2D<float4> a_bsm, SamplerState a_sampler, float4 a_anchor, float4 a_right, float4 a_up, float4 a_light,
		float a_strength, float3 a_relativeKm, float a_beyond, out float a_cloudTau)
	{
		a_cloudTau = 0.0;
		[branch] if (a_up.w < 0.5) return a_beyond;
		const float3 rel = a_relativeKm - a_anchor.xyz;
		const float2 uv = float2(dot(rel, a_right.xyz), dot(rel, a_up.xyz)) / max(a_right.w, 1e-3) + 0.5;
		const float2 edge = saturate(min(uv, 1.0 - uv) * 20.0);
		const float edgeWeight = edge.x * edge.y;
		[branch] if (edgeWeight <= 0.0) return a_beyond;
		const float3 bsm = a_bsm.SampleLevel(a_sampler, uv, 0).rgb;
		const float sampleDepthKm = a_anchor.w - dot(rel, a_light.xyz);
		const float cloudTau = min(bsm.z, bsm.y * max(sampleDepthKm - bsm.x, 0.0));
		a_cloudTau = cloudTau * edgeWeight;
		const float transmittance = exp(-cloudTau);
		return lerp(a_beyond, lerp(1.0, transmittance, a_strength), edgeWeight);
	}

	float BeerCloudShadow(Texture2D<float4> a_bsm, SamplerState a_sampler, float4 a_anchor, float4 a_right, float4 a_up, float4 a_light,
		float a_strength, float3 a_relativeKm, float a_beyond)
	{
		float unusedTau;
		return BeerCloudShadow(a_bsm, a_sampler, a_anchor, a_right, a_up, a_light, a_strength, a_relativeKm, a_beyond, unusedTau);
	}
}

#endif
