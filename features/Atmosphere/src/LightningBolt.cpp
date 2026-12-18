#include "LightningBolt.h"

#include "Log.h"
#include "Render/Annotation.h"
#include "Render/Engine.h"
#include "Render/RenderExtents.h"
#include "Render/SharedData.h"
#include "Render/SubstrateSlots.h"
#include "Utils/CSUtil.h"
#include "Utils/ShaderCompile.h"

#include <algorithm>
#include <cstring>

namespace cs::features::atmosphere
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.atmosphere");
		constexpr auto kBoltShaderPath = L"Data\\Shaders\\FO4\\Atmosphere\\LightningBolt.hlsl";
	}

	bool LightningBoltRenderer::CompileShaders()
	{
		const cs::util::ShaderDefines vsDefines{ { "FO4CS_SUBSTRATE", "1" }, { "LIGHTNING_BOLT_VS", "1" } };
		const cs::util::ShaderDefines psDefines{ { "FO4CS_SUBSTRATE", "1" }, { "LIGHTNING_BOLT_PS", "1" } };
		auto vs = cs::util::CompileShaderAs<ID3D11VertexShader>(kBoltShaderPath, vsDefines, "VS_LightningBolt");
		auto ps = cs::util::CompileShaderAs<ID3D11PixelShader>(kBoltShaderPath, psDefines, "PS_LightningBolt");
		if (!vs || !ps) {
			L->error("Sky & Atmosphere: LightningBolt shader did not compile");
			return false;
		}
		cs::util::detail::SetShaderName(vs.get(), "Atmosphere/LightningBolt.VS");
		cs::util::detail::SetShaderName(ps.get(), "Atmosphere/LightningBolt.PS");
		_vs = std::move(vs);
		_ps = std::move(ps);
		return true;
	}

	bool LightningBoltRenderer::Create(ID3D11Device* a_device)
	{
		if (!a_device)
			return false;
		_device.copy_from(a_device);
		if (!CompileShaders())
			return false;

		winrt::com_ptr<ID3D11Device1> device1;
		if (FAILED(a_device->QueryInterface(IID_PPV_ARGS(device1.put()))))
			return false;
		const D3D_FEATURE_LEVEL level = a_device->GetFeatureLevel();
		if (FAILED(device1->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, _contextState.put())))
			return false;

		D3D11_BLEND_DESC blend{};
		blend.RenderTarget[0].BlendEnable = TRUE;
		blend.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
		blend.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
		blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
		blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
		blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		if (FAILED(a_device->CreateBlendState(&blend, _additiveBlend.put())))
			return false;

		D3D11_RASTERIZER_DESC rast{};
		rast.FillMode = D3D11_FILL_SOLID;
		rast.CullMode = D3D11_CULL_NONE;
		rast.DepthClipEnable = TRUE;
		if (FAILED(a_device->CreateRasterizerState(&rast, _rasterizer.put())))
			return false;

		D3D11_DEPTH_STENCIL_DESC ds{};
		ds.DepthEnable = FALSE;
		ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		if (FAILED(a_device->CreateDepthStencilState(&ds, _depthDisabled.put())))
			return false;

		_cb = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<LightningBoltConstants>());
		_cb->SetName("Atmosphere/LightningBolt.CB");
		return true;
	}

	bool LightningBoltRenderer::ReloadShaders()
	{
		return CompileShaders();
	}

	bool LightningBoltRenderer::EnsureDynamicResources(ID3D11Device* a_device)
	{
		if (_segmentBuffer && _segmentSRV)
			return true;
		if (!a_device)
			return false;
		const D3D11_BUFFER_DESC desc{
			.ByteWidth = static_cast<UINT>(kMaxLightningBoltSegments * sizeof(LightningBoltSegment)),
			.Usage = D3D11_USAGE_DYNAMIC,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE,
			.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE,
			.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			.StructureByteStride = static_cast<UINT>(sizeof(LightningBoltSegment))
		};
		if (FAILED(a_device->CreateBuffer(&desc, nullptr, _segmentBuffer.put())))
			return false;
		const D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{
			.Format = DXGI_FORMAT_UNKNOWN,
			.ViewDimension = D3D11_SRV_DIMENSION_BUFFER,
			.Buffer = { .FirstElement = 0, .NumElements = static_cast<UINT>(kMaxLightningBoltSegments) }
		};
		if (FAILED(a_device->CreateShaderResourceView(_segmentBuffer.get(), &srvDesc, _segmentSRV.put()))) {
			_segmentBuffer = nullptr;
			return false;
		}
		cs::render::annotation::SetName(_segmentBuffer.get(), "Atmosphere/LightningBolt.Segments");
		return true;
	}

	void LightningBoltRenderer::Render(ID3D11DeviceContext* a_context, const LightningBoltInputs& a_inputs, const LightningBoltViews& a_views)
	{
		if (!a_context || !_contextState || !_vs || !_ps || !_cb)
			return;
		if (a_inputs.kind == cs::weather::lightning::BoltKind::kSheet || a_inputs.strikeId == 0u || a_inputs.trunkPulse <= 0.0f)
			return;
		auto* target = cs::engine::GetRenderTargetRTV(RE::BSGraphics::RenderTargetID::kMain);
		auto* texture = cs::engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kMain);
		if (!target || !texture || !a_views.sceneDepth || !a_views.cloudHistory || !a_views.cloudMask)
			return;
		if (!EnsureDynamicResources(_device.get()))
			return;

		// Regenerate and upload the procedural 3D branching segments once per strike.
		if (_cachedStrikeId != a_inputs.strikeId) {
			const LightningBoltSpec spec{
				.kind = a_inputs.kind,
				.seed = a_inputs.seed,
				.anchorRelKm = { a_inputs.anchorRelKm[0], a_inputs.anchorRelKm[1], a_inputs.anchorRelKm[2] },
				.cloudBaseRelKm = a_inputs.cloudBaseRelKm,
				.groundZRelKm = a_inputs.groundZRelKm
			};
			GenerateLightningBolt(spec, _segments);
			_cachedStrikeId = a_inputs.strikeId;
			_cachedSegmentCount = static_cast<UINT>(_segments.size());
			if (_cachedSegmentCount > 0u) {
				D3D11_MAPPED_SUBRESOURCE mapped{};
				if (SUCCEEDED(a_context->Map(_segmentBuffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
					std::memcpy(mapped.pData, _segments.data(), _cachedSegmentCount * sizeof(LightningBoltSegment));
					a_context->Unmap(_segmentBuffer.get(), 0);
				} else {
					_cachedSegmentCount = 0;
				}
			}
		}
		if (_cachedSegmentCount == 0u)
			return;

		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		if (desc.Width == 0 || desc.Height == 0)
			return;
		const auto render = cs::render::GetRenderResolution().render;
		const UINT vpW = render.width > 0u ? (std::min)(render.width, desc.Width) : desc.Width;
		const UINT vpH = render.height > 0u ? (std::min)(render.height, desc.Height) : desc.Height;
		if (vpW == 0 || vpH == 0)
			return;

		const float seedNorm = static_cast<float>((a_inputs.seed * 2654435761u) >> 8) * (1.0f / 16777216.0f);
		const LightningBoltConstants cbData{
			.light = { a_inputs.baseLightRgb[0], a_inputs.baseLightRgb[1], a_inputs.baseLightRgb[2], a_inputs.trunkPulse },
			.anim = { a_inputs.branchPulse, a_inputs.leaderProgress, a_inputs.cloudBaseRelKm,
				a_inputs.kind == cs::weather::lightning::BoltKind::kCloudCrawler ? 1.0f : 0.0f },
			.viewport = { static_cast<float>(vpW), static_cast<float>(vpH),
				1.0f / static_cast<float>(vpW), 1.0f / static_cast<float>(vpH) },
			.motion = { a_inputs.elapsedSec, a_inputs.returnWave, a_inputs.dartProgress, seedNorm }
		};
		_cb->Update(cbData);

		cs::render::annotation::ScopedEvent event("Atmosphere::LightningBolt");
		const cs::render::ScopedContextState scope(a_context, _contextState.get());
		if (!scope.IsActive())
			return;

		const D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(vpW), static_cast<float>(vpH), 0.0f, 1.0f };
		a_context->RSSetViewports(1, &vp);
		a_context->RSSetState(_rasterizer.get());
		a_context->OMSetRenderTargets(1, &target, nullptr);
		a_context->OMSetDepthStencilState(_depthDisabled.get(), 0);
		constexpr float kBlendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
		a_context->OMSetBlendState(_additiveBlend.get(), kBlendFactor, 0xFFFFFFFFu);
		a_context->IASetInputLayout(nullptr);
		a_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		// Bind shared substrate constant buffers (FrameBuffer, SharedData, FO4SharedData) on both VS & PS.
		cs::render::BindSharedData(a_context, cs::engine::ShaderStage::kVertex);
		cs::render::BindSharedData(a_context, cs::engine::ShaderStage::kPixel);

		ID3D11Buffer* cb = _cb->CB();
		a_context->VSSetConstantBuffers(0, 1, &cb);
		a_context->PSSetConstantBuffers(0, 1, &cb);
		ID3D11ShaderResourceView* vsSrvs[1]{ _segmentSRV.get() };
		a_context->VSSetShaderResources(0, 1, vsSrvs);

		ID3D11ShaderResourceView* psSrvs[3]{ a_views.sceneDepth, a_views.cloudHistory, a_views.cloudMask };
		a_context->PSSetShaderResources(0, 3, psSrvs);
		ID3D11ShaderResourceView* skySrvs[4]{ a_views.transmittance, a_views.skyView, a_views.aerial, a_views.ambient };
		ID3D11ShaderResourceView* froxelSrvs[2]{ a_views.froxel, a_views.skyFog };
		ID3D11ShaderResourceView* shaftSrvs[2]{ a_views.farFog, a_views.skyShadow };
		a_context->PSSetShaderResources(cs::render::kAtmosphereSkySlot.first, 4, skySrvs);
		a_context->PSSetShaderResources(cs::render::kAtmosphereFroxelSlot.first, 2, froxelSrvs);
		a_context->PSSetShaderResources(cs::render::kAtmosphereShaftsSlot.first, 2, shaftSrvs);

		ID3D11SamplerState* linearClamp = cs::render::GetLinearClampSampler();
		a_context->PSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &linearClamp);

		a_context->VSSetShader(_vs.get(), nullptr, 0);
		a_context->PSSetShader(_ps.get(), nullptr, 0);
		a_context->Draw(_cachedSegmentCount * 6u, 0);
	}
}
