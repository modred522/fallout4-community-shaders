#include "DepthOfFieldPass.h"

#include "Log.h"
#include "Render/Annotation.h"
#include "Render/ComputePasses.h"
#include "Render/Engine.h"
#include "Render/SharedData.h"
#include "Utils/CSUtil.h"

#include "RE/I/ImageSpaceManager.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace cs::features::post_processing
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.postprocessing.dof");
		constexpr auto kDofShaderPath = L"Data\\Shaders\\FO4\\PostProcessing\\DepthOfFieldCS.hlsl";

		UINT Groups(UINT a_size, UINT a_group) noexcept
		{
			return (a_size + a_group - 1u) / a_group;
		}

		winrt::com_ptr<ID3D11ComputeShader> CompileCS(
			const char* a_name,
			const char* a_entry,
			const cs::util::ShaderDefines& a_defines = {})
		{
			auto shader = cs::util::CompileShaderAs<ID3D11ComputeShader>(kDofShaderPath, a_defines, a_entry);
			if (shader)
				cs::util::detail::SetShaderName(shader.get(), a_name);
			else
				L->error("DepthOfField: failed to compile {}", a_name);
			return shader;
		}
	}

	bool DepthOfFieldPass::Initialize(ID3D11Device* a_device)
	{
		if (!a_device)
			return false;
		try {
			_cb = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<DepthOfFieldConstants>());
			_cb->SetName("PostProcessing/DoF.Buffer");

			_apertureSamples = std::make_unique<buffer::StructuredBuffer>(
				buffer::StructuredBufferDesc<camera_lens::ApertureSample>(camera_lens::kBokehSampleCount5, false, true),
				camera_lens::kBokehSampleCount5);
			_apertureSamples->CreateSRV();
			_apertureSamples->SetName("PostProcessing/DoF.ApertureSamples");
		} catch (const std::exception& e) {
			L->error("DepthOfField: initialization failed: {}", e.what());
			return false;
		}
		return CompileShaders();
	}

	bool DepthOfFieldPass::CompileShaders()
	{
		_updateFocusCS = CompileCS("PostProcessing/DoFUpdateFocus.CS", "CS_UpdateFocus");
		_calculateCoCCS = CompileCS("PostProcessing/DoFCalculateCoC.CS", "CS_CalculateCoC");
		_downsampleCS = CompileCS("PostProcessing/DoFDownsample.CS", "CS_Downsample");
		_reduceColorCoCCS = CompileCS("PostProcessing/DoFReduceColorCoC.CS", "CS_ReduceColorCoC");
		_reduceColorCS = CompileCS("PostProcessing/DoFReduceColor.CS", "CS_ReduceColor");
		_tileFlattenCS = CompileCS("PostProcessing/DoFTileFlatten.CS", "CS_CoCTileFlatten");
		_tileDilateHCS = CompileCS("PostProcessing/DoFTileDilateH.CS", "CS_CoCTileDilateH");
		_tileDilateVCS = CompileCS("PostProcessing/DoFTileDilateV.CS", "CS_CoCTileDilateV");
		_farGatherCS[0] = CompileCS("PostProcessing/DoFFarGather4.CS", "CS_FarGather", { { "DOF_RING_COUNT", "4" } });
		_farGatherCS[1] = CompileCS("PostProcessing/DoFFarGather5.CS", "CS_FarGather", { { "DOF_RING_COUNT", "5" } });
		_nearGatherCS[0] = CompileCS("PostProcessing/DoFNearGather4.CS", "CS_NearGather", { { "DOF_RING_COUNT", "4" } });
		_nearGatherCS[1] = CompileCS("PostProcessing/DoFNearGather5.CS", "CS_NearGather", { { "DOF_RING_COUNT", "5" } });
		_postFilterCS = CompileCS("PostProcessing/DoFPostFilter.CS", "CS_PostFilter");
		_combinerCS = CompileCS("PostProcessing/DoFCombiner.CS", "CS_Combiner");
		return _updateFocusCS && _calculateCoCCS && _downsampleCS && _reduceColorCoCCS && _reduceColorCS &&
		       _tileFlattenCS && _tileDilateHCS && _tileDilateVCS &&
		       _farGatherCS[0] && _farGatherCS[1] && _nearGatherCS[0] && _nearGatherCS[1] &&
		       _postFilterCS && _combinerCS;
	}

	bool DepthOfFieldPass::ReloadShaders()
	{
		return CompileShaders();
	}

	void DepthOfFieldPass::ReleaseResources() noexcept
	{
		_focusCurr.reset();
		_focusPrev.reset();
		_cocFull.reset();
		_preBlurHalf.reset();
		_cocHalf.reset();
		for (auto& t : _gatherColor)
			t.reset();
		for (auto& t : _gatherCoC)
			t.reset();
		_tileCoC.reset();
		_tileCoCTmp.reset();
		_tileCoCDilated.reset();
		_farBlurred.reset();
		_nearBlurred.reset();
		_farFiltered.reset();
		_nearFiltered.reset();
		_output.reset();
		_resetFocus = true;
	}

	void DepthOfFieldPass::SyncVanillaSuppression(bool a_suppress) noexcept
	{
		auto* manager = RE::ImageSpaceManager::GetSingleton();
		if (!manager)
			return;
		if (a_suppress) {
			if (!_vanillaSuppressed) {
				_savedForceNoBokeh = manager->forceNoBokehDepthOfField;
				_vanillaSuppressed = true;
			}
			manager->forceNoBokehDepthOfField = 1u;
			if (auto* bokeh = manager->GetEffect(RE::ImageSpaceManager::ImageSpaceEffectEnum::EFFECT_BOKEH_DEPTH_OF_FIELD))
				bokeh->isActive = false;
			if (auto* dof = manager->GetEffect(RE::ImageSpaceManager::ImageSpaceEffectEnum::EFFECT_DEPTH_OF_FIELD))
				dof->isActive = false;
		} else if (_vanillaSuppressed) {
			manager->forceNoBokehDepthOfField = _savedForceNoBokeh;
			_vanillaSuppressed = false;
		}
	}

	bool DepthOfFieldPass::EnsureResources(UINT a_activeWidth, UINT a_activeHeight, UINT a_colorAllocWidth, UINT a_colorAllocHeight)
	{
		if (_output && _output->desc.Width == a_colorAllocWidth && _output->desc.Height == a_colorAllocHeight &&
			_cocFull && _cocFull->desc.Width == a_activeWidth && _cocFull->desc.Height == a_activeHeight)
			return true;
		ReleaseResources();
		if (a_activeWidth < 16u || a_activeHeight < 16u || a_colorAllocWidth < a_activeWidth || a_colorAllocHeight < a_activeHeight)
			return false;

		const UINT halfW = (std::max)(a_activeWidth / 2u, 1u);
		const UINT halfH = (std::max)(a_activeHeight / 2u, 1u);
		const UINT tileW = (std::max)(Groups(halfW, 8u), 1u);
		const UINT tileH = (std::max)(Groups(halfH, 8u), 1u);

		constexpr auto kColorFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
		constexpr auto kCoCFmt = DXGI_FORMAT_R16_FLOAT;

		_focusCurr = cs::render::CreateComputeTexture(1u, 1u, DXGI_FORMAT_R32_FLOAT, "PostProcessing/DoF.FocusCurr");
		_focusPrev = cs::render::CreateComputeTexture(1u, 1u, DXGI_FORMAT_R32_FLOAT, "PostProcessing/DoF.FocusPrev");
		_cocFull = cs::render::CreateComputeTexture(a_activeWidth, a_activeHeight, kCoCFmt, "PostProcessing/DoF.CoCFull");
		_preBlurHalf = cs::render::CreateComputeTexture(halfW, halfH, kColorFmt, "PostProcessing/DoF.PreBlurHalf");
		_cocHalf = cs::render::CreateComputeTexture(halfW, halfH, kCoCFmt, "PostProcessing/DoF.CoCHalf");

		UINT mipW = halfW;
		UINT mipH = halfH;
		for (std::size_t i = 0; i < _gatherColor.size(); ++i) {
			mipW = (std::max)((mipW + 1u) / 2u, 1u);
			mipH = (std::max)((mipH + 1u) / 2u, 1u);
			_gatherColor[i] = cs::render::CreateComputeTexture(mipW, mipH, kColorFmt, "PostProcessing/DoF.GatherColor");
			_gatherCoC[i] = cs::render::CreateComputeTexture(mipW, mipH, kCoCFmt, "PostProcessing/DoF.GatherCoC");
		}

		_tileCoC = cs::render::CreateComputeTexture(tileW, tileH, kColorFmt, "PostProcessing/DoF.TileCoC");
		_tileCoCTmp = cs::render::CreateComputeTexture(tileW, tileH, kColorFmt, "PostProcessing/DoF.TileCoCTmp");
		_tileCoCDilated = cs::render::CreateComputeTexture(tileW, tileH, kColorFmt, "PostProcessing/DoF.TileCoCDilated");
		_farBlurred = cs::render::CreateComputeTexture(halfW, halfH, kColorFmt, "PostProcessing/DoF.FarBlurred");
		_nearBlurred = cs::render::CreateComputeTexture(halfW, halfH, kColorFmt, "PostProcessing/DoF.NearBlurred");
		_farFiltered = cs::render::CreateComputeTexture(halfW, halfH, kColorFmt, "PostProcessing/DoF.FarFiltered");
		_nearFiltered = cs::render::CreateComputeTexture(halfW, halfH, kColorFmt, "PostProcessing/DoF.NearFiltered");
		// Match SceneTexture's allocated dimensions so ISHDR's dynamic-resolution UV coordinates map 1:1 with zero extra write-back pass.
		_output = cs::render::CreateComputeTexture(a_colorAllocWidth, a_colorAllocHeight, kColorFmt, "PostProcessing/DoF.Output");
		_resetFocus = true;

		return _focusCurr && _focusPrev && _cocFull && _preBlurHalf && _cocHalf &&
		       _tileCoC && _tileCoCTmp && _tileCoCDilated && _farBlurred && _nearBlurred &&
		       _farFiltered && _nearFiltered && _output;
	}

	void DepthOfFieldPass::UpdateApertureBuffer(std::uint32_t a_blades, float a_roundness)
	{
		if (!_apertureSamples)
			return;
		if (_cachedBlades == a_blades && std::abs(_cachedRoundness - a_roundness) < 1e-4f)
			return;
		const auto samples = camera_lens::BuildProceduralApertureSamples(a_blades, a_roundness);
		_apertureSamples->Update(samples.data(), samples.size() * sizeof(camera_lens::ApertureSample));
		_cachedBlades = a_blades;
		_cachedRoundness = a_roundness;
	}

	ID3D11ShaderResourceView* DepthOfFieldPass::Render(
		ID3D11DeviceContext* a_context,
		const Settings& a_settings,
		const camera_lens::PhysicalCameraState& a_camera,
		const engine::WorldCameraRecord& a_cameraRecord,
		ID3D11ShaderResourceView* a_sourceSRV,
		ID3D11ShaderResourceView* a_canonicalDepthSRV,
		ID3D11ShaderResourceView* a_rawDepthSRV,
		ID3D11ShaderResourceView* a_materialClassSRV,
		UINT a_activeWidth,
		UINT a_activeHeight,
		UINT a_colorAllocWidth,
		UINT a_colorAllocHeight,
		UINT a_depthActiveWidth,
		UINT a_depthActiveHeight,
		UINT a_depthAllocWidth,
		UINT a_depthAllocHeight,
		bool a_splitActive,
		float a_splitDividerX)
	{
		if (!a_settings.dof || !a_context || !a_sourceSRV || !a_canonicalDepthSRV || !a_rawDepthSRV || !_cb || !_updateFocusCS) {
			SyncVanillaSuppression(false);
			if (!a_settings.dof && _output)
				ReleaseResources();
			return nullptr;
		}

		// When gameplay fade is fully zero (e.g. iron sights / menu / Pip-Boy) or dialogue-only mode has no target,
		// skip all GPU passes cleanly while keeping vanilla DoF suppressed if requested.
		const bool dialogueOnlyIdle = (a_camera.focusMode == camera_lens::FocusMode::kDialogueTarget) && !a_camera.dialogueActive;
		if (a_camera.gameplayDoFFade <= 1e-3f || dialogueOnlyIdle ||
			(a_settings.dofFarBlurScale <= 1e-4f && a_settings.dofNearBlurScale <= 1e-4f)) {
			SyncVanillaSuppression(true);
			return nullptr;
		}

		if (!EnsureResources(a_activeWidth, a_activeHeight, a_colorAllocWidth, a_colorAllocHeight))
			return nullptr;

		SyncVanillaSuppression(true);
		UpdateApertureBuffer(a_camera.apertureBlades, a_camera.apertureRoundness);

		cs::render::annotation::ScopedEvent event("PostProcessing::DepthOfField");

		const UINT halfW = _preBlurHalf->desc.Width;
		const UINT halfH = _preBlurHalf->desc.Height;
		const UINT tileW = _tileCoC->desc.Width;
		const UINT tileH = _tileCoC->desc.Height;

		const float invDepthAllocW = 1.0f / static_cast<float>((std::max)(a_depthAllocWidth, 1u));
		const float invDepthAllocH = 1.0f / static_cast<float>((std::max)(a_depthAllocHeight, 1u));
		const float scaleU = static_cast<float>(a_depthActiveWidth) * invDepthAllocW;
		const float scaleV = static_cast<float>(a_depthActiveHeight) * invDepthAllocH;
		const float maxU = (std::max)(static_cast<float>(a_depthActiveWidth) - 0.5f, 0.0f) * invDepthAllocW;
		const float maxV = (std::max)(static_cast<float>(a_depthActiveHeight) - 0.5f, 0.0f) * invDepthAllocH;

		const float maxCoCRadius = std::clamp(a_settings.dofMaxCoCRadius, 0.004f, 0.06f);
		const float wantNearPx = maxCoCRadius * static_cast<float>(a_activeWidth) * (std::max)(a_settings.dofNearBlurScale, 0.0f);
		constexpr float kConservativeTileStepPx = 16.0f * 0.70710678f;
		const float tileDilateRadius = wantNearPx > 1.0f ? (std::min)(12.0f, std::ceil(wantNearPx / kConservativeTileStepPx) + 1.0f) : 0.0f;
		const float nearMaxReachPx = tileDilateRadius > 0.0f ? (std::min)(wantNearPx, tileDilateRadius * kConservativeTileStepPx) : 0.0f;

		const auto depthParams = engine::GetCameraDepthParameters(a_cameraRecord);
		const float rotRad = a_camera.apertureRotationDeg * (std::numbers::pi_v<float> / 180.0f);
		const float transitionAlpha = _resetFocus ? 1.0f : a_camera.focusTransitionAlpha;
		_resetFocus = false;

		const DepthOfFieldConstants cbData{
			.fullDims = { static_cast<float>(a_activeWidth), static_cast<float>(a_activeHeight), 1.0f / static_cast<float>(a_activeWidth), 1.0f / static_cast<float>(a_activeHeight) },
			.halfDims = { static_cast<float>(halfW), static_cast<float>(halfH), 1.0f / static_cast<float>(halfW), 1.0f / static_cast<float>(halfH) },
			.tileAndAllocDims = { static_cast<float>(tileW), static_cast<float>(tileH), static_cast<float>(a_depthAllocWidth), static_cast<float>(a_depthAllocHeight) },
			.optics = { a_camera.focalLengthMM, a_camera.fNumber, a_camera.effectiveSensorWidthMM, transitionAlpha },
			.focus = {
				a_camera.manualFocusMeters,
				a_camera.targetActive && a_camera.targetProjected ? a_camera.targetScreenUV[0] : a_camera.focusCoord[0],
				a_camera.targetActive && a_camera.targetProjected ? a_camera.targetScreenUV[1] : a_camera.focusCoord[1],
				static_cast<float>(a_camera.focusMode) },
			.target = { a_camera.targetActive ? 1.0f : 0.0f, a_camera.targetProjected ? 1.0f : 0.0f, a_camera.targetDistanceMeters, a_camera.gameplayDoFFade },
			.blur = { a_settings.dofFarBlurScale, a_settings.dofNearBlurScale, maxCoCRadius, a_settings.dofFirstPersonProtection },
			.bokeh = { a_settings.dofCatEyeVignetting, a_settings.dofPetzvalSwirl, a_settings.dofHighlightBoost, rotRad },
			.depthParams = { depthParams.x, depthParams.y, depthParams.z, depthParams.w },
			.control = { a_splitDividerX, a_splitActive ? 1.0f : 0.0f, tileDilateRadius, nearMaxReachPx },
			.uvClamp = { scaleU, scaleV, maxU, maxV }
		};
		_cb->Update(cbData);

		{
			cs::engine::ComputeOMScope omScope(a_context, 17, 2, 2, 2);
			ID3D11Buffer* cb = _cb->CB();
			a_context->CSSetConstantBuffers(1, 1, &cb);
			ID3D11SamplerState* samplers[2]{ cs::render::GetLinearClampSampler(), cs::render::GetPointClampSampler() };
			a_context->CSSetSamplers(0, 2, samplers);

			std::array<ID3D11ShaderResourceView*, 17> srvs{};
			std::array<ID3D11UnorderedAccessView*, 2> uavs{};
			auto clearBindings = [&]() {
				srvs.fill(nullptr);
				uavs.fill(nullptr);
				a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
				a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			};

			const UINT fullGX = Groups(a_activeWidth, 8u);
			const UINT fullGY = Groups(a_activeHeight, 8u);
			const UINT halfGX = Groups(halfW, 8u);
			const UINT halfGY = Groups(halfH, 8u);
			const UINT tileGX = Groups(tileW, 8u);
			const UINT tileGY = Groups(tileH, 8u);

			// 1. Update temporal focus distance (1x1 R32F).
			srvs[1] = _focusPrev->srv.get();
			srvs[2] = a_canonicalDepthSRV;
			srvs[3] = a_rawDepthSRV;
			uavs[1] = _focusCurr->uav.get();
			a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			a_context->CSSetShader(_updateFocusCS.get(), nullptr, 0);
			a_context->Dispatch(1u, 1u, 1u);
			clearBindings();
			a_context->CopyResource(_focusPrev->resource.get(), _focusCurr->resource.get());

			// 2. Signed full-res CoC (R16F).
			srvs[1] = _focusPrev->srv.get();
			srvs[2] = a_canonicalDepthSRV;
			srvs[3] = a_rawDepthSRV;
			srvs[4] = a_materialClassSRV;
			uavs[1] = _cocFull->uav.get();
			a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			a_context->CSSetShader(_calculateCoCCS.get(), nullptr, 0);
			a_context->Dispatch(fullGX, fullGY, 1u);
			clearBindings();

			// 3. Bilateral half-res HDR color + CoC downsample.
			srvs[0] = a_sourceSRV;
			srvs[5] = _cocFull->srv.get();
			uavs[0] = _preBlurHalf->uav.get();
			uavs[1] = _cocHalf->uav.get();
			a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			a_context->CSSetShader(_downsampleCS.get(), nullptr, 0);
			a_context->Dispatch(halfGX, halfGY, 1u);
			clearBindings();

			// 4. CoC-aware gather mip pyramid (quarter / eighth / sixteenth).
			for (std::size_t i = 0; i < _gatherColor.size(); ++i) {
				auto* srcColor = (i == 0) ? _preBlurHalf.get() : _gatherColor[i - 1].get();
				auto* srcCoC = (i == 0) ? _cocHalf.get() : _gatherCoC[i - 1].get();
				srvs[0] = srcColor->srv.get();
				srvs[6] = srcCoC->srv.get();
				uavs[0] = _gatherColor[i]->uav.get();
				uavs[1] = _gatherCoC[i]->uav.get();
				a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
				a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
				a_context->CSSetShader(_reduceColorCoCCS.get(), nullptr, 0);
				a_context->Dispatch(Groups(_gatherColor[i]->desc.Width, 8u), Groups(_gatherColor[i]->desc.Height, 8u), 1u);
				clearBindings();
			}

			// 5. 16x16 CoC tile flatten + separable horizontal & vertical near-field dilation.
			srvs[5] = _cocFull->srv.get();
			uavs[0] = _tileCoC->uav.get();
			a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			a_context->CSSetShader(_tileFlattenCS.get(), nullptr, 0);
			a_context->Dispatch(tileGX, tileGY, 1u);
			clearBindings();

			srvs[7] = _tileCoC->srv.get();
			uavs[0] = _tileCoCTmp->uav.get();
			a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			a_context->CSSetShader(_tileDilateHCS.get(), nullptr, 0);
			a_context->Dispatch(tileGX, tileGY, 1u);
			clearBindings();

			srvs[7] = _tileCoCTmp->srv.get();
			uavs[0] = _tileCoCDilated->uav.get();
			a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			a_context->CSSetShader(_tileDilateVCS.get(), nullptr, 0);
			a_context->Dispatch(tileGX, tileGY, 1u);
			clearBindings();

			const std::size_t qIdx = a_settings.dofQuality >= 1u ? 1u : 0u;

			// 6. Far-field polygonal / cat's-eye adaptive gather (half res).
			srvs[0] = _preBlurHalf->srv.get();
			srvs[6] = _cocHalf->srv.get();
			srvs[7] = _tileCoC->srv.get();
			srvs[8] = _gatherColor[0]->srv.get();
			srvs[9] = _gatherColor[1]->srv.get();
			srvs[10] = _gatherColor[2]->srv.get();
			srvs[11] = _gatherCoC[0]->srv.get();
			srvs[12] = _gatherCoC[1]->srv.get();
			srvs[13] = _gatherCoC[2]->srv.get();
			srvs[16] = _apertureSamples->SRV();
			uavs[0] = _farBlurred->uav.get();
			a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			a_context->CSSetShader(_farGatherCS[qIdx].get(), nullptr, 0);
			a_context->Dispatch(halfGX, halfGY, 1u);
			clearBindings();

			// 7. Rebuild color-only pyramid from resolved far layer for near-field gather (prevents sharp far edges bleeding through near foreground).
			for (std::size_t i = 0; i < _gatherColor.size(); ++i) {
				auto* srcColor = (i == 0) ? _farBlurred.get() : _gatherColor[i - 1].get();
				srvs[0] = srcColor->srv.get();
				uavs[0] = _gatherColor[i]->uav.get();
				a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
				a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
				a_context->CSSetShader(_reduceColorCS.get(), nullptr, 0);
				a_context->Dispatch(Groups(_gatherColor[i]->desc.Width, 8u), Groups(_gatherColor[i]->desc.Height, 8u), 1u);
				clearBindings();
			}

			// 8. Near-field polygonal / cat's-eye adaptive gather (half res).
			srvs[0] = _farBlurred->srv.get();
			srvs[6] = _cocHalf->srv.get();
			srvs[7] = _tileCoCDilated->srv.get();
			srvs[8] = _gatherColor[0]->srv.get();
			srvs[9] = _gatherColor[1]->srv.get();
			srvs[10] = _gatherColor[2]->srv.get();
			srvs[16] = _apertureSamples->SRV();
			uavs[0] = _nearBlurred->uav.get();
			a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			a_context->CSSetShader(_nearGatherCS[qIdx].get(), nullptr, 0);
			a_context->Dispatch(halfGX, halfGY, 1u);
			clearBindings();

			// 9. Gentle 3x3 tent post-filter on far & near layers (eliminates residual sub-tap variance).
			srvs[0] = _farBlurred->srv.get();
			uavs[0] = _farFiltered->uav.get();
			a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			a_context->CSSetShader(_postFilterCS.get(), nullptr, 0);
			a_context->Dispatch(halfGX, halfGY, 1u);
			clearBindings();

			srvs[0] = _nearBlurred->srv.get();
			uavs[0] = _nearFiltered->uav.get();
			a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			a_context->CSSetShader(_postFilterCS.get(), nullptr, 0);
			a_context->Dispatch(halfGX, halfGY, 1u);
			clearBindings();

			// 10. Full-res HDR combine (preserves sharp in-focus detail, Pip-Boy pass-through, and split-screen compare).
			srvs[0] = a_sourceSRV;
			srvs[4] = a_materialClassSRV;
			srvs[5] = _cocFull->srv.get();
			srvs[14] = _farFiltered->srv.get();
			srvs[15] = _nearFiltered->srv.get();
			uavs[0] = _output->uav.get();
			a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			a_context->CSSetShader(_combinerCS.get(), nullptr, 0);
			a_context->Dispatch(fullGX, fullGY, 1u);
			clearBindings();
		}

		return _output ? _output->srv.get() : nullptr;
	}
}
