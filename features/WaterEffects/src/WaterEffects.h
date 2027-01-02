#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "Render/FullscreenPass.h"
#include "Render/ScopedContextState.h"
#include "ShaderDefines.h"
#include "WaterEffectsSettings.h"
#include "WaterFftD3D12.h"
#include "WaterHydroCache.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include <winrt/base.h>

struct ID3D11BlendState;
struct ID3D11Buffer;
struct ID3D11ComputeShader;
struct ID3D11DepthStencilState;
struct ID3D11DepthStencilView;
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

namespace RE
{
	class BSEffectShaderProperty;
	class BSGeometry;
}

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
			return "Replaces vanilla water with physically based Single Layer Water optics, 512x512 GPU FFT ocean waves, 3-phase clear river surface/optics/foam, world-space 512x512 interactive wading ripples, 3D hardware tessellation, whitecap/shoreline surf, and wave-coupled chromatic caustics.";
		}

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void OnDataLoaded() override;
		void DrawSettings() override;
		void Prepass() override;
		void OnD3D11Ready(IDXGIAdapter* a_adapter, ID3D11Device* a_device) override;
		bool ReloadShaders(std::string& a_error) override;

		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink& a_sink) const override;
		std::uint64_t EstimateVramBytes() const noexcept override
		{
			return _allocatedVramBytes.load(std::memory_order_relaxed) + _waveFftD3D12.GetVramBytes();
		}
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
		void BindWaterSelfDepth(ID3D11DeviceContext* a_context, bool a_isSslrRayPass);
		void BindWaterNoCull(ID3D11DeviceContext* a_context);
		void BindWaterTessellation(ID3D11DeviceContext* a_context);
		void BuildDebugResources(ID3D11Device* a_device);
		void RenderDebug(ID3D11DeviceContext* a_context);

		struct TessellationShaders
		{
			winrt::com_ptr<ID3D11VertexShader> subPatchVertex;
			winrt::com_ptr<ID3D11HullShader> hullFirst;
			winrt::com_ptr<ID3D11HullShader> hullRest;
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
		bool EnsureW3AssetResources(ID3D11Device* a_device);
		bool EnsureRiverAssetResources(ID3D11Device* a_device);
		bool EnsureHydroResources(ID3D11Device* a_device);
		bool EnsureRippleResources(ID3D11Device* a_device);
		bool EnsureSplashResources(ID3D11Device* a_device);
		void EnsureSplashAssets(ID3D11Device* a_device);
		bool CompileWaveShaders();
		bool CompileHydroShaders();
		bool CompileRippleShaders();
		bool CompileSplashShaders();
		void UpdateWeatherState();
		void UpdateWaves(ID3D11DeviceContext* a_context);
		void UpdateHydroMap(ID3D11DeviceContext* a_context);
		void UpdateRipples(ID3D11DeviceContext* a_context);
		void UpdateVramBytes() noexcept;
		void PushActorSplashEvent(float a_worldX, float a_worldY, float a_waterZ, float a_velX, float a_velY, float a_intensity, std::uint32_t a_seed);
		void OnPreImagespace();

		bool CanBind() const noexcept;
		bool ShouldSuppressVanillaShoreWave(
			const RE::BSEffectShaderProperty* a_property,
			const RE::BSGeometry* a_geometry) const noexcept;

		std::atomic<DebugVisualization> _debugVisualization{
			DebugVisualization::kOff
		};
		std::atomic_bool _renderCallbacksReady{ false };
		std::atomic_bool _resourcesReady{ false };
		std::atomic_bool _debugResourcesReady{ false };
		std::atomic_uint64_t _binds{ 0 };
		std::atomic_uint64_t _debugFrames{ 0 };
		std::atomic_uint64_t _debugDepthMissing{ 0 };
		std::atomic_uint64_t _allocatedVramBytes{ 0 };
		mutable std::atomic_bool _loggedVanillaShoreSuppress{ false };
		mutable std::atomic_uint64_t _vanillaShoreSuppressed{ 0 };

		winrt::com_ptr<ID3D11SamplerState> _causticsSampler;
		cs::render::FullscreenPass _debugPass;
		std::array<winrt::com_ptr<ID3D11PixelShader>, 2> _debugPS;
		bool _debugFrameReady = false;

		// Stage W3A: Lazy-allocated 2-slice 512x512 GPU FFT ocean wave simulation
		// (Slice 0 = 64 m continuous full-spectrum coupled ocean, Slice 1 = 11.3 m capillary / river cascade).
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
		// Stage W4A: Unified temporally-damped physical water weather state (single model shared by C++ & all water shaders).
		bool _weatherStateInitialized = false;
		std::uint32_t _lastWeatherStateFrame = UINT32_MAX;
		float _oceanSeaState = 0.32f;
		float _riverWindChop = 0.25f;
		float _riverFlowScale = 1.0f;
		float _rainImpact = 0.0f;
		winrt::com_ptr<ID3D11Buffer> _waveCB;
		WaveTextureArray _waveH0;
		WaveTextureArray _waveSpec;
		WaveTextureArray _wavePing;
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
		// Phase D3-B: Lazy D3D12 AsyncComputeQueue SM6.6 FP16-LDS FFT wave simulator (0 ms / 0 MiB when disabled).
		water_effects::WaterFftD3D12 _waveFftD3D12;
		ID3D11ShaderResourceView* _activeWaveDispSrv = nullptr;
		ID3D11ShaderResourceView* _activeWaveDerivSrv = nullptr;
		ID3D11ShaderResourceView* _activeWaveFoamSrv = nullptr;
		bool _asyncWaveActiveThisFrame = false;

		// Stage W2.5: Lazy-loaded local ocean surface-detail DDS assets (Data\Shaders\FO4\WaterEffects\Assets\).
		std::atomic_bool _surfaceAssetsReady{ false };
		bool _surfaceAssetsAttempted = false;
		winrt::com_ptr<ID3D11ShaderResourceView> _detailNormalsSrv;
		winrt::com_ptr<ID3D11ShaderResourceView> _voronoiLutSrv;
		winrt::com_ptr<ID3D11ShaderResourceView> _seaCurrentNoiseSrv;
		winrt::com_ptr<ID3D11ShaderResourceView> _windNoiseSrv;

		// Stage W3.1-W3.3: Lazy-loaded W3 ocean foam, Cnoidal surf, and caustics assets (WaterFoamTile, WaterCnoidalLut, WaterCausticsEW).
		std::atomic_bool _foamTileReady{ false };
		std::atomic_bool _cnoidalLutReady{ false };
		std::atomic_bool _causticsEWReady{ false };
		bool _w3AssetsAttempted = false;
		winrt::com_ptr<ID3D11ShaderResourceView> _foamTileSrv;
		winrt::com_ptr<ID3D11ShaderResourceView> _cnoidalLutSrv;
		winrt::com_ptr<ID3D11ShaderResourceView> _causticsEWSrv;

		// Stage R2-R3: Lazy-loaded optional river assets (t117 WaterRiverDetailWave.dds, t118 WaterRiverFoamNSH.dds).
		std::atomic_bool _riverDetailWaveReady{ false };
		std::atomic_bool _riverFoamNshReady{ false };
		bool _riverAssetsAttempted = false;
		winrt::com_ptr<ID3D11ShaderResourceView> _riverDetailWaveSrv;
		winrt::com_ptr<ID3D11ShaderResourceView> _riverFoamNshSrv;

		struct WaterDepthSlot
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11DepthStencilView> dsv;
			std::uint32_t width = 0u;
			std::uint32_t height = 0u;
			std::uint32_t format = 0u;
			std::uint32_t copiedFrame = UINT32_MAX;
		};

		// Stage W2.4 + W3A + W3C: Per-vertex-variant hardware tessellation HS/DS cache + private writable
		// water self-depth buffers ([0] = main SURFACE/LOD, [1] = half-res BSWATER_SSLR_RAY) preventing
		// overlapping 3D wave fronts/backs from fighting when FO4 binds a read-only DSV.
		std::atomic_bool _tessShadersDirty{ false };
		std::unordered_map<std::uint32_t, TessellationShaders> _tessellationCache;
		std::array<WaterDepthSlot, 2> _waterDepthSlots;
		std::unordered_map<ID3D11DepthStencilState*, winrt::com_ptr<ID3D11DepthStencilState>> _waterDepthDssCache;
		std::unordered_map<ID3D11RasterizerState*, winrt::com_ptr<ID3D11RasterizerState>> _waterNoCullRsCache;

		// Stage W3B + R2 + R5A: World-space watershed potential cache + 512x512 GPU WaterHydroMap (t113)
		// & 6-level Geometric Multigrid Screened-Darcy River WaterFlowMap (t114).
		// Updates ONLY on cell crossing or LAND stream-in (0.00 ms/frame steady state).
		static constexpr std::uint32_t kHydroMgLevels = 6u;  // 512, 256, 128, 64, 32, 16
		water_effects::WaterHydroCache _hydroCache;
		std::atomic_bool _hydroResourcesReady{ false };
		std::atomic_bool _hydroShadersDirty{ true };
		std::atomic_bool _hydroReady{ false };
		bool _hydroInitFailed = false;
		bool _hydroForceRebuild = true;
		std::int32_t _hydroLastGridX = INT32_MIN;
		std::int32_t _hydroLastGridY = INT32_MIN;
		std::uint32_t _hydroLastWorldId = 0u;
		std::uint32_t _hydroLastLandMask = 0u;
		float _hydroOriginWorldX = 0.0f;
		float _hydroOriginWorldY = 0.0f;
		float _hydroRegionalMaxFetch = 0.0f;
		std::array<float, 25> _hydroCellWaterZ{};
		std::array<bool, 25> _hydroCellValidWater{};
		winrt::com_ptr<ID3D11Buffer> _hydroCB;
		WaveTextureArray _hydroInput;
		std::array<WaveTextureArray, 2> _hydroJfa;
		WaveTextureArray _hydroTemp;
		WaveTextureArray _hydroMap;
		std::array<WaveTextureArray, kHydroMgLevels> _hydroMgCoeff;
		std::array<WaveTextureArray, kHydroMgLevels> _hydroMgPhi;
		std::array<WaveTextureArray, kHydroMgLevels> _hydroMgRhs;
		std::array<WaveTextureArray, 2> _hydroFlow;
		std::uint32_t _hydroFlowIndex = 0u;
		winrt::com_ptr<ID3D11ComputeShader> _hydroSeedCS;
		winrt::com_ptr<ID3D11ComputeShader> _hydroJfaCS;
		winrt::com_ptr<ID3D11ComputeShader> _hydroDistFetchCS;
		winrt::com_ptr<ID3D11ComputeShader> _hydroNormalPackCS;
		winrt::com_ptr<ID3D11ComputeShader> _hydroMgInitCS;
		winrt::com_ptr<ID3D11ComputeShader> _hydroMgRestrictCoeffCS;
		winrt::com_ptr<ID3D11ComputeShader> _hydroMgSmoothCS;
		winrt::com_ptr<ID3D11ComputeShader> _hydroMgResidualRestrictCS;
		winrt::com_ptr<ID3D11ComputeShader> _hydroMgProlongateCS;
		winrt::com_ptr<ID3D11ComputeShader> _hydroFlowInitCS;
		winrt::com_ptr<ID3D11ComputeShader> _hydroFlowSmoothCS;
		winrt::com_ptr<ID3D11ComputeShader> _hydroFoamAdvectCS;

		// Stage R1: World-space 512x512 60 Hz GPU 2D interactive wading ripple simulator (t116 WaterInteractionMap).
		struct TrackedRippleActor
		{
			float lastX = 0.0f;
			float lastY = 0.0f;
			float lastZ = 0.0f;
			float velX = 0.0f;
			float velY = 0.0f;
			float lastSubmersionM = -1.0f;
			float stridePhase = 0.0f;
			float splashStrideDistM = 0.0f;
			std::uint32_t splashFootParity = 0u;
			std::uint32_t lastFrame = 0u;
		};

		std::atomic_bool _rippleResourcesReady{ false };
		std::atomic_bool _rippleShadersDirty{ true };
		std::atomic_bool _rippleReady{ false };
		bool _rippleInitFailed = false;
		bool _rippleInitialized = false;
		bool _rippleForceClear = true;
		bool _rippleHasEnergy = false;
		std::uint32_t _rippleQuietSteps = 0u;
		std::uint32_t _rippleLastFrame = UINT32_MAX;
		std::uint64_t _rippleLastSpaceId = 0u;
		std::int64_t _rippleOriginTexX = 0;
		std::int64_t _rippleOriginTexY = 0;
		float _rippleOriginWorldX = 0.0f;
		float _rippleOriginWorldY = 0.0f;
		float _rippleAccumSec = 0.0f;
		double _rippleSimTimeSec = 0.0;
		std::uint32_t _rippleStateIndex = 0u;
		std::uint32_t _rippleActiveEmitters = 0u;
		std::unordered_map<std::uint32_t, TrackedRippleActor> _trackedRippleActors;
		winrt::com_ptr<ID3D11Buffer> _rippleCB;
		std::array<WaveTextureArray, 2> _rippleState;
		WaveTextureArray _rippleOutput;
		winrt::com_ptr<ID3D11ComputeShader> _rippleStepCS;
		winrt::com_ptr<ID3D11ComputeShader> _rippleResolveCS;

		// Stage R5B: Persistent-state GPU-simulated 3D Water Splashes (GPU ring-buffer particle pool model).
		struct ActorSplashEvent
		{
			float worldX = 0.0f;
			float worldY = 0.0f;
			float waterZ = 0.0f;
			float birthTimeSec = 0.0f;
			float velX = 0.0f;
			float velY = 0.0f;
			float intensity = 0.0f;
			std::uint32_t seed = 0u;
		};

		winrt::com_ptr<ID3DDeviceContextState> _splashContextState;
		std::atomic_bool _splashResourcesReady{ false };
		std::atomic_bool _splashShadersDirty{ true };
		bool _splashInitFailed = false;
		bool _splashAssetsAttempted = false;
		bool _splashPoolNeedsClear = true;
		bool _splashWasEnabled = false;
		bool _splashPoolClean = false;
		std::uint32_t _splashAssetMask = 0u;
		std::uint32_t _splashLastFrame = UINT32_MAX;
		std::uint64_t _splashLastSpaceId = 0u;
		double _splashSimTimeSec = 0.0;
		std::uint32_t _splashEventSeq = 0u;
		std::array<ActorSplashEvent, water_effects::kMaxActorSplashEvents> _pendingSplashEvents{};
		std::uint32_t _pendingSplashEventCount = 0u;
		winrt::com_ptr<ID3D11Buffer> _splashCB;
		winrt::com_ptr<ID3D11Buffer> _splashPoolBuf;
		winrt::com_ptr<ID3D11UnorderedAccessView> _splashPoolUAV;
		winrt::com_ptr<ID3D11Buffer> _splashCursorBuf;
		winrt::com_ptr<ID3D11UnorderedAccessView> _splashCursorUAV;
		winrt::com_ptr<ID3D11Buffer> _splashInstancesBuf;
		winrt::com_ptr<ID3D11ShaderResourceView> _splashInstancesSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _splashInstancesUAV;
		winrt::com_ptr<ID3D11Buffer> _splashCountBuf;
		winrt::com_ptr<ID3D11ShaderResourceView> _splashCountSRV;
		winrt::com_ptr<ID3D11Buffer> _splashIndirectBuf;
		winrt::com_ptr<ID3D11UnorderedAccessView> _splashIndirectUAV;
		winrt::com_ptr<ID3D11BlendState> _splashBlendState;
		winrt::com_ptr<ID3D11DepthStencilState> _splashDepthDisabled;
		winrt::com_ptr<ID3D11RasterizerState> _splashRasterizer;
		winrt::com_ptr<ID3D11ShaderResourceView> _splashFoamSrv;
		winrt::com_ptr<ID3D11ShaderResourceView> _splashFlipbookSrv;
		winrt::com_ptr<ID3D11ShaderResourceView> _splashDropSrv;
		winrt::com_ptr<ID3D11ComputeShader> _splashClearCS;
		winrt::com_ptr<ID3D11ComputeShader> _splashSurfaceCS;
		winrt::com_ptr<ID3D11ComputeShader> _splashActorCS;
		winrt::com_ptr<ID3D11ComputeShader> _splashSimulateCS;
		winrt::com_ptr<ID3D11ComputeShader> _splashArgsCS;
		winrt::com_ptr<ID3D11VertexShader> _splashVS;
		winrt::com_ptr<ID3D11PixelShader> _splashPS;

		settings::LiveSettings<water_effects::kSchema> _live;
		const Settings& _settings = _live.Get();

		mutable std::mutex _validationMutex;
		std::string _validationDetail;
	};
}
