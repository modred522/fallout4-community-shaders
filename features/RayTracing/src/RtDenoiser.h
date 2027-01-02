// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <DirectXMath.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <winrt/base.h>

#include "LightData.h"
#include "RayTracingSettings.h"
#include "Render/D3D12/D3D12Channel.h"
#include "Render/D3D12/D3D12MultiQueueTimer.h"
#include "Render/FrameBuffer.h"
#include "Render/ShadowCascades.h"
#include "Render/SharedDataLayout.h"

namespace cs::render
{
	class D3D12Backend;
}

namespace cs::render::d3d12
{
	class RayTracingScene;
}

namespace cs::features::ray_tracing
{
	enum class RtOutputDebugMode : std::uint32_t
	{
		kOff = 0,
		kSunShadow = 1,
		kLocalShadow = 2,
		kGi = 3,
		kReflections = 4,
		kRadianceCache = 5
	};

	struct RtPassOutputs
	{
		ID3D11ShaderResourceView* sunShadowSrv = nullptr;    // t48 PhysicalShadowMask (R8G8_UNORM)
		ID3D11ShaderResourceView* sunCascadeSrv = nullptr;   // t18 SunCascadeMirror & Skylighting/SSS (512x512x3 R16_UNORM)
		ID3D11ShaderResourceView* localTagsSrv = nullptr;    // t62 RtLocalShadowTags (R16G16B16A16_UINT)
		ID3D11ShaderResourceView* localVisSrv = nullptr;     // t63 RtLocalShadowVis (R8G8B8A8_UNORM)
		ID3D11ShaderResourceView* giSrv = nullptr;           // t123 GINearField (R16G16B16A16_FLOAT)
		ID3D11ShaderResourceView* reflectionsSrv = nullptr;  // t46 SSRDeferredTexture (R16G16B16A16_FLOAT)
		engine::SunCascadeSnapshot sunCascadeSnapshot{};
		bool sunProduced = false;
		bool sunCascadeProduced = false;
		bool localProduced = false;
		bool giProduced = false;
		bool reflectionsProduced = false;
		bool sunHalfRes = false;
		bool localHalfRes = false;
		bool giHalfRes = false;
		bool reflectionsHalfRes = false;
		std::uint32_t sunActiveW = 0;
		std::uint32_t sunActiveH = 0;
		std::uint32_t localActiveW = 0;
		std::uint32_t localActiveH = 0;
		std::uint32_t giActiveW = 0;
		std::uint32_t giActiveH = 0;
		std::uint32_t reflActiveW = 0;
		std::uint32_t reflActiveH = 0;
	};

	struct RtDenoiserStats
	{
		bool ready = false;
		double denoiserVramMiB = 0.0;
		double cacheVramMiB = 0.0;
		double sharedOutVramMiB = 0.0;
		double totalVramMiB = 0.0;
		double lastSunGpuMs = 0.0;
		double lastSunCascadeGpuMs = 0.0;
		double lastLocalGpuMs = 0.0;
		double lastCacheGpuMs = 0.0;
		double lastGiGpuMs = 0.0;
		double lastRestirGiGpuMs = 0.0;
		double lastReflGpuMs = 0.0;
		std::uint32_t activeWorldLights = 0;
	};

	// Phase P6-P1: Carries prepared per-frame GPU descriptors & state between Stage 1 (Shadows)
	// and Stage 2 (RadianceCache + RTGI + ReSTIR GI + Reflections + PrevDepthCopy) when two-phase
	// fence pipelining is enabled so D3D11 DeferredLightsImpl overlaps Stage 2 on the GPU.
	struct RtStageContext
	{
		bool hasPendingStage2 = false;
		bool doGi = false;
		bool doRestirGi = false;
		bool doRefl = false;
		bool hasCanonDepth = false;
		bool resetNow = false;
		bool lightGridBuilt = false;
		std::uint32_t frameSlot = 0;
		std::uint32_t renderWidth = 0;
		std::uint32_t renderHeight = 0;
		std::uint32_t giActW = 0;
		std::uint32_t giActH = 0;
		std::uint32_t reflActW = 0;
		std::uint32_t reflActH = 0;
		std::uint32_t atrousPasses = 0;
		float gridOriginX = 0.0f;
		float gridOriginY = 0.0f;
		float gridOriginZ = 0.0f;
		float gridInvCell = 0.0f;
		float reflBlendWeight = 1.0f;
		D3D12_GPU_VIRTUAL_ADDRESS frameCbGpuAddress = 0;
		D3D12_GPU_VIRTUAL_ADDRESS tlasGpuAddress = 0;
		Settings effectiveSettings{};
	};

