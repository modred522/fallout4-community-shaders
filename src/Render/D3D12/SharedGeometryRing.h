#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <d3d11_4.h>
#include <d3d12.h>
#include <winrt/base.h>

#include "Render/D3D12/D3D12Capabilities.h"
#include "Render/D3D12/D3D12Channel.h"
#include "Render/D3D12/D3D12Descriptors.h"

namespace cs::render
{
	class D3D12Backend;
}

namespace cs::render::d3d12
{
	// Mirrors GeometryPackD3D11CS.hlsl PackJob (48 bytes).
	struct alignas(16) GeometryPackJobGpu
	{
		std::uint32_t recordSlot = 0xFFFFFFFFu;
		std::uint32_t vertexCount = 0;
		std::uint32_t indexCount = 0;
		std::uint32_t ringPosBaseTexel = 0;
		std::uint32_t ringUvBaseTexel = 0;
		std::uint32_t ringIdxBaseTexel = 0;
		std::uint32_t ringSkinBaseTexel = 0;
		std::uint32_t attrOffsetsAndFlags = 0;
		std::uint32_t directVertexOffset = 0;
		std::uint32_t directIndexOffset = 0;
		std::uint32_t directHeapsAndStride = 0;
		std::uint32_t directIndexCount = 0;
	};
	static_assert(sizeof(GeometryPackJobGpu) == 48);

	inline constexpr std::uint32_t kPackFlagMerge = 1u << 24;
	inline constexpr std::uint32_t kPackFlagHasNormal = 1u << 25;
	inline constexpr std::uint32_t kPackFlagHasUv = 1u << 26;
	inline constexpr std::uint32_t kPackFlagSkinned = 1u << 27;
	inline constexpr std::uint32_t kPackFlagDirect = 1u << 28;

	// Unified D3D12 DEFAULT-heap geometry storage chunk (12 B/v Pos, 8 B/v Attr, 2 B/idx, optional 12 B/v Skin).
	struct GeometryPoolChunk
	{
		winrt::com_ptr<ID3D12Resource> posBuf;
		winrt::com_ptr<ID3D12Resource> attrBuf;
		winrt::com_ptr<ID3D12Resource> idxBuf;
		winrt::com_ptr<ID3D12Resource> skinBuf;

		D3D12_RESOURCE_STATES posState = D3D12_RESOURCE_STATE_COMMON;
		D3D12_RESOURCE_STATES attrState = D3D12_RESOURCE_STATE_COMMON;
		D3D12_RESOURCE_STATES idxState = D3D12_RESOURCE_STATE_COMMON;
		D3D12_RESOURCE_STATES skinState = D3D12_RESOURCE_STATE_COMMON;

		std::uint32_t posSrv = kInvalidDescriptorIndex;
		std::uint32_t posUav = kInvalidDescriptorIndex;
		std::uint32_t attrSrv = kInvalidDescriptorIndex;
		std::uint32_t attrUav = kInvalidDescriptorIndex;
		std::uint32_t idxSrv = kInvalidDescriptorIndex;
		std::uint32_t idxUav = kInvalidDescriptorIndex;
		std::uint32_t skinSrv = kInvalidDescriptorIndex;
		std::uint32_t skinUav = kInvalidDescriptorIndex;

		std::uint32_t maxVertices = 0;
		std::uint32_t usedVertices = 0;
		std::uint32_t maxIndices = 0;
		std::uint32_t usedIndices = 0;
		std::uint64_t bytesAllocated = 0;
		bool hasSkin = false;
		bool hasIndex = true;
	};

	struct GeometryPoolAllocation
	{
		std::uint32_t chunkIndex = UINT32_MAX;
		std::uint32_t vertexBase = 0;
		std::uint32_t vertexCount = 0;
		std::uint32_t indexBase = 0xFFFFFFFFu;  // 0xFFFFFFFF if non-indexed
		std::uint32_t indexCount = 0;

		[[nodiscard]] bool Valid() const noexcept { return chunkIndex != UINT32_MAX && vertexCount > 0; }
	};

	struct StagedGeometryTransfer
	{
		GeometryPackJobGpu packJob{};
		GeometryPoolAllocation dstAlloc{};
		bool useExtraTable = false;  // true -> OccluderScene extra table, false -> core table
	};

