#ifndef FO4_SSGI_CONSUMER
#define FO4_SSGI_CONSUMER

#include "Common/Color.hlsli"
#include "Common/FastMath.hlsli"
#include "Common/Shading.hlsli"
#include "FO4/AmbientConsumer.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/GBufferViews.hlsli"
#include "FO4/HairSpecularConsumer.hlsli"
#include "FO4/ScreenSpaceGI/Contracts.hlsli"
#if defined(GLOBAL_ILLUMINATION) || defined(RAY_TRACING)
#	include "FO4/GlobalIlluminationConsumer.hlsli"
#endif

namespace ScreenSpaceGI
{
	// Native FO4 32-bit VB-GTAO output (.rgb = unitBentNormalWS * 0.5 + 0.5, .a = visibility).
	Texture2D<float4> BentNormalTexture : register(t49);

	// Exact cone-cone intersection (Oat & Sander I3D 2007 / Jimenez SIGGRAPH 2016 / UE 5.6).
	float ApproximateConeConeIntersection(float arcLength0, float arcLength1, float angleBetweenCones)
	{
		float angleDifference = abs(arcLength0 - arcLength1);
		return smoothstep(0.0, 1.0,
			1.0 - saturate((angleBetweenCones - angleDifference) / max(arcLength0 + arcLength1 - angleDifference, 1e-4)));
	}

	float CalculateBentSpecularOcclusion(float3 N, float roughness, float ao, float3 V, float3 bentNormalUnit)
	{
		// Cosine-weighted visible solid angle AO maps to half-angle asin(sqrt(AO)) in [0, PI/2].
		float reflectionConeHalfAngle = max(roughness, 0.1) * Math::HALF_PI;
		float unoccludedHalfAngle = FastMath::ASin(sqrt(saturate(ao)));
		float3 reflectionVector = reflect(-V, N);
		float angleBetween = FastMath::ACos(clamp(dot(bentNormalUnit, reflectionVector), -1.0, 1.0));
		float specOcc = ApproximateConeConeIntersection(reflectionConeHalfAngle, unoccludedHalfAngle, angleBetween);
		float lagarde = SpecularAOLagarde(saturate(dot(N, V)), ao, roughness);
		return saturate(lerp(lagarde, specOcc, saturate((unoccludedHalfAngle - 0.15) / 0.25)));
	}

	float3 DecodeNativeNormalVS(int3 texel, float3 viewPosition)
	{
		float3 normalVS = FO4GBuffer::DecodeViewNormal(FO4GBufferViews::Normal.Load(texel).xy);
#ifdef CS_HAIR
		float4 mat = FO4GBufferViews::Material.Load(texel);
		[branch] if (FO4Hair::IsPixel(mat.w))
			normalVS = FO4Hair::AmbientNormal(FO4Hair::Tangent(mat), viewPosition);
#endif
		float lenSq = dot(normalVS, normalVS);
		return (lenSq > 1e-6) ? (normalVS * rsqrt(lenSq)) : float3(0.0, 0.0, -1.0);
	}

	// FO4: unoccluded scalar visibility [0..1] from native VB-GTAO without vertex AO division.
	float Visibility(float2 screenPosition)
	{
		[branch] if (!Enabled) return 1.0;
		return saturate(BentNormalTexture.Load(int3(int2(screenPosition), 0)).a);
	}

