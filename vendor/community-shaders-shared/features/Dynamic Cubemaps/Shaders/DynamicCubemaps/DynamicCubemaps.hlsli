#ifndef DYNAMICCUBEMAPS_HLSLI
#define DYNAMICCUBEMAPS_HLSLI

#include "Common/BRDF.hlsli"
#include "Common/ColorManagement.hlsli"

#if defined(SKYLIGHTING)
#	include "Skylighting/Skylighting.hlsli"
#endif

#if defined(IBL)
#	include "IBL/IBL.hlsli"
#endif

namespace DynamicCubemaps
{
#ifndef DYNAMIC_CUBEMAPS_REFLECTIONS_REGISTER
#	define DYNAMIC_CUBEMAPS_REFLECTIONS_REGISTER t30
#endif
#ifndef DYNAMIC_CUBEMAPS_ENVIRONMENT_REGISTER
#	define DYNAMIC_CUBEMAPS_ENVIRONMENT_REGISTER t31
#endif
	TextureCube<float3> EnvReflectionsTexture : register(DYNAMIC_CUBEMAPS_REFLECTIONS_REGISTER);
	TextureCube<float3> EnvTexture : register(DYNAMIC_CUBEMAPS_ENVIRONMENT_REGISTER);

	float3 GetNormalizedSpecularIrradiance(TextureCube<float3> cube, SamplerState colorSampler, float3 direction, float roughness)
	{
		float directionalAmbient = Color::RGBToLuminance(Color::Ambient(max(0, SharedData::GetAmbient(direction)))) * Color::ReflectionNormalisationScale;
		float3 irradiance = cube.SampleLevel(colorSampler, direction, roughness * 8.0);
		float luminance = Color::RGBToLuminance(cube.SampleLevel(colorSampler, direction, 15));
		return ColorManagement::SceneToLinear((irradiance / max(luminance, 0.001)) * directionalAmbient);
	}

#if !defined(WATER) && !defined(DYNAMIC_CUBEMAPS_CUSTOM_CONSUMER)

#	if defined(SKYLIGHTING)
	float3 GetDynamicCubemapSpecularIrradiance(float3 N, float3 V, float roughness, float3 positionMS, sh2 skylighting, float skylightingFadeOut)
#	else
	float3 GetDynamicCubemapSpecularIrradiance(float3 N, float3 V, float roughness, float3 positionMS)
#	endif
	{
#	if defined(DEFERRED)
		return 1.0;
#	else
		float3 R = reflect(-V, N);

		float level = roughness * 8.0;

		float3 finalIrradiance = 0;

		float directionalAmbientColorSpecular = Color::RGBToLuminance(Color::Ambient(
													max(0, SharedData::GetAmbient(R)))) *
		                                        Color::ReflectionNormalisationScale;

#		if defined(IBL) && defined(LIGHTING)
		const bool inWorld = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld);
		const bool inReflection = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InReflection);
		const bool useStaticIBL = SharedData::iblSettings.EnableIBL && SharedData::iblSettings.UseStaticIBL && !inWorld && !inReflection;
#		else
		const bool useStaticIBL = false;
