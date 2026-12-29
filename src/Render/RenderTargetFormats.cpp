#include "Render/RenderTargetFormats.h"

#include "Log.h"
#include "Render/RenderHooks.h"

#include <d3d11.h>

#include <array>
#include <atomic>
#include <mutex>

namespace cs::engine
{
	namespace
	{
		auto* L = cs::log::Get("cs.render.rendertargetformats");

		using RE::BSGraphics::RenderTargetID;

		// BSGraphics::Renderer::CreateRenderTarget(int aId, const wchar_t* apName, const RenderTargetProperties& aProperties)
		// OG 1.10.163: 0x1D14E50 (AL ID 425575, verified in f4_decomp); NG/AE 1.10.980..1.11.240: AL ID 2276996.
		// Hooking Renderer::CreateRenderTarget directly avoids LooksMenu (f4ee.dll) raw Write5Branch clobbering
		// RenderTargetManager::CreateRenderTarget (43433 / 2277176) when f4ee loads after CommonwealthShaders.
		inline constexpr REL::VariantID kRendererCreateRenderTarget{ 425575, 2276996 };

		constexpr std::size_t kTrackedTargets = static_cast<std::size_t>(RenderTargetID::kCount);
		std::array<std::atomic<DXGI_FORMAT>, kTrackedTargets> g_formats{};
		std::atomic<bool> g_shareGBufferColors{ false };
		std::atomic<bool> g_createTexHookInstalled{ false };
		std::mutex g_createTexHookMutex;
		std::once_flag g_installOnce;
		std::once_flag g_installRendererOnce;

		thread_local bool t_injectSharedNtHandle = false;
		thread_local RenderTargetID t_activeLogicalId = RenderTargetID::kNone;

		[[nodiscard]] bool IsSharedGBufferColorCandidate(RenderTargetID a_id) noexcept
		{
			switch (a_id) {
			case RenderTargetID::kGBufferAlbedoSpecular:
			case RenderTargetID::kGBufferNormal:
			case RenderTargetID::kGBufferEnvironment:
			case RenderTargetID::kGBufferAmbient:
			case RenderTargetID::kGBufferMotionVectors:
				return true;
			default:
				return false;
			}
		}

		struct Device_CreateTexture2D_Hook
		{
			static HRESULT WINAPI thunk(
				ID3D11Device* a_this,
				const D3D11_TEXTURE2D_DESC* a_desc,
				const D3D11_SUBRESOURCE_DATA* a_initialData,
				ID3D11Texture2D** a_ppTexture2D)
			{
				if (t_injectSharedNtHandle && a_desc && !a_initialData &&
					a_desc->Usage == D3D11_USAGE_DEFAULT &&
					a_desc->CPUAccessFlags == 0 &&
					a_desc->SampleDesc.Count == 1 &&
					(a_desc->BindFlags & D3D11_BIND_RENDER_TARGET) != 0 &&
					(a_desc->BindFlags & D3D11_BIND_DEPTH_STENCIL) == 0 &&
					(a_desc->MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) == 0) {
					D3D11_TEXTURE2D_DESC sharedDesc = *a_desc;
					sharedDesc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
					const HRESULT hr = func(a_this, &sharedDesc, nullptr, a_ppTexture2D);
					if (SUCCEEDED(hr) && a_ppTexture2D && *a_ppTexture2D) {
						L->info("Shared G-Buffer RT probe: logicalID={} ({}x{} fmt={}) created with SHARED_NTHANDLE (zero-copy eligible).",
							static_cast<int>(t_activeLogicalId), sharedDesc.Width, sharedDesc.Height,
							static_cast<unsigned>(sharedDesc.Format));
						return hr;
					}
					L->warn("Shared G-Buffer RT probe: logicalID={} rejected SHARED_NTHANDLE (hr={:#010x}); retrying native D3D11 RT.",
						static_cast<int>(t_activeLogicalId), static_cast<std::uint32_t>(hr));
				}
				return func(a_this, a_desc, a_initialData, a_ppTexture2D);
			}
			static inline decltype(&thunk) func = nullptr;
		};

