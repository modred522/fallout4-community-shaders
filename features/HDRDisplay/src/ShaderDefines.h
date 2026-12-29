#pragma once
#include "Render/ShaderDefineProvider.h"

namespace cs::features::hdr_display_shader
{
	// Imagespace branches on HDR at run time; UI effects clamp for fp16 RT0.
	inline const engine::ShaderDefineDeclaration kShaderDefines{
		"HDR_OUTPUT",
		{ engine::ShaderInjectionTarget::kImageSpace, engine::ShaderInjectionTarget::kEffect }
	};

	inline const engine::RegisterShaderContribution kRegisterShaderContribution{ "HDRDisplay", kShaderDefines };

	inline const engine::ScopedShaderDefine kDepthOfFieldSource{
		.name = "CLAMP_PAPER_WHITE",
		.target = engine::ShaderInjectionTarget::kImageSpace,
		.source = "ISHDR",
		.owner = &kShaderDefines
	};

	inline const engine::RegisterScopedShaderDefine kRegisterDepthOfFieldSource{ kDepthOfFieldSource };
}
