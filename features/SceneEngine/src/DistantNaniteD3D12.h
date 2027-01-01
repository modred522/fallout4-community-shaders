// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Render/D3D12/D3D12Channel.h"
#include "Render/D3D12/D3D12Queues.h"
#include "Render/Scene/NaniteFormat.h"

#include <DirectXMath.h>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <d3d11.h>
#include <d3d12.h>
#include <winrt/base.h>

namespace cs::features::scene_engine
{
	struct NaniteVisDispatchParams
	{
		DirectX::XMFLOAT4X4 cullViewProj{};
		DirectX::XMFLOAT4X4 worldToClipRevZ{};
		DirectX::XMFLOAT4 frustumPlanes[6]{};
		DirectX::XMFLOAT4 effectivePosAdjust{};
		DirectX::XMFLOAT4 effectiveEyeWorld{};
		DirectX::XMFLOAT4 worldOffsetAndError{};
		DirectX::XMFLOAT4 hiZParams{};
		std::uint32_t renderWidth = 0;
		std::uint32_t renderHeight = 0;
		float hizDepthEps = 2e-4f;
		float maxDrawDistance = 220000.0f;
		float spherePad = 16.0f;
		float mipBias = 0.0f;
		bool useHiZ = true;
		bool coneCull = true;
		bool disableCellMask = false;
		bool hasCellTransitions = false;
		const std::uint32_t* cellMaskData = nullptr;  // 2048 uints (+ 16 tail uints when hasCellTransitions)
		std::uint64_t cellMaskGeneration = 0;         // Phase P5-C: skip upload + barriers when unchanged
		render::d3d12::SharedChannelTexture* nearRevZ = nullptr;
		render::d3d12::SharedChannelTexture* hiZMax = nullptr;
		render::d3d12::SharedChannelTexture* sharedAlbedoAtlas = nullptr;  // O2-4: optional zero-copy shared AlbedoAtlas
		render::d3d12::SharedChannelTexture* sharedVertices = nullptr;     // V1-2: optional zero-copy shared SnanVertex R32G32B32A32_UINT
		render::d3d12::SharedChannelTexture* sharedTriIndices = nullptr;   // V1-2: optional zero-copy shared TriIndices R32G32B32A32_UINT
	};

	struct NaniteVisOutputs
	{
		ID3D11ShaderResourceView* visTexSRV = nullptr;              // (W+1)/2 x H R32G32B32A32_UINT (2 px/texel)
		ID3D11ShaderResourceView* visibleClustersTexSRV = nullptr;  // 1024x1024 R32G32B32A32_UINT (2 pairs/texel = 2,097,152 clusters)
		bool valid = false;
	};

	// Phase D3-A: D3D12 SM6.6 Wave-Compacted 4-Bucket Culling + Hardware Visibility Buffer for DistantNanite.
	// - Strictly 0.000 ms / 0 MiB when disabled (lazy initialization & immediate release on toggle-off).
	// - Uses fixed-function D3D12 hardware rasterization writing ONLY D32_FLOAT Reverse-Z + single R32_UINT
	//   Payload RTV (4 B/px vs 56 B/px 8-MRT in D3D11 = 14x less ROP bandwidth + full hardware Hi-Z/Early-Z),
	//   followed by single-pass D3D11 deferred material resolve (zero overdraw shading).
	class DistantNaniteD3D12
	{
	public:
		DistantNaniteD3D12() = default;
		~DistantNaniteD3D12() { ReleaseAll(); }

		DistantNaniteD3D12(const DistantNaniteD3D12&) = delete;
		DistantNaniteD3D12& operator=(const DistantNaniteD3D12&) = delete;

		[[nodiscard]] static bool IsSupported() noexcept;

		// Uploads decompressed .snan static buffers + optional AlbedoAtlas to D3D12 DEFAULT heap.
		// When a_sharedAlbedoAtlas is provided with a valid D3D12 SRV, skips duplicating AlbedoAtlas VRAM.
		bool UploadSnanAsset(
			const cs::nanite::SnanHeader& a_header,
			const std::vector<std::uint8_t>& a_meshes,
			const std::vector<std::uint8_t>& a_groups,
			const std::vector<std::uint8_t>& a_clusters,
			const std::vector<std::uint8_t>& a_vertices,
			const std::vector<std::uint8_t>& a_triIndices,
			const std::vector<std::uint8_t>& a_instances,
			const std::vector<std::uint8_t>& a_materials,
			const std::vector<std::uint8_t>& a_albedoAtlas,
			const render::d3d12::SharedChannelTexture* a_sharedAlbedoAtlas = nullptr,
			const render::d3d12::SharedChannelTexture* a_sharedVertices = nullptr,
			const render::d3d12::SharedChannelTexture* a_sharedTriIndices = nullptr) noexcept;

		void ReleaseSnanAsset() noexcept;
		void ReleaseAll() noexcept;
		bool ReloadShaders(std::string* a_error = nullptr) noexcept;

		[[nodiscard]] bool HasAsset() const noexcept { return _hasAsset; }
		[[nodiscard]] bool IsMeshShaderActive() const noexcept { return _meshShadersActive; }
		[[nodiscard]] bool IsSwRasterActive() const noexcept { return _swRasterActive; }
		[[nodiscard]] double GetExtraVramMiB() const noexcept { return static_cast<double>(_vramBytes) / (1024.0 * 1024.0); }

		// Executes full D3D12 4-Bucket Cull + Hardware VisBuffer Raster + Export inside one cross-API batch.
		// On return, D3D11 immediate context has GPU-waited on Fence_12to11 and outputs are in COMMON state.
		[[nodiscard]] NaniteVisOutputs Execute(const NaniteVisDispatchParams& a_params) noexcept;

