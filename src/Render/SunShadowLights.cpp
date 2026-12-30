#include "Render/SunShadowLights.h"

#include "Log.h"
#include "Render/Annotation.h"
#include "Render/DirectionalShadowLightData.h"
#include "Render/Engine.h"
#include "Render/RenderHooks.h"
#include "Render/RendererContext.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <array>
#include <cstddef>
#include <format>
#include <utility>

namespace cs::engine
{
	namespace
	{
		auto* L = cs::log::Get("cs.render.sunshadowlights");

		struct Slot
		{
			const SunShadowLightLayout* layout = nullptr;
			winrt::com_ptr<ID3D11Buffer> buffer;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
		};

		constexpr std::size_t kMaxLayoutCascades = 4;
		// Large enough for every layout.
		struct alignas(16) Scratch
		{
			std::byte bytes[sizeof(DirectionalShadowLightData<kMaxLayoutCascades>)];
		};

		// The reference keeps the engine array alive under the view.
		struct CascadeView
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
		};

		// Focus-Shadow-safe 2-slice hardware copy of cascades 0..1 for forward & volumetric consumers.
		struct CascadeMirror
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			bool valid = false;
		};

		bool g_hooked = false;
		bool g_mirrorAcquired = false;
		bool g_externalOverrideActive = false;
		winrt::com_ptr<ID3D11ShaderResourceView> g_externalCascadeSrv;
		SunShadowLightState g_state;
		CascadeView g_cascadeView;
		CascadeMirror g_cascadeMirror;
		// Indexed by the layout's cascade count.
		std::array<Slot, kMaxLayoutCascades + 1> g_slots;

		[[nodiscard]] bool EnsureResources(Slot& a_slot)
		{
			if (a_slot.srv)
				return true;
			auto* device = GetDevice();
			if (!device)
				return false;
			const auto stride = static_cast<UINT>(a_slot.layout->stride);
			const D3D11_BUFFER_DESC desc{
				.ByteWidth = stride,
				.Usage = D3D11_USAGE_DYNAMIC,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE,
				.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE,
				.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
				.StructureByteStride = stride
			};
			const Scratch zeroed{};
			const D3D11_SUBRESOURCE_DATA initial{ .pSysMem = &zeroed };
			const D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{
				.Format = DXGI_FORMAT_UNKNOWN,
				.ViewDimension = D3D11_SRV_DIMENSION_BUFFER,
				.Buffer = { .FirstElement = 0, .NumElements = 1 }
			};
			winrt::com_ptr<ID3D11Buffer> buffer;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			if (FAILED(device->CreateBuffer(&desc, &initial, buffer.put())) ||
				FAILED(device->CreateShaderResourceView(buffer.get(), &srvDesc, srv.put()))) {
				L->error("the {}-cascade light data buffer could not be created", a_slot.layout->cascades);
				return false;
			}
			const auto name = std::format("SunShadowLights{}", a_slot.layout->cascades);
			cs::render::annotation::SetName(buffer.get(), name);
			cs::render::annotation::SetName(srv.get(), name + ".SRV");
			a_slot.buffer = std::move(buffer);
			a_slot.srv = std::move(srv);
			return true;
		}

		[[nodiscard]] bool Write(ID3D11DeviceContext* a_context, const Slot& a_slot, const void* a_data)
		{
			return a_slot.buffer && SUCCEEDED(WriteDiscard(a_context, a_slot.buffer.get(), a_data, a_slot.layout->stride));
		}

		[[nodiscard]] bool EnsureCascadeView(const SunCascadeSnapshot& a_snapshot)
		{
			if (g_cascadeView.texture.get() == a_snapshot.texture)
				return true;
			g_cascadeView = {};
			auto* device = GetDevice();
			D3D11_TEXTURE2D_DESC source{};
			a_snapshot.texture->GetDesc(&source);
			if (!device || source.Format != DXGI_FORMAT_R16_TYPELESS || source.ArraySize != a_snapshot.count ||
				source.MipLevels != 1 || source.SampleDesc.Count != 1 || !(source.BindFlags & D3D11_BIND_SHADER_RESOURCE))
				return false;
			const D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{
				.Format = DXGI_FORMAT_R16_UNORM,
				.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY,
				.Texture2DArray = { .MostDetailedMip = 0, .MipLevels = 1, .FirstArraySlice = 0, .ArraySize = source.ArraySize }
			};
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			if (FAILED(device->CreateShaderResourceView(a_snapshot.texture, &srvDesc, srv.put())))
				return false;
			cs::render::annotation::SetName(srv.get(), "SunShadowLights/CascadeArray.SRV");
			g_cascadeView.texture.copy_from(a_snapshot.texture);
			g_cascadeView.srv = std::move(srv);
			L->info("sun cascades: {}x{}x{} R16_TYPELESS, SRV R16_UNORM", source.Width, source.Height, source.ArraySize);
			return true;
		}

		[[nodiscard]] bool UpdateCascadeMirror(ID3D11DeviceContext* a_context, const SunCascadeSnapshot& a_snapshot)
		{
			g_cascadeMirror.valid = false;
			if (!g_mirrorAcquired || !a_context || !a_snapshot.texture || a_snapshot.count == 0u)
				return false;
			D3D11_TEXTURE2D_DESC source{};
			a_snapshot.texture->GetDesc(&source);
			if (source.Format != DXGI_FORMAT_R16_TYPELESS || source.Width == 0u || source.Height == 0u ||
				source.MipLevels != 1u || source.SampleDesc.Count != 1u || source.ArraySize < 1u)
				return false;

			if (!g_cascadeMirror.texture || !g_cascadeMirror.srv ||
				g_cascadeMirror.width != source.Width || g_cascadeMirror.height != source.Height) {
				g_cascadeMirror = {};
				auto* device = GetDevice();
				if (!device)
					return false;
				D3D11_TEXTURE2D_DESC dstDesc{};
				dstDesc.Width = source.Width;
				dstDesc.Height = source.Height;
				dstDesc.MipLevels = 1;
				dstDesc.ArraySize = 2;
				dstDesc.Format = DXGI_FORMAT_R16_TYPELESS;
				dstDesc.SampleDesc.Count = 1;
				dstDesc.Usage = D3D11_USAGE_DEFAULT;
				dstDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				const D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{
					.Format = DXGI_FORMAT_R16_UNORM,
					.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY,
					.Texture2DArray = { .MostDetailedMip = 0, .MipLevels = 1, .FirstArraySlice = 0, .ArraySize = 2 }
				};
				winrt::com_ptr<ID3D11Texture2D> tex;
				winrt::com_ptr<ID3D11ShaderResourceView> srv;
				if (FAILED(device->CreateTexture2D(&dstDesc, nullptr, tex.put())) ||
					FAILED(device->CreateShaderResourceView(tex.get(), &srvDesc, srv.put()))) {
					L->error("failed to create 2-slice sun cascade mirror ({}x{})", source.Width, source.Height);
					return false;
				}
				cs::render::annotation::SetName(tex.get(), "SunShadowLights/CascadeMirror");
				cs::render::annotation::SetName(srv.get(), "SunShadowLights/CascadeMirror.SRV");
				g_cascadeMirror.texture = std::move(tex);
				g_cascadeMirror.srv = std::move(srv);
				g_cascadeMirror.width = source.Width;
				g_cascadeMirror.height = source.Height;
				L->info("sun cascade mirror: {}x{}x2 R16_TYPELESS, SRV R16_UNORM", source.Width, source.Height);
			}

			// Flush DSV binding around CopySubresourceRegion so compressed depth/HiZ metadata resolves cleanly.
			ID3D11RenderTargetView* savedRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
			ID3D11DepthStencilView* savedDSV = nullptr;
			a_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRTVs, &savedDSV);
			a_context->OMSetRenderTargets(0, nullptr, nullptr);

			const UINT slice1 = source.ArraySize > 1u ? 1u : 0u;
			a_context->CopySubresourceRegion(g_cascadeMirror.texture.get(), 0u, 0u, 0u, 0u, a_snapshot.texture, 0u, nullptr);
			a_context->CopySubresourceRegion(g_cascadeMirror.texture.get(), 1u, 0u, 0u, 0u, a_snapshot.texture, slice1, nullptr);

			a_context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRTVs, savedDSV);
			for (auto* rtv : savedRTVs) {
				if (rtv)
					rtv->Release();
			}
			if (savedDSV)
				savedDSV->Release();

			g_cascadeMirror.valid = true;
			return true;
		}

		void Retire()
		{
			g_cascadeMirror.valid = false;
			g_externalOverrideActive = false;
			g_externalCascadeSrv = nullptr;
			if (!g_state.published)
				return;
			g_state.published = false;
			g_state.snapshot = {};
			auto* context = GetImmediateContext();
			if (!context)
				return;
			const Scratch zeroed{};
			for (const auto& slot : g_slots) {
				if (slot.layout && !Write(context, slot, &zeroed))
					L->error("the {}-cascade light data buffer could not be zeroed", slot.layout->cascades);
			}
		}

		// Every acquired layout is built from one snapshot or none is published.
		[[nodiscard]] bool WriteAll(ID3D11DeviceContext* a_context, const SunCascadeSnapshot& a_snapshot)
		{
			if (!a_context)
				return false;
			std::array<Scratch, g_slots.size()> built;
			for (std::size_t i = 0; i < g_slots.size(); ++i) {
				if (g_slots[i].layout && !g_slots[i].layout->build(a_snapshot, &built[i]))
					return false;
			}
			for (std::size_t i = 0; i < g_slots.size(); ++i) {
				if (g_slots[i].layout && !(EnsureResources(g_slots[i]) && Write(a_context, g_slots[i], &built[i])))
					return false;
			}
			return true;
		}

		void Publish()
		{
			if (g_externalOverrideActive && g_state.published) {
				return;
			}
			SunCascadeSnapshot snapshot;
			auto* context = GetImmediateContext();
			auto status = TryGetSunCascades(snapshot);
			if (status == SunCascadeStatus::kOk && !WriteAll(context, snapshot))
				status = SunCascadeStatus::kInvalid;
			if (status != SunCascadeStatus::kOk) {
				// A failed frame must not leave the previous cascades visible.
				Retire();
				g_cascadeView = {};
				g_state.status = status;
				return;
			}
			if (g_mirrorAcquired)
				(void)UpdateCascadeMirror(context, snapshot);
			g_state.status = status;
			g_state.published = true;
			++g_state.generation;
			g_state.snapshot = snapshot;
		}
	}

	bool AcquireSunShadowLights(const SunShadowLightLayout& a_layout)
	{
		if (!g_hooked) {
			// Early: feature callbacks on the same hook read the published state.
			if (!RegisterPostSunShadowRender(Publish, HookPriority::Early))
				return false;
			RegisterPreDeferredLightsImpl(Retire, HookPriority::Early);
			g_hooked = true;
		}
		g_slots[a_layout.cascades].layout = &a_layout;
		return true;
	}

	const SunShadowLightState& GetSunShadowLightState() noexcept
	{
		return g_state;
	}

	ID3D11ShaderResourceView* GetSunCascadeArraySRV() noexcept
	{
		if (!g_state.published)
			return nullptr;
		if (g_externalOverrideActive && g_externalCascadeSrv)
			return g_externalCascadeSrv.get();
		if (!g_state.snapshot.texture || !EnsureCascadeView(g_state.snapshot))
			return nullptr;
		return g_cascadeView.srv.get();
	}

	bool AcquireSunCascadeMirror()
	{
		if (!AcquireSunShadowLights<2>())
			return false;
		g_mirrorAcquired = true;
		return true;
	}

	ID3D11ShaderResourceView* GetSunCascadeMirrorSRV() noexcept
	{
		if (!g_state.published)
			return nullptr;
		if (g_externalOverrideActive && g_externalCascadeSrv)
			return g_externalCascadeSrv.get();
		return g_cascadeMirror.valid ? g_cascadeMirror.srv.get() : nullptr;
	}

	bool PublishExternalSunCascades(
		ID3D11DeviceContext* a_context,
		const SunCascadeSnapshot& a_snapshot,
		ID3D11ShaderResourceView* a_externalArraySrv) noexcept
	{
		if (!a_context || !a_externalArraySrv || a_snapshot.count == 0u || a_snapshot.count > kMaxSunCascades) {
			ClearExternalSunCascades();
			return false;
		}
		if (!WriteAll(a_context, a_snapshot)) {
			ClearExternalSunCascades();
			return false;
		}
		g_externalCascadeSrv.copy_from(a_externalArraySrv);
		g_externalOverrideActive = true;
		g_cascadeMirror.valid = false;
		g_state.status = SunCascadeStatus::kOk;
		g_state.published = true;
		++g_state.generation;
		g_state.snapshot = a_snapshot;
		return true;
	}

	void ClearExternalSunCascades() noexcept
	{
		g_externalOverrideActive = false;
		g_externalCascadeSrv = nullptr;
	}

	ID3D11ShaderResourceView* GetSunShadowLightsSRV(const SunShadowLightLayout& a_layout) noexcept
	{
		auto& slot = g_slots[a_layout.cascades];
		return slot.layout && EnsureResources(slot) ? slot.srv.get() : nullptr;
	}
}
