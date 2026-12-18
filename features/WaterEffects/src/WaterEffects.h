#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "Render/FullscreenPass.h"
#include "ShaderDefines.h"
#include "WaterEffectsSettings.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

#include <winrt/base.h>

struct ID3D11Buffer;
struct ID3D11ComputeShader;
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11DomainShader;
struct ID3D11HullShader;
struct ID3D11SamplerState;
struct ID3D11ShaderResourceView;
struct ID3D11Texture2D;
struct ID3D11UnorderedAccessView;
struct ID3D11VertexShader;
struct ID3D11PixelShader;
struct ID3D11RasterizerState;
struct ID3DDeviceContextState;
struct IDXGIAdapter;

namespace cs::features
{
	class WaterEffects : public ShaderFeature<water_effects::kShaderDefines>
	{
	public:
		enum class DebugVisualization : std::uint32_t
		{
			kOff,
			kCaustics,
			kSubmersion
		};

		static WaterEffects* GetSingleton();

		std::string_view GetName() const override { return "WaterEffects"; }
		std::string_view GetDisplayName() const override { return "Water"; }
		std::string GetConfigKey() const override { return "WaterEffects"; }
		std::string GetCategory() const override { return FeatureCategories::kWater; }
		std::string GetFeatureSummary() const override
		{
			return "Projects animated water caustics onto submerged surfaces lit by the sun and adds parallax depth to water normals.";
		}

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void DrawSettings() override;
		void Prepass() override;
		void OnD3D11Ready(IDXGIAdapter* a_adapter, ID3D11Device* a_device) override;
		bool ReloadShaders(std::string& a_error) override;

		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink& a_sink) const override;
		void WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4) override;
		std::span<const FeatureDebugView> GetDebugViews() const noexcept override;
		void SetDebugView(std::string_view a_view) noexcept override;
		FullscreenDebugData GetFullscreenDebugData() const noexcept override;

		using Settings = water_effects::Settings;

	private:
		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }

		bool ValidateInjectionPrerequisites(std::string& a_error) override;
		WaterEffects() = default;

		bool BuildCausticsResources(ID3D11Device* a_device, std::string& a_error);
		void SetValidationDetail(std::string a_detail);
		std::string GetValidationDetail() const;

		void BindCaustics(ID3D11DeviceContext* a_context);
		void BindWaterTessellation(ID3D11DeviceContext* a_context);
		void BuildDebugResources(ID3D11Device* a_device);
		void RenderDebug(ID3D11DeviceContext* a_context);

		struct TessellationShaders
		{
			winrt::com_ptr<ID3D11HullShader> hull;
			winrt::com_ptr<ID3D11DomainShader> domain;
			bool failed = false;
		};

		struct WaveTextureArray
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		};

		bool EnsureWaveResources(ID3D11Device* a_device);
		bool EnsureSurfaceAssetResources(ID3D11Device* a_device);
		bool EnsureFoamTileResource(ID3D11Device* a_device);
		bool CompileWaveShaders();
		void UpdateWaves(ID3D11DeviceContext* a_context);

		bool CanBind() const noexcept;

		std::atomic<DebugVisualization> _debugVisualization{
			DebugVisualization::kOff
		};
		std::atomic_bool _renderCallbacksReady{ false };
		std::atomic_bool _resourcesReady{ false };
		std::atomic_bool _debugResourcesReady{ false };
		std::atomic_uint64_t _binds{ 0 };
		std::atomic_uint64_t _debugFrames{ 0 };
		std::atomic_uint64_t _debugDepthMissing{ 0 };

		winrt::com_ptr<ID3D11Texture2D> _causticsTexture;
		winrt::com_ptr<ID3D11ShaderResourceView> _causticsSrv;
		winrt::com_ptr<ID3D11SamplerState> _causticsSampler;
		cs::render::FullscreenPass _debugPass;
		std::array<winrt::com_ptr<ID3D11PixelShader>, 2> _debugPS;
		bool _debugFrameReady = false;

		// Stage W2.1: Lazy-allocated 3-cascade 128x128 GPU FFT ocean wave simulation.
		std::atomic_bool _waveResourcesReady{ false };
		std::atomic_bool _waveShadersDirty{ true };
		bool _waveInitFailed = false;
		bool _waveSpectrumDirty = true;
		float _lastWaveWindSpeed = -1.0f;
		float _lastWaveWindDirX = 0.0f;
		float _lastWaveWindDirY = 0.0f;
		std::uint32_t _lastWaveFrame = 0u;
		double _waveTimeSec = 0.0;
		float _lastWaveDt = 0.0f;
		winrt::com_ptr<ID3D11Buffer> _waveCB;
		WaveTextureArray _waveH0;
		WaveTextureArray _waveSpecA;
		WaveTextureArray _waveSpecB;
		WaveTextureArray _wavePingA;
		WaveTextureArray _wavePingB;
		WaveTextureArray _waveDisplacement;
		WaveTextureArray _waveDerivatives;
		std::array<WaveTextureArray, 2> _waveFoam;
		std::uint32_t _waveFoamIndex = 0u;
		bool _waveFoamNeedsClear = true;
		winrt::com_ptr<ID3D11ComputeShader> _waveInitCS;
		winrt::com_ptr<ID3D11ComputeShader> _waveUpdateCS;
		winrt::com_ptr<ID3D11ComputeShader> _waveIfftHCS;
		winrt::com_ptr<ID3D11ComputeShader> _waveIfftVCS;
		winrt::com_ptr<ID3D11ComputeShader> _waveAssembleCS;
		winrt::com_ptr<ID3D11ComputeShader> _waveFoamCS;

		// Stage W2.5: Lazy-loaded local EasyWaterscape DDS surface assets (Data\Shaders\FO4\WaterEffects\Assets\).
		std::atomic_bool _surfaceAssetsReady{ false };
		bool _surfaceAssetsAttempted = false;
		winrt::com_ptr<ID3D11ShaderResourceView> _detailNormalsSrv;
		winrt::com_ptr<ID3D11ShaderResourceView> _voronoiLutSrv;
		winrt::com_ptr<ID3D11ShaderResourceView> _seaCurrentNoiseSrv;
		winrt::com_ptr<ID3D11ShaderResourceView> _windNoiseSrv;

		// Stage W3.1: Lazy-loaded EasyWaterscape foam lace texture (WaterFoamTile.dds).
		std::atomic_bool _foamTileReady{ false };
		bool _foamTileAttempted = false;
		winrt::com_ptr<ID3D11ShaderResourceView> _foamTileSrv;

		// Stage W2.4: Per-vertex-variant hardware tessellation HS/DS cache (render-thread owned).
		std::atomic_bool _tessShadersDirty{ false };
		std::unordered_map<std::uint32_t, TessellationShaders> _tessellationCache;

		settings::LiveSettings<water_effects::kSchema> _live;
		const Settings& _settings = _live.Get();

		mutable std::mutex _validationMutex;
		std::string _validationDetail;
	};
}
