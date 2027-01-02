#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <string_view>

#include <d3d11_4.h>
#include <d3d12.h>
#include <winrt/base.h>

#include "Render/D3D12/D3D12Capabilities.h"
#include "Render/D3D12/D3D12DeferredRelease.h"
#include "Render/D3D12/D3D12MultiQueueTimer.h"

namespace cs::render::d3d12
{
	class D3D12Device;

	enum class QueueType : std::uint8_t
	{
		kDirect = 0,
		kAsyncCompute = 1,
		kCopy = 2
	};

	struct SubmissionRecord
	{
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> commandList;
		winrt::com_ptr<ID3D12GraphicsCommandList4> commandList4;
		// Optional legacy scratch descriptor heap slot for RCAS/external providers.
		winrt::com_ptr<ID3D12DescriptorHeap> postProcessDescriptors;
		QueueType queue = QueueType::kDirect;
		std::uint64_t completionInternalFence = 0;
		D3D12MultiQueueTimer::Record timing;
	};
	using SubmissionRing = std::array<SubmissionRecord, kFramesInFlight>;

	struct FrameCommandContext
	{
		std::uint32_t slot = 0;
		winrt::com_ptr<ID3D12CommandAllocator> directAllocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> directList;
		winrt::com_ptr<ID3D12GraphicsCommandList4> directList4;
		// Phase P6-P1: Second direct list sharing directAllocator for two-phase fence pipelining
		// (Stage 1 shadows signal D3D11 early; Stage 2 GI/Reflections overlap vanilla DeferredLightsImpl).
		winrt::com_ptr<ID3D12GraphicsCommandList> directListStage2;
		winrt::com_ptr<ID3D12GraphicsCommandList4> directList4Stage2;
		winrt::com_ptr<ID3D12CommandAllocator> computeAllocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> computeList;
		winrt::com_ptr<ID3D12GraphicsCommandList4> computeList4;
		winrt::com_ptr<ID3D12CommandAllocator> copyAllocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> copyList;
		std::uint64_t completionInternalFence = 0;
		D3D12MultiQueueTimer::Record directTiming;
		D3D12MultiQueueTimer::Record computeTiming;
	};

	// Manages 3 hardware queues (Direct, AsyncCompute, Copy) + lightweight FG retirement queue,
	// 3 directional atomic fences (11->12, 12->11, 12-internal), 3-frame-in-flight allocators,
	// bounded-timeout CPU waits (never INFINITE), and fence-tracked deferred reclamation.
	class D3D12Queues
	{
	public:
		D3D12Queues() = default;
		~D3D12Queues();

		D3D12Queues(const D3D12Queues&) = delete;
		D3D12Queues& operator=(const D3D12Queues&) = delete;

		[[nodiscard]] HRESULT Initialize(
			D3D12Device& a_device,
			ID3D11Device5* a_device11,
			ID3D11DeviceContext4* a_context11,
			void* a_timerSinkUser = nullptr,
			TimingActiveQuery a_timerIsActive = nullptr,
			TimingReportSink a_timerReport = nullptr,
			LogSink a_log = nullptr) noexcept;

		// Drains all queues with bounded timeout; abandons safely if GPU faulted.
		// Pass a_abandonAlreadyFailed=true when the caller already observed a failed Drain()
		// to skip redundant Drain/DRED waits and detach GPU handles immediately.
		[[nodiscard]] HRESULT Shutdown(
			std::uint32_t a_timeoutMs = kDefaultGpuWaitTimeoutMs,
			bool a_abandonAlreadyFailed = false) noexcept;
		[[nodiscard]] HRESULT Drain(std::uint32_t a_timeoutMs = kDefaultGpuWaitTimeoutMs) noexcept;

		static constexpr std::size_t kQueueCount = 3;

		[[nodiscard]] bool IsReady() const noexcept;
		[[nodiscard]] QueueType EffectiveQueueType(QueueType a_type) const noexcept;
		[[nodiscard]] ID3D12CommandQueue* DirectQueue() const noexcept { return _directQueue.get(); }
		[[nodiscard]] ID3D12CommandQueue* AsyncComputeQueue() const noexcept { return _computeQueue.get(); }
		[[nodiscard]] ID3D12CommandQueue* CopyQueue() const noexcept { return _copyQueue.get(); }
		[[nodiscard]] ID3D12CommandQueue* RetirementQueue() const noexcept { return _retirementQueue.get(); }
		[[nodiscard]] ID3D12CommandQueue* Queue(QueueType a_type) const noexcept;

		// Directional cross-API synchronization (atomic counters, strict per-queue unidirectional fences).
		// Signals Fence_11to12 on D3D11, flushes D3D11, and queues a GPU wait on the target D3D12 queue.
		[[nodiscard]] HRESULT JoinD3D11On(QueueType a_queue = QueueType::kDirect, std::uint64_t* a_outFenceValue = nullptr) noexcept;
		// Signals the target queue's isolated Fence_12to11 and returns the value for D3D11WaitFor12(..., a_queue).
		[[nodiscard]] HRESULT Signal12To11(QueueType a_queue, std::uint64_t& a_outFenceValue) noexcept;
		// Enqueues GPU-side wait on D3D11 immediate context for a value from Signal12To11(a_queue, ...).
		[[nodiscard]] HRESULT D3D11WaitFor12(std::uint64_t a_fenceValue, QueueType a_queue = QueueType::kDirect) noexcept;

