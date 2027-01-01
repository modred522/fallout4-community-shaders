#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string_view>

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <winrt/base.h>

#include "RCAS/RCAS.h"
#include "Render/D3D12/D3D12Capabilities.h"
#include "Render/D3D12/D3D12Channel.h"
#include "Render/D3D12/D3D12Descriptors.h"
#include "Render/D3D12/D3D12Device.h"
#include "Render/D3D12/D3D12MultiQueueTimer.h"
#include "Render/D3D12/D3D12Queues.h"
#include "Render/D3D12/D3D12ShaderPipeline.h"
#include "Render/FailurePolicy.h"
#include "Render/TemporalProvider.h"
#include "Utils/CSBuffer.h"

namespace cs::render
{
	// Process-wide unified D3D12 backend & D3D11<->D3D12 interop data channel.
	// Replaces the legacy TemporalPipeline-owned InteropBridge:
	// - Initializes independently for all users (fullscreen/borderless, with or without Streamline);
	// - Shares the single ID3D12Device5 & DirectQueue with Upscaling/FrameGeneration when active;
	// - Enforces COMMON return barriers, bounded waits + DRED diagnostics, and deferred release.
	class D3D12Backend
	{
	public:
		static D3D12Backend& Get() noexcept;

		D3D12Backend() = default;
		~D3D12Backend();
		D3D12Backend(const D3D12Backend&) = delete;
		D3D12Backend& operator=(const D3D12Backend&) = delete;

		// Called by TemporalPipeline during proxy SwapChain creation (with optional Streamline hook).
		[[nodiscard]] HRESULT Initialize(
			IDXGIAdapter* a_adapter,
			ID3D11Device* a_device11,
			ID3D11DeviceContext* a_context11,
			d3d12::ID3D12RuntimeHook* a_runtimeHook,
			std::function<void()> a_onFault);

		// Called by D3D11Bootstrap::RunBootstrapPostCreate if Initialize() has not already run
		// (e.g. exclusive fullscreen, Upscaling OFF, or pure GPL-3.0 pack without Streamline).
		[[nodiscard]] HRESULT EnsureStandaloneInitialized(
			IDXGIAdapter* a_adapter,
			ID3D11Device* a_device11,
			ID3D11DeviceContext* a_context11);

		[[nodiscard]] HRESULT Rollback() noexcept;
		[[nodiscard]] HRESULT Drain(std::uint32_t a_timeoutMs = d3d12::kDefaultGpuWaitTimeoutMs) noexcept;

		// Frame boundary pump: reclaims retired COM objects & descriptors with zero GPU stalls.
		void OnFrameEnd() noexcept;

		void NotifyHostFramePresented(std::uint32_t a_presentFlags) noexcept;
		void NotifyHostResize() noexcept;

		[[nodiscard]] bool IsReady() const noexcept;
		[[nodiscard]] bool IsFaulted() const noexcept { return _faulted.load(std::memory_order_acquire); }
		[[nodiscard]] bool IsQuarantined() const noexcept { return IsFaulted(); }
		void Quarantine(std::string_view a_reason) noexcept;
		void MarkQuarantined() noexcept;

		[[nodiscard]] temporal::FailurePolicy& SuperResolutionPolicy() noexcept { return _superResolution; }

		// Safe fault-abandon helper replacing legacy static std::vector COM retention.
		static void AbandonOnFault(IUnknown* a_object) noexcept;
		static void AbandonOnFault(const std::unique_ptr<d3d12::SharedChannelTexture>& a_texture) noexcept;

		// Core sub-system accessors
		[[nodiscard]] ID3D11Device5* GetD3D11Device() const noexcept { return _device11.get(); }
		[[nodiscard]] ID3D11DeviceContext4* GetD3D11Context() const noexcept { return _context11.get(); }
		[[nodiscard]] ID3D12Device* GetD3D12Device() const noexcept { return _device.Get(); }
		[[nodiscard]] ID3D12Device5* GetD3D12Device5() const noexcept { return _device.Get5(); }
		[[nodiscard]] ID3D12Device* NativeDevice() const noexcept { return _device.ExplicitUnwrappedNative(); }
		[[nodiscard]] ID3D12CommandQueue* GetCommandQueue() const noexcept { return _queues.DirectQueue(); }
		[[nodiscard]] ID3D12CommandQueue* GetAsyncComputeQueue() const noexcept { return _queues.AsyncComputeQueue(); }
		[[nodiscard]] ID3D12CommandQueue* GetCopyQueue() const noexcept { return _queues.CopyQueue(); }
		[[nodiscard]] ID3D12CommandQueue* GetRetirementQueue() const noexcept { return _queues.RetirementQueue(); }
		[[nodiscard]] ID3D12Fence* GetRetirementFence12() const noexcept { return _queues.InputRetirementFence12(); }
		[[nodiscard]] ID3D11Fence* GetRetirementFence11() const noexcept { return _queues.InputRetirementFence11(); }
		[[nodiscard]] ID3D12Fence* GetPresentingCompletionFence() const noexcept { return _queues.PresentingCompletionFence(); }
		[[nodiscard]] std::uint64_t NextRetirementValue() noexcept { return _queues.NextInputRetirementValue(); }
		[[nodiscard]] d3d12::D3D12MultiQueueTimer& GetGpuTimer() noexcept { return _queues.GpuTimer(); }
		[[nodiscard]] d3d12::D3D12Descriptors& Descriptors() noexcept { return _descriptors; }
		[[nodiscard]] d3d12::D3D12ShaderPipeline& ShaderPipeline() noexcept { return _shaderPipeline; }
		[[nodiscard]] d3d12::D3D12DeferredReleaseQueue& DeferredRelease() noexcept { return _queues.DeferredRelease(); }
		[[nodiscard]] d3d12::D3D12Queues& Queues() noexcept { return _queues; }
		[[nodiscard]] std::uint64_t NextRetireFenceValue() const noexcept { return _queues.LatestInternalFence() + d3d12::kFramesInFlight + 1ull; }
		[[nodiscard]] IDXGIAdapter* Adapter() const noexcept { return _device.Adapter(); }
		[[nodiscard]] const d3d12::D3D12Capabilities& Capabilities() const noexcept { return _device.Capabilities(); }
		[[nodiscard]] const d3d12::D3D12ChannelBenchmarks& Benchmarks() const noexcept { return _benchmarks; }
		void SetCanonicalDepthShared(bool a_shared) noexcept { _benchmarks.canonicalDepthShared = a_shared; }

