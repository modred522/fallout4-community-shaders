// Sky & Atmosphere: the fog, its sky-colored cube and the volumetric light (froxels).

#include "Atmosphere.h"
#include "AtmosphereInternal.h"

#include "LightLimitFix.h"
#include "Log.h"
#include "Render/Annotation.h"
#include "Render/ComputePasses.h"
#include "Render/Engine.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameProfiler.h"
#include "Render/RendererContext.h"
#include "Render/SharedData.h"
#include "Render/SkyReflectionCube.h"
#include "Render/SubstrateSlots.h"
#include "SkySync.h"
#include "VolumetricShadows.h"
#include "World/Weather/Core.h"

#include <d3d11.h>

#include <algorithm>
#include <array>
#include <cmath>

namespace cs::features
{
	using namespace atmosphere::detail;

	namespace
	{
		auto* L = cs::log::Get("cs.feature.atmosphere");
		namespace at = atmosphere;

		// The host's sky reflection cube is in world directions (checked in game against the drawn sky).
		constexpr float kSkyCubeSign = 1.0f;
		// Volumetric quality presets: tile pixels and depth slices.
		constexpr std::array<std::pair<UINT, UINT>, 3> kFroxelPresets{ { { 24, 48 }, { 16, 64 }, { 12, 96 } } };
		constexpr UINT kMaxAdaptiveExtra = 16;

		// Halton sequence for the per-frame froxel jitter.
		float Halton(std::uint32_t a_index, std::uint32_t a_base)
		{
			float result = 0.0f;
			float fraction = 1.0f / a_base;
			while (a_index > 0) {
				result += fraction * (a_index % a_base);
				a_index /= a_base;
				fraction /= a_base;
			}
			return result;
		}
	}

