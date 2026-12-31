#ifndef DFTILEDLIGHTING_VARIANT
#	error "DFTILEDLIGHTING_VARIANT must be 0, 1, 2, or 3"
#endif

#if DFTILEDLIGHTING_VARIANT < 0 || DFTILEDLIGHTING_VARIANT > 3
#	error "DFTILEDLIGHTING_VARIANT must be 0, 1, 2, or 3"
#endif

#if DFTILEDLIGHTING_VARIANT == 0
#	include "DFTiledLighting/DepthBoundsCS.hlsli"
#elif DFTILEDLIGHTING_VARIANT == 3
#	include "DFTiledLighting/TileCullCS.hlsli"
#else

#	if defined(VANILLA_PBR)
#		include "FO4/PBR.hlsli"
#	endif
#	if defined(SUBSURFACE_SCATTERING)
#		include "FO4/Skin.hlsli"
#	endif
#	include "FO4/ShaderFixes.hlsli"
#	include "FO4/SphereMapNormal.hlsli"
#	include "FO4/HairSpecularConsumer.hlsli"
#	ifdef LIGHT_LIMIT_FIX
#		include "FO4/LightLimitFixConsumer.hlsli"
StructuredBuffer<LightLimitFix::Light> LightLimitFixLights : register(t8);
#	endif
#	if defined(GLOBAL_ILLUMINATION) || defined(RAY_TRACING)
#		include "FO4/VoxelLocalShadow.hlsli"
#	endif
#	ifdef FO4_FOLIAGE
#		include "FO4/Foliage.hlsli"
#	endif

cbuffer TiledLightingParameters : register(b0)
{
#	if DFTILEDLIGHTING_VARIANT == 1
	float4 TiledParams[4];
#	else
	float4 TiledParams[7];
#	endif
};

cbuffer DeferredPerFrame : register(b12)
{
	row_major float4x4 WorldToView;
	row_major float4x4 ViewToClip;
	row_major float4x4 WorldToClip;
	row_major float4x4 ViewToWorld;
	row_major float4x4 ClipToWorld;
	row_major float4x4 ClipToView;
	row_major float4x4 FirstPersonClipToView;
	float4 HairSpecularScaleAndPower;
	float4 HairSpecularShift;
};

Texture2D<float4> MainDepth : register(t0);
Texture2D<float4> GBufferAlbedo : register(t1);
Texture2D<float4> GBufferNormal : register(t2);
Texture2D<float4> GBufferMaterial : register(t4);

struct TiledLight
{
	uint Flags;
	float4 PositionRadius;
	float3 Color;
	float3 Attenuation;
	float Padding;
};

struct TileLightList
{
	uint Count;
	uint Indices[127];
};

StructuredBuffer<TiledLight> Lights : register(t6);
StructuredBuffer<TileLightList> TileLists : register(t7);
RWTexture2D<float4> DiffuseOutput : register(u0);
RWTexture2D<float4> SpecularOutput : register(u1);

float3 DecodeOctahedralNormal(float2 encoded)
{
	float2 octahedral = FO4GBuffer::UnpackSphereMapXY(encoded);
	float lengthSquared = dot(octahedral, octahedral);
	float2 reconstruction =
		1.0 - lengthSquared * float2(0.25, 0.5);
	float scale = sqrt(reconstruction.x);
	float2 decodedXY = octahedral * scale;
	float decodedZ = -reconstruction.y;
	return float3(decodedXY, decodedZ);
}

#	if DFTILEDLIGHTING_VARIANT == 2
#		include "FO4/AmbientConsumer.hlsli"
float3 EvaluateAmbientGradient(float3 direction)
{
	float4 directionH = float4(direction, 1.0);
	float3 encoded;
	encoded.x = dot(TiledParams[4], directionH);
	encoded.y = dot(TiledParams[5], directionH);
	encoded.z = dot(TiledParams[6], directionH);
	return exp2(log2(ShaderFixes::LogInput(encoded)) * 2.2);
}
#	endif