	// Manages the 16 MiB (2048x512 R32G32B32A32_UINT) D3D11->D3D12 SharedGeometryRing,
	// D3D11 8-Heap packing CS, D3D12 SM6.6 Bindless unpack & actor-skinning CS,
	// and unified D3D12 DEFAULT geometry chunks.
	// Strictly 0.000 ms / 0 MiB when uninitialized or when no transfers are queued.
	class SharedGeometryRing
	{
	public:
		static constexpr std::uint32_t kRingWidth = 2048u;
		static constexpr std::uint32_t kRingHeight = 512u;
		static constexpr std::uint32_t kRingMaxTexels = kRingWidth * kRingHeight;  // 1,048,576 uint4 = 16 MiB
		static constexpr std::uint32_t kChunkMaxVertices = 262144u;                // 3 MiB Pos + 2 MiB Attr (+ 3 MiB Skin)
		static constexpr std::uint32_t kChunkMaxIndices = 1048576u;                // 2 MiB uint16 indices

		SharedGeometryRing() = default;
		~SharedGeometryRing();

		SharedGeometryRing(const SharedGeometryRing&) = delete;
		SharedGeometryRing& operator=(const SharedGeometryRing&) = delete;

		[[nodiscard]] bool Initialize(D3D12Backend& a_backend) noexcept;
		void Shutdown(bool a_abandonOnFault = false) noexcept;
		[[nodiscard]] bool ReloadShaders(std::string* a_error = nullptr) noexcept;

		[[nodiscard]] bool IsReady() const noexcept { return _initialized && _ringTex != nullptr && _unpackPso != nullptr; }

		// Resets per-frame ring cursor (call before queuing a new frame's batch).
		void BeginTransferBatch() noexcept;

		// Allocates space in a D3D12 DEFAULT geometry chunk (static or skinned rest pool).
		[[nodiscard]] GeometryPoolAllocation AllocateChunkSpace(
			std::uint32_t a_vertexCount,
			std::uint32_t a_indexCount,
			bool a_skinned) noexcept;

		// Reserves texels in the 16 MiB SharedGeometryRing for one pack+unpack transfer.
		// Returns false if this frame's ring budget is full (caller defers to next frame).
		[[nodiscard]] bool StageTransfer(
			GeometryPackJobGpu a_job,
			const GeometryPoolAllocation& a_dstAlloc,
			bool a_useExtraTable) noexcept;

		[[nodiscard]] bool HasPendingTransfers() const noexcept { return !_staged.empty(); }
		[[nodiscard]] std::uint64_t LastBatchBytes() const noexcept { return _lastBatchBytes; }
		[[nodiscard]] std::uint64_t TotalPoolBytes() const noexcept;

		// D3D11 side (call BEFORE JoinD3D11): executes GeometryPackD3D11CS for staged jobs into RingTex.
		void ExecutePackD3D11(
			ID3D11DeviceContext* a_context11,
			ID3D11ShaderResourceView* a_coreRecordsSRV,
			ID3D11ShaderResourceView* a_extraRecordsSRV) noexcept;

		// D3D12 side (call inside InteropBatchScope): unpacks RingTex into DEFAULT geometry chunks and transitions them for BLAS/SRV read.
		void ExecuteUnpackD3D12(
			ID3D12GraphicsCommandList* a_list,
			InteropBatchScope& a_batch) noexcept;

		// D3D12 side: runs GPU 4-bone world-space vertex skinning (mode=3) into a dynamic chunk.
		void DispatchSkinActorD3D12(
			ID3D12GraphicsCommandList* a_list,
			const GeometryPoolAllocation& a_restAlloc,
			const GeometryPoolAllocation& a_dynAlloc,
			std::uint32_t a_bonePaletteSrv,
			std::uint32_t a_bonePaletteFloat4Offset,
			std::uint32_t a_boneCount) noexcept;

		// D3D12 side: uploads CPU-dequantized vertex/index arrays directly into a D3D12 DEFAULT chunk (for terrain/.snan proxies).
		// Set a_deferFinalTransition=true when batching multiple uploads to keep chunks in COPY_DEST until a single TransitionChunk().
		[[nodiscard]] bool UploadCpuGeometryD3D12(
			ID3D12GraphicsCommandList* a_list,
			std::uint32_t a_frameSlot,
			const GeometryPoolAllocation& a_dstAlloc,
			const float* a_positions3,
			const std::uint32_t* a_attrPairs2,
			const std::uint16_t* a_indices,
			bool a_deferFinalTransition = false) noexcept;

