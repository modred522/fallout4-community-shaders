#ifndef FO4_AMBIENT_CONSUMER
#define FO4_AMBIENT_CONSUMER

#include "FO4/FO4ShaderData.hlsli"
#include "FO4/ImageBasedLightingConsumer.hlsli"
#include "FO4/SkylightingConsumer.hlsli"

// Single replacement point for the vanilla diffuse ambient.
#ifdef IBL
#	define FO4_AMBIENT_VANILLA_DIFFUSE(ambient, normalView) FO4IBL::Diffuse(ambient, normalView)
#else
#	define FO4_AMBIENT_VANILLA_DIFFUSE(ambient, normalView) (ambient)
#endif

namespace FO4Ambient
{
	// Phase 4 Interior Ambient Decoupling: when real-time interior GI and DecoupleInteriorAmbient are active,
	// scales bright flat Bethesda DALC down to GIInteriorParams.x (default 0.22) so real DDGI/RTGI bounce owns
	// indirect light, while preserving a higher share of dark, chromatic level-authored DALC (e.g. Cabot House
	// cool teal DALC counterbalancing warm lamps) so signature room hues survive without lifting shadow floors.
	// Strictly 1.0 outdoors or whenever the opt-in toggle is off.
	float InteriorFloorScale(float3 a_ambient)
	{
#ifdef FO4CS_SUBSTRATE
		[branch] if (SharedData::InInterior && ((asuint(FO4SharedData::GIParams.w) & 32u) != 0u))
		{
			const float floorMin = saturate(FO4SharedData::GIInteriorParams.x);
			const float maxC = max(a_ambient.r, max(a_ambient.g, a_ambient.b));
			const float minC = min(a_ambient.r, min(a_ambient.g, a_ambient.b));
			const float sat = (maxC > 1e-5) ? saturate((maxC - minC) / maxC) : 0.0;
			const float luma = dot(a_ambient, float3(0.2126, 0.7152, 0.0722));
			// Retain more of intentionally tinted dark DALCs (luma <= 0.025, high chroma) while still crushing
			// neutral or bright washed-out vanilla ambient down to floorMin.
			const float chromaProtect = sat * (1.0 - smoothstep(0.015, 0.06, luma));
			return lerp(floorMin, min(floorMin + 0.33, 0.58), chromaProtect);
		}
#endif
		return 1.0;
	}

	float3 Diffuse(float3 vanillaAmbient, float3 normalView)
	{
#if !defined(IBL) && defined(FO4CS_SUBSTRATE)
		[branch] if (((asuint(FO4SharedData::GIParams.w) & 4u) != 0u) && !SharedData::InInterior)
		{
			const float3 normalWS = normalize(FrameBuffer::ViewToWorld(normalView, false));
			vanillaAmbient *= saturate(0.5 + 0.5 * normalWS.z);
		}
#endif
		return FO4_AMBIENT_SKYLIGHTING(FO4_AMBIENT_VANILLA_DIFFUSE(vanillaAmbient, normalView)) * InteriorFloorScale(vanillaAmbient);
	}

	// Reflection-direction ambient keeps Skylighting outdoors and matches decoupled interior ambient floor indoors.
	float3 Specular(float3 vanillaAmbient)
	{
		return FO4_AMBIENT_SKYLIGHTING(vanillaAmbient) * InteriorFloorScale(vanillaAmbient);
	}

#ifdef FO4CS_SUBSTRATE
	float3 DiffuseAlbedo(float3 viewPosition, float3 normalWS, float3 albedo, float vertexAO)
	{
		float3 vanillaDALC = FO4SharedData::GetAmbientLinear(normalWS);
		float3 ambientScale = 1.0;
		float skylightingDiffuse = 1.0;
#	ifdef SKYLIGHTING
		// FO4: one probe fetch feeds both the ambient scale and the IBL occlusion.
		[branch] if (FO4SharedData::EnabledSkylighting != 0)
		{
			float3 positionMS = FrameBuffer::ViewToWorld(viewPosition);
			sh2 skylightingSH = Skylighting::SampleProbes(positionMS, normalWS);
			// FO4: lighting scaled the ambient addend; scale the separated term too.
			ambientScale = Skylighting::GetAmbientScale(skylightingSH, positionMS, normalWS, albedo, vertexAO);
			skylightingDiffuse = Skylighting::GetCompositeDiffuse(skylightingSH, positionMS, normalWS);
		}
#	endif
		const bool purePhysicalSky = ((asuint(FO4SharedData::GIParams.w) & 4u) != 0u) && !SharedData::InInterior;
		float3 ambient = (purePhysicalSky ? (vanillaDALC * saturate(0.5 + 0.5 * normalWS.z)) : vanillaDALC) * albedo * ambientScale;
#	ifdef IBL
		[branch] if (SharedData::iblSettings.EnableIBL)
		{
			[branch] if (purePhysicalSky)
			{
				ambient = FO4IBL::PureUpperSky(normalWS) * albedo * ambientScale;
			}
			else
			{
				// FO4: the lighting replay and the occluded chroma share one evaluation.
				ImageBasedLighting::DiffuseIBLTerms ibl = ImageBasedLighting::GetDiffuseIBLTerms(vanillaDALC, -normalWS);
				ambient = ImageBasedLighting::GetDiffuseIBL(ibl) * albedo * ambientScale;
				float3 directionalAmbientColor = ImageBasedLighting::GetDiffuseIBLOccluded(ibl, skylightingDiffuse) * albedo;
				directionalAmbientColor = Color::RGBToYCoCg(directionalAmbientColor);
				// FO4: no Masks.z; the lighting replay above supplies the luminance it wrote.
				directionalAmbientColor.x = Color::RGBToYCoCg(ambient).x;
				ambient = max(0, Color::YCoCgToRGB(directionalAmbientColor));
			}
		}
#	endif
		return ambient * InteriorFloorScale(vanillaDALC);
	}
#endif
}
#endif
