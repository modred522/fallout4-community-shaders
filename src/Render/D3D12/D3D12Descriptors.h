#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <vector>

#include <d3d12.h>
#include <winrt/base.h>

#include "Render/D3D12/D3D12Capabilities.h"

namespace cs::render::d3d12
{
	class D3D12DeferredReleaseQueue;

	struct DescriptorAllocation
	{
		std::uint32_t index = kInvalidDescriptorIndex;
		D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
		D3D12_GPU_DESCRIPTOR_HANDLE gpu{};

		[[nodiscard]] bool Valid() const noexcept { return index != kInvalidDescriptorIndex; }
	};

	struct UploadAllocation
	{
		void* cpuPtr = nullptr;
		D3D12_GPU_VIRTUAL_ADDRESS gpuAddress = 0;
		std::uint32_t sizeBytes = 0;

		[[nodiscard]] bool Valid() const noexcept { return cpuPtr != nullptr && gpuAddress != 0; }
	};

	// Unified GPU-visible Bindless CBV_SRV_UAV heap (persistent + 3-frame transient ring),
	// standard GPU-visible Sampler heap, and 3-frame permanently-mapped UploadRing.
	class D3D12Descriptors
	{
	public:
		static constexpr std::uint32_t kPersistentCapacity = 8192;
		static constexpr std::uint32_t kTransientPerFrame = 2048;
		static constexpr std::uint32_t kTotalCbvSrvUav = kPersistentCapacity + kTransientPerFrame * kFramesInFlight;
		static constexpr std::uint32_t kSamplerCount = 8;
		static constexpr std::uint32_t kUploadSliceBytes = 4u * 1024u * 1024u;  // 4 MiB / frame-in-flight (12 MiB total)

		enum StandardSampler : std::uint32_t
		{
			kPointClamp = 0,
			kLinearClamp = 1,
			kPointWrap = 2,
			kLinearWrap = 3,
			kAnisoWrap = 4,
			kAnisoClamp = 5,
			kLinearMirror = 6,
			kComparisonLessEqual = 7
		};

		D3D12Descriptors() = default;
		~D3D12Descriptors();

		D3D12Descriptors(const D3D12Descriptors&) = delete;
		D3D12Descriptors& operator=(const D3D12Descriptors&) = delete;

		[[nodiscard]] HRESULT Initialize(ID3D12Device* a_device) noexcept;
		void Shutdown(bool a_abandonOnFault = false) noexcept;

		[[nodiscard]] bool IsReady() const noexcept { return _cbvSrvUavHeap != nullptr && _samplerHeap != nullptr && _uploadBuffer != nullptr; }

		// Resets transient descriptors and upload bump cursor for the completed frame slot.
		void BeginFrameSlot(std::uint32_t a_frameSlot) noexcept;

		// Binds the global Bindless CBV_SRV_UAV + Sampler heaps onto a command list.
		void BindGlobalHeaps(ID3D12GraphicsCommandList* a_list) const noexcept;

		// Persistent bindless slots (recycled via FreePersistent / FreePersistentDeferred).
		[[nodiscard]] DescriptorAllocation AllocatePersistent() noexcept;
		void FreePersistent(std::uint32_t a_index) noexcept;
		void FreePersistentDeferred(std::uint32_t a_index, D3D12DeferredReleaseQueue& a_deferred, std::uint64_t a_retireFence);

		// Per-frame transient descriptors (auto-reclaimed on next BeginFrameSlot).
		[[nodiscard]] DescriptorAllocation AllocateTransient(std::uint32_t a_frameSlot, std::uint32_t a_count = 1) noexcept;

		[[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE CpuHandle(std::uint32_t a_index) const noexcept;
		[[nodiscard]] D3D12_GPU_DESCRIPTOR_HANDLE GpuHandle(std::uint32_t a_index) const noexcept;
		[[nodiscard]] ID3D12DescriptorHeap* CbvSrvUavHeap() const noexcept { return _cbvSrvUavHeap.get(); }
		[[nodiscard]] ID3D12DescriptorHeap* SamplerHeap() const noexcept { return _samplerHeap.get(); }
		[[nodiscard]] std::uint32_t CbvSrvUavStride() const noexcept { return _cbvSrvUavStride; }
		[[nodiscard]] ID3D12Resource* UploadBuffer() const noexcept { return _uploadBuffer.get(); }
		[[nodiscard]] D3D12_GPU_VIRTUAL_ADDRESS UploadBufferGpuBase() const noexcept { return _uploadGpuStart; }

		// 256-byte-aligned per-frame-slot linear upload allocation (4 MiB / frame-in-flight; reset on BeginFrameSlot).
		[[nodiscard]] UploadAllocation AllocateUpload(
			std::uint32_t a_frameSlot, std::uint32_t a_bytes, std::uint32_t a_alignment = 256) noexcept;

		[[nodiscard]] std::uint32_t PersistentUsedCount() const noexcept;

	private:
		void PopulateStandardSamplers(ID3D12Device* a_device) noexcept;

		winrt::com_ptr<ID3D12DescriptorHeap> _cbvSrvUavHeap;
		winrt::com_ptr<ID3D12DescriptorHeap> _samplerHeap;
		winrt::com_ptr<ID3D12Resource> _uploadBuffer;

		D3D12_CPU_DESCRIPTOR_HANDLE _cbvCpuStart{};
		D3D12_GPU_DESCRIPTOR_HANDLE _cbvGpuStart{};
		std::uint32_t _cbvSrvUavStride = 0;

		std::uint8_t* _uploadMapped = nullptr;
		D3D12_GPU_VIRTUAL_ADDRESS _uploadGpuStart = 0;

		mutable std::mutex _persistentMutex;
		std::uint32_t _persistentHighWater = 0;
		std::vector<std::uint32_t> _persistentFreeList;

		std::array<std::uint32_t, kFramesInFlight> _transientCursor{};
		mutable std::mutex _uploadMutex;
		std::array<std::uint32_t, kFramesInFlight> _uploadCursor{};
	};
}  // namespace cs::render::d3d12
