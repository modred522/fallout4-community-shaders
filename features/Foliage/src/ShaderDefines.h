#pragma once

#include "Render/ShaderDefineProvider.h"

namespace cs::features::foliage_shader
{
	inline const engine::ShaderDefineDeclaration kShaderDefines{
		"FO4_FOLIAGE",
		{
			engine::ShaderInjectionTarget::kDeferredPrepass,
			engine::ShaderInjectionTarget::kBsdfLight,
			engine::ShaderInjectionTarget::kDfTiledLighting,
		}
	};

	inline const engine::RegisterShaderContribution kRegisterShaderContribution{ "Foliage", kShaderDefines };
}
