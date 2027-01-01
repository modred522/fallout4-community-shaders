#include "Render/CanonicalDepth.h"

#include "Render/Annotation.h"
#include "Render/D3D12/D3D12Backend.h"
#include "Render/Engine.h"
#include "Render/RenderExtents.h"
#include "Render/RendererContext.h"
#include "Render/ShaderStage.h"
#include "Render/SharedData.h"
#include "Utils/CSBuffer.h"
#include "Utils/CSUtil.h"

#include <REX/TScopeExit.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace cs::render
{
	namespace
	{
		struct alignas(16) CanonicalDepthData
		{
			DirectX::XMFLOAT4X4 nearInverse{}, worldProjection{};
			std::uint32_t allocation[2]{}, active[2]{};
		};
		struct Product
		{
			std::string_view name;
			std::unique_ptr<buffer::Texture2D> depth;
			std::uint32_t publishedFrame = UINT32_MAX;
			Extent lastActive{};
		};
		// The scene product is render-resolution; the output one follows upscaling.
		// Heap-allocated intentional leak-on-exit singletons: avoids destroying D3D12/D3D11 COM
		// resources under LdrpLoaderLock during ExitProcess / OG 1.10.163 qqq teardown.
		Product& scene = *new Product{ "Render::CanonicalDepth" };
		Product& output = *new Product{ "Render::CanonicalDepth.Output" };
		std::unique_ptr<buffer::ConstantBuffer>& constants = *new std::unique_ptr<buffer::ConstantBuffer>{};
		winrt::com_ptr<ID3D11ComputeShader>& shader = *new winrt::com_ptr<ID3D11ComputeShader>{};

		void Resize(Product& a_product, std::uint32_t a_width, std::uint32_t a_height, bool a_shareWithD3D12)
		{
			auto& depth = a_product.depth;
			if (depth && depth->desc.Width == a_width && depth->desc.Height == a_height)
				return;
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = a_width;
			desc.Height = a_height;
			desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.Format = DXGI_FORMAT_R32_FLOAT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

			std::unique_ptr<buffer::Texture2D> texture;
			bool sharedWith12 = false;
			if (a_shareWithD3D12 && D3D12Backend::Get().IsReady()) {
				texture = D3D12Backend::Get().CreateSharedTexture2D(desc, a_product.name);
				sharedWith12 = (texture != nullptr && texture->resource12 != nullptr);
			}
			if (!texture) {
				texture = std::make_unique<buffer::Texture2D>(desc);
				D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
				srv.Format = desc.Format;
				srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				srv.Texture2D.MipLevels = 1;
				texture->CreateSRV(srv);
				D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
				uav.Format = desc.Format;
				uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				texture->CreateUAV(uav);
			}
			const std::string name(a_product.name);
			texture->SetName(name, name + ".SRV", name + ".UAV");
			if (a_shareWithD3D12) {
				D3D12Backend::Get().SetCanonicalDepthShared(sharedWith12);
			}
			if (depth && depth->resource12) {
				auto& backend = D3D12Backend::Get();
				if (backend.IsFaulted()) {
					D3D12Backend::AbandonOnFault(depth->resource12.detach());
				} else if (backend.IsReady()) {
					backend.DeferredRelease().EnqueueObject(
						depth->resource12.get(), backend.NextRetireFenceValue());
				}
			}
			depth = std::move(texture);
			a_product.lastActive = {};
		}

		bool Update(Product& a_product, ID3D11DeviceContext* a_context, const engine::WorldCameraRecord& a_camera,
			const DirectX::XMFLOAT4X4& a_projection, Extent a_active)
		{
			if (a_product.publishedFrame == a_camera.frameCount)
				return true;
			a_product.publishedFrame = UINT32_MAX;
			auto* source = engine::GetSceneDepthSRV();
			const auto nearInverse = engine::GetPrepassFirstPersonProjectionInverse();
			if (!a_context || !shader || !constants || !source || !nearInverse)
				return false;
			winrt::com_ptr<ID3D11Resource> resource;
			source->GetResource(resource.put());
			const auto texture = resource.try_as<ID3D11Texture2D>();
			if (!texture)
				return false;
			D3D11_TEXTURE2D_DESC desc{};
			texture->GetDesc(&desc);
			if (desc.SampleDesc.Count != 1 || !a_active.IsValid())
				return false;
			Resize(a_product, desc.Width, desc.Height, &a_product == &scene);
			CanonicalDepthData data{};
			data.nearInverse = *nearInverse;
			DirectX::XMStoreFloat4x4(&data.worldProjection, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_projection)));
			data.allocation[0] = desc.Width;
			data.allocation[1] = desc.Height;
			data.active[0] = (std::min)(desc.Width, a_active.width);
			data.active[1] = (std::min)(desc.Height, a_active.height);
			constants->Update(data);
			annotation::ScopedEvent annotationScope(a_product.name);
			// Save/restore ONLY the single kCanonicalDepthSlot SRV on VS/PS/CS (3 COM slots instead of 3x33 = 99).
			winrt::com_ptr<ID3D11ShaderResourceView> savedVs, savedPs, savedCs;
			a_context->VSGetShaderResources(kCanonicalDepthSlot, 1, savedVs.put());
			a_context->PSGetShaderResources(kCanonicalDepthSlot, 1, savedPs.put());
			a_context->CSGetShaderResources(kCanonicalDepthSlot, 1, savedCs.put());
			REX::TScopeExit restore([&] {
				ID3D11ShaderResourceView* vs = savedVs.get();
				ID3D11ShaderResourceView* ps = savedPs.get();
				ID3D11ShaderResourceView* cs = savedCs.get();
				if (vs)
					a_context->VSSetShaderResources(kCanonicalDepthSlot, 1, &vs);
				if (ps)
					a_context->PSSetShaderResources(kCanonicalDepthSlot, 1, &ps);
				if (cs)
					a_context->CSSetShaderResources(kCanonicalDepthSlot, 1, &cs);
			});
			ID3D11ShaderResourceView* absent = nullptr;
			if (savedVs)
				a_context->VSSetShaderResources(kCanonicalDepthSlot, 1, &absent);
			if (savedPs)
				a_context->PSSetShaderResources(kCanonicalDepthSlot, 1, &absent);
			if (savedCs)
				a_context->CSSetShaderResources(kCanonicalDepthSlot, 1, &absent);
			{
				engine::ComputeOMScope scope(a_context);
				auto* uav = a_product.depth->uav.get();
				auto* cb = constants->CB();
				a_context->CSSetShaderResources(0, 1, &source);
				a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
				a_context->CSSetConstantBuffers(0, 1, &cb);
				a_context->CSSetShader(shader.get(), nullptr, 0);
				// Full-allocation dispatch only when border pixels need clearing to 1.0 (resize or active shrink);
				// steady-state frames only dispatch the active render extent for 100% bit-identical output.
				const bool needsBorderClear =
					!a_product.lastActive.IsValid() ||
					data.active[0] < a_product.lastActive.width ||
					data.active[1] < a_product.lastActive.height;
				const std::uint32_t dispatchW = needsBorderClear ? desc.Width : data.active[0];
				const std::uint32_t dispatchH = needsBorderClear ? desc.Height : data.active[1];
				a_context->Dispatch((dispatchW + 7u) / 8u, (dispatchH + 7u) / 8u, 1u);
				a_product.lastActive = { data.active[0], data.active[1] };
			}
			a_product.publishedFrame = a_camera.frameCount;
			return true;
		}
	}

	void InitializeCanonicalDepth(ID3D11Device* a_device)
	{
		if (!a_device)
			return;
		shader = util::RequireComputeShader("Render/CanonicalDepth.CS", L"Data\\Shaders\\FO4\\CanonicalDepthCS.hlsl");
		constants = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<CanonicalDepthData>());
		constants->SetName("Render/CanonicalDepth.Constants");
	}

	void UpdateCanonicalDepth(ID3D11DeviceContext* a_context, const engine::WorldCameraRecord& a_camera)
	{
		// The jittered world projection rasterizes the g-buffer.
		Update(scene, a_context, a_camera, a_camera.Projection, GetRenderResolution().render);
		// One-shot Phase D0 micro-benchmark when CW_D3D12_BENCH=1 or .d0_bench sentinel exists (zero steady-state cost).
		static std::atomic<bool> benchTriggered{ false };
		if (!benchTriggered.load(std::memory_order_relaxed) && D3D12Backend::Get().IsReady()) {
			char envBuf[8]{};
			std::size_t envLen = 0;
			bool wantBench = (getenv_s(&envLen, envBuf, "CW_D3D12_BENCH") == 0 && envLen > 1 && envBuf[0] == '1');
			if (!wantBench) {
				std::error_code ec;
				wantBench = std::filesystem::exists(L"Data\\F4SE\\Plugins\\CommonwealthShaders\\.d0_bench", ec);
			}
			if (wantBench) {
				if (!benchTriggered.exchange(true, std::memory_order_acq_rel)) {
					(void)D3D12Backend::Get().RunChannelMicroBenchmark();
				}
			} else {
				benchTriggered.store(true, std::memory_order_relaxed);
			}
		}
	}

	ID3D11ShaderResourceView* UpdateOutputCanonicalDepth(ID3D11DeviceContext* a_context, const engine::WorldCameraRecord& a_camera)
	{
		// Unjittered and live: the resolve resets the ratio, not the latch.
		return Update(output, a_context, a_camera, a_camera.ProjectionUnjittered, ReadLiveResolution().render) ? output.depth->srv.get() : nullptr;
	}

	ID3D11ShaderResourceView* GetCanonicalSceneDepthSRV() noexcept
	{
		const auto* state = engine::GetGraphicsState();
		return state && scene.publishedFrame == state->frameCount && scene.depth ? scene.depth->srv.get() : nullptr;
	}

	ID3D12Resource* GetCanonicalSceneDepthResource12() noexcept
	{
		const auto* state = engine::GetGraphicsState();
		return state && scene.publishedFrame == state->frameCount && scene.depth ? scene.depth->resource12.get() : nullptr;
	}
}
