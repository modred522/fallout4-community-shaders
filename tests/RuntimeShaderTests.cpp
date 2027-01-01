#include "ParallelFor.h"
#include "Render/DirectionalShadowLightData.h"
#include "ShaderTestCache.h"
#include "Utils/ShaderCompile.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <d3dcompiler.h>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace
{
	namespace fs = std::filesystem;

	using Defines = std::vector<std::pair<const char*, const char*>>;
	// One runtime-selected choice per axis; an empty choice leaves the axis off.
	using Axis = std::vector<Defines>;

	struct Shader
	{
		const char* file;
		const char* profile = "cs_5_0";
		Defines fixed = {};
		std::vector<Axis> axes = {};
		// Upstream Post Processing names its compute entry points.
		const char* entry = "main";
	};

	// Not compiled here: an upstream library that only other shaders include, and the pixel shader of glass draws, which
	// StockShaderIdentityTests compiles with every feature's contribution.
	constexpr std::string_view kCoveredElsewhere[]{ "PostProcessing/ColorGrading/Include/", "FO4/Translucency/TranslucentForward.hlsl" };

	Axis Toggle(const char* a_define, const char* a_value = "")
	{
		return { {}, { { a_define, a_value } } };
	}

	const std::vector<Axis> kSubsurfaceScatteringAxes{ { {}, { { "HORIZONTAL", "" } }, { { "BURLEY", "" } } } };

	// Runtime-compiled shaders with the defines their call sites select.
	const std::vector<Shader>& Shaders()
	{
		static const std::vector<Shader> shaders{
			{ "FO4/CanonicalDepthCS.hlsl" },
			{ "FO4/UI/BackdropCS.hlsl" },
			{ "FO4/UI/BackdropPS.hlsl", "ps_5_0" },

			{ "FO4/DynamicCubemaps/PrepareCaptureCS.hlsl", "cs_5_0", {}, { Toggle("REFLECTIONS") } },
			{ "DynamicCubemaps/DetectCaptureLightingCS.hlsl", "cs_5_0", { { "DYNAMIC_CUBEMAPS_PREPARED_CAPTURE", "1" } } },
			{ "DynamicCubemaps/UpdateCubemapCS.hlsl", "cs_5_0", { { "DYNAMIC_CUBEMAPS_PREPARED_CAPTURE", "1" } }, { { {}, { { "REFLECTIONS", "" } }, { { "FAKEREFLECTIONS", "" } } } } },
			{ "DynamicCubemaps/InferCubemapCS.hlsl", "cs_5_0", {}, { { {}, { { "REFLECTIONS", "" } }, { { "FAKEREFLECTIONS", "" } } } } },
			{ "DynamicCubemaps/SpecularIrradianceCS.hlsl" },
			{ "FO4/CubemapPreviewCS.hlsl", "cs_5_0", {}, { Toggle("SINGLE_CHANNEL") } },

			{ "HDRDisplay/HDROutputCS.hlsl" },
			{ "HDRDisplay/PqToScRgbCS.hlsl" },
			{ "HDRDisplay/ScalePS.hlsl", "ps_5_0" },

			{ "IBL/DiffuseIBLCS.hlsl" },
			{ "FO4/IBL/DiffuseSkyUpperIBLCS.hlsl" },

			{ "LightLimitFix/ClusterBuildingCS.hlsl" },
			{ "LightLimitFix/ClusterCullingCS.hlsl" },
			{ "FO4/LightLimitFix/ClusterCullingHiZCS.hlsl" },
			{ "FO4/LightLimitFix/LocalShadowCopyCS.hlsl" },

			{ "FO4/Scene/SharedHiZCS.hlsl", "cs_5_0", {}, {}, "CS_SharedHiZDual03" },
			{ "FO4/Scene/SharedHiZCS.hlsl", "cs_5_0", {}, {}, "CS_SharedHiZMaxOnly02" },
			{ "FO4/Scene/SharedHiZCS.hlsl", "cs_5_0", {}, {}, "CS_SharedHiZMin46" },
			{ "FO4/Scene/SharedHiZCS.hlsl", "cs_5_0", {}, {}, "CS_SharedHiZMax37" },
			{ "FO4/Scene/ClusterBuildBoundsCS.hlsl" },
			{ "FO4/Scene/ClusterCullCS.hlsl", "cs_5_0", {}, {}, "CS_CullPerspectivePhase1" },
			{ "FO4/Scene/ClusterCullCS.hlsl", "cs_5_0", {}, {}, "CS_FinalizePhase2Args" },
			{ "FO4/Scene/ClusterCullCS.hlsl", "cs_5_0", {}, {}, "CS_CullPerspectivePhase2" },
			{ "FO4/Scene/ClusterCullCS.hlsl", "cs_5_0", {}, {}, "CS_CullOrthoShadow" },
			{ "FO4/Scene/ClusterCullCS.hlsl", "cs_5_0", {}, {}, "CS_CullPerspectiveGBuffer" },
			{ "FO4/Scene/ClusterGeometryVS.hlsl", "vs_5_0", {}, { Toggle("SHADOW_PROJECTION", "1"), Toggle("MERGE_INSTANCED", "1"), Toggle("ALPHA_TEST", "1") } },
			{ "FO4/Scene/ClusterGeometryAlphaPS.hlsl", "ps_5_0" },
			{ "FO4/SceneEngine/ClusterGBuffer.hlsl", "vs_5_0", { { "FO4_PBR_PREPASS", "1" }, { "VANILLA_PBR", "1" }, { "FO4_PREPASS_VERTEX_AO", "1" }, { "CLUSTER_GBUFFER_VS", "1" } }, { Toggle("MERGE_INSTANCED", "1"), Toggle("ALPHA_TEST", "1") } },
			{ "FO4/SceneEngine/ClusterGBuffer.hlsl", "ps_5_0", { { "FO4_PBR_PREPASS", "1" }, { "VANILLA_PBR", "1" }, { "FO4_PREPASS_VERTEX_AO", "1" } }, { Toggle("ALPHA_TEST", "1"), Toggle("GLOWMAP", "1"), Toggle("GRADIENT_REMAP", "1") } },
			{ "FO4/SceneEngine/ClusterGBuffer.hlsl", "ps_5_0", { { "FO4_PBR_PREPASS", "1" }, { "VANILLA_PBR", "1" }, { "FO4_PREPASS_VERTEX_AO", "1" }, { "USE_TEX_ARRAY", "1" } }, { Toggle("ALPHA_TEST", "1") } },
			{ "FO4/SceneEngine/StaticShadowComposite.hlsl", "vs_5_0", {}, {}, "VS_FullscreenShadow" },
			{ "FO4/SceneEngine/StaticShadowComposite.hlsl", "ps_5_0", {}, {}, "PS_CompositeStaticShadow" },
			{ "FO4/SceneEngine/NaniteDagCullCS.hlsl", "cs_5_0", {}, {}, "CS_NaniteInstanceCut" },
			{ "FO4/SceneEngine/NaniteDagCullCS.hlsl", "cs_5_0", {}, {}, "CS_FinalizeClusterDispatch" },
			{ "FO4/SceneEngine/NaniteDagCullCS.hlsl", "cs_5_0", {}, {}, "CS_NaniteClusterCull" },
			{ "FO4/SceneEngine/NaniteDagCullCS.hlsl", "cs_5_0", {}, {}, "CS_NaniteShadowCull" },
			{ "FO4/SceneEngine/NaniteDagGBuffer.hlsl", "vs_5_0", { { "FO4_PBR_PREPASS", "1" }, { "VANILLA_PBR", "1" }, { "NANITE_GBUFFER_VS", "1" } } },
			{ "FO4/SceneEngine/NaniteDagGBuffer.hlsl", "ps_5_0", { { "FO4_PBR_PREPASS", "1" }, { "VANILLA_PBR", "1" } }, { Toggle("ALPHA_TEST", "1") } },
			{ "FO4/SceneEngine/NaniteDagGBuffer.hlsl", "vs_5_0", { { "FO4_PBR_PREPASS", "1" }, { "VANILLA_PBR", "1" }, { "NANITE_SHADOW_VS", "1" } } },
			{ "FO4/SceneEngine/NaniteDagGBuffer.hlsl", "ps_5_0", { { "FO4_PBR_PREPASS", "1" }, { "VANILLA_PBR", "1" }, { "NANITE_SHADOW_PS", "1" } } },
			{ "FO4/SceneEngine/NaniteDagGBuffer.hlsl", "vs_5_0", { { "FO4_PBR_PREPASS", "1" }, { "VANILLA_PBR", "1" }, { "NANITE_DEPTH_MERGE_VS", "1" } } },
			{ "FO4/SceneEngine/NaniteDagGBuffer.hlsl", "ps_5_0", { { "FO4_PBR_PREPASS", "1" }, { "VANILLA_PBR", "1" }, { "NANITE_DEPTH_SEED_PS", "1" } } },
			{ "FO4/SceneEngine/NaniteDagGBuffer.hlsl", "ps_5_0", { { "FO4_PBR_PREPASS", "1" }, { "VANILLA_PBR", "1" }, { "NANITE_DEPTH_SEED_COLOR_PS", "1" } } },
			{ "FO4/SceneEngine/NaniteDagGBuffer.hlsl", "ps_5_0", { { "FO4_PBR_PREPASS", "1" }, { "VANILLA_PBR", "1" }, { "NANITE_DEPTH_MERGE_PS", "1" } } },
			{ "FO4/SceneEngine/NaniteDagGBuffer.hlsl", "ps_5_0", { { "FO4_PBR_PREPASS", "1" }, { "VANILLA_PBR", "1" }, { "NANITE_VIS_RESOLVE_PS", "1" } } },
			{ "FO4/SceneEngine/DistantGrassCS.hlsl", "cs_5_0", {}, {}, "CS_GrassSpawnCull" },
			{ "FO4/SceneEngine/DistantGrassGBuffer.hlsl", "vs_5_0", { { "FO4_PBR_PREPASS", "1" }, { "VANILLA_PBR", "1" }, { "FO4_FOLIAGE", "1" }, { "GRASS_GBUFFER_VS", "1" } } },
			{ "FO4/SceneEngine/DistantGrassGBuffer.hlsl", "ps_5_0", { { "FO4_PBR_PREPASS", "1" }, { "VANILLA_PBR", "1" }, { "FO4_FOLIAGE", "1" }, { "GRASS_GBUFFER_PS", "1" } } },
			{ "FO4/SceneEngine/NaniteGiInjectCS.hlsl", "cs_5_0", {}, {}, "CS_NaniteGiInject" },
			{ "FO4/SceneEngine/NaniteCubemapProxy.hlsl", "vs_5_0", { { "NANITE_CUBEMAP_VS", "1" } } },
			{ "FO4/SceneEngine/NaniteCubemapProxy.hlsl", "ps_5_0", { { "NANITE_CUBEMAP_PS", "1" } }, { Toggle("ALPHA_TEST", "1") } },
			{ "FO4/SceneEngine/NaniteCubemapProxy.hlsl", "cs_5_0", { { "CS_MERGE_CUBEMAP_PROXY", "1" } }, {}, "CS_MergeCubemapProxy" },

			{ "FrameGeneration/CopyDepthForFrameGenerationCS.hlsl" },

			{ "FO4/ScreenSpaceGI/VBAO.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "CS_VBAO_DEPTH_PYRAMID", "1" } }, {}, "CS_VBAODepthPyramid" },
			{ "FO4/ScreenSpaceGI/VBAO.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "CS_VBAO_TRACE", "1" } }, {}, "CS_VBAOTrace" },
			{ "FO4/ScreenSpaceGI/VBAO.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "CS_VBAO_UPSAMPLE", "1" } }, {}, "CS_VBAOUpsample" },

			{ "FO4/SubsurfaceScattering/PrepareCS.hlsl" },
			{ "FO4/SubsurfaceScattering/ThicknessCS.hlsl" },
			{ "FO4/SubsurfaceScattering/EnvCopyCS.hlsl" },
			{ "FO4/SubsurfaceScattering/RegionPackCS.hlsl" },
			{ "FO4/SubsurfaceScattering/TransmissionBlurCS.hlsl", "cs_5_0", {}, { Toggle("HORIZONTAL") } },
			{ "FO4/SubsurfaceScattering/TransmissionCS.hlsl", "cs_5_0", {}, { Toggle("DEBUG") } },
			{ "SubsurfaceScattering/DiffuseExtractionCS.hlsl", "cs_5_0", {}, { Toggle("BURLEY") } },
			{ "FO4/SubsurfaceScattering/SeparableSSSCS.hlsl", "cs_5_0", {}, kSubsurfaceScatteringAxes },

			{ "FO4/Atmosphere/LutCS.hlsl", "cs_5_0", {}, {}, "CS_Transmittance" },
			{ "FO4/Atmosphere/LutCS.hlsl", "cs_5_0", {}, {}, "CS_MultiScattering" },
			{ "FO4/Atmosphere/LutCS.hlsl", "cs_5_0", {}, {}, "CS_SkyView" },
			{ "FO4/Atmosphere/LutCS.hlsl", "cs_5_0", {}, {}, "CS_SkyAmbient" },
			{ "FO4/Atmosphere/AerialCS.hlsl", "cs_5_0", {}, { Toggle("FO4CS_SUBSTRATE") }, "CS_AerialPerspective" },
			{ "FO4/Atmosphere/AerialCS.hlsl", "cs_5_0", {}, { Toggle("FO4CS_SUBSTRATE") }, "CS_AerialPerspectiveShafts" },
			{ "FO4/Atmosphere/SkyFogCS.hlsl", "cs_5_0", {}, {}, "CS_SkyFogCube" },
			{ "FO4/Atmosphere/CloudNoiseCS.hlsl", "cs_5_0", {}, {}, "CS_CloudWeatherMap" },
			{ "FO4/Atmosphere/CloudTraceCS.hlsl", "cs_5_0", {}, { Toggle("FO4CS_SUBSTRATE") }, "CS_CloudTrace" },
			{ "FO4/Atmosphere/CloudTraceCS.hlsl", "cs_5_0", {}, { Toggle("FO4CS_SUBSTRATE") }, "CS_CloudReproject" },
			{ "FO4/Atmosphere/CloudTraceCS.hlsl", "cs_5_0", {}, { Toggle("FO4CS_SUBSTRATE") }, "CS_CloudShadowCube" },
			{ "FO4/Atmosphere/CloudTraceCS.hlsl", "cs_5_0", {}, { Toggle("FO4CS_SUBSTRATE") }, "CS_BeerShadowMap" },
			{ "FO4/Atmosphere/CloudTraceCS.hlsl", "cs_5_0", {}, { Toggle("FO4CS_SUBSTRATE") }, "CS_CloudCube" },
			{ "FO4/Atmosphere/CloudTraceCS.hlsl", "cs_5_0", {}, { Toggle("FO4CS_SUBSTRATE") }, "CS_SheetSky" },
			{ "FO4/Atmosphere/CloudCompositePS.hlsl", "ps_5_0", { { "FO4CS_SUBSTRATE", "1" } } },
			{ "FO4/Atmosphere/LightningBolt.hlsl", "vs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "LIGHTNING_BOLT_VS", "1" } }, {}, "VS_LightningBolt" },
			{ "FO4/Atmosphere/LightningBolt.hlsl", "ps_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "LIGHTNING_BOLT_PS", "1" } }, {}, "PS_LightningBolt" },
			{ "FO4/Atmosphere/CelestialCS.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" } }, {}, "CS_CelestialLayers" },
			{ "FO4/Atmosphere/CelestialCS.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" } }, {}, "CS_CelestialSources" },
			{ "FO4/Atmosphere/FroxelCS.hlsl", "cs_5_0", {}, { Toggle("FO4CS_SUBSTRATE") }, "CS_FroxelInject" },
			{ "FO4/Atmosphere/FroxelCS.hlsl", "cs_5_0", {}, { Toggle("FO4CS_SUBSTRATE") }, "CS_FroxelIntegrate" },
			{ "FO4/PostProcessing/HistogramCS.hlsl", "cs_5_0", {}, {}, "CS_Histogram" },
			{ "FO4/PostProcessing/HistogramCS.hlsl", "cs_5_0", {}, {}, "CS_Average" },
			{ "FO4/PostProcessing/BloomCS.hlsl", "cs_5_0", {}, {}, "CS_Prefilter" },
			{ "FO4/PostProcessing/BloomCS.hlsl", "cs_5_0", {}, {}, "CS_Downsample" },
			{ "FO4/PostProcessing/BloomCS.hlsl", "cs_5_0", {}, {}, "CS_Upsample" },
			{ "PostProcessing/LocalExposure/localexposure.cs.hlsl", "cs_5_0", {}, {}, "CSSetupLogLuminance" },
			{ "PostProcessing/LocalExposure/localexposure.cs.hlsl", "cs_5_0", {}, {}, "CSDownsampleLogLuminance" },
			{ "PostProcessing/LocalExposure/localexposure.cs.hlsl", "cs_5_0", {}, {}, "CSBlurHorizontal" },
			{ "PostProcessing/LocalExposure/localexposure.cs.hlsl", "cs_5_0", {}, {}, "CSBlurVertical" },
			{ "PostProcessing/LocalExposure/localexposure.cs.hlsl", "cs_5_0", {}, {}, "CSBuildLuminanceGrid" },
			{ "FO4/PostProcessing/ExposureFusionCS.hlsl", "cs_5_0", {}, {}, "CS_FusionSetup" },
			{ "FO4/PostProcessing/ExposureFusionCS.hlsl", "cs_5_0", {}, {}, "CS_FusionDownsample" },
			{ "FO4/PostProcessing/ExposureFusionCS.hlsl", "cs_5_0", {}, {}, "CS_FusionBlendCoarse" },
			{ "FO4/PostProcessing/ExposureFusionCS.hlsl", "cs_5_0", {}, {}, "CS_FusionBlendLaplacian" },
			{ "FO4/PostProcessing/ExposureFusionCS.hlsl", "cs_5_0", {}, {}, "CS_FusionBlendFinal" },
			{ "FO4/PostProcessing/LensFlareCS.hlsl", "cs_5_0", {}, {}, "CS_FlareThreshold" },
			{ "FO4/PostProcessing/LensFlareCS.hlsl", "cs_5_0", {}, {}, "CS_FlareGhostHalo" },
			{ "FO4/PostProcessing/LensFlareCS.hlsl", "cs_5_0", {}, {}, "CS_FlareStreakPass" },
			{ "FO4/PostProcessing/LensFlareCS.hlsl", "cs_5_0", {}, {}, "CS_FlareStreakAccum" },
			{ "FO4/PostProcessing/LensFlareCS.hlsl", "cs_5_0", {}, {}, "CS_FlareCompose" },
			{ "FO4/PostProcessing/DepthOfFieldCS.hlsl", "cs_5_0", {}, {}, "CS_UpdateFocus" },
			{ "FO4/PostProcessing/DepthOfFieldCS.hlsl", "cs_5_0", {}, {}, "CS_CalculateCoC" },
			{ "FO4/PostProcessing/DepthOfFieldCS.hlsl", "cs_5_0", {}, {}, "CS_Downsample" },
			{ "FO4/PostProcessing/DepthOfFieldCS.hlsl", "cs_5_0", {}, {}, "CS_ReduceColorCoC" },
			{ "FO4/PostProcessing/DepthOfFieldCS.hlsl", "cs_5_0", {}, {}, "CS_ReduceColor" },
			{ "FO4/PostProcessing/DepthOfFieldCS.hlsl", "cs_5_0", {}, {}, "CS_CoCTileFlatten" },
			{ "FO4/PostProcessing/DepthOfFieldCS.hlsl", "cs_5_0", {}, {}, "CS_CoCTileDilateH" },
			{ "FO4/PostProcessing/DepthOfFieldCS.hlsl", "cs_5_0", {}, {}, "CS_CoCTileDilateV" },
			{ "FO4/PostProcessing/DepthOfFieldCS.hlsl", "cs_5_0", {}, { { { { "DOF_RING_COUNT", "4" } }, { { "DOF_RING_COUNT", "5" } } } }, "CS_FarGather" },
			{ "FO4/PostProcessing/DepthOfFieldCS.hlsl", "cs_5_0", {}, { { { { "DOF_RING_COUNT", "4" } }, { { "DOF_RING_COUNT", "5" } } } }, "CS_NearGather" },
			{ "FO4/PostProcessing/DepthOfFieldCS.hlsl", "cs_5_0", {}, {}, "CS_PostFilter" },
			{ "FO4/PostProcessing/DepthOfFieldCS.hlsl", "cs_5_0", {}, {}, "CS_Combiner" },
			{ "FO4/PostProcessing/MotionBlurCS.hlsl", "cs_5_0", {}, {}, "CS_TileMaxH" },
			{ "FO4/PostProcessing/MotionBlurCS.hlsl", "cs_5_0", {}, {}, "CS_TileMaxV" },
			{ "FO4/PostProcessing/MotionBlurCS.hlsl", "cs_5_0", {}, {}, "CS_NeighborMax" },
			{ "FO4/PostProcessing/MotionBlurCS.hlsl", "cs_5_0", {}, {}, "CS_MotionBlur" },
			{ "FO4/TacticalOptics/OpticsAnalyzeCS.hlsl", "cs_5_0", {}, {}, "CS_OpticsAnalyze" },
			{ "FO4/TacticalOptics/OpticsAnalyzeCS.hlsl", "cs_5_0", { { "COPY_STENCIL_CS", "1" } }, {}, "CS_CopyStencil" },
			{ "FO4/TacticalOptics/OpticsCompositePS.hlsl", "ps_5_0", {}, {}, "main" },
			{ "PostProcessing/ColorGrading/colorgrading.hlsl", "cs_5_0", {}, { { { { "TONEMAP_FUNC", "GT7ToneMapping" } }, { { "TONEMAP_FUNC", "AgxMinimal" } }, { { "TONEMAP_FUNC", "ACESTonemap" } }, { { "TONEMAP_FUNC", "FrostbiteTonemap" } }, { { "TONEMAP_FUNC", "NeutwoTonemap" } }, { { "TONEMAP_FUNC", "PsychoVTonemap" } }, { { "TONEMAP_FUNC", "HermiteSplineTonemap" } }, { { "TONEMAP_FUNC", "UchimuraFilmic" } }, { { "TONEMAP_FUNC", "LottesFilmic" } }, { { "TONEMAP_FUNC", "ReinhardExt" } }, { { "TONEMAP_FUNC", "OpenDRTTransform" } } } }, "CSLUTGen" },

			// The shader's sample count is a scaled runtime value; compile its bounds.
			{ "ScreenSpaceShadows/RaymarchCS.hlsl", "cs_5_0", { { "TERRAIN_BLENDING", "" } }, { { { { "SAMPLE_COUNT", "8" } }, { { "SAMPLE_COUNT", "480" } } } } },

			{ "FO4/PhysicalShadows/PhysicalSunShadowCS.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" } } },
			{ "FO4/PhysicalShadows/ShadowBilateralCS.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" } }, { { { { "BILATERAL_HORIZONTAL", "1" } }, { { "BILATERAL_VERTICAL", "1" } } } } },
			{ "FO4/PhysicalShadows/DebugOverlayPS.hlsl", "ps_5_0", { { "FO4CS_SUBSTRATE", "1" } } },

			{ "FO4/GlobalIllumination/GIVoxelVS.hlsl", "vs_5_0", {}, { Toggle("MERGE_INSTANCED", "1"), Toggle("ALPHA_TEST", "1"), Toggle("GI_SUN_SHADOW", "1") } },
			{ "FO4/GlobalIllumination/GIVoxelGS.hlsl", "gs_5_0", {}, { Toggle("ALPHA_TEST", "1") } },
			{ "FO4/GlobalIllumination/GIVoxelPS.hlsl", "ps_5_0", {}, { Toggle("ALPHA_TEST", "1") } },
			{ "FO4/GlobalIllumination/GISunShadowPS.hlsl", "ps_5_0", {} },
			{ "FO4/GlobalIllumination/GIVoxelMaintenanceCS.hlsl", "cs_5_0", { { "CS_CLEAR_REGION", "1" } }, {}, "CS_ClearVoxelRegion" },
			{ "FO4/GlobalIllumination/GIVoxelMaintenanceCS.hlsl", "cs_5_0", { { "CS_INJECT_TERRAIN", "1" } }, {}, "CS_InjectTerrainVoxels" },
			{ "FO4/GlobalIllumination/GIVoxelMaintenanceCS.hlsl", "cs_5_0", { { "CS_BUILD_MIP0", "1" } }, {}, "CS_BuildOccupancyMip0" },
			{ "FO4/GlobalIllumination/GIVoxelMaintenanceCS.hlsl", "cs_5_0", { { "CS_BUILD_MIP1", "1" } }, {}, "CS_BuildOccupancyMip1" },
			{ "FO4/GlobalIllumination/GIVoxelMaintenanceCS.hlsl", "cs_5_0", { { "CS_BUILD_MIP2", "1" } }, {}, "CS_BuildOccupancyMip2" },
			{ "FO4/GlobalIllumination/GIVoxelMaintenanceCS.hlsl", "cs_5_0", { { "CS_BUILD_DENSITY_MIPS", "1" } }, {}, "CS_BuildDensityMips" },
			{ "FO4/GlobalIllumination/GISurfaceInjectCS.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" } }, {}, "CS_InjectSurfaceGBuffer" },
			{ "FO4/GlobalIllumination/GISurfaceRelightCS.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" } }, {}, "CS_RelightSurfaceCache" },
			{ "FO4/GlobalIllumination/GIDDGITraceCS.hlsl", "cs_5_0", { { "CS_CLEAR_PROBES", "1" } }, {}, "CS_ClearScrolledProbes" },
			{ "FO4/GlobalIllumination/GIDDGITraceCS.hlsl", "cs_5_0", { { "CS_TRACE_PROBES", "1" } }, {}, "CS_TraceDDGIProbes" },
			{ "FO4/GlobalIllumination/GIDDGIUpdateCS.hlsl", "cs_5_0", { { "CS_UPDATE_BOUNCE", "1" } }, {}, "CS_UpdateDDGIBounce" },
			{ "FO4/GlobalIllumination/GIDDGIUpdateCS.hlsl", "cs_5_0", { { "CS_UPDATE_VISIBILITY", "1" } }, {}, "CS_UpdateDDGIVisibility" },
			{ "FO4/GlobalIllumination/GIDDGIRelocateCS.hlsl", "cs_5_0", {}, {}, "CS_RelocateAndClassifyProbes" },
			{ "FO4/GlobalIllumination/GINearFieldCS.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "CS_NF_PREPARE", "1" } }, {}, "CS_NFPrepare" },
			{ "FO4/GlobalIllumination/GINearFieldCS.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "CS_NF_TRACE", "1" } }, {}, "CS_NFTrace" },
			{ "FO4/GlobalIllumination/GINearFieldCS.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "CS_NF_TEMPORAL", "1" } }, {}, "CS_NFTemporal" },
			{ "FO4/GlobalIllumination/GINearFieldCS.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "CS_NF_BILATERAL", "1" } }, {}, "CS_NFBilateral" },
			{ "FO4/GlobalIllumination/GIVoxelDebugPS.hlsl", "ps_5_0", { { "FO4CS_SUBSTRATE", "1" } } },
			{ "FO4/Foliage/FoliageBendFieldCS.hlsl", "cs_5_0", {}, {}, "main" },
			{ "FO4/Foliage/FoliageWindFieldCS.hlsl", "cs_5_0", {}, {}, "main" },

			{ "FO4/ScreenSpaceReflections/HiZBuildCS.hlsl", "cs_5_0", {}, {}, "CS_HiZBuild03" },
			{ "FO4/ScreenSpaceReflections/HiZBuildCS.hlsl", "cs_5_0", {}, {}, "CS_HiZBuild46" },
			{ "FO4/ScreenSpaceReflections/SceneColorPyramidCS.hlsl", "cs_5_0", {}, {}, "CS_ColorMip03" },
			{ "FO4/ScreenSpaceReflections/SceneColorPyramidCS.hlsl", "cs_5_0", {}, {}, "CS_ColorMip45" },
			{ "FO4/ScreenSpaceReflections/SceneColorPyramidCS.hlsl", "cs_5_0", { { "PYRAMID_KEEP_ENERGY", "1" } }, {}, "CS_ColorMip03" },
			{ "FO4/ScreenSpaceReflections/SceneColorPyramidCS.hlsl", "cs_5_0", { { "PYRAMID_KEEP_ENERGY", "1" } }, {}, "CS_ColorMip45" },
			{ "FO4/ScreenSpaceReflections/TraceCS.hlsl" },
			{ "FO4/ScreenSpaceReflections/TemporalResolveCS.hlsl" },
			{ "FO4/ScreenSpaceReflections/SpatialDenoiseCS.hlsl" },
			{ "FO4/ScreenSpaceReflections/SpatialDenoiseCS.hlsl", "cs_5_0", {}, {}, "CS_Step1LDS" },
			{ "FO4/ScreenSpaceReflections/WaterTraceCS.hlsl", "cs_5_0", {}, {}, "CS_WaterTrace" },
			{ "FO4/ScreenSpaceReflections/WaterTraceCS.hlsl", "cs_5_0", {}, {}, "CS_WaterDenoise" },
			{ "FO4/ScreenSpaceReflections/DebugCS.hlsl" },

			{ "Skylighting/UpdateProbesCS.hlsl", "cs_5_0", { { "SKYLIGHTING_SUN_CASCADES", cs::engine::kSunCascadesDefine } } },
			{ "FO4/Skylighting/DebugCS.hlsl", "cs_5_0", {}, { Toggle("SKYLIGHTING_UP_VISIBILITY", "1") } },

			{ "TerrainShadows/ShadowUpdate.cs.hlsl" },
			{ "TerrainShadows/ShadowStatistics.cs.hlsl" },

			{ "FO4/Upscaling/EncodeTexturesCS.hlsl", "cs_5_0", { { "DEPTH_OUTPUT", "1" } }, { { {}, { { "DLSS", "" } }, { { "FSR", "" } } } } },
			{ "FO4/Upscaling/ReactiveMaskCS.hlsl" },
			{ "FO4/Upscaling/SanitizeColorCS.hlsl" },
			{ "FO4/Upscaling/DepthRefractionUpscalePS.hlsl", "ps_5_0", {} },
			{ "FO4/Upscaling/ChainInputsUpscalePS.hlsl", "ps_5_0" },
			{ "FO4/Upscaling/AboveWaterStencilUpscalePS.hlsl", "ps_5_0" },
			{ "ZPrePass.hlsl", "ps_5_0", { { "ALPHA_TEST", "" } } },
			{ "FO4/Upscaling/UpscaleVS.hlsl", "vs_5_0" },
			{ "Upscaling/SpatialFallbackPS.hlsl", "ps_5_0" },
			{ "FO4/Upscaling/ScRGBConvertPS.hlsl", "ps_5_0", {}, { Toggle("TO_SCRGB", "1") } },
			{ "Upscaling/OverrideDepthCS.hlsl" },
			{ "Upscaling/OverrideLinearDepthCS.hlsl" },
			{ "Upscaling/RCAS/RCAS.hlsl", "cs_5_1" },

			{ "FO4/FullscreenVS.hlsl", "vs_5_0" },
			{ "FO4/DX12/ChannelInputPackCS.hlsl", "cs_5_0" },
			{ "FO4/DX12/GeometryPackD3D11CS.hlsl", "cs_5_0", {}, {}, "CS_PackPosNormal" },
			{ "FO4/DX12/GeometryPackD3D11CS.hlsl", "cs_5_0", {}, {}, "CS_PackUVs" },
			{ "FO4/DX12/GeometryPackD3D11CS.hlsl", "cs_5_0", {}, {}, "CS_PackIndices" },
			{ "FO4/DX12/GeometryPackD3D11CS.hlsl", "cs_5_0", {}, {}, "CS_PackSkinWeights" },
			{ "FO4/DX12/GeometryPackD3D11CS.hlsl", "cs_5_0", {}, {}, "CS_SampleMaterialThumb" },
			{ "FO4/DX12/GeometryPackD3D11CS.hlsl", "cs_5_0", {}, {}, "CS_BlitDebugOverlay" },
			{ "FO4/DX12/RtDebugBlitD3D11CS.hlsl", "cs_5_0" },
			{ "ZPrePass.hlsl", "vs_5_0", { { "OFFSET_DEPTH", "" } } },
			{ "FO4/OccluderBatchVS.hlsl", "vs_5_0", {}, { Toggle("MERGE_INSTANCED"), Toggle("ALPHA_TEST") } },
			{ "FO4/OccluderBatchAlphaPS.hlsl", "ps_5_0" },
			{ "FO4/OccluderBatchCompareCS.hlsl" },
			{ "FO4/OccluderCullCS.hlsl" },

			{ "FO4/WaterEffects/Debug.hlsl", "ps_5_0", {}, { Toggle("WATER_SUBMERSION_DEBUG", "1") } },
			{ "FO4/WaterEffects/WaterWaveCS.hlsl", "cs_5_0", {}, {}, "CS_InitSpectrum" },
			{ "FO4/WaterEffects/WaterWaveCS.hlsl", "cs_5_0", {}, {}, "CS_UpdateSpectrum" },
			{ "FO4/WaterEffects/WaterWaveCS.hlsl", "cs_5_0", {}, {}, "CS_IFFT_Horizontal" },
			{ "FO4/WaterEffects/WaterWaveCS.hlsl", "cs_5_0", {}, {}, "CS_IFFT_Vertical" },
			{ "FO4/WaterEffects/WaterWaveCS.hlsl", "cs_5_0", {}, {}, "CS_Assemble" },
			{ "FO4/WaterEffects/WaterWaveCS.hlsl", "cs_5_0", {}, {}, "CS_UpdateFoam" },
			{ "FO4/WaterEffects/WaterHydroCS.hlsl", "cs_5_0", { { "CS_HYDRO_SEED", "1" } }, {}, "main" },
			{ "FO4/WaterEffects/WaterHydroCS.hlsl", "cs_5_0", { { "CS_HYDRO_JFA", "1" } }, {}, "main" },
			{ "FO4/WaterEffects/WaterHydroCS.hlsl", "cs_5_0", { { "CS_HYDRO_DIST_FETCH", "1" } }, {}, "main" },
			{ "FO4/WaterEffects/WaterHydroCS.hlsl", "cs_5_0", { { "CS_HYDRO_NORMAL_PACK", "1" } }, {}, "main" },
			{ "FO4/WaterEffects/WaterHydroCS.hlsl", "cs_5_0", { { "CS_HYDRO_MG_INIT", "1" } }, {}, "main" },
			{ "FO4/WaterEffects/WaterHydroCS.hlsl", "cs_5_0", { { "CS_HYDRO_MG_RESTRICT_COEFF", "1" } }, {}, "main" },
			{ "FO4/WaterEffects/WaterHydroCS.hlsl", "cs_5_0", { { "CS_HYDRO_MG_SMOOTH", "1" } }, {}, "main" },
			{ "FO4/WaterEffects/WaterHydroCS.hlsl", "cs_5_0", { { "CS_HYDRO_MG_RESIDUAL_RESTRICT", "1" } }, {}, "main" },
			{ "FO4/WaterEffects/WaterHydroCS.hlsl", "cs_5_0", { { "CS_HYDRO_MG_PROLONGATE", "1" } }, {}, "main" },
			{ "FO4/WaterEffects/WaterHydroCS.hlsl", "cs_5_0", { { "CS_HYDRO_FLOW_INIT", "1" } }, {}, "main" },
			{ "FO4/WaterEffects/WaterHydroCS.hlsl", "cs_5_0", { { "CS_HYDRO_FLOW_SMOOTH", "1" } }, {}, "main" },
			{ "FO4/WaterEffects/WaterHydroCS.hlsl", "cs_5_0", { { "CS_HYDRO_FOAM_ADVECT", "1" } }, {}, "main" },
			{ "FO4/WaterEffects/WaterRipplesCS.hlsl", "cs_5_0", {}, {}, "CS_RippleStep" },
			{ "FO4/WaterEffects/WaterRipplesCS.hlsl", "cs_5_0", {}, {}, "CS_RippleResolve" },
			{ "FO4/WaterEffects/WaterSplashes.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "WATER_SPLASH_CLEAR_CS", "1" } }, {}, "CS_ClearSplashes" },
			{ "FO4/WaterEffects/WaterSplashes.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "WATER_SPLASH_SURFACE_CS", "1" } }, {}, "CS_EmitSurfaceSplashes" },
			{ "FO4/WaterEffects/WaterSplashes.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "WATER_SPLASH_ACTOR_CS", "1" } }, {}, "CS_EmitActorSplashes" },
			{ "FO4/WaterEffects/WaterSplashes.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "WATER_SPLASH_SIM_CS", "1" } }, {}, "CS_SimulateSplashes" },
			{ "FO4/WaterEffects/WaterSplashes.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "WATER_SPLASH_ARGS_CS", "1" } }, {}, "CS_FinalizeSplashArgs" },
			{ "FO4/WaterEffects/WaterSplashes.hlsl", "vs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "WATER_SPLASH_VS", "1" } }, {}, "VS_WaterSplash" },
			{ "FO4/WaterEffects/WaterSplashes.hlsl", "ps_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "WATER_SPLASH_PS", "1" } }, {}, "PS_WaterSplash" },
			{ "Water.hlsl", "vs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "WATER", "1" }, { "WATER_EFFECTS", "1" }, { "VSHADER", "1" }, { "BSWATER_VERTEX_SHADER", "1" }, { "BSWATER_SUBPATCH_INSTANCING", "1" } }, { Toggle("STENCIL", "1"), Toggle("OG", "1") }, "main" },
			{ "Water.hlsl", "hs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "WATER", "1" }, { "WATER_EFFECTS", "1" }, { "HSHADER", "1" }, { "BSWATER_HULL_SHADER", "1" } }, { Toggle("STENCIL", "1"), Toggle("OG", "1"), { {}, { { "BSWATER_SUBPATCH_INSTANCING", "1" }, { "SUBPATCH_ID_OFFSET", "0" } }, { { "BSWATER_SUBPATCH_INSTANCING", "1" }, { "SUBPATCH_ID_OFFSET", "1" } } } }, "HS_Main" },
			{ "Water.hlsl", "ds_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "WATER", "1" }, { "WATER_EFFECTS", "1" }, { "DSHADER", "1" }, { "BSWATER_DOMAIN_SHADER", "1" } }, { Toggle("STENCIL", "1"), Toggle("OG", "1") }, "DS_Main" },
			{ "FO4/WetnessEffects/RainStreaks.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_BACKLIGHT_CS", "1" } }, {}, "CS_SceneBacklight" },
			{ "FO4/WetnessEffects/RainStreaks.hlsl", "vs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_STREAK_VS", "1" } }, {}, "VS_RainStreak" },
			{ "FO4/WetnessEffects/RainStreaks.hlsl", "ps_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_STREAK_PS", "1" } }, {}, "PS_RainStreak" },
			{ "FO4/WetnessEffects/RainSplashes.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_BUILD_CS", "1" } }, {}, "CS_BuildSplashes" },
			{ "FO4/WetnessEffects/RainSplashes.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_ARGS_CS", "1" } }, {}, "CS_FinalizeSplashArgs" },
			{ "FO4/WetnessEffects/RainSplashes.hlsl", "cs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_STENCIL_CS", "1" } }, {}, "CS_CopyPrepassStencil" },
			{ "FO4/WetnessEffects/RainSplashes.hlsl", "vs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_VS", "1" } }, {}, "VS_RainSplash" },
			{ "FO4/WetnessEffects/RainSplashes.hlsl", "ps_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_PS", "1" } }, {}, "PS_RainSplash" },
			{ "FO4/WetnessEffects/RainCurtains.hlsl", "vs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_CURTAIN_VS", "1" } }, {}, "VS_RainCurtain" },
			{ "FO4/WetnessEffects/RainCurtains.hlsl", "ps_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_CURTAIN_PS", "1" } }, {}, "PS_RainCurtain" },
			{ "FO4/WetnessEffects/SurfaceWetness.hlsl", "vs_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "SURFACE_WETNESS_VS", "1" } }, {}, "VS_SurfaceWetness" },
			{ "FO4/WetnessEffects/SurfaceWetness.hlsl", "ps_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "SURFACE_WETNESS_PS", "1" } }, {}, "PS_SurfaceWetness" },
			{ "FO4/WetnessEffects/SurfaceWetness.hlsl", "ps_5_0", { { "FO4CS_SUBSTRATE", "1" }, { "SURFACE_WETNESS_PUDDLES_PS", "1" } }, {}, "PS_SurfaceWetnessPuddles" }
		};
		return shaders;
	}

	struct Job
	{
		const Shader* shader;
		Defines defines;
	};

	std::vector<Job> Expand(const std::vector<Shader>& a_shaders)
	{
		std::vector<Job> jobs;
		for (const auto& shader : a_shaders) {
			std::vector<Defines> variants{ shader.fixed };
			for (const auto& axis : shader.axes) {
				std::vector<Defines> next;
				for (const auto& variant : variants) {
					for (const auto& choice : axis) {
						auto combined = variant;
						combined.insert(combined.end(), choice.begin(), choice.end());
						next.push_back(std::move(combined));
					}
				}
				variants = std::move(next);
			}
			for (auto& defines : variants)
				jobs.push_back({ &shader, std::move(defines) });
		}
		return jobs;
	}

	std::string Key(std::string a_path)
	{
		std::ranges::transform(a_path, a_path.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return a_path;
	}

	// Root-level files are injection targets owned by StockShaderIdentityTests.
	// SM6.6 D3D12 shaders under */DX12/*.hlsl are compiled offline by DXC into sibling .dxil containers.
	bool HasValidOfflineDxil(const fs::path& a_hlslPath)
	{
		auto dxilPath = a_hlslPath;
		dxilPath.replace_extension(".dxil");
		std::ifstream in(dxilPath, std::ios::binary);
		if (!in.is_open())
			return false;
		char magic[4]{};
		in.read(magic, 4);
		return in.gcount() == 4 && magic[0] == 'D' && magic[1] == 'X' && magic[2] == 'B' && magic[3] == 'C';
	}

	std::vector<std::string> UncoveredSources(const fs::path& a_root)
	{
		std::set<std::string> listed;
		for (const auto& shader : Shaders())
			listed.insert(Key(shader.file));

		std::vector<std::string> uncovered;
		for (const auto& entry : fs::recursive_directory_iterator(a_root)) {
			if (!entry.is_regular_file() || entry.path().extension() != ".hlsl")
				continue;
			const auto relative = entry.path().lexically_relative(a_root);
			if (!relative.has_parent_path() || *relative.begin() == "Common")
				continue;
			if (std::ranges::any_of(kCoveredElsewhere, [&](std::string_view a_prefix) { return relative.generic_string().starts_with(a_prefix); }))
				continue;
			const auto relKey = Key(relative.generic_string());
			if (!listed.contains(relKey)) {
				if ((relKey.find("/dx12/") != std::string::npos || relKey.starts_with("dx12/")) &&
					HasValidOfflineDxil(entry.path())) {
					continue;
				}
				uncovered.push_back(relative.generic_string());
			}
		}
		return uncovered;
	}

	std::string Describe(const Job& a_job)
	{
		auto text = std::string(a_job.shader->file) + " " + a_job.shader->profile + " " + a_job.shader->entry;
		for (const auto& [name, value] : a_job.defines)
			text += std::string(" ") + name + "=" + value;
		return text;
	}

	std::string Compile(const Job& a_job, const fs::path& a_root, std::string& a_digest)
	{
		std::string error;
		const auto path = a_root / a_job.shader->file;
		if (const auto blob = cs::shader_test::CompileToBlob(path, a_job.defines, a_job.shader->profile, &error, a_root, a_job.shader->entry)) {
			a_digest = cs::shader_test::CodeDigest(blob->GetBufferPointer(), blob->GetBufferSize());
			// Every variant's disassembly, named after the variant (FO4CS_SHADER_TEST_DISASM).
			if (const auto folder = cs::shader_test::DisassemblyRoot()) {
				auto name = Describe(a_job);
				std::ranges::replace_if(name, [](unsigned char c) { return !std::isalnum(c) && c != '.' && c != '_' && c != '='; }, '_');
				cs::shader_test::WriteDisassembly(*folder / (name + ".asm"), blob->GetBufferPointer(), blob->GetBufferSize());
			}
			return {};
		}
		return error.substr(0, error.find('\n'));
	}
}

