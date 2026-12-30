#pragma once

#include "Settings/SettingsSchema.h"

namespace cs::features::scene_engine
{
	struct Settings
	{
		// Phase G1: Core GPU-driven static scene passes & shared Hi-Z.
		// Fixes exporter-dirty BSXFlags::kAnimated/kArticulated false positives on controllerless kSTAT/kSCOL meshes.
		bool FixStaticClassification = true;
		// Full-engine shared dual-semantic Hi-Z pyramid (MinDepth reused by SSR, MaxDepth for culling & LLF).
		bool SharedHiZ = true;
		// Replaces CPU static world Z-prepass draws with GPU-driven 64-triangle cluster Z-prepass.
		bool GpuZPrepass = true;
		// Uses previous-frame SharedHiZ MaxDepth + mid-frame disocclusion re-test inside GPU Z-prepass.
		bool TwoPhaseHiZ = true;
		// Replaces CPU static 3-cascade sun shadow draws with GPU-driven 64-triangle cluster cascades.
		bool GpuSunShadows = true;
		// Phase G2s: World-stable static-layer sun shadow cache for Cascades 1 & 2 (dynamic actors stay 100% live).
		bool StaticSunShadowCache = true;
		// Uses SharedHiZ MaxDepth Mip 5 to reject wall-occluded local lights and depth slices in LightLimitFix.
		bool LlfHiZLightCull = true;
		// Far cascade (C1/C2) sub-texel minimum cluster diameter in shadow texels (0 disables sub-texel cull).
		float SubTexelShadowThreshold = 0.75f;

		// Phase G2-Render: Quasi-Bindless Unified PBR G-Buffer batching.
		// Replaces static world DFPrepass CPU draw calls with GPU-driven Unified PBR G-Buffer clusters.
		bool GpuGBuffer = true;
		// Optional DXGI-monitored L2 Texture2DArray hot-pool (auto-disabled on <= 8 GB GPUs; 0-copy L1 fallback).
		bool TextureArrayHotPool = true;
		// Strict hard VRAM budget cap (MiB) for L2 Texture2DArray hot-pool (0..512 MiB).
		std::int32_t TextureArrayBudgetMiB = 256;
		// Explicitly disables exterior engine .uvd Previs pre-culling at runtime so two-phase SharedHiZ & front-end root pruning drive visibility (interiors keep native Room/Portal occlusion).
		bool BypassVanillaPrecombine = true;
		// Phase G5-1/G5-3: Prunes 100% GPU-covered rigid static subtrees inside DrawWorld::BuildSceneLists -> BSCullingGroup::Add
		// plus zero-stall async software Hi-Z occlusion in BSCullingGroup::ProcessNodeCuller.
		bool FrontEndScenePruning = true;

		// Phase G2a/G2b: Havok hknp batching, runtime static physics compounding & dynamic actor/ragdoll throttle.
		// Uses bhkWorld::m_additionMode (kAddBodyInNextStep) around recursive cell/3D attachment spikes.
		bool HavokBatchOptimize = true;
		// Phase G2b: Merges uncombined static cell bodies into runtime hknpStaticCompoundShape + KeyMask (for Precombine OFF).
		bool StaticPhysicsCompound = true;
		// Puts dynamic clutter physics in the outer ring of 16 exterior cells to sleep when far from player/NPCs.
		bool OuterCellLazyPhysics = true;
		// Puts distant dead ragdolls to sleep and throttles distant behind-camera non-combat NPC far shadow passes.
		bool DynamicVisibilityThrottle = true;

		// Phase G3a: Distant Nanite Cluster DAG (.snan), distant sun shadows & parent-world skyline (DiamondCity/Goodneighbor).
		bool DistantNanite = true;
		// Phase D3-A: Optional D3D12 SM6.6 64-bit Visibility Buffer software rasterizer + wave-compacted culling (default OFF -> 0 ms / 0 MiB).
		bool DistantNaniteD3D12 = false;
		// Casts distant Nanite skyscraper/landmark sun shadows into Cascades 1 & 2 (cached automatically by StaticSunShadowCache).
		bool DistantNaniteShadows = true;
		// Automatically launches CWMeshBaker.exe --incremental in background when world .snan cache is absent.
		bool DistantNaniteAutoBake = false;
		// Screen-space projected geometric error threshold in pixels (lower = finer distant clusters).
		float DistantNanitePixelError = 1.5f;
		// Hard GPU VRAM budget cap (MiB) for resident .snan geometry & Texture2DArray assets.
		std::int32_t DistantNaniteVramBudgetMiB = 256;

		// Phase G3b: Infinite GPU Distant Grass (.sgrs) + GI 360-degree geometry/albedo feedback + DynamicCubemaps proxy.
		bool DistantGrass = true;
		// Maximum GPU distant grass render distance in meters (seamlessly extends past vanilla grass fade).
		float DistantGrassMaxDistanceM = 280.0f;
		// Relative density multiplier for distant GPU grass tufts.
		float DistantGrassDensity = 1.0f;
		// Feeds .snan 360-degree coarse occupancy, unseen surface albedo & distant sun shadows into GlobalIllumination.
		bool DistantGiFeedback = true;
		// Renders a 128x128x6 coarse .snan skyline proxy into out-of-frustum DynamicCubemaps texels.
		bool DistantCubemapProxy = true;

