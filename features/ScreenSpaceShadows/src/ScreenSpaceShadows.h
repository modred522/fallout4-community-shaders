#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "Render/Extent.h"
#include "Render/ShaderVariantCompilation.h"
#include "ScreenSpaceShadowsResources.h"
#include "ScreenSpaceShadowsSettings.h"
#include "ShaderDefines.h"
#include "Utils/CSBuffer.h"

#include <atomic>
#include <cstdint>
#include <memory>

#include <winrt/base.h>

namespace cs::features
{
	class ScreenSpaceShadows : public ShaderFeature<sss::kShaderDefines>
	{
	public:
		static ScreenSpaceShadows* GetSingleton();

		std::string_view GetName() const override { return "ScreenSpaceShadows"; }
		std::string_view GetDisplayName() const override { return "Screen Space Shadows"; }
		std::string_view GetHostFeature() const override { return "PhysicalShadows"; }
		std::string GetCategory() const override { return FeatureCategories::kLighting; }
		std::string GetFeatureSummary() const override { return "Detailed screen-space contact shadows."; }

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void Prepass() override;
		void OnD3D11Ready(IDXGIAdapter* a_adapter, ID3D11Device* a_device) override;
		void DrawSettings() override;
		void WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4) override;

		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink& a_sink) const override;
		std::span<const FeatureDebugView> GetDebugViews() const noexcept override;
		void SetDebugView(std::string_view a_view) noexcept override;
		// Phase O1-2: When DXR 1.1 RT Sun Shadows owns directional shadows, skip Bend SSS raymarch & free mask VRAM.
		void SetExternalSunShadowOverride(bool a_active) noexcept;

		ExternalOverrideInfo GetExternalOverride() const noexcept override
		{
			if (!_externalRtOverride.load(std::memory_order_acquire))
				return {};
			return {
				.scope = ExternalOverrideScope::kFull,
				.ownerFeature = "RayTracing",
				.shortTag = "RT",
				.badgeEn = "RT Active",
				.badgeZh = "由光追接管",
				.reasonEn = "Ray Tracing sun shadows are active, so Contact Shadows are paused automatically at zero cost. Settings below remain editable and resume if RT sun shadows are turned off.",
				.reasonZh = "当前已开启硬件光追太阳阴影，接触阴影已自动休眠（零开销）。下方参数仍可自由调整，关闭光追太阳阴影后立即恢复生效。",
			};
		}

		using Settings = sss_settings::Settings;

	private:
		struct alignas(16) RaymarchCB
		{
			float LightCoordinate[4];
			int WaveOffset[2];
			float FarDepthValue;
			float NearDepthValue;
			float InvDepthTextureSize[2];
			float DynamicRes[2];
			Settings settings;
		};
		static_assert(sizeof(RaymarchCB) == 80);
		static_assert(offsetof(RaymarchCB, settings) == 48);

		ScreenSpaceShadows() = default;

		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }
		void OnPreDeferredLights();
		void BindShadowMask(ID3D11DeviceContext* a_context);
		bool EnsureResources();
		void PublishRequiredMaskExtent(render::Extent a_required);
		bool TryGetMaskExtents(
			render::Extent& a_required,
			render::Extent& a_allocation) const;
		void CreateMaskTexture(std::uint32_t a_width, std::uint32_t a_height);
		std::uint32_t GetScaledSampleCount() const;
		ID3D11ComputeShader* GetComputeRaymarch();
		FeatureDebugTexture GetShadowMaskDebugTexture() const;

		settings::LiveSettings<sss_settings::kSchema> _live;
		const Settings& _settings = _live.Get();
		std::atomic_bool _resourcesReady{ false };
		std::atomic_uint32_t _dispatchedLastFrame{ 0 };
		std::atomic_bool _maskBound{ false };
		std::atomic_bool _externalRtOverride{ false };
		std::atomic_bool _debugPreviewEnabled{ false };
		std::atomic<float> _sunX{ 0.0f };
		std::atomic<float> _sunY{ 0.0f };
		std::atomic<float> _sunZ{ 0.0f };
		std::atomic<float> _lightX{ 0.0f };
		std::atomic<float> _lightY{ 0.0f };
		std::atomic<float> _clipW{ 0.0f };
		std::atomic_uint32_t _requiredMaskWidthTelemetry{ 0 };
		std::atomic_uint32_t _requiredMaskHeightTelemetry{ 0 };
		bool _resourceInitFailed = false;
		bool _realMaskReadyForDraw = false;
		ID3D11Device* _deviceIdentity = nullptr;
		render::Extent _requiredMaskExtent;

		std::unique_ptr<cs::buffer::ConstantBuffer> _raymarchCB;
		std::unique_ptr<cs::buffer::Texture2D> _maskTexture;
		winrt::com_ptr<ID3D11SamplerState> _pointBorderSampler;
		std::shared_ptr<engine::ShaderVariantCompilationCache> _raymarchCompiler;
		std::shared_ptr<engine::ShaderVariantCompilationHandle> _raymarchPending;
		winrt::com_ptr<ID3D11ComputeShader> _raymarchCS;
		std::uint32_t _allocWidth = 0;
		std::uint32_t _allocHeight = 0;
		std::uint32_t _requestedSampleCount = 0;
	};
}
