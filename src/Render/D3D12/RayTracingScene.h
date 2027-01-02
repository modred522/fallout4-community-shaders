#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <DirectXMath.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <winrt/base.h>

#include <RE/N/NiPointer.h>

#include "Render/D3D12/D3D12Capabilities.h"
#include "Render/D3D12/D3D12Channel.h"
#include "Render/D3D12/D3D12MultiQueueTimer.h"
#include "Render/D3D12/RayTracingMaterialTable.h"
#include "Render/D3D12/SharedGeometryRing.h"
#include "Render/FrameBuffer.h"
#include "Render/Scene/NaniteFormat.h"
#include "Render/Scene/StaticSceneRegistry.h"

namespace cs::render
{
	class D3D12Backend;
}

namespace cs::render::d3d12
{
	enum class RtLayerKind : std::uint8_t
	{
		kStatic = 0,
		kAlphaTest = 1,
		kMoving = 2,
		kDynamicActor = 3,
		kDistantSnan = 4
	};

	enum RtInstanceMask : std::uint8_t
	{
		kRtMaskStatic = 1u << 0,
		kRtMaskAlphaTest = 1u << 1,
		kRtMaskMoving = 1u << 2,
		kRtMaskDynamicActor = 1u << 3,
		kRtMaskDistantSnan = 1u << 4,
		kRtMaskFirstPersonPlayer = 1u << 5,
		kRtMaskNonShadowCaster = 1u << 6  // Non-shadow-casting visible geometry (lamp globes, glass shades, emissives): skipped by shadow rays, hit by GI/reflections
	};

	enum class RtDebugViewMode : std::uint32_t
	{
		kOff = 0,
		kHitNormal = 1,
		kHitAlbedo = 2,
		kInstanceKind = 3,
		kDepthDiff = 4
	};

	// Mirrors RayTracingDebugCS.hlsl RtInstanceMeta (32 bytes).
	struct alignas(16) RtInstanceMeta
	{
		std::uint32_t vertexBase = 0;
		std::uint32_t indexBase = 0xFFFFFFFFu;
		std::uint32_t materialId = 0;
		std::uint32_t flagsAndKind = 0;
		std::uint32_t posBufSrv = kInvalidDescriptorIndex;
		std::uint32_t attrBufSrv = kInvalidDescriptorIndex;
		std::uint32_t idxBufSrv = kInvalidDescriptorIndex;
		std::uint32_t triCount = 0;
	};
	static_assert(sizeof(RtInstanceMeta) == 32);

	struct SnanSceneDescriptor
	{
		std::string filePath;
		std::uint32_t worldFormId = 0;
		bool activeThisFrame = false;
		DirectX::XMFLOAT3 worldOffset{ 0.0f, 0.0f, 0.0f };
		const std::array<std::uint32_t, 2048u>* loadedCellMask = nullptr;
	};

	struct RayTracingSceneStats
	{
		bool ready = false;
		bool active = false;
		std::uint32_t staticBlasCount = 0;
		std::uint32_t alphaBlasCount = 0;
		std::uint32_t movingBlasCount = 0;
		std::uint32_t actorBlasCount = 0;
		std::uint32_t snanBlasCount = 0;
		std::uint32_t compactedBlasCount = 0;
		std::uint32_t tlasInstanceCount = 0;
		std::uint32_t materialCount = 0;
		std::uint32_t alphaSliceCount = 0;
		std::uint64_t ringBytesLastFrame = 0;
		double blasUncompactedMiB = 0.0;
		double blasCompactedMiB = 0.0;
		double geometryPoolMiB = 0.0;
		double totalVramMiB = 0.0;
		double lastTlasGpuMs = 0.0;
		double lastSkinRefitGpuMs = 0.0;
		double lastDebugTraceGpuMs = 0.0;
	};