		// Phase V2: Dynamic DXGI VRAM budget governor for Fallout 4's native BSTextureStreamer.
		// Keeps vanilla streaming upgrades inside live DXGI Budget alongside CS/DXR/DLSS without blurring near textures.
		bool DynamicVramGovernor = true;

		// Phase D1: D3D12 SharedGeometryRing + 5-Layer DXR 1.1 BLAS/TLAS scene synchronization (default OFF -> 0.000 ms / 0 MiB).
		bool DxrSceneSync = false;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "FixStaticClassification", "Fix static BSX classification", &Settings::FixStaticClassification }
				.Help("Promotes controllerless static architecture (STAT/SCOL) with dirty BSX animated flags into GPU static batching."),
			settings::Field{ "SharedHiZ", "Shared dual-semantic Hi-Z", &Settings::SharedHiZ }
				.Help("Builds one shared MinDepth/MaxDepth Hi-Z pyramid reused by SSR, two-phase GPU culling, and LightLimitFix."),
			settings::Field{ "GpuZPrepass", "GPU-driven Z-prepass", &Settings::GpuZPrepass }
				.Help("Replaces static opaque world Z-prepass CPU draw calls with zero-copy 64-triangle GPU clusters."),
			settings::Field{ "TwoPhaseHiZ", "Two-phase Hi-Z occlusion culling", &Settings::TwoPhaseHiZ }
				.Help("Tests static clusters against previous-frame Hi-Z and re-tests disoccluded candidates mid-frame for zero pop-in."),
			settings::Field{ "GpuSunShadows", "GPU-driven sun shadow cascades", &Settings::GpuSunShadows }
				.Help("Replaces static CPU draw calls across all three directional sun shadow cascades with GPU cluster indirect draws."),
			settings::Field{ "StaticSunShadowCache", "Static-layer sun shadow cache (C1/C2)", &Settings::StaticSunShadowCache }
				.Help("Caches static architecture in sun cascades 1 and 2 and merges via DepthFunc=LESS over live dynamic shadows (zero dynamic ghosting, instant workshop/cell invalidation)."),
			settings::Field{ "LlfHiZLightCull", "Hi-Z local light occlusion culling", &Settings::LlfHiZLightCull }
				.Help("Rejects local lights and cluster depth slices hidden behind opaque walls using SharedHiZ Mip 5."),
			settings::Field{ "SubTexelShadowThreshold", "Far shadow sub-texel threshold", &Settings::SubTexelShadowThreshold, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.0f, 2.0f } }
				.Help("Drops clusters smaller than this diameter in shadow texels on distant cascades 1 and 2 (0 disables; 0.75 is zero-loss)."),
			settings::Field{ "GpuGBuffer", "GPU-driven Unified PBR G-Buffer", &Settings::GpuGBuffer }
				.Help("Replaces static world DFPrepass CPU draw calls with GPU-driven Unified PBR G-Buffer batching (L0/L1/L2 + POM)."),
			settings::Field{ "TextureArrayHotPool", "L2 Texture2DArray hot-pool", &Settings::TextureArrayHotPool }
				.Help("Packs frequently reused static textures into DXGI-monitored Texture2DArray pools to minimize G-Buffer draw calls (auto-disabled on <= 8 GB GPUs)."),
			settings::Field{ "TextureArrayBudgetMiB", "Texture2DArray VRAM budget", &Settings::TextureArrayBudgetMiB, settings::Range{ 0, 512 }, settings::Range{ 0, 512 } }
				.Help("Hard VRAM cap in MiB for the L2 Texture2DArray hot-pool (0 forces pure zero-copy L1 bucketing)."),
			settings::Field{ "BypassVanillaPrecombine", "Bypass vanilla Previs culling", &Settings::BypassVanillaPrecombine }
				.Help("Disables vanilla .uvd Previs pre-culling at runtime so GPU two-phase SharedHiZ drives visibility even in broken-previs areas."),
			settings::Field{ "FrontEndScenePruning", "Front-end CPU scene-graph pruning", &Settings::FrontEndScenePruning }
				.Help("Skips 100% GPU-covered rigid static nodes directly inside DrawWorld::BuildSceneLists before BSCullingGroup, CullingJob, and 3x sun-shadow cascade traversal (auto-yields in Workshop and near active spotlights)."),
			settings::Field{ "HavokBatchOptimize", "Havok deferred batch insertion", &Settings::HavokBatchOptimize }
				.Help("Batches recursive cell/3D Havok physics insertions per step via bhkWorld::m_additionMode to reduce cell-crossing stutters."),
			settings::Field{ "StaticPhysicsCompound", "Runtime static physics compounding", &Settings::StaticPhysicsCompound }
				.Help("Merges uncombined static cell bodies into runtime hknpStaticCompoundShape + KeyMask compounds (cuts Precombine OFF broadphase bodies while preserving 1-bit instant workshop edits and exact raycast picks)."),
			settings::Field{ "OuterCellLazyPhysics", "Outer-ring lazy clutter physics", &Settings::OuterCellLazyPhysics }
				.Help("Sleeps dynamic clutter physics in the outer 16 exterior cells whenever far from the player and active High-Process NPCs."),
			settings::Field{ "DynamicVisibilityThrottle", "Distant NPC & ragdoll throttle", &Settings::DynamicVisibilityThrottle }
				.Help("Sleeps distant dead ragdolls and skips far sun-shadow passes for distant (>60 m) non-combat NPCs strictly behind the camera."),
			settings::Field{ "DistantNanite", "Distant Nanite Cluster DAG (.snan)", &Settings::DistantNanite }
				.Help("Replaces vanilla .bto/.btt object & tree LODs with GPU-driven 64-triangle Cluster DAGs written directly into Unified PBR G-Buffer (keeps terrain heightfield & water intact, supports DiamondCity/Goodneighbor skylines)."),
			settings::Field{ "DistantNaniteD3D12", "D3D12 SM6.6 Visibility Buffer rasterizer", &Settings::DistantNaniteD3D12 }
				.Help("Offloads Distant Nanite culling and micro-triangle / alpha-test foliage rasterization to D3D12 SM6.6 Wave-Compacted Culling + 64-bit atomic Visibility Buffer with software Early-Z and single-pass deferred G-Buffer resolve (default OFF; 0 ms / 0 MiB when disabled)."),
			settings::Field{ "DistantNaniteShadows", "Distant Nanite sun shadows (C1/C2)", &Settings::DistantNaniteShadows }
				.Help("Renders distant Nanite landmarks and buildings into sun shadow Cascades 1 & 2 (cached cleanly with StaticSunShadowCache)."),
			settings::Field{ "DistantNaniteAutoBake", "Auto-bake missing .snan cache", &Settings::DistantNaniteAutoBake }
				.Help("Launches CWMeshBaker.exe --incremental in the background when the active worldspace lacks a .snan cache in Data\\F4SE\\Plugins\\CommonwealthShaders\\NaniteCache."),
			settings::Field{ "DistantNanitePixelError", "Distant Nanite pixel error", &Settings::DistantNanitePixelError, settings::Range{ 0.5f, 6.0f }, settings::Range{ 0.5f, 6.0f } }
				.Help("Screen-space projected geometric error threshold in pixels for monotonic Cluster DAG LOD cuts (lower = higher detail)."),
			settings::Field{ "DistantNaniteVramBudgetMiB", "Distant Nanite VRAM budget", &Settings::DistantNaniteVramBudgetMiB, settings::Range{ 64, 512 }, settings::Range{ 64, 512 } }
				.Help("Hard GPU VRAM cap in MiB for the resident distant Nanite Cluster DAG and 256x256 Texture2DArray mip chains."),
			settings::Field{ "DistantGrass", "Infinite GPU distant grass (.sgrs)", &Settings::DistantGrass }
				.Help("Extends real load-order grass species beyond vanilla fade distance (45 m to 350+ m) using GPU concentric ring culling, live 5x5 + world LAND heights, and Unified PBR foliage lighting."),
			settings::Field{ "DistantGrassMaxDistanceM", "Distant grass max distance", &Settings::DistantGrassMaxDistanceM, settings::Range{ 100.0f, 450.0f }, settings::Range{ 100.0f, 450.0f } }
				.Help("Maximum render distance in meters for GPU-driven distant grass meadows."),
			settings::Field{ "DistantGrassDensity", "Distant grass density", &Settings::DistantGrassDensity, settings::Range{ 0.25f, 2.0f }, settings::Range{ 0.25f, 2.0f } }
				.Help("Relative density multiplier for GPU-driven distant grass tufts."),
			settings::Field{ "DistantGiFeedback", "GI 360-degree distant geometry & albedo", &Settings::DistantGiFeedback }
				.Help("Feeds event-driven 360-degree .snan occupancy, unseen wall albedo, and macro skyline sun shadows into GlobalIllumination (0.00 ms steady state)."),
			settings::Field{ "DistantCubemapProxy", "DynamicCubemaps 360-degree skyline proxy", &Settings::DistantCubemapProxy }
				.Help("Renders a 128x128x6 coarse .snan distant skyline proxy into out-of-frustum DynamicCubemaps directions so water and glass reflect skyscrapers behind the camera."),
			settings::Field{ "DynamicVramGovernor", "Dynamic vanilla VRAM budget governor", &Settings::DynamicVramGovernor }
				.Help("Dynamically aligns Fallout 4's native BSTextureStreamer upgrade cap with live DXGI VRAM budget (cooperating strictly downward with upscalers and preserving near-field texture sharpness)."),
			settings::Field{ "DxrSceneSync", "DXR 1.1 layered ray-tracing scene", &Settings::DxrSceneSync }
				.Help("Synchronizes static world geometry, alpha-test foliage, moving doors, nearby dynamic actors, and distant .snan skylines into the D3D12 DXR 1.1 BLAS/TLAS acceleration structure (default OFF; 0 ms / 0 MiB when disabled).") }
	};
}
