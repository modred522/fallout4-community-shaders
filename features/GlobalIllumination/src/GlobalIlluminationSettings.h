#pragma once

#include "Settings/SettingsSchema.h"

#include <cstdint>

namespace cs::features::global_illumination
{
	struct Settings
	{
		// Phase 1: World-space 4-cascade 128^3 hierarchical 64-bit voxel brickmap settings.
		// All distances are defined in physical meters (1 m = 70 FO4 units).
		bool IncludeFoliage = true;
		bool IncludeExtraStatic = true;
		bool InjectTerrainHeight = true;
		// Estimated per-frame dirty region budget (tuned in Phase 1 live profiling to eliminate cell-attach spikes).
		std::int32_t MaxDirtyRegionsPerFrame = 8;

		// Phase 2: 2048^2 event-driven GI Sun Ortho Shadow Map + 6-face Anisotropic Surface Cache.
		bool EnableSurfaceCache = true;
		// Sun rotation threshold (degrees) triggering an ortho shadow map refresh (0.5 deg -> ~2 min game time).
		float SunShadowAngleThresholdDeg = 0.5f;
		// Camera displacement threshold (meters) triggering a texel-snapped ortho shadow map refresh.
		float SunShadowMoveThresholdM = 8.0f;

		// Phase 3: 3-cascade 24x24x10 toroidal DDGI probes (Majercik et al., JCGT 2019 & 2021).
		bool EnableDDGI = true;
		// Interior Overhaul Phase 2: opt-in interior voxelization (0.15 m C0) + DDGI (0.85 m C0) + Near-Field (0.08-1.8 m).
		// Reuses 100% of the outdoor GPU buffers (+0 MB VRAM); kept OFF by default until final sign-off.
		bool EnableInteriorGI = false;
		// Interior Overhaul Phase 4: decouple flat vanilla interior DALC into a Bent-Normal-modulated ambient floor
		// while interior real-time GI is active; kept OFF by default until Phase 4+5 sign-off.
		bool DecoupleInteriorAmbient = false;
		// Estimate (Choice A cinematic high-contrast interior mood): share of level-authored directional ambient kept
		// as playable corner/mood floor (0.22) so real DDGI + Near-Field bounce & synced windows dominate indirect light.
		float InteriorAmbientFloor = 0.22f;
		// Phase 3.5: Decouple 0-bounce Sky ambient from real DDGI bounce (UE 5.6 SkyLight bLowerHemisphereIsBlack = true).
		// Removes baked uniform ground bounce (DALC -Z) and underground SkyIBL leak while GI is active outdoors.
		bool PurePhysicalSkyAmbient = true;
		// Phase 4B: Inject active LightLimitFix point & spot lights into near/mid 6-face Surface Cache (night/local bounce).
		bool EnableLocalLightGI = true;
		// Phase 4A: Lumen-style near-field screen-space diffuse trace (0.12 - NearFieldRangeM) + seamless DDGI fallback.
		bool EnableNearFieldTrace = true;
		// Physical near-field screen-trace range in meters (smoothly hands off to DDGI over [60%..100%]).
		float NearFieldRangeM = 2.5f;
		// Rays traced per updated probe (Fibonacci rotated, 1/4 probes per frame; 64 default balances 4K <= 1.5 ms budget).
		std::int32_t RaysPerProbe = 64;
		// Physical diffuse indirect bounce multiplier (1.0 = exact Lambertian radiance/PI; exposed for art/validation).
		float BounceIntensity = 1.0f;
		// Multi-bounce feedback strength feeding previous frame's DDGI bounce back into 6-face Surface Cache relighting.
		float MultiBounceStrength = 1.0f;
		// Temporal hysteresis for DDGI probe irradiance & visibility (Majercik 2019 §4.3: 0.97 steady state).
		float Hysteresis = 0.97f;
		// Surface self-shadow normal & view bias expressed as fraction of probe spacing (Majercik 2019 §4.2).
		float NormalBias = 0.12f;
		float ViewBias = 0.28f;