		// Intra-D3D12 synchronization & CPU frame retirement (per-queue isolated non-shared fences).
		[[nodiscard]] HRESULT SignalInternal(QueueType a_queue, std::uint64_t& a_outFenceValue) noexcept;
		[[nodiscard]] HRESULT QueueWaitInternal(
			QueueType a_waitingQueue, std::uint64_t a_fenceValue, QueueType a_signalingQueue = QueueType::kDirect) noexcept;
		[[nodiscard]] std::uint64_t CompletedInternalFence(QueueType a_queue = QueueType::kDirect) const noexcept;
		[[nodiscard]] std::uint64_t LatestInternalFence(QueueType a_queue = QueueType::kDirect) const noexcept;
		[[nodiscard]] HRESULT WaitInternalBounded(
			std::uint64_t a_fenceValue,
			std::uint32_t a_timeoutMs = kDefaultGpuWaitTimeoutMs,
			QueueType a_queue = QueueType::kDirect) const noexcept;

		// Dedicated Frame Generation retirement primitives (isolated from main interop fences).
		[[nodiscard]] ID3D12Fence* PresentingCompletionFence() const noexcept { return _presentingCompletionFence.get(); }
		[[nodiscard]] ID3D12Fence* InputRetirementFence12() const noexcept { return _inputRetirementFence12.get(); }
		[[nodiscard]] ID3D11Fence* InputRetirementFence11() const noexcept { return _inputRetirementFence11.get(); }
		[[nodiscard]] std::uint64_t NextInputRetirementValue() noexcept { return _nextInputRetirementValue.fetch_add(1, std::memory_order_acq_rel); }

		// 3-frame-in-flight context management & deferred release reclamation.
		// Pass optional a_outCollectedSamples to harvest completed GPU timestamps from the recycled frame slot
		// right after its fence wait completes (guaranteed GPU-finished, zero race).
		[[nodiscard]] HRESULT BeginFrameSlot(
			FrameCommandContext*& a_outContext,
			std::uint32_t a_timeoutMs = kDefaultGpuWaitTimeoutMs,
			std::vector<GpuTimingSample>* a_outCollectedSamples = nullptr) noexcept;
		void ReclaimDeferred() noexcept;

		// 3-slot submission ring helper for Present / SuperResolution callers.
		[[nodiscard]] HRESULT CreateSubmissions(SubmissionRing& a_ring, std::string_view a_phase, QueueType a_queue = QueueType::kDirect) noexcept;
		[[nodiscard]] HRESULT AcquireSubmission(
			SubmissionRing& a_ring, std::uint32_t& a_cursor, SubmissionRecord*& a_outRecord,
			std::uint32_t a_timeoutMs = kDefaultGpuWaitTimeoutMs) noexcept;

		[[nodiscard]] D3D12MultiQueueTimer& GpuTimer() noexcept { return _gpuTimer; }
		[[nodiscard]] D3D12DeferredReleaseQueue& DeferredRelease() noexcept { return _deferredRelease; }

	private:
		[[nodiscard]] static HRESULT WaitFenceBounded(ID3D12Fence* a_fence, std::uint64_t a_value, std::uint32_t a_timeoutMs) noexcept;
		void AbandonAllOnFault() noexcept;
		void EmitLog(LogLevel a_level, std::string_view a_message) const noexcept;

		D3D12Device* _device = nullptr;
		winrt::com_ptr<ID3D11Device5> _device11;
		winrt::com_ptr<ID3D11DeviceContext4> _context11;

		winrt::com_ptr<ID3D12CommandQueue> _directQueue;
		winrt::com_ptr<ID3D12CommandQueue> _computeQueue;
		winrt::com_ptr<ID3D12CommandQueue> _copyQueue;
		winrt::com_ptr<ID3D12CommandQueue> _retirementQueue;

		// Strict directional fences:
		// - 11->12 has a single producer (D3D11 ImmediateContext) so one fence is strictly monotonic.
		// - 12->11 and 12-internal MUST be isolated per hardware queue so fast AsyncCompute/Copy work
		//   can never prematurely advance a DirectQueue fence (preventing premature allocator reset / BLAS compaction / TDR).
		winrt::com_ptr<ID3D12Fence> _fence11To12_12;
		winrt::com_ptr<ID3D11Fence> _fence11To12_11;
		std::array<winrt::com_ptr<ID3D12Fence>, kQueueCount> _fence12To11_12;
		std::array<winrt::com_ptr<ID3D11Fence>, kQueueCount> _fence12To11_11;
		std::array<winrt::com_ptr<ID3D12Fence>, kQueueCount> _fenceInternal;

		// Dedicated FG retirement fences
		winrt::com_ptr<ID3D12Fence> _presentingCompletionFence;
		winrt::com_ptr<ID3D12Fence> _inputRetirementFence12;
		winrt::com_ptr<ID3D11Fence> _inputRetirementFence11;

		std::atomic<std::uint64_t> _next11To12Value{ 1 };
		std::array<std::atomic<std::uint64_t>, kQueueCount> _next12To11Value{ { { 1 }, { 1 }, { 1 } } };
		std::array<std::atomic<std::uint64_t>, kQueueCount> _nextInternalValue{ { { 1 }, { 1 }, { 1 } } };
		std::atomic<std::uint64_t> _nextInputRetirementValue{ 1 };

		std::array<FrameCommandContext, kFramesInFlight> _frames;
		std::uint32_t _nextFrameSlot = 0;

		D3D12MultiQueueTimer _gpuTimer;
		D3D12DeferredReleaseQueue _deferredRelease;
		LogSink _log = nullptr;
	};
}  // namespace cs::render::d3d12
