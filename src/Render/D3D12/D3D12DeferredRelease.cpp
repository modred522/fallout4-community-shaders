#include "Render/D3D12/D3D12DeferredRelease.h"

#include <algorithm>
#include <utility>

namespace cs::render::d3d12
{
	D3D12DeferredReleaseQueue::~D3D12DeferredReleaseQueue()
	{
		ReleaseAll();
	}

	void D3D12DeferredReleaseQueue::EnqueueObject(
		winrt::com_ptr<IUnknown> a_object, std::uint64_t a_retireFence)
	{
		if (!a_object) {
			return;
		}
		std::scoped_lock lock(_mutex);
		_objects.push_back({ .object = std::move(a_object), .retireFence = a_retireFence });
	}

	void D3D12DeferredReleaseQueue::EnqueueObject(
		IUnknown* a_object, std::uint64_t a_retireFence)
	{
		if (!a_object) {
			return;
		}
		winrt::com_ptr<IUnknown> held;
		held.copy_from(a_object);
		EnqueueObject(std::move(held), a_retireFence);
	}

	void D3D12DeferredReleaseQueue::EnqueueCallback(
		std::function<void()> a_callback, std::uint64_t a_retireFence)
	{
		if (!a_callback) {
			return;
		}
		std::scoped_lock lock(_mutex);
		_callbacks.push_back({ .callback = std::move(a_callback), .retireFence = a_retireFence });
	}

	std::size_t D3D12DeferredReleaseQueue::Reclaim(std::uint64_t a_completedFence) noexcept
	{
		std::vector<winrt::com_ptr<IUnknown>> toRelease;
		std::vector<std::function<void()>> toRun;
		{
			std::scoped_lock lock(_mutex);
			auto objIt = _objects.begin();
			while (objIt != _objects.end()) {
				if (objIt->retireFence <= a_completedFence) {
					toRelease.push_back(std::move(objIt->object));
					*objIt = std::move(_objects.back());
					_objects.pop_back();
				} else {
					++objIt;
				}
			}
			auto cbIt = _callbacks.begin();
			while (cbIt != _callbacks.end()) {
				if (cbIt->retireFence <= a_completedFence) {
					toRun.push_back(std::move(cbIt->callback));
					*cbIt = std::move(_callbacks.back());
					_callbacks.pop_back();
				} else {
					++cbIt;
				}
			}
		}

		// Execute callbacks and drop COM references outside the lock.
		const std::size_t reclaimed = toRelease.size() + toRun.size();
		for (auto& cb : toRun) {
			try {
				cb();
			} catch (...) {
			}
		}
		toRelease.clear();
		return reclaimed;
	}

	void D3D12DeferredReleaseQueue::ReleaseAll() noexcept
	{
		std::vector<ObjectEntry> objects;
		std::vector<CallbackEntry> callbacks;
		{
			std::scoped_lock lock(_mutex);
			objects.swap(_objects);
			callbacks.swap(_callbacks);
		}
		for (auto& entry : callbacks) {
			try {
				if (entry.callback) {
					entry.callback();
				}
			} catch (...) {
			}
		}
		objects.clear();
	}

	void D3D12DeferredReleaseQueue::AbandonOnFault() noexcept
	{
		std::vector<ObjectEntry> objects;
		std::vector<CallbackEntry> callbacks;
		{
			std::scoped_lock lock(_mutex);
			objects.swap(_objects);
			callbacks.swap(_callbacks);
		}
		// Intentionally leak COM refs on failed-drain device-removed fault so live GPU
		// references never cause a driver AV or DllMain loader-lock hang on exit.
		for (auto& entry : objects) {
			(void)entry.object.detach();
		}
		callbacks.clear();
	}

	std::size_t D3D12DeferredReleaseQueue::PendingCount() const noexcept
	{
		std::scoped_lock lock(_mutex);
		return _objects.size() + _callbacks.size();
	}
}  // namespace cs::render::d3d12