	// Pure GPL-3.0 SM6.6 Bindless DXR 1.1 Trace + Denoiser Suite.
	// Runs all active Phase D2 passes inside RayTracing's SINGLE D3D12 command list batch:
	//   1. D2a Sun/Moon Soft Shadows -> Tile-classified penumbra A-Trous -> shared t48
	//   2. D2a Per-Light Local Shadows -> Integer Light-ID tag-matched filter -> shared t62/t63
	//   3. D2b Surface-Anchored Spatial Hash Radiance Cache (16-bounce, 0 thin-wall leaks)
	//   4. D2b 1-spp RTGI -> Variance-guided SVGF/ReBLUR denoiser -> shared t123
	//   5. D2c 1-spp GGX VNDF RT Reflections -> Virtual-hit parallax denoiser -> shared t46
	// Strictly allocates 0 MiB when disabled; releases unused sub-feature buffers immediately via DeferredRelease.
	class RtDenoiser
	{
	public:
		RtDenoiser() = default;
		~RtDenoiser();

		RtDenoiser(const RtDenoiser&) = delete;
		RtDenoiser& operator=(const RtDenoiser&) = delete;

		[[nodiscard]] bool Initialize(render::D3D12Backend& a_backend) noexcept;
		void Shutdown(bool a_abandonOnFault = false) noexcept;
		[[nodiscard]] bool ReloadShaders(std::string* a_error = nullptr) noexcept;
		void ResetHistory() noexcept { _resetPending = true; }

		[[nodiscard]] bool IsReady() const noexcept { return _initialized; }

		// D3D11 side (before JoinD3D11): copies ImageBasedLighting's 4x1 SkyIBL SH texture into a tiny 32-byte shared texture
		// and performs a zero-stall async 5x5 R16F readback of Atmosphere's 3D CloudOcclusionCube along sunDir.
		void PrepareD3D11Inputs(
			ID3D11DeviceContext* a_context11,
			bool a_needSkyIbl,
			bool a_inInterior = false,
			const DirectX::XMFLOAT3* a_sunDir = nullptr) noexcept;

		// D3D11 side (OnPreImagespace): captures half-res linear HDR PrevSceneColor from RT::kMain for textured RT reflections.
		void CapturePrevSceneColorD3D11(
			ID3D11DeviceContext* a_context11,
			ID3D11ShaderResourceView* a_mainColorSrv,
			std::uint32_t a_allocWidth,
			std::uint32_t a_allocHeight,
			std::uint32_t a_renderWidth,
			std::uint32_t a_renderHeight) noexcept;

		// Records Stage 1 (SunCascade + SunShadows + LocalShadows). When a_splitStage2 is true and GI/Reflections
		// are enabled, returns a_outStage.hasPendingStage2 == true so caller can signal fenceShadows early and
		// record Stage 2 into a second command list via RecordRadianceStage(). When a_splitStage2 is false (or
		// GI/Reflections are inactive), completes all passes inline inside a_list4.
		[[nodiscard]] RtPassOutputs RecordShadowStage(
			ID3D12GraphicsCommandList4* a_list4,
			std::uint32_t a_frameSlot,
			render::d3d12::RayTracingScene& a_scene,
			const engine::WorldCameraRecord& a_camera,
			const render::FrameDataCB& a_frameData,
			const render::SharedDataCB& a_sharedData,
			const render::FO4SharedDataCB& a_fo4Data,
			std::uint32_t a_allocWidth,
			std::uint32_t a_allocHeight,
			std::uint32_t a_renderWidth,
			std::uint32_t a_renderHeight,
			std::span<const light_limit_fix::LightData> a_worldLights,
			std::span<const light_limit_fix::ConeData> a_worldCones,
			const Settings& a_effectiveSettings,
			render::d3d12::InteropBatchScope& a_batch,
			render::d3d12::D3D12MultiQueueTimer& a_timer,
			render::d3d12::D3D12MultiQueueTimer::Record& a_timing,
			float a_reflBlendWeight,
			bool a_splitStage2,
			RtStageContext& a_outStage) noexcept;

