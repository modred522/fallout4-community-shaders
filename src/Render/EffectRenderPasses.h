#pragma once

#include "Render/RenderHooks.h"

#include "RE/B/BSShaderProperty.h"

#include <cstdint>

namespace RE
{
	class BSEffectShaderProperty;
	class BSGeometry;
	class BSShaderAccumulator;
}

namespace cs::engine
{
	struct EffectRenderPassesCall
	{
		RE::BSEffectShaderProperty* property;
		RE::BSGeometry* geometry;
		std::uint32_t renderMode;
		RE::BSShaderAccumulator* accumulator;
	};

	// Returns true to suppress rendering this effect shader pass (returns an empty RenderPassArray).
	using EffectRenderPassFilterCallback = bool (*)(const EffectRenderPassesCall&);

	// Register in Load/OnPostPostLoad; callbacks run on accumulation threads.
	bool RegisterEffectRenderPassFilter(
		Feature& a_owner,
		EffectRenderPassFilterCallback a_callback,
		HookPriority a_priority = HookPriority::Default);
}
