#include "Render/D3D12/D3D12Channel.h"

#include <algorithm>
#include <format>

#include <dxgi1_2.h>
#include <windows.h>

#include "Render/D3D12/D3D12DeferredRelease.h"

namespace cs::render::d3d12
{
	namespace
	{
		void Emit(LogSink a_log, LogLevel a_level, std::string_view a_msg) noexcept
		{
			if (a_log) {
				a_log(a_level, a_msg);
			}
		}

		void SetD3D11Name(ID3D11DeviceChild* a_obj, std::string_view a_name) noexcept
		{
			if (!a_obj || a_name.empty()) {
				return;
			}
			(void)a_obj->SetPrivateData(
				WKPDID_D3DDebugObjectName,
				static_cast<UINT>(a_name.size()),
				a_name.data());
		}

		bool CreateD3D11Views(
			ID3D11Device5* a_device11,
			SharedChannelTexture& a_tex,
			std::string_view a_name,
			LogSink a_log) noexcept
		{
			const auto& desc = a_tex.desc11;
			const bool isArray = desc.ArraySize > 1u;
			if (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) {
				D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				srvDesc.Format = desc.Format;
				if (isArray) {
					srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
					srvDesc.Texture2DArray.MostDetailedMip = 0;
					srvDesc.Texture2DArray.MipLevels = desc.MipLevels ? desc.MipLevels : 1;
					srvDesc.Texture2DArray.FirstArraySlice = 0;
					srvDesc.Texture2DArray.ArraySize = desc.ArraySize;
				} else {
					srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
					srvDesc.Texture2D.MostDetailedMip = 0;
					srvDesc.Texture2D.MipLevels = desc.MipLevels ? desc.MipLevels : 1;
				}
				const HRESULT hr = a_device11->CreateShaderResourceView(a_tex.texture11.get(), &srvDesc, a_tex.srv11.put());
				if (FAILED(hr)) {
					Emit(a_log, LogLevel::kError, std::format("SharedChannelTexture '{}' CreateSRV failed (fmt={}, hr={:#010x})", a_name, static_cast<unsigned>(desc.Format), static_cast<std::uint32_t>(hr)));
					return false;
				}
				SetD3D11Name(a_tex.srv11.get(), std::string(a_name) + ".SRV");
			}
			if (desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
				uavDesc.Format = desc.Format;
				if (isArray) {
					uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
					uavDesc.Texture2DArray.MipSlice = 0;
					uavDesc.Texture2DArray.FirstArraySlice = 0;
					uavDesc.Texture2DArray.ArraySize = desc.ArraySize;
				} else {
					uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
					uavDesc.Texture2D.MipSlice = 0;
				}
				const HRESULT hr = a_device11->CreateUnorderedAccessView(a_tex.texture11.get(), &uavDesc, a_tex.uav11.put());
				if (FAILED(hr)) {
					Emit(a_log, LogLevel::kError, std::format("SharedChannelTexture '{}' CreateUAV failed (fmt={}, hr={:#010x})", a_name, static_cast<unsigned>(desc.Format), static_cast<std::uint32_t>(hr)));
					return false;
				}
				SetD3D11Name(a_tex.uav11.get(), std::string(a_name) + ".UAV");
			}
			if (desc.BindFlags & D3D11_BIND_RENDER_TARGET) {
				const HRESULT hr = a_device11->CreateRenderTargetView(a_tex.texture11.get(), nullptr, a_tex.rtv11.put());
				if (FAILED(hr)) {
					Emit(a_log, LogLevel::kError, std::format("SharedChannelTexture '{}' CreateRTV failed (fmt={}, hr={:#010x})", a_name, static_cast<unsigned>(desc.Format), static_cast<std::uint32_t>(hr)));
					return false;
				}
				SetD3D11Name(a_tex.rtv11.get(), std::string(a_name) + ".RTV");
			}
			return true;
		}
	}  // namespace