		// Records Stage 2 (RadianceCache + RTGI + ReSTIR GI + Reflections + CopyPrevCanonDepth) into a_list4Stage2
		// after Stage 1 has already signaled fenceShadows to D3D11 DeferredLightsImpl.
		void RecordRadianceStage(
			ID3D12GraphicsCommandList4* a_list4,
			const RtStageContext& a_stage,
			RtPassOutputs& a_inOutOutputs,
			render::d3d12::InteropBatchScope& a_batch,
			render::d3d12::D3D12MultiQueueTimer& a_timer,
			render::d3d12::D3D12MultiQueueTimer::Record& a_timing,
			bool a_rebindRootAndSharedInputs = true) noexcept;

		// Single-batch convenience wrapper (records Stage 1 + Stage 2 inline inside a_list4; used by D3D12ChannelTests).
		[[nodiscard]] RtPassOutputs RecordPasses(
			ID3D12GraphicsCommandList4* a_list4,
			std::uint32_t a_frameSlot,
			render::d3d12::RayTracingScene& a_scene,
			const engine::WorldCameraRecord& a_camera,
			const render::FrameDataCB& a_frameData,
			const render::SharedDataCB& a_sharedData,
			const render::FO4SharedDataCB& a_fo4Data,
			std::uint32_t a_allocWidth,
			std::uint32_t a_allocHeight,
			std::uint32_t a_renderWidth,
			std::uint32_t a_renderHeight,
			std::span<const light_limit_fix::LightData> a_worldLights,
			std::span<const light_limit_fix::ConeData> a_worldCones,
			const Settings& a_effectiveSettings,
			render::d3d12::InteropBatchScope& a_batch,
			render::d3d12::D3D12MultiQueueTimer& a_timer,
			render::d3d12::D3D12MultiQueueTimer::Record& a_timing,
			float a_reflBlendWeight = 1.0f) noexcept;

		[[nodiscard]] std::uint64_t GetTotalVramBytes() const noexcept;

		void HarvestTimings(const std::vector<render::d3d12::GpuTimingSample>& a_samples) noexcept;

		// Blits a live 1:1 D2 debug view onto the active PostTonemap render target.
		void BlitDebugOverlayD3D11(
			ID3D11DeviceContext* a_context11,
			ID3D11RenderTargetView* a_activeRtv,
			RtOutputDebugMode a_mode,
			const RtPassOutputs& a_outputs) noexcept;

		[[nodiscard]] RtDenoiserStats GetStats() const noexcept;

	private:
		struct PrivateTexture
		{
			winrt::com_ptr<ID3D12Resource> resource;
			D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
			std::uint32_t srv = render::d3d12::kInvalidDescriptorIndex;
			std::uint32_t uav = render::d3d12::kInvalidDescriptorIndex;
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			std::uint64_t bytes = 0;

			[[nodiscard]] bool Valid() const noexcept { return resource != nullptr; }
			void Transition(ID3D12GraphicsCommandList* a_list, D3D12_RESOURCE_STATES a_target) noexcept;
		};

		struct PrivateBuffer
		{
			winrt::com_ptr<ID3D12Resource> resource;
			D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
			std::uint32_t srv = render::d3d12::kInvalidDescriptorIndex;
			std::uint32_t uav = render::d3d12::kInvalidDescriptorIndex;
			std::uint64_t bytes = 0;

			[[nodiscard]] bool Valid() const noexcept { return resource != nullptr; }
			void Transition(ID3D12GraphicsCommandList* a_list, D3D12_RESOURCE_STATES a_target) noexcept;
		};

		bool LoadPipelines(bool a_preferRuntimeDxc, std::string* a_error) noexcept;
		bool CompileDebugBlitD3D11(std::string* a_error) noexcept;

