#include "WaterEffects.h"
#include "Render/SharedDataLayout.h"
#include "Render/SubstrateSlots.h"

#include <DearModdingUI/Client.h>
#include <DirectXTex.h>
#include <d3d11.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <exception>
#include <format>
#include <string>
#include <string_view>

#include <RE/B/BSTimer.h>
#include <toml++/toml.hpp>

#include "Log.h"
#include "LogThrottle.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "Render/Annotation.h"
#include "Render/CanonicalDepth.h"
#include "Render/Engine.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/FullscreenPass.h"
#include "Render/RenderExtents.h"
#include "Render/RenderHooks.h"
#include "Render/ShaderInjection.h"
#include "Render/SharedData.h"
#include "Telemetry/Telemetry.h"
#include "Utils/CSBuffer.h"
#include "Utils/CSUtil.h"
#include "Utils/ShaderCompile.h"
#include "World/Water.h"
#include "World/Weather/Core.h"

namespace cs::features
{
	namespace we = cs::features::water_effects;

	namespace
	{
		auto* L = cs::log::Get("cs.feature.watereffects");

		constexpr const wchar_t* kCausticsPath =
			L"Data\\Shaders\\WaterEffects\\watercaustics.dds";
		constexpr const wchar_t* kWaveCsPath =
			L"Data\\Shaders\\FO4\\WaterEffects\\WaterWaveCS.hlsl";
		constexpr const wchar_t* kWaterShaderPath =
			L"Data\\Shaders\\Water.hlsl";
		constexpr const wchar_t* kAssetDetailNormalsPath =
			L"Data\\Shaders\\FO4\\WaterEffects\\Assets\\WaterDetailNormals.dds";
		constexpr const wchar_t* kAssetVoronoiLutPath =
			L"Data\\Shaders\\FO4\\WaterEffects\\Assets\\WaterVoronoiLut.dds";
		constexpr const wchar_t* kAssetSeaCurrentPath =
			L"Data\\Shaders\\FO4\\WaterEffects\\Assets\\WaterSeaCurrentNoise.dds";
		constexpr const wchar_t* kAssetWindNoisePath =
			L"Data\\Shaders\\FO4\\WaterEffects\\Assets\\WaterWindNoise.dds";
		constexpr const wchar_t* kAssetFoamTilePath =
			L"Data\\Shaders\\FO4\\WaterEffects\\Assets\\WaterFoamTile.dds";
		constexpr UINT kWaveResolution = 256u;
		constexpr UINT kWaveCascades = 3u;

		struct alignas(16) WaterWaveCBData
		{
			float windAndTime[4];
			float domainLengthsAndChop[4];
			float cascadeKMinAndDepth[4];
			float cascadeKMaxAndNormalStrength[4];
			float foamParams[4];
		};

		ID3D11Device* GetDevice() noexcept
		{
			auto* rendererData = RE::BSGraphics::GetRendererData();
			return rendererData ?
			           reinterpret_cast<ID3D11Device*>(rendererData->device) :
			           nullptr;
		}

		constexpr std::array<FeatureDebugView, 2> kDebugViews{ { { "water_caustics",
																	 "Caustics multiplier on submerged surfaces",
																	 FeatureDebugViewKind::kFullscreen },
			{ "water_submersion",
				"Depth below the cell water plane",
				FeatureDebugViewKind::kFullscreen } } };

		ID3D11DeviceContext* GetImmediateContext() noexcept
		{
			auto* rendererData = RE::BSGraphics::GetRendererData();
			return rendererData ?
			           reinterpret_cast<ID3D11DeviceContext*>(rendererData->context) :
			           nullptr;
		}

		std::string_view DebugVisualizationName(
			WaterEffects::DebugVisualization a_visualization) noexcept
		{
			switch (a_visualization) {
			case WaterEffects::DebugVisualization::kCaustics:
				return "water_caustics";
			case WaterEffects::DebugVisualization::kSubmersion:
				return "water_submersion";
			default:
				return "off";
			}
		}
	}

	WaterEffects* WaterEffects::GetSingleton()
	{
		static WaterEffects instance;
		return &instance;
	}

	std::span<const FeatureDebugView>
	WaterEffects::GetDebugViews() const noexcept
	{
		return kDebugViews;
	}

	void WaterEffects::SetDebugView(std::string_view a_view) noexcept
	{
		auto visualization = DebugVisualization::kOff;
		if (a_view == "water_caustics")
			visualization = DebugVisualization::kCaustics;
		else if (a_view == "water_submersion")
			visualization = DebugVisualization::kSubmersion;
		_debugVisualization.store(visualization, std::memory_order_release);
	}