	// Phase D1: 5-Layer DXR 1.1 BLAS/TLAS Scene Manager built on top of D3D12Backend.
	// Layers:
	//   0. Static world (asset-deduplicated + COMPACT BLAS, instant workshop/cell updates)
	//   1. Alpha-test cutouts & foliage (NON_OPAQUE + compact 128x128 alpha cutout atlas)
	//   2. Moving doors / elevators (BLAS built once, 3x4 transform updated each frame)
	//   3. Player + up to 12 nearby visible NPCs (GPU 4-bone skinning + ALLOW_UPDATE/PERFORM_UPDATE Refit)
	//   4. Distant .snan skyline proxy (deduplicated compacted BLAS, masked by LoadedCellMask)
	// Strictly 0.000 ms / 0 MiB when disabled or on non-DXR-1.1 hardware.
	class RayTracingScene
	{
	public:
		static constexpr std::uint32_t kMaxTlasInstances = 16384u;
		static constexpr std::uint32_t kMaxDynamicActors = 12u;
		static constexpr float kMaxDynamicActorDistUnits = 3150.0f;  // 45 m
		static constexpr std::uint32_t kMaxStaticBuildsPerFrame = 96u;
		static constexpr std::uint32_t kMaxSnanBuildsPerFrame = 64u;

		RayTracingScene() = default;
		~RayTracingScene();

		RayTracingScene(const RayTracingScene&) = delete;
		RayTracingScene& operator=(const RayTracingScene&) = delete;

		[[nodiscard]] bool Initialize(D3D12Backend& a_backend) noexcept;
		void Shutdown(bool a_abandonOnFault = false) noexcept;
		[[nodiscard]] bool ReloadShaders(std::string* a_error = nullptr) noexcept;

		[[nodiscard]] bool IsReady() const noexcept { return _initialized; }

		// StaticSceneRegistry callbacks (render thread).
		void OnStaticSlotUpsert(const engine::StaticSlotNotification& a_info) noexcept;
		void OnStaticSlotRelease(std::uint32_t a_slot) noexcept;
		void OnSceneClear() noexcept;

		// Bootstraps from currently resident StaticSceneRegistry slots (e.g. when toggled ON mid-game).
		void BootstrapFromResidentScene() noexcept;

		// Main per-frame update & optional DXR 1.1 debug ray-trace (standalone mode when SceneEngine drives DXR directly).
		void UpdateAndTraceDebug(
			ID3D11DeviceContext* a_context11,
			const engine::WorldCameraRecord& a_camera,
			std::uint32_t a_renderWidth,
			std::uint32_t a_renderHeight,
			const SnanSceneDescriptor* a_snanInfo,
			RtDebugViewMode a_debugMode) noexcept;

		// Phase D2 single-batch helpers: allow RayTracing to merge BLAS/TLAS + D2 RT passes into ONE D3D12 submission.
		void PrepareD3D11Sync(
			ID3D11DeviceContext* a_context11,
			const engine::WorldCameraRecord& a_camera,
			const SnanSceneDescriptor* a_snanInfo) noexcept;
		void RecordD3D12SceneUpdate(
			ID3D12GraphicsCommandList4* a_list4,
			std::uint32_t a_frameSlot,
			const engine::WorldCameraRecord& a_camera,
			const SnanSceneDescriptor* a_snanInfo,
			InteropBatchScope& a_batch,
			D3D12MultiQueueTimer& a_timer,
			D3D12MultiQueueTimer::Record& a_timing) noexcept;
		void RecordD3D12DebugTrace(
			ID3D12GraphicsCommandList4* a_list4,
			std::uint32_t a_frameSlot,
			const engine::WorldCameraRecord& a_camera,
			std::uint32_t a_renderWidth,
			std::uint32_t a_renderHeight,
			RtDebugViewMode a_debugMode,
			InteropBatchScope& a_batch,
			D3D12MultiQueueTimer& a_timer,
			D3D12MultiQueueTimer::Record& a_timing) noexcept;
		void HarvestTimings(const std::vector<GpuTimingSample>& a_samples) noexcept;
		[[nodiscard]] bool HasPendingGeometryTransfers() const noexcept { return _ring.HasPendingTransfers(); }
		[[nodiscard]] bool HasAlphaAtlas() const noexcept { return _materials.HasAlphaAtlas(); }
		[[nodiscard]] bool IsVramBudgetTight() const noexcept { return _vramBudgetTight; }

