#pragma once
#include "Render/ShaderDefineProvider.h"

namespace cs::features::global_illumination
{
	inline const engine::ShaderDefineDeclaration kShaderDefines{
		"GLOBAL_ILLUMINATION", { engine::ShaderInjectionTarget::kBsdfComposite, engine::ShaderInjectionTarget::kDfTiledLighting, engine::ShaderInjectionTarget::kBsdfLight }
	};

	inline const engine::RegisterShaderContribution kRegisterShaderContribution{ "GlobalIllumination", kShaderDefines };
}
