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

		// Phase F2 Module A: Next-Gen GrassLighting (signed off default ON via foliage_phase_f2 review).
		bool EnableGrassLighting = true;
		// Estimate: blend weight toward hemisphere world-up normal to soften cross-card lighting seams on grass.
		float GrassNormalUpBlend = 0.55f;
		// Estimate: soft indirect contact darkening at grass roots (specTint.w) to ground blades into terrain.
		float GrassRootAmbientOcclusion = 0.35f;
		// Estimate: minimum roughness floor for grass cards to prevent harsh plastic grazing specular glare.
		float GrassRoughnessFloor = 0.65f;

		// Phase F2 Module B: Native 256x256 spring-damper 2D vector bend field for grass, shrubs & low branches
		// (signed off default ON via foliage_phase_f2 review; legacy GrassCollision removed atomically).
		bool EnableFoliageInteraction = true;
		// Estimate: overall displacement multiplier for actor parting & movement wake.
		float InteractionStrength = 1.00f;
		// Estimate: damped harmonic spring angular frequency omega (rad/s); higher rebounds faster.
		float InteractionStiffness = 3.80f;
		// Estimate: damping ratio zeta (< 1.0 produces subtle natural elastic swing back; >= 1.0 critically damped).
		float InteractionDamping = 0.72f;
		// Estimate: maximum interactive height above actor feet (meters) to isolate high tree canopies above 2.2 m.
		float ShrubMaxHeightM = 2.20f;

		// Phase F3: Next-Gen 4-layer hierarchical physical foliage wind driven by WeatherCore's single 10 m wind state
		// (signed off default ON via foliage_phase_f3 review).
		bool EnableNextGenWind = true;
		// Estimate: global wind response multiplier across trees, shrubs and grass.
		float WindStrength = 1.00f;
		// Estimate: L0 whole-tree Euler-Bernoulli cantilever trunk bend multiplier (bit-identical on bark & leaves).
		float TrunkBendStrength = 1.00f;
		// Estimate: L1 spatially coherent independent per-branch sway multiplier.
		float BranchSwayStrength = 1.00f;
		// Estimate: L2 high-frequency vortex-induced leaf-edge flutter multiplier.
		float LeafFlutterStrength = 1.00f;
		// Estimate: 2D traveling grass wave & gust flattening multiplier.
		float GrassWindStrength = 1.00f;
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
			settings::Field{ "InstanceColorVariation", "Per-instance world-space autumn leaf tint variation strictly gated to leaf pixels (0.0 = exact authored color).", &Settings::InstanceColorVariation, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "EnableGrassLighting", "Enable Next-Gen GrassLighting (hemisphere up-normal softening, root ground-contact AO, and grass roughness floor).", &Settings::EnableGrassLighting },
			settings::Field{ "GrassNormalUpBlend", "Blend grass normals toward world-up to soften harsh cross-card light/dark seams (0.55 natural, 0.80 velvety).", &Settings::GrassNormalUpBlend, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "GrassRootAmbientOcclusion", "Indirect ground-contact darkening near grass roots to blend blades seamlessly into terrain shadows.", &Settings::GrassRootAmbientOcclusion, settings::Range{ 0.0f, 0.80f } },
			settings::Field{ "GrassRoughnessFloor", "Minimum roughness floor for grass blades to eliminate plastic specular glare at grazing sun angles.", &Settings::GrassRoughnessFloor, settings::Range{ 0.30f, 0.95f } },
			settings::Field{ "EnableFoliageInteraction", "Enable native 32 m physical spring-damper vector bend field for grass, shrubs and low branches (replaces legacy GrassCollision).", &Settings::EnableFoliageInteraction },
			settings::Field{ "InteractionStrength", "Multiplier for grass and shrub parting displacement around players, companions and creatures.", &Settings::InteractionStrength, settings::Range{ 0.0f, 1.50f } },
			settings::Field{ "InteractionStiffness", "Spring recovery frequency (rad/s); higher values rebound faster after passing through vegetation.", &Settings::InteractionStiffness, settings::Range{ 1.50f, 8.00f } },
			settings::Field{ "InteractionDamping", "Spring damping ratio (0.72 natural subtle elastic rebound; 1.00 smooth settle with zero overshoot).", &Settings::InteractionDamping, settings::Range{ 0.35f, 1.20f } },
			settings::Field{ "ShrubMaxHeightM", "Maximum vertical height above actor feet (meters) affected by foliage interaction (isolates tall tree canopies).", &Settings::ShrubMaxHeightM, settings::Range{ 1.00f, 3.50f } },
			settings::Field{ "EnableNextGenWind", "Enable WeatherCore-driven 4-layer hierarchical physical wind (128 m 2D traveling gust waves, synchronized trunk cantilever bend, independent per-branch sway, and vortex leaf-edge flutter).", &Settings::EnableNextGenWind },
			settings::Field{ "WindStrength", "Global response multiplier for Next-Gen hierarchical foliage wind across trees, shrubs and grass.", &Settings::WindStrength, settings::Range{ 0.0f, 2.0f } },
			settings::Field{ "TrunkBendStrength", "L0 whole-tree cantilever trunk sway multiplier (shared bit-identically by tree trunks and canopies).", &Settings::TrunkBendStrength, settings::Range{ 0.0f, 2.0f } },
			settings::Field{ "BranchSwayStrength", "L1 independent per-branch sway and cross-wind vortex oscillation multiplier.", &Settings::BranchSwayStrength, settings::Range{ 0.0f, 2.0f } },
			settings::Field{ "LeafFlutterStrength", "L2 high-frequency vortex-induced leaf-edge flutter during gusts (replaces stock normal inflation).", &Settings::LeafFlutterStrength, settings::Range{ 0.0f, 2.0f } },
			settings::Field{ "GrassWindStrength", "2D traveling grass wave, gust flattening, and arc-length bending multiplier.", &Settings::GrassWindStrength, settings::Range{ 0.0f, 2.0f } } }
	};
}
