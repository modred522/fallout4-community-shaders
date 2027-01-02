#include "Render/D3D12/D3D12Queues.h"

#include <format>
#include <utility>

#include <windows.h>

#include "Render/D3D12/D3D12Device.h"

namespace cs::render::d3d12
{
	namespace
	{
		constexpr std::size_t QueueIndex(QueueType a_type) noexcept
		{
			switch (a_type) {
			case QueueType::kDirect:
				return 0;
			case QueueType::kAsyncCompute:
				return 1;
			case QueueType::kCopy:
				return 2;
			}
			return 0;
		}

		D3D12_COMMAND_LIST_TYPE ToD3D12ListType(QueueType a_type) noexcept
		{
			switch (a_type) {
			case QueueType::kDirect:
				return D3D12_COMMAND_LIST_TYPE_DIRECT;
			case QueueType::kAsyncCompute:
				return D3D12_COMMAND_LIST_TYPE_COMPUTE;
			case QueueType::kCopy:
				return D3D12_COMMAND_LIST_TYPE_COPY;
			}
			return D3D12_COMMAND_LIST_TYPE_DIRECT;
		}

		HRESULT CreateSharedFencePair(
			ID3D12Device* a_device12,
			ID3D11Device5* a_device11,
			std::string_view a_name,
			winrt::com_ptr<ID3D12Fence>& a_outFence12,
			winrt::com_ptr<ID3D11Fence>& a_outFence11) noexcept
		{
			HRESULT hr = a_device12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(a_outFence12.put()));
			if (FAILED(hr)) {
				return hr;
			}
			SetD3D12ObjectName(a_outFence12.get(), std::string(a_name) + ".Fence12");

