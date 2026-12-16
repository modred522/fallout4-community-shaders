#pragma once

#include "Settings/SettingsSchema.h"

#include <cstdint>
#include <tuple>

namespace cs::features::ssr_settings
{
	struct Settings
	{
		// 0 = Half-Res (default, ~1.5-1.7 ms @ 4K RTX 4070 Ti with depth-bilateral upsample), 1 = Full-Res.
		std::uint32_t Resolution = 0;
		// FidelityFX SSSR hierarchical traversal iteration cap (48 steps spans full screen via Hi-Z).
		std::uint32_t MaxSteps = 48;
		// Roughness cutoff above which SSR fades smoothly to DynamicCubemaps (estimate; UE5 r.SSR.MaxRoughness=0.8).
		float MaxRoughness = 0.60f;
		// Stachowiak 2015 / UE 5.6 GGX VNDF tail-truncation bias (reduces grazing variance and floor self-hits).
		float RoughnessBias = 0.15f;
		// Perspective-proportional linear depth thickness (meters): T(d) = ThicknessBase + ThicknessSlope * d (estimates).
		float ThicknessBase = 0.12f;
		float ThicknessSlope = 0.08f;
		// UE 5.6 ComputeHitVignetteFromScreenPos rectangular edge vignette widths (fraction of screen X/Y).
		float EdgeFadeX = 0.08f;
		float EdgeFadeY = 0.10f;
		// FidelityFX FFX_DNSR_Reflections temporal history cap (0 disables temporal accumulation for Phase-1 A/B testing).
		float TemporalStability = 0.88f;
		// Roughness-adaptive 2-pass A-Trous bilateral spatial filter (preserves crisp mirror hits at r < 0.08).
		bool SpatialDenoise = true;
		// Unified conservative Hi-Z raymarch for forward water using PostForwardSky current-frame HDR kMain.
		bool WaterSSR = true;
		// Phase 2B opt-in: extend SSR + live cubemap fallback to smooth surfaces lacking an authored .bgsm envmap.
		bool ExtendToSmoothSurfaces = false;
		// Diagnostic overlay: 0 Off, 1 Final Reflection, 2 Raw 1-spp Trace, 3 Hit Confidence, 4 Hi-Z Mip Depth,
		// 5 Temporal History Weight, 6 Roughness & Surface Mask.
		std::uint32_t DebugView = 0;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "Resolution", "Trace resolution: 0 half-res with bilateral upsample, 1 full-res.", &Settings::Resolution, settings::Range{ 0u, 1u } },
			settings::Field{ "MaxSteps", "Maximum Hi-Z traversal iterations per ray.", &Settings::MaxSteps, settings::Range{ 16u, 96u } },
			settings::Field{ "MaxRoughness", "Maximum surface roughness participating in screen-space reflections.", &Settings::MaxRoughness, settings::Range{ 0.10f, 0.90f } },
			settings::Field{ "RoughnessBias", "GGX VNDF lobe tail truncation bias to suppress grazing noise.", &Settings::RoughnessBias, settings::Range{ 0.0f, 0.50f } },
			settings::Field{ "ThicknessBase", "Base occluder depth thickness in meters for near-field hits.", &Settings::ThicknessBase, settings::Range{ 0.02f, 1.00f } },
			settings::Field{ "ThicknessSlope", "Distance-proportional depth thickness slope for mid and far hits.", &Settings::ThicknessSlope, settings::Range{ 0.0f, 0.30f } },
			settings::Field{ "EdgeFadeX", "Horizontal rectangular screen-edge vignette width.", &Settings::EdgeFadeX, settings::Range{ 0.02f, 0.35f } },
			settings::Field{ "EdgeFadeY", "Vertical rectangular screen-edge vignette width.", &Settings::EdgeFadeY, settings::Range{ 0.02f, 0.35f } },
			settings::Field{ "TemporalStability", "Temporal reprojection history blend cap (0 disables temporal accumulation).", &Settings::TemporalStability, settings::Range{ 0.0f, 0.95f } },
			settings::Field{ "SpatialDenoise", "Enable roughness-adaptive A-Trous bilateral spatial denoising.", &Settings::SpatialDenoise },
			settings::Field{ "WaterSSR", "Enable unified conservative Hi-Z reflections on forward water surfaces.", &Settings::WaterSSR },
			settings::Field{ "ExtendToSmoothSurfaces", "Extend reflections to smooth surfaces without authored environment maps.", &Settings::ExtendToSmoothSurfaces },
			settings::Field{ "DebugView", "Diagnostic view: 0 off, 1 final, 2 raw trace, 3 confidence, 4 Hi-Z, 5 temporal, 6 roughness.", &Settings::DebugView, settings::Range{ 0u, 6u } } }
	};
}