	std::unique_ptr<SharedChannelTexture> SharedChannelTexture::Create(
		ID3D11Device5* a_device11,
		ID3D12Device* a_device12,
		const D3D11_TEXTURE2D_DESC& a_desc,
		std::string_view a_name,
		SharedOrigin a_origin,
		D3D12Descriptors* a_descriptors,
		LogSink a_log) noexcept
	{
		if (!a_device11 || !a_desc.Width || !a_desc.Height) {
			return nullptr;
		}

		auto result = std::make_unique<SharedChannelTexture>();
		const SharedOrigin effectiveOrigin = a_device12 ? a_origin : SharedOrigin::kD3D11Only;

		if (effectiveOrigin == SharedOrigin::kD3D12) {
			D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
			if (a_desc.BindFlags & D3D11_BIND_RENDER_TARGET) {
				flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
			}
			if (a_desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
				flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			}
			if (!(a_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) &&
				(a_desc.BindFlags & D3D11_BIND_DEPTH_STENCIL)) {
				flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
			}

			const D3D12_HEAP_PROPERTIES heapProps{
				.Type = D3D12_HEAP_TYPE_DEFAULT,
				.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
				.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN,
				.CreationNodeMask = 1,
				.VisibleNodeMask = 1
			};
			const D3D12_RESOURCE_DESC resDesc{
				.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
				.Alignment = 0,
				.Width = a_desc.Width,
				.Height = a_desc.Height,
				.DepthOrArraySize = static_cast<UINT16>((std::max)(a_desc.ArraySize, 1u)),
				.MipLevels = static_cast<UINT16>((std::max)(a_desc.MipLevels, 1u)),
				.Format = a_desc.Format,
				.SampleDesc = { .Count = (std::max)(a_desc.SampleDesc.Count, 1u), .Quality = a_desc.SampleDesc.Quality },
				.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
				.Flags = flags
			};
			HRESULT hr = a_device12->CreateCommittedResource(
				&heapProps,
				D3D12_HEAP_FLAG_SHARED,
				&resDesc,
				D3D12_RESOURCE_STATE_COMMON,
				nullptr,
				IID_PPV_ARGS(result->resource12.put()));
			if (FAILED(hr)) {
				Emit(a_log, LogLevel::kError, std::format("SharedChannelTexture '{}' D3D12 CreateCommittedResource failed ({}x{} fmt={} flags={:#x} hr={:#010x})", a_name, a_desc.Width, a_desc.Height, static_cast<unsigned>(a_desc.Format), static_cast<unsigned>(flags), static_cast<std::uint32_t>(hr)));
				return nullptr;
			}

			HANDLE sharedHandle = nullptr;
			hr = a_device12->CreateSharedHandle(result->resource12.get(), nullptr, GENERIC_ALL, nullptr, &sharedHandle);
			if (FAILED(hr) || !sharedHandle) {
				Emit(a_log, LogLevel::kError, std::format("SharedChannelTexture '{}' D3D12 CreateSharedHandle failed (hr={:#010x})", a_name, static_cast<std::uint32_t>(hr)));
				return nullptr;
			}
			hr = a_device11->OpenSharedResource1(sharedHandle, IID_PPV_ARGS(result->texture11.put()));
			CloseHandle(sharedHandle);
			if (FAILED(hr) || !result->texture11) {
				Emit(a_log, LogLevel::kError, std::format("SharedChannelTexture '{}' D3D11 OpenSharedResource1 failed (hr={:#010x})", a_name, static_cast<std::uint32_t>(hr)));
				return nullptr;
			}
			result->texture11->GetDesc(&result->desc11);
			// OpenSharedResource1 may expose all compatible bind flags; respect requested view subset.
			result->desc11.BindFlags = a_desc.BindFlags;
			result->origin = SharedOrigin::kD3D12;
		} else {
			D3D11_TEXTURE2D_DESC desc = a_desc;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.CPUAccessFlags = 0;
			if (a_device12 && effectiveOrigin == SharedOrigin::kD3D11) {
				desc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
			}
			HRESULT hr = a_device11->CreateTexture2D(&desc, nullptr, result->texture11.put());
			if (FAILED(hr) || !result->texture11) {
				Emit(a_log, LogLevel::kError, std::format("SharedChannelTexture '{}' D3D11 CreateTexture2D failed ({}x{} fmt={} bind={:#x} misc={:#x} hr={:#010x})", a_name, desc.Width, desc.Height, static_cast<unsigned>(desc.Format), desc.BindFlags, desc.MiscFlags, static_cast<std::uint32_t>(hr)));
				return nullptr;
			}
			if (a_device12 && effectiveOrigin == SharedOrigin::kD3D11) {
				winrt::com_ptr<IDXGIResource1> dxgiRes;
				hr = result->texture11->QueryInterface(IID_PPV_ARGS(dxgiRes.put()));
				HANDLE sharedHandle = nullptr;
				if (SUCCEEDED(hr) && dxgiRes) {
					hr = dxgiRes->CreateSharedHandle(
						nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &sharedHandle);
				}
				if (SUCCEEDED(hr) && sharedHandle) {
					hr = a_device12->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(result->resource12.put()));
					CloseHandle(sharedHandle);
				}
				if (FAILED(hr) || !result->resource12) {
					Emit(a_log, LogLevel::kError, std::format("SharedChannelTexture '{}' D3D12 OpenSharedHandle failed ({}x{} fmt={} hr={:#010x})", a_name, desc.Width, desc.Height, static_cast<unsigned>(desc.Format), static_cast<std::uint32_t>(hr)));
					return nullptr;
				}
			}
			result->desc11 = desc;
			result->origin = effectiveOrigin;
		}

