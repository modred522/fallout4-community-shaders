// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Render/ShaderDefineProvider.h"

namespace cs::features::ray_tracing
{
	inline const engine::ShaderDefineDeclaration kShaderDefines{
		"RAY_TRACING",
		{ engine::ShaderInjectionTarget::kBsdfLight,
			engine::ShaderInjectionTarget::kDfTiledLighting,
			engine::ShaderInjectionTarget::kBsdfComposite,
			engine::ShaderInjectionTarget::kBsWater,
			engine::ShaderInjectionTarget::kEffect }
	};

	inline const engine::RegisterShaderContribution kRegisterShaderContribution{ "RayTracing", kShaderDefines };
}  // namespace cs::features::ray_tracing
