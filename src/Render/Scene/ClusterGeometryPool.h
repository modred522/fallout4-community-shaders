#pragma once

#include "Render/FrameBuffer.h"
#include "Render/Scene/StaticSceneRegistry.h"

#include <DirectXMath.h>

#include <array>
#include <cstdint>
#include <string>

struct ID3D11DepthStencilView;
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;

namespace cs::engine
{
	struct ClusterPoolStats
	{
		std::uint32_t allocatedClusters = 0;
		std::uint32_t capacityClusters = 0;
		std::uint32_t boundsBuiltTotal = 0;
		std::uint32_t zPrepassDraws = 0;
		std::uint32_t sunShadowDraws = 0;
	};

	// Pure D3D11 SM5.0 zero-copy 8-Heap 64-triangle GPU Cluster Pool.
	// Shares OccluderBatch's 8 engine raw heap SRVs (t0..t7), 262,144-entry InstancePool, and OccluderRecordTable.
	// Builds tight per-64-tri world bounding spheres & normal cones on GPU (0 CPU staging readbacks, 0 vertex copies).
	// Strictly 0.000 ms / 0 MiB when inactive.
	class ClusterGeometryPool
	{
	public:
		static constexpr std::uint32_t kIndicesPerCluster = 192u;  // 64 triangles
		static constexpr std::uint32_t kInitialClusterCapacity = 262144u;
		static constexpr std::uint32_t kMaxClusterCapacity = 524288u;

		static void Initialize(ID3D11Device* a_device);
		static void Shutdown() noexcept;
		static void SetAcceptingUpdates(bool a_accept) noexcept;
		static void ReleaseGpuResources() noexcept;
		static bool ReloadShaders(std::string* a_error = nullptr);

		// Registry callbacks (wired to StaticSceneRegistry on render thread).
		static void OnSlotUpsert(const StaticSlotNotification& a_info);
		static void OnSlotRelease(std::uint32_t a_slot);
		static void OnSceneClear();

		// Flushes pending OccluderScene records, InstancePool, ActiveMask, and builds GPU bounds for dirty clusters.
		static bool FlushDirtyClusters(ID3D11DeviceContext* a_context);

		// Two-phase Hi-Z GPU-Driven World Z-Prepass into FO4's main scene DSV (MinDepth=0.01..1.0).
		static void DrawZPrepassTwoPhase(
			ID3D11DeviceContext* a_context,
			const WorldCameraRecord& a_camera,
			ID3D11DepthStencilView* a_sceneDSV,
			ID3D11ShaderResourceView* a_rawSceneDepthSRV,
			std::uint32_t a_renderWidth,
			std::uint32_t a_renderHeight,
			bool a_useTwoPhaseHiZ);

		// GPU-Driven Orthographic Sun Shadow Cascade pass using exact FO4 row-vector worldToShadow[c].
		static void DrawSunShadowCascade(
			ID3D11DeviceContext* a_context,
			ID3D11DepthStencilView* a_targetDSV,
			std::uint32_t a_targetWidth,
			std::uint32_t a_targetHeight,
			const DirectX::XMFLOAT4X4& a_worldToShadow,
			const std::array<std::int32_t, 4>& a_engineViewport,
			float a_minClusterRadius,
			bool a_includeAlpha);

		static void ResetFrameCounters() noexcept;
		[[nodiscard]] static ClusterPoolStats GetStats() noexcept;

		// Read-only GPU cluster metadata accessors shared with Phase G2 GBufferBatchPass (zero duplication).
		[[nodiscard]] static ID3D11ShaderResourceView* GetClusterMetaSRV() noexcept;
		[[nodiscard]] static std::uint32_t GetClusterHighWater() noexcept;
		[[nodiscard]] static std::uint32_t GetSlotClusterCount(std::uint32_t a_slot) noexcept;
	};
}
