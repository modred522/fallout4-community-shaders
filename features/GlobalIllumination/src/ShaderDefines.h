#pragma once
#include "Render/ShaderDefineProvider.h"

namespace cs::features::global_illumination
{
	inline const engine::ShaderDefineDeclaration kShaderDefines{
		"GLOBAL_ILLUMINATION", { engine::ShaderInjectionTarget::kBsdfComposite }
	};

	inline const engine::RegisterShaderContribution kRegisterShaderContribution{ "GlobalIllumination", kShaderDefines };
}
