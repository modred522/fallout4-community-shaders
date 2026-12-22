#pragma once

#include "Settings/SettingsSchema.h"

#include <cstdint>
#include <tuple>

namespace cs::features::physical_shadows
{
	struct Settings
	{
		// Multiplier on the physical astronomical sun/moon angular half-angle (0.2665 deg / 0.00465 rad).
		float PenumbraScale = 1.0f;
		// Physical forward-scattering penumbra broadening from Atmosphere cloud deck scattered/unscattered ratio (estimate).
		float CloudSoftening = 1.0f;
		// Physical cap on maximum PCSS filter radius in world meters (estimate; bounds cache footprint & leak risk).
		float MaxPenumbraMeters = 0.65f;
		// Normal-offset bias in cascade texels, automatically scaled by worldUnitsPerTexel[c] * (0.25 + 0.75 * sin(theta)).
		float NormalBiasTexels = 1.15f;
		// Analytical Receiver-Plane Depth Bias (RPDB, Isidoro 2006 / UE 5.6 ShadowPercentageCloserFiltering.ush) strength.
		float ReceiverPlaneBias = 1.0f;
		// Smooth cascade crossfade width as a fraction of each cascade split distance (within valid next-cascade bounds).
		float CascadeBlendFraction = 0.12f;
		// Adaptive PCF tap preset: 0 Performance (8/6/4), 1 High (12/8/6), 2 Ultra (16/12/8).
		std::uint32_t QualityPreset = 1u;
		// Enable tile-culled penumbra-guided edge-preserving separable cross-bilateral denoiser (zero temporal ghosting).
		bool BilateralDenoise = true;
		// Multiplier on physical screen-space bilateral denoising radius derived from world-meter penumbra width.
		float BilateralStrength = 1.0f;
		// Penumbra-aware Bend ScreenSpaceShadows coordination strength inside wide far-occluder penumbras.
		float ContactShadowBlend = 0.65f;
		// Enable unified IGN-rotated 12-tap Vogel-disk + analytical RPDB filtering for deferred local spot/omni and character focus shadows.
		bool LocalAndFocusShadows = true;
		// Opt-in CPU/draw-call optimization: time-slice far Cascade 2 (43-145 m) with instant camera/sun invalidation (default OFF).
		bool CachedCascade2 = false;
		// Refresh interval in frames for CachedCascade2 (2 = every 2nd frame, up to 4; invalidated immediately on camera/sun motion).
		std::uint32_t CachedCascade2Interval = 2u;
		// Fullscreen debug visualization: 0 Off, 1 Visibility, 2 Cascade index, 3 Penumbra meters, 4 8x8 Tile classification.
		std::uint32_t DebugView = 0u;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "PenumbraScale", "Physical multiplier on sun/moon angular radius for contact-hardening penumbra width.", &Settings::PenumbraScale, settings::Range{ 0.25f, 3.0f } },
			settings::Field{ "CloudSoftening", "Penumbra broadening under hazy/overcast cloud decks driven by Atmosphere scattering ratio.", &Settings::CloudSoftening, settings::Range{ 0.0f, 2.0f } },
			settings::Field{ "MaxPenumbraMeters", "Maximum physical PCSS penumbra radius in world meters.", &Settings::MaxPenumbraMeters, settings::Range{ 0.05f, 2.50f } },
			settings::Field{ "NormalBiasTexels", "Cascade-independent normal-offset bias measured in cascade texels.", &Settings::NormalBiasTexels, settings::Range{ 0.0f, 3.0f } },
			settings::Field{ "ReceiverPlaneBias", "Receiver-Plane Depth Bias (RPDB) slope-plane projection strength.", &Settings::ReceiverPlaneBias, settings::Range{ 0.0f, 1.5f } },
			settings::Field{ "CascadeBlendFraction", "Smooth cascade crossfade band width as a fraction of each cascade split distance.", &Settings::CascadeBlendFraction, settings::Range{ 0.0f, 0.25f } },
			settings::Field{ "QualityPreset", "Adaptive PCF sample preset: 0 Performance, 1 High, 2 Ultra.", &Settings::QualityPreset, settings::Range{ 0u, 2u } },
			settings::Field{ "BilateralDenoise", "Tile-culled penumbra-guided edge-preserving spatial bilateral denoiser (zero ghosting).", &Settings::BilateralDenoise },
			settings::Field{ "BilateralStrength", "Multiplier on physical penumbra-guided spatial bilateral filter width.", &Settings::BilateralStrength, settings::Range{ 0.0f, 2.0f } },
			settings::Field{ "ContactShadowBlend", "Smoothly eases hard Bend SSS contact lines inside wide far-occluder penumbras.", &Settings::ContactShadowBlend, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "LocalAndFocusShadows", "IGN-rotated Vogel-disk PCF + analytical RPDB for local spot/omni and character focus shadows.", &Settings::LocalAndFocusShadows },
			settings::Field{ "CachedCascade2", "Time-sliced far Cascade 2 caching to cut shadow CPU draw calls (invalidates on camera/sun move).", &Settings::CachedCascade2 },
			settings::Field{ "CachedCascade2Interval", "Frames between far Cascade 2 refreshes when CachedCascade2 is enabled.", &Settings::CachedCascade2Interval, settings::Range{ 2u, 4u } },
			settings::Field{ "DebugView", "Fullscreen debug view: 0 Off, 1 Visibility, 2 Cascades, 3 Penumbra, 4 Tile early-out.", &Settings::DebugView, settings::Range{ 0u, 4u } } }
	};
}
