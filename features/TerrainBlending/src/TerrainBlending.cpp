#include "TerrainBlending.h"
#include "Render/SharedDataLayout.h"
#include "Render/SubstrateSlots.h"

#include "Log.h"
#include "Menu/I18n.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "Render/Annotation.h"
#include "Render/Engine.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameProfiler.h"
#include "Render/PrepassTechnique.h"
#include "Render/RenderHooks.h"
#include "Render/RendererContext.h"
#include "Render/ShaderInjection.h"
#include "Render/SharedData.h"
#include "Telemetry/Telemetry.h"
#include "Utils/CSUtil.h"

#include "RE/B/BSGeometry.h"
#include "RE/B/BSRenderPass.h"
#include "RE/B/BSShaderProperty.h"
#include <REX/TScopeExit.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <d3d11.h>
#include <utility>
#include <vector>
#include <winrt/base.h>

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.terrainblending");

		using ShaderFlag = RE::BSShaderProperty::EShaderPropertyFlag;

		using namespace cs::engine::prepass_technique;

		constexpr float kUnitsPerMeter = 70.0f;

		enum ReplayPass : std::uint32_t
		{
			kStock = 0,
			kColor = 1,
			kData = 2,
			kOpaque = 3
		};

		struct ReplayResources
		{
			winrt::com_ptr<ID3D11Texture2D> depth;
			winrt::com_ptr<ID3D11ShaderResourceView> depthSRV;
			D3D11_TEXTURE2D_DESC depthDesc{};
			std::array<winrt::com_ptr<ID3D11BlendState>, 4> blend;
			std::array<winrt::com_ptr<ID3D11DepthStencilState>, 4> dss;
			std::array<winrt::com_ptr<ID3D11Buffer>, 4> passBuffer;
			std::vector<std::pair<RE::BSRenderPass*, RE::BSRenderPass*>> savedLinks;
			winrt::com_ptr<ID3D11Buffer> zOffsetBuffer;
			TerrainBlending::ReplayDrawCB lastReplayCB{};
			TerrainBlending::ZOffsetCB lastZOffsetCB{};
			bool replayConstantsValid = false;
			bool zOffsetValid = false;
			winrt::com_ptr<ID3D11VertexShader> offsetDepthVS;
			ReplayPass replaying = kStock;
		};

		ReplayResources g_replay;

		void SetBlendTarget(
			D3D11_RENDER_TARGET_BLEND_DESC& a_target, bool a_blend, UINT8 a_mask)
		{
			a_target = {
				.BlendEnable = a_blend,
				.SrcBlend = D3D11_BLEND_SRC_ALPHA,
				.DestBlend = D3D11_BLEND_INV_SRC_ALPHA,
				.BlendOp = D3D11_BLEND_OP_ADD,
				.SrcBlendAlpha = D3D11_BLEND_ONE,
				.DestBlendAlpha = D3D11_BLEND_ZERO,
				.BlendOpAlpha = D3D11_BLEND_OP_ADD,
				.RenderTargetWriteMask = a_mask
			};
		}

		// Colour lerps by PS alpha across every continuous PBR/lighting channel (including RT2 F0/AuxRoughness/AuxTint).
		D3D11_BLEND_DESC ColorBlendDesc()
		{
			D3D11_BLEND_DESC desc{};
			desc.IndependentBlendEnable = TRUE;
			SetBlendTarget(desc.RenderTarget[0], true, 0x7);
			SetBlendTarget(desc.RenderTarget[1], true, 0x3);
			// Phase TB1: blend RT2.x (DielectricF0 in Unified PBR, wetness reflection weight in legacy) smoothly
			// while keeping discrete RT2.yz (bit-packed AuxColor / legacy cubemap ID) and RT2.w in the data pass.
			SetBlendTarget(desc.RenderTarget[2], true, 0x1);
			SetBlendTarget(desc.RenderTarget[3], true, 0x7);
			SetBlendTarget(desc.RenderTarget[4], true, 0x7);
			SetBlendTarget(desc.RenderTarget[5], true, 0x3);
			// Parallax shadow is continuous shading, so it blends like colour.
			SetBlendTarget(desc.RenderTarget[6], true, 0x1);
			SetBlendTarget(desc.RenderTarget[7], false, 0x0);
			return desc;
		}

		// Discrete class / packed / mask channels belong to the height-modulated data pass (RT0.w, RT2.yzw, RT3.w, RT4.w).
		D3D11_BLEND_DESC DataBlendDesc()
		{
			D3D11_BLEND_DESC desc{};
			desc.IndependentBlendEnable = TRUE;
			constexpr std::array<UINT8, 8> masks{ 0x8, 0x0, 0xE, 0x8, 0x8, 0x0, 0x0, 0x0 };
			for (std::size_t slot = 0; slot < masks.size(); ++slot)
				SetBlendTarget(desc.RenderTarget[slot], false, masks[slot]);
			return desc;
		}

		// Fully-in terrain writes what the colour and data draws would together.
		D3D11_BLEND_DESC OpaqueBlendDesc()
		{
			D3D11_BLEND_DESC desc{};
			desc.IndependentBlendEnable = TRUE;
			const auto color = ColorBlendDesc();
			const auto data = DataBlendDesc();
			for (std::size_t slot = 0; slot < std::size(desc.RenderTarget); ++slot)
				SetBlendTarget(desc.RenderTarget[slot], false, color.RenderTarget[slot].RenderTargetWriteMask | data.RenderTarget[slot].RenderTargetWriteMask);
			return desc;
		}

		void CreateReplayState(ID3D11Device* a_device, ReplayPass a_pass, const D3D11_BLEND_DESC& a_blend)
		{
			static constexpr std::array<const char*, 4> kBlendNames{ "", "TerrainBlending/ColorBlend", "TerrainBlending/DataBlend", "TerrainBlending/OpaqueBlend" };
			static constexpr std::array<const char*, 4> kBufferNames{ "", "TerrainBlending/ColorPass.CB", "TerrainBlending/DataPass.CB", "TerrainBlending/OpaquePass.CB" };
			DX::ThrowIfFailed(a_device->CreateBlendState(&a_blend, g_replay.blend[a_pass].put()));
			TerrainBlending::ReplayDrawCB initial{};
			initial.TerrainBlendingPass = a_pass;
			const D3D11_BUFFER_DESC bufferDesc{
				.ByteWidth = sizeof(TerrainBlending::ReplayDrawCB),
				.Usage = D3D11_USAGE_DYNAMIC,
				.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
				.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE
			};
			const D3D11_SUBRESOURCE_DATA data{ .pSysMem = &initial };
			DX::ThrowIfFailed(a_device->CreateBuffer(&bufferDesc, &data, g_replay.passBuffer[a_pass].put()));
			cs::render::annotation::SetName(g_replay.blend[a_pass].get(), kBlendNames[a_pass]);
			cs::render::annotation::SetName(g_replay.passBuffer[a_pass].get(), kBufferNames[a_pass]);
		}

		void CreateReplayDepthStates(ID3D11Device* a_device)
		{
			// kColor (Pass 1): hardware Early-Z/Hi-Z LESS rejects 100% of open terrain (z == z_land_true)
			// and occluded terrain (z_land > z_obj) before PS launch; DepthWriteMask=ZERO preserves z_obj for kData.
			D3D11_DEPTH_STENCIL_DESC colorDss{};
			colorDss.DepthEnable = TRUE;
			colorDss.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
			colorDss.DepthFunc = D3D11_COMPARISON_LESS;
			colorDss.StencilEnable = FALSE;
			DX::ThrowIfFailed(a_device->CreateDepthStencilState(&colorDss, g_replay.dss[kColor].put()));
			cs::render::annotation::SetName(g_replay.dss[kColor].get(), "TerrainBlending/ColorEarlyZ.DSS");

			// kData (Pass 2): hardware Early-Z/Hi-Z LESS rejects 100% of open/occluded terrain; for winning skirt
			// pixels (blend >= 0.5), writes z_land_true + Stencil REPLACE 0 matching vanilla FO4 stencilMode=1.
			D3D11_DEPTH_STENCIL_DESC dataDss{};
			dataDss.DepthEnable = TRUE;
			dataDss.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
			dataDss.DepthFunc = D3D11_COMPARISON_LESS;
			dataDss.StencilEnable = TRUE;
			dataDss.StencilReadMask = 0xFFu;
			dataDss.StencilWriteMask = 0xFFu;
			dataDss.FrontFace = {
				.StencilFailOp = D3D11_STENCIL_OP_KEEP,
				.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP,
				.StencilPassOp = D3D11_STENCIL_OP_REPLACE,
				.StencilFunc = D3D11_COMPARISON_ALWAYS
			};
			dataDss.BackFace = dataDss.FrontFace;
			DX::ThrowIfFailed(a_device->CreateDepthStencilState(&dataDss, g_replay.dss[kData].put()));
			cs::render::annotation::SetName(g_replay.dss[kData].get(), "TerrainBlending/DataEarlyZ.DSS");
		}

		void CreateZOffsetBuffer(ID3D11Device* a_device)
		{
			const TerrainBlending::ZOffsetCB initial{};
			const D3D11_BUFFER_DESC bufferDesc{
				.ByteWidth = sizeof(TerrainBlending::ZOffsetCB),
				.Usage = D3D11_USAGE_DYNAMIC,
				.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
				.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE
			};
			const D3D11_SUBRESOURCE_DATA data{ .pSysMem = &initial };
			DX::ThrowIfFailed(a_device->CreateBuffer(&bufferDesc, &data, g_replay.zOffsetBuffer.put()));
			cs::render::annotation::SetName(g_replay.zOffsetBuffer.get(), "TerrainBlending/ZOffset.CB");
		}

		bool Hold(std::uint32_t a_technique) noexcept
		{
			return TerrainBlending::GetSingleton()->HoldsTechnique(a_technique);
		}

		ID3D11VertexShader* OffsetDepth(const RE::BSGeometry& a_geometry) noexcept
		{
			return TerrainBlending::GetSingleton()->SelectZPrepassShader(a_geometry);
		}
	}

	TerrainBlending* TerrainBlending::GetSingleton()
	{
		static TerrainBlending instance;
		return &instance;
	}

	bool TerrainBlending::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	void TerrainBlending::Load()
	{
		if (!cs::engine::RegisterFeatureShaderBindings(*this, [this](cs::engine::ShaderReplacementRegistration& registration) {
				if (registration.targetId == cs::engine::ShaderInjectionTarget::kDeferredPrepass) {
					registration.bind = [this](ID3D11DeviceContext* a_context) { BindReplayDraw(a_context); };
					// Keep binding while disabled: held draws during a toggle and non-replay draws clearing shared b8.
					registration.bindWhileDisabled = true;
				}
			})) {
			FailLoad("Terrain Blending shader contribution registration failed.");
			return;
		}
		if (!cs::engine::RegisterWorldPrepassHold(
				*this, &Hold, [this](std::span<const cs::engine::HeldPrepassBucket> a_buckets) { Replay(a_buckets); })) {
			FailLoad("Terrain Blending needs the world prepass bucket hold-back.");
			return;
		}
		if (!cs::engine::RegisterWorldZPrepassVertexShader(&OffsetDepth)) {
			FailLoad("Terrain Blending needs the world Z-prepass draw hook to offset terrain depth.");
			return;
		}
		_registrationsReady.store(true, std::memory_order_release);
	}

	void TerrainBlending::OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device)
	{
		CreateReplayState(a_device, kColor, ColorBlendDesc());
		CreateReplayState(a_device, kData, DataBlendDesc());
		CreateReplayState(a_device, kOpaque, OpaqueBlendDesc());
		CreateReplayDepthStates(a_device);
		CreateZOffsetBuffer(a_device);
		g_replay.offsetDepthVS = cs::util::CompileVertexShader("TerrainBlending/OffsetDepth.VS", L"Data\\Shaders\\ZPrePass.hlsl", { { "OFFSET_DEPTH", "" } });
		if (!g_replay.offsetDepthVS) {
			FailLoad("Terrain Blending could not compile the offset Z-prepass vertex shader.");
			return;
		}
		_resourcesReady.store(true, std::memory_order_release);
	}

	void TerrainBlending::DrawSettings()
	{
		using namespace terrain_blending;
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		if (const ui::Section section{ "terrain-blending-physical", i18n::Tr("Height-Modulated Terrain Blending", "次世代高度调制地形过渡") }; section) {
			field(&Settings::blendHeightMeters, { .format = "%.2f m" });
			field(&Settings::heightContrast, { .format = "%.2f" });
			field(&Settings::contactDarkening, { .format = "%.2f" });
			field(&Settings::slopeGating, { .format = "%.2f" });
			field(&Settings::fadeStartMeters, { .format = "%.0f m" });
			field(&Settings::fadeEndMeters, { .format = "%.0f m" });
		}
	}

	std::string_view TerrainBlending::GetRegistrationFailureMessage() const
	{
		return "hooks or shader contributions did not all register";
	}

	bool TerrainBlending::ValidateInjectionPrerequisites(std::string& a_error)
	{
		return RequireSharedData(a_error, "b6 carries no Terrain Blending state");
	}

	bool TerrainBlending::IsOperational() const noexcept
	{
		return IsEnabled() && IsHealthy() &&
		       _resourcesReady.load(std::memory_order_acquire) &&
		       _injectionsOperational.load(std::memory_order_acquire);
	}

	void TerrainBlending::WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB&)
	{
		// terrainBlendingSettings stays in SharedFeatureDataCB for b6 ABI alignment; replay state is bound via b8.
	}

	bool TerrainBlending::HoldsTechnique(std::uint32_t a_technique) const noexcept
	{
		return (a_technique & kLandscape) != 0 && (a_technique & kLodLandscape) == 0 &&
		       IsOperational();
	}

	ID3D11VertexShader* TerrainBlending::SelectZPrepassShader(const RE::BSGeometry& a_geometry) noexcept
	{
		// Only shader properties register Z-prepass passes.
		const auto* property = static_cast<const RE::BSShaderProperty*>(a_geometry.properties[1].get());
		if (!property || !property->flags.all(ShaderFlag::kMultiTextureLandscape) ||
			property->flags.any(ShaderFlag::kLODLandscape) || !IsOperational())
			return nullptr;
		const auto camera = cs::engine::GetCapturedWorldCameraRecord(cs::engine::GetFrameCount());
		if (!camera)
			return nullptr;
		const auto origin = cs::engine::CameraWorldOrigin(*camera);
		const RE::NiPoint3 eye{ origin.x, origin.y, origin.z };
		const auto& bound = a_geometry.worldBound;
		const float fadeEndUnits = _settings.fadeEndMeters * kUnitsPerMeter;
		const float offsetRangeUnits = fadeEndUnits + 10.0f * kUnitsPerMeter;
		if (bound.center.GetDistance(eye) - bound.fRadius > offsetRangeUnits)
			return nullptr;
		if (auto* context = cs::engine::GetImmediateContext(); context && g_replay.zOffsetBuffer) {
			const float blendUnits = _settings.blendHeightMeters * kUnitsPerMeter;
			const ZOffsetCB zcb{
				.PushUnits = (std::max)(blendUnits + 10.0f, 24.0f),
				.PushFadeStart = fadeEndUnits,
				.PushFadeEnd = fadeEndUnits + 8.0f * kUnitsPerMeter,
				.Pad = 0.0f
			};
			if (!g_replay.zOffsetValid || std::memcmp(&g_replay.lastZOffsetCB, &zcb, sizeof(ZOffsetCB)) != 0) {
				if (SUCCEEDED(cs::engine::WriteDiscard(context, g_replay.zOffsetBuffer.get(), zcb))) {
					g_replay.lastZOffsetCB = zcb;
					g_replay.zOffsetValid = true;
				}
			}
			ID3D11Buffer* buf = g_replay.zOffsetBuffer.get();
			context->VSSetConstantBuffers(8u, 1u, &buf);
		}
		_zPassesOffset.fetch_add(1, std::memory_order_relaxed);
		return g_replay.offsetDepthVS.get();
	}

	void TerrainBlending::UpdateReplayConstants(ID3D11DeviceContext* a_context) noexcept
	{
		if (!a_context)
			return;
		const ReplayDrawCB base{
			.TerrainBlendingPass = 0u,
			.TerrainBlendDepthUnits = _settings.blendHeightMeters * kUnitsPerMeter,
			.TerrainHeightContrast = _settings.heightContrast,
			.TerrainContactDarkening = _settings.contactDarkening,
			.TerrainFadeStartUnits = _settings.fadeStartMeters * kUnitsPerMeter,
			.TerrainFadeEndUnits = _settings.fadeEndMeters * kUnitsPerMeter,
			.TerrainSlopeGating = _settings.slopeGating,
			.TerrainBlendingPad = 0.0f
		};
		if (g_replay.replayConstantsValid && std::memcmp(&g_replay.lastReplayCB, &base, sizeof(ReplayDrawCB)) == 0)
			return;
		for (std::uint32_t p = kColor; p <= kOpaque; ++p) {
			if (!g_replay.passBuffer[p])
				continue;
			ReplayDrawCB passCB = base;
			passCB.TerrainBlendingPass = p;
			(void)cs::engine::WriteDiscard(a_context, g_replay.passBuffer[p].get(), passCB);
		}
		g_replay.lastReplayCB = base;
		g_replay.replayConstantsValid = true;
	}

	bool TerrainBlending::CopyObjectDepth(ID3D11DeviceContext* a_context)
	{
		auto* source = cs::engine::GetDepthStencilTexture(RE::BSGraphics::DepthStencilTargetID::kMain);
		if (!source)
			return false;
		D3D11_TEXTURE2D_DESC desc{};
		source->GetDesc(&desc);
		if (desc.Format != DXGI_FORMAT_R24G8_TYPELESS || desc.SampleDesc.Count != 1)
			return false;
		if (!g_replay.depth || g_replay.depthDesc.Width != desc.Width || g_replay.depthDesc.Height != desc.Height) {
			auto* device = cs::engine::GetDevice();
			if (!device)
				return false;
			auto copyDesc = desc;
			copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			copyDesc.MiscFlags = 0;
			copyDesc.CPUAccessFlags = 0;
			copyDesc.Usage = D3D11_USAGE_DEFAULT;
			const D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{
				.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS,
				.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
			};
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			if (FAILED(device->CreateTexture2D(&copyDesc, nullptr, texture.put())) ||
				FAILED(device->CreateShaderResourceView(texture.get(), &viewDesc, view.put())))
				return false;
			cs::render::annotation::SetName(texture.get(), "TerrainBlending/ObjectDepth");
			cs::render::annotation::SetName(view.get(), "TerrainBlending/ObjectDepth.SRV");
			g_replay.depth = std::move(texture);
			g_replay.depthSRV = std::move(view);
			g_replay.depthDesc = copyDesc;
		}
		cs::render::annotation::ScopedEvent timing("TerrainBlending::DepthCopy");
		cs::engine::CopyResourcePreservingOM(a_context, g_replay.depth.get(), source);
		_depthCopies.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	void TerrainBlending::DrawHeld(std::span<const cs::engine::HeldPrepassBucket> a_buckets, std::uint32_t a_pass)
	{
		g_replay.replaying = static_cast<ReplayPass>(a_pass);
		const REX::TScopeExit restore{ []() noexcept { g_replay.replaying = kStock; } };

		// Phase G7-1: ColorReplay and DataReplay blend identically 0.0 beyond fadeEndMeters.
		// Filtering distant landscape quads by worldBound sphere against fadeEndMeters + safety margin
		// cuts ~80-85% of landscape blend overdraw with bit-identical visual output.
		if (a_pass == kColor || a_pass == kData) {
			if (const auto cam = cs::engine::GetCapturedWorldCameraRecord()) {
				const auto eye = cs::engine::CameraWorldOrigin(*cam);
				const float maxDist = _settings.fadeEndMeters * kUnitsPerMeter + 256.0f;
				auto& savedLinks = g_replay.savedLinks;
				if (savedLinks.capacity() < 64u)
					savedLinks.reserve(64u);
				std::uint64_t culled = 0u;

				for (const auto& bucket : a_buckets) {
					if (!bucket.head)
						continue;
					savedLinks.clear();
					RE::BSRenderPass* filteredHead = nullptr;
					RE::BSRenderPass* filteredTail = nullptr;
					for (auto* pass = bucket.head; pass; pass = pass->batchNext) {
						savedLinks.emplace_back(pass, pass->batchNext);
						bool keep = true;
						if (const auto* geom = pass->geometry) {
							const auto& b = geom->worldBound;
							if (b.fRadius > 0.0f && std::isfinite(b.fRadius)) {
								const float dx = b.center.x - eye.x;
								const float dy = b.center.y - eye.y;
								const float dz = b.center.z - eye.z;
								const float reach = maxDist + b.fRadius;
								if ((dx * dx + dy * dy + dz * dz) > (reach * reach)) {
									keep = false;
								}
							}
						}
						if (keep) {
							if (!filteredHead) {
								filteredHead = pass;
							} else {
								filteredTail->batchNext = pass;
							}
							filteredTail = pass;
						} else {
							++culled;
						}
					}
					if (filteredTail)
						filteredTail->batchNext = nullptr;

					const REX::TScopeExit restoreLinks{ [&]() noexcept {
						for (const auto& [pass, origNext] : savedLinks)
							pass->batchNext = origNext;
					} };
					if (filteredHead) {
						cs::engine::HeldPrepassBucket filtered = bucket;
						filtered.head = filteredHead;
						cs::engine::ReplayHeldPrepassBucket(filtered);
					}
				}
				(a_pass == kColor ? _colorPassesCulled : _dataPassesCulled).fetch_add(culled, std::memory_order_relaxed);
				return;
			}
		}

		for (const auto& bucket : a_buckets)
			cs::engine::ReplayHeldPrepassBucket(bucket);
	}

	void TerrainBlending::Replay(std::span<const cs::engine::HeldPrepassBucket> a_buckets)
	{
		std::uint32_t passes = 0;
		for (const auto& bucket : a_buckets)
			for (auto* pass = bucket.head; pass; pass = pass->batchNext)
				++passes;
		_frameBuckets.store(static_cast<std::uint32_t>(a_buckets.size()), std::memory_order_relaxed);
		_framePasses.store(passes, std::memory_order_relaxed);
		_bucketsHeld.fetch_add(a_buckets.size(), std::memory_order_relaxed);
		_passesHeld.fetch_add(passes, std::memory_order_relaxed);
		_replays.fetch_add(1, std::memory_order_relaxed);

		auto* context = cs::engine::GetImmediateContext();
		if (!context || !CopyObjectDepth(context)) {
			// Falls back to the stock opaque landscape draw.
			_unblendedReplays.fetch_add(1, std::memory_order_relaxed);
			DrawHeld(a_buckets, kStock);
			return;
		}
		UpdateReplayConstants(context);
		const REX::TScopeExit clear{ [context]() noexcept {
			ID3D11ShaderResourceView* noView = nullptr;
			ID3D11Buffer* noBuffer = nullptr;
			cs::engine::BindFrameShaderResources(context, cs::engine::ShaderStage::kPixel, cs::render::kTerrainBlendingObjectDepthSlot, 1, &noView);
			cs::engine::BindFrameConstantBuffers(context, cs::engine::ShaderStage::kPixel, cs::render::kTerrainBlendingReplaySlot, 1, &noBuffer);
		} };
		{
			cs::render::annotation::ScopedEvent timing("Render::LandscapePrepass");
			DrawHeld(a_buckets, kOpaque);
		}
		{
			cs::render::annotation::ScopedEvent timing("TerrainBlending::ColorReplay");
			DrawHeld(a_buckets, kColor);
		}
		cs::render::annotation::ScopedEvent timing("TerrainBlending::DataReplay");
		DrawHeld(a_buckets, kData);
	}

	void TerrainBlending::BindReplayDraw(ID3D11DeviceContext* a_context) noexcept
	{
		if (!a_context)
			return;
		const auto pass = g_replay.replaying;
		if (pass == kStock) {
			// b8 is shared with ForwardDraw (PerShader) and PostProcessing (Tonemap) through the persistent pixel
			// slot cache; unbind it once per prepass so non-replay DFPrepass landscape draws read TerrainBlendingPass == 0.
			ID3D11Buffer* noBuffer = nullptr;
			cs::engine::BindInjectionConstantBuffers(a_context, cs::render::kTerrainBlendingReplaySlot, 1, &noBuffer);
			return;
		}
		auto* depth = g_replay.depthSRV.get();
		auto* constants = g_replay.passBuffer[pass].get();
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kTerrainBlendingObjectDepthSlot, 1, &depth);
		cs::engine::BindInjectionConstantBuffers(a_context, cs::render::kTerrainBlendingReplaySlot, 1, &constants);
		// The draw scope restores the captured blend & depth-stencil states after the draw.
		cs::engine::CaptureShaderInjectionBlendState(a_context);
		constexpr float blendFactor[4]{};
		a_context->OMSetBlendState(g_replay.blend[pass].get(), blendFactor, 0xFFFFFFFFu);
		if (g_replay.dss[pass]) {
			cs::engine::CaptureShaderInjectionDepthStencilState(a_context);
			a_context->OMSetDepthStencilState(g_replay.dss[pass].get(), 0u);
		}
		(pass == kOpaque ? _opaqueDraws : pass == kColor ? _colorDraws :
														   _dataDraws)
			.fetch_add(1, std::memory_order_relaxed);
	}

	void TerrainBlending::CollectTelemetry(cs::telemetry::Sink& a_sink) const
	{
		a_sink
			.Field("operational", IsOperational())
			.Field("registrations_ready", _registrationsReady.load(std::memory_order_relaxed))
			.Field("frame_buckets_held", _frameBuckets.load(std::memory_order_relaxed))
			.Field("frame_passes_held", _framePasses.load(std::memory_order_relaxed))
			.Field("buckets_held", _bucketsHeld.load(std::memory_order_relaxed))
			.Field("passes_held", _passesHeld.load(std::memory_order_relaxed))
			.Field("replays", _replays.load(std::memory_order_relaxed))
			.Field("unblended_replays", _unblendedReplays.load(std::memory_order_relaxed))
			.Field("opaque_draws", _opaqueDraws.load(std::memory_order_relaxed))
			.Field("color_draws", _colorDraws.load(std::memory_order_relaxed))
			.Field("data_draws", _dataDraws.load(std::memory_order_relaxed))
			.Field("color_passes_culled", _colorPassesCulled.load(std::memory_order_relaxed))
			.Field("data_passes_culled", _dataPassesCulled.load(std::memory_order_relaxed))
			.Field("depth_copies", _depthCopies.load(std::memory_order_relaxed))
			.Field("z_passes_offset", _zPassesOffset.load(std::memory_order_relaxed));
		cs::render::profiling::CollectPassTimings(a_sink, *this);
	}

	namespace
	{
		struct AutoRegister
		{
			AutoRegister() { FeatureManager::Get().Register(TerrainBlending::GetSingleton()); }
		};
		static AutoRegister _autoRegister;
	}
}