#		endif

		if (!useStaticIBL) {
#		if defined(SKYLIGHTING)
			float skylightingSpecular = 0.0;
			float skylightingVisibility = 1.0;
			if (!SharedData::InInterior) {
				skylightingSpecular = Skylighting::EvaluateSpecular(skylighting, SphericalHarmonics::FauxSpecularLobe(N, V, roughness), skylightingFadeOut);
				skylightingVisibility = Skylighting::EvaluateVisibility(skylighting, skylightingFadeOut);
			}
#		endif

#		if defined(IBL)
			if (SharedData::iblSettings.EnableIBL) {
				float3 envSample = EnvTexture.SampleLevel(SampColorSampler, R, level);
				float3 fullSample = EnvReflectionsTexture.SampleLevel(SampColorSampler, R, level);
				float3 envSpecular = 0.0;
				float3 skySpecular = 0.0;

				if (SharedData::iblSettings.DALCMode >= 2) {
					// Mode 2/3: DALC-normalized env scaled by DALCAmount + sky overlay
					float envLum = Color::RGBToLuminance(EnvTexture.SampleLevel(SampColorSampler, R, 15));
					envSpecular = ColorManagement::SceneToLinear((envSample / max(envLum, 0.001)) * directionalAmbientColorSpecular) * SharedData::iblSettings.DALCAmount;
					skySpecular = ColorManagement::SceneToLinear(max(0, fullSample - envSample)) * SharedData::iblSettings.SkyIBLScale;
#			if defined(SKYLIGHTING)
					envSpecular *= (SharedData::iblSettings.DALCMode == 3) ? skylightingVisibility : 1.0;
					skySpecular *= skylightingSpecular;
#			endif
				} else {
					// Mode 0/1: IBL ratio-based
					float3 ratio = ImageBasedLighting::GetCachedIBLRatio();
					envSpecular = ColorManagement::SceneToLinear(envSample * ratio) * SharedData::iblSettings.EnvIBLScale;
					skySpecular = ColorManagement::SceneToLinear(max(0, fullSample - envSample)) * SharedData::iblSettings.SkyIBLScale;
#			if defined(SKYLIGHTING)
					skySpecular *= skylightingSpecular;
#			endif
				}
				if (SharedData::InInterior) {
					skySpecular = 0;
				}

				float3 reflectionsSpecular = ColorManagement::SceneToLinear(fullSample) * SharedData::iblSettings.SkyIBLScale;
#			if defined(SKYLIGHTING)
				reflectionsSpecular *= skylightingSpecular;
#			endif
				finalIrradiance = ImageBasedLighting::ApplyAmbientReflectionFallback(envSpecular, skySpecular, reflectionsSpecular, positionMS);
			} else
#		endif
			{
				// Fallback without IBL: normalize-by-luminance with DALC
#		if defined(SKYLIGHTING)
				if (SharedData::InInterior) {
					finalIrradiance = GetNormalizedSpecularIrradiance(EnvTexture, SampColorSampler, R, roughness);
				} else {
					float3 specularIrradianceReflections = 0.0;
					if (skylightingSpecular > 0.0) {
						specularIrradianceReflections = EnvReflectionsTexture.SampleLevel(SampColorSampler, R, level);
						float lum = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(SampColorSampler, R, 15));
						specularIrradianceReflections = (specularIrradianceReflections / max(lum, 0.001)) * directionalAmbientColorSpecular;
						specularIrradianceReflections = ColorManagement::SceneToLinear(specularIrradianceReflections);
					}
					float3 specularIrradiance = 0.0;
					if (skylightingSpecular < 1.0) {
						specularIrradiance = EnvTexture.SampleLevel(SampColorSampler, R, level);
						float lum = Color::RGBToLuminance(EnvTexture.SampleLevel(SampColorSampler, R, 15));
						float dalcScaled = ColorManagement::SceneColor::ScaleByLinear(directionalAmbientColorSpecular, skylightingSpecular);
						specularIrradiance = (specularIrradiance / max(lum, 0.001)) * dalcScaled;
						specularIrradiance = ColorManagement::SceneToLinear(specularIrradiance);
					}
					finalIrradiance = lerp(specularIrradiance, specularIrradianceReflections, skylightingSpecular);
				}
#		else
				finalIrradiance = GetNormalizedSpecularIrradiance(EnvReflectionsTexture, SampColorSampler, R, roughness);
#		endif
			}
		} else {
#		if defined(IBL) && defined(LIGHTING)
			// StaticSpecularIBLTexture is hardcoded to 8 mips (IBL.cpp); do not share the dynamic cubemap scale.
			float3 specularIrradiance = ImageBasedLighting::StaticSpecularIBLTexture.SampleLevel(SampColorSampler, R.xzy, roughness * 7.0).xyz;
			finalIrradiance = specularIrradiance;
#		endif
		}

		return finalIrradiance;
#	endif
	}
#endif  // !WATER
}
#endif  // DYNAMICCUBEMAPS_HLSLI