		// Blits the latest DXR debug output onto the active PostTonemap target when debugMode != Off.
		void BlitDebugOverlayToCurrentTarget(
			ID3D11DeviceContext* a_context11,
			ID3D11RenderTargetView* a_activeRtv,
			RtDebugViewMode a_debugMode) noexcept;

		// Read-only GPU handles for Phase D2 DXR consumers (RT Shadows / RTGI / RT Reflections).
		[[nodiscard]] D3D12_GPU_VIRTUAL_ADDRESS TlasGpuAddress() const noexcept
		{
			return (_tlasValid && _tlasBuffer) ? _tlasBuffer->GetGPUVirtualAddress() : 0;
		}
		[[nodiscard]] std::uint32_t ActiveInstanceMetaSrv() const noexcept { return _activeInstanceMetaSrv; }
		[[nodiscard]] std::uint32_t MaterialBufferSrv() const noexcept { return _materials.MaterialBufferSrv(); }
		[[nodiscard]] std::uint32_t AlphaAtlasSrv() const noexcept { return _materials.AlphaAtlasSrv(); }
		[[nodiscard]] bool HasValidTlas() const noexcept { return _tlasValid && _tlasBuffer != nullptr && _lastInstanceCount > 0; }
		[[nodiscard]] RayTracingSceneStats GetStats() const noexcept;

	private:
		struct BlasAsset
		{
			GeometryPoolAllocation geoAlloc{};
			winrt::com_ptr<ID3D12Resource> blasBuffer;
			std::uint64_t uncompactedBytes = 0;
			std::uint64_t compactedBytes = 0;
			bool built = false;
			bool compacted = false;
			bool compactRequested = false;
			bool isAlphaTest = false;
			bool isTwoSided = false;
			bool isIndexed = true;
			bool packedInRing = false;
			bool requiresCpuPositions = false;
			std::uint32_t refCount = 0;
			std::uint64_t zeroRefSinceFrame = 0;
			RtLayerKind layerKind = RtLayerKind::kStatic;
			GeometryPackJobGpu pendingPackJob{};
			bool pendingExtraTable = false;
		};

		struct StaticSlotEntry
		{
			const RE::BSGeometry* geometry = nullptr;
			std::uint64_t assetKey = 0;
			BlasAsset* cachedAsset = nullptr;
			std::uint32_t materialId = 0;
			std::uint32_t savedIndexCount = 0;
			float transform3x4[3][4]{};
			bool active = false;
			bool deferred = false;
			bool cachedCulled = false;
			bool culledChecked = false;
			std::uint8_t savedFlags = 0;
			bool isAlphaTest = false;
			bool isTwoSided = false;
			bool castsShadows = true;
			RE::NiBound bound{};
		};

		struct ExtraLeafEntry
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			std::uint64_t assetKey = 0;
			BlasAsset* cachedAsset = nullptr;
			std::uint32_t materialId = 0;
			std::uint32_t extraSlot = 0;
			bool isMoving = false;
			bool isTreeAnim = false;
			bool isAlphaTest = false;
			bool isTwoSided = false;
			bool castsShadows = true;
			std::uint64_t lastSeenEpoch = 0;
		};

		struct DynamicActorShape
		{
			const RE::BSGeometry* geometry = nullptr;
			std::uint64_t restAssetKey = 0;
			GeometryPoolAllocation dynAlloc{};
			winrt::com_ptr<ID3D12Resource> blasBuffer;
			std::uint64_t blasBytes = 0;
			std::uint32_t materialId = 0;
			std::uint32_t boneCount = 0;
			std::uint32_t bonePaletteOffsetFloat4 = 0;
			bool blasBuiltOnce = false;
			bool isSkinned = false;
			bool isDynamicTriShape = false;
			bool dynPosUploaded = false;
			bool isPlayer = false;
			bool isAlphaTest = false;
			bool isTwoSided = false;
			bool castsShadows = true;
			std::uint32_t lastDynFrameCount = UINT32_MAX;
			std::vector<float> pendingDynPos3;
			DirectX::XMFLOAT3 skinOrigin{ 0.0f, 0.0f, 0.0f };
			float rigidTransform3x4[3][4]{};
			std::uint64_t lastSeenFrame = 0;
		};

