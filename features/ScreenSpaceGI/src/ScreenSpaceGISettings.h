#pragma once

#include "Settings/SettingsSchema.h"

namespace cs::features::ssgi_settings
{
	// Native FO4 32-bit Visibility Bitmask GTAO + Bent Normal + shared half-res linear depth pyramid.
	// Legacy 7-pass Skyrim XeGTAO (~453 MB @ 4K) was atomically removed after Phase 1 sign-off.
	struct Settings
	{
		bool enableVanillaSSAO = false;
		bool vbHalfResolution = true;
		// Phase 6 AO Stage 2 (UE 5.6 Lumen ShortRangeAO handoff; signed off 2026-12-24 interior_phase6):
		// automatically narrows VB-GTAO to ultra-fast 0.02-0.60 m (2x4) micro-contact crevices while real-time GI is
		// active in the current domain, seamlessly falling back to full vbRadiusMeters / slices / steps when GI is off.
		bool vbShortRangeWithGI = true;
		float vbShortRangeRadiusMeters = 0.60f;
		int vbSlices = 3;
		int vbStepsPerSide = 6;
		float vbRadiusMeters = 1.60f;
		float vbThicknessMeters = 0.28f;
		float vbPower = 2.20f;
		float vbBentNormalStrength = 1.0f;
		settings::Float2 depthFadeRange{ 40000.0f, 50000.0f };
		bool enableTemporalDenoiser = true;
		bool enableBlur = true;
		float depthDisocclusion = 0.1f;
		float normalDisocclusion = 0.1f;
		int maxAccumFrames = 16;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "EnableVanillaSSAO", "Enable Fallout 4's built-in SSAO.", &Settings::enableVanillaSSAO }.Help("Enable Fallout 4's built-in SSAO. Usually disabled when using native VB-GTAO to avoid double-darkening."),
			settings::Field{ "VBHalfResolution", "Trace native VB-GTAO at half render resolution with bilateral joint upsample.", &Settings::vbHalfResolution }.Help("Half-resolution trace + depth/normal-aware bilateral upsample (~0.37-0.53 ms at 4K)."),
			settings::Field{ "VBShortRangeWithGI", "Auto-switch VB-GTAO to fast 0.02-0.60 m (2x4) micro-contact mode while real-time GI is active (UE 5.6 ShortRangeAO).", &Settings::vbShortRangeWithGI },
			settings::Field{ "VBShortRangeRadiusMeters", "Micro-contact occlusion radius in meters when GI Short-Range handoff is active (default 0.60 m).", &Settings::vbShortRangeRadiusMeters, {}, settings::Range{ 0.25f, 1.50f } },
			settings::Field{ "VBSlices", "Number of hemisphere horizon slices for native VB-GTAO.", &Settings::vbSlices, settings::Range{ 1, 6 } },
			settings::Field{ "VBStepsPerSide", "Number of depth march steps per side per slice.", &Settings::vbStepsPerSide, settings::Range{ 2, 12 } },
			settings::Field{ "VBRadiusMeters", "Physical occlusion radius in meters (resolution-independent).", &Settings::vbRadiusMeters, {}, settings::Range{ 0.25f, 4.0f } },
			settings::Field{ "VBThicknessMeters", "Physical occluder thickness in meters (prevents railing/foliage halos).", &Settings::vbThicknessMeters, {}, settings::Range{ 0.05f, 1.50f } },
			settings::Field{ "VBPower", "Occlusion contrast power for native VB-GTAO.", &Settings::vbPower, {}, settings::Range{ 0.25f, 4.0f } },
			settings::Field{ "VBBentNormalStrength", "Bent Normal directional ambient & cone-cone specular occlusion strength.", &Settings::vbBentNormalStrength, {}, settings::Range{ 0.0f, 1.0f } },
			settings::Float2Field<Settings>{ "DepthFadeRange", "Effect fade start/end distances in game units.", &Settings::depthFadeRange },
			settings::Field{ "EnableTemporalDenoiser", "Enable temporal denoising.", &Settings::enableTemporalDenoiser },
			settings::Field{ "EnableBlur", "Enable spatial bilateral filtering.", &Settings::enableBlur },
			settings::Field{ "DepthDisocclusion", "Movement disocclusion threshold for temporal history.", &Settings::depthDisocclusion, {}, settings::Range{ 0.0f, 0.25f } },
			settings::Field{ "NormalDisocclusion", "Normal disocclusion threshold for temporal history.", &Settings::normalDisocclusion, {}, settings::Range{ 0.0f, 0.85f } },
			settings::Field{ "MaxAccumFrames", "Maximum accumulated temporal frames.", &Settings::maxAccumFrames, settings::Range{ 1, 64 }, settings::Range{ 1, 64 } } }
	};
}