		// 3-slot submission helpers (upgraded from 2 slots to eliminate flip-model CPU stalls).
		void CreateSubmissions(
			d3d12::SubmissionRing& a_ring,
			std::string_view a_phase,
			d3d12::QueueType a_queue = d3d12::QueueType::kDirect);
		[[nodiscard]] HRESULT AcquireSubmission(
			d3d12::SubmissionRing& a_ring, std::uint32_t& a_cursor, d3d12::SubmissionRecord*& a_record) noexcept;

		// Directional cross-API sync helpers.
		[[nodiscard]] HRESULT JoinD3D11(d3d12::QueueType a_queue = d3d12::QueueType::kDirect) noexcept;
		[[nodiscard]] std::uint64_t SignalQueue12To11(
			std::uint64_t* a_outInternalFence = nullptr,
			d3d12::QueueType a_queue = d3d12::QueueType::kDirect);
		[[nodiscard]] HRESULT TrySignalQueue12To11(
			std::uint64_t& a_outFence12To11,
			std::uint64_t* a_outInternalFence = nullptr,
			d3d12::QueueType a_queue = d3d12::QueueType::kDirect) noexcept;
		[[nodiscard]] HRESULT D3D11WaitsForQueue(
			std::uint64_t a_fence12To11Value,
			d3d12::QueueType a_queue = d3d12::QueueType::kDirect) noexcept;

		// Unified shared texture factories (creates D3D11 views ONCE — zero COM leaks).
		[[nodiscard]] std::unique_ptr<d3d12::SharedChannelTexture> CreateSharedChannelTexture(
			const D3D11_TEXTURE2D_DESC& a_desc,
			std::string_view a_name,
			d3d12::SharedOrigin a_origin = d3d12::SharedOrigin::kD3D11,
			bool a_allocateBindlessDescriptors = false) const noexcept;

		[[nodiscard]] std::unique_ptr<cs::buffer::Texture2D> CreateSharedTexture2D(
			const D3D11_TEXTURE2D_DESC& a_desc,
			std::string_view a_name,
			d3d12::SharedOrigin a_origin = d3d12::SharedOrigin::kD3D11) const noexcept;

		// Adopts FO4's 4 Color G-Buffer MRTs if created with SHARED_NTHANDLE; reports adopted count (0..4).
		std::uint32_t RefreshAdoptedGBufferTargets() noexcept;
		[[nodiscard]] d3d12::SharedChannelTexture* GetAdoptedGBufferTarget(std::uint32_t a_index) const noexcept;

		// Super-resolution evaluation over the unified D3D12 channel (with strict COMMON return).
		[[nodiscard]] temporal::ProviderResult EvaluateD3D12SuperResolution(
			temporal::ISuperResolutionProvider& a_provider,
			const temporal::SuperResolutionRequest& a_request);

		// Runs the Phase D0 hardware micro-benchmark once on the live device and logs metrics.
		bool RunChannelMicroBenchmark() noexcept;

	private:
		static void BackendLogSink(d3d12::LogLevel a_level, std::string_view a_message) noexcept;

		winrt::com_ptr<ID3D11Device5> _device11;
		winrt::com_ptr<ID3D11DeviceContext4> _context11;
		d3d12::D3D12Device _device;
		d3d12::D3D12Queues _queues;
		d3d12::D3D12Descriptors _descriptors;
		d3d12::D3D12ShaderPipeline _shaderPipeline;

		d3d12::SubmissionRing _srSubmissions;
		std::uint32_t _nextSrSubmission = 0;

		features::RCAS _rcas;
		std::function<void()> _onFault;
		temporal::FailurePolicy _superResolution{ temporal::kSuperResolutionFailureLimit };

		// Adopted engine G-Buffer color MRTs: [0]=AlbedoSpec, [1]=Normal, [2]=Env, [3]=MotionVectors, [4]=Ambient(Rough/Metal/AO/Class).
		std::array<std::unique_ptr<d3d12::SharedChannelTexture>, 5> _adoptedGBuffer;
		std::array<ID3D11Texture2D*, 5> _adoptedGBufferSrc{};

		d3d12::D3D12ChannelBenchmarks _benchmarks{};
		std::atomic<bool> _faulted{ false };
		bool _benchmarkDone = false;
		std::uint32_t _psoSaveCooldownFrames = 0;
	};
}  // namespace cs::render