		enum class CompactionTarget : std::uint8_t
		{
			kAsset = 0,
			kSnan = 1,
			kTerrain = 2
		};

		struct PendingCompaction
		{
			std::uint64_t key = 0;
			CompactionTarget target = CompactionTarget::kAsset;
			std::uint32_t snanMeshIdx = 0;
			std::uint32_t readbackSlot = 0;
			std::uint64_t readyFence = 0;
		};

		struct DeferredCompactionRequest
		{
			std::uint64_t key = 0;
			CompactionTarget target = CompactionTarget::kAsset;
			std::uint32_t snanMeshIdx = 0;
		};

		struct TerrainCellBlas
		{
			GeometryPoolAllocation geoAlloc{};
			winrt::com_ptr<ID3D12Resource> blasBuffer;
			std::uint64_t uncompactedBytes = 0;
			std::uint64_t compactedBytes = 0;
			std::uint32_t worldId = 0;
			std::int32_t cellX = 0;
			std::int32_t cellY = 0;
			bool built = false;
			bool compacted = false;
			bool compactRequested = false;
			std::vector<float> cpuPos3;
			std::vector<std::uint32_t> cpuAttr2;
			std::vector<std::uint16_t> cpuIdx;
		};

		struct SnanMeshBlas
		{
			GeometryPoolAllocation geoAlloc{};
			winrt::com_ptr<ID3D12Resource> blasBuffer;
			std::uint64_t uncompactedBytes = 0;
			std::uint64_t compactedBytes = 0;
			std::uint32_t materialId = 0;
			bool requested = false;
			bool uploaded = false;
			bool built = false;
			bool compacted = false;
			bool compactRequested = false;
			bool isAlphaTest = false;
			bool isTwoSided = false;
			// Pending CPU-dequantized data (freed immediately after GPU upload!)
			std::vector<float> cpuPos3;
			std::vector<std::uint32_t> cpuAttr2;
			std::vector<std::uint16_t> cpuIdx;
		};

		struct SnanProxyInstance
		{
			float transform3x4[3][4]{};
			float sphere[4]{};
			std::uint32_t meshId = 0;
			std::uint32_t cellPacked = 0;
		};

		[[nodiscard]] bool EnsureScratchBuffer(
			winrt::com_ptr<ID3D12Resource>& a_buf,
			std::uint64_t& a_capacity,
			std::uint64_t a_needed,
			std::string_view a_name) noexcept;
		[[nodiscard]] bool EnsureTlasResources(std::uint32_t a_instanceCount) noexcept;
		[[nodiscard]] bool EnsureDebugTarget(std::uint32_t a_width, std::uint32_t a_height) noexcept;
		void RefreshCanonicalDepthSrv12() noexcept;

		struct DynamicCellObject
		{
			RE::NiPointer<RE::NiAVObject> root;
			float distSq = 0.0f;
			float sortScore = 0.0f;
			bool forceShadowIfOpaque = false;
		};

		struct DynamicRootCand
		{
			RE::NiAVObject* root = nullptr;
			float distSq = 0.0f;
			bool isPlayer = false;
			bool isActor = false;
			bool skipIfStaticCovered = false;
			bool forceShadowIfOpaque = false;
		};

		[[nodiscard]] bool ShouldAdmitBound(const RE::NiBound& a_bound) const noexcept;
		void PromoteDeferredSlots() noexcept;
		void SyncExtraLeaves() noexcept;
		void SyncTerrainCells() noexcept;
		void RefreshNearbyDynamicCellObjects(const DirectX::XMFLOAT3& a_camPos) noexcept;
		void SyncDynamicActors(const engine::WorldCameraRecord& a_camera) noexcept;
		void SyncSnanWorld(const SnanSceneDescriptor* a_snanInfo) noexcept;
		void EvictStaleAssets() noexcept;
		void ProcessCompactionsD3D12(ID3D12GraphicsCommandList4* a_list4) noexcept;
		void UploadDynamicShapePositionsD3D12(ID3D12GraphicsCommandList4* a_list4, std::uint32_t a_frameSlot) noexcept;
		void BuildPendingBlasD3D12(ID3D12GraphicsCommandList4* a_list4, std::uint32_t a_frameSlot) noexcept;
		void UpdateDynamicActorsD3D12(ID3D12GraphicsCommandList4* a_list4, std::uint32_t a_frameSlot) noexcept;
		void BuildTlasD3D12(
			ID3D12GraphicsCommandList4* a_list4,
			std::uint32_t a_frameSlot,
			const engine::WorldCameraRecord& a_camera,
			const SnanSceneDescriptor* a_snanInfo) noexcept;

