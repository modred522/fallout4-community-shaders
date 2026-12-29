#pragma once

#include "Feature.h"
#include "PbrMaterialRegistry.h"
#include "ShaderDefines.h"
#include "VanillaPBRSettings.h"

#include <array>
#include <dxgiformat.h>
#include <optional>
#include <winrt/base.h>

struct ID3D11Buffer;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;
struct ID3D11Texture2D;

namespace RE
{
	class BSRenderPass;
	class BSShader;
}

namespace cs::features
{
	class VanillaPBR : public ShaderFeature<vanilla_pbr::kShaderDefines>
	{
	public:
		static VanillaPBR* GetSingleton();
		std::string_view GetName() const override { return "VanillaPBR"; }
		std::string_view GetDisplayName() const override { return "PBR & Parallax"; }
		std::string GetCategory() const override { return FeatureCategories::kMaterials; }
		std::string GetFeatureSummary() const override { return "Unified Metallic-Roughness PBR, sidecar JSON overrides, and 3D parallax height mapping for objects and terrain."; }
		bool Configure(const toml::table&, std::string&) override;
		void Load() override;
		void OnD3D11Ready(IDXGIAdapter*, ID3D11Device*) override;
		void Prepass() override;
		void OnEnabledChanged(bool a_enabled) noexcept override;
		void WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB&) override;
		void DrawSettings() override;
		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }
		std::span<const FeatureDebugView> GetDebugViews() const noexcept override;
		void SetDebugView(std::string_view) noexcept override;
		FullscreenDebugData GetFullscreenDebugData() const noexcept override;
		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(telemetry::Sink&) const override;
		// Split-screen A/B divider position as a fraction of the screen width; empty while the split is off.
		std::optional<float> SplitScreenPosition() const noexcept;

		// Phase P3 Terrain PBR: 32-byte per-draw CB layout lives in PbrMaterialRegistry.h (ABI-checked).
		using TerrainPbrLayerCB = vanilla_pbr::TerrainPbrLayerCB;

		void OnPrepassSetupGeometry(RE::BSShader* a_shader, RE::BSRenderPass* a_pass) noexcept;
		void OnPrepassRestoreGeometry(RE::BSShader* a_shader, RE::BSRenderPass* a_pass) noexcept;

	private:
		bool ValidateInjectionPrerequisites(std::string&) override;
		[[nodiscard]] bool ParallaxShadowsActive() const noexcept;
		void OnPreDeferredComposite();
		void EnsureTerrainLayerBuffers(ID3D11Device* a_device);
		void BindPrepassInputs(ID3D11DeviceContext* a_context) const;
		void BindDirectInputs(ID3D11DeviceContext* a_context) const;
		void BindCompositeInputs(ID3D11DeviceContext* a_context) const;
		settings::LiveSettings<vanilla_pbr::kSchema> _live;
		const vanilla_pbr::Settings& _settings = _live.Get();
		std::atomic_uint32_t _pbrDebugMode{ 0 };
		std::atomic_bool _liveEnvironmentReady{ false };
		std::atomic_bool _releaseGpuResources{ false };
		std::atomic<ID3D11ShaderResourceView*> _overrideSrv{ nullptr };
		ID3D11Device* _device = nullptr;
		winrt::com_ptr<ID3D11Texture2D> _albedoSnapshotTex;
		winrt::com_ptr<ID3D11ShaderResourceView> _albedoSnapshotSRV;
		UINT _albedoSnapW = 0u;
		UINT _albedoSnapH = 0u;
		DXGI_FORMAT _albedoSnapFmt = DXGI_FORMAT_UNKNOWN;
		winrt::com_ptr<ID3D11Buffer> _terrainLayerZeroCB;
		winrt::com_ptr<ID3D11Buffer> _terrainLayerDynamicCB;
		ID3D11Buffer* _activeTerrainLayerCB = nullptr;
		TerrainPbrLayerCB _lastTerrainLayerCB{};
		bool _hasLastTerrainLayerCB = false;
		std::atomic_bool _reloadOverridesQueued{ false };
	};
}
