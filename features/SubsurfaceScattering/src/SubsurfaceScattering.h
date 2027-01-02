#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "Render/Engine.h"
#include "Render/Extent.h"
#include "Render/LightingRenderPasses.h"
#include "Render/PrepassExtraTargets.h"
#include "ShaderDefines.h"
#include "SubsurfaceScatteringConstants.h"
#include "SubsurfaceScatteringSettings.h"
#include "Utils/CSBuffer.h"

#include <array>
#include <atomic>
#include <memory>
#include <optional>
#include <span>
#include <winrt/base.h>

namespace cs::features
{
	// Replaces the stock skin blur with upstream's separable or Burley blur.
	class SubsurfaceScattering :
		public ShaderFeature<subsurface_scattering_shader::kShaderDefines>
	{
	public:
		static SubsurfaceScattering* GetSingleton();
		// One feature for every skin function: screen-space scattering, the pre-integrated terminator,
		// skin specular and the native lobe fixes.
		std::string_view GetName() const override { return "Skin"; }
		std::string_view GetDisplayName() const override { return "Skin & Hair"; }
		std::string GetCategory() const override { return FeatureCategories::kMaterials; }
		std::string GetFeatureSummary() const override { return "Skin shading: subsurface scattering, pre-integrated terminator, skin specular."; }
		void WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB&) override;
		bool Configure(const toml::table&, std::string&) override;
		void Load() override;
		void OnDataLoaded() override;
		void CollectStartupShaders(std::vector<util::PrewarmShaderSpec>& a_out) const override;
		void OnD3D11Ready(IDXGIAdapter*, ID3D11Device*) override;
		void OnRuntimeQuarantined(std::string_view, std::string_view) noexcept override { RestoreNativeControls(); }
		void DrawSettings() override;
		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink&) const override;
		std::span<const FeatureDebugView> GetDebugViews() const noexcept override;
		void SetDebugView(std::string_view) noexcept override;
		FullscreenDebugData GetFullscreenDebugData() const noexcept override;
		// True when sunlit skin transmission is active and a skin mesh was drawn within the last 2 frames,
		// so vanilla focus shadow maps are still needed by MeasureFocusMap even under DXR Sun Shadows.
		[[nodiscard]] bool NeedsFocusShadows() const noexcept
		{
			if (!TransmissionOn())
				return false;
			const auto frame = cs::engine::GetFrameCount();
			const auto skinFrame = _skinFrame.load(std::memory_order_relaxed);
			return skinFrame != UINT32_MAX && frame >= skinFrame && (frame - skinFrame) <= 2u;
		}
		using Settings = subsurface_scattering::Settings;

	private:
		using Texture = std::unique_ptr<cs::buffer::Texture2D>;

		struct alignas(16) ConsumerCB
		{
			std::uint32_t Produced{}, NativeDisabled{}, pad[2]{};
			bool operator==(const ConsumerCB&) const = default;
		};
		static_assert(sizeof(ConsumerCB) == 16);

		// Upstream-shaped mask, normal and albedo inputs plus blur intermediates.
		struct Resources
		{
			Texture mask, normal, albedo, diffuseNoAlbedo, horizontal;
			UINT width{}, height{};
			DXGI_FORMAT format{};
		};

		// Native values restored when the feature is disabled.
		struct NativeSnapshot
		{
			bool screenSpaceSubsurfaceScattering{}, characterLight{};
			float rim{}, fill{};
		};

		enum class Preview : std::uint8_t
		{
			kNone,
			kMask,
			kDiffuse
		};

		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }
		bool CompileShaders();
		bool EnsureResources(ID3D11Texture2D* a_target);
		void UpdateKernels();
		void UpdateConstants(const cs::engine::WorldCameraRecord&, const cs::render::PixelRect& a_rect);
		cs::render::PixelRect ResolveSkinRect();
		bool CanRun() const noexcept { return _registrationsReady && IsEnabled() && !_unsupported && !_failed; }
		bool SkinDrawnThisFrame() const noexcept { return _skinFrame.load(std::memory_order_relaxed) == cs::engine::GetFrameCount(); }
		void ApplyNativeControls();
		void RestoreNativeControls() noexcept;
		void OnPreDeferredComposite();
		void OnPreSecondDeferredComposite();
		static void OnLightingRenderPasses(const cs::engine::LightingRenderPassesCall&, const RE::BSShaderProperty::RenderPassArray*) noexcept;
		void UpdateConsumer(bool a_produced);
		void BuildPreintegratedLut(float a_scatter);
		void BindSkinShading();
		void BuildMicroNormal(ID3D11Device* a_device);
		void OnPostDeferredPrePass();
		void OnSunShadowRendered();
		void OnDirectionalShadowRendered(RE::BSShadowDirectionalLight& a_light, std::uint32_t a_mask);
		void MeasureFocusMap(const RE::BSShadowLight& a_light, std::uint32_t a_mask);
		bool TransmissionOn() const noexcept { return CanRun() && _settings.skinShading && _settings.transmissionStrength > 0.0f; }
		ID3D11ShaderResourceView* FocusShadowView(ID3D11Texture2D* a_texture);
		void LogTransmission();
		void BindSkinMicro();
		bool BuildRegionMasks();
		FeatureDebugTexture GetDebugTexture(Preview a_view) const;

		settings::LiveSettings<subsurface_scattering::kSchema> _live;
		const Settings& _settings = _live.Get();
		Resources _textures;
		subsurface_scattering::Constants _data{};
		// Accumulation threads append world skin bounds; the render thread drains them.
		struct SkinBound
		{
			DirectX::XMFLOAT3 center;
			float radius;
		};
		static constexpr std::uint32_t kMaxSkinBounds = 512;
		std::array<SkinBound, kMaxSkinBounds> _skinBounds{};
		std::atomic_uint32_t _skinBoundCount{ 0 };
		std::atomic_bool _skinFullScreen{ false };
		cs::render::PixelRect _skinRect, _lastSkinRect;
		std::array<float, 12> _kernelKey{};
		bool _kernelsBuilt = false;
		std::unique_ptr<cs::buffer::ConstantBuffer> _constants, _consumer;
		std::optional<cs::engine::PrepassExtraTargetId> _profileTarget;
		std::optional<ConsumerCB> _consumerData;
		winrt::com_ptr<ID3D11ComputeShader> _prepare, _extract, _extractBurley, _horizontal, _vertical, _burley;
		std::optional<NativeSnapshot> _native;
		std::atomic_bool _resourcesReady{ false }, _failed{ false };
		std::atomic_bool _unsupported{ false }, _produced{ false };
		std::atomic<Preview> _preview{ Preview::kNone };
		// Fullscreen skin view drawn by the sun pass: 1 curvature, 2 terminator change.
		std::atomic_uint32_t _fullscreenView{ 0 };
		std::atomic_bool _nativeApplied{ false };
		std::atomic_uint32_t _dispatches{ 0 }, _skippedFrames{ 0 };
		std::atomic_uint32_t _skinFrame{ UINT32_MAX }, _skinRectPixels{ 0 };
		std::atomic<std::uint8_t> _lastMode{ 0 };
		winrt::com_ptr<ID3D11Texture2D> _lut;
		winrt::com_ptr<ID3D11ShaderResourceView> _lutSRV;
		float _lutScatter = -1.0f;
		// Face micro relief: RG = tangent-space XY; its mip 0 slope variance and width feed the gloss compensation.
		winrt::com_ptr<ID3D11ShaderResourceView> _microSRV;
		float _microVariance = 0.0f, _microSize = 0.0f;

		// Transmission: focus shadow maps give each skin pixel's transmittance toward the sun (ThicknessCS.hlsl).
		struct alignas(16) ThicknessCB
		{
			DirectX::XMFLOAT4X4 WorldToShadow{};
			DirectX::XMFLOAT4X4 EnvWorldToShadow{};
			DirectX::XMFLOAT4 ShadowParams{};
			DirectX::XMFLOAT4 ViewportUV{};
			DirectX::XMFLOAT4 LightDir{};
			DirectX::XMFLOAT4 ScatterDistance{};
			DirectX::XMFLOAT4 EnvParams{};
			DirectX::XMFLOAT4 EnvSize{};
			DirectX::XMFLOAT4 EnvLift{};
			std::uint32_t Origin[2]{}, ShadowSize[2]{};
		};
		static_assert(sizeof(ThicknessCB) == 256);
		struct alignas(16) EnvCopyCB
		{
			std::uint32_t Box[4]{};
			std::uint32_t Slice[4]{};
		};
		struct alignas(16) TransmissionCB
		{
			DirectX::XMFLOAT4 Params{};
			std::uint32_t Origin[2]{}, Pad[2]{};
		};
		std::unique_ptr<cs::buffer::ConstantBuffer> _thicknessCB, _transmissionCB, _envCopyCB;
		winrt::com_ptr<ID3D11ComputeShader> _thicknessCS, _transmissionCS, _transmissionDebugCS, _envCopyCS, _blurHCS, _blurVCS;
		Texture _thicknessTemp;
		// The near sun cascade around the skin, copied before the focus maps reuse the array.
		Texture _envCopy;
		DirectX::XMFLOAT4X4 _envMatrix{};
		std::uint32_t _envFrame = UINT32_MAX, _envOrigin[2]{}, _envCopySize[2]{}, _envFullSize[2]{};
		float _envUnitsPerDepth = 0.0f;
		float _loggedSunHeading = -1000.0f, _loggedSunElevation = -1000.0f;
		std::string _envInfo;
		Texture _thickness;
		winrt::com_ptr<ID3D11Texture2D> _focusTexture;
		winrt::com_ptr<ID3D11ShaderResourceView> _focusSRV;
		std::uint32_t _thicknessFrame = UINT32_MAX, _thicknessClearedFrame = UINT32_MAX, _thicknessWrittenFrame = UINT32_MAX;
		std::atomic_uint32_t _focusRenders{ 0 }, _focusUsed{ 0 }, _focusEarly{ 0 }, _focusRejected{ 0 }, _transmissionRuns{ 0 };
		std::uint64_t _transmissionLogTick = 0;
		// Face tint region masks packed into two RGBA targets (RegionPackCS.hlsl); built once on first use.
		struct alignas(16) RegionPackCB
		{
			std::uint32_t Size[2]{}, Pad[2]{};
		};
		Texture _regionA, _regionB;
		std::unique_ptr<cs::buffer::ConstantBuffer> _regionCB;
		winrt::com_ptr<ID3D11ComputeShader> _regionPackCS;
		bool _regionsBuilt = false, _regionsFailed = false;
		std::string _focusInfo;
	};
}
