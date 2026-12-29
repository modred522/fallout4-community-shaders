#pragma once

#include "Render/FrameBuffer.h"
#include "Render/SharedFeatureData.h"

#include <array>
#include <limits>

namespace cs::render
{
	struct alignas(16) FrameDataCB
	{
		DirectX::XMFLOAT4X4 CameraView{}, CameraProj{}, CameraViewProj{};
		DirectX::XMFLOAT4X4 CameraViewProjUnjittered{}, CameraPreviousViewProjUnjittered{};
		DirectX::XMFLOAT4X4 CameraProjUnjittered{}, CameraProjUnjitteredInverse{};
		DirectX::XMFLOAT4X4 CameraViewInverse{}, CameraViewProjInverse{}, CameraProjInverse{};
		DirectX::XMFLOAT4 CameraPosAdjust{}, CameraPreviousPosAdjust{}, FrameParams{};
		DirectX::XMFLOAT4 DynamicResolutionParams1{}, DynamicResolutionParams2{};
	};
#define CS_FRAME_OFFSET(member, offset) static_assert(offsetof(FrameDataCB, member) == offset)
	CS_FRAME_OFFSET(CameraView, 0);
	CS_FRAME_OFFSET(CameraProj, 64);
	CS_FRAME_OFFSET(CameraViewProj, 128);
	CS_FRAME_OFFSET(CameraViewProjUnjittered, 192);
	CS_FRAME_OFFSET(CameraPreviousViewProjUnjittered, 256);
	CS_FRAME_OFFSET(CameraProjUnjittered, 320);
	CS_FRAME_OFFSET(CameraProjUnjitteredInverse, 384);
	CS_FRAME_OFFSET(CameraViewInverse, 448);
	CS_FRAME_OFFSET(CameraViewProjInverse, 512);
	CS_FRAME_OFFSET(CameraProjInverse, 576);
	CS_FRAME_OFFSET(CameraPosAdjust, 640);
	CS_FRAME_OFFSET(CameraPreviousPosAdjust, 656);
	CS_FRAME_OFFSET(FrameParams, 672);
	CS_FRAME_OFFSET(DynamicResolutionParams1, 688);
	CS_FRAME_OFFSET(DynamicResolutionParams2, 704);
#undef CS_FRAME_OFFSET
	static_assert(sizeof(FrameDataCB) == 720);

