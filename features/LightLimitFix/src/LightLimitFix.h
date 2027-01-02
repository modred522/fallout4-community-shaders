#pragma once

#include "Feature.h"
#include "LightData.h"
#include "LightLimitFixSettings.h"
#include "ShaderDefines.h"

#include <atomic>
#include <span>

struct ID3D11Buffer;
struct ID3D11ShaderResourceView;

namespace cs::features
{
	class LightLimitFix : public ShaderFeature<light_limit_fix::kShaderDefines>
	{
	public:
		static LightLimitFix* GetSingleton();
		std::string_view GetName() const override { return "LightLimitFix"; }
		std::string_view GetDisplayName() const override { return "Light Limit Fix"; }
		std::string_view GetHostFeature() const override { return "ScreenSpaceGI"; }
		bool SupportsEnableToggle() const override { return false; }
		std::string GetCategory() const override { return FeatureCategories::kLighting; }
		std::string GetFeatureSummary() const override
		{
			return "Every nearby light on effects and water; inverse-square falloff for authored lights.";
		}
		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void OnDataLoaded() override;
		void OnPostPostLoad() override;
		void OnRuntimeQuarantined(std::string_view, std::string_view) noexcept override;
		void OnEnabledChanged(bool a_enabled) noexcept override;
		void Prepass() override;
		void WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4) override;
		void OnD3D11Ready(IDXGIAdapter*, ID3D11Device*) override;
		std::span<const FeatureDebugView> GetDebugViews() const noexcept override;
		void SetDebugView(std::string_view a_view) noexcept override;
		void DrawSettings() override;
		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }
		// Applies at the next launch: the boot value gates light creation.
		bool DeriveUnauthoredLights() const noexcept { return _settings.deriveUnauthoredLights; }
		// This frame's clusters for other features' compute passes: cones, lights, light list and grid (t34-t37),
		// local shadow data and maps (t102-t103), the strict-light constants (b3). False before the grid is built.
		bool GetClusterViews(ID3D11ShaderResourceView* (&a_grid)[4], ID3D11ShaderResourceView* (&a_shadows)[2], ID3D11Buffer*& a_strict) const noexcept;
		// View-invariant (non-frustum-culled) world-space local lights for GI surface relighting: cones [0], lights [1].
		bool GetWorldLightViews(ID3D11ShaderResourceView* (&a_views)[2], ID3D11ShaderResourceView* (&a_shadows)[2], std::uint32_t& a_count) const noexcept;
		// Phase D2: Zero-copy CPU snapshot of the current frame's world-space local lights & cones for DXR 1.1 upload.
		bool GetWorldLightsCpu(
			std::span<const light_limit_fix::LightData>& a_lights,
			std::span<const light_limit_fix::ConeData>& a_cones) const noexcept;
		std::uint32_t GetGatheredLightCount() const noexcept;
		light_limit_fix::LocalShadowConfig GetLocalShadowConfig() const noexcept;
		void DrawFailLoadMessage() override { DrawSettings(); }
		std::string GetStartupNotice() const override;
		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink& a_sink) const override;
		void OnRequiredVariantsFailed(std::string_view a_reason) noexcept;
		bool ReenqueueRequiredVariants() noexcept;

	private:
		bool PrepareInjectionVariants(std::string& a_error) override;
		LightLimitFix() { PublishSettings(); }
		void PublishSettings() noexcept;

		settings::LiveSettings<light_limit_fix::kSchema> _live{ { .finalize = [this](const light_limit_fix::Settings&) { PublishSettings(); } } };
		const light_limit_fix::Settings& _settings = _live.Get();
		std::atomic_bool _enableLocalShadows;
		std::atomic<std::uint32_t> _localShadowSlots, _localShadowResolution, _localShadowSamples;
		std::atomic<float> _localShadowFilterScale;
	};
}
