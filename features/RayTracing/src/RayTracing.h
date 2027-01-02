// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "RayTracingSettings.h"
#include "RtDenoiser.h"
#include "ShaderDefines.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

namespace cs::features
{
	// Phase D2: Pure GPL-3.0 DXR 1.1 Real-Time Ray Tracing Suite (Sun/Local Shadows, Multi-Bounce RTGI,
	// GGX VNDF RT Reflections, and SM6.6 Bindless Real-Time Denoiser).
	// Strictly DefaultEnabled() == false (0.000 ms / 0 MiB when OFF; zero default visual changes).
	class RayTracing : public ShaderFeature<ray_tracing::kShaderDefines>
	{
	public:
		static RayTracing* GetSingleton();

		std::string_view GetName() const override { return "RayTracing"; }
		std::string_view GetDisplayName() const override { return "Ray Tracing (DXR 1.1)"; }
		std::string GetCategory() const override { return FeatureCategories::kLighting; }
		std::string GetFeatureSummary() const override
		{
			return "Hardware DXR 1.1 sun/local soft shadows, multi-bounce RTGI radiance cache, and GGX reflections on the unified D3D12 channel.";
		}

		// Rule 3: Strictly default OFF until full Phase D2 visual & performance sign-off.
		bool DefaultEnabled() const override { return false; }

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void OnD3D11Ready(IDXGIAdapter* a_adapter, ID3D11Device* a_device) override;
		void OnEnabledChanged(bool a_enabled) noexcept override;
		void OnRuntimeQuarantined(std::string_view a_stage, std::string_view a_detail) noexcept override;
		void WriteSharedData(render::SharedFeatureDataCB& a_shared, render::FO4SharedDataCB& a_fo4) override;
		void DrawSettings() override;
		bool ReloadShaders(std::string& a_error) override;

		std::span<const FeatureDebugView> GetDebugViews() const noexcept override;
		void SetDebugView(std::string_view a_view) noexcept override;

		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink& a_sink) const override;
		std::uint64_t EstimateVramBytes() const noexcept override { return _denoiser.GetTotalVramBytes(); }

		using Settings = ray_tracing::Settings;

	private:
		RayTracing() = default;

		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }

		void OnPreDeferredLights();
		void OnPreDeferredComposite();
		void OnPreImagespace();
		void OnPostTonemap();
		void BindForwardConsumer(ID3D11DeviceContext* a_context) const noexcept;
		void BindDeferredOutputs(ID3D11DeviceContext* a_context, bool a_forComposite) const noexcept;
		void SyncMutualExclusion(bool a_sun, bool a_local, bool a_gi, bool a_refl, bool a_needScene) noexcept;
		void DisableAndReleaseGpu() noexcept;
		void EvaluateVramGuard(Settings& a_effective) noexcept;

		settings::LiveSettings<ray_tracing::kSchema> _live;
		const Settings& _settings = _live.Get();

		ray_tracing::RtDenoiser _denoiser;
		ray_tracing::RtPassOutputs _lastOutputs{};

		std::atomic_bool _activeLastFrame{ false };
		std::atomic<std::uint32_t> _uiDebugView{ 0u };
		std::atomic<std::uint32_t> _vramGuardLevel{ 0u };  // 0 = Normal, 1 = Auto-HalfRes (>91%), 2 = Shed Refl (>96%), 3 = Emergency Suspend (>=99%)

		bool _dxrSupported = false;
		bool _initFailed = false;
		bool _overridesApplied = false;
		bool _lastSunOverride = false;
		bool _lastGiOverride = false;
		bool _lastReflOverride = false;
		bool _lastSceneDemand = false;
		bool _lastNeedPrevSceneColor = false;
		std::uint64_t _pendingCompositeFence12To11 = 0;
		bool _lastInInterior = false;
		std::uint32_t _lastCellOrWorldId = 0;
		DirectX::XMFLOAT4 _lastRtParams0{ 0.0f, 0.0f, 0.0f, 0.0f };
		std::uint32_t _lastSunShadowFlags = 0;
		std::uint32_t _lastSsrFlags = 0;
		double _lastVramUsageMiB = 0.0;
		double _lastVramBudgetMiB = 0.0;
		std::uint32_t _sustainedBudgetPressureFrames = 0u;
		std::uint32_t _l3EmergencyFrames = 0u;
		bool _l3Suspended = false;
		float _l3RecoverySec = 0.0f;
		bool _hasVramTickTime = false;
		std::chrono::steady_clock::time_point _lastVramTickTime{};
		std::chrono::steady_clock::time_point _lastCellSwitchTime{};
		float _l2PressureSec = 0.0f;
		float _reflGuardWeight = 1.0f;
	};
}  // namespace cs::features
