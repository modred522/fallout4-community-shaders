#include "MotionBlurPass.h"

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

namespace cs::features::post_processing
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.postprocessing.motionblur");
		constexpr auto kShaderPath = L"Data\\Shaders\\FO4\\PostProcessing\\MotionBlurCS.hlsl";

		UINT Groups(UINT a_size, UINT a_group) noexcept
		{
			return (a_size + a_group - 1u) / a_group;
		}

		winrt::com_ptr<ID3D11ComputeShader> CompileCS(const char* a_name, const char* a_entry)
		{
			auto shader = cs::util::CompileShaderAs<ID3D11ComputeShader>(kShaderPath, {}, a_entry);
			if (shader)
				cs::util::detail::SetShaderName(shader.get(), a_name);
			else
				L->error("MotionBlur: failed to compile {}", a_name);
			return shader;
		}
	}

	bool MotionBlurPass::Initialize(ID3D11Device* a_device)
	{
		if (!a_device)
			return false;
		try {
			_cb = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<MotionBlurConstants>());
			_cb->SetName("PostProcessing/MotionBlur.Buffer");
		} catch (const std::exception& e) {
			L->error("MotionBlur: initialization failed: {}", e.what());
			return false;
		}
		return CompileShaders();
	}

	bool MotionBlurPass::CompileShaders()
	{
		_tileMaxHCS = CompileCS("PostProcessing/MotionBlurTileMaxH.CS", "CS_TileMaxH");
		_tileMaxVCS = CompileCS("PostProcessing/MotionBlurTileMaxV.CS", "CS_TileMaxV");
		_neighborMaxCS = CompileCS("PostProcessing/MotionBlurNeighborMax.CS", "CS_NeighborMax");
		_blurCS = CompileCS("PostProcessing/MotionBlurApply.CS", "CS_MotionBlur");
		return _tileMaxHCS && _tileMaxVCS && _neighborMaxCS && _blurCS;
	}

	bool MotionBlurPass::ReloadShaders()
	{
		return CompileShaders();
	}

	void MotionBlurPass::ReleaseResources() noexcept
	{
		_tileTemp.reset();
		_tileMax.reset();
		_neighborMax.reset();
		_output.reset();
	}

	void MotionBlurPass::SyncVanillaSuppression(bool a_suppress) noexcept
	{
		if (!a_suppress)
			return;
		if (auto* effect = cs::engine::GetImageSpaceEffect(RE::ImageSpaceManager::ImageSpaceEffectEnum::EFFECT_MOTIONBLUR)) {
			effect->isActive = false;
		}
	}

	bool MotionBlurPass::EnsureResources(UINT a_activeWidth, UINT a_activeHeight, UINT a_colorAllocWidth, UINT a_colorAllocHeight, UINT a_tileW, UINT a_tileH)
	{
		if (_output && _output->desc.Width == a_colorAllocWidth && _output->desc.Height == a_colorAllocHeight &&
			_tileTemp && _tileTemp->desc.Height == a_activeHeight &&
			_tileMax && _tileMax->desc.Width == a_tileW && _tileMax->desc.Height == a_tileH)
			return true;
		ReleaseResources();
		if (a_activeWidth < 16u || a_activeHeight < 16u || a_colorAllocWidth < a_activeWidth || a_colorAllocHeight < a_activeHeight || a_tileW == 0u || a_tileH == 0u)
			return false;

		_tileTemp = cs::render::CreateComputeTexture(a_tileW, a_activeHeight, DXGI_FORMAT_R16G16_FLOAT, "PostProcessing/MotionBlur.TileTemp");
		_tileMax = cs::render::CreateComputeTexture(a_tileW, a_tileH, DXGI_FORMAT_R16G16_FLOAT, "PostProcessing/MotionBlur.TileMax");
		_neighborMax = cs::render::CreateComputeTexture(a_tileW, a_tileH, DXGI_FORMAT_R16G16_FLOAT, "PostProcessing/MotionBlur.NeighborMax");
		_output = cs::render::CreateComputeTexture(a_colorAllocWidth, a_colorAllocHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, "PostProcessing/MotionBlur.Output");
		return _tileTemp && _tileMax && _neighborMax && _output;
	}

	ID3D11ShaderResourceView* MotionBlurPass::Render(
		ID3D11DeviceContext* a_context,
		const Settings& a_settings,
		const camera_lens::PhysicalCameraState& a_camera,
		const engine::WorldCameraRecord& a_cameraRecord,
		ID3D11ShaderResourceView* a_sourceSRV,
		ID3D11ShaderResourceView* a_motionVectorSRV,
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
		const float shutterScale = (a_camera.shutterAngleDeg / 180.0f) * a_settings.motionBlurIntensity;
		if (!a_settings.motionBlur || shutterScale <= 1e-3f || !a_context || !a_sourceSRV ||
			!a_motionVectorSRV || !a_canonicalDepthSRV || !a_rawDepthSRV || !_cb || !_blurCS) {
			if (!a_settings.motionBlur && _output)
				ReleaseResources();
			return nullptr;
		}

		SyncVanillaSuppression(true);
		if (a_camera.gameplayMotionBlurFade <= 1e-3f)
			return nullptr;

		// Resolution-independent tile width (~20 px at 1080p, ~40 px at 4K) matching max blur radius scaling.
		const float resScale = static_cast<float>(a_activeHeight) / 1080.0f;
		const float maxRadiusPx = std::clamp(a_settings.motionBlurMaxRadius, 8.0f, 48.0f) * resScale;
		const UINT tileSize = (std::max)(16u, static_cast<UINT>(std::ceil(maxRadiusPx)));
		const UINT tileW = (std::max)(Groups(a_activeWidth, tileSize), 1u);
		const UINT tileH = (std::max)(Groups(a_activeHeight, tileSize), 1u);

		if (!EnsureResources(a_activeWidth, a_activeHeight, a_colorAllocWidth, a_colorAllocHeight, tileW, tileH))
			return nullptr;

		cs::render::annotation::ScopedEvent event("PostProcessing::MotionBlur");

		const auto depthParams = engine::GetCameraDepthParameters(a_cameraRecord);
		const float invColorAllocW = 1.0f / static_cast<float>((std::max)(a_colorAllocWidth, 1u));
		const float invColorAllocH = 1.0f / static_cast<float>((std::max)(a_colorAllocHeight, 1u));
		const float invDepthAllocW = 1.0f / static_cast<float>((std::max)(a_depthAllocWidth, 1u));
		const float invDepthAllocH = 1.0f / static_cast<float>((std::max)(a_depthAllocHeight, 1u));
		const std::uint32_t samples = std::clamp(a_settings.motionBlurSamples, 8u, 16u) & ~1u;

		const MotionBlurConstants cbData{
			.dims = { static_cast<float>(a_activeWidth), static_cast<float>(a_activeHeight), 1.0f / static_cast<float>(a_activeWidth), 1.0f / static_cast<float>(a_activeHeight) },
			.tileAndAllocDims = { static_cast<float>(tileW), static_cast<float>(tileH), static_cast<float>(tileSize), static_cast<float>(a_colorAllocWidth) },
			.params = { shutterScale * a_camera.gameplayMotionBlurFade, maxRadiusPx, static_cast<float>(samples), a_settings.motionBlurExcludeFirstPerson ? 1.0f : 0.0f },
			.depthParams = { depthParams.x, depthParams.y, depthParams.z, depthParams.w },
			.control = { a_splitDividerX, a_splitActive ? 1.0f : 0.0f, static_cast<float>(a_activeWidth) * invColorAllocW, static_cast<float>(a_activeHeight) * invColorAllocH },
			.depthUvClamp = {
				static_cast<float>(a_depthActiveWidth) * invDepthAllocW,
				static_cast<float>(a_depthActiveHeight) * invDepthAllocH,
				(std::max)(static_cast<float>(a_depthActiveWidth) - 0.5f, 0.0f) * invDepthAllocW,
				(std::max)(static_cast<float>(a_depthActiveHeight) - 0.5f, 0.0f) * invDepthAllocH }
		};
		_cb->Update(cbData);

		{
			cs::engine::ComputeOMScope omScope(a_context, 6, 2, 2, 1);
			ID3D11Buffer* cb = _cb->CB();
			a_context->CSSetConstantBuffers(1, 1, &cb);
			ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
			a_context->CSSetSamplers(0, 1, &sampler);

			std::array<ID3D11ShaderResourceView*, 6> srvs{};
			std::array<ID3D11UnorderedAccessView*, 2> uavs{};
			auto clearBindings = [&]() {
				srvs.fill(nullptr);
				uavs.fill(nullptr);
				a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
				a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			};

			// 1a. Horizontal tile velocity max -> (tileW x activeH).
			srvs[1] = a_motionVectorSRV;
			srvs[3] = a_rawDepthSRV;
			uavs[1] = _tileTemp->uav.get();
			a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			a_context->CSSetShader(_tileMaxHCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(tileW, 8u), Groups(a_activeHeight, 8u), 1u);
			clearBindings();

			// 1b. Vertical tile velocity max -> (tileW x tileH).
			srvs[5] = _tileTemp->srv.get();
			uavs[1] = _tileMax->uav.get();
			a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			a_context->CSSetShader(_tileMaxVCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(tileW, 8u), Groups(tileH, 8u), 1u);
			clearBindings();

			// 2. 3x3 NeighborMax tile dilation -> (tileW x tileH).
			srvs[5] = _tileMax->srv.get();
			uavs[1] = _neighborMax->uav.get();
			a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			a_context->CSSetShader(_neighborMaxCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(tileW, 8u), Groups(tileH, 8u), 1u);
			clearBindings();

			// 3. Depth-aware symmetric shutter-angle reconstruction -> full active res.
			srvs[0] = a_sourceSRV;
			srvs[1] = a_motionVectorSRV;
			srvs[2] = a_canonicalDepthSRV;
			srvs[3] = a_rawDepthSRV;
			srvs[4] = a_materialClassSRV;
			srvs[5] = _neighborMax->srv.get();
			uavs[0] = _output->uav.get();
			a_context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
			a_context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			a_context->CSSetShader(_blurCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(a_activeWidth, 8u), Groups(a_activeHeight, 8u), 1u);
			clearBindings();
		}

		return _output ? _output->srv.get() : nullptr;
	}
}
