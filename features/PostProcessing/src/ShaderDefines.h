#pragma once
#include "Render/ShaderDefineProvider.h"

namespace cs::features::post_processing_shader
{
	// ISHDR's tonemap reads the feature's exposure, bloom and grading LUT.
	inline const engine::ShaderDefineDeclaration kShaderDefines{
		"POSTPROCESS",
		{ engine::ShaderInjectionTarget::kImageSpace }
	};

	inline const engine::RegisterShaderContribution kRegisterShaderContribution{ "PostProcessing", kShaderDefines };
}