	struct alignas(16) SharedDataCB
	{
		std::array<DirectX::XMFLOAT4, 25> WaterData = [] {
			std::array<DirectX::XMFLOAT4, 25> water{};
			water.fill({ 1.0f, 1.0f, 1.0f, -2147483648.0f });
			return water;
		}();
		DirectX::XMFLOAT4 DirLightDirection{}, DirLightColor{}, SunDirection{}, SunColor{};
		DirectX::XMFLOAT4 MasserDirection{}, MasserColor{}, SecundaDirection{}, SecundaColor{};
		DirectX::XMFLOAT4 CameraData{}, BufferDim{};
		float Timer = 0.0f;
		std::uint32_t FrameCount = 0, FrameCountAlwaysActive = 0, InInterior = 0;
		std::uint32_t HasDirectionalShadows = 0, InMapMenu = 0, HideSky = 0;
		float MipBias = 0.0f;
		float WaterSystemHeight = -(std::numeric_limits<float>::max)();
		std::uint32_t PostWaterComposite = 0, ResetHistory = 0, TonemapOwner = 0;
		DirectX::XMFLOAT4 AmbientSHR{}, AmbientSHG{}, AmbientSHB{}, HDRData{};
		// FO4 has no pre-exposure; identity keeps ENABLE_LL Encode/Decode lossless.
		float PreExposure = 1.0f, RcpPreExposure = 1.0f, PreviousPreExposure = 1.0f, PreExposureHistoryRatio = 1.0f;
	};
#define CS_SHARED_OFFSET(member, offset) static_assert(offsetof(SharedDataCB, member) == offset)
	CS_SHARED_OFFSET(WaterData, 0);
	CS_SHARED_OFFSET(DirLightDirection, 400);
	CS_SHARED_OFFSET(DirLightColor, 416);
	CS_SHARED_OFFSET(SunDirection, 432);
	CS_SHARED_OFFSET(SunColor, 448);
	CS_SHARED_OFFSET(MasserDirection, 464);
	CS_SHARED_OFFSET(MasserColor, 480);
	CS_SHARED_OFFSET(SecundaDirection, 496);
	CS_SHARED_OFFSET(SecundaColor, 512);
	CS_SHARED_OFFSET(CameraData, 528);
	CS_SHARED_OFFSET(BufferDim, 544);
	CS_SHARED_OFFSET(Timer, 560);
	CS_SHARED_OFFSET(FrameCount, 564);
	CS_SHARED_OFFSET(FrameCountAlwaysActive, 568);
	CS_SHARED_OFFSET(InInterior, 572);
	CS_SHARED_OFFSET(HasDirectionalShadows, 576);
	CS_SHARED_OFFSET(InMapMenu, 580);
	CS_SHARED_OFFSET(HideSky, 584);
	CS_SHARED_OFFSET(MipBias, 588);
	CS_SHARED_OFFSET(WaterSystemHeight, 592);
	CS_SHARED_OFFSET(PostWaterComposite, 596);
	CS_SHARED_OFFSET(ResetHistory, 600);
	CS_SHARED_OFFSET(TonemapOwner, 604);
	CS_SHARED_OFFSET(AmbientSHR, 608);
	CS_SHARED_OFFSET(AmbientSHG, 624);
	CS_SHARED_OFFSET(AmbientSHB, 640);
	CS_SHARED_OFFSET(HDRData, 656);
	CS_SHARED_OFFSET(PreExposure, 672);
	CS_SHARED_OFFSET(RcpPreExposure, 676);
	CS_SHARED_OFFSET(PreviousPreExposure, 680);
	CS_SHARED_OFFSET(PreExposureHistoryRatio, 684);
#undef CS_SHARED_OFFSET
	static_assert(sizeof(SharedDataCB) == 688);

