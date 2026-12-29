#pragma once

#include "PbrMaterialRegistry.h"
#include "Render/ShaderInjection.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

namespace cs::features::translucency
{
	enum class Model : std::uint32_t
	{
		kStock = 0,
		kThin = 1,    // a sheet: panes, bottles, visors (alpha blend)
		kCoat = 2,    // one clear interface over whatever lies behind: additive shells
		kOpaque = 3,  // one clear interface over an opaque substrate: effect draws without blending
		kSolid = 4,   // a full body: lenses, crystals
		kFabric = 5,  // threads with gaps
		kCount = 6
	};

	enum DrawFlags : std::uint32_t
	{
		kGlossMap = 1u << 0,            // L0: the mask is the object's own specular map (R level, G smoothness)
		kFresnelFalloff = 1u << 1,      // L0: the authored falloff grows towards grazing angles
		kPbrTexture = 1u << 2,          // L1: the mask is an ORM texture
		kSidecar = 1u << 3,             // L2
		kTransmittanceColor = 1u << 4,  // L2: the sidecar states the body's color
		// What the stock variant computes.
		kBaseTexture = 1u << 5,
		kColorFalloff = 1u << 6,
		kAlphaFalloff = 1u << 7,
		kSoftEdges = 1u << 8,
		kPaletteColor = 1u << 9,
		kPaletteAlpha = 1u << 10,
		kLit = 1u << 11,
		kDebugModel = 1u << 12,
		kDebugSource = 1u << 13,
		kSeeThrough = 1u << 14,    // the background is seen bent or blurred
		kBackPass = 1u << 15,      // back/inner wall pass of a two-pass hollow vessel or solid body
		kSolidBackPass = 1u << 16  // second pass of kSolid: internal back-wall reflection & total internal reflection
	};

	inline constexpr const char* kForwardShader = "FO4/Translucency/TranslucentForward.hlsl";
	// The two input layouts of the stock variants below.
	inline constexpr std::string_view kVertexColorDefine = "VC";

	// The stock effect variants TranslucentForward.hlsl stands in for: reflective surfaces, without membranes, multiplied
	// tints, screens, weather and eyes. The flags carry what the variant decides at compile time.
	[[nodiscard]] inline std::optional<std::uint32_t> GetVariantFlags(const engine::ShaderInjectionDefines& a_defines) noexcept
	{
		constexpr std::array<std::string_view, 12> kStockLook{ "MEMBRANE", "MULTBLEND", "MULTBLEND_DECAL", "PREMULTIPLY_ALPHA", "PIPBOY_SCREEN",
			"SKY_OBJECT", "EYE", "UI_MASK_RECTS", "ENVCUBE_RAIN", "ENVCUBE_SNOW", "PARTICLES", "PARTICLE_DISTORTION" };
		constexpr std::array<std::pair<std::string_view, std::uint32_t>, 7> kFlags{ { { "TEXTURE", kBaseTexture }, { "RGB_FALLOFF", kColorFalloff },
			{ "FALLOFF", kAlphaFalloff }, { "SOFT", kSoftEdges }, { "GRAYSCALE_TO_COLOR", kPaletteColor }, { "GRAYSCALE_TO_ALPHA", kPaletteAlpha }, { "LIGHTING", kLit } } };
		if (!a_defines.contains("ENVMAP") || std::ranges::any_of(kStockLook, [&](std::string_view a_define) { return a_defines.contains(a_define); }))
			return std::nullopt;
		std::uint32_t flags = 0;
		for (const auto& [define, flag] : kFlags)
			flags |= a_defines.contains(define) ? flag : 0u;
		return flags;
	}

	// Mirrors cbuffer TranslucencyDraw in FO4/Translucency.hlsli (ABI-checked in tests/ShaderABIChecks.cpp).
	struct alignas(16) DrawCB
	{
		Model Model = Model::kStock;
		std::uint32_t Flags = 0;
		float ReflectionWeight = 1.0f;
		float FacingOpacity = 1.0f;

		float TransmittanceColor[3]{ 1.0f, 1.0f, 1.0f };
		float IndexOfRefraction = 1.5f;

		float Thickness = 1.0f;
		float Dispersion = 0.0f;
		float MaterialAlpha = 1.0f;
		float BackgroundLevels = 0.0f;

		float Roughness = 0.05f;
		float FilmOpacity = 1.0f;     // L2 multiplier on surface dirt/paint film opacity
		float FilmRoughness = -1.0f;  // L2 explicit substrate film roughness [0.04..1]; < 0 uses auto
		float DrawPad = 0.0f;

		vanilla_pbr::PbrMaterialOverride Sidecar;
	};
	static_assert(sizeof(DrawCB) == 128);
}
