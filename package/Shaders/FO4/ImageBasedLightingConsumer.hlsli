#ifndef FO4_IMAGE_BASED_LIGHTING_CONSUMER
#define FO4_IMAGE_BASED_LIGHTING_CONSUMER

// Call sites compile away without the feature.
#ifdef IBL
#	include "Common/Color.hlsli"
#	include "FO4/FO4ShaderData.hlsli"
#	include "FO4/ForwardPosition.hlsli"
#	include "IBL/IBL.hlsli"

namespace FO4IBL
{
	// Pure 0-bounce upper-hemisphere sky irradiance / PI (UE 5.6 SkyLight bLowerHemisphereIsBlack = true).
	// Evaluates exact linear SH cosine convolution so downward ceilings receive 0 underground sky (no ZH3 back-lobe).
	float3 PureUpperSky(float3 normalWS)
	{
		if (SharedData::InInterior)
			return 0.0;
		const float3 rayDir = -normalWS;
		const sh2 shR = ImageBasedLighting::SkyIBLTexture.Load(int3(0, 0, 0));
		const sh2 shG = ImageBasedLighting::SkyIBLTexture.Load(int3(1, 0, 0));
		const sh2 shB = ImageBasedLighting::SkyIBLTexture.Load(int3(2, 0, 0));
		const sh2 lobe = SphericalHarmonics::EvaluateCosineLobe(rayDir);
		const float3 sky = max(0.0, float3(
										SphericalHarmonics::FuncProductIntegral(shR, lobe),
										SphericalHarmonics::FuncProductIntegral(shG, lobe),
										SphericalHarmonics::FuncProductIntegral(shB, lobe)) /
										Math::PI);
		// Legacy DALCMode >= 2 sums vanillaDALC_up + SkyIBL_up (~(1 + DALCAmount) * SkyIBL) for 0-bounce upper sky,
		// matching FO4 PostProcessing AutoExposure & NightExposureOffset (-1.8). Keeping the upper-sky total while
		// stripping fake -Z ground bounce preserves exposure balance day & night and keeps downward ceilings strictly 0.0.
		const float upperSkyTotal = (SharedData::iblSettings.DALCMode >= 2u) ? (1.0 + SharedData::iblSettings.DALCAmount) : 1.0;
		return Color::Saturation(sky, SharedData::iblSettings.SkyIBLSaturation) * (SharedData::iblSettings.SkyIBLScale * upperSkyTotal);
	}

	// FO4: lighting carries view-space normals; IBL samples along the world one.
	float3 Diffuse(float3 vanillaAmbient, float3 normalView)
	{
		const float3 normalWS = normalize(FrameBuffer::ViewToWorld(normalView, false));
		const bool purePhysicalSky = ((asuint(FO4SharedData::GIParams.w) & 4u) != 0u) && !SharedData::InInterior;
		[branch] if (!SharedData::iblSettings.EnableIBL) return purePhysicalSky ? (vanillaAmbient * saturate(0.5 + 0.5 * normalWS.z)) : vanillaAmbient;
		[branch] if (purePhysicalSky) return PureUpperSky(normalWS);
		return ImageBasedLighting::GetDiffuseIBL(vanillaAmbient, -normalWS);
	}

	// FO4: forward draws have no G-buffer normal; derive it from position.
	float3 ForwardDiffuse(float3 vanillaAmbient, float3 screenPosition)
	{
		[branch] if (!SharedData::iblSettings.EnableIBL) return vanillaAmbient;
		float3 position = FO4Forward::WorldPosition(screenPosition);
		float3 geoCross = cross(ddx_coarse(position), ddy_coarse(position));
		float geoLenSq = dot(geoCross, geoCross);
		float3 normal = (geoLenSq > 1e-10) ? (-geoCross * rsqrt(geoLenSq)) : float3(0.0, 0.0, 1.0);
		return ImageBasedLighting::GetDiffuseIBL(FO4SharedData::GetAmbientLinear(normal), -normal);
	}

	float3 Fog(float3 fogColor)
	{
		[branch] if (!SharedData::iblSettings.EnableIBL) return fogColor;
		return ImageBasedLighting::GetFogIBLColor(fogColor);
	}

	// FO4: forward fog lacks the composite's sun blend; apply it over the tint.
	float3 ForwardFog(float3 fogColor, float3 screenPosition)
	{
		[branch] if (!SharedData::iblSettings.EnableIBL || SharedData::iblSettings.FogAmount == 0.0) return fogColor;
		float3 tinted = ImageBasedLighting::GetFogIBLColor(fogColor);
		float3 viewDirectionWS = FrameBuffer::ViewToWorld(FO4Forward::ViewDirection(screenPosition), false);
		// FO4: DrawWorld_PreRender fixes the composite glare exponent at 8.
		float sunFactor = pow(max(dot(viewDirectionWS, SharedData::DirLightDirection.xyz), 0.0), 8.0) * FO4SharedData::SunGlareColor.w;
		return lerp(tinted, FO4SharedData::SunGlareColor.xyz, sunFactor);
	}
}
#	define FO4_IBL_FORWARD_AMBIENT(ambient, screenPosition) FO4IBL::ForwardDiffuse(ambient, screenPosition)
#else
#	define FO4_IBL_FORWARD_AMBIENT(ambient, screenPosition) (ambient)
#endif
#endif