			HANDLE sharedHandle = nullptr;
			hr = a_device12->CreateSharedHandle(a_outFence12.get(), nullptr, GENERIC_ALL, nullptr, &sharedHandle);
			if (FAILED(hr) || !sharedHandle) {
				a_outFence12 = nullptr;
				return FAILED(hr) ? hr : E_FAIL;
			}
			hr = a_device11->OpenSharedFence(sharedHandle, IID_PPV_ARGS(a_outFence11.put()));
			CloseHandle(sharedHandle);
			if (FAILED(hr)) {
				a_outFence12 = nullptr;
				a_outFence11 = nullptr;
				return hr;
			}
			return S_OK;
		}
	}  // namespace

	D3D12Queues::~D3D12Queues()
	{
		(void)Shutdown();
	}

	void D3D12Queues::EmitLog(LogLevel a_level, std::string_view a_message) const noexcept
	{
		if (_log) {
			_log(a_level, a_message);
		}
	}

	HRESULT D3D12Queues::WaitFenceBounded(
		ID3D12Fence* a_fence, std::uint64_t a_value, std::uint32_t a_timeoutMs) noexcept
	{
		if (!a_fence) {
			return E_INVALIDARG;
		}
		const std::uint64_t completed = a_fence->GetCompletedValue();
		if (completed == UINT64_MAX) {
			return DXGI_ERROR_DEVICE_REMOVED;
		}
		if (completed >= a_value) {
			return S_OK;
		}
		// Thread-local auto-reset Win32 Event eliminates kernel handle CreateEventW/CloseHandle per wait
		// while preserving complete thread-safety across Direct/Compute/Copy threads.
		struct ThreadLocalWaitEvent
		{
			HANDLE handle = nullptr;
			~ThreadLocalWaitEvent() noexcept
			{
				if (handle) {
					CloseHandle(handle);
					handle = nullptr;
				}
			}
			[[nodiscard]] HANDLE Acquire() noexcept
			{
				if (!handle) {
					handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
				}
				return handle;
			}
			void AbandonOnTimeout() noexcept
			{
				// On timeout a late SetEventOnCompletion signal can still target this handle;
				// detach without CloseHandle so the driver never signals a closed/reused handle.
				handle = nullptr;
			}
		};
		thread_local ThreadLocalWaitEvent t_waitEvent;

		const HANDLE ev = t_waitEvent.Acquire();
		if (!ev) {
			return HRESULT_FROM_WIN32(GetLastError());
		}
		const HRESULT setHr = a_fence->SetEventOnCompletion(a_value, ev);
		if (FAILED(setHr)) {
			return setHr;
		}
		const DWORD waitRes = WaitForSingleObject(ev, a_timeoutMs);
		if (waitRes == WAIT_OBJECT_0) {
			return a_fence->GetCompletedValue() == UINT64_MAX ? DXGI_ERROR_DEVICE_REMOVED : S_OK;
		}
		if (waitRes == WAIT_TIMEOUT) {
			t_waitEvent.AbandonOnTimeout();
			return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
		}
		t_waitEvent.AbandonOnTimeout();
		return HRESULT_FROM_WIN32(GetLastError());
	}

	HRESULT D3D12Queues::Initialize(
		D3D12Device& a_device,
		ID3D11Device5* a_device11,
		ID3D11DeviceContext4* a_context11,
		void* a_timerSinkUser,
		TimingActiveQuery a_timerIsActive,
		TimingReportSink a_timerReport,
		LogSink a_log) noexcept
	{
		(void)Shutdown();
		if (!a_device.IsReady() || !a_device11 || !a_context11) {
			return E_INVALIDARG;
		}
		_device = &a_device;
		_device11.copy_from(a_device11);
		_context11.copy_from(a_context11);
		_log = a_log;

		ID3D12Device* dev = _device->Get();
		auto makeQueue = [&](D3D12_COMMAND_LIST_TYPE a_type, std::string_view a_name, winrt::com_ptr<ID3D12CommandQueue>& a_out) -> HRESULT {
			D3D12_COMMAND_QUEUE_DESC desc{};
			desc.Type = a_type;
			desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
			desc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
			const HRESULT hr = dev->CreateCommandQueue(&desc, IID_PPV_ARGS(a_out.put()));
			if (SUCCEEDED(hr)) {
				SetD3D12ObjectName(a_out.get(), a_name);
			}
			return hr;
		};

		HRESULT hr = makeQueue(D3D12_COMMAND_LIST_TYPE_DIRECT, "D3D12/DirectQueue", _directQueue);
		if (FAILED(hr)) {
			(void)Shutdown();
			return hr;
		}
		// AsyncCompute and Copy queues are core infrastructure; log if a software adapter lacks one.
		if (FAILED(makeQueue(D3D12_COMMAND_LIST_TYPE_COMPUTE, "D3D12/AsyncComputeQueue", _computeQueue))) {
			EmitLog(LogLevel::kWarn, "D3D12 AsyncCompute queue unavailable; async compute passes will fall back to Direct queue");
		}
		if (FAILED(makeQueue(D3D12_COMMAND_LIST_TYPE_COPY, "D3D12/CopyQueue", _copyQueue))) {
			EmitLog(LogLevel::kWarn, "D3D12 Copy queue unavailable; copy passes will fall back to Direct queue");
		}
		hr = makeQueue(D3D12_COMMAND_LIST_TYPE_DIRECT, "D3D12/InputRetirementQueue", _retirementQueue);
		if (FAILED(hr)) {
			(void)Shutdown();
			return hr;
		}

		// Create strict per-queue directional fences + isolated FG retirement fences.
		hr = CreateSharedFencePair(dev, _device11.get(), "D3D12/Fence_11to12", _fence11To12_12, _fence11To12_11);
		if (SUCCEEDED(hr)) {
			hr = CreateSharedFencePair(
				dev, _device11.get(), "D3D12/Fence_12to11_Direct",
				_fence12To11_12[QueueIndex(QueueType::kDirect)], _fence12To11_11[QueueIndex(QueueType::kDirect)]);
		}
		if (SUCCEEDED(hr)) {
			hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(_fenceInternal[QueueIndex(QueueType::kDirect)].put()));
			if (SUCCEEDED(hr)) {
				SetD3D12ObjectName(_fenceInternal[QueueIndex(QueueType::kDirect)].get(), "D3D12/Fence_Internal_Direct");
			}
		}
		if (SUCCEEDED(hr) && _computeQueue) {
			const auto idx = QueueIndex(QueueType::kAsyncCompute);
			const HRESULT c1 = CreateSharedFencePair(
				dev, _device11.get(), "D3D12/Fence_12to11_Compute", _fence12To11_12[idx], _fence12To11_11[idx]);
			const HRESULT c2 = SUCCEEDED(c1) ? dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(_fenceInternal[idx].put())) : c1;
			if (SUCCEEDED(c2)) {
				SetD3D12ObjectName(_fenceInternal[idx].get(), "D3D12/Fence_Internal_Compute");
			} else {
				EmitLog(LogLevel::kWarn, "D3D12 AsyncCompute isolated fence creation failed; falling back to Direct queue");
				_fence12To11_11[idx] = nullptr;
				_fence12To11_12[idx] = nullptr;
				_fenceInternal[idx] = nullptr;
				_computeQueue = nullptr;
			}
		}
		if (SUCCEEDED(hr) && _copyQueue) {
			const auto idx = QueueIndex(QueueType::kCopy);
			const HRESULT c1 = CreateSharedFencePair(
				dev, _device11.get(), "D3D12/Fence_12to11_Copy", _fence12To11_12[idx], _fence12To11_11[idx]);
			const HRESULT c2 = SUCCEEDED(c1) ? dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(_fenceInternal[idx].put())) : c1;
			if (SUCCEEDED(c2)) {
				SetD3D12ObjectName(_fenceInternal[idx].get(), "D3D12/Fence_Internal_Copy");
			} else {
				EmitLog(LogLevel::kWarn, "D3D12 Copy isolated fence creation failed; falling back to Direct queue");
				_fence12To11_11[idx] = nullptr;
				_fence12To11_12[idx] = nullptr;
				_fenceInternal[idx] = nullptr;
				_copyQueue = nullptr;
			}
		}
		if (SUCCEEDED(hr)) {
			hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(_presentingCompletionFence.put()));
			if (SUCCEEDED(hr)) {
				SetD3D12ObjectName(_presentingCompletionFence.get(), "D3D12/PresentingCompletionFence");
			}
		}
		if (SUCCEEDED(hr)) {
			hr = CreateSharedFencePair(dev, _device11.get(), "D3D12/InputRetirementFence", _inputRetirementFence12, _inputRetirementFence11);
		}
		if (FAILED(hr)) {
			EmitLog(LogLevel::kError, std::format("D3D12Queues fence creation failed (hr={:#010x})", static_cast<std::uint32_t>(hr)));
			(void)Shutdown();
			return hr;
		}

		// Reserve 32 records per queue (Frame + SR + Present + RT + Nanite + WaterFFT + headroom).
		(void)_gpuTimer.Initialize(
			dev, _directQueue.get(), _computeQueue.get(), 32,
			a_timerSinkUser, a_timerIsActive, a_timerReport);

		// Create 3-frame-in-flight command allocators & lists.
		for (std::uint32_t i = 0; i < kFramesInFlight; ++i) {
			auto& f = _frames[i];
			f.slot = i;
			hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(f.directAllocator.put()));
			if (SUCCEEDED(hr)) {
				hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, f.directAllocator.get(), nullptr, IID_PPV_ARGS(f.directList.put()));
			}
			if (SUCCEEDED(hr)) {
				(void)f.directList->Close();
				(void)f.directList->QueryInterface(IID_PPV_ARGS(f.directList4.put()));
				SetD3D12ObjectName(f.directAllocator.get(), std::format("D3D12/Frame[{}].DirectAllocator", i));
				SetD3D12ObjectName(f.directList.get(), std::format("D3D12/Frame[{}].DirectList", i));
				if (SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, f.directAllocator.get(), nullptr, IID_PPV_ARGS(f.directListStage2.put())))) {
					(void)f.directListStage2->Close();
					(void)f.directListStage2->QueryInterface(IID_PPV_ARGS(f.directList4Stage2.put()));
					SetD3D12ObjectName(f.directListStage2.get(), std::format("D3D12/Frame[{}].DirectListStage2", i));
				}
				f.directTiming = _gpuTimer.Reserve(TimerQueueKind::kDirect);
			}
			if (FAILED(hr)) {
				(void)Shutdown();
				return hr;
			}

			if (_computeQueue) {
				if (SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(f.computeAllocator.put()))) &&
					SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, f.computeAllocator.get(), nullptr, IID_PPV_ARGS(f.computeList.put())))) {
					(void)f.computeList->Close();
					(void)f.computeList->QueryInterface(IID_PPV_ARGS(f.computeList4.put()));
					SetD3D12ObjectName(f.computeAllocator.get(), std::format("D3D12/Frame[{}].ComputeAllocator", i));
					SetD3D12ObjectName(f.computeList.get(), std::format("D3D12/Frame[{}].ComputeList", i));
					f.computeTiming = _gpuTimer.Reserve(TimerQueueKind::kAsyncCompute);
				}
			}

			if (_copyQueue) {
				if (SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(f.copyAllocator.put()))) &&
					SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, f.copyAllocator.get(), nullptr, IID_PPV_ARGS(f.copyList.put())))) {
					(void)f.copyList->Close();
					SetD3D12ObjectName(f.copyAllocator.get(), std::format("D3D12/Frame[{}].CopyAllocator", i));
					SetD3D12ObjectName(f.copyList.get(), std::format("D3D12/Frame[{}].CopyList", i));
				}
			}
		}

		_next11To12Value.store(1, std::memory_order_relaxed);
		for (std::size_t q = 0; q < kQueueCount; ++q) {
			_next12To11Value[q].store(1, std::memory_order_relaxed);
			_nextInternalValue[q].store(1, std::memory_order_relaxed);
		}
		_nextInputRetirementValue.store(1, std::memory_order_relaxed);
		_nextFrameSlot = 0;
		return S_OK;
	}

	bool D3D12Queues::IsReady() const noexcept
	{
		constexpr auto kDir = QueueIndex(QueueType::kDirect);
		return _device && _device->IsReady() && _device11 && _context11 &&
		       _directQueue && _retirementQueue &&
		       _fence11To12_12 && _fence11To12_11 &&
		       _fence12To11_12[kDir] && _fence12To11_11[kDir] &&
		       _fenceInternal[kDir] && _presentingCompletionFence &&
		       _inputRetirementFence12 && _inputRetirementFence11 &&
		       _frames[0].directAllocator && _frames[0].directList;
	}

	QueueType D3D12Queues::EffectiveQueueType(QueueType a_type) const noexcept
	{
		switch (a_type) {
		case QueueType::kDirect:
			return QueueType::kDirect;
		case QueueType::kAsyncCompute:
			return (_computeQueue && _fenceInternal[QueueIndex(QueueType::kAsyncCompute)] &&
					   _fence12To11_12[QueueIndex(QueueType::kAsyncCompute)]) ?
			           QueueType::kAsyncCompute :
			           QueueType::kDirect;
		case QueueType::kCopy:
			return (_copyQueue && _fenceInternal[QueueIndex(QueueType::kCopy)] &&
					   _fence12To11_12[QueueIndex(QueueType::kCopy)]) ?
			           QueueType::kCopy :
			           QueueType::kDirect;
		}
		return QueueType::kDirect;
	}

	ID3D12CommandQueue* D3D12Queues::Queue(QueueType a_type) const noexcept
	{
		switch (EffectiveQueueType(a_type)) {
		case QueueType::kDirect:
			return _directQueue.get();
		case QueueType::kAsyncCompute:
			return _computeQueue.get();
		case QueueType::kCopy:
			return _copyQueue.get();
		}
		return _directQueue.get();
	}

	HRESULT D3D12Queues::JoinD3D11On(QueueType a_queue, std::uint64_t* a_outFenceValue) noexcept
	{
		ID3D12CommandQueue* queue = Queue(a_queue);
		if (!queue || !_context11 || !_fence11To12_11 || !_fence11To12_12) {
			return E_UNEXPECTED;
		}
		const std::uint64_t val = _next11To12Value.fetch_add(1, std::memory_order_acq_rel);
		HRESULT hr = _context11->Signal(_fence11To12_11.get(), val);
		if (FAILED(hr)) {
			return hr;
		}
		// Flush D3D11 command batch so the GPU actually sees the signal before D3D12 waits.
		_context11->Flush();
		hr = queue->Wait(_fence11To12_12.get(), val);
		if (SUCCEEDED(hr) && a_outFenceValue) {
			*a_outFenceValue = val;
		}
		return hr;
	}

	HRESULT D3D12Queues::Signal12To11(QueueType a_queue, std::uint64_t& a_outFenceValue) noexcept
	{
		const QueueType eff = EffectiveQueueType(a_queue);
		const std::size_t idx = QueueIndex(eff);
		ID3D12CommandQueue* queue = Queue(eff);
		auto* fence = _fence12To11_12[idx].get();
		if (!queue || !fence) {
			return E_UNEXPECTED;
		}
		const std::uint64_t val = _next12To11Value[idx].fetch_add(1, std::memory_order_acq_rel);
		const HRESULT hr = queue->Signal(fence, val);
		if (SUCCEEDED(hr)) {
			a_outFenceValue = val;
		}
		return hr;
	}

	HRESULT D3D12Queues::D3D11WaitFor12(std::uint64_t a_fenceValue, QueueType a_queue) noexcept
	{
		const QueueType eff = EffectiveQueueType(a_queue);
		auto* fence11 = _fence12To11_11[QueueIndex(eff)].get();
		if (!_context11 || !fence11) {
			return E_UNEXPECTED;
		}
		if (a_fenceValue == 0) {
			return S_OK;
		}
		return _context11->Wait(fence11, a_fenceValue);
	}

	HRESULT D3D12Queues::SignalInternal(QueueType a_queue, std::uint64_t& a_outFenceValue) noexcept
	{
		const QueueType eff = EffectiveQueueType(a_queue);
		const std::size_t idx = QueueIndex(eff);
		ID3D12CommandQueue* queue = Queue(eff);
		auto* fence = _fenceInternal[idx].get();
		if (!queue || !fence) {
			return E_UNEXPECTED;
		}
		const std::uint64_t val = _nextInternalValue[idx].fetch_add(1, std::memory_order_acq_rel);
		const HRESULT hr = queue->Signal(fence, val);
		if (SUCCEEDED(hr)) {
			a_outFenceValue = val;
		}
		return hr;
	}

	HRESULT D3D12Queues::QueueWaitInternal(
		QueueType a_waitingQueue, std::uint64_t a_fenceValue, QueueType a_signalingQueue) noexcept
	{
		ID3D12CommandQueue* queue = Queue(a_waitingQueue);
		const QueueType sigEff = EffectiveQueueType(a_signalingQueue);
		auto* fence = _fenceInternal[QueueIndex(sigEff)].get();
		if (!queue || !fence) {
			return E_UNEXPECTED;
		}
		if (a_fenceValue == 0) {
			return S_OK;
		}
		return queue->Wait(fence, a_fenceValue);
	}

	std::uint64_t D3D12Queues::CompletedInternalFence(QueueType a_queue) const noexcept
	{
		const QueueType eff = EffectiveQueueType(a_queue);
		auto* fence = _fenceInternal[QueueIndex(eff)].get();
		return fence ? fence->GetCompletedValue() : 0;
	}

	std::uint64_t D3D12Queues::LatestInternalFence(QueueType a_queue) const noexcept
	{
		const QueueType eff = EffectiveQueueType(a_queue);
		return _nextInternalValue[QueueIndex(eff)].load(std::memory_order_acquire) - 1;
	}

	HRESULT D3D12Queues::WaitInternalBounded(
		std::uint64_t a_fenceValue, std::uint32_t a_timeoutMs, QueueType a_queue) const noexcept
	{
		if (a_fenceValue == 0) {
			return S_OK;
		}
		const QueueType eff = EffectiveQueueType(a_queue);
		return WaitFenceBounded(_fenceInternal[QueueIndex(eff)].get(), a_fenceValue, a_timeoutMs);
	}

	void D3D12Queues::ReclaimDeferred() noexcept
	{
		auto* directFence = _fenceInternal[QueueIndex(QueueType::kDirect)].get();
		if (!directFence) {
			return;
		}
		const std::uint64_t completed = directFence->GetCompletedValue();
		if (completed != UINT64_MAX) {
			(void)_deferredRelease.Reclaim(completed);
		}
	}

	HRESULT D3D12Queues::BeginFrameSlot(
		FrameCommandContext*& a_outContext,
		std::uint32_t a_timeoutMs,
		std::vector<GpuTimingSample>* a_outCollectedSamples) noexcept
	{
		a_outContext = nullptr;
		if (!IsReady()) {
			return E_UNEXPECTED;
		}
		const std::uint32_t slot = _nextFrameSlot;
		auto& ctx = _frames[slot];
		if (ctx.completionInternalFence != 0) {
			const HRESULT waitHr = WaitInternalBounded(ctx.completionInternalFence, a_timeoutMs, QueueType::kDirect);
			if (FAILED(waitHr)) {
				if (_device) {
					_device->LogDeviceRemovedDiagnostics("D3D12Queues::BeginFrameSlot");
				}
				return waitHr;
			}
		}
		_gpuTimer.Collect(ctx.directTiming, a_outCollectedSamples);
		_gpuTimer.Collect(ctx.computeTiming, a_outCollectedSamples);
		ReclaimDeferred();
		_nextFrameSlot = (slot + 1) % kFramesInFlight;
		a_outContext = &ctx;
		return S_OK;
	}

	HRESULT D3D12Queues::CreateSubmissions(
		SubmissionRing& a_ring, std::string_view a_phase, QueueType a_queue) noexcept
	{
		if (!_device || !_device->IsReady()) {
			return E_UNEXPECTED;
		}
		ID3D12Device* dev = _device->Get();
		const QueueType eff = EffectiveQueueType(a_queue);
		const auto listType = ToD3D12ListType(eff);
		const auto timerKind = eff == QueueType::kAsyncCompute ?
		                           TimerQueueKind::kAsyncCompute :
		                           TimerQueueKind::kDirect;

		for (std::uint32_t i = 0; i < a_ring.size(); ++i) {
			auto& rec = a_ring[i];
			rec = {};
			rec.queue = eff;
			HRESULT hr = dev->CreateCommandAllocator(listType, IID_PPV_ARGS(rec.allocator.put()));
			if (FAILED(hr)) {
				return hr;
			}
			hr = dev->CreateCommandList(0, listType, rec.allocator.get(), nullptr, IID_PPV_ARGS(rec.commandList.put()));
			if (FAILED(hr)) {
				return hr;
			}
			hr = rec.commandList->Close();
			if (FAILED(hr)) {
				return hr;
			}
			(void)rec.commandList->QueryInterface(IID_PPV_ARGS(rec.commandList4.put()));
			rec.timing = _gpuTimer.Reserve(timerKind);
			SetD3D12ObjectName(rec.allocator.get(), std::format("D3D12/{}Allocator[{}]", a_phase, i));
			SetD3D12ObjectName(rec.commandList.get(), std::format("D3D12/{}CommandList[{}]", a_phase, i));
		}
		return S_OK;
	}

	HRESULT D3D12Queues::AcquireSubmission(
		SubmissionRing& a_ring, std::uint32_t& a_cursor, SubmissionRecord*& a_outRecord,
		std::uint32_t a_timeoutMs) noexcept
	{
		a_outRecord = nullptr;
		const QueueType eff = EffectiveQueueType(a_ring[0].queue);
		auto* fence = _fenceInternal[QueueIndex(eff)].get();
		if (!fence) {
			return E_UNEXPECTED;
		}
		const std::uint64_t completed = fence->GetCompletedValue();
		if (completed == UINT64_MAX) {
			if (_device) {
				_device->LogDeviceRemovedDiagnostics("D3D12Queues::AcquireSubmission(device removed)");
			}
			return DXGI_ERROR_DEVICE_REMOVED;
		}
		for (std::uint32_t offset = 0; offset < a_ring.size(); ++offset) {
			const std::uint32_t idx = (a_cursor + offset) % static_cast<std::uint32_t>(a_ring.size());
			auto& candidate = a_ring[idx];
			if (candidate.completionInternalFence == 0 || completed >= candidate.completionInternalFence) {
				_gpuTimer.Collect(candidate.timing);
				a_cursor = (idx + 1) % static_cast<std::uint32_t>(a_ring.size());
				a_outRecord = &candidate;
				return S_OK;
			}
		}

		auto& oldest = a_ring[a_cursor];
		const HRESULT waitHr = WaitInternalBounded(oldest.completionInternalFence, a_timeoutMs, eff);
		if (FAILED(waitHr)) {
			if (_device) {
				_device->LogDeviceRemovedDiagnostics("D3D12Queues::AcquireSubmission(timeout/fault)");
			}
			return waitHr;
		}
		_gpuTimer.Collect(oldest.timing);
		a_outRecord = &oldest;
		a_cursor = (a_cursor + 1) % static_cast<std::uint32_t>(a_ring.size());
		return S_OK;
	}

	HRESULT D3D12Queues::Drain(std::uint32_t a_timeoutMs) noexcept
	{
		if (!_directQueue && !_computeQueue && !_copyQueue && !_retirementQueue) {
			return S_OK;
		}
		if (_retirementQueue && _inputRetirementFence12) {
			const std::uint64_t retVal = NextInputRetirementValue();
			HRESULT hr = _retirementQueue->Signal(_inputRetirementFence12.get(), retVal);
			if (SUCCEEDED(hr)) {
				hr = WaitFenceBounded(_inputRetirementFence12.get(), retVal, a_timeoutMs);
			}
			if (FAILED(hr)) {
				if (_device) {
					_device->LogDeviceRemovedDiagnostics("D3D12Queues::Drain(retirementQueue)");
				}
				return hr;
			}
		}

		// Ensure all recorded D3D11 work that may reference shared resources finishes before waiting on D3D12.
		if (_directQueue && _context11 && _fence11To12_11 && _fence11To12_12) {
			const HRESULT joinHr = JoinD3D11On(QueueType::kDirect);
			if (FAILED(joinHr)) {
				return joinHr;
			}
		}

		auto drainQueue = [&](ID3D12CommandQueue* a_q, QueueType a_type, std::string_view a_name) -> HRESULT {
			const std::size_t idx = QueueIndex(a_type);
			auto* fence = _fenceInternal[idx].get();
			if (!a_q || !fence) {
				return S_OK;
			}
			const std::uint64_t val = _nextInternalValue[idx].fetch_add(1, std::memory_order_acq_rel);
			HRESULT hr = a_q->Signal(fence, val);
			if (SUCCEEDED(hr)) {
				hr = WaitFenceBounded(fence, val, a_timeoutMs);
			}
			if (FAILED(hr) && _device) {
				_device->LogDeviceRemovedDiagnostics(a_name);
			}
			return hr;
		};

		HRESULT hr = drainQueue(_directQueue.get(), QueueType::kDirect, "D3D12Queues::Drain(Direct)");
		if (SUCCEEDED(hr)) {
			hr = drainQueue(_computeQueue.get(), QueueType::kAsyncCompute, "D3D12Queues::Drain(AsyncCompute)");
		}
		if (SUCCEEDED(hr)) {
			hr = drainQueue(_copyQueue.get(), QueueType::kCopy, "D3D12Queues::Drain(Copy)");
		}
		if (SUCCEEDED(hr)) {
			for (auto& f : _frames) {
				_gpuTimer.Collect(f.directTiming);
				_gpuTimer.Collect(f.computeTiming);
				f.completionInternalFence = 0;
			}
			_deferredRelease.ReleaseAll();
		}
		return hr;
	}

	void D3D12Queues::AbandonAllOnFault() noexcept
	{
		_deferredRelease.AbandonOnFault();
		for (auto& f : _frames) {
			(void)f.directAllocator.detach();
			(void)f.directList.detach();
			(void)f.directList4.detach();
			(void)f.directListStage2.detach();
			(void)f.directList4Stage2.detach();
			(void)f.computeAllocator.detach();
			(void)f.computeList.detach();
			(void)f.computeList4.detach();
			(void)f.copyAllocator.detach();
			(void)f.copyList.detach();
			f.directTiming.Discard();
			f.computeTiming.Discard();
		}
		for (auto* res : _gpuTimer.Resources()) {
			if (res) {
				res->AddRef();
			}
		}
		_gpuTimer.Release();
		(void)_inputRetirementFence11.detach();
		(void)_inputRetirementFence12.detach();
		(void)_presentingCompletionFence.detach();
		for (std::size_t q = 0; q < kQueueCount; ++q) {
			(void)_fenceInternal[q].detach();
			(void)_fence12To11_11[q].detach();
			(void)_fence12To11_12[q].detach();
		}
		(void)_fence11To12_11.detach();
		(void)_fence11To12_12.detach();
		(void)_retirementQueue.detach();
		(void)_copyQueue.detach();
		(void)_computeQueue.detach();
		(void)_directQueue.detach();
		(void)_context11.detach();
		(void)_device11.detach();
		_device = nullptr;
	}

	HRESULT D3D12Queues::Shutdown(std::uint32_t a_timeoutMs, bool a_abandonAlreadyFailed) noexcept
	{
		if (a_abandonAlreadyFailed) {
			AbandonAllOnFault();
			return DXGI_ERROR_DEVICE_REMOVED;
		}
		const HRESULT drainHr = Drain(a_timeoutMs);
		if (FAILED(drainHr)) {
			EmitLog(LogLevel::kCritical, std::format(
											 "D3D12Queues::Shutdown drain failed (hr={:#010x}); abandoning in-flight GPU objects safely",
											 static_cast<std::uint32_t>(drainHr)));
			AbandonAllOnFault();
			return drainHr;
		}
		_deferredRelease.ReleaseAll();
		for (auto& f : _frames) {
			f = {};
		}
		_gpuTimer.Release();
		_inputRetirementFence11 = nullptr;
		_inputRetirementFence12 = nullptr;
		_presentingCompletionFence = nullptr;
		for (std::size_t q = 0; q < kQueueCount; ++q) {
			_fenceInternal[q] = nullptr;
			_fence12To11_11[q] = nullptr;
			_fence12To11_12[q] = nullptr;
		}
		_fence11To12_11 = nullptr;
		_fence11To12_12 = nullptr;
		_retirementQueue = nullptr;
		_copyQueue = nullptr;
		_computeQueue = nullptr;
		_directQueue = nullptr;
		_context11 = nullptr;
		_device11 = nullptr;
		_device = nullptr;
		return S_OK;
	}
}  // namespace cs::render::d3d12
