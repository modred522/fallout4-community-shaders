#include "Render/D3D12/SharedGeometryRing.h"

#include "Log.h"
#include "Render/D3D12/D3D12Backend.h"
#include "Render/Occlusion/OccluderBatch.h"
#include "Render/ScopedContextState.h"
#include "Utils/CSUtil.h"
#include "Utils/ShaderCompile.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace cs::render::d3d12
{
	namespace
	{
		auto* L = cs::log::Get("cs.render.d3d12.georing");
		constexpr const wchar_t* kPackShaderPath = L"Data\\Shaders\\FO4\\DX12\\GeometryPackD3D11CS.hlsl";

		struct alignas(16) PackParamsCB
		{
			std::uint32_t jobIndex = 0;
			std::uint32_t elementOffset = 0;
			std::uint32_t elementCount = 0;
			std::uint32_t auxParam = 0;
		};
		static_assert(sizeof(PackParamsCB) == 16);

		struct UnpackRootConstants
		{
			std::uint32_t mode = 0;
			std::uint32_t count = 0;
			std::uint32_t srcSrv0 = 0;
			std::uint32_t srcSrv1 = 0;
			std::uint32_t srcSrv2 = 0;
			std::uint32_t srcSrv3 = 0;
			std::uint32_t dstUav0 = 0;
			std::uint32_t dstUav1 = 0;
			std::uint32_t srcBase0 = 0;
			std::uint32_t srcBase1 = 0;
			std::uint32_t dstBase0 = 0;
			std::uint32_t param0 = 0;
			std::uint32_t param1 = 0;
			std::uint32_t param2 = 0;
			std::uint32_t param3 = 0;
			std::uint32_t pad0 = 0;
		};
		static_assert(sizeof(UnpackRootConstants) == 64);

		[[nodiscard]] winrt::com_ptr<ID3D12Resource> CreateDefaultBuffer(
			ID3D12Device* a_device,
			std::uint64_t a_bytes,
			D3D12_RESOURCE_FLAGS a_flags,
			D3D12_RESOURCE_STATES a_initialState,
			std::string_view a_name) noexcept
		{
			D3D12_HEAP_PROPERTIES heap{};
			heap.Type = D3D12_HEAP_TYPE_DEFAULT;
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			desc.Width = (std::max<std::uint64_t>)(a_bytes, 256u);
			desc.Height = 1;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.Format = DXGI_FORMAT_UNKNOWN;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			desc.Flags = a_flags;

			winrt::com_ptr<ID3D12Resource> res;
			if (FAILED(a_device->CreateCommittedResource(
					&heap, D3D12_HEAP_FLAG_NONE, &desc, a_initialState, nullptr, IID_PPV_ARGS(res.put())))) {
				return nullptr;
			}
			SetD3D12ObjectName(res.get(), a_name);
			return res;
		}

		void CreateRawBufferDescriptors(
			ID3D12Device* a_device,
			D3D12Descriptors& a_desc,
			ID3D12Resource* a_resource,
			std::uint32_t a_byteSize,
			std::uint32_t& a_outSrv,
			std::uint32_t& a_outUav) noexcept
		{
			const std::uint32_t numWords = (a_byteSize + 3u) / 4u;
			const auto srvAlloc = a_desc.AllocatePersistent();
			if (srvAlloc.Valid()) {
				D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
				srv.Format = DXGI_FORMAT_R32_TYPELESS;
				srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
				srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				srv.Buffer.NumElements = numWords;
				srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
				a_device->CreateShaderResourceView(a_resource, &srv, srvAlloc.cpu);
				a_outSrv = srvAlloc.index;
			}
			const auto uavAlloc = a_desc.AllocatePersistent();
			if (uavAlloc.Valid()) {
				D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
				uav.Format = DXGI_FORMAT_R32_TYPELESS;
				uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
				uav.Buffer.NumElements = numWords;
				uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
				a_device->CreateUnorderedAccessView(a_resource, nullptr, &uav, uavAlloc.cpu);
				a_outUav = uavAlloc.index;
			}
		}

		[[nodiscard]] D3D12_RESOURCE_BARRIER MakeTransitionBarrier(
			ID3D12Resource* a_res,
			D3D12_RESOURCE_STATES a_before,
			D3D12_RESOURCE_STATES a_after) noexcept
		{
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition.pResource = a_res;
			b.Transition.StateBefore = a_before;
			b.Transition.StateAfter = a_after;
			b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			return b;
		}
	}  // namespace

	SharedGeometryRing::~SharedGeometryRing()
	{
		Shutdown(false);
	}

	bool SharedGeometryRing::CompileD3D11Shaders(std::string* a_error) noexcept
	{
		auto csPos = util::CompileShaderAs<ID3D11ComputeShader>(kPackShaderPath, {}, "CS_PackPosNormal");
		auto csUv = util::CompileShaderAs<ID3D11ComputeShader>(kPackShaderPath, {}, "CS_PackUVs");
		auto csIdx = util::CompileShaderAs<ID3D11ComputeShader>(kPackShaderPath, {}, "CS_PackIndices");
		auto csSkin = util::CompileShaderAs<ID3D11ComputeShader>(kPackShaderPath, {}, "CS_PackSkinWeights");
		auto csThumb = util::CompileShaderAs<ID3D11ComputeShader>(kPackShaderPath, {}, "CS_SampleMaterialThumb");
		auto csBlit = util::CompileShaderAs<ID3D11ComputeShader>(kPackShaderPath, {}, "CS_BlitDebugOverlay");
		if (!csPos || !csUv || !csIdx || !csSkin || !csThumb || !csBlit) {
			if (a_error) {
				*a_error = "Failed to compile GeometryPackD3D11CS.hlsl compute entry points";
			}
			return false;
		}
		_csPackPosNormal = std::move(csPos);
		_csPackUVs = std::move(csUv);
		_csPackIndices = std::move(csIdx);
		_csPackSkinWeights = std::move(csSkin);
		_csSampleMatThumb = std::move(csThumb);
		_csBlitDebug = std::move(csBlit);
		return true;
	}

	bool SharedGeometryRing::Initialize(D3D12Backend& a_backend) noexcept
	{
		if (_initialized) {
			return true;
		}
		if (!a_backend.IsReady() || !a_backend.GetD3D11Device() || !a_backend.GetD3D12Device()) {
			return false;
		}
		_backend = &a_backend;

		std::string err;
		if (!CompileD3D11Shaders(&err)) {
			L->error("SharedGeometryRing D3D11 shader compile failed: {}", err);
			return false;
		}

		_unpackPso = _backend->ShaderPipeline().LoadComputePSO("GeometryUnpackD3D12CS");
		if (!_unpackPso) {
			L->error("SharedGeometryRing failed to load GeometryUnpackD3D12CS.dxil PSO");
			return false;
		}

		// Create 16 MiB (2048x512 R32G32B32A32_UINT) shared 2D geometry transfer ring.
		D3D11_TEXTURE2D_DESC ringDesc{};
		ringDesc.Width = kRingWidth;
		ringDesc.Height = kRingHeight;
		ringDesc.MipLevels = 1;
		ringDesc.ArraySize = 1;
		ringDesc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
		ringDesc.SampleDesc.Count = 1;
		ringDesc.Usage = D3D11_USAGE_DEFAULT;
		ringDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		_ringTex = _backend->CreateSharedChannelTexture(
			ringDesc, "D3D12/SharedGeometryRing", SharedOrigin::kD3D11, /*a_allocateBindlessDescriptors=*/true);
		if (!_ringTex || !_ringTex->uav11 || !_ringTex->resource12 ||
			_ringTex->srvIndex12 == kInvalidDescriptorIndex) {
			L->error("SharedGeometryRing failed to create 16 MiB R32G32B32A32_UINT shared texture");
			Shutdown(false);
			return false;
		}

		auto* dev11 = _backend->GetD3D11Device();
		D3D11_BUFFER_DESC cbDesc{};
		cbDesc.ByteWidth = sizeof(PackParamsCB);
		cbDesc.Usage = D3D11_USAGE_DYNAMIC;
		cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(dev11->CreateBuffer(&cbDesc, nullptr, _packParamsCB.put()))) {
			Shutdown(false);
			return false;
		}

		D3D11_SAMPLER_DESC sampDesc{};
		sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(dev11->CreateSamplerState(&sampDesc, _linearWrapSampler.put()))) {
			Shutdown(false);
			return false;
		}

		_initialized = true;
		L->info("SharedGeometryRing initialized: {}x{} R32G32B32A32_UINT (16.0 MiB, ringSrv12={})",
			kRingWidth, kRingHeight, _ringTex->srvIndex12);
		return true;
	}

	void SharedGeometryRing::Shutdown(bool a_abandonOnFault) noexcept
	{
		const bool abandon = a_abandonOnFault || !_backend || !_backend->IsReady() || _backend->IsFaulted();
		if (abandon) {
			if (_ringTex) {
				_ringTex->AbandonOnFault();
				_ringTex.reset();
			}
			for (auto& c : _chunks) {
				if (!c)
					continue;
				if (c->posBuf)
					c->posBuf.detach();
				if (c->attrBuf)
					c->attrBuf.detach();
				if (c->idxBuf)
					c->idxBuf.detach();
				if (c->skinBuf)
					c->skinBuf.detach();
			}
			_chunks.clear();
		} else {
			const std::uint64_t retireFence = _backend->NextRetireFenceValue();
			ResetAllChunks(retireFence);
			if (_ringTex) {
				_ringTex->RetireDeferred(_backend->DeferredRelease(), &_backend->Descriptors(), retireFence);
				_ringTex.reset();
			}
		}

		_staged.clear();
		_csPackPosNormal = nullptr;
		_csPackUVs = nullptr;
		_csPackIndices = nullptr;
		_csPackSkinWeights = nullptr;
		_csSampleMatThumb = nullptr;
		_csBlitDebug = nullptr;
		_linearWrapSampler = nullptr;
		_packParamsCB = nullptr;
		_packJobsBuf = nullptr;
		_packJobsSRV = nullptr;
		_packJobsCapacity = 0;
		_unpackPso = nullptr;
		_ringCursorTexels = 0;
		_lastBatchBytes = 0;
		_initialized = false;
	}

	bool SharedGeometryRing::ReloadShaders(std::string* a_error) noexcept
	{
		if (!_backend || !_backend->IsReady()) {
			return false;
		}
		if (!CompileD3D11Shaders(a_error)) {
			return false;
		}
		auto* pso = _backend->ShaderPipeline().LoadComputePSO("GeometryUnpackD3D12CS", /*a_preferRuntimeDxc=*/true);
		if (!pso) {
			if (a_error) {
				*a_error = "Failed to hot-reload GeometryUnpackD3D12CS.hlsl";
			}
			return false;
		}
		_unpackPso = pso;
		return true;
	}

	void SharedGeometryRing::BeginTransferBatch() noexcept
	{
		_staged.clear();
		_ringCursorTexels = 0;
		_lastBatchBytes = 0;
	}

	std::uint32_t SharedGeometryRing::CreateChunk(bool a_skinned, bool a_indexed) noexcept
	{
		if (!_backend || !_backend->IsReady()) {
			return UINT32_MAX;
		}
		auto* dev12 = _backend->GetD3D12Device();
		auto& desc = _backend->Descriptors();

		auto chunk = std::make_unique<GeometryPoolChunk>();
		chunk->maxVertices = kChunkMaxVertices;
		chunk->maxIndices = a_indexed ? kChunkMaxIndices : 0u;
		chunk->hasSkin = a_skinned;
		chunk->hasIndex = a_indexed;

		const std::uint32_t posBytes = chunk->maxVertices * 12u;
		const std::uint32_t attrBytes = chunk->maxVertices * 8u;
		const std::uint32_t idxBytes = a_indexed ? (chunk->maxIndices * 2u) : 0u;
		const std::uint32_t skinBytes = a_skinned ? (chunk->maxVertices * 12u) : 0u;

		chunk->posBuf = CreateDefaultBuffer(
			dev12, posBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, "RT/GeoChunkPos");
		chunk->attrBuf = CreateDefaultBuffer(
			dev12, attrBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, "RT/GeoChunkAttr");
		if (a_indexed) {
			chunk->idxBuf = CreateDefaultBuffer(
				dev12, idxBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, "RT/GeoChunkIdx");
		}
		if (a_skinned) {
			chunk->skinBuf = CreateDefaultBuffer(
				dev12, skinBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, "RT/GeoChunkSkin");
		}
		if (!chunk->posBuf || !chunk->attrBuf || (a_indexed && !chunk->idxBuf) || (a_skinned && !chunk->skinBuf)) {
			L->error("SharedGeometryRing failed to allocate D3D12 DEFAULT geometry chunk (skinned={}, indexed={})", a_skinned, a_indexed);
			return UINT32_MAX;
		}

		CreateRawBufferDescriptors(dev12, desc, chunk->posBuf.get(), posBytes, chunk->posSrv, chunk->posUav);
		CreateRawBufferDescriptors(dev12, desc, chunk->attrBuf.get(), attrBytes, chunk->attrSrv, chunk->attrUav);
		if (a_indexed) {
			CreateRawBufferDescriptors(dev12, desc, chunk->idxBuf.get(), idxBytes, chunk->idxSrv, chunk->idxUav);
		}
		if (a_skinned) {
			CreateRawBufferDescriptors(dev12, desc, chunk->skinBuf.get(), skinBytes, chunk->skinSrv, chunk->skinUav);
		}
		if (chunk->posSrv == kInvalidDescriptorIndex || chunk->posUav == kInvalidDescriptorIndex ||
			chunk->attrSrv == kInvalidDescriptorIndex || chunk->attrUav == kInvalidDescriptorIndex ||
			(a_indexed && (chunk->idxSrv == kInvalidDescriptorIndex || chunk->idxUav == kInvalidDescriptorIndex)) ||
			(a_skinned && (chunk->skinSrv == kInvalidDescriptorIndex || chunk->skinUav == kInvalidDescriptorIndex))) {
			ReleaseChunkDeferred(*chunk, 0);
			return UINT32_MAX;
		}

		chunk->bytesAllocated = static_cast<std::uint64_t>(posBytes) + attrBytes + idxBytes + skinBytes;
		const std::uint32_t id = static_cast<std::uint32_t>(_chunks.size());
		_chunks.push_back(std::move(chunk));
		return id;
	}

	GeometryPoolAllocation SharedGeometryRing::AllocateChunkSpace(
		std::uint32_t a_vertexCount,
		std::uint32_t a_indexCount,
		bool a_skinned) noexcept
	{
		if (a_vertexCount == 0u || a_vertexCount > kChunkMaxVertices || a_indexCount > kChunkMaxIndices) {
			return {};
		}
		// Phase O4-2: Separate indexed vs non-indexed (BSMergeInstancedTriShape) chunks so non-indexed chunks
		// allocate 0 bytes of idxBuf (saves 2.0 MiB/chunk = ~100-130 MiB VRAM in Boston!).
		const bool needIdx = (a_indexCount > 0u);
		// Align index base to 8 indices (16 bytes) so uint4 unpack writes cleanly without overlapping neighbors!
		const std::uint32_t alignedIdxCount = needIdx ? ((a_indexCount + 7u) & ~7u) : 0u;

		for (std::uint32_t i = 0; i < _chunks.size(); ++i) {
			auto& c = *_chunks[i];
			if (c.hasSkin != a_skinned || c.hasIndex != needIdx) {
				continue;
			}
			if (c.usedVertices + a_vertexCount <= c.maxVertices &&
				(!needIdx || c.usedIndices + alignedIdxCount <= c.maxIndices)) {
				GeometryPoolAllocation alloc{};
				alloc.chunkIndex = i;
				alloc.vertexBase = c.usedVertices;
				alloc.vertexCount = a_vertexCount;
				c.usedVertices += a_vertexCount;
				if (needIdx) {
					alloc.indexBase = c.usedIndices;
					alloc.indexCount = a_indexCount;
					c.usedIndices += alignedIdxCount;
				}
				return alloc;
			}
		}

		const std::uint32_t newId = CreateChunk(a_skinned, needIdx);
		if (newId == UINT32_MAX) {
			return {};
		}
		auto& c = *_chunks[newId];
		GeometryPoolAllocation alloc{};
		alloc.chunkIndex = newId;
		alloc.vertexBase = 0;
		alloc.vertexCount = a_vertexCount;
		c.usedVertices = a_vertexCount;
		if (needIdx) {
			alloc.indexBase = 0;
			alloc.indexCount = a_indexCount;
			c.usedIndices = alignedIdxCount;
		}
		return alloc;
	}

	bool SharedGeometryRing::StageTransfer(
		GeometryPackJobGpu a_job,
		const GeometryPoolAllocation& a_dstAlloc,
		bool a_useExtraTable) noexcept
	{
		if (!IsReady() || !a_dstAlloc.Valid() || a_job.vertexCount == 0u) {
			return false;
		}
		const std::uint32_t posTexels = a_job.vertexCount;
		const std::uint32_t uvTexels = (a_job.vertexCount + 3u) >> 2u;
		const std::uint32_t idxTexels = (a_job.indexCount + 7u) >> 3u;
		const bool isSkinned = (a_job.attrOffsetsAndFlags & kPackFlagSkinned) != 0u;
		const std::uint32_t skinTexels = isSkinned ? a_job.vertexCount : 0u;
		const std::uint32_t totalTexels = posTexels + uvTexels + idxTexels + skinTexels;

		// Cap per-frame transfer to half of the 16 MiB ring (8 MiB = 524,288 uint4) for smooth cell streaming.
		constexpr std::uint32_t kFrameBudgetTexels = kRingMaxTexels / 2u;
		if (_ringCursorTexels + totalTexels > kFrameBudgetTexels && !_staged.empty()) {
			return false;
		}
		if (_ringCursorTexels + totalTexels > kRingMaxTexels) {
			return false;
		}

		a_job.ringPosBaseTexel = _ringCursorTexels;
		_ringCursorTexels += posTexels;
		a_job.ringUvBaseTexel = _ringCursorTexels;
		_ringCursorTexels += uvTexels;
		a_job.ringIdxBaseTexel = _ringCursorTexels;
		_ringCursorTexels += idxTexels;
		a_job.ringSkinBaseTexel = _ringCursorTexels;
		_ringCursorTexels += skinTexels;

		_staged.push_back(StagedGeometryTransfer{
			.packJob = a_job,
			.dstAlloc = a_dstAlloc,
			.useExtraTable = a_useExtraTable });
		_lastBatchBytes = static_cast<std::uint64_t>(_ringCursorTexels) * 16ull;
		return true;
	}

	void SharedGeometryRing::ExecutePackD3D11(
		ID3D11DeviceContext* a_context11,
		ID3D11ShaderResourceView* a_coreRecordsSRV,
		ID3D11ShaderResourceView* a_extraRecordsSRV) noexcept
	{
		if (!IsReady() || !a_context11 || _staged.empty()) {
			return;
		}
		auto* dev11 = _backend->GetD3D11Device();

		const auto jobCount = static_cast<std::uint32_t>(_staged.size());
		if (!_packJobsBuf || jobCount > _packJobsCapacity) {
			_packJobsCapacity = (std::max)(256u, std::bit_ceil(jobCount));
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = _packJobsCapacity * sizeof(GeometryPackJobGpu);
			desc.Usage = D3D11_USAGE_DYNAMIC;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = sizeof(GeometryPackJobGpu);
			_packJobsBuf = nullptr;
			_packJobsSRV = nullptr;
			if (FAILED(dev11->CreateBuffer(&desc, nullptr, _packJobsBuf.put()))) {
				return;
			}
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = DXGI_FORMAT_UNKNOWN;
			srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srv.Buffer.NumElements = _packJobsCapacity;
			if (FAILED(dev11->CreateShaderResourceView(_packJobsBuf.get(), &srv, _packJobsSRV.put()))) {
				return;
			}
		}

		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(a_context11->Map(_packJobsBuf.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			return;
		}
		auto* dstJobs = static_cast<GeometryPackJobGpu*>(mapped.pData);
		for (std::uint32_t i = 0; i < jobCount; ++i) {
			dstJobs[i] = _staged[i].packJob;
		}
		a_context11->Unmap(_packJobsBuf.get(), 0);

		ID3D11ShaderResourceView* rawHeaps[8]{};
		ID3D11ShaderResourceView* colorHeaps[8]{};
		engine::BindOccluderHeaps(rawHeaps, colorHeaps);
		auto* instancePoolSRV = engine::GetOccluderInstancePoolSRV();

		engine::ComputeOMScope scope(a_context11, 11, 1, 1, 0);
		ID3D11Buffer* cb = _packParamsCB.get();
		ID3D11UnorderedAccessView* uav = _ringTex->uav11.get();
		a_context11->CSSetConstantBuffers(0, 1, &cb);
		a_context11->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);

		ID3D11ShaderResourceView* srvs[11]{};
		for (std::uint32_t h = 0; h < 8; ++h) {
			srvs[h] = rawHeaps[h];
		}
		srvs[8] = instancePoolSRV;
		srvs[9] = a_coreRecordsSRV;
		srvs[10] = _packJobsSRV.get();
		a_context11->CSSetShaderResources(0, 11, srvs);

		auto updateParams = [&](std::uint32_t a_jobIdx, std::uint32_t a_elemOff, std::uint32_t a_elemCnt) {
			D3D11_MAPPED_SUBRESOURCE cm{};
			if (SUCCEEDED(a_context11->Map(_packParamsCB.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &cm))) {
				auto* p = static_cast<PackParamsCB*>(cm.pData);
				p->jobIndex = a_jobIdx;
				p->elementOffset = a_elemOff;
				p->elementCount = a_elemCnt;
				p->auxParam = 0;
				a_context11->Unmap(_packParamsCB.get(), 0);
			}
		};

		bool boundExtra = false;
		for (std::uint32_t i = 0; i < jobCount; ++i) {
			const auto& t = _staged[i];
			const bool wantExtra = t.useExtraTable;
			if (wantExtra != boundExtra) {
				ID3D11ShaderResourceView* recSrv = wantExtra ? a_extraRecordsSRV : a_coreRecordsSRV;
				a_context11->CSSetShaderResources(9, 1, &recSrv);
				boundExtra = wantExtra;
			}

			// 1. Pack Pos + OctNormal16x2
			updateParams(i, 0, t.packJob.vertexCount);
			a_context11->CSSetShader(_csPackPosNormal.get(), nullptr, 0);
			a_context11->Dispatch((t.packJob.vertexCount + 63u) / 64u, 1, 1);

			// 2. Pack UVs (4 per uint4 texel)
			const std::uint32_t uvTexels = (t.packJob.vertexCount + 3u) >> 2u;
			if (uvTexels > 0u) {
				updateParams(i, 0, uvTexels);
				a_context11->CSSetShader(_csPackUVs.get(), nullptr, 0);
				a_context11->Dispatch((uvTexels + 63u) / 64u, 1, 1);
			}

			// 3. Pack Indices (8 uint16 per uint4 texel)
			const std::uint32_t idxTexels = (t.packJob.indexCount + 7u) >> 3u;
			if (idxTexels > 0u) {
				updateParams(i, 0, idxTexels);
				a_context11->CSSetShader(_csPackIndices.get(), nullptr, 0);
				a_context11->Dispatch((idxTexels + 63u) / 64u, 1, 1);
			}

			// 4. Pack Skinned weights + bone indices (if skinned rest mesh)
			if ((t.packJob.attrOffsetsAndFlags & kPackFlagSkinned) != 0u) {
				updateParams(i, 0, t.packJob.vertexCount);
				a_context11->CSSetShader(_csPackSkinWeights.get(), nullptr, 0);
				a_context11->Dispatch((t.packJob.vertexCount + 63u) / 64u, 1, 1);
			}
		}

		ID3D11UnorderedAccessView* nullUav = nullptr;
		ID3D11ShaderResourceView* nullSrvs[11]{};
		a_context11->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
		a_context11->CSSetShaderResources(0, 11, nullSrvs);
	}

	void SharedGeometryRing::TransitionChunk(
		ID3D12GraphicsCommandList* a_list,
		std::uint32_t a_chunkIndex,
		D3D12_RESOURCE_STATES a_targetPosAttrState,
		D3D12_RESOURCE_STATES a_targetIdxState) noexcept
	{
		if (!a_list || a_chunkIndex >= _chunks.size() || !_chunks[a_chunkIndex]) {
			return;
		}
		auto& c = *_chunks[a_chunkIndex];
		std::array<D3D12_RESOURCE_BARRIER, 4> barriers{};
		std::uint32_t count = 0;

		if (c.posState != a_targetPosAttrState) {
			barriers[count++] = MakeTransitionBarrier(c.posBuf.get(), c.posState, a_targetPosAttrState);
			c.posState = a_targetPosAttrState;
		}
		if (c.attrState != a_targetPosAttrState) {
			barriers[count++] = MakeTransitionBarrier(c.attrBuf.get(), c.attrState, a_targetPosAttrState);
			c.attrState = a_targetPosAttrState;
		}
		if (c.hasIndex && c.idxBuf && c.idxState != a_targetIdxState) {
			barriers[count++] = MakeTransitionBarrier(c.idxBuf.get(), c.idxState, a_targetIdxState);
			c.idxState = a_targetIdxState;
		}
		if (c.hasSkin && c.skinBuf && c.skinState != a_targetPosAttrState) {
			barriers[count++] = MakeTransitionBarrier(c.skinBuf.get(), c.skinState, a_targetPosAttrState);
			c.skinState = a_targetPosAttrState;
		}
		if (count > 0u) {
			a_list->ResourceBarrier(count, barriers.data());
		}
	}

	void SharedGeometryRing::ExecuteUnpackD3D12(
		ID3D12GraphicsCommandList* a_list,
		InteropBatchScope& a_batch) noexcept
	{
		if (!IsReady() || !a_list || _staged.empty()) {
			return;
		}

		a_batch.Use(*_ringTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		_backend->Descriptors().BindGlobalHeaps(a_list);
		a_list->SetComputeRootSignature(_backend->ShaderPipeline().BindlessComputeRootSignature());
		a_list->SetPipelineState(_unpackPso);

		for (const auto& t : _staged) {
			if (t.dstAlloc.chunkIndex >= _chunks.size()) {
				continue;
			}
			TransitionChunk(a_list, t.dstAlloc.chunkIndex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			const auto& chunk = *_chunks[t.dstAlloc.chunkIndex];

			// Mode 0: Unpack Pos + Attr
			UnpackRootConstants rc{};
			rc.mode = 0;
			rc.count = t.packJob.vertexCount;
			rc.srcSrv0 = _ringTex->srvIndex12;
			rc.dstUav0 = chunk.posUav;
			rc.dstUav1 = chunk.attrUav;
			rc.srcBase0 = t.packJob.ringPosBaseTexel;
			rc.srcBase1 = t.packJob.ringUvBaseTexel;
			rc.dstBase0 = t.dstAlloc.vertexBase;
			a_list->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &rc, 0);
			a_list->Dispatch((rc.count + 63u) / 64u, 1, 1);

			// Mode 1: Unpack uint16 Indices (8 per uint4 texel)
			const std::uint32_t idxGroups = (t.packJob.indexCount + 7u) >> 3u;
			if (idxGroups > 0u && t.dstAlloc.indexBase != 0xFFFFFFFFu) {
				UnpackRootConstants rcIdx{};
				rcIdx.mode = 1;
				rcIdx.count = idxGroups;
				rcIdx.srcSrv0 = _ringTex->srvIndex12;
				rcIdx.dstUav0 = chunk.idxUav;
				rcIdx.srcBase0 = t.packJob.ringIdxBaseTexel;
				rcIdx.dstBase0 = t.dstAlloc.indexBase >> 3u;  // aligned to 8 uint16 = 16 B group
				a_list->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &rcIdx, 0);
				a_list->Dispatch((idxGroups + 63u) / 64u, 1, 1);
			}

			// Mode 2: Unpack Skinned weights/indices
			if ((t.packJob.attrOffsetsAndFlags & kPackFlagSkinned) != 0u && chunk.hasSkin) {
				UnpackRootConstants rcSkin{};
				rcSkin.mode = 2;
				rcSkin.count = t.packJob.vertexCount;
				rcSkin.srcSrv0 = _ringTex->srvIndex12;
				rcSkin.dstUav0 = chunk.skinUav;
				rcSkin.srcBase0 = t.packJob.ringSkinBaseTexel;
				rcSkin.dstBase0 = t.dstAlloc.vertexBase;
				a_list->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &rcSkin, 0);
				a_list->Dispatch((rcSkin.count + 63u) / 64u, 1, 1);
			}
		}

		// Transition all touched chunks to NON_PIXEL_SHADER_RESOURCE (valid for BOTH DXR BLAS build AND RayQuery SRV read!).
		for (const auto& t : _staged) {
			TransitionChunk(
				a_list, t.dstAlloc.chunkIndex,
				D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
				D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}
	}

	void SharedGeometryRing::DispatchSkinActorD3D12(
		ID3D12GraphicsCommandList* a_list,
		const GeometryPoolAllocation& a_restAlloc,
		const GeometryPoolAllocation& a_dynAlloc,
		std::uint32_t a_bonePaletteSrv,
		std::uint32_t a_bonePaletteFloat4Offset,
		std::uint32_t a_boneCount) noexcept
	{
		if (!IsReady() || !a_list || !a_restAlloc.Valid() || !a_dynAlloc.Valid() ||
			a_restAlloc.chunkIndex >= _chunks.size() || a_dynAlloc.chunkIndex >= _chunks.size()) {
			return;
		}
		const auto& restChunk = *_chunks[a_restAlloc.chunkIndex];
		const auto& dynChunk = *_chunks[a_dynAlloc.chunkIndex];
		if (!restChunk.hasSkin || restChunk.skinSrv == kInvalidDescriptorIndex) {
			return;
		}

		TransitionChunk(a_list, a_restAlloc.chunkIndex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		TransitionChunk(a_list, a_dynAlloc.chunkIndex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

		_backend->Descriptors().BindGlobalHeaps(a_list);
		a_list->SetComputeRootSignature(_backend->ShaderPipeline().BindlessComputeRootSignature());
		a_list->SetPipelineState(_unpackPso);

		UnpackRootConstants rc{};
		rc.mode = 3;
		rc.count = a_restAlloc.vertexCount;
		rc.srcSrv0 = restChunk.posSrv;
		rc.srcSrv1 = restChunk.attrSrv;
		rc.srcSrv2 = restChunk.skinSrv;
		rc.srcSrv3 = a_bonePaletteSrv;
		rc.dstUav0 = dynChunk.posUav;
		rc.dstUav1 = dynChunk.attrUav;
		rc.srcBase0 = a_restAlloc.vertexBase;
		rc.srcBase1 = a_bonePaletteFloat4Offset;
		rc.dstBase0 = a_dynAlloc.vertexBase;
		rc.param0 = (std::max)(a_boneCount, 1u);

		a_list->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &rc, 0);
		a_list->Dispatch((rc.count + 63u) / 64u, 1, 1);
	}

	bool SharedGeometryRing::UploadCpuGeometryD3D12(
		ID3D12GraphicsCommandList* a_list,
		std::uint32_t a_frameSlot,
		const GeometryPoolAllocation& a_dstAlloc,
		const float* a_positions3,
		const std::uint32_t* a_attrPairs2,
		const std::uint16_t* a_indices,
		bool a_deferFinalTransition) noexcept
	{
		if (!IsReady() || !a_list || !a_dstAlloc.Valid() || a_dstAlloc.chunkIndex >= _chunks.size()) {
			return false;
		}
		auto& chunk = *_chunks[a_dstAlloc.chunkIndex];
		(void)a_frameSlot;
		const std::uint32_t posBytes = a_dstAlloc.vertexCount * 12u;
		const std::uint32_t attrBytes = a_dstAlloc.vertexCount * 8u;
		const std::uint32_t idxBytes = (a_indices && a_dstAlloc.indexBase != 0xFFFFFFFFu) ? (a_dstAlloc.indexCount * 2u) : 0u;

		auto* dev12 = _backend->GetD3D12Device();
		const std::uint64_t totalBytes = static_cast<std::uint64_t>(posBytes) + attrBytes + idxBytes;
		D3D12_HEAP_PROPERTIES upHeap{};
		upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
		D3D12_RESOURCE_DESC upDesc{};
		upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		upDesc.Width = (std::max<std::uint64_t>)(totalBytes, 256u);
		upDesc.Height = 1;
		upDesc.DepthOrArraySize = 1;
		upDesc.MipLevels = 1;
		upDesc.SampleDesc.Count = 1;
		upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

		winrt::com_ptr<ID3D12Resource> staging;
		if (FAILED(dev12->CreateCommittedResource(
				&upHeap, D3D12_HEAP_FLAG_NONE, &upDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(staging.put())))) {
			return false;
		}
		std::uint8_t* mapped = nullptr;
		if (FAILED(staging->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) || !mapped) {
			return false;
		}
		std::memcpy(mapped, a_positions3, posBytes);
		std::memcpy(mapped + posBytes, a_attrPairs2, attrBytes);
		if (idxBytes > 0u) {
			std::memcpy(mapped + posBytes + attrBytes, a_indices, idxBytes);
		}
		staging->Unmap(0, nullptr);

		TransitionChunk(a_list, a_dstAlloc.chunkIndex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_DEST);
		a_list->CopyBufferRegion(chunk.posBuf.get(), static_cast<std::uint64_t>(a_dstAlloc.vertexBase) * 12ull, staging.get(), 0, posBytes);
		a_list->CopyBufferRegion(chunk.attrBuf.get(), static_cast<std::uint64_t>(a_dstAlloc.vertexBase) * 8ull, staging.get(), posBytes, attrBytes);
		if (idxBytes > 0u) {
			a_list->CopyBufferRegion(chunk.idxBuf.get(), static_cast<std::uint64_t>(a_dstAlloc.indexBase) * 2ull, staging.get(), posBytes + attrBytes, idxBytes);
		}
		if (!a_deferFinalTransition) {
			TransitionChunk(a_list, a_dstAlloc.chunkIndex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}

		_backend->DeferredRelease().EnqueueObject(staging.get(), _backend->NextRetireFenceValue());
		return true;
	}

	bool SharedGeometryRing::UploadCpuPositionsD3D12(
		ID3D12GraphicsCommandList* a_list,
		std::uint32_t a_frameSlot,
		const GeometryPoolAllocation& a_dstAlloc,
		const float* a_positions3,
		bool a_deferFinalTransition) noexcept
	{
		if (!IsReady() || !a_list || !a_positions3 || !a_dstAlloc.Valid() || a_dstAlloc.chunkIndex >= _chunks.size()) {
			return false;
		}
		auto& chunk = *_chunks[a_dstAlloc.chunkIndex];
		if (!chunk.posBuf) {
			return false;
		}
		(void)a_frameSlot;
		const std::uint32_t posBytes = a_dstAlloc.vertexCount * 12u;
		if (posBytes == 0u) {
			return false;
		}

		auto* dev12 = _backend->GetD3D12Device();
		D3D12_HEAP_PROPERTIES upHeap{};
		upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
		D3D12_RESOURCE_DESC upDesc{};
		upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		upDesc.Width = (std::max<std::uint64_t>)(posBytes, 256u);
		upDesc.Height = 1;
		upDesc.DepthOrArraySize = 1;
		upDesc.MipLevels = 1;
		upDesc.SampleDesc.Count = 1;
		upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

		winrt::com_ptr<ID3D12Resource> staging;
		if (FAILED(dev12->CreateCommittedResource(
				&upHeap, D3D12_HEAP_FLAG_NONE, &upDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(staging.put())))) {
			return false;
		}
		std::uint8_t* mapped = nullptr;
		if (FAILED(staging->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) || !mapped) {
			return false;
		}
		std::memcpy(mapped, a_positions3, posBytes);
		staging->Unmap(0, nullptr);

		if (chunk.posState != D3D12_RESOURCE_STATE_COPY_DEST) {
			const auto toCopy = MakeTransitionBarrier(chunk.posBuf.get(), chunk.posState, D3D12_RESOURCE_STATE_COPY_DEST);
			a_list->ResourceBarrier(1, &toCopy);
			chunk.posState = D3D12_RESOURCE_STATE_COPY_DEST;
		}
		a_list->CopyBufferRegion(chunk.posBuf.get(), static_cast<std::uint64_t>(a_dstAlloc.vertexBase) * 12ull, staging.get(), 0, posBytes);
		if (!a_deferFinalTransition) {
			const auto toSrv = MakeTransitionBarrier(chunk.posBuf.get(), chunk.posState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			a_list->ResourceBarrier(1, &toSrv);
			chunk.posState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		}

		_backend->DeferredRelease().EnqueueObject(staging.get(), _backend->NextRetireFenceValue());
		return true;
	}

	void SharedGeometryRing::SampleMaterialThumbD3D11(
		ID3D11DeviceContext* a_context11,
		ID3D11ShaderResourceView* a_diffuseSRV,
		ID3D11UnorderedAccessView* a_albedoRowUAV,
		ID3D11UnorderedAccessView* a_alphaTilesUAV,
		std::uint32_t a_albedoSlot,
		bool a_writeAlphaTile,
		std::uint32_t a_alphaStagingSlice,
		bool a_decodeSrgb) noexcept
	{
		if (!IsReady() || !a_context11 || !a_diffuseSRV || !a_albedoRowUAV) {
			return;
		}
		const bool doAlpha = a_writeAlphaTile && a_alphaTilesUAV != nullptr;
		D3D11_MAPPED_SUBRESOURCE cm{};
		if (SUCCEEDED(a_context11->Map(_packParamsCB.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &cm))) {
			auto* p = static_cast<PackParamsCB*>(cm.pData);
			p->jobIndex = a_albedoSlot;
			p->elementOffset = 0;
			p->elementCount = 0;
			p->auxParam = (doAlpha ? 1u : 0u) |
			              (a_decodeSrgb ? 2u : 0u) |
			              ((a_alphaStagingSlice & 0xFFu) << 8u);
			a_context11->Unmap(_packParamsCB.get(), 0);
		}
		engine::ComputeOMScope scope(a_context11, 1, 1, 2, 1);
		ID3D11Buffer* cb = _packParamsCB.get();
		ID3D11SamplerState* samp = _linearWrapSampler.get();
		ID3D11UnorderedAccessView* uavs[2]{ a_albedoRowUAV, doAlpha ? a_alphaTilesUAV : nullptr };
		a_context11->CSSetConstantBuffers(0, 1, &cb);
		a_context11->CSSetSamplers(0, 1, &samp);
		a_context11->CSSetShaderResources(0, 1, &a_diffuseSRV);
		a_context11->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
		a_context11->CSSetShader(_csSampleMatThumb.get(), nullptr, 0);
		if (doAlpha) {
			a_context11->Dispatch(16, 16, 1);  // 128x128
		} else {
			a_context11->Dispatch(1, 1, 1);
		}
		ID3D11UnorderedAccessView* nullU[2]{};
		ID3D11ShaderResourceView* nullS = nullptr;
		a_context11->CSSetUnorderedAccessViews(0, 2, nullU, nullptr);
		a_context11->CSSetShaderResources(0, 1, &nullS);
	}

	void SharedGeometryRing::BlitDebugOverlayD3D11(
		ID3D11DeviceContext* a_context11,
		ID3D11ShaderResourceView* a_debugSrcSRV,
		ID3D11UnorderedAccessView* a_dstTargetUAV,
		std::uint32_t a_dstW,
		std::uint32_t a_dstH,
		std::uint32_t a_srcW,
		std::uint32_t a_srcH) noexcept
	{
		if (!IsReady() || !a_context11 || !a_debugSrcSRV || !a_dstTargetUAV || a_dstW == 0u || a_dstH == 0u) {
			return;
		}
		D3D11_MAPPED_SUBRESOURCE cm{};
		if (SUCCEEDED(a_context11->Map(_packParamsCB.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &cm))) {
			auto* p = static_cast<PackParamsCB*>(cm.pData);
			p->jobIndex = a_dstW;
			p->elementOffset = a_dstH;
			p->elementCount = a_srcW;
			p->auxParam = a_srcH;
			a_context11->Unmap(_packParamsCB.get(), 0);
		}
		engine::ComputeOMScope scope(a_context11, 1, 1, 1, 0);
		ID3D11Buffer* cb = _packParamsCB.get();
		a_context11->CSSetConstantBuffers(0, 1, &cb);
		a_context11->CSSetShaderResources(0, 1, &a_debugSrcSRV);
		a_context11->CSSetUnorderedAccessViews(0, 1, &a_dstTargetUAV, nullptr);
		a_context11->CSSetShader(_csBlitDebug.get(), nullptr, 0);
		a_context11->Dispatch((a_dstW + 7u) / 8u, (a_dstH + 7u) / 8u, 1);
		ID3D11UnorderedAccessView* nullU = nullptr;
		ID3D11ShaderResourceView* nullS = nullptr;
		a_context11->CSSetUnorderedAccessViews(0, 1, &nullU, nullptr);
		a_context11->CSSetShaderResources(0, 1, &nullS);
	}

	void SharedGeometryRing::ReleaseChunkDeferred(GeometryPoolChunk& a_chunk, std::uint64_t a_retireFence) noexcept
	{
		if (!_backend) {
			return;
		}
		auto& def = _backend->DeferredRelease();
		auto& desc = _backend->Descriptors();
		def.EnqueueObject(a_chunk.posBuf.get(), a_retireFence);
		def.EnqueueObject(a_chunk.attrBuf.get(), a_retireFence);
		def.EnqueueObject(a_chunk.idxBuf.get(), a_retireFence);
		def.EnqueueObject(a_chunk.skinBuf.get(), a_retireFence);
		a_chunk.posBuf = nullptr;
		a_chunk.attrBuf = nullptr;
		a_chunk.idxBuf = nullptr;
		a_chunk.skinBuf = nullptr;

		auto freeIdx = [&](std::uint32_t& idx) {
			if (idx != kInvalidDescriptorIndex) {
				desc.FreePersistentDeferred(idx, def, a_retireFence);
				idx = kInvalidDescriptorIndex;
			}
		};
		freeIdx(a_chunk.posSrv);
		freeIdx(a_chunk.posUav);
		freeIdx(a_chunk.attrSrv);
		freeIdx(a_chunk.attrUav);
		freeIdx(a_chunk.idxSrv);
		freeIdx(a_chunk.idxUav);
		freeIdx(a_chunk.skinSrv);
		freeIdx(a_chunk.skinUav);
	}

	void SharedGeometryRing::ResetAllChunks(std::uint64_t a_retireFence) noexcept
	{
		for (auto& c : _chunks) {
			if (c) {
				ReleaseChunkDeferred(*c, a_retireFence);
			}
		}
		_chunks.clear();
		_staged.clear();
		_ringCursorTexels = 0;
	}

	std::uint64_t SharedGeometryRing::TotalPoolBytes() const noexcept
	{
		std::uint64_t total = _ringTex ? (static_cast<std::uint64_t>(kRingMaxTexels) * 16ull) : 0ull;
		for (const auto& c : _chunks) {
			if (c) {
				total += c->bytesAllocated;
			}
		}
		return total;
	}
}  // namespace cs::render::d3d12
