#pragma once

#include "Settings/SettingsSchema.h"

#include <cstdint>

namespace cs::features::subsurface_scattering
{
	enum SSMode : int
	{
		kSeparable = 0,
		kBurley = 1,
	};

	enum ScatterMode : int
	{
		kPreScatter = 0,
		kPostScatter = 1,
		kPreAndPostScatter = 2,
	};

	// Upstream b4964855 defaults and ranges; profiles are flattened.
	struct Settings
	{
		bool enableCharacterLighting = false;
		float characterLightingStrength = 1.0f;
		int ssMode = kBurley;
		int scatterMode = kPreAndPostScatter;
		float baseProfileBlurRadius = 1.0f;
		float baseProfileThickness = 1.0f;
		settings::Float3 baseProfileStrength{ 0.48f, 0.41f, 0.28f };
		settings::Float3 baseProfileFalloff{ 0.56f, 0.56f, 0.56f };
		float humanProfileBlurRadius = 1.0f;
		float humanProfileThickness = 1.0f;
		settings::Float3 humanProfileStrength{ 0.48f, 0.41f, 0.28f };
		settings::Float3 humanProfileFalloff{ 1.0f, 0.37f, 0.3f };
		std::uint32_t burleySamples = 32;
		// Xyz is the mean free path color, w its distance.
		settings::Color4 meanFreePathBase{ 0.56f, 0.56f, 0.56f, 2.67f };
		// Red leads: green and blue scatter a fifth and a tenth as far, so shadow edges warm up while pores soften.
		settings::Color4 meanFreePathHuman{ 1.0f, 0.2f, 0.1f, 3.0f };
		// Skin shading in the light passes (vanilla+): native values unless stated.
		bool skinShading = true;
		float preintegratedStrength = 1.0f;
		float curvatureScale = 1.0f;
		// 1 is the measured skin profile, which barely shows at face scale; 2 reads on the nose, lips and lids.
		float preintegratedScatter = 2.0f;
		// Micro relief on the face: strength of the tiled pore and furrow normal, and how often it tiles over the face texture.
		float microStrength = 0.5f;
		float microTiling = 10.0f;
		// Hands and body (skin-tint draws) use their own tiling: their textures cover other areas. 14 gives hands the
		// face's scale (vanilla head 35 cm and CBBE hands 50 cm per UV unit, about 3.5 cm per tile); bodies (160 cm per
		// UV unit) get a coarser pattern.
		float microBodyTiling = 14.0f;
		// Geometric specular antialiasing on skin: scale of the pixel footprint variance (0 off).
		float specularAntialiasing = 1.0f;
		// Peach fuzz: a Charlie sheen lobe for vellus hair.
		float sheenStrength = 0.05f;
		float sheenRoughness = 0.4f;
		settings::Float3 sheenColor{ 1.0f, 0.88f, 0.84f };
		// Screen-space visibility occluding the skin specular in creases.
		float specularOcclusion = 1.0f;
		// Sunlight through thin skin (ears, nostrils, the nose, fingers), measured in the focus shadow maps (0 off).
		// At 1 a path of zero length passes as much light as a sun-facing surface receives.
		float transmissionStrength = 0.6f;
		// Multiplies the measured path through the skin: higher is redder and dimmer.
		float transmissionThickness = 1.0f;
		// How far light travels through the skin in red, green and blue (Burley scattering distance), times a distance in
		// millimetres. Wider than the surface scattering colour: backlit ears read orange-red, not pure red.
		settings::Float3 transmissionColor{ 1.0f, 0.45f, 0.25f };
		float transmissionDistance = 4.0f;
		// Receiver inset along the normal, in millimetres, so a surface does not occlude itself.
		float transmissionInset = 1.0f;
		// Lateral spread of transmitted light in millimetres: the sampling radius in the shadow map and the radius the
		// exit normal is smoothed over.
		float transmissionSpread = 3.0f;
		// Regional roughness on vanilla-UV heads from Fallout 4's face tint region masks (0 off). Multipliers of the
		// authored roughness, after MetaHuman's per-region values; the neck stays 1 where it meets the body.
		float regionStrength = 1.0f;
		float regionForehead = 0.95f;
		float regionNose = 0.85f;
		float regionCheeks = 1.2f;
		float regionEyelids = 0.95f;
		float regionAroundMouth = 1.2f;
		float regionLips = 0.65f;
		float regionEars = 1.25f;
		float regionNeck = 1.0f;
		float regionLipSpecular = 2.5f;
		// Native skin specular calibration: overall scale, Fresnel towards 1 at grazing (from the map's value) and
		// MetaHuman-style roughening at grazing so the stronger rim stays soft (scale 1 and 0, 0 are native). Full grazing
		// Fresnel drew a hard white rim in side light; 0.35 with a 1.3 scale keeps highlights defined without an oily look.
		float specularScale = 1.3f;
		float grazingFresnel = 0.35f;
		float grazingSoftness = 1.0f;
		// 0 native Blinn-Phong, 1 GGX dual lobe, 2 native dual lobe (native energy, sharper core and softer sheen).
		int specularModel = 2;
		// Native dual lobe: exponent multipliers of the sharp and broad lobes, and the sharp share.
		float nativeSharpExponent = 4.0f;
		float nativeBroadExponent = 0.5f;
		float nativeSharpShare = 0.3f;
		float skinF0 = 0.028f;
		float lobe0Roughness = 0.75f;
		float lobe1Roughness = 1.3f;
		float lobeMix = 0.85f;
		float specularMapScale = 3.0f;
		float specularMapInfluence = 1.0f;
		float ambientSpecular = 1.0f;
		float rimLight = 1.0f;
		bool singleAlbedo = false;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "EnableCharacterLighting", "Enable Fallout 4's character light.", &Settings::enableCharacterLighting }.Help("Fallout 4's character light. Vanilla feature, not recommended."),
			settings::Field{ "CharacterLightingStrength", "Scale of the character light's rim and fill.", &Settings::characterLightingStrength, {}, settings::Range{ 0.0f, 5.0f } }.Help("Scale of the character light's rim and fill."),
			settings::Field{ "SSMode", "Scattering method: 0 separable, 1 Burley.", &Settings::ssMode, settings::Range{ 0, 1 } }.Help("Separable uses the per-channel blur profiles. Burley uses the mean free path settings."),
			settings::Field{ "ScatterMode", "Separable albedo handling: 0 pre-scatter, 1 post-scatter, 2 pre and post.", &Settings::scatterMode, settings::Range{ 0, 2 } }.Help("Pre-scatter blurs the lit color directly. Post-scatter divides out albedo, blurs the irradiance and multiplies albedo back. Pre and Post splits albedo across the blur."),
			settings::Field{ "BaseProfileBlurRadius", "Base profile blur radius in millimetres; 1 is physical skin.", &Settings::baseProfileBlurRadius, {}, settings::Range{ 0.0f, 20.0f } }.Help("Scattering kernel unit in millimetres. 1 matches measured skin; upstream's game-unit radius of 1 equals about 14."),
			settings::Field{ "BaseProfileThickness", "Base profile blur radius relative to depth.", &Settings::baseProfileThickness, {}, settings::Range{ 0.0f, 3.0f } }.Help("Blur radius relative to depth."),
			settings::Float3Field<Settings>{ "BaseProfileStrength", "Base profile scattering strength per channel.", &Settings::baseProfileStrength },
			settings::Float3Field<Settings>{ "BaseProfileFalloff", "Base profile falloff per channel.", &Settings::baseProfileFalloff },
			settings::Field{ "HumanProfileBlurRadius", "Human profile blur radius in millimetres; 1 is physical skin.", &Settings::humanProfileBlurRadius, {}, settings::Range{ 0.0f, 20.0f } }.Help("Scattering kernel unit in millimetres. 1 matches measured skin; upstream's game-unit radius of 1 equals about 14."),
			settings::Field{ "HumanProfileThickness", "Human profile blur radius relative to depth.", &Settings::humanProfileThickness, {}, settings::Range{ 0.0f, 3.0f } }.Help("Blur radius relative to depth."),
			settings::Float3Field<Settings>{ "HumanProfileStrength", "Human profile scattering strength per channel.", &Settings::humanProfileStrength },
			settings::Float3Field<Settings>{ "HumanProfileFalloff", "Human profile falloff per channel.", &Settings::humanProfileFalloff },
			settings::Field{ "BurleySamples", "Burley samples per pixel.", &Settings::burleySamples, settings::Range{ 1u, 64u } },
			settings::ColorField<Settings>{ "MeanFreePathBase", "Base profile Burley mean free path color and distance.", &Settings::meanFreePathBase },
			settings::ColorField<Settings>{ "MeanFreePathHuman", "Human profile Burley mean free path color and distance in mm.", &Settings::meanFreePathHuman },
			settings::Field{ "SkinShading", "Skin shading in the light passes (terminator, specular, native lobe fixes).", &Settings::skinShading },
			settings::Field{ "PreintegratedStrength", "Pre-integrated terminator scattering: 0 native diffuse, 1 full.", &Settings::preintegratedStrength, {}, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "CurvatureScale", "Scales the geometric curvature that widens the terminator.", &Settings::curvatureScale, {}, settings::Range{ 0.0f, 4.0f } },
			settings::Field{ "PreintegratedScatter", "Scales the skin diffusion radius used to build the terminator lookup; 1 is measured skin.", &Settings::preintegratedScatter, {}, settings::Range{ 0.25f, 4.0f } },
			settings::Field{ "MicroStrength", "Face micro relief (pores and fine furrows): 0 off.", &Settings::microStrength, {}, settings::Range{ 0.0f, 2.0f } },
			settings::Field{ "MicroTiling", "How often the micro relief tiles over the face texture; higher makes pores smaller.", &Settings::microTiling, {}, settings::Range{ 2.0f, 64.0f } },
			settings::Field{ "MicroBodyTiling", "How often the micro relief tiles over hand and body textures.", &Settings::microBodyTiling, {}, settings::Range{ 2.0f, 128.0f } },
			settings::Field{ "SpecularAntialiasing", "Skin specular antialiasing: widens highlights where the normal varies within a pixel (0 off).", &Settings::specularAntialiasing, {}, settings::Range{ 0.0f, 4.0f } },
			settings::Field{ "SheenStrength", "Peach fuzz sheen on skin at grazing angles (0 off).", &Settings::sheenStrength, {}, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "SheenRoughness", "Peach fuzz sheen roughness; higher spreads it over more of the face.", &Settings::sheenRoughness, {}, settings::Range{ 0.1f, 1.0f } },
			settings::Float3Field<Settings>{ "SheenColor", "Peach fuzz sheen colour.", &Settings::sheenColor },
			settings::Field{ "TransmissionStrength", "Sunlight through thin skin from the focus shadow maps (0 off; 1 lets a zero-length path pass a sun-facing surface's light).", &Settings::transmissionStrength, {}, settings::Range{ 0.0f, 4.0f } },
			settings::Field{ "TransmissionThickness", "Multiplies the measured path through the skin; higher is redder and dimmer.", &Settings::transmissionThickness, {}, settings::Range{ 0.1f, 4.0f } },
			settings::Float3Field<Settings>{ "TransmissionColor", "How far light travels through the skin per channel (scaled by the distance).", &Settings::transmissionColor },
			settings::Field{ "TransmissionDistance", "Scattering distance in millimetres for the transmission colour.", &Settings::transmissionDistance, {}, settings::Range{ 0.5f, 20.0f } },
			settings::Field{ "TransmissionInset", "Receiver inset in millimetres, so a surface does not occlude itself.", &Settings::transmissionInset, {}, settings::Range{ 0.0f, 10.0f } },
			settings::Field{ "TransmissionSpread", "Lateral spread of transmitted light in millimetres (shadow-map sampling and exit normal smoothing).", &Settings::transmissionSpread, {}, settings::Range{ 0.5f, 10.0f } },
			settings::Field{ "RegionStrength", "Regional skin roughness from the face tint region masks (0 off).", &Settings::regionStrength, {}, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "RegionForehead", "Forehead roughness multiplier.", &Settings::regionForehead, {}, settings::Range{ 0.5f, 2.0f } },
			settings::Field{ "RegionNose", "Nose roughness multiplier.", &Settings::regionNose, {}, settings::Range{ 0.5f, 2.0f } },
			settings::Field{ "RegionCheeks", "Cheek roughness multiplier.", &Settings::regionCheeks, {}, settings::Range{ 0.5f, 2.0f } },
			settings::Field{ "RegionEyelids", "Eyelid roughness multiplier.", &Settings::regionEyelids, {}, settings::Range{ 0.5f, 2.0f } },
			settings::Field{ "RegionAroundMouth", "Roughness multiplier around the mouth and chin.", &Settings::regionAroundMouth, {}, settings::Range{ 0.5f, 2.0f } },
			settings::Field{ "RegionLips", "Lip roughness multiplier.", &Settings::regionLips, {}, settings::Range{ 0.5f, 2.0f } },
			settings::Field{ "RegionEars", "Ear roughness multiplier.", &Settings::regionEars, {}, settings::Range{ 0.5f, 2.0f } },
			settings::Field{ "RegionNeck", "Neck roughness multiplier.", &Settings::regionNeck, {}, settings::Range{ 0.5f, 2.0f } },
			settings::Field{ "RegionLipSpecular", "Lip specular multiplier.", &Settings::regionLipSpecular, {}, settings::Range{ 0.0f, 3.0f } },
			settings::Field{ "SpecularScale", "Scale of native skin specular light.", &Settings::specularScale, {}, settings::Range{ 0.0f, 4.0f } },
			settings::Field{ "GrazingFresnel", "Skin Fresnel rises to 1 at grazing angles (0 native).", &Settings::grazingFresnel, {}, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "GrazingSoftness", "Skin highlights roughen at grazing angles (0 native).", &Settings::grazingSoftness, {}, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "SpecularOcclusion", "Screen-space visibility darkens skin highlights in creases (0 off).", &Settings::specularOcclusion, {}, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "SpecularModel", "Skin specular: 0 native Blinn-Phong, 1 GGX dual lobe, 2 native dual lobe.", &Settings::specularModel, settings::Range{ 0, 2 } },
			settings::Field{ "NativeSharpExponent", "Native dual lobe: the sharp lobe's exponent as a multiple of the native one.", &Settings::nativeSharpExponent, {}, settings::Range{ 1.0f, 16.0f } },
			settings::Field{ "NativeBroadExponent", "Native dual lobe: the broad lobe's exponent as a multiple of the native one.", &Settings::nativeBroadExponent, {}, settings::Range{ 0.05f, 1.0f } },
			settings::Field{ "NativeSharpShare", "Native dual lobe: share of the sharp lobe.", &Settings::nativeSharpShare, {}, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "SkinF0", "GGX skin reflectance at normal incidence.", &Settings::skinF0, {}, settings::Range{ 0.0f, 0.1f } },
			settings::Field{ "Lobe0Roughness", "GGX sharp lobe roughness, relative to the material roughness.", &Settings::lobe0Roughness, {}, settings::Range{ 0.1f, 2.0f } },
			settings::Field{ "Lobe1Roughness", "GGX broad lobe roughness, relative to the material roughness.", &Settings::lobe1Roughness, {}, settings::Range{ 0.1f, 2.0f } },
			settings::Field{ "LobeMix", "GGX broad lobe share.", &Settings::lobeMix, {}, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "SpecularMapScale", "GGX: specular map scale before it masks the highlight.", &Settings::specularMapScale, {}, settings::Range{ 0.0f, 10.0f } },
			settings::Field{ "SpecularMapInfluence", "GGX: how much the specular map masks the highlight.", &Settings::specularMapInfluence, {}, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "AmbientSpecular", "GGX: ambient highlight scale.", &Settings::ambientSpecular, {}, settings::Range{ 0.0f, 4.0f } },
			settings::Field{ "RimLight", "Native fixed rim lobe on skin (1 native, 0 off).", &Settings::rimLight, {}, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "SingleAlbedo", "Native wrap and backlight lobes take albedo once instead of twice.", &Settings::singleAlbedo } }
	};
}
