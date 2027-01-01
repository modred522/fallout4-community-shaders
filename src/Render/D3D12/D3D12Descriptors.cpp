#include "Render/D3D12/D3D12Descriptors.h"

#include <algorithm>

#include "Render/D3D12/D3D12DeferredRelease.h"

namespace cs::render::d3d12
{
	D3D12Descriptors::~D3D12Descriptors()
	{
		Shutdown(false);
	}

	HRESULT D3D12Descriptors::Initialize(ID3D12Device* a_device) noexcept
	{
		Shutdown(false);
		if (!a_device) {
			return E_INVALIDARG;
		}

		D3D12_DESCRIPTOR_HEAP_DESC cbvDesc{};
		cbvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		cbvDesc.NumDescriptors = kTotalCbvSrvUav;
		cbvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		HRESULT hr = a_device->CreateDescriptorHeap(&cbvDesc, IID_PPV_ARGS(_cbvSrvUavHeap.put()));
		if (FAILED(hr)) {
			Shutdown(false);
			return hr;
		}
		SetD3D12ObjectName(_cbvSrvUavHeap.get(), "D3D12/GlobalBindlessCbvSrvUavHeap");
		_cbvSrvUavStride = a_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		_cbvCpuStart = _cbvSrvUavHeap->GetCPUDescriptorHandleForHeapStart();
		_cbvGpuStart = _cbvSrvUavHeap->GetGPUDescriptorHandleForHeapStart();

		D3D12_DESCRIPTOR_HEAP_DESC sampDesc{};
		sampDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
		sampDesc.NumDescriptors = kSamplerCount;
		sampDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		hr = a_device->CreateDescriptorHeap(&sampDesc, IID_PPV_ARGS(_samplerHeap.put()));
		if (FAILED(hr)) {
			Shutdown(false);
			return hr;
		}
		SetD3D12ObjectName(_samplerHeap.get(), "D3D12/GlobalSamplerHeap");
		PopulateStandardSamplers(a_device);

		const UINT64 totalUploadBytes = static_cast<UINT64>(kUploadSliceBytes) * kFramesInFlight;
		const D3D12_HEAP_PROPERTIES uploadProps{
			.Type = D3D12_HEAP_TYPE_UPLOAD,
			.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
			.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
			.CreationNodeMask = 1,
			.VisibleNodeMask = 1
		};
		const D3D12_RESOURCE_DESC uploadDesc{
			.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
			.Alignment = 0,
			.Width = totalUploadBytes,
			.Height = 1,
			.DepthOrArraySize = 1,
			.MipLevels = 1,
			.Format = DXGI_FORMAT_UNKNOWN,
			.SampleDesc = { .Count = 1, .Quality = 0 },
			.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
			.Flags = D3D12_RESOURCE_FLAG_NONE
		};
		hr = a_device->CreateCommittedResource(
			&uploadProps,
			D3D12_HEAP_FLAG_NONE,
			&uploadDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ,
			nullptr,
			IID_PPV_ARGS(_uploadBuffer.put()));
		if (FAILED(hr)) {
			Shutdown(false);
			return hr;
		}
		SetD3D12ObjectName(_uploadBuffer.get(), "D3D12/GlobalUploadRing");

		void* mapped = nullptr;
		const D3D12_RANGE readRange{ 0, 0 };
		hr = _uploadBuffer->Map(0, &readRange, &mapped);
		if (FAILED(hr) || !mapped) {
			Shutdown(false);
			return FAILED(hr) ? hr : E_FAIL;
		}
		_uploadMapped = static_cast<std::uint8_t*>(mapped);
		_uploadGpuStart = _uploadBuffer->GetGPUVirtualAddress();

		{
			std::scoped_lock lock(_persistentMutex);
			_persistentHighWater = 0;
			_persistentFreeList.clear();
		}
		_transientCursor.fill(0);
		{
			std::scoped_lock uploadLock(_uploadMutex);
			_uploadCursor.fill(0);
		}
		return S_OK;
	}