	bool Atmosphere::EnsureShaftResources(ID3D11Device* a_device)
	{
		if (_beerShadowMap && _aerialShaftsUAV && _farFogUAV && _skyShadow)
			return true;
		if (!a_device)
			return false;
		_beerShadowMap = cs::render::CreateComputeTexture(kBsmSize, kBsmSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "Atmosphere/BeerShadowMap");
		_skyShadow = cs::render::CreateComputeTexture(kShaftsWidth, kShaftsHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, "Atmosphere/SkyShadowDeficit");
		const D3D11_TEXTURE3D_DESC volDesc{
			.Width = kShaftsWidth,
			.Height = kShaftsHeight,
			.Depth = kShaftsDepth,
			.MipLevels = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		if (!_beerShadowMap || !_skyShadow ||
			FAILED(a_device->CreateTexture3D(&volDesc, nullptr, _aerialShafts.put())) ||
			FAILED(a_device->CreateShaderResourceView(_aerialShafts.get(), nullptr, _aerialShaftsSRV.put())) ||
			FAILED(a_device->CreateUnorderedAccessView(_aerialShafts.get(), nullptr, _aerialShaftsUAV.put())) ||
			FAILED(a_device->CreateTexture3D(&volDesc, nullptr, _farFog.put())) ||
			FAILED(a_device->CreateShaderResourceView(_farFog.get(), nullptr, _farFogSRV.put())) ||
			FAILED(a_device->CreateUnorderedAccessView(_farFog.get(), nullptr, _farFogUAV.put()))) {
			_beerShadowMap.reset();
			_skyShadow.reset();
			_aerialShafts = nullptr;
			_aerialShaftsSRV = nullptr;
			_aerialShaftsUAV = nullptr;
			_farFog = nullptr;
			_farFogSRV = nullptr;
			_farFogUAV = nullptr;
			return false;
		}
		cs::render::annotation::SetName(_aerialShafts.get(), "Atmosphere/AerialShafts");
		cs::render::annotation::SetName(_farFog.get(), "Atmosphere/FarFog");
		L->info("Sky & Atmosphere: crepuscular ray volumes allocated (BSM {}^2, frustum {}x{}x{})", kBsmSize, kShaftsWidth, kShaftsHeight, kShaftsDepth);
		return true;
	}

	void Atmosphere::RenderFog()
	{
		if (!_produced.load(std::memory_order_acquire) || !_settings.fog || !_aerialCS || !_aerialUAV) {
			// Without the volume this frame: the native godrays back at full scale, and no stale history on resume.
			SkySync::GetSingleton()->RequestGodrayScale(1.0f);
			_historyValid = false;
			_farShaftsValid.store(false, std::memory_order_release);
			return;
		}
		auto* context = cs::engine::GetImmediateContext();
		if (!context)
			return;
		auto* device = cs::engine::GetDevice();
		const bool useShafts = !_inputs.interior && _settings.volumetricClouds && _aerialShaftsCS && _beerShadowCB && device && EnsureShaftResources(device);
		if (!useShafts)
			UpdateCloudMap(context);
		UpdateSkyFog(context);
		if (useShafts) {
			cs::engine::ComputeOMScope scope(context, 5, 1, 3, 2);
			cs::render::ScopedComputeSharedDataBinding substrate(context);
			cs::render::annotation::ScopedEvent event("Atmosphere::AerialShafts");
			ID3D11Buffer* bsmCB = _beerShadowCB->CB();
			context->CSSetConstantBuffers(1, 1, &bsmCB);
			ID3D11ShaderResourceView* srvs[5]{ _transmittance->srv.get(), _multiScattering->srv.get(), nullptr, _ambient ? _ambient->srv.get() : nullptr,
				_bsmValid && _beerShadowMap ? _beerShadowMap->srv.get() : nullptr };
			context->CSSetShaderResources(0, 5, srvs);
			ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
			context->CSSetSamplers(0, 1, &sampler);
			ID3D11UnorderedAccessView* uavs[3]{ _aerialShaftsUAV.get(), _farFogUAV.get(), _skyShadow->uav.get() };
			context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
			context->CSSetShader(_aerialShaftsCS.get(), nullptr, 0);
			context->Dispatch(Groups(kShaftsWidth, 8), Groups(kShaftsHeight, 8), 1);
			ID3D11UnorderedAccessView* noUAVs[3]{};
			context->CSSetUnorderedAccessViews(0, 3, noUAVs, nullptr);
			ID3D11ShaderResourceView* noSRVs[5]{};
			context->CSSetShaderResources(0, 5, noSRVs);
			ID3D11Buffer* noCB = nullptr;
			context->CSSetConstantBuffers(1, 1, &noCB);
			_aerialValid.store(true, std::memory_order_release);
			_farShaftsValid.store(true, std::memory_order_release);
		} else {
			cs::engine::ComputeOMScope scope(context, 4, 1, 1, 0);
			cs::render::ScopedComputeSharedDataBinding substrate(context);
			cs::render::annotation::ScopedEvent event("Atmosphere::Aerial");
			// Bound while it exists: row 16 w (from the frame's start) decides its use, and a null map would read as full shadow.
			// The ambient's texel 6 lights the air under a cloud deck (W3.2).
			ID3D11ShaderResourceView* srvs[4]{ _transmittance->srv.get(), _multiScattering->srv.get(), _cloudMap ? _cloudMap->srv.get() : nullptr,
				_ambient ? _ambient->srv.get() : nullptr };
			context->CSSetShaderResources(0, 4, srvs);
			ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
			context->CSSetSamplers(0, 1, &sampler);
			ID3D11UnorderedAccessView* uav = _aerialUAV.get();
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			context->CSSetShader(_aerialCS.get(), nullptr, 0);
			context->Dispatch(Groups(kAerialSize, 8), Groups(kAerialSize, 8), 1);
			uav = nullptr;
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			ID3D11ShaderResourceView* noSRVs[4]{};
			context->CSSetShaderResources(0, 4, noSRVs);
			_aerialValid.store(true, std::memory_order_release);
			_farShaftsValid.store(false, std::memory_order_release);
		}

		const bool volumetric = _settings.volumetric && _injectCS && _integrateCS && _ambient;
		// The froxels carry the sun's and moon's scattering for the physical share only; the authored share (the kept
		// weathers) keeps the weather's authored godrays, part of its look like its fog color.
		const float authoredShare = std::clamp(_params[ATMOSPHERE_ROW_AUTHORED].w, 0.0f, 1.0f);
		SkySync::GetSingleton()->RequestGodrayScale(volumetric && _froxelValid.load(std::memory_order_acquire) ? std::lerp(_settings.nativeGodrays, 1.0f, authoredShare) : 1.0f);
		if (!volumetric) {
			_froxelValid.store(false, std::memory_order_release);
			_historyValid = false;
			return;
		}
		auto* texture = cs::engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kMain);
		if (!texture)
			return;
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		RenderFroxels(context, desc.Width, desc.Height);
	}