void ShadeTiledPixel(uint tileIndex, uint2 pixel)
{
	float3 diffuseAccum = 0.0;
	float3 specularAccum = 0.0;

#	if DFTILEDLIGHTING_VARIANT == 2
	float depth = MainDepth.Load(uint3(pixel, 0)).x;
#		if defined(FO4CS_SUBSTRATE) || defined(VANILLA_PBR) || defined(LIGHT_LIMIT_FIX) || defined(SUBSURFACE_SCATTERING) || defined(GLOBAL_ILLUMINATION) || defined(RAY_TRACING) || defined(FO4_FOLIAGE)
	// Phase P5-A (C-5): Sky pixels never consume tiled ambient or tiled point/spot lights.
	if (depth >= 0.999999) {
		DiffuseOutput[pixel] = 0.0;
		SpecularOutput[pixel] = 0.0;
		return;
	}
#		endif
	bool nearDepth = depth <= 0.01;
	float linearDepth;
	float4 reprojection0;
	float4 reprojection1;
	float4 reprojection2;
	float4 reprojection3;
	if (nearDepth) {
		linearDepth = depth * 100.0;
		reprojection0 = FirstPersonClipToView[0];
		reprojection1 = FirstPersonClipToView[1];
		reprojection2 = FirstPersonClipToView[2];
		reprojection3 = FirstPersonClipToView[3];
	} else {
		linearDepth = depth * 1.01 - 0.01;
		reprojection0 = ClipToView[0];
		reprojection1 = ClipToView[1];
		reprojection2 = ClipToView[2];
		reprojection3 = ClipToView[3];
	}
	float2 pixelFloat = (float2)pixel;
	float4 ndcParts =
		TiledParams[3].xxyy * pixelFloat.xxyy;
	ndcParts.z = 1.0 - ndcParts.z;
	float2 ndc = ndcParts.xz * 2.0 - 1.0;
	float4 projected = float4(ndc, linearDepth, 1.0);
	float4 positionH;
	positionH.x = dot(reprojection0, projected);
	positionH.y = dot(reprojection1, projected);
	positionH.z = dot(reprojection2, projected);
	positionH.w = dot(reprojection3, projected);
	float3 positionView = positionH.xyz / positionH.www;

	float3 normalView = DecodeOctahedralNormal(
		GBufferNormal.Load(uint3(pixel, 0)).xy);
	float4 viewData;
	viewData.x = rsqrt(dot(-positionView, -positionView));
	viewData.yzw = -positionView * viewData.x;
	float positionViewInverseLength = viewData.x;
	float3 viewDirection = viewData.yzw;
	float4 materialStored = GBufferMaterial.Load(uint3(pixel, 0));
	float4 material = ShaderFixes::VanillaMaterial(materialStored);
	FO4_HAIR_DECODE(hair, float2(pixel), materialStored);

	bool materialOne = abs(material.w * 255.0 - 1.0) < 0.25;
	float materialSpecular = materialOne ? 0.0 : material.y;
	FO4_AMBIENT_SKYLIGHTING_SET(float2(pixel), positionView, normalView);
	diffuseAccum = FO4Ambient::Diffuse(EvaluateAmbientGradient(normalView), normalView);
	FO4_HAIR_AMBIENT(hair, diffuseAccum, float2(pixel), positionView, EvaluateAmbientGradient);
#		if defined(VANILLA_PBR)
	const bool unifiedPbrAmbient = FO4PBR::IsPBRMaterial(material.w);
	if (unifiedPbrAmbient)
		diffuseAccum *= saturate(material.z);
#		endif

	float normalDotView = dot(normalView, viewDirection);
	float3 reflectionDirection =
		2.0 * normalDotView * normalView - viewDirection;
	float oneMinusNormalDotView = 1.0 - saturate(normalDotView);
	float ambientExponent = 3.0 - material.x;
	float oneMinusNormalDotViewLog =
		log2(oneMinusNormalDotView);
	float ambientSpecularFactor =
		exp2(ambientExponent * oneMinusNormalDotViewLog) * 0.25;

	float3 ambientReflection =
		FO4Ambient::Specular(EvaluateAmbientGradient(reflectionDirection));
	ambientReflection *= ambientSpecularFactor;
	ambientReflection *= materialSpecular;
#		if defined(SUBSURFACE_SCATTERING)
	[branch] if (Skin::UseGGX(material.w))
		ambientReflection = Skin::AmbientSpecular(normalDotView, material.x, material.y) *
	                        FO4Ambient::Specular(EvaluateAmbientGradient(reflectionDirection));
#		endif
#		if defined(VANILLA_PBR)
	[branch] if (unifiedPbrAmbient)
	{
		if (FO4PBR::HasDynamicCubemaps()) {
			ambientReflection = 0.0;
		} else {
			const float3 pbrAmbBase = GBufferAlbedo.Load(uint3(pixel, 0)).rgb;
			const float pbrAmbF0 = FO4PBR::DecodeDielectricF0(FO4PBR::EnvironmentGBufferTexture.Load(uint3(pixel, 0)).x);
			const float3 F0 = lerp(pbrAmbF0.xxx, pbrAmbBase, saturate(material.y));
			ambientReflection = FO4PBR::EvaluateEnvBRDF(material.x, saturate(normalDotView), F0) *
			                    FO4Ambient::Specular(EvaluateAmbientGradient(reflectionDirection)) * saturate(material.z);
		}
	}
#		endif
	specularAccum = ambientReflection;
#	endif

	uint lightCount = TileLists[tileIndex].Count;
	if (lightCount != 0) {
#	if DFTILEDLIGHTING_VARIANT == 1
		float depth = MainDepth.Load(uint3(pixel, 0)).x;
		bool nearDepth = depth <= 0.01;
		float linearDepth;
		float4 reprojection0;
		float4 reprojection1;
		float4 reprojection2;
		float4 reprojection3;
		if (nearDepth) {
			linearDepth = depth * 100.0;
			reprojection0 = FirstPersonClipToView[0];
			reprojection1 = FirstPersonClipToView[1];
			reprojection2 = FirstPersonClipToView[2];
			reprojection3 = FirstPersonClipToView[3];
		} else {
			linearDepth = depth * 1.01 - 0.01;
			reprojection0 = ClipToView[0];
			reprojection1 = ClipToView[1];
			reprojection2 = ClipToView[2];
			reprojection3 = ClipToView[3];
		}
		float2 pixelFloat = (float2)pixel;
		float4 ndcParts =
			TiledParams[3].xxyy * pixelFloat.xxyy;
		ndcParts.z = 1.0 - ndcParts.z;
		float2 ndc = ndcParts.xz * 2.0 - 1.0;
		float4 projected = float4(ndc, linearDepth, 1.0);
		float4 positionH;
		positionH.x = dot(reprojection0, projected);
		positionH.y = dot(reprojection1, projected);
		positionH.z = dot(reprojection2, projected);
		positionH.w = dot(reprojection3, projected);
		float3 positionView = positionH.xyz / positionH.www;

		float3 normalView = DecodeOctahedralNormal(
			GBufferNormal.Load(uint3(pixel, 0)).xy);
		float positionViewInverseLength =
			rsqrt(dot(-positionView, -positionView));
		float3 viewDirection =
			-positionView * positionViewInverseLength;
		float4 materialStored = GBufferMaterial.Load(uint3(pixel, 0));
		float4 material = ShaderFixes::VanillaMaterial(materialStored);
		FO4_HAIR_DECODE(hair, float2(pixel), materialStored);
#	endif

		float roughness = 1.0 - material.x;
#	if DFTILEDLIGHTING_VARIANT == 1
		float specularScale = material.y * 3.1415927;
		bool materialOne = abs(material.w * 255.0 - 1.0) < 0.25;
#	endif
		float4 albedoFull = GBufferAlbedo.Load(uint3(pixel, 0));
		float albedoAlpha = albedoFull.w;
#	if defined(VANILLA_PBR)
		const bool isUnifiedPbr = FO4PBR::IsPBRMaterial(material.w);
		float4 pbrEnvSample = isUnifiedPbr ? FO4PBR::EnvironmentGBufferTexture.Load(uint3(pixel, 0)) : float4(0.25, 0.0, 0.0, 0.0);
#	endif
		float specularExponent = exp2(material.x * 10.0 + 1.0);
		lightCount = min(lightCount, 127u);

		float materialNormalDotView = dot(ShaderFixes::HairDirection(materialStored), viewDirection);
		float materialViewSine =
			sqrt(1.0 - min(materialNormalDotView * materialNormalDotView, 1.0));
		float normalDotView = dot(normalView, viewDirection);

#	if DFTILEDLIGHTING_VARIANT == 2
		float rimExponent =
			oneMinusNormalDotViewLog * 0.01;
#	endif
		float sinPrimary;
		float cosPrimary;
		float sinSecondary;
		float cosSecondary;
		sincos(HairSpecularShift.y, sinPrimary, cosPrimary);
		sincos(HairSpecularShift.x, sinSecondary, cosSecondary);

		float3 viewTangent =
			viewDirection - normalView * normalDotView;
		float oneMinusNormalDotViewSquared =
			1.0 - normalDotView * normalDotView;
		float normalDotViewSaturated = saturate(normalDotView);
		float specularNormalization =
			(specularExponent + 2.0) * 0.15915494;
		float inverseNormalDotView = 1.0 / normalDotViewSaturated;
#	if DFTILEDLIGHTING_VARIANT == 2
		float specularScale = materialSpecular * 3.1415927;
		float rimView = exp2(rimExponent);
#	else
		float rimView =
			exp2(log2(1.0 - normalDotViewSaturated) * 0.01);
#	endif

#	if defined(GLOBAL_ILLUMINATION) || defined(RAY_TRACING)
		const bool giVoxelLocalShadowActive = !nearDepth && FO4VoxelLocalShadow::IsActive();
		bool pixelGeoReady = false;
		float3 pixelPosWS = 0.0;
		float3 pixelNormalWS = 0.0;
#	endif

		[loop] for (uint i = 0; i < lightCount; ++i)
		{
			TiledLight light = Lights[TileLists[tileIndex].Indices[i]];
#	ifdef LIGHT_LIMIT_FIX
			LightLimitFix::Light lightData = (LightLimitFix::Light)0;
			[branch] if (FO4SharedData::EnabledLightLimitFix != 0)
			{
				lightData = LightLimitFixLights[TileLists[tileIndex].Indices[i]];
				light.Color = FO4LightLimitFix::GetColor(light.Color, lightData);
			}
#	endif
			float3 toLight = light.PositionRadius.xyz - positionView;
			float distanceSquared = dot(toLight, toLight);
#	if defined(FO4CS_SUBSTRATE) || defined(VANILLA_PBR) || defined(LIGHT_LIMIT_FIX) || defined(SUBSURFACE_SCATTERING) || defined(GLOBAL_ILLUMINATION) || defined(RAY_TRACING) || defined(FO4_FOLIAGE)
			// Phase P5-A (C-5): Evaluate exact distance attenuation BEFORE full GGX/Skin/Hair/Foliage/SSS BRDF
			// so out-of-range lights (zero attenuation) skip 100% of shading ALU with mathematically identical output!
			float dist = sqrt(distanceSquared);
			float normalizedDistance = saturate(dist / light.PositionRadius.w);
			float falloffPower =
				exp2(
#		if DFTILEDLIGHTING_VARIANT == 2 || defined(OG)
					light.Attenuation.z *
					log2(normalizedDistance));
#		else
					log2(normalizedDistance) *
					light.Attenuation.z);
#		endif
			float falloff = saturate(
				light.Attenuation.y * falloffPower +
				light.Attenuation.x);
			float attenuation =
				exp2(log2(1.0 - falloff) * 2.2);
#		ifdef LIGHT_LIMIT_FIX
			attenuation = FO4LightLimitFix::GetAttenuation(
				lightData, dist, attenuation);
#		endif
			if (attenuation <= 1e-5)
				continue;
#	endif
			float3 diffuse = light.Color;
			float3 specular;

			if ((light.Flags & 8u) == 0) {
				bool ignoreRim = (light.Flags & 4u) != 0;
				float inverseDistance = rsqrt(distanceSquared);
				float3 lightDirection = toLight * inverseDistance;
				float normalDotLight = dot(normalView, lightDirection);
				float normalDotLightPositive = max(normalDotLight, 0.0);
				float3 normalDotLightSaturated =
					min(normalDotLightPositive.xxx, 1.0.xxx);

				if (materialOne) {
					float materialNormalDotLight =
						dot(ShaderFixes::HairDirection(materialStored), lightDirection);
					float materialLightSine =
						sqrt(1.0 - min(
									   materialNormalDotLight * materialNormalDotLight,
									   1.0));

					float primary =
						-materialNormalDotLight * cosPrimary -
						materialLightSine * sinPrimary;
					float primaryPerpendicular =
						sqrt(1.0 - primary * primary);
					float primaryVisibility = max(
						primary * materialNormalDotView +
							materialViewSine * primaryPerpendicular,
						0.0);
					float primaryPower =
						exp2(log2(primaryVisibility) * HairSpecularScaleAndPower.w);
					float primaryIntensity = saturate(
						HairSpecularScaleAndPower.z * primaryPower +
						normalDotLightPositive);
					primaryIntensity = min(albedoAlpha, primaryIntensity);
					diffuse = light.Color * primaryIntensity;

					[branch] if ((light.Flags & 16u) != 0)
					{
						float secondary =
							-materialNormalDotLight * cosSecondary -
							materialLightSine * sinSecondary;
						float secondaryPerpendicular =
							sqrt(1.0 - secondary * secondary);
						float secondaryVisibility = max(
							secondary * materialNormalDotView +
								materialViewSine * secondaryPerpendicular,
							0.0);
						float secondaryPower =
							exp2(
								log2(secondaryVisibility) *
								HairSpecularScaleAndPower.y) *
							HairSpecularScaleAndPower.x;
						specular =
							light.Color * secondaryPower *
							normalDotLightSaturated.z;
					}
					else
					{
						specular = 0.0;
					}
				} else {
					float activeRoughness =
						(light.Flags & 2u) != 0 ? 0.0 : roughness;
					float3 diffuseFactors;
					[branch] if (activeRoughness != 0.0)
					{
						float3 lightTangent =
							lightDirection -
							normalView * normalDotLight;
						float tangentDot =
							dot(viewTangent, lightTangent);

						float roughnessSquared =
							activeRoughness * activeRoughness;
						float2 visibilityRatios =
							roughnessSquared.xx /
							(roughnessSquared.xx +
								float2(0.57, 0.09));
						float visibilityA = visibilityRatios.x;
						float visibilityB = visibilityRatios.y;
						visibilityA =
							1.0 - 0.5 * visibilityA;
						visibilityB *= 0.45;
						float tangentSine = sqrt(saturate(
							oneMinusNormalDotViewSquared *
							(1.0 - normalDotLight * normalDotLight)));
						float tangentRatio =
							tangentSine /
							max(normalDotView, normalDotLight);
						float visibility =
							visibilityB * max(tangentDot, 0.0) *
								tangentRatio +
							visibilityA;
						diffuseFactors = ShaderFixes::LitOnly(
							normalDotLight, normalDotLightPositive * visibility);
					}
					else
					{
						diffuseFactors = normalDotLightSaturated;
					}
					diffuse = light.Color * diffuseFactors;
#	if defined(VANILLA_PBR)
					[branch] if (isUnifiedPbr)
						diffuse = light.Color * FO4PBR::EvaluateDirectDiffuseEx(normalView, viewDirection, lightDirection, material, albedoFull, pbrEnvSample);
#	endif

					[branch] if ((light.Flags & 16u) != 0)
					{
						// clang-format off
#	if defined(SUBSURFACE_SCATTERING)
						[branch] if (Skin::UseGGX(material.w)) {
						specular = light.Color * Skin::Specular(normalView, viewDirection, lightDirection,
													 material.x, material.y, false, 0.0, material.w);
						} else {
#	endif
#	if defined(VANILLA_PBR)
						[branch] if (isUnifiedPbr) {
						specular = light.Color * FO4PBR::EvaluateDirectSpecularEx(normalView, viewDirection, lightDirection,
													 material, albedoFull, pbrEnvSample);
						} else if (FO4PBR::UseEyeSpecialHandling(material.w)) {
						specular = light.Color * FO4PBR::EvaluateEyeSpecular(normalView, viewDirection, lightDirection);
						} else {
#	endif
						float3 halfway =
							lightDirection -
							positionView * positionViewInverseLength;
						halfway *= rsqrt(dot(halfway, halfway));
						float viewDotHalf =
							saturate(dot(viewDirection, halfway));
						float normalDotHalf =
							saturate(dot(halfway, normalView));
						float distribution =
							specularNormalization *
							exp2(
								log2(normalDotHalf) *
								specularExponent);
#	if defined(SUBSURFACE_SCATTERING)
						distribution = Skin::NativeLobe(distribution, normalDotHalf, viewDotHalf, normalDotViewSaturated, specularExponent, material.w, specularScale * 0.31830989);
#	endif

						float viewDotHalfNonnegative =
							max(viewDotHalf, 1.1920929e-07);
						float minimumNormal =
							min(
								normalDotLightSaturated.z,
								normalDotViewSaturated);
						float twiceNormalDotHalf =
							normalDotHalf + normalDotHalf;
						bool usePeakRatio =
							viewDotHalfNonnegative >=
							minimumNormal * twiceNormalDotHalf;
						bool useUnityRatio =
							normalDotViewSaturated == minimumNormal;
						float ratio =
							useUnityRatio ?
								1.0 :
								normalDotLightSaturated.z /
									normalDotViewSaturated;
						float geometry =
							twiceNormalDotHalf * ratio /
							viewDotHalfNonnegative;
						geometry =
							usePeakRatio ?
								geometry :
								inverseNormalDotView;

						float oneMinusViewDotHalf =
							1.0 - viewDotHalf;
						float oneMinusViewDotHalfSquared =
							oneMinusViewDotHalf *
							oneMinusViewDotHalf;
						float oneMinusViewDotHalfFourth =
							oneMinusViewDotHalfSquared *
							oneMinusViewDotHalfSquared;
						float oneMinusViewDotHalfFifth =
							oneMinusViewDotHalf *
							oneMinusViewDotHalfFourth;
						float fresnel =
							(1.0 - oneMinusViewDotHalfFifth) *
								0.2 +
							oneMinusViewDotHalfFifth;
						fresnel = min(fresnel, 1.0);

						float specularMagnitude =
							fresnel * geometry * distribution;
						specularMagnitude *= 0.25;
						specularMagnitude =
							min(specularMagnitude, 15.0);
						specularMagnitude *= specularScale;
						specular =
							light.Color *
							specularMagnitude *
							normalDotLightSaturated.z;
#	if defined(VANILLA_PBR)
						}
#	endif
#	if defined(SUBSURFACE_SCATTERING)
						}
#	endif
#	if defined(SUBSURFACE_SCATTERING)
						specular += light.Color * Skin::Sheen(normalView, viewDirection, lightDirection, material.w);
#	endif
						// clang-format on
					}
					else
					{
						specular = 0.0;
					}
				}

				[branch] if (!ignoreRim)
				{
					float rim = saturate(
						dot(viewDirection, -lightDirection));
					rim *= rimView;
					rim *= normalDotLightSaturated.z;
					rim *= roughness;
#	if defined(SUBSURFACE_SCATTERING)
					rim *= Skin::RimScale(material.w);
#	endif
#	if defined(VANILLA_PBR)
					if (isUnifiedPbr)
						rim = 0.0;
#	endif
					diffuse += light.Color * rim;
				}
				FO4_HAIR_LIGHT(hair, diffuse, specular, float2(pixel), positionView, lightDirection, light.Color, (light.Flags & 16u) != 0);
#	ifdef FO4_FOLIAGE
				[branch] if (FO4Foliage::IsFoliageMaterial(material.w))
				{
					diffuse += FO4Foliage::EvaluateTransmission(light.Color, normalView, viewDirection, lightDirection, albedoAlpha);
				}
#	endif
#	if defined(VANILLA_PBR)
				[branch] if (FO4PBR::IsSubsurface(material.w))
				{
					specular += FO4PBR::EvaluateSubsurfaceTransmission(light.Color, normalView, viewDirection, lightDirection, material, albedoFull, pbrEnvSample);
				}
#	endif
			} else {
				specular = 0.0;
			}

#	if !(defined(FO4CS_SUBSTRATE) || defined(VANILLA_PBR) || defined(LIGHT_LIMIT_FIX) || defined(SUBSURFACE_SCATTERING) || defined(GLOBAL_ILLUMINATION) || defined(RAY_TRACING) || defined(FO4_FOLIAGE))
			float normalizedDistance = saturate(
				sqrt(distanceSquared) / light.PositionRadius.w);
			// OG key 1 multiplies in the key-2 operand order.
			float falloffPower =
				exp2(
#		if DFTILEDLIGHTING_VARIANT == 2 || defined(OG)
					light.Attenuation.z *
					log2(normalizedDistance));
#		else
					log2(normalizedDistance) *
					light.Attenuation.z);
#		endif
			float falloff = saturate(
				light.Attenuation.y * falloffPower +
				light.Attenuation.x);
			float attenuation =
				exp2(log2(1.0 - falloff) * 2.2);
#		ifdef LIGHT_LIMIT_FIX
			// FO4: t8 uses the same accepted-append index as native t6.
			attenuation = FO4LightLimitFix::GetAttenuation(
				lightData, sqrt(distanceSquared), attenuation);
#		endif
#	endif
#	if defined(GLOBAL_ILLUMINATION) || defined(RAY_TRACING)
			[branch] if (giVoxelLocalShadowActive)
			{
				// Sub-quantization early-out only (1e-4 linear stays <0.5/255 even at 10x interior exposure)
				// with smooth fade over [1e-4, 4e-4] so dark rooms never show a hard iso-luminance contour ring.
				const float contribLuma = dot(diffuse + specular, float3(0.2126, 0.7152, 0.0722)) * attenuation;
				const bool skipVoxelShadow =
#		ifdef LIGHT_LIMIT_FIX
					((lightData.lightFlags & (FO4LightLimitFix::kLightFlagFakeFill | FO4LightLimitFix::kLightFlagNoVoxelShadow | LightLimitFix::LightFlags::ShadowCaster)) != 0u) ||
#		endif
					(contribLuma <= 1e-4);
				if (!skipVoxelShadow) {
					if (!pixelGeoReady) {
						pixelPosWS = FO4VoxelLocalShadow::ViewToAbsWorld(positionView);
						pixelNormalWS = FO4VoxelLocalShadow::ReconstructTiledGeoNormalWS(
							MainDepth, pixel, depth, positionView, normalView, ClipToView, TiledParams[3].xy);
						pixelGeoReady = true;
					}
					const float3 lightPosWS = FO4VoxelLocalShadow::ViewToAbsWorld(light.PositionRadius.xyz);
					const uint rtLightId =
#		ifdef LIGHT_LIMIT_FIX
						lightData.pad1;
#		else
						0u;
#		endif
					const float voxelVis = FO4VoxelLocalShadow::EvaluateWithRt(float2(pixel), rtLightId, pixelPosWS, pixelNormalWS, lightPosWS);
					const float fadeWeight = smoothstep(1e-4, 4e-4, contribLuma);
					attenuation *= lerp(1.0, voxelVis, fadeWeight);
				}
			}
#	endif

			diffuseAccum += diffuse * attenuation;
			specularAccum += specular * attenuation;
		}
	}

	diffuseAccum *= TiledParams[2].y * 0.333333343;
	float4 diffuseOutput = float4(diffuseAccum, 0.0);
	float4 specularOutput = float4(specularAccum, 0.0);
	DiffuseOutput[pixel] = diffuseOutput;
	SpecularOutput[pixel] = specularOutput;
}

[numthreads(8, 8, 1)] void main(uint3 groupId : SV_GroupID, uint3 groupThreadId : SV_GroupThreadID) {
	uint tileIndex = groupId.y * (uint)TiledParams[2].z + groupId.x;
#	if defined(OG)
	// OG 1.10.163 shades each pixel inside a one-row [loop] its kernels keep; only the schedule differs.
	uint2 basePixel = groupId.xy * 8 + groupThreadId.xy;
	[loop] for (uint row = 0; row < 1; ++row)
		ShadeTiledPixel(tileIndex, basePixel + uint2(0, row));
#	else
	ShadeTiledPixel(tileIndex, groupId.xy * 8 + groupThreadId.xy);
#	endif
}

#endif
