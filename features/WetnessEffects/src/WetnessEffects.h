#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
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
			return "GPU-instanced physically lit 3D rain streaks (Easy Rain focus/bokeh, 3D glimmer, refractive backlighting, kRainOcclusion roof culling) with future ground splashes, rain curtains and surface wetness.";
		}

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void OnD3D11Ready(IDXGIAdapter* a_adapter, ID3D11Device* a_device) override;
		bool ReloadShaders(std::string& a_error) override;
		void DrawSettings() override;
		void WriteSharedData(cs::render::SharedFeatureDataCB&, cs::render::FO4SharedDataCB& a_fo4) override;
		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }
		weather::Profiles* GetWeatherProfiles() override { return &_weather; }

	private:
		WetnessEffects() = default;

		bool CompileShaders();
		bool EnsureLazyAssets(ID3D11Device* a_device, ID3D11DeviceContext* a_context);
		bool EnsureBacklightTarget(ID3D11Device* a_device, UINT a_mainWidth, UINT a_mainHeight);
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
		winrt::com_ptr<ID3D11BlendState> _translucentBlend;
		winrt::com_ptr<ID3D11RasterizerState> _rasterizer;
		winrt::com_ptr<ID3D11DepthStencilState> _depthDisabled;
		winrt::com_ptr<ID3D11SamplerState> _linearWrapSampler;
		std::unique_ptr<buffer::ConstantBuffer> _cb;

		// Lazily loaded Easy Rain .uvol assets (0 VRAM while RainStreaks is off or dry).
		winrt::com_ptr<ID3D11ShaderResourceView> _focusSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> _outfocusSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> _glimmerSRV;
		bool _assetsAttempted = false;
		std::atomic_bool _assetsReady{ false };

		// Lazily allocated 1/4-res pre-blurred SceneColor for Easy Rain refractive backlighting.
		winrt::com_ptr<ID3D11Texture2D> _backlightTex;
		winrt::com_ptr<ID3D11ShaderResourceView> _backlightSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _backlightUAV;
		UINT _backlightW = 0;
		UINT _backlightH = 0;

		// Render-thread continuous toroidal integration state (double precision avoids float jitter far from origin).
		double _fallTravelM[3]{ 0.0, 0.0, 0.0 };
		double _simTimeSec = 0.0;
		DirectX::XMFLOAT3 _prevCamWorldM{ 0.0f, 0.0f, 0.0f };
		DirectX::XMFLOAT3 _smoothedCamVelM{ 0.0f, 0.0f, 0.0f };
		bool _hasPrevCam = false;
		std::uint32_t _lastFrame = ~0u;

		// Stock kRainOcclusion matrix captured right after the engine's PrecipitationOcclusion pass.
		DirectX::XMFLOAT4X4 _occlusionMatrix{};
		bool _hasOcclusionMatrix = false;

		std::atomic_bool _hooksReady{ false };
		std::atomic_bool _shadersReady{ false };
		std::uint32_t _lastActiveInstances = 0;
	};
}