	// The sky reflection cube renders at the water update (this frame's faces); its blurred copy is rebuilt every other
	// frame (0.01 ms) and its mips by the hardware.
	void Atmosphere::UpdateSkyFog(ID3D11DeviceContext* a_context)
	{
		const bool wanted = _skyCubeConsumer && !_inputs.interior && _skyFogUAV;
		ID3D11ShaderResourceView* source = wanted ? cs::engine::GetSkyReflectionCubeSRV() : nullptr;
		if (!source) {
			// A short dropout keeps the last cube; indoors, or a long one, lets the fog fade back to its own colors.
			if (!wanted || ++_skyFogMissing > kSkyFogGraceFrames)
				_skyFogValid.store(false, std::memory_order_release);
			return;
		}
		_skyFogMissing = 0;
		const bool lightningFlash = _settings.cloudLightning && cs::weather::CurrentDynamicState().lightningActive &&
		                            cs::weather::CurrentDynamicState().lightningPulse > 0.0f;
		if (lightningFlash || _skyFogHadLightning)
			at::FrameScheduler::Invalidate(_skyFogTask);
		_skyFogHadLightning = lightningFlash;
		if (_skyFogValid.load(std::memory_order_acquire) && !_scheduler.Due(_skyFogTask))
			return;
		// The sun disc and the moon would dominate a blurred texel; the fog's own term scatters them.
		const float brightest = 8.0f * (std::max)(_inputs.physicalLuminance, 1e-3f);
		_skyFogCB->Update(SkyFogCB{ { brightest, kSkyCubeSign, static_cast<float>(kSkyFogSize), 0.0f } });
		cs::engine::ComputeOMScope scope(a_context, 1, 1, 1, 1);
		cs::render::annotation::ScopedEvent event("Atmosphere::SkyFogCube");
		ID3D11Buffer* buffer = _skyFogCB->CB();
		a_context->CSSetConstantBuffers(0, 1, &buffer);
		a_context->CSSetShaderResources(0, 1, &source);
		ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
		a_context->CSSetSamplers(0, 1, &sampler);
		ID3D11UnorderedAccessView* uav = _skyFogUAV.get();
		a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		a_context->CSSetShader(_skyFogCS.get(), nullptr, 0);
		a_context->Dispatch(Groups(kSkyFogSize, 8), Groups(kSkyFogSize, 8), 6);
		uav = nullptr;
		a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		ID3D11ShaderResourceView* none = nullptr;
		a_context->CSSetShaderResources(0, 1, &none);
		buffer = nullptr;
		a_context->CSSetConstantBuffers(0, 1, &buffer);
		a_context->GenerateMips(_skyFogSRV.get());
		_skyFogValid.store(true, std::memory_order_release);
	}

