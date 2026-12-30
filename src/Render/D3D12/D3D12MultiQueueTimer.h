#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <d3d12.h>
#include <winrt/base.h>

#include "Render/D3D12/D3D12Capabilities.h"

namespace cs::render::d3d12
{
	enum class TimerQueueKind : std::uint8_t
	{
		kDirect = 0,
		kAsyncCompute = 1,
		kCount = 2
	};

	struct GpuTimingSample
	{
		std::string name;
		float milliseconds = 0.0f;
		TimerQueueKind queue = TimerQueueKind::kDirect;
	};

	using TimingReportSink = void (*)(void* a_user, std::string_view a_name, float a_milliseconds) noexcept;
	using TimingActiveQuery = bool (*)(void* a_user) noexcept;

	// Multi-queue dynamic GPU timestamp profiler (Direct + AsyncCompute with independent
	// frequencies, up to 64 scopes per record, unlimited dynamic record allocation).
	class D3D12MultiQueueTimer
	{
	public:
		static constexpr std::uint32_t kMaxScopesPerRecord = 64;
		static constexpr std::uint32_t kMarksPerRecord = kMaxScopesPerRecord * 2;
		static constexpr std::uint32_t kDefaultRecordsPerQueue = 6;

		struct Record
		{
			static constexpr std::uint32_t kOpen = UINT32_MAX;
			struct Interval
			{
				std::string name;
				std::uint32_t begin = 0;
				std::uint32_t end = kOpen;
			};

			TimerQueueKind queue = TimerQueueKind::kDirect;
			std::uint32_t base = 0;
			std::uint32_t marks = 0;
			std::vector<Interval> intervals;
			bool recording = false;
			bool pending = false;
			bool valid = false;

			void Discard() noexcept
			{
				marks = 0;
				intervals.clear();
				recording = false;
				pending = false;
			}
		};

		bool Initialize(
			ID3D12Device* a_device,
			ID3D12CommandQueue* a_directQueue,
			ID3D12CommandQueue* a_asyncComputeQueue,
			std::uint32_t a_recordsPerQueue = kDefaultRecordsPerQueue,
			void* a_sinkUser = nullptr,
			TimingActiveQuery a_isActive = nullptr,
			TimingReportSink a_report = nullptr) noexcept;

		void Release() noexcept;

		[[nodiscard]] bool IsReady(TimerQueueKind a_queue = TimerQueueKind::kDirect) const noexcept;
		[[nodiscard]] Record Reserve(TimerQueueKind a_queue = TimerQueueKind::kDirect) noexcept;
		void ReleaseRecord(Record& a_record) noexcept;

		// Begins recording; pass a_forceRecord=true for benchmarks even if overlay profiler is inactive.
		void Begin(Record& a_record, bool a_forceRecord = false) const noexcept;
		void BeginScope(ID3D12GraphicsCommandList* a_list, Record& a_record, std::string_view a_name) const noexcept;
		void EndScope(ID3D12GraphicsCommandList* a_list, Record& a_record, std::string_view a_name) const noexcept;
		void Resolve(ID3D12GraphicsCommandList* a_list, const Record& a_record) const noexcept;
		void Commit(Record& a_record) const noexcept;

		// Collects completed samples into the registered sink (and optionally into a_outSamples).
		void Collect(Record& a_record, std::vector<GpuTimingSample>* a_outSamples = nullptr) const noexcept;

		[[nodiscard]] std::vector<IUnknown*> Resources() const;

	private:
		struct QueuePool
		{
			winrt::com_ptr<ID3D12QueryHeap> heap;
			winrt::com_ptr<ID3D12Resource> readback;
			const std::uint64_t* mapped = nullptr;
			std::uint64_t frequency = 0;
			std::uint32_t capacityRecords = 0;
			std::uint32_t nextRecord = 0;
			std::vector<std::uint32_t> freeRecords;
		};

		bool InitializeQueuePool(
			ID3D12Device* a_device,
			ID3D12CommandQueue* a_queue,
			TimerQueueKind a_kind,
			std::uint32_t a_records) noexcept;
		void Mark(ID3D12GraphicsCommandList* a_list, Record& a_record) const noexcept;

		std::array<QueuePool, static_cast<std::size_t>(TimerQueueKind::kCount)> _pools;
		void* _sinkUser = nullptr;
		TimingActiveQuery _isActive = nullptr;
		TimingReportSink _report = nullptr;
	};
}  // namespace cs::render::d3d12
