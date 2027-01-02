// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Render/D3D12/D3D12Channel.h"
#include "Render/D3D12/D3D12Queues.h"
#include "WaterEffectsConstants.h"

#include <array>
#include <cstdint>
#include <memory>
#include <string>

#include <d3d11.h>
#include <d3d12.h>
#include <winrt/base.h>

namespace cs::features::water_effects
{
	// Phase D3-B: True D3D12 AsyncComputeQueue SM6.6 FP16-LDS 512x512x2 GPU FFT ocean wave simulator.
	// - Strictly ZERO JoinD3D11 flush (pure CPU constant buffer inputs -> 100% overlapped with D3D11 deferred frame).
	// - Uses D3D11-spec-compliant ArraySize=1 shared Texture2D outputs per cascade slice (D3D11 forbids SHARED_NTHANDLE
	//   on Texture2DArray) with 2-slot ping-pong ring, copied into WaterEffects' D3D11 Texture2DArray targets lazily right
	//   before first D3D11 water read after GPU-side D3D11WaitFor12 (0.000 ms GPU wait + ~0.015 ms VRAM copy).
	// - Strictly 0.000 ms / 0 MiB when disabled (lazy initialization & immediate release on toggle-off).
	class WaterFftD3D12
	{
	public:
		static constexpr std::uint32_t kResolution = 512u;
		static constexpr std::uint32_t kCascades = 2u;
		static constexpr std::uint32_t kMipCount = 10u;  // 512 .. 1
		static constexpr std::uint32_t kRingSlots = render::d3d12::kFramesInFlight;

		WaterFftD3D12() = default;
		~WaterFftD3D12() { ReleaseAll(); }

		WaterFftD3D12(const WaterFftD3D12&) = delete;
		WaterFftD3D12& operator=(const WaterFftD3D12&) = delete;

		[[nodiscard]] static bool IsSupported() noexcept;

		[[nodiscard]] bool ReloadShaders(std::string* a_error = nullptr) noexcept;
		void ReleaseAll() noexcept;

		[[nodiscard]] bool IsAllocated() const noexcept { return _resourcesReady; }
		[[nodiscard]] std::uint64_t GetVramBytes() const noexcept { return _vramBytes; }
		[[nodiscard]] double GetVramMiB() const noexcept { return static_cast<double>(_vramBytes) / (1024.0 * 1024.0); }

		// Submits the full 512x512x2 FFT + assembly + foam + 10-mip box chain on AsyncComputeQueue.
		// Does NOT wait on D3D11; caller calls PublishToD3D11() lazily before first D3D11 water shader read.
		[[nodiscard]] bool DispatchAsync(
			const WaterWaveCBData& a_cbData,
			bool a_spectrumDirty,
			bool a_enableFoam,
			bool a_clearFoam) noexcept;

		// Enqueues GPU-side D3D11WaitFor12 and copies completed 10-mip slices into WaterEffects' D3D11 Texture2DArrays
		// (idempotent per frame; zero CPU stall).
		void PublishToD3D11(
			ID3D11DeviceContext* a_context,
			ID3D11Texture2D* a_dstDispArray,
			ID3D11Texture2D* a_dstDerivArray,
			ID3D11Texture2D* a_dstFoamArray) noexcept;

	private:
		struct InternalTex
		{
			winrt::com_ptr<ID3D12Resource> resource;
			std::uint32_t srvIndex = render::d3d12::kInvalidDescriptorIndex;
			std::uint32_t uavIndex = render::d3d12::kInvalidDescriptorIndex;
			D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
			std::uint64_t byteSize = 0;

			void Retire(render::d3d12::D3D12DeferredReleaseQueue& a_deferred, render::d3d12::D3D12Descriptors& a_desc, std::uint64_t a_fence) noexcept;
		};

		struct SharedMip2D
		{
			std::unique_ptr<render::d3d12::SharedChannelTexture> channel;
			std::array<std::uint32_t, kMipCount> mipUavs{};
			std::uint64_t byteSize = 0;

			SharedMip2D() { mipUavs.fill(render::d3d12::kInvalidDescriptorIndex); }
			void Retire(render::d3d12::D3D12DeferredReleaseQueue& a_deferred, render::d3d12::D3D12Descriptors& a_desc, std::uint64_t a_fence, bool a_canDefer) noexcept;
		};

		struct OutputSlot
		{
			std::array<SharedMip2D, kCascades> disp;
			std::array<SharedMip2D, kCascades> deriv;
			SharedMip2D foam0;
		};

		bool EnsurePipelines(bool a_preferRuntimeDxc = false, std::string* a_error = nullptr) noexcept;
		bool EnsureResources() noexcept;
		bool CreateInternalArray(DXGI_FORMAT a_format, std::string_view a_name, InternalTex& a_out) noexcept;
		bool CreateSharedMip2D(DXGI_FORMAT a_format, std::string_view a_name, SharedMip2D& a_out) noexcept;

		bool _pipelinesReady = false;
		bool _pipelinesFailed = false;
		bool _resourcesReady = false;
		bool _submissionsReady = false;

		render::d3d12::QueueType _queueType = render::d3d12::QueueType::kAsyncCompute;
		ID3D12PipelineState* _simPso = nullptr;
		ID3D12PipelineState* _butterflyPso = nullptr;

		render::d3d12::SubmissionRing _submissions;
		std::uint32_t _submissionCursor = 0;

		InternalTex _h0;
		InternalTex _spec;
		InternalTex _ping;

		std::array<OutputSlot, kRingSlots> _slots;

		std::uint32_t _outputRingCursor = 0;
		std::uint32_t _pendingSlot = 0;
		std::uint32_t _lastFoamSlot = 0;
		bool _pendingHasFoam = false;
		bool _h0Initialized = false;
		bool _foamInitialized = false;
		std::uint64_t _pendingFence12To11 = 0;
		std::uint64_t _lastSubmittedInternalFence = 0;
		std::uint64_t _vramBytes = 0;
	};
}  // namespace cs::features::water_effects