		// Debug view: 0 = Off, 1 = Voxel DDA, 2 = Coverage Audit, 3 = DDA Steps,
		//             4 = 6-Face Albedo, 5 = GI Sun Shadow, 6 = 6-Face Lit Surface Cache,
		//             7 = DDGI Bounce Only, 8 = DDGI Probe Spheres, 9 = DDGI Cascade & State Audit,
		//             10 = Phase 4A Near-Field Screen Trace Only.
		std::uint32_t DebugView = 0u;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "IncludeFoliage", "Include alpha-tested foliage and tree canopies in voxel grid.", &Settings::IncludeFoliage },
			settings::Field{ "IncludeExtraStatic", "Include static-pose kTreeAnim and non-actor moving meshes for GI.", &Settings::IncludeExtraStatic },
			settings::Field{ "InjectTerrainHeight", "Analytically inject TESObjectLAND heightfield crust into solid voxels.", &Settings::InjectTerrainHeight },
			settings::Field{ "MaxDirtyRegionsPerFrame", "Maximum dirty brick regions updated per frame.", &Settings::MaxDirtyRegionsPerFrame, settings::Range{ 1, 64 } },
			settings::Field{ "EnableSurfaceCache", "Enable Phase 2 GI sun shadow map and 6-face anisotropic surface cache.", &Settings::EnableSurfaceCache },
			settings::Field{ "SunShadowAngleThresholdDeg", "Sun angle delta (degrees) triggering GI ortho shadow map refresh.", &Settings::SunShadowAngleThresholdDeg, settings::Range{ 0.1f, 5.0f } },
			settings::Field{ "SunShadowMoveThresholdM", "Camera travel distance (meters) triggering GI ortho shadow map refresh.", &Settings::SunShadowMoveThresholdM, settings::Range{ 2.0f, 32.0f } },
			settings::Field{ "EnableDDGI", "Enable Phase 3 3-cascade DDGI probe volume and outdoor diffuse bounce.", &Settings::EnableDDGI },
			settings::Field{ "EnableInteriorGI", "Enable world-space interior voxelization, DDGI bounce, and near-field trace (0.15 m voxels, 0.85 m probes).", &Settings::EnableInteriorGI },
			settings::Field{ "DecoupleInteriorAmbient", "Scale down flat vanilla interior DALC while interior GI is active so real DDGI bounce & Bent Normal drive mood.", &Settings::DecoupleInteriorAmbient },
			settings::Field{ "InteriorAmbientFloor", "Fraction of vanilla interior directional ambient kept as shadow/mood floor when interior ambient decoupling is enabled (Choice A default 0.22).", &Settings::InteriorAmbientFloor, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "PurePhysicalSkyAmbient", "Strip fake baked ground bounce from 0-bounce ambient while outdoor GI is active (UE 5.6 bLowerHemisphereIsBlack).", &Settings::PurePhysicalSkyAmbient },
			settings::Field{ "EnableLocalLightGI", "Inject active LightLimitFix local point and spot lights into the 6-face GI surface cache.", &Settings::EnableLocalLightGI },
			settings::Field{ "EnableNearFieldTrace", "Enable Phase 4A Lumen-style near-field (0.12-2.5 m) screen-space diffuse trace with DDGI fallback.", &Settings::EnableNearFieldTrace },
			settings::Field{ "NearFieldRangeM", "Near-field screen-trace physical range in meters before handing off to DDGI.", &Settings::NearFieldRangeM, settings::Range{ 1.0f, 5.0f } },
			settings::Field{ "RaysPerProbe", "Hierarchical DDA rays traced per updated DDGI probe.", &Settings::RaysPerProbe, settings::Range{ 32, 128 } },
			settings::Field{ "BounceIntensity", "Physical diffuse indirect bounce scale (1.0 = physical energy conservation).", &Settings::BounceIntensity, settings::Range{ 0.0f, 2.0f } },
			settings::Field{ "MultiBounceStrength", "Infinite multi-bounce feedback weight into 6-face surface cache relighting.", &Settings::MultiBounceStrength, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "Hysteresis", "DDGI temporal blend hysteresis (Majercik 2019: 0.97 steady state).", &Settings::Hysteresis, settings::Range{ 0.80f, 0.99f } },
			settings::Field{ "NormalBias", "Chebyshev probe lookup normal bias fraction of cascade spacing.", &Settings::NormalBias, settings::Range{ 0.02f, 0.40f } },
			settings::Field{ "ViewBias", "Chebyshev probe lookup view-vector bias fraction of cascade spacing.", &Settings::ViewBias, settings::Range{ 0.05f, 0.60f } },
			settings::Field{ "DebugView", "Debug overlay (0 Off, 1-3 Voxel, 4-6 Surface Cache, 7 Bounce, 8 Probes, 9 Cascades, 10 NearField).", &Settings::DebugView, settings::Range{ 0u, 10u } } }
	};
}
