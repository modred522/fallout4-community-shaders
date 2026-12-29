#include "LensFlarePass.h"

#include "Log.h"
#include "Render/Annotation.h"
#include "Render/ComputePasses.h"
#include "Render/Engine.h"
#include "Render/FrameBuffer.h"
#include "Render/SharedData.h"
#include "Utils/CSUtil.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace cs::features::post_processing
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.postprocessing.lensflare");
		constexpr auto kShaderPath = L"Data\\Shaders\\FO4\\PostProcessing\\LensFlareCS.hlsl";
		constexpr float kExposureTarget = 0.18f;

		UINT Groups(UINT a_size, UINT a_group) noexcept
		{
			return (a_size + a_group - 1u) / a_group;
		}

		winrt::com_ptr<ID3D11ComputeShader> CompileEntry(const char* a_name, const char* a_entry)
		{
			auto shader = cs::util::CompileShaderAs<ID3D11ComputeShader>(kShaderPath, {}, a_entry);
			if (shader)
				cs::util::detail::SetShaderName(shader.get(), a_name);
			else
				L->error("LensFlare: failed to compile {}", a_name);
			return shader;
		}
	}

	bool LensFlarePass::Initialize(ID3D11Device* a_device)
	{
		if (!a_device)
			return false;
		try {
			_cb = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<LensFlareConstants>());
			_cb->SetName("PostProcessing/LensFlare.Buffer");

			D3D11_SAMPLER_DESC border{};
			border.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			border.AddressU = D3D11_TEXTURE_ADDRESS_BORDER;
			border.AddressV = D3D11_TEXTURE_ADDRESS_BORDER;
			border.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
			border.MaxAnisotropy = 1;
			border.ComparisonFunc = D3D11_COMPARISON_NEVER;
			border.MaxLOD = D3D11_FLOAT32_MAX;
			if (FAILED(a_device->CreateSamplerState(&border, _borderSampler.put())))
				return false;
		} catch (const std::exception& e) {
			L->error("LensFlare: initialization failed: {}", e.what());
			return false;
		}
		return CompileShaders();
	}

	bool LensFlarePass::CompileShaders()
	{
		_thresholdCS = CompileEntry("PostProcessing/LensFlareThreshold.CS", "CS_FlareThreshold");
		_ghostHaloCS = CompileEntry("PostProcessing/LensFlareGhostHalo.CS", "CS_FlareGhostHalo");
		_streakPassCS = CompileEntry("PostProcessing/LensFlareStreakPass.CS", "CS_FlareStreakPass");
		_streakAccumCS = CompileEntry("PostProcessing/LensFlareStreakAccum.CS", "CS_FlareStreakAccum");
		_composeCS = CompileEntry("PostProcessing/LensFlareCompose.CS", "CS_FlareCompose");
		return _thresholdCS && _ghostHaloCS && _streakPassCS && _streakAccumCS && _composeCS;
	}

	bool LensFlarePass::ReloadShaders()
	{
		return CompileShaders();
	}

	void LensFlarePass::ReleaseResources() noexcept
	{
		_produced = false;
		_threshold.reset();
		_ghostHalo.reset();
		_streakPing.reset();
		_streakPong.reset();
		_streakAccum.reset();
		_output.reset();
	}

	bool LensFlarePass::EnsureResources(UINT a_quarterWidth, UINT a_quarterHeight)
	{
		if (_output && _output->desc.Width == a_quarterWidth && _output->desc.Height == a_quarterHeight)
			return true;
		ReleaseResources();
		if (a_quarterWidth < 8u || a_quarterHeight < 8u)
			return false;
		constexpr auto kFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
		_threshold = cs::render::CreateComputeTexture(a_quarterWidth, a_quarterHeight, kFormat, "PostProcessing/LensFlareThreshold");
		_ghostHalo = cs::render::CreateComputeTexture(a_quarterWidth, a_quarterHeight, kFormat, "PostProcessing/LensFlareGhostHalo");
		_streakPing = cs::render::CreateComputeTexture(a_quarterWidth, a_quarterHeight, kFormat, "PostProcessing/LensFlareStreakPing");
		_streakPong = cs::render::CreateComputeTexture(a_quarterWidth, a_quarterHeight, kFormat, "PostProcessing/LensFlareStreakPong");
		_streakAccum = cs::render::CreateComputeTexture(a_quarterWidth, a_quarterHeight, kFormat, "PostProcessing/LensFlareStreakAccum");
		_output = cs::render::CreateComputeTexture(a_quarterWidth, a_quarterHeight, kFormat, "PostProcessing/LensFlareOutput");
		return _threshold && _ghostHalo && _streakPing && _streakPong && _streakAccum && _output;
	}

	ID3D11ShaderResourceView* LensFlarePass::Render(
		ID3D11DeviceContext* a_context,
		const Settings& a_settings,
		const Frame& a_frame,
		const camera_lens::PhysicalCameraState& a_camera,
		ID3D11ShaderResourceView* a_sceneHDRSRV,
		ID3D11ShaderResourceView* a_adaptationSRV,
		UINT a_activeWidth,
		UINT a_activeHeight,
		float a_sourceUvScaleU,
		float a_sourceUvScaleV)
	{
		_produced = false;
		const bool anyComponent =
			a_settings.lensFlareGhostIntensity > 1e-4f ||
			a_settings.lensFlareHaloIntensity > 1e-4f ||
			a_settings.lensFlareStarburstIntensity > 1e-4f ||
			a_settings.lensFlareAnamorphicIntensity > 1e-4f;
		if (!a_settings.lensFlare || a_settings.lensFlareIntensity <= 1e-4f || !anyComponent || !a_sceneHDRSRV || !a_context || !_cb || !_thresholdCS) {
			if (!a_settings.lensFlare && _output)
				ReleaseResources();
			return nullptr;
		}

		const UINT qW = (std::max)(a_activeWidth / 4u, 1u);
		const UINT qH = (std::max)(a_activeHeight / 4u, 1u);
		if (!EnsureResources(qW, qH))
			return nullptr;

		cs::render::annotation::ScopedEvent scope("PostProcessing::LensFlare");

		const float compensation = std::exp2(a_frame.compensationEV);
		const float darkest = std::exp2(a_frame.darkestEV);
		const float brightest = std::exp2(a_frame.brightestEV);
		const float aspect = static_cast<float>(qW) / static_cast<float>((std::max)(qH, 1u));
		const float rotRad = a_camera.apertureRotationDeg * (std::numbers::pi_v<float> / 180.0f);

		LensFlareConstants data{
			.dims = { static_cast<float>(qW), static_cast<float>(qH), 1.0f / static_cast<float>(qW), 1.0f / static_cast<float>(qH) },
			.threshold = { std::exp2(a_settings.lensFlareThreshold), (std::max)(a_settings.lensFlareKnee, 0.1f), a_settings.lensFlareGhostIntensity, a_settings.lensFlareGhostDispersion },
			.halo = { a_settings.lensFlareHaloIntensity, a_settings.lensFlareHaloRadius, a_settings.lensFlareHaloWidth, 0.65f },
			.starburst = { a_settings.lensFlareStarburstIntensity, a_settings.lensFlareStarburstLength, static_cast<float>(a_camera.apertureBlades), rotRad },
			.anamorphic = { a_settings.lensFlareAnamorphicIntensity, a_settings.lensFlareAnamorphicLength, a_camera.fNumberDiffractionScale, aspect },
			.anamorphicTint = { a_settings.lensFlareAnamorphicTint[0], a_settings.lensFlareAnamorphicTint[1], a_settings.lensFlareAnamorphicTint[2], a_settings.lensFlareIntensity },
			.passParam = { 1.0f, 0.0f, 1.0f, 0.90f },
			.exposure = { a_frame.values.autoExposure ? kExposureTarget * compensation : compensation, darkest, brightest, a_frame.values.autoExposure ? 1.0f : 0.0f },
			.extras = { a_frame.nightExposureCurveEV, a_settings.lensFlareDirt, a_sourceUvScaleU, a_sourceUvScaleV }
		};

		ID3D11SamplerState* samplers[2]{ cs::render::GetLinearClampSampler(), _borderSampler.get() };
		a_context->CSSetSamplers(0, 2, samplers);
		ID3D11Buffer* cb = _cb->CB();
		a_context->CSSetConstantBuffers(1, 1, &cb);

		const UINT gx = Groups(qW, 8u);
		const UINT gy = Groups(qH, 8u);
		ID3D11ShaderResourceView* noSRVs[4]{};
		ID3D11UnorderedAccessView* noUAVs[1]{};

		auto dispatch = [&](ID3D11ComputeShader* a_cs, ID3D11ShaderResourceView* a_s0, ID3D11ShaderResourceView* a_s1,
							ID3D11ShaderResourceView* a_s2, ID3D11UnorderedAccessView* a_u0) {
			_cb->Update(data);
			ID3D11ShaderResourceView* srvs[3]{ a_s0, a_s1, a_s2 };
			a_context->CSSetShaderResources(0, 3, srvs);
			a_context->CSSetUnorderedAccessViews(0, 1, &a_u0, nullptr);
			a_context->CSSetShader(a_cs, nullptr, 0);
			a_context->Dispatch(gx, gy, 1u);
			a_context->CSSetShaderResources(0, 3, noSRVs);
			a_context->CSSetUnorderedAccessViews(0, 1, noUAVs, nullptr);
		};

		// 1. Quarter-res soft-knee highlight extraction from crisp scene HDR (anti-flicker 4-tap Karis box downsample).
		dispatch(_thresholdCS.get(), a_sceneHDRSRV, nullptr, a_adaptationSRV, _threshold->uav.get());

		// 2. Multi-order chromatic ghosts + optical fisheye halo (strictly from thresholded highlight map, zero sky fog).
		if (a_settings.lensFlareGhostIntensity > 1e-4f || a_settings.lensFlareHaloIntensity > 1e-4f) {
			dispatch(_ghostHaloCS.get(), _threshold->srv.get(), nullptr, nullptr, _ghostHalo->uav.get());
		} else {
			const float zero[4]{};
			a_context->ClearUnorderedAccessViewFloat(_ghostHalo->uav.get(), zero);
		}

		// 3. Separable Kawase 1D streaks: aperture diffraction starburst + anamorphic horizontal cinema streak.
		const float zero[4]{};
		a_context->ClearUnorderedAccessViewFloat(_streakAccum->uav.get(), zero);

		auto runStreakAxis = [&](float a_dirX, float a_dirY, float a_lengthScale, float a_weight, float a_tintR, float a_tintG, float a_tintB, int a_passes) {
			// Normalize step to physical screen height fraction so streak length is 100% resolution independent.
			const float baseStepUV = 0.0024f * std::clamp(a_lengthScale, 0.1f, 2.0f);
			const float uvDirX = (a_dirX / aspect) * baseStepUV;
			const float uvDirY = a_dirY * baseStepUV;
			ID3D11ShaderResourceView* srcSRV = _threshold->srv.get();
			buffer::Texture2D* dstTex = _streakPing.get();
			buffer::Texture2D* altTex = _streakPong.get();
			for (int p = 0; p < a_passes; ++p) {
				// Kawase exponential stride: 1, 4, 16 yields 4^3 = 64-tap smooth continuous streak in just 3 passes.
				data.passParam = { uvDirX, uvDirY, std::pow(4.0f, static_cast<float>(p)), std::pow(0.92f, std::pow(4.0f, static_cast<float>(p))) };
				dispatch(_streakPassCS.get(), srcSRV, nullptr, nullptr, dstTex->uav.get());
				srcSRV = dstTex->srv.get();
				std::swap(dstTex, altTex);
			}
			// Accumulate axis result into _streakAccum with tint and weight.
			data.passParam = { a_tintR * a_weight, a_tintG * a_weight, a_tintB * a_weight, 0.0f };
			dispatch(_streakAccumCS.get(), srcSRV, nullptr, nullptr, _streakAccum->uav.get());
		};

		// 3a. Aperture diffraction starburst: even blades -> N/2 axes (N rays), odd blades -> N axes (2N rays).
		if (a_settings.lensFlareStarburstIntensity > 1e-4f) {
			const std::uint32_t blades = std::clamp(a_camera.apertureBlades, 5u, 9u);
			const std::uint32_t axisCount = (blades % 2u == 0u) ? (blades / 2u) : blades;
			const float stepAngle = std::numbers::pi_v<float> / static_cast<float>(axisCount);
			const float axisWeight = (a_settings.lensFlareStarburstIntensity * a_camera.fNumberDiffractionScale * 1.45f) / static_cast<float>(axisCount);
			for (std::uint32_t a = 0u; a < axisCount; ++a) {
				const float angle = rotRad + static_cast<float>(a) * stepAngle;
				// Subtle spectral warmth/coolness variation across rays mimics iris diffraction dispersion.
				const float phase = static_cast<float>(a) / static_cast<float>(axisCount);
				const float rTint = 0.94f + 0.12f * std::cos(phase * 6.2831853f);
				const float gTint = 0.96f + 0.08f * std::cos((phase + 0.33f) * 6.2831853f);
				const float bTint = 0.94f + 0.12f * std::cos((phase + 0.66f) * 6.2831853f);
				runStreakAxis(std::cos(angle), std::sin(angle), a_settings.lensFlareStarburstLength, axisWeight, rTint, gTint, bTint, 3);
			}
		}

		// 3b. Anamorphic horizontal cinema streak (3-pass Kawase horizontal sweep).
		if (a_settings.lensFlareAnamorphicIntensity > 1e-4f) {
			runStreakAxis(
				1.0f, 0.0f,
				a_settings.lensFlareAnamorphicLength * 1.85f,
				a_settings.lensFlareAnamorphicIntensity * 1.65f,
				a_settings.lensFlareAnamorphicTint[0],
				a_settings.lensFlareAnamorphicTint[1],
				a_settings.lensFlareAnamorphicTint[2],
				3);
		}

		// 4. Final soft compose (ghosts + halo + streaks + subtle procedural coating micro-scatter).
		dispatch(_composeCS.get(), _ghostHalo->srv.get(), _streakAccum->srv.get(), nullptr, _output->uav.get());

		ID3D11SamplerState* noSamplers[2]{};
		a_context->CSSetSamplers(0, 2, noSamplers);
		_produced = true;
		return _output->srv.get();
	}
}
