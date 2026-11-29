#pragma once
#include "Render/ShaderDefineProvider.h"

namespace cs::features::atmosphere_shader
{
	// The sky shader draws the dome from the atmosphere LUTs and lights the sun, moon, stars and clouds through it.
	inline const engine::ShaderDefineDeclaration kShaderDefines{
		"ATMOSPHERE",
		{ engine::ShaderInjectionTarget::kBsSky }
	};

	inline const engine::RegisterShaderContribution kRegisterShaderContribution{ "Atmosphere", kShaderDefines };
}
