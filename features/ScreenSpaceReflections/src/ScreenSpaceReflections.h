#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "Render/Engine.h"
#include "ScreenSpaceReflectionsConstants.h"
#include "ScreenSpaceReflectionsSettings.h"
#include "ShaderDefines.h"
#include "Utils/CSBuffer.h"

#include <DirectXMath.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <winrt/base.h>

namespace cs::features
{
	class ScreenSpaceReflections : public ShaderFeature<ssr::kShaderDefines>
	{
	public:
		static ScreenSpaceReflections* GetSingleton();

		std::string_view GetName() const override { return "ScreenSpaceReflections"; }
		std::string_view GetDisplayName() const override { return "Screen Space Reflections"; }
		std::string GetCategory() const override { return FeatureCategories::kLighting; }
		std::string GetFeatureSummary() const override
		{
			return "Conservative Hi-Z stochastic screen-space reflections with dual-path temporal and bilateral denoising.";
		}
		bool DefaultEnabled() const override { return true; }

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void Prepass() override;
		void OnEnabledChanged(bool a_enabled) noexcept override;
		void CollectStartupShaders(std::vector<util::PrewarmShaderSpec>& a_out) const override;
		void OnD3D11Ready(IDXGIAdapter* a_adapter, ID3D11Device* a_device) override;
		void WriteSharedData(render::SharedFeatureDataCB& a_feature, render::FO4SharedDataCB& a_fo4) override;
		void DrawSettings() override;
		bool ReloadShaders(std::string& a_error) override;

		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink& a_sink) const override;
		std::uint64_t EstimateVramBytes() const noexcept override { return _allocatedVramBytes.load(std::memory_order_relaxed); }
		std::span<const FeatureDebugView> GetDebugViews() const noexcept override;
		void SetDebugView(std::string_view a_view) noexcept override;

		using Settings = ssr_settings::Settings;

		// This frame's depth pyramid and the constants for one forward draw that traces for itself. The shader reads zero
		// constants as "no reflections"; false says the same.
		bool BindForwardTrace(ID3D11DeviceContext* a_context) const;
		// Phase D2c: When DXR RT Reflections takes ownership of t46 SSRDeferredTexture, skip D3D11 Hi-Z deferred tracing and release targets.
		void SetExternalRtReflectionsOverride(bool a_active) noexcept;

		ExternalOverrideInfo GetExternalOverride() const noexcept override
		{
			if (!_externalRtOverride.load(std::memory_order_acquire))
				return {};
			if (_settings.WaterSSR) {
				return {
					.scope = ExternalOverrideScope::kPartial,
					.ownerFeature = "RayTracing",
					.shortTag = "RT",
					.badgeEn = "Water Only · RT",
					.badgeZh = "延迟由光追接管",
					.reasonEn = "Ray Tracing is handling deferred reflections (freeing deferred SSR VRAM); forward water SSR stays active here. Settings below remain editable and deferred SSR resumes if RT reflections are turned off.",
					.reasonZh = "硬件光追已接管地面与金属延迟反射并释放对应显存，本模块的前向水面 SSR 仍继续工作。下方参数仍可自由调整，关闭光追反射后立即恢复。",
				};
			}
			return {
				.scope = ExternalOverrideScope::kFull,
				.ownerFeature = "RayTracing",
				.shortTag = "RT",
				.badgeEn = "RT Active",
				.badgeZh = "由光追接管",
				.reasonEn = "Ray Tracing reflections are active, so Screen Space Reflections are paused automatically at zero cost. Settings below remain editable and resume if RT reflections are turned off.",
				.reasonZh = "当前已开启硬件光追反射，屏幕反射（SSR）已自动休眠（零开销）。下方参数仍可自由调整，关闭光追反射后立即恢复生效。",
			};
		}

	private:
		enum class PreviewMode : std::uint8_t
		{
			kOff = 0,
			kDeferred,
			kWater,
			kHiZ
		};

		using Texture = std::unique_ptr<cs::buffer::Texture2D>;

		struct MipChain
		{
			Texture texture;
			std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, ssr::kHiZMipCount> uavs;
			UINT mipCount = 0;
		};

		struct Shaders
		{
			winrt::com_ptr<ID3D11ComputeShader> hizBuild03;
			winrt::com_ptr<ID3D11ComputeShader> hizBuild46;
			winrt::com_ptr<ID3D11ComputeShader> colorMip03;
			winrt::com_ptr<ID3D11ComputeShader> colorMip45;
			winrt::com_ptr<ID3D11ComputeShader> traceDeferred;
			winrt::com_ptr<ID3D11ComputeShader> temporalResolve;
			winrt::com_ptr<ID3D11ComputeShader> spatialDenoise;
			winrt::com_ptr<ID3D11ComputeShader> spatialDenoiseStep1;
			winrt::com_ptr<ID3D11ComputeShader> waterTrace;
			winrt::com_ptr<ID3D11ComputeShader> waterDenoise;
			winrt::com_ptr<ID3D11ComputeShader> debugView;
		};

