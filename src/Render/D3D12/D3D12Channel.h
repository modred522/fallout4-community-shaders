#pragma once

#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include <d3d11_4.h>
#include <d3d12.h>
#include <winrt/base.h>

#include "Render/D3D12/D3D12Capabilities.h"
#include "Render/D3D12/D3D12Descriptors.h"

namespace cs::render::d3d12
{
	class D3D12DeferredReleaseQueue;

	enum class SharedOrigin : std::uint8_t
	{
		kD3D11,         // Created by D3D11 (SHARED | SHARED_NTHANDLE), opened on D3D12
		kD3D12,         // Created by D3D12 (HEAP_FLAG_SHARED), opened on D3D11 via OpenSharedResource1
		kAdoptedD3D11,  // Adopted existing engine D3D11 texture that carries SHARED_NTHANDLE
		kD3D11Only      // Local D3D11-only texture (resource12 is null)
	};

	// Strong-contract cross-API 2D texture with explicit D3D12 resource-state tracking,
	// optional persistent Bindless SRV/UAV indices, and clean single-pass D3D11 view creation.
	struct SharedChannelTexture
	{
		winrt::com_ptr<ID3D11Texture2D> texture11;
		winrt::com_ptr<ID3D11ShaderResourceView> srv11;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav11;
		winrt::com_ptr<ID3D11RenderTargetView> rtv11;
		winrt::com_ptr<ID3D12Resource> resource12;

		D3D11_TEXTURE2D_DESC desc11{};
		SharedOrigin origin = SharedOrigin::kD3D11Only;
		D3D12_RESOURCE_STATES state12 = D3D12_RESOURCE_STATE_COMMON;
		std::uint32_t srvIndex12 = kInvalidDescriptorIndex;
		std::uint32_t uavIndex12 = kInvalidDescriptorIndex;

		// Creates a new shared texture (either D3D11-origin or D3D12-origin).
		// Returns nullptr on failure and logs via a_log (never silently leaks partial views).
		[[nodiscard]] static std::unique_ptr<SharedChannelTexture> Create(
			ID3D11Device5* a_device11,
			ID3D12Device* a_device12,
			const D3D11_TEXTURE2D_DESC& a_desc,
			std::string_view a_name,
			SharedOrigin a_origin = SharedOrigin::kD3D11,
			D3D12Descriptors* a_descriptors = nullptr,
			LogSink a_log = nullptr) noexcept;

		// Adopts an already-created D3D11 texture (e.g. an engine G-Buffer RT created with SHARED_NTHANDLE).
		// Returns nullptr cleanly if the texture is not NT-handle shareable.
		[[nodiscard]] static std::unique_ptr<SharedChannelTexture> AdoptD3D11(
			ID3D11Device5* a_device11,
			ID3D12Device* a_device12,
			ID3D11Texture2D* a_existingTexture11,
			std::string_view a_name,
			D3D12Descriptors* a_descriptors = nullptr,
			LogSink a_log = nullptr) noexcept;

		// Allocates persistent Bindless SRV/UAV descriptors on demand (idempotent).
		bool EnsureD3D12Descriptors(ID3D12Device* a_device12, D3D12Descriptors& a_descriptors) noexcept;

		// Transitions resource12 if state12 != a_targetState and returns whether a barrier was emitted.
		bool Transition(ID3D12GraphicsCommandList* a_list, D3D12_RESOURCE_STATES a_targetState) noexcept;
		// Transitions resource12 back to D3D12_RESOURCE_STATE_COMMON for safe D3D11 handoff.
		bool ReturnToCommon(ID3D12GraphicsCommandList* a_list) noexcept;

		// Defers release of COM resources and Bindless descriptors until a_retireFence completes.
		void RetireDeferred(
			D3D12DeferredReleaseQueue& a_deferred,
			D3D12Descriptors* a_descriptors,
			std::uint64_t a_retireFence) noexcept;

		// Abandons COM references safely on catastrophic GPU fault.
		void AbandonOnFault() noexcept;
	};

	// Enforces the cross-API state contract for every SharedChannelTexture touched in a D3D12 batch:
	// tracks all used textures and batches a single COMMON return barrier at End() before handoff to D3D11.
	class InteropBatchScope
	{
	public:
		explicit InteropBatchScope(ID3D12GraphicsCommandList* a_list) noexcept :
			_list(a_list)
		{}
		~InteropBatchScope() noexcept
		{
			End();
		}

		InteropBatchScope(const InteropBatchScope&) = delete;
		InteropBatchScope& operator=(const InteropBatchScope&) = delete;

		// Transitions a_texture to a_targetState and registers it for automatic return to COMMON.
		void Use(SharedChannelTexture& a_texture, D3D12_RESOURCE_STATES a_targetState) noexcept;
		void UavBarrier(SharedChannelTexture& a_texture) noexcept;

		// Flushes all batched COMMON return transitions before ExecuteCommandLists / Signal12To11.
		void End() noexcept;

	private:
		ID3D12GraphicsCommandList* _list = nullptr;
		std::vector<SharedChannelTexture*> _tracked;
		bool _ended = false;
	};
}  // namespace cs::render::d3d12
