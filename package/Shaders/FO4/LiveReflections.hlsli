#ifndef FO4_LIVE_REFLECTIONS_HLSLI
#define FO4_LIVE_REFLECTIONS_HLSLI

// The live reflection environment of the deferred composite and the translucent surfaces. The includer declares
// DynamicCubemaps::EnvReflectionsTexture and EnvTexture at its own registers first.
#include "FO4/SkylightingConsumer.hlsli"

// FO4: IBL builds pair the specular lobe with visibility.
#ifdef IBL
#	define FO4_SPECULAR_LOBE(skylightingSpecular) skylightingSpecular.specular
#else
#	define FO4_SPECULAR_LOBE(skylightingSpecular) skylightingSpecular
#endif

namespace LiveReflections
{
	// The last sampled ray and the sky's share in it; further samples along the same ray reuse both.
	static float LiveSkyVis = 1.0;
	static float3 LiveReflDirWS = float3(0.0, 0.0, 1.0);

	// Single unified live sky/world reflection sampler shared by Unified PBR, legacy wet/water and translucent surfaces:
	// blends GGX-prefiltered DynamicCubemaps::EnvTexture (world bounce) and EnvReflectionsTexture (world + sky)
	// by Skylighting specular visibility in literal linear HDR SceneColor units at true physical roughness mip.
	bool TryUnifiedLiveCubemap(SamplerState probeSampler, float3 direction, float3 viewPosition,
		float3 normalView, float roughness, float horizonClampWeight, out float3 color)
	{
		color = 0.0;
		if (FO4SharedData::EnabledDynamicCubemaps == 0)
			return false;
		const float r = clamp(roughness, 0.04, 1.0);
		// FO4: native sites pass the antipodal ray; the live cube stores true reflection rays.
		float3 sampleDir = normalize(-direction);
		if (horizonClampWeight > 0.01)
			sampleDir = normalize(float3(sampleDir.xy, max(sampleDir.z, lerp(-1.0, 0.03, saturate(horizonClampWeight)))));
		LiveReflDirWS = sampleDir;

		uint envWidth, envHeight, envLevels;
		DynamicCubemaps::EnvTexture.GetDimensions(0, envWidth, envHeight, envLevels);
		const bool hasEnv = (envWidth > 0 && envLevels > 0);

		// Interior zero-loss fast path: never sample EnvReflectionsTexture (which is discarded indoors) when EnvTexture is bound.
		[branch] if (SharedData::InInterior && hasEnv)
		{
			const float envMip = clamp(r * float(envLevels - 1), 0.0, float(envLevels - 1));
			LiveSkyVis = 0.0;
			color = max(0.0, DynamicCubemaps::EnvTexture.SampleLevel(probeSampler, sampleDir, envMip).xyz);
			return true;
		}

		uint liveWidth, liveHeight, liveLevels;
		DynamicCubemaps::EnvReflectionsTexture.GetDimensions(0, liveWidth, liveHeight, liveLevels);
		if (liveWidth == 0 || liveLevels == 0)
			return false;
		const float lastMip = float(liveLevels - 1);
		const float sampleMip = clamp(r * lastMip, 0.0, lastMip);
		if (!hasEnv) {
			LiveSkyVis = 1.0;
			color = max(0.0, DynamicCubemaps::EnvReflectionsTexture.SampleLevel(probeSampler, sampleDir, sampleMip).xyz);
			return true;
		}

		const float skyVis = saturate(FO4_SPECULAR_LOBE(FO4_SKYLIGHTING_SPECULAR_ROUGHNESS(viewPosition, normalView, r)));
		LiveSkyVis = skyVis;
		// Zero-loss single-cube fast paths: skip unused EnvTexture on open sky (skyVis == 1) and unused EnvReflectionsTexture under full cover (skyVis == 0).
		[branch] if (skyVis >= 0.999)
		{
			color = max(0.0, DynamicCubemaps::EnvReflectionsTexture.SampleLevel(probeSampler, sampleDir, sampleMip).xyz);
			return true;
		}
		const float envMip = clamp(r * float(envLevels - 1), 0.0, float(envLevels - 1));
		const float3 envSample = max(0.0, DynamicCubemaps::EnvTexture.SampleLevel(probeSampler, sampleDir, envMip).xyz);
		[branch] if (skyVis <= 0.001)
		{
			color = envSample;
			return true;
		}
		const float3 fullSample = max(0.0, DynamicCubemaps::EnvReflectionsTexture.SampleLevel(probeSampler, sampleDir, sampleMip).xyz);
		color = lerp(envSample, fullSample, skyVis);
		return true;
	}

	// Any other ray from the same point: keeps the sky's share of the last sampled one.
	float3 SampleLiveCubemap(SamplerState probeSampler, float3 rayWS, float roughness)
	{
		const float r = clamp(roughness, 0.04, 1.0);
		uint envWidth, envHeight, envLevels;
		DynamicCubemaps::EnvTexture.GetDimensions(0, envWidth, envHeight, envLevels);
		const bool hasEnv = (envWidth > 0 && envLevels > 0);
		[branch] if (LiveSkyVis <= 0.001 && hasEnv)
		{
			return max(0.0, DynamicCubemaps::EnvTexture.SampleLevel(probeSampler, rayWS, r * float(envLevels - 1)).xyz);
		}
		uint liveWidth, liveHeight, liveLevels;
		DynamicCubemaps::EnvReflectionsTexture.GetDimensions(0, liveWidth, liveHeight, liveLevels);
		if (liveWidth == 0 || liveLevels == 0)
			return 0.0;
		const float3 fullSample = max(0.0, DynamicCubemaps::EnvReflectionsTexture.SampleLevel(probeSampler, rayWS, r * float(liveLevels - 1)).xyz);
		if (!hasEnv || LiveSkyVis >= 0.999)
			return fullSample;
		const float3 envSample = max(0.0, DynamicCubemaps::EnvTexture.SampleLevel(probeSampler, rayWS, r * float(envLevels - 1)).xyz);
		return lerp(envSample, fullSample, LiveSkyVis);
	}

	// Reuses cached LiveReflDirWS & LiveSkyVis from TryUnifiedLiveCubemap (zero duplicate Skylighting work)
	// for ClearCoat substrate rough reflections and Fuzz broad hemisphere sheen irradiance.
	float3 SampleSecondaryLiveCubemap(SamplerState probeSampler, float roughness)
	{
		return SampleLiveCubemap(probeSampler, LiveReflDirWS, roughness);
	}
}
#endif
