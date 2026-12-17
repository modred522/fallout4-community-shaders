#pragma once
#include "Render/ShaderDefineProvider.h"

namespace cs::features::subsurface_scattering_shader
{
	// Skin feature: the prepass writes the per-draw skin profile and curvature, the light passes shade skin
	// (pre-integrated terminator, native lobe fixes, optional GGX), and the composite consumes the scattering.
	// The fullscreen debug views (curvature, terminator) are drawn by the sun pass.
	inline const engine::ShaderDefineDeclaration kShaderDefines{
		"SUBSURFACE_SCATTERING", { engine::ShaderInjectionTarget::kDeferredPrepass, engine::ShaderInjectionTarget::kBsdfLight, engine::ShaderInjectionTarget::kDfTiledLighting, engine::ShaderInjectionTarget::kBsdfComposite },
		"SUBSURFACE_SCATTERING_FULLSCREEN_DEBUG", engine::ShaderInjectionTarget::kCount, 0, { engine::ShaderInjectionTarget::kBsdfLight, engine::ShaderInjectionTarget::kDeferredPrepass }
	};

	inline const engine::RegisterShaderContribution kRegisterShaderContribution{ "Skin", kShaderDefines };
}