		bool CreatePrivateTexture(
			PrivateTexture& a_out,
			std::uint32_t a_w,
			std::uint32_t a_h,
			DXGI_FORMAT a_format,
			std::string_view a_name) noexcept;
		void RetirePrivateTexture(PrivateTexture& a_tex, bool a_abandonOnFault) noexcept;
		void RetireSharedTexture(std::unique_ptr<render::d3d12::SharedChannelTexture>& a_tex, bool a_abandonOnFault) noexcept;
		bool CreatePrivateBuffer(
			PrivateBuffer& a_out,
			std::uint64_t a_bytes,
			std::uint32_t a_structStride,
			std::string_view a_name,
			bool a_createSrv = false) noexcept;
		void RetirePrivateBuffer(PrivateBuffer& a_buf, bool a_abandonOnFault) noexcept;

		void EnsurePrevDepthResources(std::uint32_t a_allocW, std::uint32_t a_allocH) noexcept;
		void EnsureSunResources(bool a_needed, std::uint32_t a_w, std::uint32_t a_h) noexcept;
		void EnsureSunCascadeResources(bool a_needed) noexcept;
		void EnsureLocalResources(bool a_needed, std::uint32_t a_w, std::uint32_t a_h) noexcept;
		void EnsureCacheResources(bool a_needed) noexcept;
		void EnsureGiResources(bool a_needed, bool a_needRestir, std::uint32_t a_w, std::uint32_t a_h) noexcept;
		void EnsureReflResources(bool a_needed, std::uint32_t a_w, std::uint32_t a_h) noexcept;
		void EnsureHalfScratchResources(bool a_needed, std::uint32_t a_w, std::uint32_t a_h) noexcept;
		void EnsurePrevSceneColorResources(bool a_needed, std::uint32_t a_halfAllocW, std::uint32_t a_halfAllocH) noexcept;
		void RefreshCanonicalDepthSrv12() noexcept;
		void RefreshTerrainShadowAdoption() noexcept;

		render::D3D12Backend* _backend = nullptr;
		bool _initialized = false;
		bool _resetPending = true;
		bool _prevDepthValid = false;
		std::uint32_t _frameCounter = 0;
		std::uint32_t _prevRenderW = 0;
		std::uint32_t _prevRenderH = 0;
		std::uint32_t _sunHistIdx = 0;
		std::uint32_t _localHistIdx = 0;
		std::uint32_t _giHistIdx = 0;
		std::uint32_t _giResIdx = 0;
		std::uint32_t _giResStride = 0;
		std::uint32_t _prevGiActW = 0;
		std::uint32_t _prevGiActH = 0;
		bool _giResValid = false;
		std::uint32_t _reflHistIdx = 0;
		std::uint32_t _lastLightCount = 0;

		// SM6.6 Compute PSOs
		ID3D12PipelineState* _sunTracePso = nullptr;
		ID3D12PipelineState* _sunCascadeDepthPso = nullptr;
		ID3D12PipelineState* _localTracePso = nullptr;
		ID3D12PipelineState* _shadowDenoisePso = nullptr;
		ID3D12PipelineState* _radianceCachePso = nullptr;
		ID3D12PipelineState* _giTracePso = nullptr;
		ID3D12PipelineState* _restirGiPso = nullptr;
		ID3D12PipelineState* _reflTracePso = nullptr;
		ID3D12PipelineState* _radianceDenoisePso = nullptr;

		// Cached zero-copy CanonicalDepth SRV12
		winrt::com_ptr<ID3D12Resource> _cachedCanonDepthRes;
		std::uint32_t _canonDepthSrv = render::d3d12::kInvalidDescriptorIndex;

		// Phase O3-2: Zero-copy adopted TerrainShadows R16G16_UNORM heightmap for RtSunShadowsCS full-shadow early-out
		ID3D11Texture2D* _adoptedTerraShadowRes11 = nullptr;
		std::unique_ptr<render::d3d12::SharedChannelTexture> _adoptedTerraShadow;

		// Previous frame CanonicalDepth copy for exact temporal disocclusion
		PrivateTexture _prevCanonDepth;

