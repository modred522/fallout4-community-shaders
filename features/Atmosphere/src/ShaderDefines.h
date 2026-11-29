#pragma once
#include "Render/ShaderDefineProvider.h"

namespace cs::features::atmosphere_shader
{
	// The sky shader draws the dome from the atmosphere LUTs and lights the sun, moon, stars and clouds through it;
	// the native fog consumers take the aerial perspective and height fog instead of the stock fog.
	inline const engine::ShaderDefineDeclaration kShaderDefines{
		"ATMOSPHERE",
		{ engine::ShaderInjectionTarget::kBsSky, engine::ShaderInjectionTarget::kBsdfComposite, engine::ShaderInjectionTarget::kEffect,
			engine::ShaderInjectionTarget::kDistantTree, engine::ShaderInjectionTarget::kBsWater }
	};

	inline const engine::RegisterShaderContribution kRegisterShaderContribution{ "Atmosphere", kShaderDefines };
}
