#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "ShaderDefines.h"

namespace cs::features
{
	class ShaderFixes : public ShaderFeature<shader_fixes::kShaderDefines>
	{
	public:
		static ShaderFixes* GetSingleton();

		std::string_view GetName() const override { return "ShaderFixes"; }
		std::string_view GetDisplayName() const override { return "Shader Fixes"; }
		// Core infrastructure: always auto-loaded silently; disable via [features.ShaderFixes] load = false in TOML.
		bool IsCoreInfrastructure() const override { return true; }
		bool IsInMenu() const override { return false; }
		bool IsInFeatureList() const override { return false; }
		bool SupportsEnableToggle() const override { return false; }
		std::string GetCategory() const override { return FeatureCategories::kDisplay; }
		std::string GetFeatureSummary() const override { return "Fixes for bugs in vanilla shaders."; }

		void Load() override;
		void WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4) override;
	};
}
