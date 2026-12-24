#pragma once

#include "Settings/SettingsSchema.h"

namespace cs::features::foliage
{
	struct Settings
	{
		// Standalone master toggle (signed off default ON via foliage_phase_f1 review; toggleable anytime in UI).
		bool EnableFoliageOverhaul = true;

		// Phase F1: UE 5.7 TwoSidedBxDF per-pixel backlit leaf transmission (ShadingModels.ush).
		// Consumes BC7 _s.B LeafTranslucencyMask (0 = woody twigs, >0 = leaf blade) with graceful
		// procedural fallback for vanilla 2-channel BC5 foliage assets.
		bool EnableTranslucency = true;
		// Physical transmission multiplier (1.0 = UE 5.7 calibrated baseline).
		float TranslucencyStrength = 1.0f;
		// Steve McAuley (2011) energy-conserving wrap parameter (UE 5.7 ShadingModels.ush exact default: 0.50).
		float TranslucencyWrap = 0.50f;

		// Phase F1: Prevent DFPrepass AO^2 double-darkening on TREE_ANIM && ALPHA_TEST && VC canopies
		// by keeping vertex cavity AO strictly in specTint.w (indirect/skylight) instead of squaring into direct sun.
		bool DecoupleCanopyVertexAO = true;

		// Phase F1: Derivative-sharpened coverage-preserving Alpha-Test for foliage leaf cards & grass (anti-shimmer).
		bool EnableAntiFlickerAlpha = true;
		// Estimate: blend strength of fwidth derivative alpha-test sharpening & distance coverage compensation.
		float AlphaSharpenStrength = 0.75f;

		// Phase F1: Estimate — restrained per-instance world-space late-autumn foliage hue/value variation
		// strictly gated by LeafTranslucencyMask (bark & twigs remain 100% untouched; 0.0 = exact authored color).
		float InstanceColorVariation = 0.45f;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "EnableFoliageOverhaul", "Master toggle for Next-Gen Foliage optics (UE 5.7 backlit leaf transmission, anti-flicker alpha-test, canopy AO fix, and autumn color variation).", &Settings::EnableFoliageOverhaul },
			settings::Field{ "EnableTranslucency", "Enable UE 5.7 TwoSidedBxDF per-pixel backlit leaf transmission using BC7 _s.B thickness mask (automatic fallback on vanilla BC5).", &Settings::EnableTranslucency },
			settings::Field{ "TranslucencyStrength", "Scale for backlit sun and local-light leaf subsurface transmission (1.0 = UE 5.7 baseline).", &Settings::TranslucencyStrength, settings::Range{ 0.0f, 2.5f } },
			settings::Field{ "TranslucencyWrap", "Energy-conserving wrapped diffuse factor for two-sided leaves (UE 5.7 default 0.50).", &Settings::TranslucencyWrap, settings::Range{ 0.10f, 0.85f } },
			settings::Field{ "DecoupleCanopyVertexAO", "Prevent double-applied vertex AO on TREE_ANIM leaf canopies by keeping baked cavity AO strictly in indirect lighting.", &Settings::DecoupleCanopyVertexAO },
			settings::Field{ "EnableAntiFlickerAlpha", "Derivative-sharpened coverage-preserving Alpha-Test to reduce distant tree thinning and 4K/DLSS moire shimmer.", &Settings::EnableAntiFlickerAlpha },
			settings::Field{ "AlphaSharpenStrength", "Blend strength for derivative alpha-test edge sharpening and distance coverage preservation (default 0.75).", &Settings::AlphaSharpenStrength, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "InstanceColorVariation", "Per-instance world-space autumn leaf tint variation strictly gated to leaf pixels (0.0 = exact authored color).", &Settings::InstanceColorVariation, settings::Range{ 0.0f, 1.0f } } }
	};
}
