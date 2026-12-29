#ifndef FO4_SHARED_DATA_HLSLI
#define FO4_SHARED_DATA_HLSLI

#include "FO4/DebugViewOwners.h"
#include "FO4/ShaderFixesFlags.h"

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
		uint FO4Reserved0;
		float4 DirectionalAmbient[3];
		uint EnabledLODBlending;
		uint EnabledLightLimitFix;
		uint EnabledMotionVectorFixes;
		uint EnabledWetnessEffects;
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
		uint EnabledScreenSpaceReflections;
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
		// Dynamic weather state (W6.1; layout in SharedDataLayout.h):
		// WeatherLightningPos: xyz camera-relative bolt center (km), w finite emitter radius (km; 0 when off/inactive).
		// WeatherLightningLight: rgb FO4-unit plasma illuminance at emitter core, w instantaneous flash pulse (0..1).
		// WeatherWindState: xy effective 10 m wind velocity (m/s, east/north), z gust factor (0..1), w rain intensity (0..1).
		// WeatherWetnessState: x surface wetness (0..1), y puddle wetness (0..1), z rain ripple rate (0..1), w reserved (0).
		float4 WeatherLightningPos;
		float4 WeatherLightningLight;
		float4 WeatherWindState;
		float4 WeatherWetnessState;
		float WaterNormalMipBias;
		uint ShaderFixesFlags;
		uint FO4Reserved1;
		uint WaterEffectsFlags;
		uint WaterCellOceanMask;
		float WaterCameraSubmersionM;
		float WaterOpenSeaFetch;
		uint WaterReserved1;
		float4 WaterHydroOriginAndExtent;
		// W4A: x = oceanSeaState [0..1], y = riverWindChop [0..1], z = riverFlowScale [0.78..1.65], w = rainImpact [0..1].
		float4 WaterWeatherState;
		// R1: xy = SW world origin (FO4 units, integer-texel snapped), z = invWorldSize (1/(24*70)), w = ready (0/1).
		float4 WaterRippleOriginAndInvSize;
		// PhysicalShadows feature bitmask: bit 0 = screen-space sun shadow mask valid this frame (t48 bound).
		uint EnabledPhysicalShadows;
		uint PhysicalShadowsReserved0;
		uint PhysicalShadowsReserved1;
		uint PhysicalShadowsReserved2;
		// Phase 3-4 Real-Time GI + Interior Light Overhaul (3-cascade DDGI probes, ambient/fake-fill decoupling, voxel local shadows).
		int4 GIProbeOrigin[3];
		float4 GIProbeSpacingAndIntensity;
		float4 GIParams;
		float4 GIInteriorParams;
		float4 GIVoxelC0OriginAndSize;
		float4 GIVoxelC1OriginAndSize;
		float4 FoliageParams0;
		float4 FoliageParams1;
		float4 FoliageBendOrigin;
		float4 FoliageBendParams;
		float4 FoliageWindOrigin;
		float4 FoliageWindParams0;
		float4 FoliageWindParams1;
		// Phase P1 Unified Metallic-Roughness PBR (layout in SharedDataLayout.h).
		float4 PBRParams0;
		float4 PBRParams1;
		// Phase G3b Unified Distant Terrain PBR (xy = world min XY, zw = inv span XY; z == 0 when off/unavailable).
		float4 DistantTerrainMacroBounds;
		// Phase D2 DXR 1.1 RayTracing (x=sunStr, y=localStr, z=giIntensity, w=asfloat(rtFlags)).
		float4 RTParams0;
	};
#if defined(FO4CS_SUBSTRATE) && (defined(TERRAIN_SHADOWS_FULLSCREEN_DEBUG) || defined(WATER_EFFECTS_FULLSCREEN_DEBUG) || defined(SKYLIGHTING_FULLSCREEN_DEBUG))
	Texture2D<float4> DebugTexture : register(t61);
#endif
}
#endif