	bool WaterEffects::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	void WaterEffects::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		field(&Settings::normalMipBias, { .format = "%.1f" });
		field(&Settings::physicalWater);
		field(&Settings::dynamicWaves);
		field(&Settings::waterFlow);
		field(&Settings::oceanDisplacement);
		field(&Settings::waterFoam);
	}

	void WaterEffects::Load()
	{
		// FO4: only owned, validated routes may activate a live contribution.
		if (!cs::engine::RegisterFeatureShaderBindings(*this, [this](cs::engine::ShaderReplacementRegistration& registration) {
				if (registration.targetId == cs::engine::ShaderInjectionTarget::kBsdfLight) {
					registration.bind = [this](ID3D11DeviceContext* a_context) { BindCaustics(a_context); };
				} else if (registration.targetId == cs::engine::ShaderInjectionTarget::kBsWater) {
					registration.bind = [this](ID3D11DeviceContext* a_context) { BindWaterTessellation(a_context); };
				}
			})) {
			FailLoad("Water caustics shader contribution registration failed.");
			return;
		}
		_registrationsReady.store(true, std::memory_order_release);

		if (!cs::engine::RegisterPreDeferredComposite(
				*this,
				[this] {
					if (auto* context = GetImmediateContext())
						RenderDebug(context);
				},
				cs::engine::HookPriority::Early)) {
			FailLoad(
				"Water caustics debug views need a deferred-composite producer");
			return;
		}
		_renderCallbacksReady.store(true, std::memory_order_release);

		L->info(
			"Water caustics installed: hooks=deferred_lights+deferred_composite, "
			"consumers=BSDFLight+BSDFComposite t{}/s{}+host debug, enabled={}.",
			cs::render::kWaterCausticsSlot.first,
			cs::render::kWaterCausticsSamplerSlot.first,
			IsEnabled());
	}

	bool WaterEffects::BuildCausticsResources(
		ID3D11Device* a_device,
		std::string& a_error)
	{
		a_error.clear();
		_causticsTexture = nullptr;
		if (!a_device) {
			a_error = "no D3D11 device";
			return false;
		}

		DirectX::ScratchImage loaded;
		DirectX::TexMetadata metadata{};
		const auto loadResult = DirectX::LoadFromDDSFile(
			kCausticsPath, DirectX::DDS_FLAGS_NONE, &metadata, loaded);
		if (FAILED(loadResult)) {
			a_error = std::format(
				"could not read Data\\Shaders\\WaterEffects\\watercaustics.dds "
				"(HRESULT 0x{:08X})",
				static_cast<std::uint32_t>(loadResult));
			return false;
		}
		if (metadata.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || metadata.arraySize != 1) {
			a_error = "watercaustics.dds is not a single 2D image";
			return false;
		}

		const auto viewResult = DirectX::CreateShaderResourceView(
			a_device,
			loaded.GetImages(),
			loaded.GetImageCount(),
			metadata,
			_causticsSrv.put());
		if (FAILED(viewResult)) {
			a_error = std::format(
				"could not create the caustics shader resource view "
				"(HRESULT 0x{:08X})",
				static_cast<std::uint32_t>(viewResult));
			return false;
		}
		winrt::com_ptr<ID3D11Resource> causticsResource;
		_causticsSrv->GetResource(causticsResource.put());
		if (!causticsResource ||
			FAILED(causticsResource->QueryInterface(
				IID_PPV_ARGS(_causticsTexture.put())))) {
			a_error = "caustics shader resource view has no texture";
			return false;
		}
		cs::render::annotation::SetName(
			_causticsTexture.get(), "WaterEffects/Caustics.Texture");
		cs::render::annotation::SetName(
			_causticsSrv.get(), "WaterEffects/Caustics.SRV");

		D3D11_SAMPLER_DESC samplerDesc{};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.MaxAnisotropy = 1;
		samplerDesc.MinLOD = 0.0f;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		const auto samplerResult = a_device->CreateSamplerState(
			&samplerDesc, _causticsSampler.put());
		if (FAILED(samplerResult)) {
			a_error = std::format(
				"could not create the caustics sampler (HRESULT 0x{:08X})",
				static_cast<std::uint32_t>(samplerResult));
			return false;
		}
		cs::render::annotation::SetName(
			_causticsSampler.get(), "WaterEffects/Caustics.Sampler");
		return true;
	}

	void WaterEffects::OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device)
	{
		std::string error;
		bool built = false;
		try {
			built = BuildCausticsResources(a_device, error);
		} catch (const std::exception& e) {
			error = e.what();
		} catch (...) {
			error = "unknown failure";
		}
		if (!built) {
			_causticsTexture = nullptr;
			_causticsSrv = nullptr;
			_causticsSampler = nullptr;
			SetValidationDetail(error);
			L->error("Water caustics resources failed: {}", error);
			return;
		}
		_resourcesReady.store(true, std::memory_order_release);
		L->info("Water caustics texture and sampler ready.");
		try {
			BuildDebugResources(a_device);
			_debugResourcesReady.store(_debugPass.Ready() && _debugPS[0] && _debugPS[1], std::memory_order_release);
		} catch (const std::exception& e) {
			L->warn("Water debug resources unavailable: {}", e.what());
		}
	}

	void WaterEffects::BuildDebugResources(ID3D11Device* a_device)
	{
		_debugPass.Create(a_device);
		for (std::size_t index = 0; index < _debugPS.size(); ++index) {
			cs::util::ShaderDefines defines;
			if (index == 1)
				defines.emplace_back("WATER_SUBMERSION_DEBUG", "1");
			_debugPS[index] = cs::util::CompilePixelShader(L"Data\\Shaders\\FO4\\WaterEffects\\Debug.hlsl", defines);
		}
	}

	void WaterEffects::RenderDebug(ID3D11DeviceContext* a_context)
	{
		_debugFrameReady = false;
		cs::render::InvalidateFullscreenDebugData();
		const auto mode = _debugVisualization.load(std::memory_order_acquire);
		if (!CanBind() || mode == DebugVisualization::kOff ||
			!_debugResourcesReady.load(std::memory_order_acquire))
			return;
		if (!cs::render::GetCanonicalSceneDepthSRV()) {
			_debugDepthMissing.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		const auto extent = cs::render::GetRenderResolution().render;
		if (!extent.IsValid())
			return;
		auto* debugTarget = cs::render::AcquireFullscreenDebugTarget();
		if (!debugTarget)
			return;
		auto* target = debugTarget->rtv.get();
		const cs::render::FullscreenPass::Scope pass(_debugPass, a_context, target, extent.width, extent.height);
		if (!pass.IsActive())
			return;
		cs::render::annotation::ScopedEvent annotation("WaterEffects::Debug");
		const float clear[4]{ 0, 0, 0, 1 };
		a_context->ClearRenderTargetView(target, clear);
		cs::render::BindSharedData(a_context, cs::engine::ShaderStage::kPixel);
		auto* texture = _causticsSrv.get();
		auto* sampler = _causticsSampler.get();
		a_context->PSSetShaderResources(cs::render::kWaterCausticsSlot.first, 1, &texture);
		a_context->PSSetSamplers(cs::render::kWaterCausticsSamplerSlot.first, 1, &sampler);
		pass.Draw(_debugPS[mode == DebugVisualization::kSubmersion ? 1 : 0].get());
		_debugFrameReady = true;
		cs::render::InvalidateFullscreenDebugData();
		_debugFrames.fetch_add(1, std::memory_order_relaxed);
	}

	void WaterEffects::SetValidationDetail(std::string a_detail)
	{
		const std::lock_guard lock(_validationMutex);
		_validationDetail = std::move(a_detail);
	}

	std::string WaterEffects::GetValidationDetail() const
	{
		const std::lock_guard lock(_validationMutex);
		return _validationDetail;
	}

	bool WaterEffects::ValidateInjectionPrerequisites(std::string& a_error)
	{
		if (!_renderCallbacksReady.load(std::memory_order_acquire)) {
			a_error = "the deferred binding scopes did not install";
			return false;
		}
		if (!_resourcesReady.load(std::memory_order_acquire)) {
			const auto detail = GetValidationDetail();
			a_error = detail.empty() ?
			              "the caustics texture is unavailable" :
			              "the caustics texture is unavailable: " + detail;
			return false;
		}
		return RequireSharedData(a_error, "b5 carries no water grid");
	}

	bool WaterEffects::CanBind() const noexcept
	{
		return _injectionsOperational.load(std::memory_order_acquire) && IsEnabled() && _resourcesReady.load(std::memory_order_acquire) && _causticsSrv && _causticsSampler;
	}

	bool WaterEffects::ReloadShaders(std::string& a_error)
	{
		_waveShadersDirty.store(true, std::memory_order_release);
		_tessShadersDirty.store(true, std::memory_order_release);
		_waveInitFailed = false;
		if (!_settings.dynamicWaves && !_settings.waterFlow && !_settings.oceanDisplacement && !_settings.waterFoam)
			return true;
		if (!CompileWaveShaders()) {
			a_error = "WaterWaveCS.hlsl compile failed";
			return false;
		}
		return true;
	}

	bool WaterEffects::CompileWaveShaders()
	{
		auto initCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kWaveCsPath, {}, "CS_InitSpectrum");
		auto updateCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kWaveCsPath, {}, "CS_UpdateSpectrum");
		auto ifftHCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kWaveCsPath, {}, "CS_IFFT_Horizontal");
		auto ifftVCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kWaveCsPath, {}, "CS_IFFT_Vertical");
		auto assembleCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kWaveCsPath, {}, "CS_Assemble");
		auto foamCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kWaveCsPath, {}, "CS_UpdateFoam");
		if (!initCS || !updateCS || !ifftHCS || !ifftVCS || !assembleCS || !foamCS)
			return false;

		cs::render::annotation::SetName(initCS.get(), "WaterEffects/WaveInit.CS");
		cs::render::annotation::SetName(updateCS.get(), "WaterEffects/WaveUpdate.CS");
		cs::render::annotation::SetName(ifftHCS.get(), "WaterEffects/WaveIfftH.CS");
		cs::render::annotation::SetName(ifftVCS.get(), "WaterEffects/WaveIfftV.CS");
		cs::render::annotation::SetName(assembleCS.get(), "WaterEffects/WaveAssemble.CS");
		cs::render::annotation::SetName(foamCS.get(), "WaterEffects/WaveFoam.CS");

		_waveInitCS = std::move(initCS);
		_waveUpdateCS = std::move(updateCS);
		_waveIfftHCS = std::move(ifftHCS);
		_waveIfftVCS = std::move(ifftVCS);
		_waveAssembleCS = std::move(assembleCS);
		_waveFoamCS = std::move(foamCS);
		_waveShadersDirty.store(false, std::memory_order_release);
		_waveSpectrumDirty = true;
		_waveFoamNeedsClear = true;
		return true;
	}

	bool WaterEffects::EnsureWaveResources(ID3D11Device* a_device)
	{
		if (!a_device || _waveInitFailed)
			return false;

		if (_waveShadersDirty.load(std::memory_order_acquire)) {
			if (!CompileWaveShaders()) {
				L->error("WaterEffects: failed to compile WaterWaveCS.hlsl; dynamic waves disabled.");
				_waveInitFailed = true;
				_waveResourcesReady.store(false, std::memory_order_release);
				return false;
			}
		}

		if (_waveResourcesReady.load(std::memory_order_acquire))
			return true;

		auto makeArray = [a_device](WaveTextureArray& a_out, DXGI_FORMAT a_format, bool a_generateMips, const char* a_name) -> bool {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = kWaveResolution;
			desc.Height = kWaveResolution;
			desc.MipLevels = a_generateMips ? 0u : 1u;
			desc.ArraySize = kWaveCascades;
			desc.Format = a_format;
			desc.SampleDesc.Count = 1u;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS |
			                 (a_generateMips ? D3D11_BIND_RENDER_TARGET : 0u);
			desc.MiscFlags = a_generateMips ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0u;

			if (FAILED(a_device->CreateTexture2D(&desc, nullptr, a_out.texture.put())))
				return false;

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = desc.Format;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			srvDesc.Texture2DArray.MostDetailedMip = 0u;
			srvDesc.Texture2DArray.MipLevels = a_generateMips ? static_cast<UINT>(-1) : 1u;
			srvDesc.Texture2DArray.FirstArraySlice = 0u;
			srvDesc.Texture2DArray.ArraySize = kWaveCascades;
			if (FAILED(a_device->CreateShaderResourceView(a_out.texture.get(), &srvDesc, a_out.srv.put())))
				return false;

			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = desc.Format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
			uavDesc.Texture2DArray.MipSlice = 0u;
			uavDesc.Texture2DArray.FirstArraySlice = 0u;
			uavDesc.Texture2DArray.ArraySize = kWaveCascades;
			if (FAILED(a_device->CreateUnorderedAccessView(a_out.texture.get(), &uavDesc, a_out.uav.put())))
				return false;

			cs::render::annotation::SetName(a_out.texture.get(), a_name);
			return true;
		};

		D3D11_BUFFER_DESC cbDesc{};
		cbDesc.ByteWidth = sizeof(WaterWaveCBData);
		cbDesc.Usage = D3D11_USAGE_DYNAMIC;
		cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

		const bool ok = SUCCEEDED(a_device->CreateBuffer(&cbDesc, nullptr, _waveCB.put())) &&
		                makeArray(_waveH0, DXGI_FORMAT_R16G16B16A16_FLOAT, false, "WaterEffects/WaveH0") &&
		                makeArray(_waveSpecA, DXGI_FORMAT_R16G16B16A16_FLOAT, false, "WaterEffects/WaveSpecA") &&
		                makeArray(_waveSpecB, DXGI_FORMAT_R16G16B16A16_FLOAT, false, "WaterEffects/WaveSpecB") &&
		                makeArray(_wavePingA, DXGI_FORMAT_R16G16B16A16_FLOAT, false, "WaterEffects/WavePingA") &&
		                makeArray(_wavePingB, DXGI_FORMAT_R16G16B16A16_FLOAT, false, "WaterEffects/WavePingB") &&
		                makeArray(_waveDisplacement, DXGI_FORMAT_R16G16B16A16_FLOAT, true, "WaterEffects/WaveDisplacement") &&
		                makeArray(_waveDerivatives, DXGI_FORMAT_R16G16B16A16_FLOAT, true, "WaterEffects/WaveDerivatives") &&
		                makeArray(_waveFoam[0], DXGI_FORMAT_R16G16_FLOAT, true, "WaterEffects/WaveFoamA") &&
		                makeArray(_waveFoam[1], DXGI_FORMAT_R16G16_FLOAT, true, "WaterEffects/WaveFoamB");
		if (!ok) {
			L->error("WaterEffects: failed to allocate GPU FFT wave textures.");
			_waveInitFailed = true;
			_waveResourcesReady.store(false, std::memory_order_release);
			return false;
		}
		cs::render::annotation::SetName(_waveCB.get(), "WaterEffects/WaveCB");
		_waveSpectrumDirty = true;
		_waveFoamNeedsClear = true;
		_waveFoamIndex = 0u;
		_waveResourcesReady.store(true, std::memory_order_release);
		L->info("WaterEffects: 3-cascade {}x{} GPU FFT wave & foam resources ready.", kWaveResolution, kWaveResolution);
		EnsureSurfaceAssetResources(a_device);
		EnsureFoamTileResource(a_device);
		return true;
	}

	bool WaterEffects::EnsureSurfaceAssetResources(ID3D11Device* a_device)
	{
		if (_surfaceAssetsReady.load(std::memory_order_acquire))
			return true;
		if (!a_device || _surfaceAssetsAttempted)
			return false;
		_surfaceAssetsAttempted = true;

		auto loadDds = [a_device](const wchar_t* a_path, const char* a_label,
						   winrt::com_ptr<ID3D11ShaderResourceView>& a_outSrv) -> bool {
			DirectX::ScratchImage img;
			DirectX::TexMetadata meta{};
			if (FAILED(DirectX::LoadFromDDSFile(a_path, DirectX::DDS_FLAGS_NONE, &meta, img)))
				return false;
			if (FAILED(DirectX::CreateShaderResourceView(a_device, img.GetImages(), img.GetImageCount(), meta, a_outSrv.put())))
				return false;
			cs::render::annotation::SetName(a_outSrv.get(), a_label);
			return true;
		};

		const bool ok = loadDds(kAssetDetailNormalsPath, "WaterEffects/DetailNormals.SRV", _detailNormalsSrv) &&
		                loadDds(kAssetVoronoiLutPath, "WaterEffects/VoronoiLut.SRV", _voronoiLutSrv) &&
		                loadDds(kAssetSeaCurrentPath, "WaterEffects/SeaCurrentNoise.SRV", _seaCurrentNoiseSrv) &&
		                loadDds(kAssetWindNoisePath, "WaterEffects/WindNoise.SRV", _windNoiseSrv);
		if (!ok) {
			_detailNormalsSrv = nullptr;
			_voronoiLutSrv = nullptr;
			_seaCurrentNoiseSrv = nullptr;
			_windNoiseSrv = nullptr;
			L->warn("WaterEffects: optional EasyWaterscape surface assets missing under Data\\Shaders\\FO4\\WaterEffects\\Assets; running pure FFT fallback.");
			return false;
		}
		_surfaceAssetsReady.store(true, std::memory_order_release);
		L->info("WaterEffects: loaded EasyWaterscape W2.5 surface assets (DetailNormals, VoronoiLut, SeaCurrentNoise, WindNoise).");
		return true;
	}

	bool WaterEffects::EnsureFoamTileResource(ID3D11Device* a_device)
	{
		if (_foamTileReady.load(std::memory_order_acquire))
			return true;
		if (!a_device || _foamTileAttempted)
			return false;
		_foamTileAttempted = true;

		DirectX::ScratchImage img;
		DirectX::TexMetadata meta{};
		if (FAILED(DirectX::LoadFromDDSFile(kAssetFoamTilePath, DirectX::DDS_FLAGS_NONE, &meta, img)) ||
			FAILED(DirectX::CreateShaderResourceView(a_device, img.GetImages(), img.GetImageCount(), meta, _foamTileSrv.put()))) {
			_foamTileSrv = nullptr;
			L->warn("WaterEffects: optional EasyWaterscape foam tile missing under Data\\Shaders\\FO4\\WaterEffects\\Assets\\WaterFoamTile.dds; using procedural fallback.");
			return false;
		}
		cs::render::annotation::SetName(_foamTileSrv.get(), "WaterEffects/FoamTile.SRV");
		_foamTileReady.store(true, std::memory_order_release);
		L->info("WaterEffects: loaded EasyWaterscape W3.1 foam tile (WaterFoamTile.dds).");
		return true;
	}

	void WaterEffects::UpdateWaves(ID3D11DeviceContext* a_context)
	{
		if (!a_context || !EnsureWaveResources(GetDevice()))
			return;

		const std::uint32_t frameNum = cs::engine::GetFrameCount();
		if (frameNum != _lastWaveFrame) {
			_lastWaveFrame = frameNum;
			const auto* timer = RE::BSTimer::GetSingleton();
			const float dt = timer ? std::clamp(timer->delta, 0.0f, 0.1f) : 0.0f;
			_lastWaveDt = dt;
			_waveTimeSec += static_cast<double>(dt);
		} else {
			_lastWaveDt = 0.0f;
		}

		const auto dyn = cs::weather::CurrentDynamicState();
		const float rawWind = std::hypot(dyn.windVelX, dyn.windVelY);
		// WeatherCore attenuates 10 m land wind by 1/7 power law (~2.05x below cloud base: clear ~2-3 m/s,
		// storm ~7.5-9.5 m/s). Map to open-ocean marine wind speed (Beaufort 4-5 clear rolling swells 7.5 m/s ->
		// Beaufort 7-8 Atlantic storm seas 15-18.5 m/s) matching EasyWaterscape GentleSea -> StormySea wave heights.
		const float windSpeed = std::clamp(7.5f + std::max(rawWind - 3.0f, 0.0f) * 1.45f, 7.5f, 18.5f);
		const float windDirX = rawWind > 1e-3f ? (dyn.windVelX / rawWind) : 0.8660254f;
		const float windDirY = rawWind > 1e-3f ? (dyn.windVelY / rawWind) : 0.5f;

		const float windDot = windDirX * _lastWaveWindDirX + windDirY * _lastWaveWindDirY;
		if (_waveSpectrumDirty || std::abs(windSpeed - _lastWaveWindSpeed) > 0.35f || windDot < 0.9985f) {
			_waveSpectrumDirty = true;
			_lastWaveWindSpeed = windSpeed;
			_lastWaveWindDirX = windDirX;
			_lastWaveWindDirY = windDirY;
		}

		// Metric-converted EasyWaterscape preset curve (Presets/GentleSea..LargeSwells..StormySea):
		//   Choppiness*0.05 = 2.00 (clear sculptural swells) -> 2.18 (storm sharp cycloidal crests, J_min > 0),
		//   NormalStrength  = 0.90 -> 0.98 (crisp sculpted wave slopes matching UE 5.7 LargeSwells=1.0 & StormySea=0.75).
		const float windT = std::clamp((windSpeed - 7.5f) / 8.5f, 0.0f, 1.0f);
		const float chop = std::lerp(2.00f, 2.18f, windT);
		const float normalStrength = std::lerp(0.90f, 0.98f, windT);
		WaterWaveCBData cbData{};
		cbData.windAndTime[0] = windSpeed;
		cbData.windAndTime[1] = windDirX;
		cbData.windAndTime[2] = windDirY;
		cbData.windAndTime[3] = static_cast<float>(std::fmod(_waveTimeSec, 10000.0));
		// Mutually coprime domain lengths (meters):
		//   C0 = 67 m primary swell backbone (matches EasyWaterscape StormySea 60 m / LargeSwells 80 m PatchSize)
		//   C1 = 19 m secondary mid-waves (matches Showcase/RoughSea 15-20 m TilingScale)
		//   C2 = 4.7 m close-range directional wind chop (1.84 cm texels)
		cbData.domainLengthsAndChop[0] = 67.0f;
		cbData.domainLengthsAndChop[1] = 19.0f;
		cbData.domainLengthsAndChop[2] = 4.7f;
		cbData.domainLengthsAndChop[3] = chop;
		cbData.cascadeKMinAndDepth[0] = 0.0001f;
		cbData.cascadeKMinAndDepth[1] = 0.38f;
		cbData.cascadeKMinAndDepth[2] = 2.00f;
		cbData.cascadeKMinAndDepth[3] = 28.0f;
		cbData.cascadeKMaxAndNormalStrength[0] = 0.44f;
		cbData.cascadeKMaxAndNormalStrength[1] = 2.35f;
		cbData.cascadeKMaxAndNormalStrength[2] = 42.0f;
		cbData.cascadeKMaxAndNormalStrength[3] = normalStrength;
		// EasyWaterscape Presets (GentleSea=0.95 -> LargeSwells/StormySea=0.97): persistent whitecap + slower underwater bubble decay.
		cbData.foamParams[0] = _lastWaveDt;
		cbData.foamParams[1] = windT;
		cbData.foamParams[2] = std::lerp(0.952f, 0.976f, windT);
		cbData.foamParams[3] = std::lerp(0.974f, 0.988f, windT);

		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(a_context->Map(_waveCB.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)))
			return;
		std::memcpy(mapped.pData, &cbData, sizeof(cbData));
		a_context->Unmap(_waveCB.get(), 0u);

		cs::render::annotation::ScopedEvent annotation("WaterEffects::FFT_Waves");

		ID3D11Buffer* cb = _waveCB.get();
		ID3D11ShaderResourceView* nullSrvs[2]{ nullptr, nullptr };
		ID3D11UnorderedAccessView* nullUavs[2]{ nullptr, nullptr };

		// Unbind wave & foam SRVs from pixel stage before writing their UAVs.
		cs::engine::BindFrameShaderResources(a_context, cs::engine::ShaderStage::kPixel, cs::render::kWaterWaveSlot.first, 2, nullSrvs);
		cs::engine::BindFrameShaderResources(a_context, cs::engine::ShaderStage::kPixel, cs::render::kWaterFoamSlot.first, 1, nullSrvs);
		a_context->CSSetConstantBuffers(0u, 1u, &cb);

		if (_waveSpectrumDirty) {
			ID3D11UnorderedAccessView* initUav[1]{ _waveH0.uav.get() };
			a_context->CSSetShader(_waveInitCS.get(), nullptr, 0u);
			a_context->CSSetUnorderedAccessViews(0u, 1u, initUav, nullptr);
			a_context->Dispatch(kWaveResolution / 8u, kWaveResolution / 8u, kWaveCascades);
			a_context->CSSetUnorderedAccessViews(0u, 2u, nullUavs, nullptr);
			_waveSpectrumDirty = false;
		}

		// 1. Time-evolve complex Fourier spectra (8 real fields packed into 2 RGBA16F arrays).
		{
			ID3D11ShaderResourceView* srvs[2]{ _waveH0.srv.get(), nullptr };
			ID3D11UnorderedAccessView* uavs[2]{ _waveSpecA.uav.get(), _waveSpecB.uav.get() };
			a_context->CSSetShader(_waveUpdateCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 2u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 2u, uavs, nullptr);
			a_context->Dispatch(kWaveResolution / 8u, kWaveResolution / 8u, kWaveCascades);
			a_context->CSSetUnorderedAccessViews(0u, 2u, nullUavs, nullptr);
			a_context->CSSetShaderResources(0u, 2u, nullSrvs);
		}

		// 2. Horizontal 128-point radix-2 IFFT in groupshared memory.
		{
			ID3D11ShaderResourceView* srvs[2]{ _waveSpecA.srv.get(), _waveSpecB.srv.get() };
			ID3D11UnorderedAccessView* uavs[2]{ _wavePingA.uav.get(), _wavePingB.uav.get() };
			a_context->CSSetShader(_waveIfftHCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 2u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 2u, uavs, nullptr);
			a_context->Dispatch(1u, kWaveResolution, kWaveCascades);
			a_context->CSSetUnorderedAccessViews(0u, 2u, nullUavs, nullptr);
			a_context->CSSetShaderResources(0u, 2u, nullSrvs);
		}

		// 3. Vertical 128-point radix-2 IFFT -> spatial fields in SpecA/SpecB.
		{
			ID3D11ShaderResourceView* srvs[2]{ _wavePingA.srv.get(), _wavePingB.srv.get() };
			ID3D11UnorderedAccessView* uavs[2]{ _waveSpecA.uav.get(), _waveSpecB.uav.get() };
			a_context->CSSetShader(_waveIfftVCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 2u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 2u, uavs, nullptr);
			a_context->Dispatch(kWaveResolution, 1u, kWaveCascades);
			a_context->CSSetUnorderedAccessViews(0u, 2u, nullUavs, nullptr);
			a_context->CSSetShaderResources(0u, 2u, nullSrvs);
		}

		// 4. Assemble Displacement (Dx, Dy, Dz, J) and Derivatives (slopeX, slopeY, divH, J) + mipmaps.
		{
			ID3D11ShaderResourceView* srvs[2]{ _waveSpecA.srv.get(), _waveSpecB.srv.get() };
			ID3D11UnorderedAccessView* uavs[2]{ _waveDisplacement.uav.get(), _waveDerivatives.uav.get() };
			a_context->CSSetShader(_waveAssembleCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 2u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 2u, uavs, nullptr);
			a_context->Dispatch(kWaveResolution / 8u, kWaveResolution / 8u, kWaveCascades);
			a_context->CSSetUnorderedAccessViews(0u, 2u, nullUavs, nullptr);
			a_context->CSSetShaderResources(0u, 2u, nullSrvs);
		}

		// 5. Stage W3.1: Persistent 3-cascade whitecap & bubble foam accumulation (Ping-Pong FoamA <-> FoamB).
		if (_settings.waterFoam && _waveFoamCS) {
			if (_waveFoamNeedsClear) {
				const float zero[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
				a_context->ClearUnorderedAccessViewFloat(_waveFoam[0].uav.get(), zero);
				a_context->ClearUnorderedAccessViewFloat(_waveFoam[1].uav.get(), zero);
				_waveFoamNeedsClear = false;
			}
			const std::uint32_t prevIdx = _waveFoamIndex;
			const std::uint32_t curIdx = 1u - prevIdx;
			ID3D11ShaderResourceView* srvs[2]{ _waveDisplacement.srv.get(), _waveFoam[prevIdx].srv.get() };
			ID3D11UnorderedAccessView* foamUav[1]{ _waveFoam[curIdx].uav.get() };
			ID3D11UnorderedAccessView* nullFoamUav[1]{ nullptr };
			a_context->CSSetShader(_waveFoamCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 2u, srvs);
			a_context->CSSetUnorderedAccessViews(2u, 1u, foamUav, nullptr);
			a_context->Dispatch(kWaveResolution / 8u, kWaveResolution / 8u, kWaveCascades);
			a_context->CSSetUnorderedAccessViews(2u, 1u, nullFoamUav, nullptr);
			a_context->CSSetShaderResources(0u, 2u, nullSrvs);
			_waveFoamIndex = curIdx;
		} else {
			_waveFoamNeedsClear = true;
		}

		ID3D11Buffer* nullCb = nullptr;
		a_context->CSSetConstantBuffers(0u, 1u, &nullCb);
		a_context->CSSetShader(nullptr, nullptr, 0u);

		// Hardware mipmaps give alias-free linear slope & foam pre-filtering at all distances & grazing angles.
		a_context->GenerateMips(_waveDisplacement.srv.get());
		a_context->GenerateMips(_waveDerivatives.srv.get());
		if (_settings.waterFoam && _waveFoam[_waveFoamIndex].srv) {
			a_context->GenerateMips(_waveFoam[_waveFoamIndex].srv.get());
		}
	}

	void WaterEffects::Prepass()
	{
		if (auto* context = GetImmediateContext()) {
			auto* srv = CanBind() ? _causticsSrv.get() : nullptr;
			cs::engine::BindFrameShaderResources(context, cs::engine::ShaderStage::kPixel, cs::render::kWaterCausticsSlot.first, 1, &srv);

			const bool needWaves = CanBind() && (_settings.dynamicWaves || _settings.waterFlow || _settings.oceanDisplacement || _settings.waterFoam);
			if (needWaves) {
				UpdateWaves(context);
			}
			const bool wavesLive = needWaves && _waveResourcesReady.load(std::memory_order_acquire);
			ID3D11ShaderResourceView* waveSrvs[2]{
				wavesLive ? _waveDisplacement.srv.get() : nullptr,
				wavesLive ? _waveDerivatives.srv.get() : nullptr
			};
			cs::engine::BindFrameShaderResources(context, cs::engine::ShaderStage::kPixel, cs::render::kWaterWaveSlot.first, 2, waveSrvs);

			const bool assetsLive = wavesLive && _surfaceAssetsReady.load(std::memory_order_acquire);
			ID3D11ShaderResourceView* assetSrvs[4]{
				assetsLive ? _detailNormalsSrv.get() : nullptr,
				assetsLive ? _voronoiLutSrv.get() : nullptr,
				assetsLive ? _seaCurrentNoiseSrv.get() : nullptr,
				assetsLive ? _windNoiseSrv.get() : nullptr
			};
			cs::engine::BindFrameShaderResources(context, cs::engine::ShaderStage::kPixel, cs::render::kWaterSurfaceAssetsSlot.first, 4, assetSrvs);

			const bool foamLive = wavesLive && _settings.waterFoam && _waveFoam[_waveFoamIndex].srv;
			ID3D11ShaderResourceView* foamSrvs[2]{
				foamLive ? _waveFoam[_waveFoamIndex].srv.get() : nullptr,
				(foamLive && _foamTileReady.load(std::memory_order_acquire)) ? _foamTileSrv.get() : nullptr
			};
			cs::engine::BindFrameShaderResources(context, cs::engine::ShaderStage::kPixel, cs::render::kWaterFoamSlot.first, 2, foamSrvs);
		}
	}

	void WaterEffects::BindCaustics(ID3D11DeviceContext* a_context)
	{
		if (!a_context || !CanBind())
			return;
		ID3D11SamplerState* sampler = _causticsSampler.get();
		cs::engine::BindInjectionSamplers(a_context, cs::render::kWaterCausticsSamplerSlot.first, 1, &sampler);
		_binds.fetch_add(1, std::memory_order_relaxed);
	}

	void WaterEffects::BindWaterTessellation(ID3D11DeviceContext* a_context)
	{
		if (!a_context || !CanBind() || !_settings.oceanDisplacement ||
			!_waveResourcesReady.load(std::memory_order_acquire) || !_waveDisplacement.srv) {
			return;
		}

		if (_tessShadersDirty.exchange(false, std::memory_order_acq_rel)) {
			_tessellationCache.clear();
		}

		std::uint32_t vertexId = 0;
		const auto* vertexDefines = cs::engine::GetActiveShaderInjectionVertexDefines(
			cs::engine::ShaderInjectionTarget::kBsWater, &vertexId);
		if (!vertexDefines)
			return;

		// Skip far LOD meshes, fog overlay, interior pools, and vertex-alpha shallow puddles.
		if (vertexDefines->contains("LOD") || vertexDefines->contains("FOG") ||
			vertexDefines->contains("INTERIOR") || vertexDefines->contains("VERTEX_ALPHA_DEPTH")) {
			return;
		}

		auto& entry = _tessellationCache[vertexId];
		if (!entry.hull && !entry.failed) {
			auto* device = GetDevice();
			if (!device)
				return;

			auto buildStageDefines = [&](const char* a_stageMacro, const char* a_bsWaterMacro) {
				cs::util::ShaderDefines defs;
				defs.reserve(vertexDefines->size() + 2);
				for (const auto& [name, value] : *vertexDefines) {
					if (name == "VSHADER" || name == "BSWATER_VERTEX_SHADER")
						continue;
					defs.emplace_back(name.c_str(), value.c_str());
				}
				defs.emplace_back(a_stageMacro, "1");
				defs.emplace_back(a_bsWaterMacro, "1");
				return defs;
			};

			std::string hsError;
			std::string dsError;
			const auto hsDefs = buildStageDefines("HSHADER", "BSWATER_HULL_SHADER");
			const auto dsDefs = buildStageDefines("DSHADER", "BSWATER_DOMAIN_SHADER");
			const auto hsBlob = cs::util::CompileShaderToBlob(kWaterShaderPath, hsDefs, "hs_5_0", "HS_Main", &hsError);
			const auto dsBlob = cs::util::CompileShaderToBlob(kWaterShaderPath, dsDefs, "ds_5_0", "DS_Main", &dsError);
			if (!hsBlob || !dsBlob) {
				L->warn(
					"WaterEffects: HS/DS tessellation compile failed for Water VS 0x{:08X}: HS='{}' DS='{}'",
					vertexId, hsError, dsError);
				entry.failed = true;
				return;
			}

			cs::engine::ScopedNativeShaderObservationBypass bypassObservation;
			const HRESULT hsHr = device->CreateHullShader(
				hsBlob->GetBufferPointer(), hsBlob->GetBufferSize(), nullptr, entry.hull.put());
			const HRESULT dsHr = device->CreateDomainShader(
				dsBlob->GetBufferPointer(), dsBlob->GetBufferSize(), nullptr, entry.domain.put());
			if (FAILED(hsHr) || FAILED(dsHr) || !entry.hull || !entry.domain) {
				L->warn(
					"WaterEffects: CreateHullShader/CreateDomainShader failed for Water VS 0x{:08X} (hr={:#x}/{:#x})",
					vertexId, static_cast<unsigned>(hsHr), static_cast<unsigned>(dsHr));
				entry.hull = nullptr;
				entry.domain = nullptr;
				entry.failed = true;
				return;
			}

			cs::render::annotation::SetName(entry.hull.get(), std::format("WaterEffects/Tess_{:08X}.HS", vertexId));
			cs::render::annotation::SetName(entry.domain.get(), std::format("WaterEffects/Tess_{:08X}.DS", vertexId));
			L->info("WaterEffects: compiled hardware tessellation HS/DS for Water VS 0x{:08X}.", vertexId);
		}

		if (entry.failed || !entry.hull || !entry.domain)
			return;

		if (!cs::engine::BindInjectionTessellation(
				a_context,
				entry.hull.get(),
				entry.domain.get(),
				D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST)) {
			return;
		}

		// Forward engine PerFrame (b12) from VS and CS substrate CBs (b4..b7) from PS to HS & DS.
		ID3D11Buffer* vsPerFrame = nullptr;
		a_context->VSGetConstantBuffers(12u, 1u, &vsPerFrame);
		a_context->HSSetConstantBuffers(12u, 1u, &vsPerFrame);
		a_context->DSSetConstantBuffers(12u, 1u, &vsPerFrame);
		if (vsPerFrame)
			vsPerFrame->Release();

		ID3D11Buffer* sharedCbs[4]{};
		a_context->PSGetConstantBuffers(4u, 4u, sharedCbs);
		a_context->HSSetConstantBuffers(4u, 4u, sharedCbs);
		a_context->DSSetConstantBuffers(4u, 4u, sharedCbs);
		for (auto* cb : sharedCbs) {
			if (cb)
				cb->Release();
		}

		ID3D11ShaderResourceView* depthSrv = cs::render::GetCanonicalSceneDepthSRV();
		ID3D11ShaderResourceView* dispSrv = _waveDisplacement.srv.get();
		ID3D11ShaderResourceView* voronoiSrv = _surfaceAssetsReady.load(std::memory_order_acquire) ? _voronoiLutSrv.get() : nullptr;
		ID3D11SamplerState* wrapSampler = _causticsSampler.get();
		a_context->DSSetShaderResources(cs::render::kCanonicalDepthSlot, 1u, &depthSrv);
		a_context->DSSetShaderResources(cs::render::kWaterWaveSlot.first, 1u, &dispSrv);
		a_context->DSSetShaderResources(cs::render::kWaterSurfaceAssetsSlot.first + 1u, 1u, &voronoiSrv);
		a_context->DSSetSamplers(0u, 1u, &wrapSampler);
	}

	void WaterEffects::WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4)
	{
		a_fo4.EnabledWaterEffects = _injectionsOperational.load(std::memory_order_acquire) ? 1u : 0u;
		a_fo4.WaterNormalMipBias = a_fo4.EnabledWaterEffects ? _settings.normalMipBias : 0.0f;
		std::uint32_t flags = 0u;
		if (a_fo4.EnabledWaterEffects && _settings.physicalWater) {
			flags |= we::kFlagPhysicalWater;
		}
		if (a_fo4.EnabledWaterEffects && _settings.dynamicWaves && _waveResourcesReady.load(std::memory_order_acquire)) {
			flags |= we::kFlagDynamicWaves;
		}
		if (a_fo4.EnabledWaterEffects && _settings.waterFlow && _waveResourcesReady.load(std::memory_order_acquire)) {
			flags |= we::kFlagWaterFlow;
		}
		if (a_fo4.EnabledWaterEffects && _settings.oceanDisplacement && _waveResourcesReady.load(std::memory_order_acquire)) {
			flags |= we::kFlagOceanDisplacement;
		}
		if (a_fo4.EnabledWaterEffects && _surfaceAssetsReady.load(std::memory_order_acquire)) {
			flags |= we::kFlagSurfaceAssetsReady;
		}
		if (a_fo4.EnabledWaterEffects && _settings.waterFoam && _waveResourcesReady.load(std::memory_order_acquire)) {
			flags |= we::kFlagWaterFoam;
		}
		if (a_fo4.EnabledWaterEffects && _foamTileReady.load(std::memory_order_acquire)) {
			flags |= we::kFlagFoamTileReady;
		}
		a_fo4.WaterEffectsFlags = flags;
	}

	FullscreenDebugData WaterEffects::GetFullscreenDebugData() const noexcept
	{
		auto* texture = cs::render::GetFullscreenDebugTargetSRV();
		if (!CanBind() || !_debugFrameReady || !texture)
			return {};
		return { .owner = FullscreenDebugOwner::WaterEffects,
			.mode = static_cast<std::uint32_t>(_debugVisualization.load(std::memory_order_acquire)),
			.texture = texture };
	}

	void WaterEffects::CollectTelemetry(cs::telemetry::Sink& a_sink) const
	{
		const auto water = cs::engine::GetWaterDataStatus();
		const auto lightSnapshot = cs::engine::GetShaderInjectionTargetSnapshot(
			cs::engine::ShaderInjectionTarget::kBsdfLight);
		auto detail = GetInjectionValidationError();
		if (detail.empty())
			detail = GetValidationDetail();
		a_sink
			.Field("has_water", water.cameraCellHeight != cs::engine::kNoWaterHeight)
			.Field(
				"water_height",
				static_cast<double>(water.cameraCellHeight))
			.Field("water_cells", static_cast<std::int64_t>(water.waterCells))
			.Field(
				"debug_mode",
				DebugVisualizationName(
					_debugVisualization.load(std::memory_order_relaxed)))
			.Field(
				"registrations_ready",
				_registrationsReady.load(std::memory_order_relaxed))
			.Field(
				"render_callbacks_ready",
				_renderCallbacksReady.load(std::memory_order_relaxed))
			.Field("resources_ready", _resourcesReady.load(std::memory_order_relaxed))
			.Field("debug_resources_ready", _debugResourcesReady.load(std::memory_order_relaxed))
			.Field("shared_data_ready", cs::render::IsSharedDataReady())
			.Field(
				"injection_operational",
				_injectionsOperational.load(std::memory_order_relaxed))
			.Field("injection_published", lightSnapshot.published)
			.Field(
				"injection_publication_error",
				lightSnapshot.publicationError.empty() ?
					"none" :
					lightSnapshot.publicationError)
			.Field(
				"caustics_binds",
				static_cast<std::int64_t>(_binds.load(std::memory_order_relaxed)))
			.Field("debug_frames", static_cast<std::int64_t>(_debugFrames.load(std::memory_order_relaxed)))
			.Field(
				"debug_depth_missing",
				static_cast<std::int64_t>(
					_debugDepthMissing.load(std::memory_order_relaxed)))
			.Field(
				"validation_detail",
				detail.empty() ? "operational" : detail);
	}

	namespace
	{
		struct AutoRegister
		{
			AutoRegister()
			{
				cs::FeatureManager::Get().Register(WaterEffects::GetSingleton());
			}
		};
		static AutoRegister _autoRegister;
	}
}
