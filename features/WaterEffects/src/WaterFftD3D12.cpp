// SPDX-License-Identifier: GPL-3.0-only
#include "WaterFftD3D12.h"

#include "Log.h"
#include "Render/D3D12/D3D12Backend.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <vector>

namespace cs::features::water_effects
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.watereffects.d3d12");

		// Mirrors WaterFftFrameCB in features/WaterEffects/Shaders/FO4/DX12/WaterFftCommon.hlsli.
		struct alignas(16) WaterFftFrameCB
		{
			float windAndTime[4]{};
			float domainLengthsAndChop[4]{};
			float cascadeKMinAndDepth[4]{};
			float cascadeKMaxAndNormalStrength[4]{};
			float foamParams[4]{};
			std::uint32_t srvIndices[4]{};
			std::uint32_t uavIndices[4]{};
			std::uint32_t extraIndices[4]{};
			std::uint32_t foamIndices[4]{};
		};
		static_assert(sizeof(WaterFftFrameCB) == 144);

		D3D12_RESOURCE_BARRIER MakeSubresourceTransition(
			ID3D12Resource* a_res,
			UINT a_subresource,
			D3D12_RESOURCE_STATES a_before,
			D3D12_RESOURCE_STATES a_after) noexcept
		{
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition.pResource = a_res;
			b.Transition.Subresource = a_subresource;
			b.Transition.StateBefore = a_before;
			b.Transition.StateAfter = a_after;
			return b;
		}

		std::uint64_t CalcTexBytes(std::uint32_t a_w, std::uint32_t a_h, std::uint32_t a_mips, std::uint32_t a_slices, std::uint32_t a_bpp) noexcept
		{
			std::uint64_t total = 0;
			for (std::uint32_t m = 0; m < a_mips; ++m) {
				const std::uint64_t mw = (std::max)(1u, a_w >> m);
				const std::uint64_t mh = (std::max)(1u, a_h >> m);
				total += mw * mh * a_bpp * a_slices;
			}
			return total;
		}
	}  // namespace

	void WaterFftD3D12::InternalTex::Retire(
		render::d3d12::D3D12DeferredReleaseQueue& a_deferred,
		render::d3d12::D3D12Descriptors& a_desc,
		std::uint64_t a_fence) noexcept
	{
		if (srvIndex != render::d3d12::kInvalidDescriptorIndex) {
			a_desc.FreePersistentDeferred(srvIndex, a_deferred, a_fence);
			srvIndex = render::d3d12::kInvalidDescriptorIndex;
		}
		if (uavIndex != render::d3d12::kInvalidDescriptorIndex) {
			a_desc.FreePersistentDeferred(uavIndex, a_deferred, a_fence);
			uavIndex = render::d3d12::kInvalidDescriptorIndex;
		}
		if (resource) {
			a_deferred.EnqueueObject(std::move(resource), a_fence);
		}
		state = D3D12_RESOURCE_STATE_COMMON;
		byteSize = 0;
	}

	void WaterFftD3D12::SharedMip2D::Retire(
		render::d3d12::D3D12DeferredReleaseQueue& a_deferred,
		render::d3d12::D3D12Descriptors& a_desc,
		std::uint64_t a_fence,
		bool a_canDefer) noexcept
	{
		for (auto& u : mipUavs) {
			if (u != render::d3d12::kInvalidDescriptorIndex) {
				if (a_canDefer) {
					a_desc.FreePersistentDeferred(u, a_deferred, a_fence);
				}
				u = render::d3d12::kInvalidDescriptorIndex;
			}
		}
		if (channel) {
			if (a_canDefer) {
				channel->RetireDeferred(a_deferred, &a_desc, a_fence);
			} else {
				channel->AbandonOnFault();
			}
			channel.reset();
		}
		byteSize = 0;
	}

	bool WaterFftD3D12::IsSupported() noexcept
	{
		auto& backend = render::D3D12Backend::Get();
		return backend.IsReady() && !backend.IsFaulted() &&
		       backend.Capabilities().HasSm66Compute() &&
		       backend.ShaderPipeline().HasBindlessRootSignature();
	}

	bool WaterFftD3D12::EnsurePipelines(bool a_preferRuntimeDxc, std::string* a_error) noexcept
	{
		if (_pipelinesReady && !a_preferRuntimeDxc)
			return true;
		if (_pipelinesFailed && !a_preferRuntimeDxc)
			return false;
		if (!IsSupported())
			return false;

		auto& backend = render::D3D12Backend::Get();
		auto& pipe = backend.ShaderPipeline();

		auto* simPso = pipe.LoadComputePSO("WaterFftSimCS", a_preferRuntimeDxc);
		auto* bflyPso = pipe.LoadComputePSO("WaterFftButterflyCS", a_preferRuntimeDxc);
		if (!simPso || !bflyPso) {
			_pipelinesFailed = true;
			if (a_error)
				*a_error = "Failed to load WaterFftSimCS / WaterFftButterflyCS SM6.6 PSOs";
			L->warn("WaterFftD3D12: SM6.6 FFT shaders unavailable; falling back to D3D11 FFT.");
			return false;
		}

		if (!_submissionsReady) {
			_queueType = backend.GetAsyncComputeQueue() ?
			                 render::d3d12::QueueType::kAsyncCompute :
			                 render::d3d12::QueueType::kDirect;
			try {
				backend.CreateSubmissions(_submissions, "WaterFftAsync", _queueType);
				_submissionsReady = true;
			} catch (...) {
				_pipelinesFailed = true;
				return false;
			}
		}

		_simPso = simPso;
		_butterflyPso = bflyPso;
		_pipelinesReady = true;
		_pipelinesFailed = false;
		return true;
	}

	bool WaterFftD3D12::ReloadShaders(std::string* a_error) noexcept
	{
		if (!IsSupported())
			return false;
		_pipelinesFailed = false;
		return EnsurePipelines(/*a_preferRuntimeDxc=*/true, a_error);
	}

	bool WaterFftD3D12::CreateInternalArray(DXGI_FORMAT a_format, std::string_view a_name, InternalTex& a_out) noexcept
	{
		auto& backend = render::D3D12Backend::Get();
		auto* dev = backend.GetD3D12Device();
		if (!dev)
			return false;

		const D3D12_HEAP_PROPERTIES defaultHeap{ .Type = D3D12_HEAP_TYPE_DEFAULT, .CreationNodeMask = 1, .VisibleNodeMask = 1 };
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		desc.Width = kResolution;
		desc.Height = kResolution;
		desc.DepthOrArraySize = static_cast<UINT16>(kCascades);
		desc.MipLevels = 1;
		desc.Format = a_format;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

		winrt::com_ptr<ID3D12Resource> res;
		if (FAILED(dev->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(res.put()))))
			return false;
		render::d3d12::SetD3D12ObjectName(res.get(), a_name);

		const auto srvAlloc = backend.Descriptors().AllocatePersistent();
		const auto uavAlloc = backend.Descriptors().AllocatePersistent();
		if (!srvAlloc.Valid() || !uavAlloc.Valid()) {
			if (srvAlloc.Valid())
				backend.Descriptors().FreePersistent(srvAlloc.index);
			if (uavAlloc.Valid())
				backend.Descriptors().FreePersistent(uavAlloc.index);
			return false;
		}

		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = a_format;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2DArray.MostDetailedMip = 0;
		srvDesc.Texture2DArray.MipLevels = 1;
		srvDesc.Texture2DArray.FirstArraySlice = 0;
		srvDesc.Texture2DArray.ArraySize = kCascades;
		dev->CreateShaderResourceView(res.get(), &srvDesc, srvAlloc.cpu);

		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = a_format;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
		uavDesc.Texture2DArray.MipSlice = 0;
		uavDesc.Texture2DArray.FirstArraySlice = 0;
		uavDesc.Texture2DArray.ArraySize = kCascades;
		dev->CreateUnorderedAccessView(res.get(), nullptr, &uavDesc, uavAlloc.cpu);

		a_out.resource = std::move(res);
		a_out.srvIndex = srvAlloc.index;
		a_out.uavIndex = uavAlloc.index;
		a_out.state = D3D12_RESOURCE_STATE_COMMON;
		a_out.byteSize = CalcTexBytes(kResolution, kResolution, 1u, kCascades, a_format == DXGI_FORMAT_R16G16_FLOAT ? 4u : 8u);
		return true;
	}

	bool WaterFftD3D12::CreateSharedMip2D(DXGI_FORMAT a_format, std::string_view a_name, SharedMip2D& a_out) noexcept
	{
		auto& backend = render::D3D12Backend::Get();
		auto* dev = backend.GetD3D12Device();
		if (!dev)
			return false;

		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = kResolution;
		desc.Height = kResolution;
		desc.MipLevels = kMipCount;
		desc.ArraySize = 1;  // D3D11 SHARED_NTHANDLE strictly requires ArraySize == 1
		desc.Format = a_format;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		a_out.channel = backend.CreateSharedChannelTexture(
			desc, a_name, render::d3d12::SharedOrigin::kD3D11, /*a_allocateBindlessDescriptors=*/true);
		if (!a_out.channel || !a_out.channel->resource12 || !a_out.channel->texture11 ||
			a_out.channel->srvIndex12 == render::d3d12::kInvalidDescriptorIndex) {
			a_out.channel.reset();
			return false;
		}

		for (std::uint32_t m = 0; m < kMipCount; ++m) {
			const auto uavAlloc = backend.Descriptors().AllocatePersistent();
			if (!uavAlloc.Valid()) {
				return false;
			}
			D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = a_format;
			uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			uavDesc.Texture2D.MipSlice = m;
			dev->CreateUnorderedAccessView(a_out.channel->resource12.get(), nullptr, &uavDesc, uavAlloc.cpu);
			a_out.mipUavs[m] = uavAlloc.index;
		}
		a_out.byteSize = CalcTexBytes(kResolution, kResolution, kMipCount, 1u, a_format == DXGI_FORMAT_R16G16_FLOAT ? 4u : 8u);
		return true;
	}

	bool WaterFftD3D12::EnsureResources() noexcept
	{
		if (_resourcesReady)
			return true;
		if (!EnsurePipelines())
			return false;

		if (!CreateInternalArray(DXGI_FORMAT_R16G16B16A16_FLOAT, "WaterFft12/H0", _h0) ||
			!CreateInternalArray(DXGI_FORMAT_R16G16B16A16_FLOAT, "WaterFft12/Spec", _spec) ||
			!CreateInternalArray(DXGI_FORMAT_R16G16B16A16_FLOAT, "WaterFft12/Ping", _ping)) {
			ReleaseAll();
			return false;
		}

		std::uint64_t totalBytes = _h0.byteSize + _spec.byteSize + _ping.byteSize;
		for (std::uint32_t i = 0; i < kRingSlots; ++i) {
			for (std::uint32_t s = 0; s < kCascades; ++s) {
				if (!CreateSharedMip2D(DXGI_FORMAT_R16G16B16A16_FLOAT, std::format("WaterFft12/Disp[{}].s{}", i, s), _slots[i].disp[s]) ||
					!CreateSharedMip2D(DXGI_FORMAT_R16G16B16A16_FLOAT, std::format("WaterFft12/Deriv[{}].s{}", i, s), _slots[i].deriv[s])) {
					ReleaseAll();
					return false;
				}
				totalBytes += _slots[i].disp[s].byteSize + _slots[i].deriv[s].byteSize;
			}
			if (!CreateSharedMip2D(DXGI_FORMAT_R16G16_FLOAT, std::format("WaterFft12/Foam[{}].s0", i), _slots[i].foam0)) {
				ReleaseAll();
				return false;
			}
			totalBytes += _slots[i].foam0.byteSize;
		}

		_vramBytes = totalBytes;
		_h0Initialized = false;
		_foamInitialized = false;
		_outputRingCursor = 0;
		_lastFoamSlot = 0;
		_pendingFence12To11 = 0;
		_resourcesReady = true;
		L->info("WaterFftD3D12: initialized 512x512x2 SM6.6 FP16-LDS AsyncCompute FFT ({:.1f} MiB, queue={}).",
			GetVramMiB(), _queueType == render::d3d12::QueueType::kAsyncCompute ? "AsyncCompute" : "Direct");
		return true;
	}

	void WaterFftD3D12::ReleaseAll() noexcept
	{
		_pendingFence12To11 = 0;
		_resourcesReady = false;
		_h0Initialized = false;
		_foamInitialized = false;

		auto& backend = render::D3D12Backend::Get();
		const bool canDefer = backend.IsReady() && !backend.IsFaulted();
		// Drain our own AsyncComputeQueue work (~0.09 ms) before retiring resources on DirectQueue's deferred queue,
		// ensuring AsyncCompute never touches freed descriptors/textures/allocators.
		if (canDefer && _lastSubmittedInternalFence != 0) {
			(void)backend.Queues().WaitInternalBounded(
				_lastSubmittedInternalFence, render::d3d12::kDefaultGpuWaitTimeoutMs, _queueType);
		}
		_lastSubmittedInternalFence = 0;
		const std::uint64_t fence = canDefer ? backend.NextRetireFenceValue() : 0ull;

		auto retireInternal = [&](InternalTex& t) {
			if (canDefer) {
				t.Retire(backend.DeferredRelease(), backend.Descriptors(), fence);
			} else {
				(void)t.resource.detach();
				t.srvIndex = render::d3d12::kInvalidDescriptorIndex;
				t.uavIndex = render::d3d12::kInvalidDescriptorIndex;
				t.state = D3D12_RESOURCE_STATE_COMMON;
				t.byteSize = 0;
			}
		};
		retireInternal(_h0);
		retireInternal(_spec);
		retireInternal(_ping);

		for (auto& sl : _slots) {
			for (std::uint32_t s = 0; s < kCascades; ++s) {
				sl.disp[s].Retire(backend.DeferredRelease(), backend.Descriptors(), fence, canDefer);
				sl.deriv[s].Retire(backend.DeferredRelease(), backend.Descriptors(), fence, canDefer);
			}
			sl.foam0.Retire(backend.DeferredRelease(), backend.Descriptors(), fence, canDefer);
		}

		for (auto& rec : _submissions) {
			if (canDefer) {
				backend.GetGpuTimer().ReleaseRecord(rec.timing);
				if (rec.commandList)
					backend.DeferredRelease().EnqueueObject(std::move(rec.commandList), fence);
				if (rec.commandList4)
					backend.DeferredRelease().EnqueueObject(std::move(rec.commandList4), fence);
				if (rec.allocator)
					backend.DeferredRelease().EnqueueObject(std::move(rec.allocator), fence);
			} else {
				(void)rec.commandList.detach();
				(void)rec.commandList4.detach();
				(void)rec.allocator.detach();
				rec.timing.Discard();
			}
		}
		_submissionsReady = false;
		_pipelinesReady = false;
		_pipelinesFailed = false;
		_vramBytes = 0;
	}

	bool WaterFftD3D12::DispatchAsync(
		const WaterWaveCBData& a_cbData,
		bool a_spectrumDirty,
		bool a_enableFoam,
		bool a_clearFoam) noexcept
	{
		if (!IsSupported() || !EnsureResources())
			return false;

		auto& backend = render::D3D12Backend::Get();
		render::d3d12::SubmissionRecord* sub = nullptr;
		if (FAILED(backend.AcquireSubmission(_submissions, _submissionCursor, sub)) || !sub)
			return false;

		const std::uint32_t slot = _outputRingCursor % kRingSlots;
		_outputRingCursor = (_outputRingCursor + 1u) % kRingSlots;

		const std::uint32_t prevFoamSlot = _lastFoamSlot;
		const std::uint32_t curFoamSlot = slot;
		const bool clearFoam = a_clearFoam || !_foamInitialized || (curFoamSlot == prevFoamSlot);
		const bool runInit = a_spectrumDirty || !_h0Initialized;

		auto& outSlot = _slots[slot];
		auto& foamPrev = _slots[prevFoamSlot].foam0;

		auto cbUpload = backend.Descriptors().AllocateUpload(slot, sizeof(WaterFftFrameCB), 256);
		if (!cbUpload.Valid())
			return false;

		WaterFftFrameCB cb{};
		std::memcpy(cb.windAndTime, a_cbData.windAndTime, sizeof(cb.windAndTime));
		std::memcpy(cb.domainLengthsAndChop, a_cbData.domainLengthsAndChop, sizeof(cb.domainLengthsAndChop));
		std::memcpy(cb.cascadeKMinAndDepth, a_cbData.cascadeKMinAndDepth, sizeof(cb.cascadeKMinAndDepth));
		std::memcpy(cb.cascadeKMaxAndNormalStrength, a_cbData.cascadeKMaxAndNormalStrength, sizeof(cb.cascadeKMaxAndNormalStrength));
		std::memcpy(cb.foamParams, a_cbData.foamParams, sizeof(cb.foamParams));
		cb.srvIndices[0] = _h0.srvIndex;
		cb.srvIndices[1] = _spec.srvIndex;
		cb.srvIndices[2] = _ping.srvIndex;
		cb.srvIndices[3] = outSlot.disp[0].channel->srvIndex12;
		cb.uavIndices[0] = _h0.uavIndex;
		cb.uavIndices[1] = _spec.uavIndex;
		cb.uavIndices[2] = _ping.uavIndex;
		cb.uavIndices[3] = outSlot.disp[0].mipUavs[0];
		cb.extraIndices[0] = outSlot.disp[1].mipUavs[0];
		cb.extraIndices[1] = outSlot.deriv[0].mipUavs[0];
		cb.extraIndices[2] = outSlot.deriv[1].mipUavs[0];
		cb.extraIndices[3] = clearFoam ? 1u : 0u;
		cb.foamIndices[0] = foamPrev.channel->srvIndex12;
		cb.foamIndices[1] = outSlot.foam0.mipUavs[0];
		std::memcpy(cbUpload.cpuPtr, &cb, sizeof(cb));

		// ZERO JoinD3D11 flush: AsyncCompute FFT reads only CPU CB + internal D3D12 buffers!
		if (FAILED(sub->allocator->Reset()) || FAILED(sub->commandList->Reset(sub->allocator.get(), _simPso)))
			return false;

		auto* list = sub->commandList.get();
		auto& timer = backend.GetGpuTimer();
		timer.Begin(sub->timing);
		timer.BeginScope(list, sub->timing, "D3D12::Async/WaterFFT");

		backend.Descriptors().BindGlobalHeaps(list);
		list->SetComputeRootSignature(backend.ShaderPipeline().BindlessComputeRootSignature());
		list->SetComputeRootConstantBufferView(render::d3d12::D3D12ShaderPipeline::kFrameCbv, cbUpload.gpuAddress);

		std::vector<D3D12_RESOURCE_BARRIER> barriers;
		barriers.reserve(32);

		auto transitionInternal = [&](InternalTex& t, D3D12_RESOURCE_STATES target) {
			if (t.state != target) {
				barriers.push_back(MakeSubresourceTransition(
					t.resource.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, t.state, target));
				t.state = target;
			}
		};
		auto flushBarriers = [&]() {
			if (!barriers.empty()) {
				list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
				barriers.clear();
			}
		};

		// 0. InitSpectrum (only on wind change / first frame)
		if (runInit) {
			transitionInternal(_h0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			flushBarriers();
			const std::uint32_t rc[4]{ 0u, 0u, 0u, 0u };
			list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, rc, 0);
			list->Dispatch(kResolution / 8u, kResolution / 8u, kCascades);
			_h0Initialized = true;
		}

		// 1. UpdateSpectrum (H0 -> Spec)
		transitionInternal(_h0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		transitionInternal(_spec, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		flushBarriers();
		{
			const std::uint32_t rc[4]{ 1u, 0u, 0u, 0u };
			list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, rc, 0);
			list->Dispatch(kResolution / 8u, kResolution / 8u, kCascades);
		}

		// 2. Horizontal 512-pt IFFT (FP16 8 KB LDS: Spec -> Ping)
		transitionInternal(_spec, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		transitionInternal(_ping, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		flushBarriers();
		list->SetPipelineState(_butterflyPso);
		{
			const std::uint32_t rc[4]{ 0u, 0u, 0u, 0u };
			list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, rc, 0);
			list->Dispatch(1u, kResolution, kCascades);
		}

		// 3. Vertical 512-pt IFFT (FP16 8 KB LDS: Ping -> Spec)
		transitionInternal(_ping, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		transitionInternal(_spec, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		flushBarriers();
		{
			const std::uint32_t rc[4]{ 1u, 0u, 0u, 0u };
			list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, rc, 0);
			list->Dispatch(kResolution, 1u, kCascades);
		}

		// 4. Assemble (Spec -> disp[0..1] mip 0 + deriv[0..1] mip 0)
		transitionInternal(_spec, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		for (std::uint32_t s = 0; s < kCascades; ++s) {
			barriers.push_back(MakeSubresourceTransition(outSlot.disp[s].channel->resource12.get(), 0u, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
			barriers.push_back(MakeSubresourceTransition(outSlot.deriv[s].channel->resource12.get(), 0u, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
		}
		flushBarriers();
		list->SetPipelineState(_simPso);
		{
			const std::uint32_t rc[4]{ 2u, 0u, 0u, 0u };
			list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, rc, 0);
			list->Dispatch(kResolution / 8u, kResolution / 8u, kCascades);
		}

		// 5. Optional persistent whitecap foam update (Slice 0 only)
		for (std::uint32_t s = 0; s < kCascades; ++s) {
			barriers.push_back(MakeSubresourceTransition(outSlot.disp[s].channel->resource12.get(), 0u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
			barriers.push_back(MakeSubresourceTransition(outSlot.deriv[s].channel->resource12.get(), 0u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
		}
		if (a_enableFoam) {
			if (!clearFoam) {
				barriers.push_back(MakeSubresourceTransition(foamPrev.channel->resource12.get(), 0u, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
			}
			barriers.push_back(MakeSubresourceTransition(outSlot.foam0.channel->resource12.get(), 0u, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
			flushBarriers();
			const std::uint32_t rc[4]{ 3u, 0u, 0u, 0u };
			list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, rc, 0);
			list->Dispatch(kResolution / 8u, kResolution / 8u, 1u);

			if (!clearFoam) {
				barriers.push_back(MakeSubresourceTransition(foamPrev.channel->resource12.get(), 0u, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON));
			}
			barriers.push_back(MakeSubresourceTransition(outSlot.foam0.channel->resource12.get(), 0u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
			_lastFoamSlot = curFoamSlot;
			_foamInitialized = true;
		} else {
			_foamInitialized = false;
		}
		flushBarriers();

		// 6. Full 10-level box mip pyramid on AsyncCompute (zero D3D11::GenerateMips overhead!)
		for (std::uint32_t m = 1u; m < kMipCount; ++m) {
			const std::uint32_t dstDim = (std::max)(1u, kResolution >> m);
			const std::uint32_t gxy = (dstDim + 7u) / 8u;
			const std::uint32_t packed = ((m - 1u) << 16u) | dstDim;

			for (std::uint32_t s = 0; s < kCascades; ++s) {
				barriers.push_back(MakeSubresourceTransition(outSlot.disp[s].channel->resource12.get(), m, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
				barriers.push_back(MakeSubresourceTransition(outSlot.deriv[s].channel->resource12.get(), m, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
			}
			if (a_enableFoam) {
				barriers.push_back(MakeSubresourceTransition(outSlot.foam0.channel->resource12.get(), m, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
			}
			flushBarriers();

			for (std::uint32_t s = 0; s < kCascades; ++s) {
				const std::uint32_t rcDisp[4]{ 4u, outSlot.disp[s].channel->srvIndex12, outSlot.disp[s].mipUavs[m], packed };
				list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, rcDisp, 0);
				list->Dispatch(gxy, gxy, 1u);

				const std::uint32_t rcDeriv[4]{ 4u, outSlot.deriv[s].channel->srvIndex12, outSlot.deriv[s].mipUavs[m], packed };
				list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, rcDeriv, 0);
				list->Dispatch(gxy, gxy, 1u);
			}
			if (a_enableFoam) {
				const std::uint32_t rcFoam[4]{ 5u, outSlot.foam0.channel->srvIndex12, outSlot.foam0.mipUavs[m], packed };
				list->SetComputeRoot32BitConstants(render::d3d12::D3D12ShaderPipeline::kRootConstants, 4, rcFoam, 0);
				list->Dispatch(gxy, gxy, 1u);
			}

			if (m + 1u < kMipCount) {
				for (std::uint32_t s = 0; s < kCascades; ++s) {
					barriers.push_back(MakeSubresourceTransition(outSlot.disp[s].channel->resource12.get(), m, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
					barriers.push_back(MakeSubresourceTransition(outSlot.deriv[s].channel->resource12.get(), m, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
				}
				if (a_enableFoam) {
					barriers.push_back(MakeSubresourceTransition(outSlot.foam0.channel->resource12.get(), m, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
				}
				flushBarriers();
			}
		}

		// 7. Return ALL subresources of shared outputs cleanly to COMMON before D3D11 handoff.
		for (std::uint32_t m = 0u; m < kMipCount; ++m) {
			const auto before = (m + 1u == kMipCount) ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			for (std::uint32_t s = 0; s < kCascades; ++s) {
				barriers.push_back(MakeSubresourceTransition(outSlot.disp[s].channel->resource12.get(), m, before, D3D12_RESOURCE_STATE_COMMON));
				barriers.push_back(MakeSubresourceTransition(outSlot.deriv[s].channel->resource12.get(), m, before, D3D12_RESOURCE_STATE_COMMON));
			}
			if (a_enableFoam) {
				barriers.push_back(MakeSubresourceTransition(outSlot.foam0.channel->resource12.get(), m, before, D3D12_RESOURCE_STATE_COMMON));
			}
		}
		flushBarriers();

		timer.EndScope(list, sub->timing, "D3D12::Async/WaterFFT");
		timer.Resolve(list, sub->timing);
		if (FAILED(list->Close()))
			return false;

		ID3D12CommandQueue* queue = backend.Queues().Queue(_queueType);
		if (!queue)
			return false;
		ID3D12CommandList* lists[]{ list };
		queue->ExecuteCommandLists(1, lists);

		std::uint64_t internalFence = 0;
		std::uint64_t fence12To11 = 0;
		if (FAILED(backend.TrySignalQueue12To11(fence12To11, &internalFence, _queueType)))
			return false;
		sub->completionInternalFence = internalFence;
		_lastSubmittedInternalFence = internalFence;
		timer.Commit(sub->timing);
		_pendingSlot = slot;
		_pendingHasFoam = a_enableFoam;
		_pendingFence12To11 = fence12To11;
		return true;
	}

	void WaterFftD3D12::PublishToD3D11(
		ID3D11DeviceContext* a_context,
		ID3D11Texture2D* a_dstDispArray,
		ID3D11Texture2D* a_dstDerivArray,
		ID3D11Texture2D* a_dstFoamArray) noexcept
	{
		if (_pendingFence12To11 == 0 || !_resourcesReady)
			return;
		auto& backend = render::D3D12Backend::Get();
		if (backend.IsReady() && !backend.IsFaulted()) {
			(void)backend.D3D11WaitsForQueue(_pendingFence12To11, _queueType);
		}
		_pendingFence12To11 = 0;

		if (!a_context)
			return;
		const auto& src = _slots[_pendingSlot];
		if (a_dstDispArray) {
			for (std::uint32_t s = 0; s < kCascades; ++s) {
				if (auto* stex = src.disp[s].channel ? src.disp[s].channel->texture11.get() : nullptr) {
					for (std::uint32_t m = 0; m < kMipCount; ++m) {
						a_context->CopySubresourceRegion(
							a_dstDispArray, D3D11CalcSubresource(m, s, kMipCount), 0u, 0u, 0u, stex, m, nullptr);
					}
				}
			}
		}
		if (a_dstDerivArray) {
			for (std::uint32_t s = 0; s < kCascades; ++s) {
				if (auto* stex = src.deriv[s].channel ? src.deriv[s].channel->texture11.get() : nullptr) {
					for (std::uint32_t m = 0; m < kMipCount; ++m) {
						a_context->CopySubresourceRegion(
							a_dstDerivArray, D3D11CalcSubresource(m, s, kMipCount), 0u, 0u, 0u, stex, m, nullptr);
					}
				}
			}
		}
		if (_pendingHasFoam && a_dstFoamArray) {
			if (auto* stex = src.foam0.channel ? src.foam0.channel->texture11.get() : nullptr) {
				for (std::uint32_t m = 0; m < kMipCount; ++m) {
					a_context->CopySubresourceRegion(
						a_dstFoamArray, D3D11CalcSubresource(m, 0u, kMipCount), 0u, 0u, 0u, stex, m, nullptr);
				}
			}
		}
	}
}  // namespace cs::features::water_effects