		D3D12Backend* _backend = nullptr;
		bool _initialized = false;
		bool _vramBudgetTight = false;
		std::uint64_t _frameCounter = 0;

		SharedGeometryRing _ring;
		RayTracingMaterialTable _materials;
		ID3D12PipelineState* _debugPso = nullptr;

		// Layer 0 & 1 & 2 assets + instances + 5x5 exterior TESObjectLAND terrain BLAS
		std::unordered_map<std::uint64_t, BlasAsset> _assets;
		std::vector<StaticSlotEntry> _staticSlots;
		std::unordered_map<const RE::BSGeometry*, std::uint32_t> _staticGeomRefCount;
		std::unordered_map<const RE::BSGeometry*, ExtraLeafEntry> _extraLeaves;
		std::vector<DynamicCellObject> _nearbyDynamicObjects;
		std::vector<DynamicRootCand> _dynamicRootCandsScratch;
		std::vector<const RE::NiAVObject*> _actorRootsScratch;
		std::vector<RE::BSGeometry*> _actorGeomsScratch;
		std::uint64_t _lastDynamicObjScanFrame = 0;
		bool _hasLastDynamicObjScanPos = false;
		DirectX::XMFLOAT3 _lastDynamicObjScanPos{ 0.0f, 0.0f, 0.0f };
		std::unordered_map<std::uint64_t, TerrainCellBlas> _terrainCells;
		std::vector<std::uint64_t> _activeTerrainKeys;
		std::uint32_t _terrainMaterialId = 0;
		std::uint32_t _terrainWorldId = 0;
		std::int32_t _terrainGridX = INT32_MIN;
		std::int32_t _terrainGridY = INT32_MIN;
		std::uint32_t _terrainLandMask = 0;
		bool _terrainHasData = false;
		bool _hasLastDomain = false;
		bool _lastInInterior = false;
		std::uint32_t _lastInteriorCellId = 0;
		std::uint32_t _lastWorldId = 0;
		bool _hasLastCameraPos = false;
		DirectX::XMFLOAT3 _lastCameraPos{ 0.0f, 0.0f, 0.0f };
		bool _hasLastAdmissionPos = false;
		DirectX::XMFLOAT3 _lastAdmissionPos{ 0.0f, 0.0f, 0.0f };
		std::uint64_t _extraSyncEpoch = 0;

		// Phase O4-2 + v1.1: Zero-scan steady-state queues + reusable TLAS/BLAS staging vectors (0 heap allocs/frame!).
		std::vector<std::uint64_t> _pendingPackKeys;
		std::vector<std::uint64_t> _pendingBlasKeys;
		std::vector<std::uint64_t> _pendingRemainingKeys;
		std::vector<PendingCompaction> _newCompactionsScratch;
		std::vector<DynamicActorShape*> _refitWorkList;
		std::vector<D3D12_RAYTRACING_INSTANCE_DESC> _tlasDescs;
		std::vector<RtInstanceMeta> _tlasMetas;

		// Layer 3: Player & nearby NPCs
		std::unordered_map<const RE::BSGeometry*, DynamicActorShape> _actorShapes;
		std::vector<float> _frameBonePaletteFloat4s;  // 4 floats per row, 3 rows per bone
		std::array<winrt::com_ptr<ID3D12Resource>, kFramesInFlight> _bonePaletteUpload;
		std::array<std::uint8_t*, kFramesInFlight> _bonePaletteMapped{};
		std::array<std::uint32_t, kFramesInFlight> _bonePaletteSrv{
			kInvalidDescriptorIndex, kInvalidDescriptorIndex, kInvalidDescriptorIndex
		};
		std::uint32_t _bonePaletteCapacityRows = 0;

