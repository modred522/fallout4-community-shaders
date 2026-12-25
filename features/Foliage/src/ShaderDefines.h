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

	inline const engine::ShaderDefineDeclaration kVertexShaderDefines{
		"FO4_FOLIAGE_VS",
		{
			engine::ShaderInjectionTarget::kDeferredPrepass,
			engine::ShaderInjectionTarget::kUtility,
		},
		{},
		engine::ShaderInjectionTarget::kCount,
		engine::ShaderStageBit(engine::ShaderStage::kVertex)
	};

	inline const engine::RegisterShaderContribution kRegisterShaderContribution{ "Foliage", kShaderDefines };
	inline const engine::RegisterShaderContribution kRegisterVertexShaderContribution{ "FoliageVS", kVertexShaderDefines };
}