	bool Atmosphere::EnsureFroxels(UINT a_width, UINT a_height)
	{
		const auto preset = kFroxelPresets[(std::min)(_settings.volumetricQuality, 2u)];
		const UINT tile = preset.first + (_settings.volumetricAdaptive ? _adaptiveExtra : 0u);
		const std::array<UINT, 3> dims{ Groups(a_width, tile), Groups(a_height, tile), preset.second };
		if (_integrated && dims == _froxelDims)
			return true;
		auto* device = cs::engine::GetDevice();
		if (!device)
			return false;
		_scattering = {};
		_scatteringSRV = {};
		_scatteringUAV = {};
		_integrated = nullptr;
		_integratedSRV = nullptr;
		_integratedUAV = nullptr;
		_froxelValid.store(false, std::memory_order_release);
		_historyValid = false;
		const D3D11_TEXTURE3D_DESC volume{
			.Width = dims[0],
			.Height = dims[1],
			.Depth = dims[2],
			.MipLevels = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		for (std::size_t i = 0; i < 2; ++i) {
			if (FAILED(device->CreateTexture3D(&volume, nullptr, _scattering[i].put())) ||
				FAILED(device->CreateShaderResourceView(_scattering[i].get(), nullptr, _scatteringSRV[i].put())) ||
				FAILED(device->CreateUnorderedAccessView(_scattering[i].get(), nullptr, _scatteringUAV[i].put())))
				return false;
			cs::render::annotation::SetName(_scattering[i].get(), i ? "Atmosphere/FroxelScatteringB" : "Atmosphere/FroxelScatteringA");
		}
		if (FAILED(device->CreateTexture3D(&volume, nullptr, _integrated.put())) ||
			FAILED(device->CreateShaderResourceView(_integrated.get(), nullptr, _integratedSRV.put())) ||
			FAILED(device->CreateUnorderedAccessView(_integrated.get(), nullptr, _integratedUAV.put())))
			return false;
		cs::render::annotation::SetName(_integrated.get(), "Atmosphere/FroxelIntegrated");
		_froxelDims = dims;
		_froxelTile = tile;
		L->info("Sky & Atmosphere: froxel volume {}x{}x{} ({}-pixel tiles) for {}x{}", dims[0], dims[1], dims[2], tile, a_width, a_height);
		return true;
	}

	void Atmosphere::RenderFroxels(ID3D11DeviceContext* a_context, UINT a_width, UINT a_height)
	{
		AdaptFroxels();
		if (!EnsureFroxels(a_width, a_height))
			return;
		const auto* timer = RE::BSTimer::GetSingleton();
		const float delta = timer ? (std::max)(timer->realTimeDelta, 0.0f) : 0.0f;
		// The ground's wind drifts the fog's noise: the description's (10 m), blended through the transition; still air
		// indoors. Wrap at 10000 noise cells so long sessions never lose float32 precision.
		if (!_inputs.interior) {
			const auto description = cs::weather::CurrentDescription();
			float speed10m = description.windSpeed;
			float windDeg = description.windDirection;
			if (_settings.windGusts) {
				const auto dynamic = cs::weather::CurrentDynamicState();
				const float strength = std::clamp(_settings.windGustStrength, 0.0f, 3.0f);
				speed10m = (std::max)(std::lerp(description.windSpeed, dynamic.effectiveWindSpeed, strength), 0.0f);
				const float turn = std::fmod(dynamic.effectiveWindDirection - description.windDirection + 540.0f, 360.0f) - 180.0f;
				windDeg = description.windDirection + turn * (std::min)(strength, 1.0f);
			}
			const float speed = speed10m * 0.001f;  // km/s
			const float angle = windDeg * (kPi / 180.0f);
			const float frequency = 1000.0f / (std::max)(_settings.volumetricNoiseSize, 1.0f);
			constexpr float kNoiseWrap = 10000.0f;
			_windOffset.x = std::fmod(_windOffset.x - std::sin(angle) * speed * delta * frequency, kNoiseWrap);
			_windOffset.y = std::fmod(_windOffset.y - std::cos(angle) * speed * delta * frequency, kNoiseWrap);
			_windOffset.z = std::fmod(_windOffset.z - 0.0005f * delta * frequency, kNoiseWrap);
		}
		++_froxelFrame;
		auto* shadowMap = VolumetricShadows::GetSingleton()->GetShadowMapSRV();
		ID3D11ShaderResourceView* clusterViews[4]{};
		ID3D11ShaderResourceView* localShadowViews[2]{};
		ID3D11Buffer* strictLights = nullptr;
		const bool localLights = _settings.volumetricLocalLights && LightLimitFix::GetSingleton()->IsActive() &&
		                         LightLimitFix::GetSingleton()->GetClusterViews(clusterViews, localShadowViews, strictLights);
		ID3D11ShaderResourceView* shadowLights = shadowMap ? cs::engine::GetSunShadowLightsSRV<2>() : nullptr;
		const FroxelCB data{
			.dims = { _froxelDims[0], _froxelDims[1], _froxelDims[2], _froxelFrame },
			.placement = { _settings.volumetricRange / 1000.0f, Halton(_froxelFrame % 64 + 1, 2), Halton(_froxelFrame % 64 + 1, 3) - 0.5f,
				Halton(_froxelFrame % 64 + 1, 5) - 0.5f },
			.temporal = { _historyValid ? _settings.volumetricHistory : 0.0f, _settings.volumetricNoise, 1000.0f / (std::max)(_settings.volumetricNoiseSize, 1.0f),
				_settings.volumetricCheckerboard && _historyValid ? 1.0f : 0.0f },
			.wind = { _windOffset.x, _windOffset.y, _windOffset.z, shadowMap && shadowLights ? 1.0f : 0.0f },
			.localLights = { localLights ? 1.0f : 0.0f, _settings.localLightScattering, 0.0f, static_cast<float>(_froxelTile) }
		};
		_froxelCB->Update(data);

		const std::uint32_t current = _scatteringIndex ^ 1u;
		// The scope clears the low slots; the cascades (t18, t98), clusters (t34-t37, t102-t103) and b3 are unbound below.
		cs::engine::ComputeOMScope scope(a_context, 4, 1, 2, 4);
		cs::render::ScopedComputeSharedDataBinding substrate(a_context);
		ID3D11Buffer* cbs[2]{ _froxelCB->CB(), _bsmValid && _beerShadowCB ? _beerShadowCB->CB() : nullptr };
		a_context->CSSetConstantBuffers(0, 2, cbs);
		ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
		a_context->CSSetSamplers(0, 1, &sampler);
		a_context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &sampler);
		{
			cs::render::annotation::ScopedEvent event("Atmosphere::FroxelInject");
			ID3D11ShaderResourceView* srvs[7]{ _transmittance->srv.get(), _ambient->srv.get(), _scatteringSRV[_scatteringIndex].get(), nullptr,
				_cloudMap ? _cloudMap->srv.get() : nullptr,
				_skyFogWeight.load(std::memory_order_relaxed) > 0.0f ? _skyFogSRV.get() : nullptr,
				_bsmValid && _beerShadowMap ? _beerShadowMap->srv.get() : nullptr };
			a_context->CSSetShaderResources(0, 7, srvs);
			a_context->CSSetShaderResources(cs::render::kVolumetricShadowsMapSlot.first, 1, &shadowMap);
			a_context->CSSetShaderResources(cs::render::kVolumetricShadowsLightsSlot.first, 1, &shadowLights);
			if (localLights) {
				a_context->CSSetShaderResources(cs::render::kLlfForwardSlot.first, 4, clusterViews);
				a_context->CSSetShaderResources(cs::render::kLlfLocalShadowSlot.first, 2, localShadowViews);
				a_context->CSSetConstantBuffers(cs::render::kLlfStrictSlot.first, 1, &strictLights);
			}
			ID3D11UnorderedAccessView* uav = _scatteringUAV[current].get();
			a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			a_context->CSSetShader(_injectCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(_froxelDims[0], 8), Groups(_froxelDims[1], 8), _froxelDims[2]);
			uav = nullptr;
			a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			ID3D11ShaderResourceView* none[7]{};
			a_context->CSSetShaderResources(0, 7, none);
			a_context->CSSetShaderResources(cs::render::kVolumetricShadowsMapSlot.first, 1, none);
			a_context->CSSetShaderResources(cs::render::kVolumetricShadowsLightsSlot.first, 1, none);
			if (localLights) {
				ID3D11ShaderResourceView* noViews[4]{};
				ID3D11Buffer* noBuffer = nullptr;
				a_context->CSSetShaderResources(cs::render::kLlfForwardSlot.first, 4, noViews);
				a_context->CSSetShaderResources(cs::render::kLlfLocalShadowSlot.first, 2, noViews);
				a_context->CSSetConstantBuffers(cs::render::kLlfStrictSlot.first, 1, &noBuffer);
			}
		}
		{
			cs::render::annotation::ScopedEvent event("Atmosphere::FroxelIntegrate");
			ID3D11ShaderResourceView* scattering = _scatteringSRV[current].get();
			a_context->CSSetShaderResources(3, 1, &scattering);
			ID3D11UnorderedAccessView* uav = _integratedUAV.get();
			a_context->CSSetUnorderedAccessViews(1, 1, &uav, nullptr);
			a_context->CSSetShader(_integrateCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(_froxelDims[0], 8), Groups(_froxelDims[1], 8), 1);
			uav = nullptr;
			a_context->CSSetUnorderedAccessViews(1, 1, &uav, nullptr);
			scattering = nullptr;
			a_context->CSSetShaderResources(3, 1, &scattering);
		}
		ID3D11SamplerState* noSampler = nullptr;
		a_context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &noSampler);
		_scatteringIndex = current;
		_historyValid = true;
		_froxelValid.store(true, std::memory_order_release);
	}

	// Coarsens the tiles by 4 pixels while the volume runs over budget and refines them with room to spare, deciding
	// every two seconds (a change rebuilds the volumes and drops the history). The GPU timings are kept on for the last
	// kWindow frames of each interval only, so the profiler's queries do not run every frame for every user.
	void Atmosphere::AdaptFroxels()
	{
		if (!_settings.volumetricAdaptive) {
			_adaptiveExtra = 0;
			return;
		}
		constexpr std::uint32_t kInterval = 120, kWindow = 24;
		if (++_adaptFrames < kInterval - kWindow)
			return;
		cs::render::profiling::KeepActive();
		float total = 0.0f;
		bool found = false;
		for (const auto& result : cs::render::profiling::GetProfiler().GetResults()) {
			if (result.valid && result.name.starts_with("Atmosphere::Froxel")) {
				total += result.gpuTimeMs;
				found = true;
			}
		}
		if (found)
			_froxelMs = _froxelMs > 0.0f ? std::lerp(_froxelMs, total, 0.2f) : total;
		if (_adaptFrames < kInterval)
			return;
		_adaptFrames = 0;
		if (_froxelMs > _settings.volumetricBudget * 1.15f && _adaptiveExtra < kMaxAdaptiveExtra) {
			_adaptiveExtra += 4;
			_froxelMs = 0.0f;
		} else if (_froxelMs > 0.0f && _froxelMs < _settings.volumetricBudget * 0.5f && _adaptiveExtra > 0) {
			_adaptiveExtra -= 4;
			_froxelMs = 0.0f;
		}
	}
}
