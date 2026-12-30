#include "Render/D3D12/D3D12MultiQueueTimer.h"

#include <utility>

namespace cs::render::d3d12
{
	bool D3D12MultiQueueTimer::InitializeQueuePool(
		ID3D12Device* a_device,
		ID3D12CommandQueue* a_queue,
		TimerQueueKind a_kind,
		std::uint32_t a_records) noexcept
	{
		if (!a_device || !a_queue || !a_records) {
			return false;
		}
		auto& pool = _pools[static_cast<std::size_t>(a_kind)];
		const std::uint32_t slots = a_records * kMarksPerRecord;

		const D3D12_QUERY_HEAP_DESC heapDesc{
			.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP,
			.Count = slots,
			.NodeMask = 0
		};
		const D3D12_HEAP_PROPERTIES heapProps{
			.Type = D3D12_HEAP_TYPE_READBACK,
			.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
			.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
			.CreationNodeMask = 1,
			.VisibleNodeMask = 1
		};
		const D3D12_RESOURCE_DESC bufDesc{
			.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
			.Alignment = 0,
			.Width = static_cast<UINT64>(slots) * sizeof(std::uint64_t),
			.Height = 1,
			.DepthOrArraySize = 1,
			.MipLevels = 1,
			.Format = DXGI_FORMAT_UNKNOWN,
			.SampleDesc = { .Count = 1, .Quality = 0 },
			.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
			.Flags = D3D12_RESOURCE_FLAG_NONE
		};

		void* mapped = nullptr;
		std::uint64_t frequency = 0;
		if (FAILED(a_device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(pool.heap.put()))) ||
			FAILED(a_device->CreateCommittedResource(
				&heapProps, D3D12_HEAP_FLAG_NONE, &bufDesc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(pool.readback.put()))) ||
			FAILED(a_queue->GetTimestampFrequency(&frequency)) || !frequency ||
			FAILED(pool.readback->Map(0, nullptr, &mapped)) || !mapped) {
			if (pool.readback && mapped) {
				pool.readback->Unmap(0, nullptr);
			}
			pool = {};
			return false;
		}

		const std::string_view suffix = a_kind == TimerQueueKind::kDirect ? "Direct" : "AsyncCompute";
		SetD3D12ObjectName(pool.heap.get(), std::string("D3D12/MultiQueueTimer.") + std::string(suffix) + ".QueryHeap");
		SetD3D12ObjectName(pool.readback.get(), std::string("D3D12/MultiQueueTimer.") + std::string(suffix) + ".Readback");