		// D3D12 side: overwrites only the float3 position slice of an existing geometry allocation
		// (used for BSDynamicTriShape FaceGen heads/morph meshes whose Stream 1 positions live in CPU dynamicData).
		[[nodiscard]] bool UploadCpuPositionsD3D12(
			ID3D12GraphicsCommandList* a_list,
			std::uint32_t a_frameSlot,
			const GeometryPoolAllocation& a_dstAlloc,
			const float* a_positions3,
			bool a_deferFinalTransition = false) noexcept;

		// Ensures a chunk's Pos/Attr/Idx buffers are in the requested D3D12 resource states (emits minimal barriers).
		void TransitionChunk(
			ID3D12GraphicsCommandList* a_list,
			std::uint32_t a_chunkIndex,
			D3D12_RESOURCE_STATES a_targetPosAttrState,
			D3D12_RESOURCE_STATES a_targetIdxState) noexcept;

		// Helper for RayTracingMaterialTable: samples 1 diffuse texture's mip-tail linear albedo & optional 128x128 alpha tile slice on D3D11.
		void SampleMaterialThumbD3D11(
			ID3D11DeviceContext* a_context11,
			ID3D11ShaderResourceView* a_diffuseSRV,
			ID3D11UnorderedAccessView* a_albedoRowUAV,
			ID3D11UnorderedAccessView* a_alphaTilesUAV,
			std::uint32_t a_albedoSlot,
			bool a_writeAlphaTile,
			std::uint32_t a_alphaStagingSlice,
			bool a_decodeSrgb) noexcept;

		// Helper for Phase D1 debug overlay: blits shared D3D12 RGBA8 debug output onto active PostTonemap UAV target.
		void BlitDebugOverlayD3D11(
			ID3D11DeviceContext* a_context11,
			ID3D11ShaderResourceView* a_debugSrcSRV,
			ID3D11UnorderedAccessView* a_dstTargetUAV,
			std::uint32_t a_dstW,
			std::uint32_t a_dstH,
			std::uint32_t a_srcW,
			std::uint32_t a_srcH) noexcept;

		// Resets all static/dynamic geometry pool chunks (called on world/cell full clear or shutdown).
		void ResetAllChunks(std::uint64_t a_retireFence) noexcept;

		[[nodiscard]] const GeometryPoolChunk* GetChunk(std::uint32_t a_chunkIndex) const noexcept
		{
			return a_chunkIndex < _chunks.size() ? _chunks[a_chunkIndex].get() : nullptr;
		}
		[[nodiscard]] std::uint32_t ChunkCount() const noexcept { return static_cast<std::uint32_t>(_chunks.size()); }

	private:
		[[nodiscard]] bool CompileD3D11Shaders(std::string* a_error) noexcept;
		[[nodiscard]] std::uint32_t CreateChunk(bool a_skinned, bool a_indexed) noexcept;
		void ReleaseChunkDeferred(GeometryPoolChunk& a_chunk, std::uint64_t a_retireFence) noexcept;

		D3D12Backend* _backend = nullptr;
		bool _initialized = false;

		// 16 MiB 2048x512 R32G32B32A32_UINT shared ring texture
		std::unique_ptr<SharedChannelTexture> _ringTex;
		std::uint32_t _ringCursorTexels = 0;
		std::uint64_t _lastBatchBytes = 0;

		// D3D11 SM5.0 compute shaders + job buffers
		winrt::com_ptr<ID3D11ComputeShader> _csPackPosNormal;
		winrt::com_ptr<ID3D11ComputeShader> _csPackUVs;
		winrt::com_ptr<ID3D11ComputeShader> _csPackIndices;
		winrt::com_ptr<ID3D11ComputeShader> _csPackSkinWeights;
		winrt::com_ptr<ID3D11ComputeShader> _csSampleMatThumb;
		winrt::com_ptr<ID3D11ComputeShader> _csBlitDebug;
		winrt::com_ptr<ID3D11SamplerState> _linearWrapSampler;
		winrt::com_ptr<ID3D11Buffer> _packParamsCB;
		winrt::com_ptr<ID3D11Buffer> _packJobsBuf;
		winrt::com_ptr<ID3D11ShaderResourceView> _packJobsSRV;
		std::uint32_t _packJobsCapacity = 0;

		// D3D12 SM6.6 Bindless unpack & skinning PSO
		ID3D12PipelineState* _unpackPso = nullptr;

		// Unified D3D12 DEFAULT geometry chunks
		std::vector<std::unique_ptr<GeometryPoolChunk>> _chunks;
		std::vector<StagedGeometryTransfer> _staged;
	};
}  // namespace cs::render::d3d12
