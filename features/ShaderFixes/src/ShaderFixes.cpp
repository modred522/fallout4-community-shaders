#include "ShaderFixes.h"

#include "../../../package/Shaders/FO4/ShaderFixesFlags.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/SharedDataLayout.h"

namespace cs::features
{
	namespace
	{
		struct AutoRegister
		{
			AutoRegister() { cs::FeatureManager::Get().Register(ShaderFixes::GetSingleton()); }
		} autoRegister;
	}

	ShaderFixes* ShaderFixes::GetSingleton()
	{
		static ShaderFixes instance;
		return &instance;
	}

	void ShaderFixes::Load()
	{
		if (!cs::engine::RegisterFeatureShaderBindings(*this)) {
			FailLoad("Shader Fixes shader contribution registration failed.");
			return;
		}
		_registrationsReady.store(true, std::memory_order_release);
	}

	void ShaderFixes::WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4)
	{
		// Operational means every MRT3 writer and reader target runs injected.
		if (IsInjectionOperational())
			a_fo4.ShaderFixesFlags = ShaderFixesFlags::EncodedHairDirection;
	}
}