		// D2a Sun Shadow buffers + O3-4 DXR 1.1 Orthographic Sun Cascade Depth (384x384x3 R16_UNORM = 0.84 MiB)
		std::unique_ptr<render::d3d12::SharedChannelTexture> _sharedSunMask;      // t48 R8G8_UNORM
		std::unique_ptr<render::d3d12::SharedChannelTexture> _sharedSunCascades;  // t18 + Skylighting/SSS R16_UNORM x3
		std::array<DirectX::XMFLOAT4X4, 3> _sunCascMat{};                         // Per-slice cached ortho matrices (staggered C1/C2)
		std::array<DirectX::XMFLOAT3, 3> _sunCascCamPos{};                        // Camera position when each slice was last traced
		DirectX::XMFLOAT3 _sunCascDir{};                                          // Sun direction when cached slices were traced
		bool _sunCascValid = false;
		bool _sunOvercastClean = false;
		std::uint32_t _sunOvercastW = 0;
		std::uint32_t _sunOvercastH = 0;
		bool _sunOvercastHalf = false;
		PrivateTexture _sunRaw;                  // R16G16_FLOAT
		std::array<PrivateTexture, 2> _sunHist;  // R8G8B8A8_UNORM (strictly isolated temporal history)
		PrivateTexture _sunPing;                 // R8G8B8A8_UNORM (A-Trous ping-pong A)
		PrivateTexture _sunPing2;                // R8G8B8A8_UNORM (A-Trous ping-pong B)
		PrivateTexture _sunTileMask;             // R8_UINT

		// D2a Local Shadow buffers (ping-pong shared textures directly + 1 small ping-pong vis for 2-pass A-Trous!)
		std::array<std::unique_ptr<render::d3d12::SharedChannelTexture>, 2> _sharedLocalTags;  // t62 RGBA16_UINT
		std::array<std::unique_ptr<render::d3d12::SharedChannelTexture>, 2> _sharedLocalVis;   // t63 RGBA8_UNORM
		PrivateTexture _localRawTags;
		PrivateTexture _localRawVis;
		PrivateTexture _localPingVis;

		// Tiny 4x1 RGBA16F (32 bytes) shared SkyIBL SH from ImageBasedLighting (zero dual-model outdoors!)
		std::unique_ptr<render::d3d12::SharedChannelTexture> _sharedSkyIbl;
		bool _skyIblValid = false;

		// Zero-stall 2-slot async 5x5 R16_FLOAT staging readback of Atmosphere's 64x64x6 3D CloudOcclusionCube along sunDir
		// (50 bytes VRAM, 0 GPU stall -> syncs RT reflections/RTGI/SunShadows 1:1 with DFLight 3D volumetric cloud shadows!).
		std::array<winrt::com_ptr<ID3D11Texture2D>, 2> _cloudOccStaging;
		std::array<bool, 2> _cloudOccInFlight{ false, false };
		std::uint32_t _cloudOccWriteSlot = 0u;
		float _volCloudOccCenter = 0.0f;
		float _volCloudOccMin5x5 = 0.0f;
		bool _volCloudOccValid = false;

		// Half-res linear HDR PrevSceneColor from RT::kMain (allocated ONLY when RT Reflections enabled -> textured hits!)
		std::unique_ptr<render::d3d12::SharedChannelTexture> _sharedPrevSceneColor;
		bool _prevSceneColorValid = false;
		std::uint32_t _prevSceneColorW = 0;
		std::uint32_t _prevSceneColorH = 0;

		// Phase O4-3: Render-resolution working allocation dimensions (with 60-frame shrink hysteresis so DRS never thrashes;
		// saves ~148 MiB VRAM under DLSS Quality 2560x1440->4K while remaining 100% identical at native 4K!).
		std::uint32_t _rtTargetW = 0;
		std::uint32_t _rtTargetH = 0;
		std::uint32_t _rtShrinkFrames = 0;

		// D2b Surface-Anchored World-Space Spatial Hash Radiance Cache (17 MiB)
		PrivateBuffer _cacheSlots;
		PrivateBuffer _cacheActiveList;
		PrivateBuffer _cacheCounter;
		winrt::com_ptr<ID3D12Resource> _zeroCounterUpload;