		// Layer 4: Distant .snan skyline proxy (with cached visible skyline filter -> 0 full-list scans on steady frames!)
		std::uint32_t _loadedSnanWorldId = 0;
		std::string _loadedSnanPath;
		std::vector<SnanMeshBlas> _snanMeshes;
		std::vector<SnanProxyInstance> _snanInstances;
		std::vector<std::uint32_t> _cachedSnanVisibleIndices;
		bool _snanSkylineCacheValid = false;
		DirectX::XMFLOAT3 _snanSkylineCacheCam{ 0.0f, 0.0f, 0.0f };
		DirectX::XMFLOAT3 _snanSkylineCacheOffset{ 0.0f, 0.0f, 0.0f };
		std::uint64_t _snanSkylineCacheMaskHash = 0;
		std::uint32_t _snanBuiltCount = 0;
		std::uint32_t _snanSkylineCacheBuiltCount = 0;

		// BLAS compaction postbuild-info readback ring (zero GPU stall, free-slot tracked + overflow re-queue)
		static constexpr std::uint32_t kCompactionSlots = 128u;
		winrt::com_ptr<ID3D12Resource> _compactSizeUavBuf;
		winrt::com_ptr<ID3D12Resource> _compactSizeReadbackBuf;
		std::array<std::uint8_t, kCompactionSlots> _compactSlotInUse{};
		std::uint32_t _compactCursor = 0;
		std::vector<PendingCompaction> _pendingCompactions;
		std::vector<DeferredCompactionRequest> _deferredCompactions;

		// Scratch & TLAS resources
		winrt::com_ptr<ID3D12Resource> _blasScratch;
		std::uint64_t _blasScratchBytes = 0;
		winrt::com_ptr<ID3D12Resource> _tlasScratch;
		std::uint64_t _tlasScratchBytes = 0;
		winrt::com_ptr<ID3D12Resource> _tlasBuffer;
		std::uint64_t _tlasBufferBytes = 0;
		bool _tlasValid = false;

		std::array<winrt::com_ptr<ID3D12Resource>, kFramesInFlight> _instanceDescsUpload;
		std::array<D3D12_RAYTRACING_INSTANCE_DESC*, kFramesInFlight> _instanceDescsMapped{};
		std::array<winrt::com_ptr<ID3D12Resource>, kFramesInFlight> _instanceMetaUpload;
		std::array<RtInstanceMeta*, kFramesInFlight> _instanceMetaMapped{};
		std::array<std::uint32_t, kFramesInFlight> _instanceMetaSrv{
			kInvalidDescriptorIndex, kInvalidDescriptorIndex, kInvalidDescriptorIndex
		};
		std::uint32_t _tlasCapacityInstances = 0;
		std::uint32_t _activeInstanceMetaSrv = kInvalidDescriptorIndex;
		std::uint32_t _lastInstanceCount = 0;

		// Zero-copy CanonicalDepth D3D12 SRV cache
		winrt::com_ptr<ID3D12Resource> _cachedCanonDepthRes;
		std::uint32_t _canonDepthSrv = kInvalidDescriptorIndex;

		// Shared D3D12 -> D3D11 DXR Debug output target (allocated lazily ONLY when debugMode != Off)
		std::unique_ptr<SharedChannelTexture> _debugOutTex;
		winrt::com_ptr<ID3D11Texture2D> _debugBlitTempTex;
		winrt::com_ptr<ID3D11UnorderedAccessView> _debugBlitTempUAV;

		// Live telemetry & VRAM ledger
		std::uint64_t _uncompactedBlasBytesTotal = 0;
		std::uint64_t _compactedBlasBytesTotal = 0;
		std::uint32_t _compactedBlasCount = 0;
		double _lastTlasMs = 0.0;
		double _lastSkinRefitMs = 0.0;
		double _lastDebugTraceMs = 0.0;
	};
}  // namespace cs::render::d3d12
