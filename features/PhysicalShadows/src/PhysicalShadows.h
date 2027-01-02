#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "PhysicalShadowsSettings.h"
#include "Render/Extent.h"
#include "Render/FullscreenPass.h"
#include "ShaderDefines.h"
#include "Utils/CSBuffer.h"

#include <DirectXMath.h>
#include <d3d11.h>
#include <winrt/base.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace RE
{
	class BSShadowDirectionalLight;
}

namespace cs::features
{
	class PhysicalShadows : public ShaderFeature<physical_shadows::kShaderDefines>
	{
	public:
		static PhysicalShadows* GetSingleton();

		std::string_view GetName() const override { return "PhysicalShadows"; }
		std::string_view GetDisplayName() const override { return "Physical Shadows"; }
		std::string GetCategory() const override { return FeatureCategories::kLighting; }
		std::string GetFeatureSummary() const override
		{
			return "Resolution-independent physical PCSS sun/moon shadows with RPDB, normal-offset bias, and tile early-out.";
		}

		// Signed off as default ON in phase review physical_shadows_s1_s4.
		bool DefaultEnabled() const override { return true; }

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void OnD3D11Ready(IDXGIAdapter* a_adapter, ID3D11Device* a_device) override;
		void DrawSettings() override;
		void WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4) override;
		bool ReloadShaders(std::string& a_error) override;

		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink& a_sink) const override;
		std::uint64_t EstimateVramBytes() const noexcept override { return _allocatedVramBytes.load(std::memory_order_relaxed); }
		std::span<const FeatureDebugView> GetDebugViews() const noexcept override;
		void SetDebugView(std::string_view a_view) noexcept override;
		// Phase D2a: When DXR RT Sun Shadows takes ownership of t48 PhysicalShadowMask, skip D3D11 PCSS and free targets.
		void SetExternalSunShadowOverride(bool a_active) noexcept;
		// Phase O3-4: When DXR ortho sun cascades own SunCascadeMirror/Array, bypass vanilla BSShadowDirectionalLight 100%.
		void SetExternalSunCascadeBypass(bool a_active) noexcept;

		ExternalOverrideInfo GetExternalOverride() const noexcept override
		{
			if (!_externalRtOverride.load(std::memory_order_acquire))
				return {};
			if (_settings.LocalAndFocusShadows) {
				return {
					.scope = ExternalOverrideScope::kPartial,
					.ownerFeature = "RayTracing",
					.shortTag = "RT",
					.badgeEn = "Local Only · RT",
					.badgeZh = "太阳由光追接管",
					.reasonEn = "Ray Tracing is handling sun/moon shadows and cascades; Physical Shadows keeps softening local lamp and character focus shadows. Sun shadow settings stay editable and resume if RT sun shadows are turned off.",
					.reasonZh = "太阳/月亮阴影与级联当前已由硬件光追接管，本模块的局部灯光与人物特写软阴影仍在生效。太阳阴影参数仍可调整，关闭光追太阳阴影后立即恢复。",
				};
			}
			return {
				.scope = ExternalOverrideScope::kFull,
				.ownerFeature = "RayTracing",
				.shortTag = "RT",
				.badgeEn = "RT Active",
				.badgeZh = "由光追接管",
				.reasonEn = "Ray Tracing sun shadows are active, so Physical Shadows is paused automatically at zero cost. Settings below remain editable and resume if RT sun shadows are turned off.",
				.reasonZh = "太阳/月亮阴影与级联当前已由硬件光追接管，本模块已自动休眠（零开销）。参数仍可自由调整，关闭光追太阳阴影后立即恢复生效。",
			};
		}

		using Settings = physical_shadows::Settings;

	private:
		struct alignas(16) SunShadowCB
		{
			DirectX::XMFLOAT4X4 WorldToShadow[3];
			DirectX::XMFLOAT4 CascadeMetrics[3];
			DirectX::XMFLOAT4 CascadeViewportUV[3];
			DirectX::XMFLOAT4 SplitDistances;
			DirectX::XMFLOAT4 LightDirAndMap;
			DirectX::XMFLOAT4 FilterParams;
			DirectX::XMFLOAT4 BiasAndBlend;
			std::uint32_t RenderDims[4];
		};
		static_assert(sizeof(SunShadowCB) == 368);

		struct alignas(16) BilateralCB
		{
			DirectX::XMFLOAT4 BilateralParams;  // x = maxPenumbraMeters, y = bilateralStrength, z = maxRadiusPx, w = 0
			std::uint32_t RenderDims[4];
		};
		static_assert(sizeof(BilateralCB) == 32);

		struct alignas(16) DebugOverlayCB
		{
			DirectX::XMFLOAT4 SplitDistances;
			DirectX::XMFLOAT4 Params;  // x = maxPenumbraMeters, y = cascadeBlendFraction, z = cascadeCount, w = debugView
			std::uint32_t RenderDims[4];
		};
		static_assert(sizeof(DebugOverlayCB) == 48);

		PhysicalShadows() = default;

		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }
		static std::uint32_t PreSunShadowAccumulateStatic(RE::BSShadowDirectionalLight& a_light) noexcept;
		static std::uint32_t FilterSunShadowMaskStatic(RE::BSShadowDirectionalLight& a_light, std::uint32_t a_mask) noexcept;
		static void PostSunShadowRenderStatic(RE::BSShadowDirectionalLight& a_light, std::uint32_t a_effectiveMask) noexcept;
		std::uint32_t PreSunShadowAccumulate(RE::BSShadowDirectionalLight& a_light) noexcept;
		std::uint32_t FilterSunShadowMask(RE::BSShadowDirectionalLight& a_light, std::uint32_t a_mask) noexcept;
		void PostSunShadowRender(RE::BSShadowDirectionalLight& a_light, std::uint32_t a_effectiveMask) noexcept;
		bool ShouldSkipCascade2(const RE::BSShadowDirectionalLight& a_light) const noexcept;
		bool EnsureCachedCascade2Target(ID3D11Texture2D* a_engineTex) noexcept;
		void InvalidateCascade2Cache() noexcept;
		void OnPreDeferredLights();
		void BindForwardConsumer(ID3D11DeviceContext* a_context) const noexcept;
		void Produce();
		void DrawDebugOverlay();
		bool CompileShaders(std::string* a_error = nullptr);
		bool EnsureTargets(std::uint32_t a_width, std::uint32_t a_height);
		void ReleaseTargets(bool a_alsoReleaseCascade2) noexcept;
		void RefreshVramEstimate() noexcept;
		FeatureDebugTexture GetMaskPreviewTexture() const;

		settings::LiveSettings<physical_shadows::kSchema> _live;
		const Settings& _settings = _live.Get();

		std::atomic_bool _resourcesReady{ false };
		std::atomic_bool _shadersReady{ false };
		std::atomic_bool _activeLastFrame{ false };
		std::atomic_bool _externalRtOverride{ false };
		std::atomic_bool _externalCascadeBypass{ false };
		std::atomic_bool _previewEnabled{ false };
		std::atomic_uint32_t _lastCascadeCount{ 0 };
		std::atomic_uint32_t _lastMapSize{ 0 };
		std::atomic_uint32_t _lastWidth{ 0 };
		std::atomic_uint32_t _lastHeight{ 0 };
		std::atomic_uint32_t _uiDebugView{ 0 };
		std::atomic_uint64_t _cachedC2Hits{ 0 };
		std::atomic_uint64_t _cachedC2Refreshes{ 0 };
		std::atomic_uint64_t _allocatedVramBytes{ 0 };

		struct CachedCascade2State
		{
			bool valid = false;
			bool skippedAccumulate = false;
			bool bypassedAllAccumulate = false;
			bool pendingAccumulateDrain = false;
			ID3D11Texture2D* sourceTex = nullptr;
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			std::uint32_t framesSinceRefresh = 0;
			float worldToShadow[4][4]{};
			float worldUnitsPerTexel = 0.0f;
			std::int32_t viewport[4]{};
			float splitEnd = 0.0f;
			DirectX::XMFLOAT3 lightDir{};
			DirectX::XMFLOAT3 camTranslate{};
			float frustumExtentX = 0.0f;
			float frustumExtentY = 0.0f;
			winrt::com_ptr<ID3D11Texture2D> texture;
		} _c2Cache;

		bool _producedThisFrame = false;
		DirectX::XMFLOAT4 _lastSplitDistances{};
		std::uint32_t _lastProducedCascadeCount = 0;
		ID3D11Device* _deviceIdentity = nullptr;
		std::uint32_t _allocWidth = 0;
		std::uint32_t _allocHeight = 0;

		std::unique_ptr<cs::buffer::ConstantBuffer> _sunShadowCB;
		std::unique_ptr<cs::buffer::ConstantBuffer> _bilateralCB;
		std::unique_ptr<cs::buffer::ConstantBuffer> _debugOverlayCB;
		std::unique_ptr<cs::buffer::Texture2D> _shadowMask;
		std::unique_ptr<cs::buffer::Texture2D> _shadowMaskTemp;
		std::unique_ptr<cs::buffer::Texture2D> _tileFlags;
		cs::render::FullscreenPass _fullscreenPass;
		winrt::com_ptr<ID3D11SamplerState> _shadowCmpSampler;
		winrt::com_ptr<ID3D11ComputeShader> _sunShadowCS;
		winrt::com_ptr<ID3D11ComputeShader> _bilateralHCS;
		winrt::com_ptr<ID3D11ComputeShader> _bilateralVCS;
		winrt::com_ptr<ID3D11PixelShader> _debugOverlayPS;
	};
}