		// v1.1 Async overlap API: SubmitAsync kicks off D3D12 VisBuffer right after World Z-Prepass so D3D12
		// overlaps with vanilla 1stPerson + World->RenderBatches; WaitAsync awaits Fence_12to11 before GBufferBatchPass.
		struct PendingAsyncVis
		{
			std::uint64_t fence12To11 = 0;
			bool active = false;
		};
		[[nodiscard]] bool SubmitAsync(const NaniteVisDispatchParams& a_params, PendingAsyncVis& a_outPending) noexcept;
		[[nodiscard]] NaniteVisOutputs WaitAsync(PendingAsyncVis& a_pending) noexcept;

	private:
		struct BufferSlot
		{
			winrt::com_ptr<ID3D12Resource> resource;
			std::uint32_t srvIndex = render::d3d12::kInvalidDescriptorIndex;
			std::uint32_t uavIndex = render::d3d12::kInvalidDescriptorIndex;
			std::uint64_t byteSize = 0;
			D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;

			void Retire(render::d3d12::D3D12DeferredReleaseQueue& a_deferred, render::d3d12::D3D12Descriptors& a_desc, std::uint64_t a_fence) noexcept;
		};

		bool EnsurePipelines(bool a_preferRuntimeDxc = false, std::string* a_error = nullptr) noexcept;
		bool EnsureWorkingTargets(std::uint32_t a_width, std::uint32_t a_height) noexcept;
		bool CreateDefaultBufferAndUpload(
			const void* a_data,
			std::uint64_t a_bytes,
			std::uint32_t a_stride,
			bool a_isRaw,
			std::string_view a_name,
			BufferSlot& a_out,
			std::uint64_t a_trailingPadBytes = 0) noexcept;
		bool CreateUavBuffer(
			std::uint64_t a_bytes,
			std::uint32_t a_stride,
			bool a_isRaw,
			bool a_alsoCreateSrv,
			std::string_view a_name,
			BufferSlot& a_out) noexcept;
		bool UploadUint4Texture2D(
			const void* a_data,
			std::uint64_t a_bytes,
			std::uint32_t a_width,
			std::uint64_t a_trailingPadBytes,
			std::string_view a_name,
			BufferSlot& a_out) noexcept;
		bool UploadBc16AtlasArray(
			const std::vector<std::uint8_t>& a_packed,
			std::uint16_t a_dim,
			std::uint16_t a_mips,
			std::uint16_t a_slices,
			DXGI_FORMAT a_format,
			std::string_view a_name,
			BufferSlot& a_out) noexcept;

		bool _pipelinesReady = false;
		bool _pipelinesFailed = false;
		bool _hasAsset = false;
		bool _meshShadersActive = false;
		bool _swRasterActive = false;
		bool _swVisNeedsClear = false;

		ID3D12PipelineState* _cullPso = nullptr;
		ID3D12PipelineState* _swRasterPso = nullptr;
		ID3D12PipelineState* _exportPso = nullptr;
		winrt::com_ptr<ID3D12PipelineState> _depthSeedPso;
		std::array<winrt::com_ptr<ID3D12PipelineState>, 4> _hwPsos;    // VS fallback: 0=Opaque1S, 1=Opaque2S, 2=Alpha1S, 3=Alpha2S
		std::array<winrt::com_ptr<ID3D12PipelineState>, 4> _meshPsos;  // O2-3 SM6.6 Mesh Shader: 0=Opaque1S, 1=Opaque2S, 2=Alpha1S, 3=Alpha2S
		winrt::com_ptr<ID3D12CommandSignature> _dispatchSig;
		winrt::com_ptr<ID3D12CommandSignature> _drawSig;
		winrt::com_ptr<ID3D12CommandSignature> _dispatchMeshSig;
		winrt::com_ptr<ID3D12DescriptorHeap> _dsvHeap;
		winrt::com_ptr<ID3D12DescriptorHeap> _rtvHeap;

		render::d3d12::SubmissionRing _submissions;
		std::uint32_t _submissionCursor = 0;
		bool _submissionsReady = false;

		// .snan resident D3D12 buffers (uploaded once on .snan load)
		cs::nanite::SnanHeader _header{};
		BufferSlot _meshes;
		BufferSlot _groups;
		BufferSlot _clusters;
		BufferSlot _vertices;
		BufferSlot _triIndices;
		BufferSlot _instances;
		BufferSlot _materials;
		BufferSlot _albedoAtlas;

		// Persistent per-frame working buffers
		BufferSlot _cellMask;
		std::uint64_t _uploadedCellMaskGen = 0;
		BufferSlot _counters;
		BufferSlot _indirectArgs;
		BufferSlot _candidates;
		BufferSlot _visibleClusters;
		std::unique_ptr<render::d3d12::SharedChannelTexture> _sharedVisClustersTex;  // 1024x1024 R32G32B32A32_UINT (2 pairs/texel)

		// Resolution-dependent Hardware + O2-5 Software Visibility Buffer targets
		std::uint32_t _visWidth = 0;
		std::uint32_t _visHeight = 0;
		BufferSlot _revZTex;                                                 // renderW x renderH R32_TYPELESS (D32 DSV + R32F SRV)
		BufferSlot _payloadTex;                                              // renderW x renderH R32_UINT (RTV + SRV)
		BufferSlot _swVisBuf;                                                // O2-5: renderW * renderH uint64_t (64-bit InterlockedMax SW Raster)
		std::unique_ptr<render::d3d12::SharedChannelTexture> _sharedVisTex;  // (renderW+1)/2 x renderH R32G32B32A32_UINT

		std::uint64_t _assetVramBytes = 0;
		std::uint64_t _vramBytes = 0;
	};
}  // namespace cs::features::scene_engine