		ScreenSpaceReflections() = default;

		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }
		bool ValidateInjectionPrerequisites(std::string& a_error) override { return RequireSharedData(a_error); }
		bool CompileShaders(Shaders& a_out, std::string* a_error = nullptr) const;
		bool EnsureResources();
		bool EnsureWaterOnlyResources();
		bool EnsureLocalHiZ();
		void ReleaseLocalHiZ() noexcept;
		void ReleaseDeferredTargets() noexcept;
		void ReleaseAllTargets() noexcept;
		void UpdateVramBytes() noexcept;
		void InvalidateHistory() noexcept;
		void FillBaseConstants(
			ssr::Constants& a_out,
			const cs::engine::WorldCameraRecord& a_camera,
			UINT a_renderW,
			UINT a_renderH,
			UINT a_traceW,
			UINT a_traceH,
			std::uint32_t a_frameCount) const noexcept;
		void OnPreDeferredComposite();
		void OnPostForwardSky();
		void OnPreImagespace();
		void BindDeferredOutput(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_srv);
		void BindWaterOutput(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_srv);
		FeatureDebugTexture GetPreviewTexture(PreviewMode a_mode) const;

		settings::LiveSettings<ssr_settings::kSchema> _live;
		const Settings& _settings = _live.Get();

		Shaders _shaders;
		std::unique_ptr<cs::buffer::ConstantBuffer> _constants;
		winrt::com_ptr<ID3D11ShaderResourceView> _noise;

		// Full-resolution (aligned) shared pyramids & previous-frame snapshots.
		MipChain _hizDepth;
		Texture _hizMip3Staging;
		MipChain _prevSceneColor;
		Texture _prevColorMip3Staging;
		Texture _prevLinearDepth;

		// Trace-resolution (Half-Res or Full-Res) reflection & denoising targets.
		Texture _traceRaw;
		Texture _hitData;
		std::array<Texture, 2> _temporalHistory;
		std::array<Texture, 2> _temporalMeta;
		Texture _spatialTemp;
		Texture _deferredOut;
		Texture _waterRaw;
		std::array<Texture, 2> _waterHistory;
		Texture _debugOut;

		ID3D11ShaderResourceView* _lastDeferredSRV = nullptr;
		ID3D11ShaderResourceView* _lastWaterSRV = nullptr;
		ID3D11ShaderResourceView* _lastHiZSRV = nullptr;

		// Cached Frame N-1 camera & viewport state for disocclusion & virtual-hit reprojection.
		DirectX::XMFLOAT4X4 _prevView{};
		DirectX::XMFLOAT4X4 _prevViewProj{};
		DirectX::XMFLOAT4 _prevPosAdjust{};
		UINT _prevRenderWidth = 0;
		UINT _prevRenderHeight = 0;

		UINT _outputWidth = 0;
		UINT _outputHeight = 0;
		UINT _hizAllocWidth = 0;
		UINT _hizAllocHeight = 0;
		UINT _colorAllocWidth = 0;
		UINT _colorAllocHeight = 0;
		UINT _traceAllocWidth = 0;
		UINT _traceAllocHeight = 0;
		bool _allocHalfRes = true;

		UINT _historyIndex = 0;
		UINT _waterHistoryIndex = 0;
		bool _prevSceneValid = false;
		bool _historyValid = false;
		bool _waterHistoryValid = false;
		UINT _lastRenderWidth = 0;
		UINT _lastRenderHeight = 0;
		std::uint32_t _hizBuiltFrame = UINT32_MAX;
		std::uint32_t _deferredFrame = UINT32_MAX;
		std::uint32_t _waterFrame = UINT32_MAX;

		std::atomic_bool _shadersReady{ false };
		std::atomic_bool _resourcesReady{ false };
		std::atomic_bool _failed{ false };
		std::atomic_bool _deferredProduced{ false };
		std::atomic_bool _waterProduced{ false };
		std::atomic_bool _externalRtOverride{ false };
		std::atomic_uint32_t _resetCount{ 0 };
		std::atomic_uint32_t _debugView{ 0 };
		std::atomic_uint64_t _allocatedVramBytes{ 0 };
		std::atomic<PreviewMode> _previewMode{ PreviewMode::kOff };
	};
}
