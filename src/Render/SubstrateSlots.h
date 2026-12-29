#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace cs::render
{
	enum class SlotKind : std::uint8_t
	{
		kConstantBuffer,
		kTexture,
		kSampler,
		// Output slot; no reflected name, so it is never validated.
		kRenderTarget
	};

	enum SlotStage : std::uint8_t
	{
		kSlotVertex = 1 << 0,
		kSlotPixel = 1 << 1,
		kSlotCompute = 1 << 2,
		kSlotHull = 1 << 3,
		kSlotDomain = 1 << 4,
		kSlotAnyStage = kSlotVertex | kSlotPixel | kSlotCompute | kSlotHull | kSlotDomain
	};

	// Consecutive slots of one owner; exclusive runs reject unlisted names.
	struct SlotBlock
	{
		static constexpr std::size_t kMaxCount = 4;

		SlotKind kind;
		std::uint8_t stages;
		bool exclusive;
		std::uint32_t first;
		std::uint32_t count;
		std::array<std::string_view, kMaxCount> names;

		template <std::size_t N>
		constexpr SlotBlock(SlotKind a_kind, std::uint8_t a_stages, bool a_exclusive, std::uint32_t a_first,
			const std::string_view (&a_names)[N]) noexcept :
			kind(a_kind),
			stages(a_stages),
			exclusive(a_exclusive),
			first(a_first),
			count(static_cast<std::uint32_t>(N)),
			names{}
		{
			static_assert(N <= kMaxCount);
			for (std::size_t i = 0; i < N; ++i)
				names[i] = a_names[i];
		}

		constexpr SlotBlock(SlotKind a_kind, std::uint8_t a_stages, std::uint32_t a_first, std::uint32_t a_count = 1) noexcept :
			kind(a_kind),
			stages(a_stages),
			exclusive(false),
			first(a_first),
			count(a_count),
			names{}
		{}

		constexpr operator std::uint32_t() const noexcept { return first; }
		constexpr std::uint32_t last() const noexcept { return first + count - 1; }
	};

	// Host-owned, every stage.
	inline constexpr std::uint32_t kFrameDataSlot = 4;
	inline constexpr std::uint32_t kSharedDataSlot = 5;
	inline constexpr std::uint32_t kFeatureDataSlot = 6;
	inline constexpr std::uint32_t kFO4SharedDataSlot = 7;
	inline constexpr std::uint32_t kSubstrateBufferCount = 4;
	inline constexpr SlotBlock kSubstrateBuffers{ SlotKind::kConstantBuffer, kSlotAnyStage, true, kFrameDataSlot,
		{ "PerFrame", "SharedData", "FeatureData", "FO4SharedData" } };
	inline constexpr SlotBlock kCanonicalDepthSlot{ SlotKind::kTexture, kSlotAnyStage, true, 17, { "DepthTexture" } };
	inline constexpr SlotBlock kFullscreenDebugTextureSlot{ SlotKind::kTexture, kSlotAnyStage, true, 61, { "DebugTexture" } };

	// Vertex, by owner.
	// Phase F2-F3 Next-Gen Foliage: 256x256 RGBA16F spring-damper 2D vector bend field (t101..t102) +
	// 256x256 RGBA16F 128 m traveling wind gust field (t126..t127) sharing hardware WRAP bilinear sampler s12.
	inline constexpr SlotBlock kFoliageBendFieldSlot{ SlotKind::kTexture, kSlotVertex, true, 101,
		{ "FoliageBendCurr", "FoliageBendPrev" } };
	inline constexpr SlotBlock kFoliageWindFieldSlot{ SlotKind::kTexture, kSlotVertex, true, 126,
		{ "FoliageWindCurr", "FoliageWindPrev" } };
	inline constexpr SlotBlock kFoliageBendSamplerSlot{ SlotKind::kSampler, kSlotVertex, false, 12,
		{ "FoliageBendWrapSampler" } };

	// Pixel, host-owned.
	// Per-draw; TerrainBlending reuses b8 in a disjoint PS.
	inline constexpr SlotBlock kForwardDrawSlot{ SlotKind::kConstantBuffer, kSlotPixel, false, 8, { "PerShader" } };
	// Engine owns s0-s15; ShaderInjection binds this per draw, never per frame.
	inline constexpr SlotBlock kLinearClampSamplerSlot{ SlotKind::kSampler, kSlotPixel, false, 13, { "LinearSampler" } };
	// Stock Sky reads the world depth at the canonical slot under its own name.
	inline constexpr SlotBlock kSkyDepthSlot{ SlotKind::kTexture, kSlotPixel, true, 17, { "TexDepthSampler" } };

	// Pixel, by owner.
	inline constexpr SlotBlock kCloudShadowsSlot{ SlotKind::kTexture, kSlotPixel, true, 25, { "CloudShadowsTexture" } };
	// Remapped from upstream t73 to free t82 to avoid Skin's t70-t74 block.
	inline constexpr SlotBlock kHairTangentShiftSlot{ SlotKind::kTexture, kSlotPixel, true, 82, { "TexTangentShift" } };
	// Reflections, environment, then the cube water and SSLR name themselves.
	inline constexpr SlotBlock kDynamicCubemapsSlot{ SlotKind::kTexture, kSlotPixel, true, 30,
		{ "EnvReflectionsTexture", "EnvTexture", "" } };
	// Environment and reflections cubemaps for DFComposite Stage 2.
	inline constexpr SlotBlock kDynamicCubemapsCompositionSlot{ SlotKind::kTexture, kSlotPixel, true, 39,
		{ "EnvTexture", "EnvReflectionsTexture" } };
	inline constexpr SlotBlock kParallaxShadowSlot{ SlotKind::kTexture, kSlotPixel, true, 66, { "ParallaxShadowTexture" } };
	inline constexpr SlotBlock kLlfStrictSlot{ SlotKind::kConstantBuffer, kSlotPixel, false, 3, { "StrictLightData" } };
	inline constexpr SlotBlock kLlfRasterSlot{ SlotKind::kConstantBuffer, kSlotPixel, false, 11, { "LightLimitFixDraw" } };
	inline constexpr SlotBlock kLlfForwardSlot{ SlotKind::kTexture, kSlotPixel, true, 34,
		{ "Cones", "lights", "lightList", "lightGrid" } };
	inline constexpr SlotBlock kLlfLocalShadowSlot{ SlotKind::kTexture, kSlotPixel, true, 102,
		{ "LocalShadows", "LocalShadowMaps" } };
	// Native FO4 32-bit VB-GTAO + Bent Normal (.rgb = unitBentNormalWS * 0.5 + 0.5, .a = visibility).
	inline constexpr SlotBlock kSsgiBentNormalSlot{ SlotKind::kTexture, kSlotPixel, true, 49, { "BentNormalTexture" } };
	inline constexpr SlotBlock kSssConsumerSlot{ SlotKind::kConstantBuffer, kSlotPixel, true, 9, { "Consumer" } };
	// Skin feature: prepass curvature (SSS profile target) and the pre-integrated diffuse LUT, bound before deferred lights.
	inline constexpr SlotBlock kSkinShadingSlot{ SlotKind::kTexture, kSlotPixel, true, 70,
		{ "SkinCurvatureTexture", "SkinPreintegratedLUT" } };
	// Skin feature: the procedural micro relief normal, bound before the deferred prepass.
	inline constexpr SlotBlock kSkinMicroSlot{ SlotKind::kTexture, kSlotPixel, true, 72, { "SkinMicroNormal" } };
	inline constexpr SlotBlock kSkinRegionSlot{ SlotKind::kTexture, kSlotPixel, true, 73, { "SkinRegionA", "SkinRegionB" } };
	inline constexpr SlotBlock kScreenSpaceShadowsMaskSlot{ SlotKind::kTexture, kSlotPixel, true, 45,
		{ "ScreenSpaceShadowsTexture" } };
	inline constexpr SlotBlock kScreenSpaceReflectionsDeferredSlot{ SlotKind::kTexture, kSlotPixel, true, 46,
		{ "SSRDeferredTexture" } };
	inline constexpr SlotBlock kScreenSpaceReflectionsWaterSlot{ SlotKind::kTexture, kSlotPixel, true, 47,
		{ "SSRWaterTexture" } };
	// Forward draws that trace for themselves; the compute passes have the constants at b0.
	inline constexpr SlotBlock kScreenSpaceReflectionsForwardSlot{ SlotKind::kTexture, kSlotPixel, true, 57,
		{ "ReflectionDepth" } };
	inline constexpr SlotBlock kScreenSpaceReflectionsForwardConstantsSlot{ SlotKind::kConstantBuffer, kSlotPixel, false, 13,
		{ "SSRConstants" } };
	inline constexpr SlotBlock kPhysicalShadowsMaskSlot{ SlotKind::kTexture, kSlotPixel, true, 48,
		{ "PhysicalShadowMask" } };
	inline constexpr SlotBlock kTerrainBlendingObjectDepthSlot{ SlotKind::kTexture, kSlotPixel, true, 55,
		{ "TerrainBlendingMaskTexture" } };
	inline constexpr SlotBlock kTerrainBlendingReplaySlot{ SlotKind::kConstantBuffer, kSlotPixel, false, 8,
		{ "TerrainBlendingDraw" } };
	// Stock DFComposite's probe cube.
	inline constexpr SlotBlock kVanillaPbrAuthoredCubeSlot{ SlotKind::kTexture, kSlotPixel, false, 8, { "g_tIblProbeCube" } };
	inline constexpr SlotBlock kSunCascadeMirrorSlot{ SlotKind::kTexture, kSlotPixel, true, 18,
		{ "SunCascadeMirror" } };
	inline constexpr SlotBlock kSunShadowLightsSlot{ SlotKind::kTexture, kSlotPixel, true, 98,
		{ "DirectionalShadowLights" } };
	inline constexpr SlotBlock kWaterCausticsSlot{ SlotKind::kTexture, kSlotPixel, true, 65, { "WaterCaustics" } };
	inline constexpr SlotBlock kWaterWaveSlot{ SlotKind::kTexture, kSlotPixel | kSlotDomain, true, 67,
		{ "WaterWaveDisplacement", "WaterWaveDerivatives" } };
	// W2.5: Local ocean surface-detail assets (normal array, Voronoi CellBomb LUT, sea currents, wind noise).
	inline constexpr SlotBlock kWaterSurfaceAssetsSlot{ SlotKind::kTexture, kSlotPixel | kSlotDomain, true, 106,
		{ "WaterDetailNormals", "WaterVoronoiLut", "WaterSeaCurrentNoise", "WaterWindNoise" } };
	// W3.1 + W3.2: Persistent FFT crest foam state, ocean foam lace texture, and Cnoidal surf LUT.
	inline constexpr SlotBlock kWaterFoamSlot{ SlotKind::kTexture, kSlotPixel | kSlotDomain, true, 110,
		{ "WaterFoamState", "WaterFoamTile", "WaterCnoidalLut" } };
	// W3B+: World-space 2D hydrology (t113 WaterHydroMap), downstream river FlowMap (t114 WaterFlowMap),
	// and view-independent TESObjectLAND signed water depth input (t115 WaterHydroInput, shared 1:1 by DS and PS).
	inline constexpr SlotBlock kWaterHydroSlot{ SlotKind::kTexture, kSlotPixel | kSlotHull | kSlotDomain, true, 113,
		{ "WaterHydroMap", "WaterFlowMap", "WaterHydroInput" } };
	// R1: World-space 512x512 GPU 2D interactive wading ripple normal/height/wakeFoam field (t116 WaterInteractionMap).
	inline constexpr SlotBlock kWaterRipplesSlot{ SlotKind::kTexture, kSlotPixel, true, 116,
		{ "WaterInteractionMap" } };
	// R2-R3: Optional local river surface & dual-layer NSH foam assets (t117 WaterRiverDetailWave, t118 WaterRiverFoamNSH).
	inline constexpr SlotBlock kWaterRiverAssetsSlot{ SlotKind::kTexture, kSlotPixel, true, 117,
		{ "WaterRiverDetailWave", "WaterRiverFoamNSH" } };
	// Post Processing: ISHDR's tonemap reads the adaptation, bloom, grading and creative LUTs; b8 is per draw.
	inline constexpr SlotBlock kPostProcessLensFlareSlot{ SlotKind::kTexture, kSlotPixel, true, 84, { "PostProcessLensFlare" } };
	inline constexpr SlotBlock kPostProcessTonemapSlot{ SlotKind::kTexture, kSlotPixel, true, 85,
		{ "PostProcessAdaptation", "PostProcessBloom", "PostProcessLUT", "PostProcessCreativeLUT" } };
	inline constexpr SlotBlock kPostProcessLocalExposureSlot{ SlotKind::kTexture, kSlotPixel, true, 89,
		{ "PostProcessLocalGrid", "PostProcessLocalBlurred" } };
	// The frame's bright sources (Render/BrightSources.h) for the tonemap's glare.
	inline constexpr SlotBlock kPostProcessGlareSlot{ SlotKind::kTexture, kSlotPixel, true, 91, { "PostProcessGlareSources" } };
	// Live split-screen comparison baseline 3D LUT (bound only while Post Processing split-screen compare is active).
	inline constexpr SlotBlock kPostProcessSplitBaselineSlot{ SlotKind::kTexture, kSlotPixel, true, 119, { "PostProcessBaselineLUT" } };
	// Sky & Atmosphere: the transmittance LUT, the per-light sky-view LUTs, the aerial perspective volume and the ambient.
	inline constexpr SlotBlock kAtmosphereSkySlot{ SlotKind::kTexture, kSlotPixel, true, 92,
		{ "AtmosphereTransmittance", "AtmosphereSkyView", "AtmosphereAerial", "AtmosphereAmbient" } };
	// The froxel volume and the sky-matched fog cube.
	inline constexpr SlotBlock kAtmosphereFroxelSlot{ SlotKind::kTexture, kSlotPixel, true, 96, { "AtmosphereFroxel", "AtmosphereSkyFog" } };
	// The volumetric clouds for the reflection cube (the sky shader's dome) and their opacity over the main view (stars,
	// moon and sun behind them).
	inline constexpr SlotBlock kAtmosphereCloudSlot{ SlotKind::kTexture, kSlotPixel, true, 99, { "AtmosphereCloudCube", "AtmosphereCloudMask" } };
	// Cloud-gap crepuscular ray volumes (outdoor volumetric clouds): far height fog beyond Froxel range and sky radiative-transfer correction.
	inline constexpr SlotBlock kAtmosphereShaftsSlot{ SlotKind::kTexture, kSlotPixel, true, 104, { "AtmosphereFarFog", "AtmosphereSkyShadow" } };
	inline constexpr SlotBlock kPostProcessConstantsSlot{ SlotKind::kConstantBuffer, kSlotPixel, false, 8, { "PostProcessTonemap" } };
	inline constexpr SlotBlock kWaterCausticsSamplerSlot{ SlotKind::kSampler, kSlotPixel, false, 14, { "SampColorSampler" } };

	// Pixel and compute, host-owned.

	// MRT0, MRT1, MRT3 (gloss, class), MRT4; contiguous for one bind.
	// Remapped from upstream t69-t72 to free t78-t81 to avoid Skin's t70-t74 block.
	inline constexpr SlotBlock kGBufferViewSlot{ SlotKind::kTexture, kSlotPixel | kSlotCompute, true, 78,
		{ "Albedo", "Normal", "Material", "Emissive" } };

	// Pixel and compute, by owner.
	inline constexpr SlotBlock kIblSHSlot{ SlotKind::kTexture, kSlotPixel | kSlotCompute, true, 76,
		{ "EnvIBLTexture", "SkyIBLTexture" } };
	inline constexpr SlotBlock kSsgiConsumerSlot{ SlotKind::kConstantBuffer, kSlotPixel | kSlotCompute, true, 10, { "Consumer" } };
	inline constexpr SlotBlock kSkylightingProbeSlot{ SlotKind::kTexture, kSlotPixel | kSlotCompute, true, 50,
		{ "SkylightingProbeArray" } };
	inline constexpr SlotBlock kSkylightingShadowVisibilitySlot{ SlotKind::kTexture, kSlotPixel | kSlotCompute, true, 53,
		{ "ShadowVisibilityProbeArray" } };
	inline constexpr SlotBlock kSkylightingCoverageSlot{ SlotKind::kTexture, kSlotPixel | kSlotCompute, true, 51,
		{ "SkylightingProbeCoverage", "SkylightingZenithDepth" } };
	inline constexpr SlotBlock kTerrainShadowsHeightSlot{ SlotKind::kTexture, kSlotPixel | kSlotCompute, true, 60,
		{ "ShadowHeightTexture" } };
	// The prepass MRT2 slot (DielectricF0, AuxRoughness, AuxTint, WetPuddleMask) for light & composite passes.
	inline constexpr SlotBlock kVanillaPbrEnvironmentSlot{ SlotKind::kTexture, kSlotPixel | kSlotCompute, true, 43,
		{ "EnvironmentGBufferTexture" } };
	// Phase P1 Unified PBR: optional L2 Sidecar JSON material overrides (StructuredBuffer<PbrMaterialOverride>).
	inline constexpr SlotBlock kPbrMaterialOverridesSlot{ SlotKind::kTexture, kSlotPixel, true, 44,
		{ "PbrMaterialOverrides" } };
	// Phase P3 Terrain PBR: per-draw 4-layer landscape L0/L1/L2 classification + alpha-height flags (disjoint PS from DFLight/Effect b11).
	inline constexpr SlotBlock kTerrainPbrLayerSlot{ SlotKind::kConstantBuffer, kSlotPixel, false, 11,
		{ "TerrainPbrLayerDraw" } };
	// Translucency: one effect draw's glass model and the picture behind the first refracting surface. b11 is the
	// deferred light's LightLimitFixDraw in a disjoint PS.
	inline constexpr SlotBlock kTranslucencyDrawSlot{ SlotKind::kConstantBuffer, kSlotPixel, false, 11, { "TranslucencyDraw" } };
	inline constexpr SlotBlock kTranslucencyBackgroundSlot{ SlotKind::kTexture, kSlotPixel, true, 56, { "TranslucencyBackground" } };
	// Phase G3b Unified Distant Terrain PBR: Load-Order-baked 16x16/cell BC3_SRGB macro albedo (RGB) + PBR roughness (A) for LOD_LANDSCAPE & LAND_LOD_BLEND.
	inline constexpr SlotBlock kDistantTerrainAlbedoSlot{ SlotKind::kTexture, kSlotPixel, true, 58, { "DistantTerrainMacroAlbedo" } };
	// Phase 3-4 Real-Time GI: 3-cascade DDGI probe bounce atlas, Chebyshev visibility atlas, relocation/state, and Phase 4A near-field trace.
	inline constexpr SlotBlock kGlobalIlluminationSlot{ SlotKind::kTexture, kSlotPixel | kSlotCompute, true, 120,
		{ "GIBounceAtlas", "GIVisibilityAtlas", "GIProbeState", "GINearField" } };
	// Phase B Interior Light Overhaul: 3-mip toroidal R8_UNORM solid voxel density volumes (C0 0.15 m, C1 0.30 m) + trilinear WRAP sampler.
	inline constexpr SlotBlock kGlobalIlluminationVoxelDensitySlot{ SlotKind::kTexture, kSlotPixel | kSlotCompute, true, 124,
		{ "GIVoxelDensityC0", "GIVoxelDensityC1" } };
	inline constexpr SlotBlock kGlobalIlluminationVoxelWrapSamplerSlot{ SlotKind::kSampler, kSlotPixel | kSlotCompute, false, 12,
		{ "GIVoxelWrapSampler" } };
	// Phase D2a DXR 1.1 Per-Light Local Shadows: 4-slot integer light-ID tag map (t62) + denoised 4-channel visibility (t63).
	inline constexpr SlotBlock kRtLocalShadowsSlot{ SlotKind::kTexture, kSlotPixel | kSlotCompute, true, 62,
		{ "RtLocalShadowTags", "RtLocalShadowVis" } };

	// Compute, by owner.
	inline constexpr SlotBlock kLlfTiledSlot{ SlotKind::kTexture, kSlotCompute, false, 8, { "LightLimitFixLights" } };
	inline constexpr SlotBlock kSssConstantsSlot{ SlotKind::kConstantBuffer, kSlotCompute, 1 };
	// Skin thickness and transmission passes.
	inline constexpr SlotBlock kSkinTransmissionConstantsSlot{ SlotKind::kConstantBuffer, kSlotCompute, 0 };

	// Render targets, by owner.
	inline constexpr SlotBlock kParallaxShadowTargetSlot{ SlotKind::kRenderTarget, kSlotPixel, 6 };
	inline constexpr SlotBlock kSssProfileTargetSlot{ SlotKind::kRenderTarget, kSlotPixel, 7 };

	// Every named run; ValidateSubstrateSlots checks reflected names against it.
	inline constexpr std::array kSlotTable{
		&kSubstrateBuffers, &kCanonicalDepthSlot, &kFullscreenDebugTextureSlot, &kForwardDrawSlot,
		&kLinearClampSamplerSlot, &kSkyDepthSlot, &kCloudShadowsSlot, &kHairTangentShiftSlot,
		&kDynamicCubemapsSlot, &kDynamicCubemapsCompositionSlot,
		&kParallaxShadowSlot, &kLlfStrictSlot, &kLlfRasterSlot, &kLlfForwardSlot, &kLlfLocalShadowSlot,
		&kSsgiBentNormalSlot, &kSssConsumerSlot, &kSkinShadingSlot, &kSkinMicroSlot, &kSkinRegionSlot, &kScreenSpaceShadowsMaskSlot,
		&kScreenSpaceReflectionsDeferredSlot, &kScreenSpaceReflectionsWaterSlot, &kScreenSpaceReflectionsForwardSlot, &kScreenSpaceReflectionsForwardConstantsSlot, &kPhysicalShadowsMaskSlot,
		&kTerrainBlendingObjectDepthSlot, &kTerrainBlendingReplaySlot,
		&kVanillaPbrAuthoredCubeSlot, &kSunCascadeMirrorSlot, &kSunShadowLightsSlot,
		&kWaterCausticsSlot, &kWaterWaveSlot, &kWaterSurfaceAssetsSlot, &kWaterFoamSlot, &kWaterHydroSlot, &kWaterRipplesSlot, &kWaterRiverAssetsSlot, &kWaterCausticsSamplerSlot, &kPostProcessLensFlareSlot, &kPostProcessTonemapSlot, &kPostProcessLocalExposureSlot, &kPostProcessGlareSlot, &kPostProcessSplitBaselineSlot, &kAtmosphereSkySlot, &kAtmosphereFroxelSlot, &kAtmosphereCloudSlot, &kAtmosphereShaftsSlot, &kPostProcessConstantsSlot,
		&kGBufferViewSlot, &kIblSHSlot, &kSsgiConsumerSlot,
		&kSkylightingProbeSlot, &kSkylightingShadowVisibilitySlot, &kSkylightingCoverageSlot, &kTerrainShadowsHeightSlot, &kVanillaPbrEnvironmentSlot, &kPbrMaterialOverridesSlot, &kTerrainPbrLayerSlot,
		&kTranslucencyDrawSlot, &kTranslucencyBackgroundSlot, &kDistantTerrainAlbedoSlot,
		&kGlobalIlluminationSlot, &kGlobalIlluminationVoxelDensitySlot, &kGlobalIlluminationVoxelWrapSamplerSlot,
		&kRtLocalShadowsSlot,
		&kLlfTiledSlot,
		&kFoliageBendFieldSlot, &kFoliageWindFieldSlot, &kFoliageBendSamplerSlot
	};
}