	struct alignas(16) FO4SharedDataCB
	{
		std::uint32_t DebugOwner = 0, DebugMode = 0, EnabledSSR = 0;
		float DeltaTime = 0.0f;
		DirectX::XMFLOAT4 DebugParams{};
		std::uint32_t EnabledDynamicCubemaps = 0;
		std::uint32_t EnabledWaterEffects = 0;
		std::uint32_t EnabledTerrainVariation = 0;
		std::uint32_t EnabledSkylighting = 0, EnabledScreenSpaceGI = 0;
		std::uint32_t EnabledUnifiedWater = 0;
		std::uint32_t EnabledScreenSpaceShadows = 0, FO4Reserved0 = 0;
		// Engine DALC rows, so vanilla ambient replays exactly beside the linear SH.
		DirectX::XMFLOAT4 DirectionalAmbient[3]{};
		std::uint32_t EnabledLODBlending = 0, EnabledLightLimitFix = 0;
		std::uint32_t EnabledMotionVectorFixes = 0, EnabledWetnessEffects = 0;
		// Unit direction to the drawn sun disc; the light's if unavailable. The cloud shadows' direction (its only readers):
		// by night the moon's while Sky & Atmosphere's moon lights the ground (W3.5).
		DirectX::XMFLOAT4 SunDiscDirection{};
		// BSDFComposite's fog sun glare color; w is its weight, zero when off.
		DirectX::XMFLOAT4 SunGlareColor{};
		std::uint32_t VanillaPBREnable = 0, VanillaPBREnableGGX = 0;
		float VanillaPBRRoughnessMultiplier = 1.0f, VanillaPBRSpecularRoughnessBlend = 0.0f;
		float VanillaPBRBaseF0Multiplier = 0.2f, VanillaPBRMinF0 = 0.02f;
		std::uint32_t VanillaPBRSplitScreen = 0;
		float VanillaPBRSplitPosition = 0.5f;
		std::uint32_t VanillaPBREnableEyeSpecialHandling = 0;
		std::uint32_t VanillaPBRSplitMode = 0, VanillaPBRLiveEnvironment = 0;
		// ScreenSpaceReflections feature bitmask: bit 0 deferred SSR, bit 1 water SSR, bit 2 extend to unmarked smooth
		// surfaces, bit 3 deferred half-resolution buffer, bit 4 fullscreen debug view in t46.
		std::uint32_t EnabledScreenSpaceReflections = 0;
		// Skin feature (class 5 pixels), written by SubsurfaceScattering ("Skin").
		// SkinParams0: enabled, specular model (0 native, 1 GGX dual lobe, 2 native dual lobe), rim lobe scale, single albedo.
		// SkinParams1: GGX F0, sharp lobe roughness scale, broad lobe roughness scale, broad lobe share.
		// SkinParams2: GGX specular map scale, specular map influence, ambient specular scale, native broad lobe exponent scale.
		// SkinParams3: pre-integrated terminator strength (0 off), curvature scale, native sharp lobe exponent scale, sharp share.
		// SkinParams4: micro relief strength (0 off), face tiling, mip 0 slope variance, texture size.
		// SkinParams5: body and hand micro tiling, specular antialiasing scale (0 off), sheen strength (0 off), sheen roughness.
		// SkinParams6: sheen colour, specular occlusion strength (0 off).
		// SkinParams7: region strength (0 off), native specular scale, grazing Fresnel (0 native), grazing softness.
		// SkinParams8: region roughness multipliers: forehead, nose, cheeks, eyelids.
		// SkinParams9: region roughness multipliers: around the mouth, lips, ears, neck.
		// SkinParams10: lip specular multiplier, unused.
		DirectX::XMFLOAT4 SkinParams0{};
		DirectX::XMFLOAT4 SkinParams1{};
		DirectX::XMFLOAT4 SkinParams2{};
		DirectX::XMFLOAT4 SkinParams3{};
		DirectX::XMFLOAT4 SkinParams4{};
		DirectX::XMFLOAT4 SkinParams5{};
		DirectX::XMFLOAT4 SkinParams6{};
		DirectX::XMFLOAT4 SkinParams7{};
		DirectX::XMFLOAT4 SkinParams8{};
		DirectX::XMFLOAT4 SkinParams9{};
		DirectX::XMFLOAT4 SkinParams10{};
		// Atmosphere feature parameters; rows in features/Atmosphere/Shaders/FO4/Atmosphere/Rows.hlsli.
		DirectX::XMFLOAT4 AtmosphereData[28]{};
		// Dynamic weather state (W6.1: thunderstorm lightning, boundary-layer wind gusts, rain wetness/puddles).
		// WeatherLightningPos: xyz camera-relative bolt center (km), w finite emitter radius (km; 0 when off/inactive).
		// WeatherLightningLight: rgb FO4-unit plasma illuminance at emitter core, w instantaneous flash pulse (0..1).
		// WeatherWindState: xy effective 10 m wind velocity (m/s, east/north), z gust factor (0..1), w rain intensity (0..1).
		// WeatherWetnessState: x surface wetness (0..1), y puddle wetness (0..1), z rain ripple rate (0..1), w reserved (0).
		DirectX::XMFLOAT4 WeatherLightningPos{};
		DirectX::XMFLOAT4 WeatherLightningLight{};
		DirectX::XMFLOAT4 WeatherWindState{};
		DirectX::XMFLOAT4 WeatherWetnessState{};
		// Appended beyond 896 B to preserve overhaul's custom b7 slots (Wetness, SunDiscDirection, SSR, Skin, Atmosphere).
		float WaterNormalMipBias = 0.0f;
		std::uint32_t ShaderFixesFlags = 0;
		std::uint32_t FO4Reserved1 = 0;  // Previously legacy EnabledGrassCollision (removed in Phase F2).
		std::uint32_t WaterEffectsFlags = 0;
		// W3.2-W3.4: 25-bit ocean mask for the 5x5 SharedData::WaterData grid (1 = open ocean WATR), signed
		// camera submersion depth below the active water plane (meters; > 0 underwater, < 0 above water),
		// and physical 5x5 terrain open-sea fetch exposure [0..1] (0 = land-enclosed river like Charles River, 1 = open sea).
		std::uint32_t WaterCellOceanMask = 0;
		float WaterCameraSubmersionM = -100.0f;
		float WaterOpenSeaFetch = 1.0f;
		std::uint32_t WaterReserved1 = 0;
		// W3B: World-space 5x5 hydrology grid anchor: xy = SW world origin (FO4 units), z = invExtent (1/(5*4096)), w = ready (0/1).
		DirectX::XMFLOAT4 WaterHydroOriginAndExtent{};
		// W4A: Unified temporally-damped physical water weather state derived solely from WeatherCore
		// (CurrentDescription + CurrentDynamicState):
		//   x = oceanSeaState [0..1] (Beaufort 1 CalmLake/Fog -> 4-5 LargeSwells/Clear -> 6 RoughSea/Overcast -> 7-8 StormySea/Rain)
		//   y = riverWindChop [0..1] (inland wind-stress capillary chop & gust roughness factor)
		//   z = riverFlowScale [0.78..1.65] (watershed discharge & storm-runoff velocity multiplier on WaterFlowMap)
		//   w = rainImpact [0..1] (active raindrop crater agitation & spray micro-roughness)
		DirectX::XMFLOAT4 WaterWeatherState{ 0.32f, 0.25f, 1.0f, 0.0f };
		// R1: World-space 512x512 interactive wading ripple grid anchor (snapped to integer texels):
		// xy = SW world origin (FO4 units), z = invWorldSize (1 / (24 * 70)), w = ready (0/1).
		DirectX::XMFLOAT4 WaterRippleOriginAndInvSize{ 0.0f, 0.0f, 0.0f, 0.0f };
		// PhysicalShadows feature bitmask: bit 0 = screen-space sun shadow mask valid this frame (t48 bound).
		std::uint32_t EnabledPhysicalShadows = 0;
		std::uint32_t PhysicalShadowsReserved0 = 0;
		std::uint32_t PhysicalShadowsReserved1 = 0;
		std::uint32_t PhysicalShadowsReserved2 = 0;
		// Phase 3 Real-Time GI (3-cascade 24x24x10 toroidal DDGI probes):
		// GIProbeOrigin[c].xyz = integer world probe origin for cascade c (w = 0).
		// GIProbeSpacingAndIntensity = (spacingC0, spacingC1, spacingC2 [FO4 units], bounceIntensity).
		// GIParams = (normalBiasFrac, viewBiasFrac, irradianceGamma, asfloat(flags: bit0=bounceActive, bit1=multiBounce, bit2=purePhysicalSky, bit3=nearField, bit4=inInterior, bit5=interiorAmbientDecoupled, bit6=interiorFakeFillDecoupled, bit7=interiorVoxelLocalShadows)).
		// GIInteriorParams = (interiorAmbientFloor [0..1, 1.0 when off/outdoors], interiorFakeFillScale [0..1, 1.0 when off/outdoors], interiorVoxelShadowStrength [0..1], interiorVoxelShadowSoftness [cone tan]).
		// GIVoxelC0OriginAndSize / GIVoxelC1OriginAndSize = (worldMinX, worldMinY, worldMinZ, voxelSizeUnits) for 3-mip toroidal density volumes.
		DirectX::XMINT4 GIProbeOrigin[3]{};
		DirectX::XMFLOAT4 GIProbeSpacingAndIntensity{ 140.0f, 350.0f, 840.0f, 1.0f };
		DirectX::XMFLOAT4 GIParams{ 0.12f, 0.28f, 5.0f, 0.0f };
		DirectX::XMFLOAT4 GIInteriorParams{ 1.0f, 1.0f, 0.0f, 0.12f };
		DirectX::XMFLOAT4 GIVoxelC0OriginAndSize{ 0.0f, 0.0f, 0.0f, 10.5f };
		DirectX::XMFLOAT4 GIVoxelC1OriginAndSize{ 0.0f, 0.0f, 0.0f, 21.0f };
		// Phase F1-F3 Next-Gen Foliage:
		// FoliageParams0 = (translucencyStrength, translucencyWrap, alphaSharpenStrength, asfloat(flags:
		//   bit0=active, bit1=translucency, bit2=decoupleAO, bit3=antiFlickerAlpha, bit4=colorVariation,
		//   bit5=grassLighting, bit6=foliageInteraction, bit7=nextGenWind)).
		// FoliageParams1 = (instanceColorVariation, grassNormalUpBlend, grassRootAO, grassRoughnessFloor).
		// FoliageBendOrigin = (originWorldX_units, originWorldY_units, originWrapTexelX_norm, originWrapTexelY_norm).
		// FoliageBendParams = (interactionStrength, shrubMaxHeightM, fieldRefZ_units, invWorldSizeUnits).
		// FoliageWindOrigin = (originWorldX_units, originWorldY_units, originWrapTexelX_norm, originWrapTexelY_norm).
		// FoliageWindParams0 = (windStrength, trunkBendStrength, branchSwayStrength, leafFlutterStrength).
		// FoliageWindParams1 = (grassWindStrength, windClockCurrSec, windClockPrevSec, invWindWorldSizeUnits).
		DirectX::XMFLOAT4 FoliageParams0{ 1.0f, 0.50f, 0.75f, 0.0f };
		DirectX::XMFLOAT4 FoliageParams1{ 0.45f, 0.55f, 0.35f, 0.65f };
		DirectX::XMFLOAT4 FoliageBendOrigin{ 0.0f, 0.0f, 0.0f, 0.0f };
		DirectX::XMFLOAT4 FoliageBendParams{ 1.0f, 2.20f, 0.0f, 1.0f / 2240.0f };
		DirectX::XMFLOAT4 FoliageWindOrigin{ 0.0f, 0.0f, 0.0f, 0.0f };
		DirectX::XMFLOAT4 FoliageWindParams0{ 1.0f, 1.0f, 1.0f, 1.0f };
		DirectX::XMFLOAT4 FoliageWindParams1{ 1.0f, 0.0f, 0.0f, 1.0f / 8960.0f };
		// Phase P1 Unified Metallic-Roughness PBR (replaces legacy VanillaPBR on sign-off):
		// PBRParams0 = (vanillaMetalnessScale, vanillaRoughnessScale, indirectSpecularScale, asfloat(flags:
		//   bit0=unifiedActive, bit1=hasJsonOverrides, bit2=splitScreen, bit3=dynamicCubemapsReady)).
		// PBRParams1 = (splitPosition, defaultDielectricF0, asfloat(pbrDebugMode), asfloat(overrideCount)).
		DirectX::XMFLOAT4 PBRParams0{ 1.0f, 1.0f, 1.0f, 0.0f };
		DirectX::XMFLOAT4 PBRParams1{ 0.5f, 0.04f, 0.0f, 0.0f };
		// Phase G3b Unified Distant Terrain PBR: xy = world grid min XY (FO4 units), zw = 1 / world grid span XY (0 when inactive).
		DirectX::XMFLOAT4 DistantTerrainMacroBounds{ 0.0f, 0.0f, 0.0f, 0.0f };
		// Phase D2 DXR 1.1 RayTracing: x = sunShadowStrength, y = localShadowStrength, z = giIntensity,
		// w = asfloat(flags: bit0=sunShadows, bit1=localShadows, bit2=hardwareGI, bit3=reflections, bit4=halfResGI, bit5=halfResLocalShadows).
		DirectX::XMFLOAT4 RTParams0{ 0.0f, 0.0f, 1.0f, 0.0f };
	};
	static_assert(sizeof(FO4SharedDataCB) == 1296);
	static_assert(offsetof(FO4SharedDataCB, RTParams0) == 1280);
	static_assert(offsetof(FO4SharedDataCB, DistantTerrainMacroBounds) == 1264);
	static_assert(offsetof(FO4SharedDataCB, PBRParams1) == 1248);
	static_assert(offsetof(FO4SharedDataCB, PBRParams0) == 1232);
	static_assert(offsetof(FO4SharedDataCB, FoliageWindParams1) == 1216);
	static_assert(offsetof(FO4SharedDataCB, FoliageWindParams0) == 1200);
	static_assert(offsetof(FO4SharedDataCB, FoliageWindOrigin) == 1184);
	static_assert(offsetof(FO4SharedDataCB, FoliageBendParams) == 1168);
	static_assert(offsetof(FO4SharedDataCB, FoliageBendOrigin) == 1152);
	static_assert(offsetof(FO4SharedDataCB, FoliageParams1) == 1136);
	static_assert(offsetof(FO4SharedDataCB, FoliageParams0) == 1120);
	static_assert(offsetof(FO4SharedDataCB, GIVoxelC1OriginAndSize) == 1104);
	static_assert(offsetof(FO4SharedDataCB, GIVoxelC0OriginAndSize) == 1088);
	static_assert(offsetof(FO4SharedDataCB, GIInteriorParams) == 1072);
	static_assert(offsetof(FO4SharedDataCB, GIProbeOrigin) == 992);
	static_assert(offsetof(FO4SharedDataCB, GIProbeSpacingAndIntensity) == 1040);
	static_assert(offsetof(FO4SharedDataCB, GIParams) == 1056);
	static_assert(offsetof(FO4SharedDataCB, EnabledPhysicalShadows) == 976);
	static_assert(offsetof(FO4SharedDataCB, WaterRippleOriginAndInvSize) == 960);
	static_assert(offsetof(FO4SharedDataCB, WaterNormalMipBias) == 896);
	static_assert(offsetof(FO4SharedDataCB, ShaderFixesFlags) == 900);
	static_assert(offsetof(FO4SharedDataCB, FO4Reserved1) == 904);
	static_assert(offsetof(FO4SharedDataCB, WaterEffectsFlags) == 908);
	static_assert(offsetof(FO4SharedDataCB, WaterCellOceanMask) == 912);
	static_assert(offsetof(FO4SharedDataCB, WaterCameraSubmersionM) == 916);
	static_assert(offsetof(FO4SharedDataCB, WaterOpenSeaFetch) == 920);
	static_assert(offsetof(FO4SharedDataCB, WaterReserved1) == 924);
	static_assert(offsetof(FO4SharedDataCB, WaterHydroOriginAndExtent) == 928);
	static_assert(offsetof(FO4SharedDataCB, WaterWeatherState) == 944);
	static_assert(offsetof(FO4SharedDataCB, AtmosphereData) == 384);
	static_assert(offsetof(FO4SharedDataCB, WeatherLightningPos) == 832);
	static_assert(offsetof(FO4SharedDataCB, WeatherLightningLight) == 848);
	static_assert(offsetof(FO4SharedDataCB, WeatherWindState) == 864);
	static_assert(offsetof(FO4SharedDataCB, WeatherWetnessState) == 880);
	static_assert(offsetof(FO4SharedDataCB, DebugOwner) == 0);
	static_assert(offsetof(FO4SharedDataCB, DebugMode) == 4);
	static_assert(offsetof(FO4SharedDataCB, EnabledSSR) == 8);
	static_assert(offsetof(FO4SharedDataCB, DeltaTime) == 12);
	static_assert(offsetof(FO4SharedDataCB, DebugParams) == 16);
	static_assert(offsetof(FO4SharedDataCB, EnabledDynamicCubemaps) == 32);
	static_assert(offsetof(FO4SharedDataCB, EnabledWaterEffects) == 36);
	static_assert(offsetof(FO4SharedDataCB, EnabledTerrainVariation) == 40);
	static_assert(offsetof(FO4SharedDataCB, EnabledSkylighting) == 44);
	static_assert(offsetof(FO4SharedDataCB, EnabledScreenSpaceGI) == 48);
	static_assert(offsetof(FO4SharedDataCB, EnabledUnifiedWater) == 52);
	static_assert(offsetof(FO4SharedDataCB, EnabledScreenSpaceShadows) == 56);
	static_assert(offsetof(FO4SharedDataCB, FO4Reserved0) == 60);
	static_assert(offsetof(FO4SharedDataCB, DirectionalAmbient) == 64);
	static_assert(offsetof(FO4SharedDataCB, EnabledLODBlending) == 112);
	static_assert(offsetof(FO4SharedDataCB, EnabledLightLimitFix) == 116);
	static_assert(offsetof(FO4SharedDataCB, EnabledMotionVectorFixes) == 120);
	static_assert(offsetof(FO4SharedDataCB, EnabledWetnessEffects) == 124);
	static_assert(offsetof(FO4SharedDataCB, SunDiscDirection) == 128);
	static_assert(offsetof(FO4SharedDataCB, SunGlareColor) == 144);
	static_assert(offsetof(FO4SharedDataCB, VanillaPBREnable) == 160);
	static_assert(offsetof(FO4SharedDataCB, VanillaPBREnableGGX) == 164);
	static_assert(offsetof(FO4SharedDataCB, VanillaPBRRoughnessMultiplier) == 168);
	static_assert(offsetof(FO4SharedDataCB, VanillaPBRSpecularRoughnessBlend) == 172);
	static_assert(offsetof(FO4SharedDataCB, VanillaPBRBaseF0Multiplier) == 176);
	static_assert(offsetof(FO4SharedDataCB, VanillaPBRMinF0) == 180);
	static_assert(offsetof(FO4SharedDataCB, VanillaPBRSplitScreen) == 184);
	static_assert(offsetof(FO4SharedDataCB, VanillaPBRSplitPosition) == 188);
	static_assert(offsetof(FO4SharedDataCB, VanillaPBREnableEyeSpecialHandling) == 192);
	static_assert(offsetof(FO4SharedDataCB, VanillaPBRSplitMode) == 196);
	static_assert(offsetof(FO4SharedDataCB, VanillaPBRLiveEnvironment) == 200);
	static_assert(offsetof(FO4SharedDataCB, EnabledScreenSpaceReflections) == 204);
	static_assert(offsetof(FO4SharedDataCB, SkinParams0) == 208);
	static_assert(offsetof(FO4SharedDataCB, SkinParams1) == 224);
	static_assert(offsetof(FO4SharedDataCB, SkinParams2) == 240);
	static_assert(offsetof(FO4SharedDataCB, SkinParams3) == 256);
	static_assert(offsetof(FO4SharedDataCB, SkinParams4) == 272);
	static_assert(offsetof(FO4SharedDataCB, SkinParams5) == 288);
	static_assert(offsetof(FO4SharedDataCB, SkinParams6) == 304);
	static_assert(offsetof(FO4SharedDataCB, SkinParams7) == 320);
	static_assert(offsetof(FO4SharedDataCB, SkinParams8) == 336);
	static_assert(offsetof(FO4SharedDataCB, SkinParams9) == 352);
	static_assert(offsetof(FO4SharedDataCB, SkinParams10) == 368);

