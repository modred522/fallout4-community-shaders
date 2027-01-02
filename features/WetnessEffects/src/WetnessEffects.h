#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "Render/Occlusion/PrecipitationOcclusion.h"
#include "Utils/CSBuffer.h"
#include "WetnessEffectsConstants.h"
#include "WetnessEffectsSettings.h"
#include "World/Weather/Block.h"

#include <DirectXMath.h>
#include <d3d11.h>
#include <winrt/base.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace cs::features
{
	// Rain & Wetness: physically lit GPU-instanced precipitation (Stage B1 streaks, B2 splashes, B3 curtains) and
	// future object wetness & puddle ripples (Stage C), driven strictly by World/Weather/Simulation.h & kRainOcclusion.
	class WetnessEffects : public Feature
	{
	public:
		using Settings = wetness::Settings;

		static WetnessEffects* GetSingleton();

		std::string_view GetName() const override { return "WetnessEffects"; }
		std::string_view GetDisplayName() const override { return "Rain & Wetness"; }
		std::string GetConfigKey() const override { return "WetnessEffects"; }
		std::string GetCategory() const override { return FeatureCategories::kWater; }
		std::string GetFeatureSummary() const override
		{
			return "GPU-instanced physically lit 3D rain streaks, world-locked ground/roof/water impact splashes, distant wind-driven volumetric rain curtains, and physically based deferred surface wetness with soft kRainOcclusion roof shelter transitions.";
		}

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void CollectStartupShaders(std::vector<util::PrewarmShaderSpec>& a_out) const override;
		void OnD3D11Ready(IDXGIAdapter* a_adapter, ID3D11Device* a_device) override;
		bool ReloadShaders(std::string& a_error) override;
		void DrawSettings() override;
		void WriteSharedData(cs::render::SharedFeatureDataCB&, cs::render::FO4SharedDataCB& a_fo4) override;
		std::uint64_t EstimateVramBytes() const noexcept override { return _allocatedVramBytes.load(std::memory_order_relaxed); }
		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }
		weather::Profiles* GetWeatherProfiles() override { return &_weather; }

	private:
		WetnessEffects() = default;

		bool CompileShaders();
		bool EnsureLazyAssets(ID3D11Device* a_device, ID3D11DeviceContext* a_context);
		bool EnsureLazySplashAssets(ID3D11Device* a_device, ID3D11DeviceContext* a_context);
		bool EnsureLazyCurtainAssets(ID3D11Device* a_device, ID3D11DeviceContext* a_context);
		bool EnsureLazyPuddleAssets(ID3D11Device* a_device, ID3D11DeviceContext* a_context);
		bool EnsureSplashBuffers(ID3D11Device* a_device);
		bool EnsureBacklightTarget(ID3D11Device* a_device, UINT a_mainWidth, UINT a_mainHeight);
		bool EnsurePrepassStencilTarget(ID3D11Device* a_device, UINT a_depthWidth, UINT a_depthHeight);
		bool EnsureWetnessGBufferCopies(
			ID3D11Device* a_device,
			UINT a_targetW, UINT a_targetH,
			ID3D11Texture2D* a_albedoTex, ID3D11ShaderResourceView* a_albedoSrcSRV,
			ID3D11Texture2D* a_ambientTex, ID3D11ShaderResourceView* a_ambientSrcSRV,
			ID3D11Texture2D* a_envTex, ID3D11ShaderResourceView* a_envSrcSRV,
			ID3D11Texture2D* a_normalTex, ID3D11ShaderResourceView* a_normalSrcSRV);
		ID3D11ShaderResourceView* ResolveMainStencilSRV(ID3D11Device* a_device);
		void OnPostDeferredPrePass();
		void OnPostPrecipitationOcclusion();
		void OnPreImagespace();

		settings::LiveSettings<wetness::kSchema> _live;
		weather::Block<std::remove_cv_t<decltype(wetness::kSchema)>> _weather{ "wetness", wetness::kSchema, wetness::kWeatherVariables,
			{ .art = wetness::kWeatherArtVariables } };

		winrt::com_ptr<ID3D11Device> _device;
		winrt::com_ptr<ID3DDeviceContextState> _contextState;
		winrt::com_ptr<ID3D11ComputeShader> _backlightBlurCS;
		winrt::com_ptr<ID3D11VertexShader> _rainVS;
		winrt::com_ptr<ID3D11PixelShader> _rainPS;
		winrt::com_ptr<ID3D11ComputeShader> _splashBuildCS;
		winrt::com_ptr<ID3D11ComputeShader> _splashArgsCS;
		winrt::com_ptr<ID3D11ComputeShader> _stencilCopyCS;
		winrt::com_ptr<ID3D11VertexShader> _splashVS;
		winrt::com_ptr<ID3D11PixelShader> _splashPS;
		winrt::com_ptr<ID3D11VertexShader> _curtainVS;
		winrt::com_ptr<ID3D11PixelShader> _curtainPS;
		winrt::com_ptr<ID3D11VertexShader> _surfaceWetVS;
		winrt::com_ptr<ID3D11PixelShader> _surfaceWetPS;
		winrt::com_ptr<ID3D11PixelShader> _surfaceWetPuddlesPS;
		winrt::com_ptr<ID3D11BlendState> _translucentBlend;
		winrt::com_ptr<ID3D11BlendState> _opaqueBlend;
		winrt::com_ptr<ID3D11RasterizerState> _rasterizer;
		winrt::com_ptr<ID3D11DepthStencilState> _depthDisabled;
		winrt::com_ptr<ID3D11DepthStencilState> _depthSkyActorReject;
		winrt::com_ptr<ID3D11SamplerState> _linearWrapSampler;
		winrt::com_ptr<ID3D11SamplerState> _occCmpSampler;
		std::unique_ptr<buffer::ConstantBuffer> _cb;
		std::unique_ptr<buffer::ConstantBuffer> _splashCB;
		std::unique_ptr<buffer::ConstantBuffer> _curtainCB;
		std::unique_ptr<buffer::ConstantBuffer> _surfaceWetCB;

		// Lazily loaded precipitation .dds assets (0 VRAM while RainStreaks/RainSplashes are off or dry).
		winrt::com_ptr<ID3D11ShaderResourceView> _focusSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> _outfocusSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> _glimmerSRV;
		bool _assetsAttempted = false;
		std::atomic_bool _assetsReady{ false };

		// Lazily loaded Stage B2 splash assets & indirect GPU buffers (0 VRAM while RainSplashes is off or dry).
		winrt::com_ptr<ID3D11ShaderResourceView> _splashDropletsSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> _splashScaleSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> _splashDotSRV;
		winrt::com_ptr<ID3D11Buffer> _splashInstancesBuf;
		winrt::com_ptr<ID3D11ShaderResourceView> _splashInstancesSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _splashInstancesUAV;
		winrt::com_ptr<ID3D11Buffer> _splashCountBuf;
		winrt::com_ptr<ID3D11ShaderResourceView> _splashCountSRV;
		winrt::com_ptr<ID3D11Buffer> _splashIndirectBuf;
		winrt::com_ptr<ID3D11UnorderedAccessView> _splashIndirectUAV;
		bool _splashAssetsAttempted = false;
		std::atomic_bool _splashAssetsReady{ false };
		bool _splashBuffersReady = false;

		// Lazily loaded Stage B3 rain curtain assets (0 VRAM while RainCurtains is off or dry).
		winrt::com_ptr<ID3D11ShaderResourceView> _curtainNoiseSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> _curtainMaskSRV;
		bool _curtainAssetsAttempted = false;
		std::atomic_bool _curtainAssetsReady{ false };

		// Lazily loaded Stage C2 puddle & ripple assets (0 VRAM while Puddles is off or dry).
		winrt::com_ptr<ID3D11ShaderResourceView> _puddleMaskSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> _puddleRainRippleSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> _puddleWindSRV;
		bool _puddleAssetsAttempted = false;
		std::atomic_bool _puddleAssetsReady{ false };

		// Lazily allocated 1/4-res pre-blurred SceneColor for refractive rain backlighting.
		winrt::com_ptr<ID3D11Texture2D> _backlightTex;
		winrt::com_ptr<ID3D11ShaderResourceView> _backlightSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _backlightUAV;
		UINT _backlightW = 0;
		UINT _backlightH = 0;

		// Cached fallback stencil SRV and read-only DSV for hardware Hi-Z sky/actor rejection in SurfaceWetness.
		ID3D11Texture2D* _cachedMainDepthTex = nullptr;
		winrt::com_ptr<ID3D11ShaderResourceView> _fallbackMainStencilSRV;
		winrt::com_ptr<ID3D11DepthStencilView> _cachedMainReadOnlyDSV;
		UINT _cachedMainDepthW = 0;
		UINT _cachedMainDepthH = 0;
		bool _loggedMainStencil = false;

		// Lazily allocated 1/2-res R8_UINT snapshot of post-DeferredPrePass kMain stencil (before DeferredLights clears it).
		winrt::com_ptr<ID3D11Texture2D> _prepassStencilTex;
		winrt::com_ptr<ID3D11ShaderResourceView> _prepassStencilSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _prepassStencilUAV;
		UINT _prepassStencilW = 0;
		UINT _prepassStencilH = 0;
		std::uint32_t _prepassStencilFrame = ~0u;

		// Lazily allocated Stage C1/C2 GBuffer SRV snapshot copies (0 VRAM when SurfaceWetness & Puddles are off or dry).
		winrt::com_ptr<ID3D11Texture2D> _wetAlbedoCopy;
		winrt::com_ptr<ID3D11ShaderResourceView> _wetAlbedoSRV;
		winrt::com_ptr<ID3D11Texture2D> _wetAmbientCopy;
		winrt::com_ptr<ID3D11ShaderResourceView> _wetAmbientSRV;
		winrt::com_ptr<ID3D11Texture2D> _wetEnvCopy;
		winrt::com_ptr<ID3D11ShaderResourceView> _wetEnvSRV;
		winrt::com_ptr<ID3D11Texture2D> _wetNormalCopy;
		winrt::com_ptr<ID3D11ShaderResourceView> _wetNormalSRV;
		UINT _wetCopyW = 0;
		UINT _wetCopyH = 0;
		UINT _wetTargetW = 0;
		UINT _wetTargetH = 0;
		std::uint32_t _wetShrinkFrames = 0;
		DXGI_FORMAT _wetAlbedoFmt = DXGI_FORMAT_UNKNOWN;
		DXGI_FORMAT _wetAmbientFmt = DXGI_FORMAT_UNKNOWN;
		DXGI_FORMAT _wetEnvFmt = DXGI_FORMAT_UNKNOWN;
		DXGI_FORMAT _wetNormalFmt = DXGI_FORMAT_UNKNOWN;
		std::uint32_t _dryWetnessFrames = 0;
		std::atomic_uint64_t _allocatedVramBytes{ 0 };

		void ReleaseWetnessGBufferCopies() noexcept;
		void RefreshVramEstimate() noexcept;
		ID3D11DepthStencilView* ResolveMainReadOnlyDSV(ID3D11Device* a_device);

		// Render-thread continuous toroidal & ripple integration state (double precision avoids float jitter).
		double _fallTravelM[3]{ 0.0, 0.0, 0.0 };
		double _curtainTravelM[3]{ 0.0, 0.0, 0.0 };
		double _curtainNoiseWindM[2]{ 0.0, 0.0 };
		double _curtainNoiseFallM = 0.0;
		double _puddleWindScrollA[2]{ 0.0, 0.0 };
		double _puddleWindScrollB[2]{ 0.0, 0.0 };
		double _simTimeSec = 0.0;
		double _wetnessTimeSec = 0.0;
		DirectX::XMFLOAT3 _prevCamWorldM{ 0.0f, 0.0f, 0.0f };
		DirectX::XMFLOAT3 _smoothedCamVelM{ 0.0f, 0.0f, 0.0f };
		bool _hasPrevCam = false;
		std::uint32_t _lastFrame = ~0u;
		std::uint32_t _lastWetnessFrame = ~0u;

		// Stock kRainOcclusion matrix captured right after the engine's PrecipitationOcclusion pass (for active-rain streaks/splashes/curtains).
		DirectX::XMFLOAT4X4 _occlusionMatrix{};
		DirectX::XMFLOAT3 _occlusionPosAdjust{};
		bool _hasOcclusionMatrix = false;
		bool _hasOcclusionPosAdjust = false;
		bool _stockOccPending = false;

		// Fallback 512x512 top-down zenith occlusion map (0 VRAM while Skylighting is enabled; guarantees roof/eave shelter
		// in all exterior weathers including post-rain clear even if the user disables Skylighting).
		cs::engine::OcclusionDepthMap _fallbackZenithMap;
		DirectX::XMFLOAT4X4 _fallbackZenithMatrix{};
		DirectX::XMFLOAT3 _fallbackZenithAnchor{};
		std::uint32_t _fallbackZenithFrameCounter = 0;
		bool _fallbackZenithPending = false;
		bool _fallbackZenithValid = false;

		std::atomic_bool _hooksReady{ false };
		std::atomic_bool _shadersReady{ false };
		std::uint32_t _lastActiveInstances = 0;
		std::uint32_t _lastActiveCurtains = 0;
	};
}
