#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "FoliageSettings.h"
#include "ShaderDefines.h"

#include <string>

namespace cs::features
{
	class Foliage : public ShaderFeature<foliage_shader::kShaderDefines>
	{
	public:
		static Foliage* GetSingleton();

		std::string_view GetName() const override { return "Foliage"; }
		std::string_view GetDisplayName() const override { return "Next-Gen Foliage"; }
		std::string GetCategory() const override { return FeatureCategories::kMaterials; }
		std::string GetFeatureSummary() const override
		{
			return "Physically based foliage optics: UE 5.7 TwoSidedBxDF per-pixel leaf translucency (BC7 _s.B + vanilla BC5 fallback), anti-flicker coverage alpha-test, canopy AO decoupling, and world-space autumn leaf variation.";
		}

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void DrawSettings() override;
		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink& a_sink) const override;
		void WriteSharedData(render::SharedFeatureDataCB& a_feature, render::FO4SharedDataCB& a_fo4) override;

		using Settings = foliage::Settings;

	private:
		Foliage() = default;

		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }

		settings::LiveSettings<foliage::kSchema> _live;
		const Settings& _settings = _live.Get();
	};
}