		void EnsureCreateTexture2DHookInstalled() noexcept
		{
			if (g_createTexHookInstalled.load(std::memory_order_acquire)) {
				return;
			}
			std::scoped_lock lock(g_createTexHookMutex);
			if (g_createTexHookInstalled.load(std::memory_order_relaxed)) {
				return;
			}
			auto* rd = RE::BSGraphics::GetRendererData();
			auto* device = rd ? reinterpret_cast<ID3D11Device*>(rd->device) : nullptr;
			if (!device) {
				return;
			}
			// ID3D11Device vtable slot 5 = CreateTexture2D (QI=0, AddRef=1, Release=2, CreateBuffer=3, CreateTex1D=4, CreateTex2D=5).
			auto** vtable = *reinterpret_cast<void***>(device);
			Device_CreateTexture2D_Hook::func = reinterpret_cast<decltype(Device_CreateTexture2D_Hook::func)>(vtable[5]);
			if (cs::hooks::Attach(
					reinterpret_cast<PVOID*>(&Device_CreateTexture2D_Hook::func),
					reinterpret_cast<PVOID>(&Device_CreateTexture2D_Hook::thunk),
					"ID3D11Device::CreateTexture2D(SharedGBuffer)") != NO_ERROR) {
				Device_CreateTexture2D_Hook::func = nullptr;
				L->warn("Could not install selective CreateTexture2D hook for shared G-Buffer probe; using pack fallback.");
			}
			g_createTexHookInstalled.store(true, std::memory_order_release);
		}

		struct Renderer_CreateRenderTarget_Hook
		{
			static std::uint32_t thunk(
				void* a_renderer,
				RenderTargetID a_logicalID,
				const wchar_t* a_name,
				const RE::BSGraphics::RenderTargetProperties* a_properties)
			{
				const bool wantShared = g_shareGBufferColors.load(std::memory_order_relaxed) &&
				                        IsSharedGBufferColorCandidate(a_logicalID);
				if (wantShared) {
					EnsureCreateTexture2DHookInstalled();
				}
				const bool prevInject = t_injectSharedNtHandle;
				const auto prevLogical = t_activeLogicalId;
				t_injectSharedNtHandle = wantShared && (Device_CreateTexture2D_Hook::func != nullptr);
				t_activeLogicalId = a_logicalID;
				const std::uint32_t slot = func(a_renderer, a_logicalID, a_name, a_properties);
				t_injectSharedNtHandle = prevInject;
				t_activeLogicalId = prevLogical;
				return slot;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct CreateRenderTarget_Hook
		{
			static void thunk(
				RE::BSGraphics::RenderTargetManager* a_this,
				RenderTargetID a_logicalID,
				const RE::BSGraphics::RenderTargetProperties* a_properties,
				RE::BSGraphics::RenderTargetCreationMode a_mode)
			{
				const auto index = static_cast<std::size_t>(a_logicalID);
				const auto format = index < kTrackedTargets ? g_formats[index].load(std::memory_order_relaxed) : DXGI_FORMAT_UNKNOWN;
				if (!a_properties || format == DXGI_FORMAT_UNKNOWN) {
					func(a_this, a_logicalID, a_properties, a_mode);
					return;
				}
				// Callers reuse one descriptor; edit in place to keep tail bytes, then restore.
				auto& properties = const_cast<RE::BSGraphics::RenderTargetProperties&>(*a_properties);
				const auto original = properties.format;
				properties.format = static_cast<RE::BSGraphics::Format>(format);
				func(a_this, a_logicalID, a_properties, a_mode);
				properties.format = original;
				L->info("Created render target {} as format {}.", index, static_cast<int>(format));
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void EnsureCreateRenderTargetHookInstalled()
		{
			std::call_once(g_installOnce, [] {
				stl::detour_thunk<CreateRenderTarget_Hook>(RE::ID::BSGraphics::RenderTargetManager::CreateRenderTarget);
			});
		}

		void EnsureRendererCreateRenderTargetHookInstalled()
		{
			std::call_once(g_installRendererOnce, [] {
				stl::detour_thunk<Renderer_CreateRenderTarget_Hook>(kRendererCreateRenderTarget);
			});
		}
	}

	bool RequestRenderTargetFormat(RenderTargetID a_target, DXGI_FORMAT a_format)
	{
		if (!RenderHookRegistrationAllowed("RequestRenderTargetFormat"))
			return false;
		const auto index = static_cast<std::size_t>(a_target);
		if (index >= kTrackedTargets || a_format == DXGI_FORMAT_UNKNOWN)
			return false;
		EnsureCreateRenderTargetHookInstalled();
		auto expected = DXGI_FORMAT_UNKNOWN;
		if (!g_formats[index].compare_exchange_strong(expected, a_format) && expected != a_format) {
			L->warn("Render target {} already requested as format {}; {} rejected.", index,
				static_cast<int>(expected), static_cast<int>(a_format));
			return false;
		}
		L->info("Render target {} will be created as format {}.", index, static_cast<int>(a_format));
		return true;
	}

	void RequestSharedGBufferColorTargets() noexcept
	{
		if (!RenderHookRegistrationAllowed("RequestSharedGBufferColorTargets"))
			return;
		EnsureRendererCreateRenderTargetHookInstalled();
		g_shareGBufferColors.store(true, std::memory_order_release);
		L->info("Armed selective SHARED_NTHANDLE zero-copy probe for 4 FO4 color G-Buffer MRTs (via Renderer::CreateRenderTarget).");
	}
}