		pool.mapped = static_cast<const std::uint64_t*>(mapped);
		pool.frequency = frequency;
		pool.capacityRecords = a_records;
		pool.nextRecord = 0;
		return true;
	}

	bool D3D12MultiQueueTimer::Initialize(
		ID3D12Device* a_device,
		ID3D12CommandQueue* a_directQueue,
		ID3D12CommandQueue* a_asyncComputeQueue,
		std::uint32_t a_recordsPerQueue,
		void* a_sinkUser,
		TimingActiveQuery a_isActive,
		TimingReportSink a_report) noexcept
	{
		Release();
		_sinkUser = a_sinkUser;
		_isActive = a_isActive;
		_report = a_report;

		const bool directOk = InitializeQueuePool(
			a_device, a_directQueue, TimerQueueKind::kDirect, a_recordsPerQueue);
		if (a_asyncComputeQueue) {
			(void)InitializeQueuePool(
				a_device, a_asyncComputeQueue, TimerQueueKind::kAsyncCompute, a_recordsPerQueue);
		}
		return directOk;
	}

	void D3D12MultiQueueTimer::Release() noexcept
	{
		for (auto& pool : _pools) {
			if (pool.readback && pool.mapped) {
				pool.readback->Unmap(0, nullptr);
			}
			pool = {};
		}
		_sinkUser = nullptr;
		_isActive = nullptr;
		_report = nullptr;
	}

	bool D3D12MultiQueueTimer::IsReady(TimerQueueKind a_queue) const noexcept
	{
		const auto idx = static_cast<std::size_t>(a_queue);
		return idx < _pools.size() && _pools[idx].heap && _pools[idx].mapped && _pools[idx].frequency != 0;
	}

	D3D12MultiQueueTimer::Record D3D12MultiQueueTimer::Reserve(TimerQueueKind a_queue) noexcept
	{
		Record record;
		const auto idx = static_cast<std::size_t>(a_queue);
		if (idx >= _pools.size()) {
			return record;
		}
		auto& pool = _pools[idx];
		if (!pool.heap) {
			return record;
		}
		std::uint32_t slot = UINT32_MAX;
		if (!pool.freeRecords.empty()) {
			slot = pool.freeRecords.back();
			pool.freeRecords.pop_back();
		} else if (pool.nextRecord < pool.capacityRecords) {
			slot = pool.nextRecord++;
		} else {
			return record;
		}
		record.queue = a_queue;
		record.base = slot * kMarksPerRecord;
		record.valid = true;
		return record;
	}

	void D3D12MultiQueueTimer::ReleaseRecord(Record& a_record) noexcept
	{
		if (!a_record.valid) {
			a_record.Discard();
			return;
		}
		const auto idx = static_cast<std::size_t>(a_record.queue);
		const std::uint32_t slot = a_record.base / kMarksPerRecord;
		a_record.Discard();
		a_record.valid = false;
		a_record.base = 0;
		if (idx < _pools.size() && slot < _pools[idx].capacityRecords) {
			try {
				_pools[idx].freeRecords.push_back(slot);
			} catch (...) {
			}
		}
	}

	void D3D12MultiQueueTimer::Begin(Record& a_record, bool a_forceRecord) const noexcept
	{
		a_record.marks = 0;
		a_record.intervals.clear();
		a_record.pending = false;
		const bool sinkActive = _isActive ? _isActive(_sinkUser) : false;
		a_record.recording = a_record.valid && IsReady(a_record.queue) && (a_forceRecord || sinkActive);
	}

	void D3D12MultiQueueTimer::Mark(ID3D12GraphicsCommandList* a_list, Record& a_record) const noexcept
	{
		const auto& pool = _pools[static_cast<std::size_t>(a_record.queue)];
		a_list->EndQuery(pool.heap.get(), D3D12_QUERY_TYPE_TIMESTAMP, a_record.base + a_record.marks);
		++a_record.marks;
	}

	void D3D12MultiQueueTimer::BeginScope(
		ID3D12GraphicsCommandList* a_list, Record& a_record, std::string_view a_name) const noexcept
	{
		if (!a_list || !a_record.recording || a_record.marks >= kMarksPerRecord ||
			a_record.intervals.size() >= kMaxScopesPerRecord) {
			return;
		}
		try {
			a_record.intervals.push_back({ .name = std::string(a_name),
				.begin = a_record.marks,
				.end = Record::kOpen });
			Mark(a_list, a_record);
		} catch (...) {
		}
	}

	void D3D12MultiQueueTimer::EndScope(
		ID3D12GraphicsCommandList* a_list, Record& a_record, std::string_view a_name) const noexcept
	{
		if (!a_list || !a_record.recording || a_record.marks >= kMarksPerRecord) {
			return;
		}
		// Match innermost open scope with the same name.
		for (auto it = a_record.intervals.rbegin(); it != a_record.intervals.rend(); ++it) {
			if (it->end == Record::kOpen && it->name == a_name) {
				it->end = a_record.marks;
				Mark(a_list, a_record);
				return;
			}
		}
	}

	void D3D12MultiQueueTimer::Resolve(
		ID3D12GraphicsCommandList* a_list, const Record& a_record) const noexcept
	{
		if (!a_list || !a_record.recording || !a_record.marks) {
			return;
		}
		const auto& pool = _pools[static_cast<std::size_t>(a_record.queue)];
		if (!pool.heap || !pool.readback) {
			return;
		}
		a_list->ResolveQueryData(
			pool.heap.get(),
			D3D12_QUERY_TYPE_TIMESTAMP,
			a_record.base,
			a_record.marks,
			pool.readback.get(),
			static_cast<UINT64>(a_record.base) * sizeof(std::uint64_t));
	}

	void D3D12MultiQueueTimer::Commit(Record& a_record) const noexcept
	{
		a_record.pending = a_record.recording && a_record.marks != 0;
	}

	void D3D12MultiQueueTimer::Collect(
		Record& a_record, std::vector<GpuTimingSample>* a_outSamples) const noexcept
	{
		if (!std::exchange(a_record.pending, false)) {
			return;
		}
		const auto idx = static_cast<std::size_t>(a_record.queue);
		if (idx >= _pools.size()) {
			a_record.intervals.clear();
			return;
		}
		const auto& pool = _pools[idx];
		if (!pool.mapped || !pool.frequency) {
			a_record.intervals.clear();
			return;
		}
		const auto* ticks = pool.mapped + a_record.base;
		for (const auto& interval : a_record.intervals) {
			if (interval.end == Record::kOpen || ticks[interval.end] < ticks[interval.begin]) {
				continue;
			}
			const double ms = static_cast<double>(ticks[interval.end] - ticks[interval.begin]) * 1000.0 /
			                  static_cast<double>(pool.frequency);
			const float msFloat = static_cast<float>(ms);
			if (_report) {
				_report(_sinkUser, interval.name, msFloat);
			}
			if (a_outSamples) {
				try {
					a_outSamples->push_back({ .name = interval.name,
						.milliseconds = msFloat,
						.queue = a_record.queue });
				} catch (...) {
				}
			}
		}
		a_record.intervals.clear();
	}

	std::vector<IUnknown*> D3D12MultiQueueTimer::Resources() const
	{
		std::vector<IUnknown*> result;
		for (const auto& pool : _pools) {
			if (pool.heap) {
				result.push_back(pool.heap.get());
			}
			if (pool.readback) {
				result.push_back(pool.readback.get());
			}
		}
		return result;
	}
}  // namespace cs::render::d3d12
