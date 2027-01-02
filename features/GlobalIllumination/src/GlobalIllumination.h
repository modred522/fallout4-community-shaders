#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "GlobalIlluminationSettings.h"
#include "Render/FullscreenPass.h"
#include "ShaderDefines.h"
#include "Utils/CSBuffer.h"

#include <DirectXMath.h>
#include <d3d11.h>
#include <winrt/base.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>

namespace cs::features
{
	class GlobalIllumination : public ShaderFeature<global_illumination::kShaderDefines>
	{
	public:
		static GlobalIllumination* GetSingleton();

		std::string_view GetName() const override { return "GlobalIllumination"; }
		std::string_view GetDisplayName() const override { return "Global Illumination"; }
		std::string GetCategory() const override { return FeatureCategories::kLighting; }
		std::string GetFeatureSummary() const override
		{
			return "Real-time world-space global illumination (4-cascade 128^3 brickmap + 6-face surface cache + LLF local lights + 3-cascade DDGI + 0.1-2.5 m near-field trace).";
		}

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void OnDataLoaded() override;
		void CollectStartupShaders(std::vector<util::PrewarmShaderSpec>& a_out) const override;
		void OnD3D11Ready(IDXGIAdapter* a_adapter, ID3D11Device* a_device) override;
		void Prepass() override;
		void WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4) override;
		void OnEnabledChanged(bool a_enabled) noexcept override;
		void DrawSettings() override;
		bool ReloadShaders(std::string& a_error) override;

		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink& a_sink) const override;
		std::uint64_t EstimateVramBytes() const noexcept override { return _allocatedVramBytes.load(std::memory_order_relaxed); }
		std::span<const FeatureDebugView> GetDebugViews() const noexcept override;
		void SetDebugView(std::string_view a_view) noexcept override;

		// Render thread, inside a draw: the voxels that shadow local lights (FO4/VoxelLocalShadow.hlsli).
		void BindVoxelDensity(ID3D11DeviceContext* a_context) const;

		using Settings = global_illumination::Settings;

		static constexpr std::uint32_t kCascadeCount = 4u;
		static constexpr std::uint32_t kGridDim = 128u;
		static constexpr std::uint32_t kBrickSize = 4u;
		static constexpr std::uint32_t kBrickGridDim = 32u;
		static constexpr std::uint32_t kSurfGridDim = 64u;
		static constexpr std::uint32_t kSurfTotalSlices = 14u;  // L0(6) + L1(6) + L2(1) + L3(1)
		static constexpr std::uint32_t kSunShadowRes = 2048u;
		static constexpr std::uint32_t kTerrainRes = 256u;
		static constexpr float kUnitsPerMeter = 70.0f;
		// Physical voxel sizes (m): outdoor 0.4/0.8/1.6/3.2 m (51.2..409.6 m),
		// interior (estimated, tuned in Phase 2) 0.15/0.30/0.60/1.20 m (19.2..153.6 m) to resolve 0.25 m thin walls.
		static constexpr std::array<float, kCascadeCount> kVoxelSizeMeters{ 0.4f, 0.8f, 1.6f, 3.2f };
		static constexpr std::array<float, kCascadeCount> kInteriorVoxelSizeMeters{ 0.15f, 0.30f, 0.60f, 1.20f };

		// Phase 3: 3-cascade 24x24x10 toroidal DDGI probe volume (17,280 probes total).
		static constexpr std::uint32_t kProbeCascadeCount = 3u;
		static constexpr std::uint32_t kProbeDimX = 24u;
		static constexpr std::uint32_t kProbeDimY = 24u;
		static constexpr std::uint32_t kProbeDimZ = 10u;
		static constexpr std::uint32_t kProbesPerCascade = kProbeDimX * kProbeDimY * kProbeDimZ;
		static constexpr std::uint32_t kTotalProbes = kProbeCascadeCount * kProbesPerCascade;
		static constexpr std::uint32_t kProbeAtlasCols = kProbeDimX * kProbeDimZ;          // 240
		static constexpr std::uint32_t kProbeAtlasRows = kProbeCascadeCount * kProbeDimY;  // 72
		static constexpr std::uint32_t kBounceTileSize = 8u;                               // 6x6 + 1px border -> 1920x576
		static constexpr std::uint32_t kVisTileSize = 16u;                                 // 14x14 + 1px border -> 3840x1152
		static constexpr std::uint32_t kMaxRaysPerProbe = 128u;
		static constexpr std::uint32_t kProbeBatchStride = 4u;
		static constexpr std::uint32_t kProbeBatchCount = kTotalProbes / kProbeBatchStride;  // 4,320 / frame
		static constexpr float kIrradianceGamma = 5.0f;                                      // Majercik 2019 §4.4
		// Physical probe spacings (m): outdoor 2.0/6.0/18.0 m (48/144/432 m -> +-216 m XY, +-90 m Z, matching L3 409.6 m voxels),
		// interior (estimated, tuned in Phase 2) 0.85/2.20/6.00 m (20.4/52.8/144.0 m).
		static constexpr std::array<float, kProbeCascadeCount> kProbeSpacingMeters{ 2.0f, 6.0f, 18.0f };
		static constexpr std::array<float, kProbeCascadeCount> kInteriorProbeSpacingMeters{ 0.85f, 2.20f, 6.00f };

		static constexpr const std::array<float, kCascadeCount>& ActiveVoxelSizeMeters(bool a_interior) noexcept
		{
			return a_interior ? kInteriorVoxelSizeMeters : kVoxelSizeMeters;
		}
		static constexpr const std::array<float, kProbeCascadeCount>& ActiveProbeSpacingMeters(bool a_interior) noexcept
		{
			return a_interior ? kInteriorProbeSpacingMeters : kProbeSpacingMeters;
		}

		// Read-only GPU view snapshot for Phase 5 Atmosphere interior Froxel anti-wall-leak voxel visibility & DDGI air
		// bounce (+0 MB extra VRAM; degrades cleanly to false whenever interior GI is inactive or uninitialized).
		struct InteriorFroxelBindings
		{
			bool voxelValid = false;
			bool ddgiValid = false;
			ID3D11ShaderResourceView* solidBricks = nullptr;
			ID3D11ShaderResourceView* occMip0 = nullptr;
			ID3D11ShaderResourceView* ddgiBounce = nullptr;
			ID3D11ShaderResourceView* ddgiVisibility = nullptr;
			ID3D11ShaderResourceView* ddgiProbeState = nullptr;
			std::int32_t brickOrigin[2][4]{};
			float voxelSizes[4]{};
		};
		[[nodiscard]] InteriorFroxelBindings GetInteriorFroxelBindings() const noexcept;
		// True while real-time GI bounce is active in the current domain (outdoors, or indoors with EnableInteriorGI).
		// Used by Phase 6 AO Stage 2 to seamlessly hand VB-GTAO off to 0.02-0.60 m micro-contact mode.
		[[nodiscard]] bool IsBounceActiveThisDomain() const noexcept;
		// Phase D2b: When DXR Hardware RTGI is active, suspend D3D11 128^3 voxel/DDGI passes and release GPU memory (~80-100 MiB).
		void SetExternalRtGiOverride(bool a_active) noexcept;

		ExternalOverrideInfo GetExternalOverride() const noexcept override
		{
			if (!_externalRtGiOverride.load(std::memory_order_acquire))
				return {};
			return {
				.scope = ExternalOverrideScope::kFull,
				.ownerFeature = "RayTracing",
				.shortTag = "RT",
				.badgeEn = "RT Active",
				.badgeZh = "由光追接管",
				.reasonEn = "Ray Tracing (RTGI) is currently handling global illumination, so DDGI is paused automatically at zero cost. Settings below remain editable and resume immediately if RTGI is turned off.",
				.reasonZh = "当前已开启硬件光追全局光照（RTGI），DDGI 已自动休眠（零开销）。下方参数仍可随时预览和调整，关闭 RTGI 后立即恢复生效。",
			};
		}

	private:
		struct alignas(16) MaintenanceCB
		{
			std::int32_t MinBrickAndCascade[4];
			std::uint32_t BrickDimsAndFlags[4];
			float TerrainOriginAndInv[4];
		};
		static_assert(sizeof(MaintenanceCB) == 48);

		struct alignas(16) SurfaceInjectCB
		{
			std::int32_t CascadeBrickOrigin[kCascadeCount][4];
			float CascadeVoxelSize[4];
			std::uint32_t RenderDimsAndJitter[4];
		};
		static_assert(sizeof(SurfaceInjectCB) == 96);

		struct alignas(16) SurfaceRelightCB
		{
			std::int32_t CascadeBrickOrigin[kCascadeCount][4];
			float CascadeVoxelSize[4];
			float SunOrigin[4];
			float SunRight[4];
			float SunUp[4];
			float SunDepth[4];
			std::uint32_t CascadeAndFlags[4];
			std::int32_t PrevProbeOrigin[kProbeCascadeCount][4];
			float PrevProbeSpacingsAndMultiBounce[4];
			float PrevProbeParams[4];
		};
		static_assert(sizeof(SurfaceRelightCB) == 240);

		struct alignas(16) ClearProbesCB
		{
			std::int32_t MinProbeAndCascade[4];
			std::uint32_t ProbeDimsAndFlags[4];
		};
		static_assert(sizeof(ClearProbesCB) == 32);

		struct alignas(16) TraceProbesCB
		{
			std::int32_t CascadeBrickOrigin[kCascadeCount][4];
			float CascadeVoxelSize[4];
			std::int32_t ProbeOrigin[kProbeCascadeCount][4];
			float ProbeSpacings[4];
			float RayRotRow0[4];
			float RayRotRow1[4];
			float RayRotRow2[4];
			std::uint32_t TraceParams[4];
		};
		static_assert(sizeof(TraceProbesCB) == 208);

		struct alignas(16) UpdateProbesCB
		{
			std::int32_t ProbeOrigin[kProbeCascadeCount][4];
			float ProbeSpacings[4];
			float RayRotRow0[4];
			float RayRotRow1[4];
			float RayRotRow2[4];
			float BlendParams[4];
			std::uint32_t UpdateParams[4];
		};
		static_assert(sizeof(UpdateProbesCB) == 144);

		struct alignas(16) RelocateProbesCB
		{
			std::int32_t CascadeBrickOrigin[kCascadeCount][4];
			float CascadeVoxelSize[4];
			std::int32_t ProbeOrigin[kProbeCascadeCount][4];
			float ProbeSpacings[4];
			float RayRotRow0[4];
			float RayRotRow1[4];
			float RayRotRow2[4];
			std::uint32_t RelocateParams[4];
		};
		static_assert(sizeof(RelocateProbesCB) == 208);

		struct alignas(16) NearFieldCB
		{
			std::uint32_t Dims[4];
			float InvDims[4];
			float Params[4];
			std::uint32_t Flags[4];
		};
		static_assert(sizeof(NearFieldCB) == 64);

		struct alignas(16) DebugCB
		{
			std::int32_t CascadeBrickOrigin[kCascadeCount][4];
			float CascadeVoxelSize[4];
			std::uint32_t RenderDimsAndMode[4];
			float SunOrigin[4];
			float SunRight[4];
			float SunUp[4];
			float SunDepth[4];
			std::int32_t ProbeOrigin[kProbeCascadeCount][4];
			float ProbeSpacingsAndIntensity[4];
			float ProbeParams[4];
		};
		static_assert(sizeof(DebugCB) == 240);

		struct DirtyBrickRegion
		{
			std::uint32_t cascade = 0;
			std::int32_t minBrick[3]{};
			std::int32_t maxBrick[3]{};  // exclusive
		};

		struct Texture3DResource
		{
			winrt::com_ptr<ID3D11Texture3D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		};

		struct Texture3DMipResource
		{
			winrt::com_ptr<ID3D11Texture3D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, 3> mipUavs;
		};

		struct Texture2DResource
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		};

		struct Depth2DResource
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11DepthStencilView> dsv;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
		};

		struct StructuredBufferResource
		{
			winrt::com_ptr<ID3D11Buffer> buffer;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		};

		GlobalIllumination() = default;

		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }

		static std::array<std::int32_t, 3> ComputeDesiredProbeOrigin(const float (&a_camPos)[3], std::uint32_t a_cascade, bool a_interior) noexcept;
		[[nodiscard]] bool ResolveGiDomain(bool& a_outInterior) const noexcept;

		bool CompileShaders(std::string* a_error = nullptr);
		bool CreateResources(ID3D11Device* a_device);
		void ReleaseVoxelAndDdgiResources() noexcept;
		void UpdateVramBytes() noexcept;
		bool EnsureNearFieldResources(ID3D11Device* a_device, std::uint32_t a_renderW, std::uint32_t a_renderH);
		void UpdateTerrainHeightmap(ID3D11DeviceContext* a_context);
		bool UpdateSunShadowMap(ID3D11DeviceContext* a_context, const float (&a_camPos)[3], bool a_interior, bool a_hasSunShadows, bool a_forceRefresh);
		void InjectSurfaceGBuffer(ID3D11DeviceContext* a_context, bool a_interior);
		void RelightSurfaceCache(ID3D11DeviceContext* a_context, bool a_interior, bool a_hasSunShadows, bool a_relightAll);
		void ClearProbeBox(ID3D11DeviceContext* a_context, std::uint32_t a_cascade, std::int32_t a_x0, std::int32_t a_x1, std::int32_t a_y0, std::int32_t a_y1, std::int32_t a_z0, std::int32_t a_z1);
		void UpdateDDGIProbes(ID3D11DeviceContext* a_context, const float (&a_camPos)[3], bool a_interior, bool a_forceReset, bool a_geometryChanged);
		void BindCompositeResources(ID3D11DeviceContext* a_context, bool a_ready);
		void QueueFullCascadeRebuild(std::uint32_t a_cascade);
		void QueueScrollSlabs(std::uint32_t a_cascade, const std::array<std::int32_t, 3>& a_oldOrigin, const std::array<std::int32_t, 3>& a_newOrigin);
		void QueueDirtyBound(const RE::NiBound& a_bound, bool a_interior);
		void OnPreDeferredLights();
		void OnPostDeferredLights();
		void DrawDebugOverlay();

		settings::LiveSettings<global_illumination::kSchema> _live;
		const Settings& _settings = _live.Get();

		std::atomic_bool _resourcesReady{ false };
		std::atomic_bool _shadersReady{ false };
		std::atomic_bool _gridInitialized{ false };
		std::atomic_bool _voxelDensityReady{ false };
		std::atomic_bool _probesInitialized{ false };
		std::atomic_bool _nfReady{ false };
		std::atomic_bool _forceRebuild{ true };
		std::atomic_uint32_t _uiDebugView{ 0u };
		std::atomic_uint32_t _pendingCount{ 0u };
		std::atomic_uint64_t _regionsUpdatedTotal{ 0u };
		std::atomic_uint32_t _regionsUpdatedLastFrame{ 0u };
		std::atomic_uint32_t _terrainReady{ 0u };
		std::atomic_uint64_t _sunShadowUpdatesTotal{ 0u };
		std::atomic_uint64_t _ddgiUpdatesTotal{ 0u };
		std::atomic_bool _interiorActive{ false };
		std::atomic_bool _externalRtGiOverride{ false };
		std::atomic_uint64_t _allocatedVramBytes{ 0 };

		// Render thread only.
		bool _activeLastFrame = false;
		bool _lastInteriorMode = false;
		bool _lastInteriorOverhaulActive = false;
		bool _voxelDensityStale = true;
		RE::TESFormID _lastInteriorCellId = 0u;
		std::uint32_t _lastSettingsMask = 0xFFFFFFFFu;
		std::uint32_t _surfaceFrameIndex = 0u;
		std::uint32_t _relightFarCursor = 1u;
		std::uint32_t _ddgiFrameIndex = 0u;
		bool _lastLightingValid = false;
		std::array<float, 3> _lastLightDir{ 0.0f, 0.0f, 1.0f };
		float _lastLightLuma = 0.0f;
		std::array<std::array<std::int32_t, 3>, kCascadeCount> _brickOrigin{};
		std::array<std::array<std::int32_t, 3>, kProbeCascadeCount> _probeOrigin{};
		std::deque<DirtyBrickRegion> _pendingRegions;
		std::vector<RE::NiBound> _scratchDirtyBounds;

		// 5x5 cell TESObjectLAND terrain heightfield cache (0.00 ms/frame steady state).
		std::int32_t _terrainGridX = 0;
		std::int32_t _terrainGridY = 0;
		std::uint32_t _terrainWorldId = 0u;
		std::uint32_t _terrainLandMask = 0u;
		float _terrainOriginX = 0.0f;
		float _terrainOriginY = 0.0f;
		bool _terrainHasData = false;

		// Phase 2: Event-driven 2048^2 GI sun ortho shadow map basis (render thread only).
		bool _sunShadowValid = false;
		std::array<float, 3> _sunAnchorPos{};
		std::array<float, 3> _sunLastDir{ 0.0f, 0.0f, 1.0f };
		std::array<float, 3> _sunRight{ 1.0f, 0.0f, 0.0f };
		std::array<float, 3> _sunUp{ 0.0f, 1.0f, 0.0f };
		std::array<float, 3> _sunDepth{ 0.0f, 0.0f, -1.0f };
		float _sunHalfExtent = 204.8f * kUnitsPerMeter;  // 409.6 m total -> 0.20 m/texel at 2048
		float _sunHalfDepth = 350.0f * kUnitsPerMeter;   // 700.0 m depth span

		// Phase 1 GPU resources (2.39 MB).
		Texture3DResource _solidBricks;    // 64x32x128 R32_UINT (1.00 MB)
		Texture3DResource _foliageBricks;  // 64x32x128 R32_UINT (1.00 MB)
		Texture3DResource _occMip0;        // 32x32x128 R8_UINT  (128 KB)
		Texture3DResource _occMip1;        // 16x16x64  R8_UINT  (16 KB)
		Texture3DResource _occMip2;        // 8x8x32    R8_UINT  (2 KB)
		Texture2DResource _terrainHeight;  // 256x256   R32_FLOAT (256 KB)

		// Phase B Interior Light Overhaul: 3-mip toroidal R8_UNORM solid voxel density volumes (C0 0.15 m, C1 0.30 m, 4.56 MB).
		std::array<Texture3DMipResource, 2> _voxelDensity;
		winrt::com_ptr<ID3D11SamplerState> _linearWrapSampler;

		// Phase 2 GPU resources (46.00 MB -> cumulative 48.39 MB).
		Depth2DResource _sunShadowMap;       // 2048x2048 D32_FLOAT / R32_FLOAT (16.00 MB)
		Texture3DResource _surfaceAlbedo;    // 64x64x896 R8G8B8A8_UNORM        (14.00 MB)
		Texture3DResource _surfaceRadiance;  // 64x64x896 R11G11B10_FLOAT       (14.00 MB)
		Texture3DResource _surfaceEmissive;  // 64x64x128 R11G11B10_FLOAT       (2.00 MB, L0+L1)
		winrt::com_ptr<ID3D11SamplerState> _shadowCmpSampler;

		// Phase 3 DDGI GPU resources (31.10 MB -> cumulative 79.49 MB / 100 MB budget).
		Texture2DResource _ddgiBounceAtlas;       // 1920x576  R11G11B10_FLOAT (4.42 MB)
		Texture2DResource _ddgiVisibilityAtlas;   // 3840x1152 RG16_FLOAT      (17.69 MB)
		Texture2DResource _ddgiProbeState;        // 240x72    RGBA16_FLOAT    (0.14 MB)
		StructuredBufferResource _ddgiRayBuffer;  // 4320x128 x 16 B GIRayHit  (8.85 MB)

		// Phase 4A Near-Field Screen Trace GPU resources (<= 16.59 MB at 4K -> cumulative <= 96.08 MB / 100 MB budget).
		Texture2DResource _nfDepth;
		Texture2DResource _nfPrevDepth;
		Texture2DResource _nfRadiance;
		Texture2DResource _nfRaw;
		std::array<Texture2DResource, 2> _nfHistory;
		std::uint32_t _nfWidth = 0u;
		std::uint32_t _nfHeight = 0u;
		std::uint32_t _nfScale = 4u;
		std::uint32_t _nfHistoryIndex = 0u;
		std::uint32_t _nfFrameIndex = 0u;
		bool _nfHistoryValid = false;

		std::unique_ptr<cs::buffer::ConstantBuffer> _maintenanceCB;
		std::unique_ptr<cs::buffer::ConstantBuffer> _injectCB;
		std::unique_ptr<cs::buffer::ConstantBuffer> _relightCB;
		std::unique_ptr<cs::buffer::ConstantBuffer> _clearProbesCB;
		std::unique_ptr<cs::buffer::ConstantBuffer> _traceProbesCB;
		std::unique_ptr<cs::buffer::ConstantBuffer> _updateProbesCB;
		std::unique_ptr<cs::buffer::ConstantBuffer> _relocateProbesCB;
		std::unique_ptr<cs::buffer::ConstantBuffer> _nearFieldCB;
		std::unique_ptr<cs::buffer::ConstantBuffer> _debugCB;
		cs::render::FullscreenPass _fullscreenPass;

		winrt::com_ptr<ID3D11ComputeShader> _clearCS;
		winrt::com_ptr<ID3D11ComputeShader> _injectTerrainCS;
		winrt::com_ptr<ID3D11ComputeShader> _mip0CS;
		winrt::com_ptr<ID3D11ComputeShader> _mip1CS;
		winrt::com_ptr<ID3D11ComputeShader> _mip2CS;
		winrt::com_ptr<ID3D11ComputeShader> _densityMipsCS;
		winrt::com_ptr<ID3D11ComputeShader> _injectSurfaceCS;
		winrt::com_ptr<ID3D11ComputeShader> _relightSurfaceCS;
		winrt::com_ptr<ID3D11ComputeShader> _clearProbesCS;
		winrt::com_ptr<ID3D11ComputeShader> _traceProbesCS;
		winrt::com_ptr<ID3D11ComputeShader> _updateBounceCS;
		winrt::com_ptr<ID3D11ComputeShader> _updateVisCS;
		winrt::com_ptr<ID3D11ComputeShader> _relocateProbesCS;
		winrt::com_ptr<ID3D11ComputeShader> _nfPrepareCS;
		winrt::com_ptr<ID3D11ComputeShader> _nfTraceCS;
		winrt::com_ptr<ID3D11ComputeShader> _nfTemporalCS;
		winrt::com_ptr<ID3D11ComputeShader> _nfBilateralCS;
		winrt::com_ptr<ID3D11PixelShader> _debugPS;
		bool _debugPSFailed = false;
	};
}
