#pragma once
#include "Render/ShaderDefineProvider.h"

namespace cs::features::ssr
{
	inline const engine::ShaderDefineDeclaration kShaderDefines{
		"SCREEN_SPACE_REFLECTIONS",
		{ engine::ShaderInjectionTarget::kBsdfComposite,
			engine::ShaderInjectionTarget::kBsWater,
			engine::ShaderInjectionTarget::kImageSpace }
	};

	inline const engine::RegisterShaderContribution kRegisterShaderContribution{ "ScreenSpaceReflections", kShaderDefines };
}