	// Native FO4 VB-GTAO + energy-monotone Bent Normal directional ambient + Real-Time GI composition.
	float3 ComposeDiffuse(float2 screenPosition, float3 viewPosition, float3x3 viewToWorld,
		float3 albedo, float3 diffuseColor, float3 specularColor, float vertexAOStore)
	{
		[branch] if (!Enabled)
		{
#if defined(GLOBAL_ILLUMINATION) || defined(RAY_TRACING)
			diffuseColor = FO4GI::ComposeDiffuseStandalone(screenPosition, viewPosition, viewToWorld, albedo, diffuseColor);
#endif
			return diffuseColor + specularColor;
		}
		FO4_HAIR_COMPOSE_DIFFUSE(screenPosition, viewPosition, albedo, diffuseColor, specularColor);
		int3 texel = int3(int2(screenPosition), 0);

		float3 normalVS = DecodeNativeNormalVS(texel, viewPosition);
		float3 normalWS = normalize(mul(viewToWorld, normalVS));
		float4 bnSample = BentNormalTexture.Load(texel);
		float3 rawBent = bnSample.rgb * 2.0 - 1.0;
		float bLenSq = dot(rawBent, rawBent);
		float3 bentNormalWS = (bLenSq > 1e-4) ? (rawBent * rsqrt(bLenSq)) : normalWS;
		float ssgiAo = saturate(bnSample.a);

		// FO4: native emissive attachment alpha carries (1 - vertexAO).
		float vertexAO = 1.0 - vertexAOStore;
		ssgiAo = saturate(ssgiAo / max(vertexAO, EPSILON_DIVISION));
		float3 linAlbedo = albedo;
		float3 multiBounceSSGIAo = MultiBounceAO(linAlbedo, ssgiAo);
		float3 indirectBounce = 0.0;
#if defined(GLOBAL_ILLUMINATION) || defined(RAY_TRACING)
		// Real-Time GI (Hardware RTGI or world-space DDGI + Near-Field) coupled with short-range VB-GTAO contact.
		[branch] if (FO4GI::IsBounceActive())
		{
			float3 worldPosAbs = FrameBuffer::ViewToWorld(viewPosition, true) + FrameBuffer::CameraPosAdjust.xyz;
			float3 viewDirWS = normalize(FrameBuffer::ViewToWorld(viewPosition, false));
			const float microContactStrength = FO4GI::IsHardwareRtActive() ? 0.10 : (((asuint(FO4SharedData::GIParams.w) & 8u) != 0u) ? 0.15 : 0.25);
			indirectBounce = FO4GI::SampleBounce(screenPosition, worldPosAbs, normalWS, viewDirWS) * lerp(1.0, multiBounceSSGIAo, microContactStrength);
		}
#endif
		// FO4: native diffuse folds in powered DALC; strip geometric ambient and rebuild along unoccluded Bent Normal.
		float3 directionalAmbientColor = FO4Ambient::DiffuseAlbedo(viewPosition, normalWS, albedo, vertexAO);
		float maxScale = 1.0;
		if (directionalAmbientColor.x > 0.0)
			maxScale = min(maxScale, diffuseColor.x / directionalAmbientColor.x);
		if (directionalAmbientColor.y > 0.0)
			maxScale = min(maxScale, diffuseColor.y / directionalAmbientColor.y);
		if (directionalAmbientColor.z > 0.0)
			maxScale = min(maxScale, diffuseColor.z / directionalAmbientColor.z);
		float3 removedAmbient = directionalAmbientColor * maxScale;
		diffuseColor = max(0.0, diffuseColor - removedAmbient);

		// Energy-monotone directional ambient steering: occluded visible subset never exceeds unoccluded geometric ambient.
		float3 bentAmbient = FO4Ambient::DiffuseAlbedo(viewPosition, bentNormalWS, albedo, vertexAO) * maxScale;
		float3 occludedAmbient = min(bentAmbient * multiBounceSSGIAo, removedAmbient);

		// Phase FL2-3: Porous thin-leaf foliage & grass (kMaterialClassFoliage = 253/255):
		// 1) Prevent downward-tilted leaf cards from clamping upward-sky bentAmbient down to dark ground ambient.
		// 2) Upward-biased back-hemisphere sky/IBL diffuse transmission -> fixes dark canopy undersides & bushes!
		// 3) Protect direct sun + backlit transmission from porous-depth VB-GTAO over-darkening.
		const float4 gMatSample = FO4GBufferViews::Material.Load(texel);
		const float foliageLeafMask = FO4GBufferViews::Albedo.Load(texel).w;
		const bool isFoliage = ((asuint(FO4SharedData::FoliageParams0.w) & 3u) == 3u) &&
		                       (abs(gMatSample.w * 255.0 - 253.0) < 0.25) &&
		                       (foliageLeafMask > 0.004);
		[branch] if (isFoliage)
		{
			const float3 foliageAo = lerp(float3(0.58, 0.58, 0.58), multiBounceSSGIAo, 0.45);
			occludedAmbient = min(bentAmbient * foliageAo, max(removedAmbient, bentAmbient * 0.72));
			const float3 backSkyDir = normalize(-normalWS + float3(0.0, 0.0, 0.35));
			const float3 backSkyAmbient = FO4Ambient::DiffuseAlbedo(viewPosition, backSkyDir, albedo, 1.0) * maxScale;
			occludedAmbient += backSkyAmbient * (0.55 * saturate(foliageLeafMask)) * float3(1.06, 1.04, 0.84) * lerp(0.70, 1.0, foliageAo);
			diffuseColor *= lerp(float3(1.0, 1.0, 1.0), sqrt(multiBounceSSGIAo), 0.18);
		}
		else
		{
			diffuseColor *= sqrt(multiBounceSSGIAo);
		}
		diffuseColor += occludedAmbient;
		diffuseColor += indirectBounce * linAlbedo;
		return diffuseColor + specularColor;
	}

	// Cone-cone specular occlusion driven by native VB-GTAO Bent Normal + visibility.
	float3 ComposeSpecular(float2 screenPosition, float3x3 viewToWorld,
		float3 viewVS, float3 irradiance, float glossiness, float vertexAOStore)
	{
		[branch] if (!Enabled) return irradiance;
		int3 texel = int3(int2(screenPosition), 0);
		float roughness = 1.0 - glossiness;
		float3 viewWS = normalize(mul(viewToWorld, viewVS));
		float3 normalVS = DecodeNativeNormalVS(texel, -viewVS);
		float3 normalWS = normalize(mul(viewToWorld, normalVS));
		float4 bnSample = BentNormalTexture.Load(texel);
		float3 rawBent = bnSample.rgb * 2.0 - 1.0;
		float bLenSq = dot(rawBent, rawBent);
		float3 bentNormalWS = (bLenSq > 1e-4) ? (rawBent * rsqrt(bLenSq)) : normalWS;
		float ao = saturate(bnSample.a / max(1.0 - vertexAOStore, EPSILON_DIVISION));
		return irradiance * CalculateBentSpecularOcclusion(normalWS, roughness, ao, viewWS, bentNormalWS);
	}
}
#endif
