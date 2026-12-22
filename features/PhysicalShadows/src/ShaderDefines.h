#pragma once
#include "Render/ShaderDefineProvider.h"

namespace cs::features::physical_shadows
{
	inline const engine::ShaderDefineDeclaration kShaderDefines{
		"PHYSICAL_SHADOWS", { engine::ShaderInjectionTarget::kBsdfLight }
	};

	inline const engine::RegisterShaderContribution kRegisterShaderContribution{ "PhysicalShadows", kShaderDefines };
}
