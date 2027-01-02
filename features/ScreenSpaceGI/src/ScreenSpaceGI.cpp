#include "ScreenSpaceGI.h"
#include "GlobalIllumination.h"
#include "Render/SharedDataLayout.h"
#include "Render/SubstrateSlots.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <vector>

#include "Log.h"
#include "LogThrottle.h"
#include "Menu/I18n.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "Render/Annotation.h"
#include "Render/CanonicalDepth.h"
#include "Render/ComputePasses.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/FrameProfiler.h"
#include "Render/FrameState.h"
#include "Render/PrepassVertexAO.h"
#include "Render/RenderExtents.h"
#include "Render/RenderHooks.h"
#include "Render/RendererContext.h"
#include "Render/ShaderInjection.h"
#include "Render/SharedData.h"
#include "Telemetry/Telemetry.h"
#include "UI/NativeWidgetsBridge.h"
#include "Utils/CSUtil.h"

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.screenspacegi");
		using RT = RE::BSGraphics::RenderTargetID;
		using cs::render::CreateComputeTexture;

		constexpr const wchar_t* kVBAOShaderPath = L"Data\\Shaders\\FO4\\ScreenSpaceGI\\VBAO.hlsl";
		constexpr float kUnitsPerMeter = 70.0f;

		constexpr UINT DivUp(UINT a_n, UINT a_d) noexcept
		{
			return (a_n + a_d - 1u) / a_d;
		}

		double TextureBytes(const std::unique_ptr<cs::buffer::Texture2D>& a_tex) noexcept
		{
			if (!a_tex)
				return 0.0;
			const auto& d = a_tex->desc;
			double bpp = 4.0;
			switch (d.Format) {
			case DXGI_FORMAT_R8_UNORM:
				bpp = 1.0;
				break;
			case DXGI_FORMAT_R8G8_UNORM:
			case DXGI_FORMAT_R16_UNORM:
			case DXGI_FORMAT_R16_FLOAT:
				bpp = 2.0;
				break;
			case DXGI_FORMAT_R11G11B10_FLOAT:
			case DXGI_FORMAT_R16G16_FLOAT:
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R10G10B10A2_UNORM:
				bpp = 4.0;
				break;
			case DXGI_FORMAT_R16G16B16A16_FLOAT:
				bpp = 8.0;
				break;
			default:
				bpp = 4.0;
				break;
			}
			double total = 0.0;
			UINT w = d.Width;
			UINT h = d.Height;
			const UINT mips = std::max(1u, d.MipLevels);
			for (UINT m = 0; m < mips; ++m) {
				total += static_cast<double>(w) * static_cast<double>(h) * bpp;
				w = std::max(1u, w >> 1u);
				h = std::max(1u, h >> 1u);
			}
			return total;
		}
	}

	ScreenSpaceGI* ScreenSpaceGI::GetSingleton()
	{
		static ScreenSpaceGI instance;
		return &instance;
	}

	bool ScreenSpaceGI::Configure(const toml::table& a_config, std::string& a_error)
	{
		if (!_live.Configure(a_config, a_error))
			return false;
		QueueReset("configure");
		return true;
	}

	void ScreenSpaceGI::OnSettingsChanged(const Settings& a_previous)
	{
		if (a_previous.vbHalfResolution != _settings.vbHalfResolution ||
			a_previous.enableTemporalDenoiser != _settings.enableTemporalDenoiser) {
			QueueReset("live_settings");
		}
	}

	void ScreenSpaceGI::Load()
	{
		if (!cs::engine::RegisterFeatureShaderBindings(*this, cs::engine::AttachPrepassVertexAO)) {
			FailLoad("VB-GTAO shader contribution registration failed.");
			return;
		}
		// HookPriority::Early guarantees native VB-GTAO builds its shared half-res linear depth pyramid
		// BEFORE GlobalIllumination::OnPostDeferredLights() (HookPriority::Default) runs GINearFieldCS.
		cs::engine::RegisterPostDeferredLightsImpl(
			*this,
			[] {
				GetSingleton()->OnPostDeferredLights();
				GetSingleton()->Prepass();
			},
			cs::engine::HookPriority::Early);
		if (!cs::engine::RegisterPostDeferredPrePass(*this, [] { GetSingleton()->ApplyVanillaSSAO(); }))
			L->warn("Vanilla SSAO control could not register; the engine's AO stays as configured.");
		_registrationsReady = true;
	}

	void ScreenSpaceGI::ApplyVanillaSSAO()
	{
		auto* sao = cs::engine::GetScalableAOCompute();
		if (!sao)
			return;
		if (!_vanillaSSAOSnapshot)
			_vanillaSSAOSnapshot = sao->saoToggleState;
		// FO4: DrawModel and console commands rewrite both native AO bits.
		const bool vanilla = !IsEnabled() || _settings.enableVanillaSSAO;
		const bool applied = vanilla && *_vanillaSSAOSnapshot;
		sao->saoToggleState = applied;
		// Phase P5-A (V-1): When CS SSR/RT Reflections suppresses vanilla ISSSLR (195..198), nothing consumes
		// SAO_CS's 5-pass depth pyramid -> turn sao->isActive off cleanly when vanilla SSAO is disabled!
		const bool needsSslrDepthPyramid = sao->saoEnabled && !cs::engine::IsVanillaDeferredSSLRSuppressed();
		sao->isActive = applied || needsSslrDepthPyramid;
		_vanillaSSAOApplied = applied;
	}

	bool ScreenSpaceGI::CompileShaders(std::string* a_error)
	{
		auto vbaoDepthCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(
			kVBAOShaderPath, { { "FO4CS_SUBSTRATE", "1" }, { "CS_VBAO_DEPTH_PYRAMID", "1" } }, "CS_VBAODepthPyramid");
		auto vbaoTraceCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(
			kVBAOShaderPath, { { "FO4CS_SUBSTRATE", "1" }, { "CS_VBAO_TRACE", "1" } }, "CS_VBAOTrace");
		auto vbaoUpsampleCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(
			kVBAOShaderPath, { { "FO4CS_SUBSTRATE", "1" }, { "CS_VBAO_UPSAMPLE", "1" } }, "CS_VBAOUpsample");

		const bool ok = static_cast<bool>(vbaoDepthCS) && static_cast<bool>(vbaoTraceCS) && static_cast<bool>(vbaoUpsampleCS);
		if (ok) {
			cs::render::annotation::SetName(vbaoDepthCS.get(), "SSGI/VBAODepthPyramid.CS");
			cs::render::annotation::SetName(vbaoTraceCS.get(), "SSGI/VBAOTrace.CS");
			cs::render::annotation::SetName(vbaoUpsampleCS.get(), "SSGI/VBAOUpsample.CS");
			_vbaoDepthPyramidCS = std::move(vbaoDepthCS);
			_vbaoTraceCS = std::move(vbaoTraceCS);
			_vbaoUpsampleCS = std::move(vbaoUpsampleCS);
		} else if (a_error) {
			*a_error = "Failed to compile native FO4 VB-GTAO compute shaders (FO4/ScreenSpaceGI/VBAO.hlsl).";
		}

		_recompile = false;
		QueueReset("shader_configuration");
		return ok;
	}

	bool ScreenSpaceGI::ReloadShaders(std::string& a_error)
	{
		if (!CompileShaders(&a_error))
			return false;
		QueueReset("reload_shaders");
		L->info("Native FO4 VB-GTAO shaders reloaded cleanly.");
		return true;
	}

	void ScreenSpaceGI::QueueReset(const char* a_reason) noexcept
	{
		_resetReason = a_reason;
		_queuedReset = true;
	}

	void ScreenSpaceGI::OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device)
	{
		if (!_registrationsReady || !a_device)
			return;
		try {
			_vbaoConstants = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<VBAOCB>());
			_consumer = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<ConsumerCB>());
			_consumerData.reset();
			_vbaoConstants->SetName("SSGI/VBAOConstants.Buffer");
			_consumer->SetName("SSGI/Consumer.Buffer");
			_failed = !CompileShaders();
		} catch (const std::exception& e) {
			_failed = true;
			L->error("Native VB-GTAO initialization failed: {}", e.what());
		}
	}

	bool ScreenSpaceGI::EnsureVBAOResources(UINT a_screenW, UINT a_screenH, UINT a_renderW, UINT a_renderH)
	{
		if (!a_screenW || !a_screenH || !a_renderW || !a_renderH)
			return false;
		const UINT halfW = std::max(1u, DivUp(a_renderW, 2u));
		const UINT halfH = std::max(1u, DivUp(a_renderH, 2u));
		const bool halfRes = _settings.vbHalfResolution;
		const UINT workW = halfRes ? halfW : a_renderW;
		const UINT workH = halfRes ? halfH : a_renderH;

		if (_vbaoReady && _vbao.screenW == a_screenW && _vbao.screenH == a_screenH &&
			_vbao.renderW == a_renderW && _vbao.renderH == a_renderH &&
			_vbao.workW == workW && _vbao.workH == workH && _vbao.halfRes == halfRes)
			return true;

		try {
			_vbaoReady.store(false, std::memory_order_release);
			auto* device = cs::engine::GetDevice();
			auto* context = cs::engine::GetImmediateContext();
			if (!device || !context)
				return false;

			VBAOResources res{};
			res.screenW = a_screenW;
			res.screenH = a_screenH;
			res.renderW = a_renderW;
			res.renderH = a_renderH;
			res.halfW = halfW;
			res.halfH = halfH;
			res.workW = workW;
			res.workH = workH;
			res.halfRes = halfRes;

			res.depthPyramid.texture = CreateComputeTexture(halfW, halfH, DXGI_FORMAT_R16_FLOAT, "SSGI/VBAODepthPyramid", 5);
			for (UINT m = 0; m < res.depthPyramid.texture->desc.MipLevels && m < 5u; ++m) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
				desc.Format = DXGI_FORMAT_R16_FLOAT;
				desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				desc.Texture2D.MipSlice = m;
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(
					res.depthPyramid.texture->resource.get(), &desc, res.depthPyramid.uavs[m].put()));
				cs::render::annotation::SetName(res.depthPyramid.uavs[m].get(), std::format("SSGI/VBAODepthPyramid[{}].UAV", m));
			}

			res.prevDepth = CreateComputeTexture(halfW, halfH, DXGI_FORMAT_R16_FLOAT, "SSGI/VBAOPrevDepth");
			for (UINT i = 0; i < 2; ++i)
				res.history[i] = CreateComputeTexture(workW, workH, DXGI_FORMAT_R16G16B16A16_FLOAT, std::format("SSGI/VBAOHistory[{}]", i));
			res.output = CreateComputeTexture(a_renderW, a_renderH, DXGI_FORMAT_R8G8B8A8_UNORM, "SSGI/VBAOBentNormalAO");

			const float clearDepth[4]{ 60000.0f, 0.0f, 0.0f, 0.0f };
			const float clearHist[4]{ 0.0f, 0.0f, 1.0f, 1.0f };
			const float clearOut[4]{ 0.5f, 0.5f, 1.0f, 1.0f };
			context->ClearUnorderedAccessViewFloat(res.prevDepth->uav.get(), clearDepth);
			for (auto& h : res.history)
				context->ClearUnorderedAccessViewFloat(h->uav.get(), clearHist);
			context->ClearUnorderedAccessViewFloat(res.output->uav.get(), clearOut);

			_vbao = std::move(res);
			_vbaoHistoryIndex = 0u;
			_vbaoHistoryValid = false;
			++_generation;
			const auto totalBytes = static_cast<std::uint64_t>(
				TextureBytes(_vbao.depthPyramid.texture) +
				TextureBytes(_vbao.prevDepth) +
				TextureBytes(_vbao.history[0]) +
				TextureBytes(_vbao.history[1]) +
				TextureBytes(_vbao.output));
			_allocatedVramBytes.store(totalBytes, std::memory_order_relaxed);
			_vbaoReady.store(true, std::memory_order_release);
			L->info("Native FO4 VB-GTAO + Bent Normal resources ready (screen {}x{}, render {}x{}, work {}x{}, {:.2f} MB VRAM).",
				a_screenW, a_screenH, a_renderW, a_renderH, workW, workH, ComputeAllocatedVRAMMB());
			return true;
		} catch (const std::exception& e) {
			_failed = true;
			_allocatedVramBytes.store(0ull, std::memory_order_relaxed);
			L->error("Native VB-GTAO resource creation failed: {}", e.what());
			return false;
		}
	}

	double ScreenSpaceGI::ComputeAllocatedVRAMMB() const noexcept
	{
		if (!_vbaoReady.load(std::memory_order_acquire))
			return 0.0;
		return static_cast<double>(_allocatedVramBytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0);
	}

	ScreenSpaceGI::SharedDepthPyramidView ScreenSpaceGI::GetSharedHalfDepthPyramid() const noexcept
	{
		const auto* state = cs::engine::GetGraphicsState();
		if (!IsEnabled() ||
			!_vbaoReady.load(std::memory_order_acquire) ||
			!_produced.load(std::memory_order_acquire) ||
			!state || !_hasFrame || _lastFrame != state->frameCount ||
			!_vbao.depthPyramid.texture)
			return {};
		return SharedDepthPyramidView{
			.srv = _vbao.depthPyramid.texture->srv.get(),
			.halfWidth = _vbao.halfW,
			.halfHeight = _vbao.halfH,
			.renderWidth = _vbao.renderW,
			.renderHeight = _vbao.renderH
		};
	}

	void ScreenSpaceGI::OnPostDeferredLights()
	{
		auto* state = cs::engine::GetGraphicsState();
		auto* context = cs::engine::GetImmediateContext();
		if (!_registrationsReady || !state || !context)
			return;
		if (_hasFrame && _lastFrame == state->frameCount) {
			++_repeats;
			return;
		}
		_hasFrame = true;
		_lastFrame = state->frameCount;
		_produced.store(false, std::memory_order_release);
		_binds = 0;
		_historyUsed = false;
		_cameraReady = false;
		_motionAvailable = false;
		if (const auto resets = cs::render::GetFrameState().resets)
			QueueReset(cs::render::ResetLabel(resets));
		if (!IsEnabled()) {
			_shortRangeActive.store(false, std::memory_order_release);
			cs::render::profiling::MarkPassSkipped("ScreenSpaceGI::VBAO");
			return;
		}
		if (_recompile && !CompileShaders()) {
			_failed = true;
			cs::render::profiling::MarkPassSkipped("ScreenSpaceGI::VBAO");
			return;
		}
		if (!_vbaoConstants || !_vbaoDepthPyramidCS || !_vbaoTraceCS || !_vbaoUpsampleCS) {
			cs::render::profiling::MarkPassSkipped("ScreenSpaceGI::VBAO");
			return;
		}

		const auto camera = cs::engine::GetCapturedWorldCameraRecord(cs::engine::GetFrameCount());
		_cameraReady = camera.has_value();
		if (!camera) {
			QueueReset("missing_camera");
			cs::render::profiling::MarkPassSkipped("ScreenSpaceGI::VBAO");
			return;
		}
		const auto origin = cs::engine::CameraWorldOrigin(*camera);
		const auto previous = cs::engine::CameraPreviousWorldOrigin(*camera);
		_origin[0] = origin.x;
		_origin[1] = origin.y;
		_origin[2] = origin.z;
		_previousOrigin[0] = previous.x;
		_previousOrigin[1] = previous.y;
		_previousOrigin[2] = previous.z;

		const auto render = cs::render::GetRenderResolution().render;
		if (!render.width || !render.height || !EnsureVBAOResources(state->screenWidth, state->screenHeight, render.width, render.height)) {
			cs::render::profiling::MarkPassSkipped("ScreenSpaceGI::VBAO");
			return;
		}

		auto* canDepth = cs::render::GetCanonicalSceneDepthSRV();
		auto* rawDepth = cs::engine::GetSceneDepthSRV();
		auto* normals = cs::engine::GetRenderTargetSRV(RT::kGBufferNormal);
		auto* material = cs::engine::GetRenderTargetSRV(RT::kGBufferAmbient);
		auto* motion = cs::engine::GetRenderTargetSRV(RT::kGBufferMotionVectors);
		_motionAvailable = motion != nullptr;
		if (!canDepth || !rawDepth || !normals || !material || !motion || !cs::render::IsSharedDataReady()) {
			QueueReset("missing_inputs");
			cs::render::profiling::MarkPassSkipped("ScreenSpaceGI::VBAO");
			return;
		}

		auto* gi = GlobalIllumination::GetSingleton();
		const bool giBounceActive = (gi && gi->IsBounceActiveThisDomain()) || cs::render::IsRtGiActive();
		const bool shortRange = _settings.vbShortRangeWithGI && giBounceActive;
		const bool prevShortRange = _shortRangeActive.exchange(shortRange, std::memory_order_acq_rel);

		const bool reset = _queuedReset.exchange(false) || (prevShortRange != shortRange);
		if (reset) {
			_vbaoHistoryValid = false;
			++_resetCount;
		}

		const bool historyValid = _vbaoHistoryValid && _settings.enableTemporalDenoiser;
		_historyUsed = historyValid;

		const UINT maxAccum = static_cast<UINT>(std::clamp(_settings.maxAccumFrames, 1, 64));
		const float temporalMaxWeight = std::clamp(1.0f - 1.0f / static_cast<float>(maxAccum), 0.0f, 0.92f);
		const float fadeNearM = std::max(50.0f, _settings.depthFadeRange[0] / kUnitsPerMeter);
		const float fadeFarM = std::max(fadeNearM + 20.0f, _settings.depthFadeRange[1] / kUnitsPerMeter);

		const float fullRadiusM = std::clamp(_settings.vbRadiusMeters, 0.25f, 4.0f);
		const float shortRadiusM = std::clamp(_settings.vbShortRangeRadiusMeters, 0.25f, 1.50f);
		const float effRadiusM = shortRange ? std::min(fullRadiusM, shortRadiusM) : fullRadiusM;
		const float fullThicknessM = std::clamp(_settings.vbThicknessMeters, 0.05f, 1.50f);
		const float effThicknessM = shortRange ? std::min(fullThicknessM, std::max(0.05f, effRadiusM * 0.40f)) : fullThicknessM;
		const int fullSlices = std::clamp(_settings.vbSlices, 1, 6);
		const int fullSteps = std::clamp(_settings.vbStepsPerSide, 2, 12);
		const int effSlices = shortRange ? std::min(fullSlices, 2) : fullSlices;
		const int effSteps = shortRange ? std::min(fullSteps, 4) : fullSteps;

		VBAOCB cb{};
		cb.RenderAndHalfDim[0] = _vbao.renderW;
		cb.RenderAndHalfDim[1] = _vbao.renderH;
		cb.RenderAndHalfDim[2] = _vbao.halfW;
		cb.RenderAndHalfDim[3] = _vbao.halfH;
		cb.WorkDimAndFlags[0] = _vbao.workW;
		cb.WorkDimAndFlags[1] = _vbao.workH;
		cb.WorkDimAndFlags[2] = _vbaoFrameIndex++;
		cb.WorkDimAndFlags[3] =
			(historyValid ? 1u : 0u) |
			(_vbao.halfRes ? 2u : 0u) |
			(_settings.enableTemporalDenoiser ? 4u : 0u) |
			(_settings.enableBlur ? 8u : 0u);
		cb.InvRenderAndWorkDim[0] = 1.0f / static_cast<float>(_vbao.renderW);
		cb.InvRenderAndWorkDim[1] = 1.0f / static_cast<float>(_vbao.renderH);
		cb.InvRenderAndWorkDim[2] = 1.0f / static_cast<float>(_vbao.workW);
		cb.InvRenderAndWorkDim[3] = 1.0f / static_cast<float>(_vbao.workH);
		cb.RadiusThicknessPowerBent[0] = effRadiusM;
		cb.RadiusThicknessPowerBent[1] = effThicknessM;
		cb.RadiusThicknessPowerBent[2] = std::clamp(_settings.vbPower, 0.25f, 4.0f);
		cb.RadiusThicknessPowerBent[3] = std::clamp(_settings.vbBentNormalStrength, 0.0f, 1.0f);
		cb.SampleTemporalFade[0] = static_cast<float>(effSlices);
		cb.SampleTemporalFade[1] = static_cast<float>(effSteps);
		cb.SampleTemporalFade[2] = temporalMaxWeight;
		cb.SampleTemporalFade[3] = fadeFarM;
		cb.DisocclusionParams[0] = fadeNearM;
		cb.DisocclusionParams[1] = std::clamp(_settings.depthDisocclusion, 0.03f, 0.25f);
		cb.DisocclusionParams[2] = std::clamp(_settings.normalDisocclusion, 0.0f, 0.85f);
		cb.DisocclusionParams[3] = 0.0f;
		_vbaoConstants->Update(cb);

		try {
			cs::render::annotation::ScopedEvent outerEvt("ScreenSpaceGI::VBAO", false);
			cs::engine::ComputeOMScope scope(context, 8, 1, 5, 2);
			cs::render::ScopedComputeSharedDataBinding substrate(context);

			ID3D11Buffer* cbBuf = _vbaoConstants->CB();
			context->CSSetConstantBuffers(0, 1, &cbBuf);
			ID3D11SamplerState* samplers[2]{ cs::render::GetPointClampSampler(), cs::render::GetLinearClampSampler() };
			context->CSSetSamplers(0, 2, samplers);

			ID3D11ShaderResourceView* nullSrvs[8]{};
			ID3D11UnorderedAccessView* nullUavs[5]{};

			// Pass 1: Single-pass 5-mip half-resolution linear depth pyramid (meters), shared with GlobalIllumination::NearField.
			{
				cs::render::annotation::ScopedEvent evt("ScreenSpaceGI::VBAODepthPyramid");
				ID3D11ShaderResourceView* srvs[2]{ canDepth, rawDepth };
				ID3D11UnorderedAccessView* uavs[5]{
					_vbao.depthPyramid.uavs[0].get(),
					_vbao.depthPyramid.uavs[1].get(),
					_vbao.depthPyramid.uavs[2].get(),
					_vbao.depthPyramid.uavs[3].get(),
					_vbao.depthPyramid.uavs[4].get()
				};
				context->CSSetShader(_vbaoDepthPyramidCS.get(), nullptr, 0);
				context->CSSetShaderResources(0, 2, srvs);
				context->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
				context->Dispatch(DivUp(_vbao.halfW, 16u), DivUp(_vbao.halfH, 16u), 1u);
				context->CSSetUnorderedAccessViews(0, 5, nullUavs, nullptr);
				context->CSSetShaderResources(0, 2, nullSrvs);
			}

			// Pass 2: 32-bit Visibility Bitmask GTAO + Analytic Bent Normal + TGSM variance-clamped temporal reprojection.
			const UINT nextHist = 1u - _vbaoHistoryIndex;
			{
				cs::render::annotation::ScopedEvent evt("ScreenSpaceGI::VBAOTrace");
				ID3D11ShaderResourceView* srvs[8]{
					_vbao.depthPyramid.texture->srv.get(),
					canDepth,
					rawDepth,
					normals,
					material,
					motion,
					_vbao.history[_vbaoHistoryIndex]->srv.get(),
					_vbao.prevDepth->srv.get()
				};
				ID3D11UnorderedAccessView* uav = _vbao.history[nextHist]->uav.get();
				context->CSSetShader(_vbaoTraceCS.get(), nullptr, 0);
				context->CSSetShaderResources(0, 8, srvs);
				context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
				context->Dispatch(DivUp(_vbao.workW, 16u), DivUp(_vbao.workH, 16u), 1u);
				context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
				context->CSSetShaderResources(0, 8, nullSrvs);
			}
			_vbaoHistoryIndex = nextHist;
			_vbaoHistoryValid = true;

			// Copy only mip0 of depthPyramid to prevDepth (5 mips -> 1 mip requires CopySubresourceRegion).
			context->CopySubresourceRegion(
				_vbao.prevDepth->resource.get(), 0u, 0u, 0u, 0u,
				_vbao.depthPyramid.texture->resource.get(), 0u, nullptr);

			// Pass 3: Depth + Normal bilateral joint upsample -> full-res BentNormalWS + Visibility (t49).
			{
				cs::render::annotation::ScopedEvent evt("ScreenSpaceGI::VBAOUpsample");
				ID3D11ShaderResourceView* srvs[6]{
					_vbao.history[_vbaoHistoryIndex]->srv.get(),
					_vbao.depthPyramid.texture->srv.get(),
					canDepth,
					rawDepth,
					normals,
					material
				};
				ID3D11UnorderedAccessView* uav = _vbao.output->uav.get();
				context->CSSetShader(_vbaoUpsampleCS.get(), nullptr, 0);
				context->CSSetShaderResources(0, 6, srvs);
				context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
				context->Dispatch(DivUp(_vbao.renderW, 8u), DivUp(_vbao.renderH, 8u), 1u);
				context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
				context->CSSetShaderResources(0, 6, nullSrvs);
			}

			_produced.store(true, std::memory_order_release);
			_failed = false;
		} catch (const std::exception& e) {
			QueueReset("vbao_generation_failed");
			_failed = true;
			CS_LOG_EVERY_MS(L, 2000, spdlog::level::err, "Native VB-GTAO generation failed: {}", e.what());
		}
	}

	void ScreenSpaceGI::WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4)
	{
		a_fo4.EnabledScreenSpaceGI = 1u;
	}

	void ScreenSpaceGI::UpdateConsumer(bool a_enabled)
	{
		const ConsumerCB data{ a_enabled ? 1u : 0u, 0u, 0u, 0u };
		if (_consumerData == data)
			return;
		_consumer->Update(data);
		_consumerData = data;
	}

	void ScreenSpaceGI::Prepass()
	{
		BindComposition(cs::engine::GetImmediateContext());
	}

	void ScreenSpaceGI::BindComposition(ID3D11DeviceContext* a_context)
	{
		if (!a_context || !_consumer)
			return;
		const auto* state = cs::engine::GetGraphicsState();
		const bool ready = IsEnabled() && _produced.load(std::memory_order_acquire) &&
		                   _vbaoReady.load(std::memory_order_acquire) && _vbao.output &&
		                   state && _hasFrame && _lastFrame == state->frameCount;

		UpdateConsumer(ready);
		auto* cb = _consumer->CB();
		cs::engine::BindFrameConstantBuffers(a_context, cs::engine::ShaderStage::kPixel, cs::render::kSsgiConsumerSlot.first, 1, &cb);

		auto* bentNormal = ready ? _vbao.output->srv.get() : nullptr;
		cs::engine::BindFrameShaderResources(a_context, cs::engine::ShaderStage::kPixel, cs::render::kSsgiBentNormalSlot.first, 1, &bentNormal);
		++_binds;
	}

	std::span<const FeatureDebugView> ScreenSpaceGI::GetDebugViews() const noexcept
	{
		static constexpr std::array views{
			FeatureDebugView{
				.id = "occlusion",
				.label = "Occlusion preview",
				.kind = FeatureDebugViewKind::kTexturePreview,
				.textureProvider = [](const Feature& a_feature) {
					return static_cast<const ScreenSpaceGI&>(a_feature).GetDebugTexture(DebugPreviewMode::kOcclusion);
				} },
			FeatureDebugView{ .id = "bent_normal", .label = "Bent Normal + AO preview", .kind = FeatureDebugViewKind::kTexturePreview, .textureProvider = [](const Feature& a_feature) {
								 return static_cast<const ScreenSpaceGI&>(a_feature).GetDebugTexture(DebugPreviewMode::kBentNormal);
							 } }
		};
		return views;
	}

	void ScreenSpaceGI::SetDebugView(std::string_view a_view) noexcept
	{
		if (a_view == "occlusion")
			_previewMode.store(DebugPreviewMode::kOcclusion, std::memory_order_release);
		else if (a_view == "bent_normal")
			_previewMode.store(DebugPreviewMode::kBentNormal, std::memory_order_release);
		else
			_previewMode.store(DebugPreviewMode::kNone, std::memory_order_release);
	}

	FeatureDebugTexture ScreenSpaceGI::GetDebugTexture(DebugPreviewMode a_mode) const
	{
		FeatureDebugTexture result{ .unavailableText = "Buffer not allocated." };
		if (_previewMode.load(std::memory_order_acquire) == a_mode && _vbaoReady.load(std::memory_order_acquire) && _vbao.output) {
			result.texture = _vbao.output->srv.get();
			result.width = _vbao.screenW;
			result.height = _vbao.screenH;
		}
		return result;
	}

	void ScreenSpaceGI::CollectTelemetry(cs::telemetry::Sink& a_sink) const
	{
		const bool ready = _vbaoReady.load(std::memory_order_acquire);
		a_sink.Field("injection_registered", _registrationsReady.load())
			.Field("resources_ready", ready)
			.Field("resource_init_failed", _failed.load())
			.Field("native_vbao_active", _produced.load())
			.Field("vbao_short_range_active", _produced.load() && _shortRangeActive.load(std::memory_order_acquire))
			.Field("vbao_half_res", _settings.vbHalfResolution)
			.Field("vbao_vram_mb", ComputeAllocatedVRAMMB())
			.Field("ao_produced", _produced.load())
			.Field("ao_denoised", _produced && _settings.enableTemporalDenoiser)
			.Field("vanilla_ssao_applied", _vanillaSSAOApplied.load())
			.Field("normal_bound", _binds > 0 && _produced)
			.Field("history_valid", _produced && _historyUsed)
			.Field("motion_available", _motionAvailable.load())
			.Field("reset_count", static_cast<std::int64_t>(_resetCount.load()))
			.Field("last_reset_reason", std::string_view(_resetReason.load()))
			.Field("camera_ready", _cameraReady.load())
			.Field("camera_origin", std::format("{} {} {}", _origin[0].load(), _origin[1].load(), _origin[2].load()))
			.Field("camera_previous_origin", std::format("{} {} {}", _previousOrigin[0].load(), _previousOrigin[1].load(), _previousOrigin[2].load()))
			.Field("composition_binds", static_cast<std::int64_t>(_binds.load()))
			.Field("repeat_callbacks", static_cast<std::int64_t>(_repeats.load()))
			.Field("generation", static_cast<std::int64_t>(_generation))
			.Dimensions("working", ready ? _vbao.workW : 0u, ready ? _vbao.workH : 0u);
	}

	void ScreenSpaceGI::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		constexpr ui::Collapsible closed{};
		if (const ui::Section section{ "ssgi-toggles", i18n::Tr("Ambient Occlusion (VB-GTAO)", "环境光遮蔽 (VB-GTAO)") }; section) {
			const ui::native::DisabledScope gRoot(!IsSwitchedOn());
			struct Preset
			{
				const char* labelEn;
				const char* labelZh;
				const char* key;
				int slices;
				int steps;
				bool halfRes;
			};
			static constexpr std::array presets{
				Preset{ "Performance", "性能", "performance", 2, 4, true },
				Preset{ "Standard", "标准", "standard", 3, 6, true },
				Preset{ "Ultra", "极致", "ultra", 4, 8, false }
			};
			std::uint32_t current = 0;
			std::vector<ui::ChoiceOption<std::uint32_t>> presetOptions{ { 0, i18n::Tr("Custom", "自定义"), "custom", false } };
			for (std::uint32_t i = 0; i < presets.size(); ++i) {
				const auto& p = presets[i];
				presetOptions.push_back({ i + 1, i18n::Tr(p.labelEn, p.labelZh), p.key });
				if (!current && _live.Draft().vbSlices == p.slices && _live.Draft().vbStepsPerSide == p.steps &&
					_live.Draft().vbHalfResolution == p.halfRes)
					current = i + 1;
			}
			const auto chosen = ui::PickChoice<std::uint32_t>(
				{ "ssgi-preset", { .label = i18n::Tr("AO Quality Preset", "AO 画质预设"), .help = i18n::Tr("Sets slices, steps, and trace resolution for native 32-bit VB-GTAO + Bent Normal.", "一键联动设置原生 32-bit VB-GTAO 的切片数、步进数与追踪分辨率。") } },
				current, presetOptions);
			if (chosen && *chosen > 0) {
				const auto& p = presets[*chosen - 1];
				auto& draft = field.Values();
				draft.vbSlices = p.slices;
				draft.vbStepsPerSide = p.steps;
				draft.vbHalfResolution = p.halfRes;
				draft.enableBlur = true;
				edit.Apply({ true, true });
			}
			field(&Settings::vbShortRangeWithGI, { .label = i18n::Tr("GI Short-Range Micro-AO", "GI 联动近距微接触 AO"),
													 .help = i18n::Tr("Automatically narrows VB-GTAO to ultra-fast 0.02-0.60 m (2x4) micro-contact crevices while real-time GI is active; falls back to full range when GI is off.", "当前室内/室外实时 GI 激活时，自动收窄至 0.02–0.60 m（2×4 步）专注微缝接触遮蔽并提速；GI 关闭时自动恢复全半径模式。") });
			field(&Settings::vbHalfResolution, { .label = i18n::Tr("Half-Resolution Trace + Bilateral Upsample", "半分辨率追踪 + 双边上采样"),
												   .help = i18n::Tr("Runs VB-GTAO at half render resolution with depth/normal-aware bilateral upsampling (~0.37-0.53 ms at 4K).", "以半分辨率追踪并经深度+法线双边上采样，4K 仅 ~0.37–0.53 ms。") });
			field(&Settings::vbPower, { .label = i18n::Tr("AO Strength", "环境光遮蔽强度 (AO)"),
										  .help = i18n::Tr("Controls occlusion contrast curve (1.0 = strictly physical cosine visibility).", "控制接触遮蔽对比度（1.0 为严格物理余弦可见度）。"),
										  .format = "%.2f" });
			field(&Settings::vbBentNormalStrength, { .label = i18n::Tr("Bent Normal Strength", "弯曲法线方向强度"),
													   .help = i18n::Tr("Steers diffuse ambient and cone-cone specular occlusion along unoccluded directions.", "沿未遮挡方向偏转漫反射环境光与镜面圆锥遮蔽，提升立体感。"),
													   .format = "%.2f" });
		}
		if (const ui::Section section{ "ssgi-advanced", i18n::Tr("Sampling, Radii & Denoising (Advanced)", "采样、半径与降噪微调 (高级)"), closed }; section) {
			{
				const ui::native::DisabledScope gAdv(!IsSwitchedOn());
				field(&Settings::vbRadiusMeters, { .label = i18n::Tr("Physical Radius", "物理遮蔽半径"),
													 .help = i18n::Tr("World-space occlusion search radius in meters (resolution-independent).", "世界空间物理搜索半径（米），分辨率无关。"),
													 .format = "%.2f m" });
				field(&Settings::vbThicknessMeters, { .label = i18n::Tr("Occluder Thickness", "遮挡物物理厚度"),
														.help = i18n::Tr("Finite occluder thickness in meters; prevents dark halos behind thin railings and foliage.", "有限物理厚度（米），彻底防止栏杆、细管与灌木背后出现墨黑光晕。"),
														.format = "%.2f m" });
				{
					const ui::native::DisabledScope gShort(!_live.Draft().vbShortRangeWithGI);
					field(&Settings::vbShortRangeRadiusMeters, { .label = i18n::Tr("GI Micro-AO Radius", "GI 联动微接触半径"),
																   .help = i18n::Tr("Physical search radius in meters when GI Short-Range Micro-AO is active (default 0.60 m).", "GI 联动近距微接触模式下的物理搜索半径（米，默认 0.60 m）。"),
																   .format = "%.2f m" });
				}
				field(&Settings::vbSlices, { .label = i18n::Tr("Horizon Slices", "地平线切片数"), .help = i18n::Tr("Directions integrated per pixel (3 recommended).", "每像素积分的方位切片数（推荐 3）。") });
				field(&Settings::vbStepsPerSide, { .label = i18n::Tr("Steps Per Side", "单侧步进数"), .help = i18n::Tr("Depth samples per slice side (6 recommended).", "每侧切片的深度采样步数（推荐 6）。") });
				const Settings defaults = _live.DefaultSettings();
				const settings::Range fade{ 10000.0f, 50000.0f };
				edit.Apply(ui::EditSetting({ "DepthFadeNear", { .label = i18n::Tr("Depth Fade Near", "远距淡出起点"), .help = i18n::Tr("Distance where the effect starts to fade out, in game units.", "遮蔽效果开始随距离淡出的起点（游戏单位）。"), .format = "%.0f units" } },
					field.Values().depthFadeRange[0], defaults.depthFadeRange[0], fade));
				edit.Apply(ui::EditSetting({ "DepthFadeFar", { .label = i18n::Tr("Depth Fade Far", "远距淡出终点"), .help = i18n::Tr("Distance where the effect has fully faded out, in game units.", "遮蔽效果完全淡出的距离（游戏单位）。"), .format = "%.0f units" } },
					field.Values().depthFadeRange[1], defaults.depthFadeRange[1], fade));
				field(&Settings::enableTemporalDenoiser, { .label = i18n::Tr("Temporal Denoiser", "时域降噪") });
				field(&Settings::enableBlur, { .label = i18n::Tr("Spatial Blur", "空间滤波") });
				{
					const ui::native::DisabledScope gTd(!_live.Draft().enableTemporalDenoiser);
					field(&Settings::maxAccumFrames, { .label = i18n::Tr("Max Frame Accumulation", "最大时域累积帧数") });
					field(&Settings::depthDisocclusion, { .label = i18n::Tr("Movement Disocclusion", "运动深度剔除阈值"), .format = "%.1f%%", .scale = 100.0f });
					field(&Settings::normalDisocclusion, { .label = i18n::Tr("Normal Disocclusion", "法线剔除阈值"), .format = "%.2f" });
				}
			}
			field(&Settings::enableVanillaSSAO, { .label = i18n::Tr("Vanilla SSAO", "保留游戏原版 SSAO") });
		}
	}

	namespace
	{
		struct AutoRegister
		{
			AutoRegister() { cs::FeatureManager::Get().Register(ScreenSpaceGI::GetSingleton()); }
		};
		static AutoRegister _autoRegister;
	}
}
