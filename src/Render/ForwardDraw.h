#pragma once

#include "Render/ShaderInjectionTargets.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

struct ID3D11Device;
struct ID3D11DeviceContext;

namespace RE
{
	class BSRenderPass;
	class BSShaderAccumulator;
}

namespace cs
{
	class Feature;
}

namespace cs::render::forward_draw
{
	// Mirrors Permutation::ExtraFlags in FO4\Permutation.hlsli (the bits upstream uses for the same meanings).
	enum ExtraFlags : std::uint32_t
	{
		kInWorld = 1u << 0,
		// Sky draws only: the host's sky reflection cube capture (engine::GetSkyReflectionCubeCapture).
		kInReflection = 1u << 1,
		// Sky draws only: the sun's disc billboard and the moons' billboards (engine::ClassifySkyGeometry), which the
		// sky shader's TEX technique draws alike.
		kIsSun = 1u << 4,
		kIsMoon = 1u << 11
	};

	// Mirrors cbuffer PerShader in FO4\Permutation.hlsli.
	struct alignas(16) ForwardDrawCB
	{
		std::uint32_t ExtraShaderDescriptor = 0;
		float EffectRadius = 0.0f;
		std::uint32_t PerShaderPad[2]{};
	};
	static_assert(sizeof(ForwardDrawCB) == 16);

	inline constexpr std::array kTargets{ engine::ShaderInjectionTarget::kEffect, engine::ShaderInjectionTarget::kBsWater, engine::ShaderInjectionTarget::kBsSky };

	[[nodiscard]] constexpr bool Covers(engine::ShaderInjectionTarget a_target) noexcept
	{
		for (const auto target : kTargets) {
			if (target == a_target)
				return true;
		}
		return false;
	}

	struct Draw
	{
		RE::BSRenderPass* pass = nullptr;
		bool inWorld = false;
		float effectRadius = 0.0f;
	};

	using Observer = void (*)(const Draw&);
	// Startup only; runs before the engine SetupGeometry of effect and water draws, quarantined.
	void Subscribe(Feature* a_owner, std::string_view a_label, Observer a_observer);
	// The effect, water or sky draw being set up on this thread; null between draws.
	[[nodiscard]] const Draw* Current() noexcept;

	void Install();
	void Initialize(ID3D11Device* a_device);
	void BindDescriptor(ID3D11DeviceContext* a_context) noexcept;
}