		result->state12 = D3D12_RESOURCE_STATE_COMMON;
		SetD3D11Name(result->texture11.get(), std::string(a_name) + ".Texture11");
		SetD3D12ObjectName(result->resource12.get(), std::string(a_name) + ".Resource12");

		if (!CreateD3D11Views(a_device11, *result, a_name, a_log)) {
			return nullptr;
		}
		if (a_device12 && a_descriptors && result->resource12) {
			(void)result->EnsureD3D12Descriptors(a_device12, *a_descriptors);
		}
		return result;
	}

	std::unique_ptr<SharedChannelTexture> SharedChannelTexture::AdoptD3D11(
		ID3D11Device5* a_device11,
		ID3D12Device* a_device12,
		ID3D11Texture2D* a_existingTexture11,
		std::string_view a_name,
		D3D12Descriptors* a_descriptors,
		LogSink a_log) noexcept
	{
		if (!a_device11 || !a_device12 || !a_existingTexture11) {
			return nullptr;
		}
		D3D11_TEXTURE2D_DESC desc{};
		a_existingTexture11->GetDesc(&desc);
		if ((desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) == 0) {
			return nullptr;
		}
		winrt::com_ptr<IDXGIResource1> dxgiRes;
		if (FAILED(a_existingTexture11->QueryInterface(IID_PPV_ARGS(dxgiRes.put()))) || !dxgiRes) {
			return nullptr;
		}
		HANDLE sharedHandle = nullptr;
		HRESULT hr = dxgiRes->CreateSharedHandle(
			nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &sharedHandle);
		if (FAILED(hr) || !sharedHandle) {
			Emit(a_log, LogLevel::kWarn, std::format("AdoptD3D11 '{}' CreateSharedHandle failed (hr={:#010x})", a_name, static_cast<std::uint32_t>(hr)));
			return nullptr;
		}
		auto result = std::make_unique<SharedChannelTexture>();
		hr = a_device12->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(result->resource12.put()));
		CloseHandle(sharedHandle);
		if (FAILED(hr) || !result->resource12) {
			Emit(a_log, LogLevel::kWarn, std::format("AdoptD3D11 '{}' OpenSharedHandle failed (hr={:#010x})", a_name, static_cast<std::uint32_t>(hr)));
			return nullptr;
		}

		result->texture11.copy_from(a_existingTexture11);
		result->desc11 = desc;
		result->origin = SharedOrigin::kAdoptedD3D11;
		result->state12 = D3D12_RESOURCE_STATE_COMMON;
		SetD3D12ObjectName(result->resource12.get(), std::string(a_name) + ".Adopted12");
		if (a_descriptors) {
			(void)result->EnsureD3D12Descriptors(a_device12, *a_descriptors);
		}
		return result;
	}

	bool SharedChannelTexture::EnsureD3D12Descriptors(
		ID3D12Device* a_device12, D3D12Descriptors& a_descriptors) noexcept
	{
		if (!a_device12 || !resource12) {
			return false;
		}
		const auto resDesc = resource12->GetDesc();
		const bool isArray = resDesc.DepthOrArraySize > 1u;
		if (srvIndex12 == kInvalidDescriptorIndex &&
			(resDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0) {
			const auto alloc = a_descriptors.AllocatePersistent();
			if (alloc.Valid()) {
				D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				srvDesc.Format = desc11.Format != DXGI_FORMAT_UNKNOWN ? desc11.Format : resDesc.Format;
				srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				if (isArray) {
					srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
					srvDesc.Texture2DArray.MostDetailedMip = 0;
					srvDesc.Texture2DArray.MipLevels = resDesc.MipLevels;
					srvDesc.Texture2DArray.FirstArraySlice = 0;
					srvDesc.Texture2DArray.ArraySize = resDesc.DepthOrArraySize;
				} else {
					srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
					srvDesc.Texture2D.MostDetailedMip = 0;
					srvDesc.Texture2D.MipLevels = resDesc.MipLevels;
				}
				a_device12->CreateShaderResourceView(resource12.get(), &srvDesc, alloc.cpu);
				srvIndex12 = alloc.index;
			}
		}
		if (uavIndex12 == kInvalidDescriptorIndex &&
			(resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
			const auto alloc = a_descriptors.AllocatePersistent();
			if (alloc.Valid()) {
				D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
				uavDesc.Format = desc11.Format != DXGI_FORMAT_UNKNOWN ? desc11.Format : resDesc.Format;
				if (isArray) {
					uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
					uavDesc.Texture2DArray.MipSlice = 0;
					uavDesc.Texture2DArray.FirstArraySlice = 0;
					uavDesc.Texture2DArray.ArraySize = resDesc.DepthOrArraySize;
				} else {
					uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
					uavDesc.Texture2D.MipSlice = 0;
				}
				a_device12->CreateUnorderedAccessView(resource12.get(), nullptr, &uavDesc, alloc.cpu);
				uavIndex12 = alloc.index;
			}
		}
		return srvIndex12 != kInvalidDescriptorIndex || uavIndex12 != kInvalidDescriptorIndex;
	}

	bool SharedChannelTexture::Transition(
		ID3D12GraphicsCommandList* a_list, D3D12_RESOURCE_STATES a_targetState) noexcept
	{
		if (!a_list || !resource12 || state12 == a_targetState) {
			return false;
		}
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition.pResource = resource12.get();
		barrier.Transition.StateBefore = state12;
		barrier.Transition.StateAfter = a_targetState;
		barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		a_list->ResourceBarrier(1, &barrier);
		state12 = a_targetState;
		return true;
	}

	bool SharedChannelTexture::ReturnToCommon(ID3D12GraphicsCommandList* a_list) noexcept
	{
		return Transition(a_list, D3D12_RESOURCE_STATE_COMMON);
	}

	void SharedChannelTexture::RetireDeferred(
		D3D12DeferredReleaseQueue& a_deferred,
		D3D12Descriptors* a_descriptors,
		std::uint64_t a_retireFence) noexcept
	{
		if (a_descriptors) {
			if (srvIndex12 != kInvalidDescriptorIndex) {
				a_descriptors->FreePersistentDeferred(srvIndex12, a_deferred, a_retireFence);
				srvIndex12 = kInvalidDescriptorIndex;
			}
			if (uavIndex12 != kInvalidDescriptorIndex) {
				a_descriptors->FreePersistentDeferred(uavIndex12, a_deferred, a_retireFence);
				uavIndex12 = kInvalidDescriptorIndex;
			}
		}
		if (resource12) {
			a_deferred.EnqueueObject(std::move(resource12), a_retireFence);
		}
		if (rtv11) {
			a_deferred.EnqueueObject(std::move(rtv11), a_retireFence);
		}
		if (uav11) {
			a_deferred.EnqueueObject(std::move(uav11), a_retireFence);
		}
		if (srv11) {
			a_deferred.EnqueueObject(std::move(srv11), a_retireFence);
		}
		if (texture11) {
			a_deferred.EnqueueObject(std::move(texture11), a_retireFence);
		}
	}

	void SharedChannelTexture::AbandonOnFault() noexcept
	{
		(void)resource12.detach();
		(void)rtv11.detach();
		(void)uav11.detach();
		(void)srv11.detach();
		(void)texture11.detach();
		srvIndex12 = kInvalidDescriptorIndex;
		uavIndex12 = kInvalidDescriptorIndex;
	}

	void InteropBatchScope::Use(SharedChannelTexture& a_texture, D3D12_RESOURCE_STATES a_targetState) noexcept
	{
		if (!_list || _ended || !a_texture.resource12) {
			return;
		}
		if (std::find(_tracked.begin(), _tracked.end(), &a_texture) == _tracked.end()) {
			try {
				_tracked.push_back(&a_texture);
			} catch (...) {
			}
		}
		(void)a_texture.Transition(_list, a_targetState);
	}

	void InteropBatchScope::UavBarrier(SharedChannelTexture& a_texture) noexcept
	{
		if (!_list || _ended || !a_texture.resource12) {
			return;
		}
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		barrier.UAV.pResource = a_texture.resource12.get();
		_list->ResourceBarrier(1, &barrier);
	}

	void InteropBatchScope::End() noexcept
	{
		if (_ended || !_list) {
			_ended = true;
			return;
		}
		_ended = true;
		std::vector<D3D12_RESOURCE_BARRIER> barriers;
		try {
			barriers.reserve(_tracked.size());
			for (auto* tex : _tracked) {
				if (tex && tex->resource12 && tex->state12 != D3D12_RESOURCE_STATE_COMMON) {
					D3D12_RESOURCE_BARRIER b{};
					b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
					b.Transition.pResource = tex->resource12.get();
					b.Transition.StateBefore = tex->state12;
					b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
					b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
					barriers.push_back(b);
					tex->state12 = D3D12_RESOURCE_STATE_COMMON;
				}
			}
			if (!barriers.empty()) {
				_list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
			}
		} catch (...) {
			// Fallback one-by-one if reserve threw.
			for (auto* tex : _tracked) {
				if (tex) {
					(void)tex->ReturnToCommon(_list);
				}
			}
		}
		_tracked.clear();
	}
}  // namespace cs::render::d3d12
