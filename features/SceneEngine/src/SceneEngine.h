#pragma once

#include "DistantGrassPass.h"
#include "DistantNanitePass.h"
#include "DynamicVisibilityThrottle.h"
#include "Feature.h"
#include "FeatureCategories.h"
#include "GBufferBatchPass.h"
#include "HavokBatchOptimizer.h"
#include "MaterialBucketPool.h"
#include "Render/D3D12/RayTracingScene.h"
#include "SceneEngineSettings.h"
#include "ShadowBatchPass.h"
#include "VanillaVramGovernor.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

namespace RE
{
	class BSShadowDirectionalLight;
}

namespace cs::features
{
	class SceneEngine : public Feature
	{
	public:
		static SceneEngine* GetSingleton();

		std::string_view GetName() const override { return "SceneEngine"; }
		std::string_view GetDisplayName() const override { return "Scene Engine"; }
		std::string GetCategory() const override { return FeatureCategories::kUtility; }
		std::string GetFeatureSummary() const override
		{
			return "GPU-driven 64-triangle cluster Z-prepass, Unified PBR G-Buffer, 3-cascade sun shadows, shared Hi-Z, and Havok physics batching.";
		}

		// Signed off through Phase G1-G7 (AE + OG 1.10.163); inherits DefaultEnabled() == true when loaded.
		bool DefaultEnabled() const override { return true; }

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void OnDataLoaded() override;
		void OnD3D11Ready(IDXGIAdapter* a_adapter, ID3D11Device* a_device) override;
		void WriteSharedData(render::SharedFeatureDataCB& a_data, render::FO4SharedDataCB& a_fo4) override;
		void OnEnabledChanged(bool a_enabled) noexcept override;
		void OnRuntimeQuarantined(std::string_view a_stage, std::string_view a_detail) noexcept override;
		void DrawSettings() override;
		bool ReloadShaders(std::string& a_error) override;
		std::span<const FeatureDebugView> GetDebugViews() const noexcept override;
		void SetDebugView(std::string_view a_view) noexcept override;

		[[nodiscard]] render::d3d12::RayTracingScene& GetRayTracingScene() noexcept { return _rtScene; }
		[[nodiscard]] const render::d3d12::RayTracingScene& GetRayTracingScene() const noexcept { return _rtScene; }
		// Phase D2: RayTracing demands active BLAS/TLAS + single-batch driving + static shadow cache release (64 MiB saved).
		void SetExternalDxrDemand(bool a_needScene, bool a_driveSingleBatch, bool a_suppressStaticShadowCache) noexcept;
		[[nodiscard]] bool TryGetSnanSceneDescriptor(render::d3d12::SnanSceneDescriptor& a_out) const noexcept;
		[[nodiscard]] render::d3d12::RtDebugViewMode GetDxrDebugMode() const noexcept
		{
			return static_cast<render::d3d12::RtDebugViewMode>(_dxrDebugMode.load(std::memory_order_relaxed));
		}

		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink& a_sink) const override;
		std::uint64_t EstimateVramBytes() const noexcept override;

		// Phase G3b decoupled sibling bridges (no-op when SceneEngine or the respective sub-feature is disabled).
		void InjectDistantGiRegion(
			ID3D11DeviceContext* a_context,
			const scene_engine::GiRegionInjectionDesc& a_desc,
			ID3D11UnorderedAccessView* a_solidBricksUAV,
			ID3D11UnorderedAccessView* a_foliageBricksUAV,
			ID3D11UnorderedAccessView* a_surfaceAlbedoUAV) noexcept;
		void DrawDistantGiSunShadow(
			ID3D11DeviceContext* a_context,
			ID3D11DepthStencilView* a_dsv,
			std::uint32_t a_resolution,
			const std::array<float, 3>& a_sunOrigin,
			const std::array<float, 3>& a_sunRight,
			const std::array<float, 3>& a_sunUp,
			const std::array<float, 3>& a_sunDepth,
			float a_halfExtent,
			float a_halfDepth) noexcept;
		void RenderDistantCubemapProxy(
			ID3D11DeviceContext* a_context,
			const engine::WorldCameraRecord& a_camera,
			std::uint32_t a_cubemapSize,
			bool a_forceRefresh,
			ID3D11UnorderedAccessView* a_capturePosUAV,
			ID3D11UnorderedAccessView* a_captureColUAV) noexcept;

		using Settings = scene_engine::Settings;

	private:
		SceneEngine() = default;

		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }

		void OnPreDeferredPrePass();
		void OnPostWorldZPrepass();
		void OnPostWorldPrepassBatches();
		void OnPostDeferredPrePass();
		void OnPostTonemap();
		void OnSunShadowStaticPass(RE::BSShadowDirectionalLight& a_light, std::uint32_t a_effectiveMask);
		void ApplyPrevisBypass(bool a_enable) noexcept;
		void DisableAllSubsystems(bool a_releaseGpu) noexcept;

		settings::LiveSettings<scene_engine::kSchema> _live;
		const Settings& _settings = _live.Get();

		scene_engine::ShadowBatchPass _shadowPass;
		scene_engine::MaterialBucketPool _materialBuckets;
		scene_engine::GBufferBatchPass _gbufferPass;
		scene_engine::DistantNanitePass _distantNanitePass;
		scene_engine::DistantGrassPass _distantGrassPass;
		scene_engine::VanillaVramGovernor _vramGovernor;
		render::d3d12::RayTracingScene _rtScene;
		std::atomic<std::uint32_t> _dxrDebugMode{ 0u };

		bool _wasActive = false;
		bool _lastDxrSceneActive = false;
		std::atomic_bool _externalDxrNeedScene{ false };
		std::atomic_bool _externalDxrSingleBatch{ false };
		std::atomic_bool _externalSuppressShadowCache{ false };
		bool _lastGBufferActive = false;
		bool _lastDistantNaniteActive = false;
		bool _lastDistantShadowsActive = false;
		bool _lastDistantGrassActive = false;
		bool _lastStaticPromotion = false;
		bool _lastTexArrayEnabled = true;
		std::int32_t _lastTexArrayBudget = 256;
		bool _previsBypassApplied = false;
		bool _savedPrevisTempDisabled = false;
		std::atomic_bool _registrationsReady{ false };
	};
}
