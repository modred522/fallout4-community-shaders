// Sky & Atmosphere: the fog, its sky-colored cube and the volumetric light (froxels).

#include "Atmosphere.h"
#include "AtmosphereInternal.h"

#include "GlobalIllumination.h"
#include "LightLimitFix.h"
#include "Log.h"
#include "Render/Annotation.h"
#include "Render/ComputePasses.h"
#include "Render/Engine.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameProfiler.h"
#include "Render/RenderExtents.h"
#include "Render/RendererContext.h"
#include "Render/Scene/SharedHiZ.h"
#include "Render/SharedData.h"
#include "Render/SkyReflectionCube.h"
#include "Render/SubstrateSlots.h"
#include "Render/SunShadowLights.h"
#include "SkySync.h"
#include "World/Sky.h"
#include "World/Weather/Core.h"

#include <d3d11.h>

#include <algorithm>
#include <array>
#include <bit>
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
		UpdateFogVramBytes();
		L->info("Sky & Atmosphere: crepuscular ray volumes allocated (BSM {}^2, frustum {}x{}x{})", kBsmSize, kShaftsWidth, kShaftsHeight, kShaftsDepth);
		return true;
	}

	void Atmosphere::UpdateFogVramBytes() noexcept
	{
		// Base LUTs: transmittance(256x64x8) + multiScat(32x32x8) + skyView(192x108x2x8) + aerial(32^3x8) + skyFog(32^2x6x8x4/3).
		std::uint64_t total = (256ull * 64ull + 32ull * 32ull + 192ull * 108ull * 2ull + 32ull * 32ull * 32ull) * 8ull;
		if (_beerShadowMap)
			total += static_cast<std::uint64_t>(kBsmSize) * kBsmSize * 8ull;
		if (_skyShadow)
			total += static_cast<std::uint64_t>(kShaftsWidth) * kShaftsHeight * 8ull;
		if (_aerialShafts)
			total += static_cast<std::uint64_t>(kShaftsWidth) * kShaftsHeight * kShaftsDepth * 8ull;
		if (_farFog)
			total += static_cast<std::uint64_t>(kShaftsWidth) * kShaftsHeight * kShaftsDepth * 8ull;
		if (_integrated && _froxelDims[0] > 0u && _froxelDims[1] > 0u && _froxelDims[2] > 0u) {
			// 3x RGBA16F froxel volumes (scattering[0], scattering[1], integrated).
			total += 3ull * _froxelDims[0] * _froxelDims[1] * _froxelDims[2] * 8ull;
		}
		_allocatedVramBytes.store(total, std::memory_order_relaxed);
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
		UpdateSkyFog(context);
		if (useShafts) {
			// Phase P5-A (C-4): Bind current-frame SharedHiZMax (t5) so CS_AerialPerspectiveShafts skips
			// clear-sky skyShadow baseline & distant beyond-surface march on 100% occluded ground/building columns.
			const auto hizInfo = cs::render::SharedHiZ::GetInfo();
			const std::uint32_t curFrame = cs::engine::GetFrameCount();
			ID3D11ShaderResourceView* aerialHiZ =
				(hizInfo.maxBuiltFrame == curFrame && hizInfo.maxMip0Width > 0u && hizInfo.maxMip0Height > 0u) ?
					cs::render::SharedHiZ::GetCurrentMaxDepthSRV() :
					nullptr;
			cs::engine::ComputeOMScope scope(context, 6, 1, 3, 2);
			cs::render::ScopedComputeSharedDataBinding substrate(context);
			cs::render::annotation::ScopedEvent event("Atmosphere::AerialShafts");
			ID3D11Buffer* bsmCB = _beerShadowCB->CB();
			context->CSSetConstantBuffers(1, 1, &bsmCB);
			ID3D11ShaderResourceView* srvs[6]{ _transmittance->srv.get(), _multiScattering->srv.get(), nullptr, _ambient ? _ambient->srv.get() : nullptr,
				_bsmValid && _beerShadowMap ? _beerShadowMap->srv.get() : nullptr, aerialHiZ };
			context->CSSetShaderResources(0, 6, srvs);
			ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
			context->CSSetSamplers(0, 1, &sampler);
			ID3D11UnorderedAccessView* uavs[3]{ _aerialShaftsUAV.get(), _farFogUAV.get(), _skyShadow->uav.get() };
			context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
			context->CSSetShader(_aerialShaftsCS.get(), nullptr, 0);
			context->Dispatch(Groups(kShaftsWidth, 8), Groups(kShaftsHeight, 8), 1);
			ID3D11UnorderedAccessView* noUAVs[3]{};
			context->CSSetUnorderedAccessViews(0, 3, noUAVs, nullptr);
			ID3D11ShaderResourceView* noSRVs[6]{};
			context->CSSetShaderResources(0, 6, noSRVs);
			ID3D11Buffer* noCB = nullptr;
			context->CSSetConstantBuffers(1, 1, &noCB);
			_aerialValid.store(true, std::memory_order_release);
			_farShaftsValid.store(true, std::memory_order_release);
		} else {
			cs::engine::ComputeOMScope scope(context, 4, 1, 1, 0);
			cs::render::ScopedComputeSharedDataBinding substrate(context);
			cs::render::annotation::ScopedEvent event("Atmosphere::Aerial");
			// The ambient's texel 6 lights the air under a cloud deck (W3.2).
			ID3D11ShaderResourceView* srvs[4]{ _transmittance->srv.get(), _multiScattering->srv.get(), nullptr,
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
		const auto render = cs::render::GetRenderResolution().render;
		const UINT activeW = render.width > 0u ? (std::min)(render.width, desc.Width) : desc.Width;
		const UINT activeH = render.height > 0u ? (std::min)(render.height, desc.Height) : desc.Height;
		RenderFroxels(context, activeW, activeH);
	}

	// The sky reflection cube renders at the water update (this frame's faces); its blurred copy is rebuilt every other
	// frame (0.01 ms) and its mips by the hardware.
	void Atmosphere::UpdateSkyFog(ID3D11DeviceContext* a_context)
	{
		const bool wanted = _skyCubeConsumer && _needsSkyFog.load(std::memory_order_relaxed) && _skyFogUAV;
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
		UpdateFogVramBytes();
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
		const bool interiorOverhaul = _inputs.interior && _settings.interiorVolumetricOverhaul;
		const float activeRangeKm = (interiorOverhaul ? _settings.interiorVolumetricRange : _settings.volumetricRange) / 1000.0f;
		if (std::abs(activeRangeKm - _lastFroxelRangeKm) > 1e-4f) {
			_historyValid = false;
			_lastFroxelRangeKm = activeRangeKm;
		}
		const float activeNoiseAmount = interiorOverhaul ? _settings.interiorDustNoise : _settings.volumetricNoise;
		const float activeNoiseSize = interiorOverhaul ? (std::max)(_settings.interiorDustSize, 1.0f) : (std::max)(_settings.volumetricNoiseSize, 1.0f);
		const float activeNoiseFreq = 1000.0f / activeNoiseSize;
		constexpr float kNoiseWrap = 10000.0f;
		// Outdoors: ground wind drifts the fog noise. Indoors (Phase 5): gentle room thermal convection (~0.08 m/s slow
		// upward/lateral drift, estimate) brings dust beams alive without stormy motion; legacy mode stays still.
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
			_windOffset.x = std::fmod(_windOffset.x - std::sin(angle) * speed * delta * activeNoiseFreq, kNoiseWrap);
			_windOffset.y = std::fmod(_windOffset.y - std::cos(angle) * speed * delta * activeNoiseFreq, kNoiseWrap);
			_windOffset.z = std::fmod(_windOffset.z - 0.0005f * delta * activeNoiseFreq, kNoiseWrap);
		} else if (interiorOverhaul) {
			constexpr float kIndoorConvectionKmPerSec = 0.00008f;  // 0.08 m/s gentle room thermal draft (estimate)
			_windOffset.x = std::fmod(_windOffset.x + 0.35f * kIndoorConvectionKmPerSec * delta * activeNoiseFreq, kNoiseWrap);
			_windOffset.y = std::fmod(_windOffset.y - 0.25f * kIndoorConvectionKmPerSec * delta * activeNoiseFreq, kNoiseWrap);
			_windOffset.z = std::fmod(_windOffset.z - 0.90f * kIndoorConvectionKmPerSec * delta * activeNoiseFreq, kNoiseWrap);
		}
		++_froxelFrame;
		auto* shadowMap = cs::engine::GetSunCascadeMirrorSRV();
		ID3D11ShaderResourceView* clusterViews[4]{};
		ID3D11ShaderResourceView* localShadowViews[2]{};
		ID3D11Buffer* strictLights = nullptr;
		const bool localLights = _settings.volumetricLocalLights && LightLimitFix::GetSingleton()->IsActive() &&
		                         LightLimitFix::GetSingleton()->GetClusterViews(clusterViews, localShadowViews, strictLights);
		ID3D11ShaderResourceView* shadowLights = shadowMap ? cs::engine::GetSunShadowLightsSRV<2>() : nullptr;

		GlobalIllumination::InteriorFroxelBindings giBindings{};
		std::uint32_t interiorFlags = 0u;
		float historyWeight = _historyValid ? _settings.volumetricHistory : 0.0f;
		if (interiorOverhaul) {
			interiorFlags |= 1u;
			giBindings = GlobalIllumination::GetSingleton()->GetInteriorFroxelBindings();
			if (giBindings.voxelValid)
				interiorFlags |= 2u;
			if (giBindings.ddgiValid && _settings.interiorAirBounce > 1e-4f)
				interiorFlags |= 4u;
			if (cs::engine::HasSunShadows() && shadowMap && shadowLights) {
				interiorFlags |= 8u;
				// Relax temporal smoothing during thunderstorm lightning flashes so skylight volumetric shafts snap cleanly.
				if (_settings.syncExteriorWeatherIndoors && _settings.cloudLightning) {
					const auto dynamic = cs::weather::CurrentDynamicState();
					if (dynamic.lightningActive && dynamic.lightningPulse > 0.05f)
						historyWeight *= (1.0f - 0.75f * std::clamp(dynamic.lightningPulse, 0.0f, 1.0f));
				}
			}
		}

		// Phase O1-3: Conservative SharedHiZMax depth-bounds culling (current frame skip + previous frame disocclusion reject).
		const auto hizInfo = cs::render::SharedHiZ::GetInfo();
		const std::uint32_t curFrame = cs::engine::GetFrameCount();
		ID3D11ShaderResourceView* currHiZ =
			(hizInfo.maxBuiltFrame == curFrame && hizInfo.activeWidth == a_width && hizInfo.activeHeight == a_height &&
				hizInfo.maxMip0Width > 0u && hizInfo.maxMip0Height > 0u) ?
				cs::render::SharedHiZ::GetCurrentMaxDepthSRV() :
				nullptr;
		ID3D11ShaderResourceView* prevHiZ =
			(currHiZ && hizInfo.hasPrevMax) ? cs::render::SharedHiZ::GetPreviousMaxDepthSRV() : nullptr;
		const std::uint32_t hizMip = (_froxelTile <= 16u) ? 4u : 5u;
		const std::uint32_t mipW = (std::max)(hizInfo.maxMip0Width >> hizMip, 1u);
		const std::uint32_t mipH = (std::max)(hizInfo.maxMip0Height >> hizMip, 1u);
		const std::uint32_t activeMipW = (std::min)((a_width + ((2u << hizMip) - 1u)) >> (hizMip + 1u), mipW);
		const std::uint32_t activeMipH = (std::min)((a_height + ((2u << hizMip) - 1u)) >> (hizMip + 1u), mipH);
		std::uint32_t hizFlags = 0u;
		if (currHiZ && activeMipW > 0u && activeMipH > 0u) {
			hizFlags |= 1u;
			if (prevHiZ)
				hizFlags |= 2u;
		}
		const float cellPx = static_cast<float>(2u << hizMip);

		FroxelCB data{
			.dims = { _froxelDims[0], _froxelDims[1], _froxelDims[2], _froxelFrame },
			.placement = { activeRangeKm, Halton(_froxelFrame % 64 + 1, 2), Halton(_froxelFrame % 64 + 1, 3) - 0.5f,
				Halton(_froxelFrame % 64 + 1, 5) - 0.5f },
			.temporal = { historyWeight, activeNoiseAmount, activeNoiseFreq,
				_settings.volumetricCheckerboard && _historyValid ? 1.0f : 0.0f },
			.wind = { _windOffset.x, _windOffset.y, _windOffset.z, shadowMap && shadowLights ? 1.0f : 0.0f },
			.localLights = { localLights ? 1.0f : 0.0f, _settings.localLightScattering, 0.0f, static_cast<float>(_froxelTile) },
			.interiorParams = { std::bit_cast<float>(interiorFlags), std::clamp(_settings.interiorAirBounce, 0.0f, 2.0f), 1.0f, 0.0f },
			.giBrickOrigin = {
				{ giBindings.brickOrigin[0][0], giBindings.brickOrigin[0][1], giBindings.brickOrigin[0][2], giBindings.brickOrigin[0][3] },
				{ giBindings.brickOrigin[1][0], giBindings.brickOrigin[1][1], giBindings.brickOrigin[1][2], giBindings.brickOrigin[1][3] } },
			.giVoxelSizes = { giBindings.voxelSizes[0], giBindings.voxelSizes[1], 0.0f, 0.0f },
			.hizParams = { std::bit_cast<float>(hizFlags), static_cast<float>(hizMip), static_cast<float>(activeMipW > 0u ? activeMipW - 1u : 0u), static_cast<float>(activeMipH > 0u ? activeMipH - 1u : 0u) },
			.hizViewport = { static_cast<float>(a_width), static_cast<float>(a_height), cellPx, cellPx * 0.5f }
		};
		_froxelCB->Update(data);

		const std::uint32_t current = _scatteringIndex ^ 1u;
		// The scope clears the low slots; the cascades (t18, t98), clusters (t34-t37, t102-t103) and b3 are unbound below.
		cs::engine::ComputeOMScope scope(a_context, 14, 1, 2, 4);
		cs::render::ScopedComputeSharedDataBinding substrate(a_context);
		ID3D11Buffer* cbs[2]{ _froxelCB->CB(), _bsmValid && _beerShadowCB ? _beerShadowCB->CB() : nullptr };
		a_context->CSSetConstantBuffers(0, 2, cbs);
		ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
		a_context->CSSetSamplers(0, 1, &sampler);
		a_context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &sampler);
		{
			cs::render::annotation::ScopedEvent event("Atmosphere::FroxelInject");
			ID3D11ShaderResourceView* srvs[14]{ _transmittance->srv.get(), _ambient->srv.get(), _scatteringSRV[_scatteringIndex].get(), nullptr,
				nullptr,
				nullptr,
				_bsmValid && _beerShadowMap ? _beerShadowMap->srv.get() : nullptr,
				giBindings.solidBricks,
				giBindings.occMip0,
				giBindings.ddgiBounce,
				giBindings.ddgiVisibility,
				giBindings.ddgiProbeState,
				currHiZ,
				prevHiZ };
			a_context->CSSetShaderResources(0, 14, srvs);
			a_context->CSSetShaderResources(cs::render::kSunCascadeMirrorSlot.first, 1, &shadowMap);
			a_context->CSSetShaderResources(cs::render::kSunShadowLightsSlot.first, 1, &shadowLights);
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
			ID3D11ShaderResourceView* none[14]{};
			a_context->CSSetShaderResources(0, 14, none);
			a_context->CSSetShaderResources(cs::render::kSunCascadeMirrorSlot.first, 1, none);
			a_context->CSSetShaderResources(cs::render::kSunShadowLightsSlot.first, 1, none);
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