		// D2b RTGI + ReSTIR GI buffers
		std::unique_ptr<render::d3d12::SharedChannelTexture> _sharedGiOut;  // t123 RGBA16F
		PrivateTexture _giRaw;                                              // RGBA16F
		std::array<PrivateTexture, 2> _giHist;                              // RGBA16F (strictly isolated temporal history)
		std::array<PrivateTexture, 2> _giMom;                               // RG16F
		std::array<PrivateBuffer, 2> _giReservoirs;                         // 32 B/texel compact ReSTIR GI ping-pong reservoirs

		// D2c RT Reflections buffers
		std::unique_ptr<render::d3d12::SharedChannelTexture> _sharedReflOut;  // t46 RGBA16F
		PrivateTexture _reflRaw;                                              // RGBA16F
		PrivateTexture _reflHit;                                              // RG16F
		std::array<PrivateTexture, 2> _reflHist;                              // RGBA16F (strictly isolated temporal history)
		std::array<PrivateTexture, 2> _reflMom;                               // RG16F

		// Shared sequential dual A-Trous scratch (reused by GI then Reflections -> 100% history isolation for DenoiserPasses=0..4!)
		PrivateTexture _radiancePing;      // RGBA16F
		PrivateTexture _radiancePing2;     // RGBA16F
		PrivateTexture _radianceMomPing;   // RG16F
		PrivateTexture _radianceMomPing2;  // RG16F

		// Per-frame mapped world light, cone & O3-2 16x16x8 3D light-grid upload buffers (3 frames x 120 KiB = 360 KiB)
		static constexpr std::uint32_t kMaxUploadedLights = 512u;
		static constexpr std::uint32_t kLightGridDimX = 16u;
		static constexpr std::uint32_t kLightGridDimY = 16u;
		static constexpr std::uint32_t kLightGridDimZ = 8u;
		static constexpr std::uint32_t kLightGridCellCount = kLightGridDimX * kLightGridDimY * kLightGridDimZ;
		std::array<winrt::com_ptr<ID3D12Resource>, render::d3d12::kFramesInFlight> _lightUploadBuf;
		std::array<std::uint8_t*, render::d3d12::kFramesInFlight> _lightUploadPtr{};
		std::array<std::uint32_t, render::d3d12::kFramesInFlight> _lightUploadSrv{
			render::d3d12::kInvalidDescriptorIndex, render::d3d12::kInvalidDescriptorIndex, render::d3d12::kInvalidDescriptorIndex
		};
		std::array<std::uint32_t, render::d3d12::kFramesInFlight> _coneUploadSrv{
			render::d3d12::kInvalidDescriptorIndex, render::d3d12::kInvalidDescriptorIndex, render::d3d12::kInvalidDescriptorIndex
		};
		std::array<std::uint32_t, render::d3d12::kFramesInFlight> _lightGridSrv{
			render::d3d12::kInvalidDescriptorIndex, render::d3d12::kInvalidDescriptorIndex, render::d3d12::kInvalidDescriptorIndex
		};

		// D3D11 Debug Blit & Half-Res PrevSceneColor Downsample passes
		winrt::com_ptr<ID3D11ComputeShader> _debugBlitCS;
		winrt::com_ptr<ID3D11ComputeShader> _downsamplePrevColorCS;
		winrt::com_ptr<ID3D11Buffer> _debugBlitCB;
		winrt::com_ptr<ID3D11Texture2D> _debugTempTex;
		winrt::com_ptr<ID3D11UnorderedAccessView> _debugTempUav;

		// Reusable CPU sort scratch for prioritizing nearest/brightest world lights (0 heap allocs steady-state!)
		std::vector<std::pair<float, std::uint32_t>> _lightOrder;
		std::vector<light_limit_fix::LightData> _sortedLights;
		std::vector<light_limit_fix::ConeData> _sortedCones;

		// GPU timings
		double _lastSunMs = 0.0;
		double _lastSunCascadeMs = 0.0;
		double _lastLocalMs = 0.0;
		double _lastCacheMs = 0.0;
		double _lastGiMs = 0.0;
		double _lastRestirGiMs = 0.0;
		double _lastReflMs = 0.0;
	};
}  // namespace cs::features::ray_tracing
