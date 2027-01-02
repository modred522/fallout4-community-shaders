#pragma once

#include "Render/FrameBuffer.h"

#include <DirectXMath.h>
#include <array>
#include <cstdint>
#include <string>

struct ID3D11DepthStencilView;
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11UnorderedAccessView;
struct IDXGIAdapter;

namespace cs::features::scene_engine
{
	struct GiRegionInjectionDesc
	{
		std::uint32_t cascadeIndex = 0;
		float voxelSizeUnits = 28.0f;
		std::array<float, 3> boxMinWorld{};
		std::array<float, 3> boxMaxWorld{};
		std::array<std::int32_t, 3> regionMinVoxel{};
		std::array<std::int32_t, 3> regionMaxVoxel{};
		bool includeFoliage = true;
		bool writeOccupancy = true;
		bool writeAlbedo = true;
	};

	struct SnanRayTracingInfo
	{
		std::string snanFilePath;
		std::uint32_t worldFormId = 0;
		bool activeThisFrame = false;
		DirectX::XMFLOAT3 worldOffset{ 0.0f, 0.0f, 0.0f };
		std::array<std::uint32_t, 2048u> loadedCellMask{};
	};

	struct DistantNaniteStats
	{
		bool loaded = false;
		bool activeThisFrame = false;
		bool childSkylineActive = false;
		bool vanillaLodSuppressed = false;
		bool autoBakeRunning = false;
		bool usedGenericFallback = false;
		bool bakerPresent = false;
		std::uint32_t worldFormId = 0;
		std::string worldEdid;
		std::string loadedFileName;
		std::uint32_t meshCount = 0;
		std::uint32_t clusterCount = 0;
		std::uint32_t instanceCount = 0;
		std::uint32_t loadedCellsMasked = 0;
		std::uint32_t shadowDraws = 0;
		std::uint64_t totalShadowDraws = 0;
		std::uint64_t giInjectionsTotal = 0;
		std::uint64_t cubemapProxyRendersTotal = 0;
		double gpuVramMiB = 0.0;
		bool d3d12Active = false;
		double d3d12ExtraVramMiB = 0.0;
	};

	// Phase G3a: Runtime Distant Nanite Cluster DAG streaming, GPU culling, Unified PBR G-Buffer rendering,
	// distant Cascade 1/2 sun shadows, surgical .bto/.btt suppression, and parent-world skyline support.
	class DistantNanitePass
	{
	public:
		DistantNanitePass() = default;
		~DistantNanitePass() { ReleaseGpuResources(); }

		DistantNanitePass(const DistantNanitePass&) = delete;
		DistantNanitePass& operator=(const DistantNanitePass&) = delete;

		void Initialize(IDXGIAdapter* a_adapter, ID3D11Device* a_device);
		void ReleaseGpuResources() noexcept;
		[[nodiscard]] bool ReloadShaders(std::string* a_error);

		// Called once per frame in PreDeferredPrePass: updates active worldspace, parent skyline offset,
		// LoadedCellMask, lazy .snan upload (respecting VRAM budget), and surgical vanilla .bto/.btt suppression.
		void PrepareFrame(
			ID3D11DeviceContext* a_context,
			bool a_enabled,
			std::uint32_t a_vramBudgetMiB,
			bool a_autoBakeIfMissing) noexcept;

		// Restores vanilla .bto/.btt nodes immediately without tearing down GPU buffers.
		void RestoreVanillaLod() noexcept;

		// v1.1 Async D3D12 VisBuffer overlap: kick off right after World Z-Prepass so D3D12 runs in parallel with
		// vanilla 1stPerson + World->RenderBatches; await before GBufferBatchPass (SharedHiZMax ownership) and consume in RenderGBuffer.
		void KickD3D12VisAsync(
			ID3D11DeviceContext* a_context,
			const engine::WorldCameraRecord& a_camera,
			std::uint32_t a_renderWidth,
			std::uint32_t a_renderHeight,
			float a_pixelErrorThreshold,
			bool a_useHiZCull,
			bool a_useD3D12VisBuffer) noexcept;
		void WaitD3D12VisAsync() noexcept;
		void DrainPendingAsync() noexcept;

		// Renders distant Nanite clusters directly into FO4's 6+2 Unified PBR G-Buffer + kMain Depth.
		void RenderGBuffer(
			ID3D11DeviceContext* a_context,
			const engine::WorldCameraRecord& a_camera,
			std::uint32_t a_renderWidth,
			std::uint32_t a_renderHeight,
			float a_pixelErrorThreshold,
			bool a_useHiZCull,
			bool a_useD3D12VisBuffer = false) noexcept;

		// Renders distant Nanite shadow casters into Sun Shadow Cascade 1/2 (or static cache slice DSV).
		void RenderSunShadowCascade(
			ID3D11DeviceContext* a_context,
			ID3D11DepthStencilView* a_dsv,
			std::uint32_t a_width,
			std::uint32_t a_height,
			const DirectX::XMFLOAT4X4& a_worldToShadow,
			const std::array<std::int32_t, 4>& a_viewport,
			float a_minRadius) noexcept;

		// Phase G3b: Event-driven 360-degree .snan occupancy & unseen-face albedo injection into GlobalIllumination.
		void InjectIntoGiBrickmap(
			ID3D11DeviceContext* a_context,
			const GiRegionInjectionDesc& a_desc,
			ID3D11UnorderedAccessView* a_solidBricksUAV,
			ID3D11UnorderedAccessView* a_foliageBricksUAV,
			ID3D11UnorderedAccessView* a_surfaceAlbedoUAV) noexcept;

		// Phase G3b: Event-driven coarse .snan skyscraper shadow casters into GI's 2048x2048 Sun Ortho Shadow Map.
		void RenderGiSunShadow(
			ID3D11DeviceContext* a_context,
			ID3D11DepthStencilView* a_dsv,
			std::uint32_t a_resolution,
			const std::array<float, 3>& a_sunOrigin,
			const std::array<float, 3>& a_sunRight,
			const std::array<float, 3>& a_sunUp,
			const std::array<float, 3>& a_sunDepth,
			float a_halfExtent,
			float a_halfDepth) noexcept;

		// Phase G3b: 128x128x6 coarse .snan 360-degree reflection proxy merged strictly into out-of-frustum
		// DynamicCubemaps CapturePosition/CaptureColor texels (zero overwrite of live screen capture or sky).
		void RenderCubemapProxy(
			ID3D11DeviceContext* a_context,
			const engine::WorldCameraRecord& a_camera,
			std::uint32_t a_cubemapSize,
			bool a_forceRefresh,
			ID3D11UnorderedAccessView* a_capturePosUAV,
			ID3D11UnorderedAccessView* a_captureColUAV) noexcept;

		// Manually triggers the built-in low-priority background baker for the active worldspace.
		bool TriggerBackgroundBake(bool a_force = false) noexcept;

		// Returns true once whenever a background bake finishes cleanly (so sibling passes like DistantGrass reload).
		[[nodiscard]] bool ConsumeBackgroundBakeFinished() noexcept;

		[[nodiscard]] DistantNaniteStats GetStats() const noexcept;
		[[nodiscard]] bool TryGetLoadedSnanInfo(SnanRayTracingInfo& a_out) const noexcept;

	private:
		struct Impl;
		Impl* _impl = nullptr;
	};
}