int main(int a_argc, char** a_argv)
{
	if (a_argc != 2) {
		std::fprintf(stderr, "Usage: RuntimeShaderTests <shader-root>\n");
		return 1;
	}
	const fs::path root(a_argv[1]);

	const auto uncovered = UncoveredSources(root);
	for (const auto& file : uncovered)
		std::printf("not listed in RuntimeShaderTests.cpp: %s\n", file.c_str());

	const auto jobs = Expand(Shaders());
	std::vector<std::string> failures(jobs.size()), digests(jobs.size());
	const auto start = std::chrono::steady_clock::now();
	ParallelFor(jobs.size(), [&](std::size_t index) { failures[index] = Compile(jobs[index], root, digests[index]); });
	const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

	std::size_t failed = 0;
	for (std::size_t i = 0; i < jobs.size(); ++i) {
		if (failures[i].empty())
			continue;
		++failed;
		std::printf("%s: %s\n", Describe(jobs[i]).c_str(), failures[i].c_str());
	}
	if (const auto folder = cs::shader_test::DigestRoot()) {
		fs::create_directories(*folder);
		std::ofstream file(*folder / "runtime-shaders.tsv");
		for (std::size_t i = 0; i < jobs.size(); ++i)
			file << Describe(jobs[i]) << '\t' << (failures[i].empty() ? digests[i] : "failed") << '\n';
	}
	cs::shader_test::ReportCache();
	std::printf("Runtime shaders: %zu passed, %zu failed, %zu uncovered; %.3fs wall time (%u threads)\n",
		jobs.size() - failed, failed, uncovered.size(), seconds, ParallelThreadCount());
	return failed == 0 && uncovered.empty() ? 0 : 1;
}
