#ifndef FO4_SHARED_DATA_HLSLI
#define FO4_SHARED_DATA_HLSLI

#include "FO4/DebugViewOwners.h"

namespace FO4SharedData
{
	cbuffer FO4SharedData : register(b7)
	{
		uint DebugOwner;
		uint DebugMode;
		uint EnabledSSR;
		float DeltaTime;
		float4 DebugParams;
		uint EnabledDynamicCubemaps;
		uint EnabledWaterEffects;
		uint EnabledTerrainVariation;
		uint EnabledSkylighting;
		uint EnabledScreenSpaceGI;
		uint EnabledUnifiedWater;
		uint EnabledScreenSpaceShadows;
		uint EnabledVolumetricShadows;
		float4 DirectionalAmbient[3];
		uint EnabledLODBlending;
		uint EnabledLightLimitFix;
		uint EnabledMotionVectorFixes;
		uint pad1;
		float4 SunDiscDirection;
		float4 SunGlareColor;
		uint VanillaPBREnable;
		uint VanillaPBREnableGGX;
		float VanillaPBRRoughnessMultiplier;
		float VanillaPBRSpecularRoughnessBlend;
		float VanillaPBRBaseF0Multiplier;
		float VanillaPBRMinF0;
		uint VanillaPBRSplitScreen;
		float VanillaPBRSplitPosition;
		uint VanillaPBREnableEyeSpecialHandling;
		uint VanillaPBRSplitMode;
		uint VanillaPBRLiveEnvironment;
		uint pad2;
		// Skin feature (class 5); layout in SharedDataLayout.h.
		float4 SkinParams0;
		float4 SkinParams1;
		float4 SkinParams2;
		float4 SkinParams3;
		float4 SkinParams4;
		float4 SkinParams5;
		float4 SkinParams6;
		float4 SkinParams7;
		float4 SkinParams8;
		float4 SkinParams9;
		float4 SkinParams10;
		// Sky & Atmosphere's parameter rows (ATMOSPHERE_ROW_COUNT, FO4/Atmosphere/Rows.hlsli); read them by name through
		// Atmosphere::CurrentFrame() and Atmosphere::Current() (FO4/Atmosphere/Fog.hlsli), never by index.
		float4 AtmosphereData[28];
	};
#if defined(FO4CS_SUBSTRATE) && (defined(TERRAIN_SHADOWS_FULLSCREEN_DEBUG) || defined(WATER_EFFECTS_FULLSCREEN_DEBUG) || defined(SKYLIGHTING_FULLSCREEN_DEBUG))
	Texture2D<float4> DebugTexture : register(t61);
#endif
}
#endif