	[[nodiscard]] inline FrameDataCB PackFrameData(
		const engine::WorldCameraRecord& a_camera, DirectX::XMFLOAT2 a_ratio,
		DirectX::XMFLOAT2 a_previousRatio, float a_clampOffset) noexcept
	{
		using namespace DirectX;
		FrameDataCB data{};
		const auto pack = [](XMFLOAT4X4& a_dest, const XMFLOAT4X4& a_source) {
			XMStoreFloat4x4(&a_dest, XMMatrixTranspose(XMLoadFloat4x4(&a_source)));
		};
		// Upstream row_major matrices multiply column vectors.
		pack(data.CameraView, a_camera.View);
		pack(data.CameraProj, a_camera.Projection);
		pack(data.CameraViewProj, a_camera.ViewProjection);
		pack(data.CameraViewProjUnjittered, a_camera.ViewProjectionUnjittered);
		pack(data.CameraPreviousViewProjUnjittered, a_camera.PreviousViewProjectionUnjittered);
		pack(data.CameraProjUnjittered, a_camera.ProjectionUnjittered);
		pack(data.CameraProjUnjitteredInverse, a_camera.ProjectionUnjitteredInverse);
		pack(data.CameraViewInverse, a_camera.ViewInverse);
		pack(data.CameraViewProjInverse, a_camera.ViewProjectionInverse);
		pack(data.CameraProjInverse, a_camera.ProjectionInverse);
		data.CameraPosAdjust = a_camera.PosAdjust;
		data.CameraPreviousPosAdjust = a_camera.PreviousPosAdjust;
		data.CameraPreviousPosAdjust.w = a_clampOffset;
		// FO4 has no validated inverse-gamma source; x, z and w stay 0.
		data.FrameParams = {};
		// FO4: world view only; LLF GetClusterIndex collapses uv at y == 0.
		data.FrameParams.y = 1.0f;
		data.DynamicResolutionParams1 = { a_ratio.x, a_ratio.y, a_previousRatio.x, a_previousRatio.y };
		data.DynamicResolutionParams2 = { 1.0f / a_ratio.x, 1.0f / a_ratio.y,
			a_ratio.x - a_clampOffset, a_previousRatio.x - a_clampOffset };
		return data;
	}
}
