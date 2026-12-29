#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

#include <unknwn.h>
#include <winrt/base.h>

namespace cs::render::d3d12
{
	// Fence-driven deferred retirement queue: frees COM objects and descriptor slots
	// once the GPU passes their completion fence, eliminating runtime Drain() stalls
	// and eliminating unsafe process-exit static COM containers.
	class D3D12DeferredReleaseQueue
	{
	public:
		D3D12DeferredReleaseQueue() = default;
		~D3D12DeferredReleaseQueue();

		D3D12DeferredReleaseQueue(const D3D12DeferredReleaseQueue&) = delete;
		D3D12DeferredReleaseQueue& operator=(const D3D12DeferredReleaseQueue&) = delete;

		void EnqueueObject(winrt::com_ptr<IUnknown> a_object, std::uint64_t a_retireFence);
		void EnqueueObject(IUnknown* a_object, std::uint64_t a_retireFence);
		void EnqueueCallback(std::function<void()> a_callback, std::uint64_t a_retireFence);

		// Releases all items whose retireFence <= a_completedFence. Returns count reclaimed.
		std::size_t Reclaim(std::uint64_t a_completedFence) noexcept;

		// Releases everything immediately (call ONLY after GPU drain succeeds).
		void ReleaseAll() noexcept;

		// Abandons COM references safely without calling Release() during catastrophic
		// device-removed / failed-drain teardown, avoiding loader-lock destruction crashes.
		void AbandonOnFault() noexcept;

		[[nodiscard]] std::size_t PendingCount() const noexcept;

	private:
		struct ObjectEntry
		{
			winrt::com_ptr<IUnknown> object;
			std::uint64_t retireFence = 0;
		};

		struct CallbackEntry
		{
			std::function<void()> callback;
			std::uint64_t retireFence = 0;
		};

		mutable std::mutex _mutex;
		std::vector<ObjectEntry> _objects;
		std::vector<CallbackEntry> _callbacks;
	};
}  // namespace cs::render::d3d12
