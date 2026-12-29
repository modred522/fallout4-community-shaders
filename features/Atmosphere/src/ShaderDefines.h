#pragma once
#include "Render/ShaderDefineProvider.h"

namespace cs::features::atmosphere_shader
{
	// The sky shader draws the dome from the atmosphere LUTs and lights the sun, moon, stars and clouds through it;
	// the native fog consumers take the aerial perspective and height fog instead of the stock fog.
	inline const engine::ShaderDefineDeclaration kShaderDefines{
		"ATMOSPHERE",
		{ engine::ShaderInjectionTarget::kBsSky, engine::ShaderInjectionTarget::kBsdfComposite, engine::ShaderInjectionTarget::kEffect,
			engine::ShaderInjectionTarget::kDistantTree, engine::ShaderInjectionTarget::kBsWater }
	};

	// Volumetric cloud shadows on deferred surfaces, water, and lit effects (t25 CloudShadowsTexture, directly bound from VolumetricClouds).
	inline const engine::ShaderDefineDeclaration kCloudShadowsDefines{
		"CLOUD_SHADOWS",
		{ engine::ShaderInjectionTarget::kBsdfLight, engine::ShaderInjectionTarget::kBsWater, engine::ShaderInjectionTarget::kEffect }
	};

	inline const engine::RegisterShaderContribution kRegisterShaderContribution{ "Atmosphere", kShaderDefines };
	inline const engine::RegisterShaderContribution kRegisterCloudShadowsContribution{ "AtmosphereCloudShadows", kCloudShadowsDefines };
}