	void D3D12Descriptors::PopulateStandardSamplers(ID3D12Device* a_device) noexcept
	{
		const UINT stride = a_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
		const auto base = _samplerHeap->GetCPUDescriptorHandleForHeapStart();

		auto write = [&](std::uint32_t a_slot, D3D12_FILTER a_filter, D3D12_TEXTURE_ADDRESS_MODE a_addr,
						 UINT a_aniso = 1, D3D12_COMPARISON_FUNC a_cmp = D3D12_COMPARISON_FUNC_NEVER) {
			D3D12_SAMPLER_DESC desc{};
			desc.Filter = a_filter;
			desc.AddressU = a_addr;
			desc.AddressV = a_addr;
			desc.AddressW = a_addr;
			desc.MipLODBias = 0.0f;
			desc.MaxAnisotropy = a_aniso;
			desc.ComparisonFunc = a_cmp;
			desc.MinLOD = 0.0f;
			desc.MaxLOD = D3D12_FLOAT32_MAX;
			const D3D12_CPU_DESCRIPTOR_HANDLE dst{ base.ptr + static_cast<SIZE_T>(a_slot) * stride };
			a_device->CreateSampler(&desc, dst);
		};

		write(kPointClamp, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
		write(kLinearClamp, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
		write(kPointWrap, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_WRAP);
		write(kLinearWrap, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_WRAP);
		write(kAnisoWrap, D3D12_FILTER_ANISOTROPIC, D3D12_TEXTURE_ADDRESS_MODE_WRAP, 16);
		write(kAnisoClamp, D3D12_FILTER_ANISOTROPIC, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 16);
		write(kLinearMirror, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_MIRROR);
		write(kComparisonLessEqual, D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT,
			D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 1, D3D12_COMPARISON_FUNC_LESS_EQUAL);
	}

	void D3D12Descriptors::Shutdown(bool a_abandonOnFault) noexcept
	{
		if (a_abandonOnFault) {
			_uploadMapped = nullptr;
			_uploadGpuStart = 0;
			(void)_uploadBuffer.detach();
			(void)_samplerHeap.detach();
			(void)_cbvSrvUavHeap.detach();
		} else {
			if (_uploadBuffer && _uploadMapped) {
				_uploadBuffer->Unmap(0, nullptr);
			}
			_uploadMapped = nullptr;
			_uploadGpuStart = 0;
			_uploadBuffer = nullptr;
			_samplerHeap = nullptr;
			_cbvSrvUavHeap = nullptr;
		}
		_cbvCpuStart = {};
		_cbvGpuStart = {};
		_cbvSrvUavStride = 0;
		{
			std::scoped_lock lock(_persistentMutex);
			_persistentHighWater = 0;
			_persistentFreeList.clear();
		}
		_transientCursor.fill(0);
		{
			std::scoped_lock uploadLock(_uploadMutex);
			_uploadCursor.fill(0);
		}
	}

	void D3D12Descriptors::BeginFrameSlot(std::uint32_t a_frameSlot) noexcept
	{
		if (a_frameSlot < kFramesInFlight) {
			_transientCursor[a_frameSlot] = 0;
			std::scoped_lock uploadLock(_uploadMutex);
			_uploadCursor[a_frameSlot] = 0;
		}
	}

	void D3D12Descriptors::BindGlobalHeaps(ID3D12GraphicsCommandList* a_list) const noexcept
	{
		if (!a_list || !_cbvSrvUavHeap || !_samplerHeap) {
			return;
		}
		ID3D12DescriptorHeap* heaps[2]{ _cbvSrvUavHeap.get(), _samplerHeap.get() };
		a_list->SetDescriptorHeaps(2, heaps);
	}

	D3D12_CPU_DESCRIPTOR_HANDLE D3D12Descriptors::CpuHandle(std::uint32_t a_index) const noexcept
	{
		return { _cbvCpuStart.ptr + static_cast<SIZE_T>(a_index) * _cbvSrvUavStride };
	}

	D3D12_GPU_DESCRIPTOR_HANDLE D3D12Descriptors::GpuHandle(std::uint32_t a_index) const noexcept
	{
		return { _cbvGpuStart.ptr + static_cast<UINT64>(a_index) * _cbvSrvUavStride };
	}

	DescriptorAllocation D3D12Descriptors::AllocatePersistent() noexcept
	{
		if (!_cbvSrvUavHeap) {
			return {};
		}
		std::scoped_lock lock(_persistentMutex);
		std::uint32_t idx = kInvalidDescriptorIndex;
		if (!_persistentFreeList.empty()) {
			idx = _persistentFreeList.back();
			_persistentFreeList.pop_back();
		} else if (_persistentHighWater < kPersistentCapacity) {
			idx = _persistentHighWater++;
		} else {
			return {};
		}
		return {
			.index = idx,
			.cpu = CpuHandle(idx),
			.gpu = GpuHandle(idx)
		};
	}

	void D3D12Descriptors::FreePersistent(std::uint32_t a_index) noexcept
	{
		if (a_index >= kPersistentCapacity) {
			return;
		}
		std::scoped_lock lock(_persistentMutex);
		try {
			_persistentFreeList.push_back(a_index);
		} catch (...) {
		}
	}

	void D3D12Descriptors::FreePersistentDeferred(
		std::uint32_t a_index, D3D12DeferredReleaseQueue& a_deferred, std::uint64_t a_retireFence)
	{
		if (a_index >= kPersistentCapacity) {
			return;
		}
		a_deferred.EnqueueCallback([this, a_index]() noexcept {
			FreePersistent(a_index);
		},
			a_retireFence);
	}

	DescriptorAllocation D3D12Descriptors::AllocateTransient(
		std::uint32_t a_frameSlot, std::uint32_t a_count) noexcept
	{
		if (!_cbvSrvUavHeap || a_frameSlot >= kFramesInFlight || a_count == 0) {
			return {};
		}
		auto& cursor = _transientCursor[a_frameSlot];
		if (cursor + a_count > kTransientPerFrame) {
			return {};
		}
		const std::uint32_t idx = kPersistentCapacity + a_frameSlot * kTransientPerFrame + cursor;
		cursor += a_count;
		return {
			.index = idx,
			.cpu = CpuHandle(idx),
			.gpu = GpuHandle(idx)
		};
	}

	UploadAllocation D3D12Descriptors::AllocateUpload(
		std::uint32_t a_frameSlot, std::uint32_t a_bytes, std::uint32_t a_alignment) noexcept
	{
		if (!_uploadMapped || a_frameSlot >= kFramesInFlight || a_bytes == 0 || a_bytes > kUploadSliceBytes) {
			return {};
		}
		const std::uint32_t align = (std::max)(a_alignment, 16u);
		std::scoped_lock lock(_uploadMutex);
		const std::uint32_t sliceOffset = (_uploadCursor[a_frameSlot] + align - 1u) & ~(align - 1u);
		if (sliceOffset + a_bytes > kUploadSliceBytes) {
			return {};
		}
		_uploadCursor[a_frameSlot] = sliceOffset + a_bytes;
		const std::uint32_t totalOffset = a_frameSlot * kUploadSliceBytes + sliceOffset;
		return {
			.cpuPtr = _uploadMapped + totalOffset,
			.gpuAddress = _uploadGpuStart + totalOffset,
			.sizeBytes = a_bytes
		};
	}

	std::uint32_t D3D12Descriptors::PersistentUsedCount() const noexcept
	{
		std::scoped_lock lock(_persistentMutex);
		return _persistentHighWater - static_cast<std::uint32_t>(_persistentFreeList.size());
	}
}  // namespace cs::render::d3d12
