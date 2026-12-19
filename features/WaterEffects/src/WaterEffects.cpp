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

#include <RE/B/BSEffectShaderProperty.h>
#include <RE/B/BSFadeNode.h>
#include <RE/B/BSGeometry.h>
#include <RE/B/BSTimer.h>
#include <RE/E/EXTERIOR_DATA.h>
#include <RE/G/GridCellArray.h>
#include <RE/T/TES.h>
#include <RE/T/TESObjectCELL.h>
#include <RE/T/TESObjectLAND.h>
#include <RE/T/TESWaterForm.h>
#include <RE/T/TESWorldSpace.h>
#include <toml++/toml.hpp>

#include "Log.h"
#include "LogThrottle.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "Render/Annotation.h"
#include "Render/CanonicalDepth.h"
#include "Render/EffectRenderPasses.h"
#include "Render/Engine.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/FrameState.h"
#include "Render/FullscreenPass.h"
#include "Render/RenderExtents.h"
#include "Render/RenderHooks.h"
#include "Render/ShaderInjection.h"
#include "Render/SharedData.h"
#include "Render/SkyReflectionCube.h"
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
		constexpr const wchar_t* kHydroCsPath =
			L"Data\\Shaders\\FO4\\WaterEffects\\WaterHydroCS.hlsl";
		constexpr const wchar_t* kWaterShaderPath =
			L"Data\\Shaders\\Water.hlsl";
		constexpr UINT kHydroResolution = 256u;
		constexpr float kUnitsToMeters = 1.0f / 70.0f;

		struct alignas(16) WaterHydroCBData
		{
			std::uint32_t gridSize;
			std::uint32_t jfaStep;
			float texelMeters;
			float pad0;
		};

		float SampleLoadedLandWorldZ(const RE::TESObjectLAND::LoadedLandData& a_land, float a_u, float a_v) noexcept
		{
			const float gx = std::clamp(a_u, 0.0f, 1.0f) * 32.0f;
			const float gy = std::clamp(a_v, 0.0f, 1.0f) * 32.0f;
			const int ix0 = std::clamp(static_cast<int>(std::floor(gx)), 0, 32);
			const int iy0 = std::clamp(static_cast<int>(std::floor(gy)), 0, 32);
			const int ix1 = std::min(ix0 + 1, 32);
			const int iy1 = std::min(iy0 + 1, 32);
			const float fx = gx - static_cast<float>(ix0);
			const float fy = gy - static_cast<float>(iy0);

			auto vtxZ = [&](int a_ix, int a_iy) noexcept -> float {
				const int q = (a_ix >= 16 ? 1 : 0) + (a_iy >= 16 ? 2 : 0);
				const int lx = a_ix >= 16 ? (a_ix - 16) : a_ix;
				const int ly = a_iy >= 16 ? (a_iy - 16) : a_iy;
				return a_land.heights[q * 289 + ly * 17 + lx] + a_land.baseHeight;
			};

			const float z00 = vtxZ(ix0, iy0);
			const float z10 = vtxZ(ix1, iy0);
			const float z01 = vtxZ(ix0, iy1);
			const float z11 = vtxZ(ix1, iy1);
			return (z00 * (1.0f - fx) + z10 * fx) * (1.0f - fy) + (z01 * (1.0f - fx) + z11 * fx) * fy;
		}
		bool ContainsAsciiCaseInsensitive(std::string_view a_haystack, std::string_view a_needle) noexcept
		{
			if (a_needle.empty() || a_haystack.size() < a_needle.size())
				return false;
			auto toLower = [](char a_c) noexcept -> char {
				return (a_c >= 'A' && a_c <= 'Z') ? static_cast<char>(a_c + ('a' - 'A')) : a_c;
			};
			const std::size_t limit = a_haystack.size() - a_needle.size();
			for (std::size_t i = 0; i <= limit; ++i) {
				std::size_t j = 0;
				while (j < a_needle.size() && toLower(a_haystack[i + j]) == toLower(a_needle[j]))
					++j;
				if (j == a_needle.size())
					return true;
			}
			return false;
		}

		// Smooth 4-knot piecewise linear interpolation on Beaufort sea-state knots (0.00, 0.35, 0.66, 1.00).
		float InterpSeaState4(float a_sea, float a_v0, float a_v1, float a_v2, float a_v3) noexcept
		{
			const float s = std::clamp(a_sea, 0.0f, 1.0f);
			if (s <= 0.35f)
				return std::lerp(a_v0, a_v1, s / 0.35f);
			if (s <= 0.66f)
				return std::lerp(a_v1, a_v2, (s - 0.35f) / 0.31f);
			return std::lerp(a_v2, a_v3, (s - 0.66f) / 0.34f);
		}

		bool IsVanillaShoreWaveNodeName(std::string_view a_name) noexcept
		{
			if (a_name.empty())
				return false;
			// Base game (Fallout4.esm: 413 placements: WaterFXCoastWaveStr01, WaterFXCoastWaveCurve01, WaterFXFoamCircle01, WaterFXFoamStr01)
			// and Far Harbor (DLCCoast.esm: 755 placements: DLC03WaterFoam01/01B/02/03).
			// Strictly excludes waterfalls (FXWaterfall*), fountains (InsTerraceWater01), and cliff impact sprays (DLC03WaterSplash*).
			return ContainsAsciiCaseInsensitive(a_name, "WaterFXCoastWave") ||
			       ContainsAsciiCaseInsensitive(a_name, "WaterFXFoam") ||
			       ContainsAsciiCaseInsensitive(a_name, "DLC03WaterFoam");
		}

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
		constexpr const wchar_t* kAssetCnoidalLutPath =
			L"Data\\Shaders\\FO4\\WaterEffects\\Assets\\WaterCnoidalLut.dds";
		constexpr const wchar_t* kAssetCausticsEWPath =
			L"Data\\Shaders\\FO4\\WaterEffects\\Assets\\WaterCausticsEW.dds";
		constexpr UINT kWaveResolution = 512u;
		constexpr UINT kWaveCascades = 2u;
		constexpr UINT kSubPatchInstances = 4u;  // 2x2 exact binary barycentric sub-patch subdivision (58.5 m -> 29.25 m / 64 = 0.457 m)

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
		field(&Settings::shorelineWaves);
		field(&Settings::physicalCaustics);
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

		if (cs::engine::RegisterEffectRenderPassFilter(
				*this,
				[](const cs::engine::EffectRenderPassesCall& a_call) -> bool {
					return WaterEffects::GetSingleton()->ShouldSuppressVanillaShoreWave(a_call.property, a_call.geometry);
				},
				cs::engine::HookPriority::Default)) {
			L->info("WaterEffects: registered vanilla shoreline wave/foam suppression filter (active when ShorelineWaves or WaterFoam is enabled).");
		} else {
			L->warn("WaterEffects: failed to register vanilla shoreline wave/foam suppression filter.");
		}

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

	bool WaterEffects::ShouldSuppressVanillaShoreWave(
		const RE::BSEffectShaderProperty* a_property,
		const RE::BSGeometry* a_geometry) const noexcept
	{
		if (!CanBind() || (!_settings.shorelineWaves && !_settings.waterFoam))
			return false;

		auto matchNode = [this](const RE::NiAVObject* a_obj) noexcept -> bool {
			if (!a_obj)
				return false;
			const char* rawName = a_obj->name.c_str();
			if (!rawName || !*rawName)
				return false;
			if (!IsVanillaShoreWaveNodeName(rawName))
				return false;
			_vanillaShoreSuppressed.fetch_add(1u, std::memory_order_relaxed);
			if (!_loggedVanillaShoreSuppress.exchange(true, std::memory_order_relaxed)) {
				L->info("WaterEffects: suppressed vanilla shoreline wave/foam effect '{}' (unified into physical WaterEffects pipeline).", rawName);
			}
			return true;
		};

		if (a_property && matchNode(a_property->fadeNode))
			return true;

		const RE::NiAVObject* cur = a_geometry;
		for (int depth = 0; cur && depth < 6; ++depth) {
			if (matchNode(cur))
				return true;
			cur = cur->parent;
		}
		return false;
	}

	void WaterEffects::OnDataLoaded()
	{
		try {
			_hydroCache.InitializeAtDataLoaded();
		} catch (const std::exception& e) {
			L->warn("WaterEffects: WaterHydroCache initialization failed: {}", e.what());
		}
	}

	bool WaterEffects::ReloadShaders(std::string& a_error)
	{
		_waveShadersDirty.store(true, std::memory_order_release);
		_tessShadersDirty.store(true, std::memory_order_release);
		_hydroShadersDirty.store(true, std::memory_order_release);
		_hydroForceRebuild = true;
		_waveInitFailed = false;
		_hydroInitFailed = false;
		if (!_settings.dynamicWaves && !_settings.waterFlow && !_settings.oceanDisplacement && !_settings.waterFoam && !_settings.shorelineWaves)
			return true;
		if (!CompileWaveShaders()) {
			a_error = "WaterWaveCS.hlsl compile failed";
			return false;
		}
		if (!CompileHydroShaders()) {
			a_error = "WaterHydroCS.hlsl compile failed";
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
		                makeArray(_waveSpec, DXGI_FORMAT_R16G16B16A16_FLOAT, false, "WaterEffects/WaveSpec") &&
		                makeArray(_wavePing, DXGI_FORMAT_R16G16B16A16_FLOAT, false, "WaterEffects/WavePing") &&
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
		L->info("WaterEffects: {}-slice {}x{} full-spectrum GPU FFT wave & foam resources ready.", kWaveCascades, kWaveResolution, kWaveResolution);
		EnsureSurfaceAssetResources(a_device);
		EnsureW3AssetResources(a_device);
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

	bool WaterEffects::EnsureW3AssetResources(ID3D11Device* a_device)
	{
		if (!a_device || _w3AssetsAttempted)
			return _foamTileReady.load(std::memory_order_acquire) ||
			       _cnoidalLutReady.load(std::memory_order_acquire) ||
			       _causticsEWReady.load(std::memory_order_acquire);
		_w3AssetsAttempted = true;

		auto loadDds = [a_device](const wchar_t* a_path, const char* a_label,
						   winrt::com_ptr<ID3D11ShaderResourceView>& a_outSrv,
						   std::atomic_bool& a_flag) {
			DirectX::ScratchImage img;
			DirectX::TexMetadata meta{};
			if (FAILED(DirectX::LoadFromDDSFile(a_path, DirectX::DDS_FLAGS_NONE, &meta, img)) ||
				FAILED(DirectX::CreateShaderResourceView(a_device, img.GetImages(), img.GetImageCount(), meta, a_outSrv.put()))) {
				a_outSrv = nullptr;
				a_flag.store(false, std::memory_order_release);
				return;
			}
			cs::render::annotation::SetName(a_outSrv.get(), a_label);
			a_flag.store(true, std::memory_order_release);
		};

		loadDds(kAssetFoamTilePath, "WaterEffects/FoamTile.SRV", _foamTileSrv, _foamTileReady);
		loadDds(kAssetCnoidalLutPath, "WaterEffects/CnoidalLut.SRV", _cnoidalLutSrv, _cnoidalLutReady);
		loadDds(kAssetCausticsEWPath, "WaterEffects/CausticsEW.SRV", _causticsEWSrv, _causticsEWReady);
		L->info("WaterEffects: W3 EasyWaterscape assets loaded (FoamTile={}, CnoidalLut={}, CausticsEW={}).",
			_foamTileReady.load(std::memory_order_acquire),
			_cnoidalLutReady.load(std::memory_order_acquire),
			_causticsEWReady.load(std::memory_order_acquire));
		return _foamTileReady.load(std::memory_order_acquire) ||
		       _cnoidalLutReady.load(std::memory_order_acquire) ||
		       _causticsEWReady.load(std::memory_order_acquire);
	}

	void WaterEffects::UpdateWeatherState()
	{
		const std::uint32_t frameNum = cs::engine::GetFrameCount();
		if (_weatherStateInitialized && frameNum == _lastWeatherStateFrame)
			return;
		_lastWeatherStateFrame = frameNum;

		const auto frameState = cs::render::GetFrameState();
		const auto moment = cs::weather::Current();
		const auto desc = cs::weather::CurrentDescription();
		const auto dyn = cs::weather::CurrentDynamicState();

		float targetOceanSea = 0.0f;
		float targetRiverChop = 0.0f;
		float targetRiverFlow = 1.0f;
		float targetRainImpact = 0.0f;

		if (!moment.interior) {
			// Stage W4A: Pure WeatherCore Layer 2 physical telemetry (zero weather IDs, zero NAC constants, zero raw TESWeather reads):
			//   - 10 m mean wind (desc.windSpeed, 1.96..9.78 m/s across FO4/DLC/mod climates)
			//   - Stable boundary-layer radiation/advection fog drag suppression (Large & Pond 1981; Stull Ch. 12)
			//   - Baroclinic frontal cloud cover (desc.lowCoverage) & turbulent rad/dust fronts (desc.authoredSky)
			//   - Convective precipitation squalls & watershed runoff saturation (dyn.rainIntensity, dyn.puddleWetness)
			//   - Live boundary-layer wind gusts (dyn.gustFactor, Wieringa 1973 / WMO)
			const float rainActive = std::clamp(std::max(dyn.rainIntensity, dyn.rainRippleRate), 0.0f, 1.0f);
			const float meanWind = std::max(desc.windSpeed, 0.0f);
			const float windNorm = std::clamp((meanWind - 2.5f) / 7.0f, 0.0f, 1.0f);
			const float dryFogCalm = std::clamp((desc.fogLayerExtinction * (1.0f - rainActive)) / 1.6f, 0.0f, 1.0f);
			const float wetMistDamp = std::clamp((desc.fogLayerExtinction * rainActive) / 1.4f, 0.0f, 1.0f);
			const float authoredStorm = std::clamp(desc.authoredSky, 0.0f, 1.0f);
			const float overcastFront =
				std::clamp((desc.lowCoverage - 0.30f) / 0.65f, 0.0f, 1.0f) *
				(1.0f - dryFogCalm) * (1.0f - rainActive) * (1.0f - authoredStorm);
			const float radStormTurb = authoredStorm * std::clamp((meanWind - 4.5f) / 3.5f, 0.0f, 1.0f);
			const float rainSquall = rainActive * (0.40f + 0.36f * windNorm) * (1.0f - 0.35f * wetMistDamp);
			const float gust = std::clamp(dyn.gustFactor, 0.0f, 1.0f);
			const float puddleRunoff = std::clamp(dyn.puddleWetness, 0.0f, 1.0f);

			const float oceanBase = (0.27f + 0.19f * windNorm) * (1.0f - 0.82f * dryFogCalm);
			targetOceanSea = std::clamp(oceanBase + 0.26f * overcastFront + rainSquall + 0.30f * radStormTurb, 0.04f, 1.0f);
			targetRiverChop = std::clamp(
				(0.16f + 0.24f * windNorm + 0.30f * overcastFront + 0.44f * rainActive * (1.0f - 0.25f * wetMistDamp) +
					0.28f * radStormTurb + 0.16f * gust) *
					(1.0f - 0.86f * dryFogCalm),
				0.02f, 1.0f);
			targetRiverFlow = std::clamp(
				0.98f - 0.18f * dryFogCalm + 0.12f * overcastFront + 0.34f * rainActive + 0.22f * puddleRunoff + 0.10f * radStormTurb,
				0.78f, 1.65f);
			targetRainImpact = rainActive;
		}

		const auto* timer = RE::BSTimer::GetSingleton();
		const float dt = (timer && !frameState.paused && !frameState.worldFrozen) ? std::clamp(timer->delta, 0.0f, 0.25f) : 0.0f;
		const bool snap = !_weatherStateInitialized || frameState.HasReset(cs::render::kWorldAnchoredResets) || dt <= 0.0f;
		if (snap) {
			_oceanSeaState = targetOceanSea;
			_riverWindChop = targetRiverChop;
			_riverFlowScale = targetRiverFlow;
			_rainImpact = targetRainImpact;
			_weatherStateInitialized = true;
			if (frameState.HasReset(cs::render::kWorldAnchoredResets)) {
				_waveFoamNeedsClear = true;
			}
		} else {
			auto damp = [dt](float a_cur, float a_target, float a_tauSec) noexcept {
				const float alpha = 1.0f - std::exp(-dt / a_tauSec);
				return a_cur + (a_target - a_cur) * alpha;
			};
			// Physical inertia time constants: ocean swell field (~2.5 s), inland wind gusts (~1.0 s),
			// watershed river discharge (~3.0 s), active raindrop impact agitation (~0.35 s).
			_oceanSeaState = damp(_oceanSeaState, targetOceanSea, 2.5f);
			_riverWindChop = damp(_riverWindChop, targetRiverChop, 1.0f);
			_riverFlowScale = damp(_riverFlowScale, targetRiverFlow, 3.0f);
			_rainImpact = damp(_rainImpact, targetRainImpact, 0.35f);
		}
	}

	void WaterEffects::UpdateWaves(ID3D11DeviceContext* a_context)
	{
		if (!a_context || !EnsureWaveResources(GetDevice()))
			return;

		UpdateWeatherState();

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
		// Stage W4A: Single unified Beaufort marine sea-state mapping (Python 512x512 spectral audit):
		//   sea=0.05 (Fog/CalmLake)   -> U_fft=4.25 m/s, Hs=0.35 m, 0.00% whitecaps, 0.000% foldback
		//   sea=0.35 (Clear/LargeSw)  -> U_fft=8.15 m/s, Hs=1.31 m, 5.93% whitecaps, 0.000% foldback
		//   sea=0.66 (Overcast/Rough) -> U_fft=12.18 m/s, Hs=2.00 m, 12.6% whitecaps, 0.001% foldback
		//   sea=0.98 (StormySea)      -> U_fft=16.34 m/s, Hs=2.69 m, 17.6% whitecaps, 0.076% foldback
		const float sea = std::clamp(_oceanSeaState, 0.0f, 1.0f);
		const float windSpeed = 3.6f + 13.0f * sea;
		const float windDirX = rawWind > 1e-3f ? (dyn.windVelX / rawWind) : 0.8660254f;
		const float windDirY = rawWind > 1e-3f ? (dyn.windVelY / rawWind) : 0.5f;

		const float windDot = windDirX * _lastWaveWindDirX + windDirY * _lastWaveWindDirY;
		if (_waveSpectrumDirty || std::abs(windSpeed - _lastWaveWindSpeed) > 0.25f || windDot < 0.9985f) {
			_waveSpectrumDirty = true;
			_lastWaveWindSpeed = windSpeed;
			_lastWaveWindDirX = windDirX;
			_lastWaveWindDirY = windDirY;
		}

		// Stage W3A + W4A: Calibrated to UE 5.7 EasyWaterscape 512x512 single-patch CalmLake -> LargeSwells -> StormySea:
		//   Slice 0 = 64.0 m full-spectrum coupled ocean (0.125 m/texel, k = 0.0001..14.5 rad/m -> ~25,000 coupled Fourier modes)
		//   Slice 1 = 11.3 m coprime micro-glitter & inland river FlowMap cascade (0.022 m/texel, k = 2.6..85.0 rad/m)
		const float chop = InterpSeaState4(sea, 0.80f, 1.15f, 1.21f, 1.26f);
		const float normalStrength = std::lerp(0.76f, 1.08f, sea);
		WaterWaveCBData cbData{};
		cbData.windAndTime[0] = windSpeed;
		cbData.windAndTime[1] = windDirX;
		cbData.windAndTime[2] = windDirY;
		cbData.windAndTime[3] = static_cast<float>(std::fmod(_waveTimeSec, 10000.0));
		cbData.domainLengthsAndChop[0] = 64.0f;
		cbData.domainLengthsAndChop[1] = 11.3f;
		cbData.domainLengthsAndChop[2] = sea;
		cbData.domainLengthsAndChop[3] = chop;
		cbData.cascadeKMinAndDepth[0] = 0.0001f;
		cbData.cascadeKMinAndDepth[1] = 2.60f;
		cbData.cascadeKMinAndDepth[2] = 0.0f;
		cbData.cascadeKMinAndDepth[3] = 28.0f;
		cbData.cascadeKMaxAndNormalStrength[0] = 14.5f;
		cbData.cascadeKMaxAndNormalStrength[1] = 85.0f;
		cbData.cascadeKMaxAndNormalStrength[2] = 0.0f;
		cbData.cascadeKMaxAndNormalStrength[3] = normalStrength;
		// EasyWaterscape Presets (CalmLake -> GentleSea 0.95 -> StormySea 0.97): persistent whitecap decay.
		cbData.foamParams[0] = _lastWaveDt;
		cbData.foamParams[1] = sea;
		cbData.foamParams[2] = std::lerp(0.938f, 0.976f, sea);
		cbData.foamParams[3] = std::lerp(0.960f, 0.988f, sea);

		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(a_context->Map(_waveCB.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)))
			return;
		std::memcpy(mapped.pData, &cbData, sizeof(cbData));
		a_context->Unmap(_waveCB.get(), 0u);

		cs::render::annotation::ScopedEvent annotation("WaterEffects::FFT_Waves_512");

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
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUavs, nullptr);
			_waveSpectrumDirty = false;
		}

		// 1. Time-evolve complex Fourier spectra (3 real displacement fields Z, Dx, Dy packed into 1 RGBA16F array).
		{
			ID3D11ShaderResourceView* srvs[1]{ _waveH0.srv.get() };
			ID3D11UnorderedAccessView* uavs[1]{ _waveSpec.uav.get() };
			a_context->CSSetShader(_waveUpdateCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 1u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			a_context->Dispatch(kWaveResolution / 8u, kWaveResolution / 8u, kWaveCascades);
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUavs, nullptr);
			a_context->CSSetShaderResources(0u, 1u, nullSrvs);
		}

		// 2. Horizontal 512-point radix-2 IFFT in 16 KB groupshared memory (fp32).
		{
			ID3D11ShaderResourceView* srvs[1]{ _waveSpec.srv.get() };
			ID3D11UnorderedAccessView* uavs[1]{ _wavePing.uav.get() };
			a_context->CSSetShader(_waveIfftHCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 1u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			a_context->Dispatch(1u, kWaveResolution, kWaveCascades);
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUavs, nullptr);
			a_context->CSSetShaderResources(0u, 1u, nullSrvs);
		}

		// 3. Vertical 512-point radix-2 IFFT -> spatial (Z, Dx, Dy) fields in _waveSpec.
		{
			ID3D11ShaderResourceView* srvs[1]{ _wavePing.srv.get() };
			ID3D11UnorderedAccessView* uavs[1]{ _waveSpec.uav.get() };
			a_context->CSSetShader(_waveIfftVCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 1u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			a_context->Dispatch(kWaveResolution, 1u, kWaveCascades);
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUavs, nullptr);
			a_context->CSSetShaderResources(0u, 1u, nullSrvs);
		}

		// 4. Assemble coupled Displacement (Dx, Dy, Z, J) and M_FFTOcean_Normal 4-tap finite-difference Derivatives + mipmaps.
		{
			ID3D11ShaderResourceView* srvs[1]{ _waveSpec.srv.get() };
			ID3D11UnorderedAccessView* uavs[2]{ _waveDisplacement.uav.get(), _waveDerivatives.uav.get() };
			a_context->CSSetShader(_waveAssembleCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 1u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 2u, uavs, nullptr);
			a_context->Dispatch(kWaveResolution / 8u, kWaveResolution / 8u, kWaveCascades);
			a_context->CSSetUnorderedAccessViews(0u, 2u, nullUavs, nullptr);
			a_context->CSSetShaderResources(0u, 1u, nullSrvs);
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

	bool WaterEffects::CompileHydroShaders()
	{
		auto compile = [](const char* a_macro, const char* a_name) {
			cs::util::ShaderDefines defs{ { a_macro, "1" } };
			auto cs = cs::util::CompileShaderAs<ID3D11ComputeShader>(kHydroCsPath, defs, "main");
			if (cs)
				cs::render::annotation::SetName(cs.get(), a_name);
			return cs;
		};
		auto seedCS = compile("CS_HYDRO_SEED", "WaterEffects/HydroSeed.CS");
		auto jfaCS = compile("CS_HYDRO_JFA", "WaterEffects/HydroJFA.CS");
		auto distCS = compile("CS_HYDRO_DIST_FETCH", "WaterEffects/HydroDistFetch.CS");
		auto normCS = compile("CS_HYDRO_NORMAL_PACK", "WaterEffects/HydroNormalPack.CS");
		auto flowInitCS = compile("CS_HYDRO_FLOW_INIT", "WaterEffects/HydroFlowInit.CS");
		auto flowSmoothCS = compile("CS_HYDRO_FLOW_SMOOTH", "WaterEffects/HydroFlowSmooth.CS");
		if (!seedCS || !jfaCS || !distCS || !normCS || !flowInitCS || !flowSmoothCS)
			return false;

		_hydroSeedCS = std::move(seedCS);
		_hydroJfaCS = std::move(jfaCS);
		_hydroDistFetchCS = std::move(distCS);
		_hydroNormalPackCS = std::move(normCS);
		_hydroFlowInitCS = std::move(flowInitCS);
		_hydroFlowSmoothCS = std::move(flowSmoothCS);
		_hydroShadersDirty.store(false, std::memory_order_release);
		_hydroForceRebuild = true;
		return true;
	}

	bool WaterEffects::EnsureHydroResources(ID3D11Device* a_device)
	{
		if (!a_device || _hydroInitFailed)
			return false;

		if (_hydroShadersDirty.load(std::memory_order_acquire)) {
			if (!CompileHydroShaders()) {
				L->error("WaterEffects: failed to compile WaterHydroCS.hlsl; world hydro map disabled.");
				_hydroInitFailed = true;
				return false;
			}
		}

		if (_hydroResourcesReady.load(std::memory_order_acquire))
			return true;

		D3D11_BUFFER_DESC cbDesc{};
		cbDesc.ByteWidth = sizeof(WaterHydroCBData);
		cbDesc.Usage = D3D11_USAGE_DYNAMIC;
		cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(a_device->CreateBuffer(&cbDesc, nullptr, _hydroCB.put()))) {
			_hydroInitFailed = true;
			return false;
		}
		cs::render::annotation::SetName(_hydroCB.get(), "WaterEffects/HydroParams.CB");

		auto createTex2D = [&](DXGI_FORMAT a_fmt, bool a_needUav, WaveTextureArray& a_out, const char* a_name) -> bool {
			D3D11_TEXTURE2D_DESC td{};
			td.Width = kHydroResolution;
			td.Height = kHydroResolution;
			td.MipLevels = 1u;
			td.ArraySize = 1u;
			td.Format = a_fmt;
			td.SampleDesc.Count = 1u;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (a_needUav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
			if (FAILED(a_device->CreateTexture2D(&td, nullptr, a_out.texture.put())))
				return false;
			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = a_fmt;
			sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			sd.Texture2D.MipLevels = 1u;
			if (FAILED(a_device->CreateShaderResourceView(a_out.texture.get(), &sd, a_out.srv.put())))
				return false;
			if (a_needUav) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
				ud.Format = a_fmt;
				ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				if (FAILED(a_device->CreateUnorderedAccessView(a_out.texture.get(), &ud, a_out.uav.put())))
					return false;
			}
			cs::render::annotation::SetName(a_out.texture.get(), a_name);
			return true;
		};

		if (!createTex2D(DXGI_FORMAT_R32G32B32A32_FLOAT, false, _hydroInput, "WaterEffects/HydroInput") ||
			!createTex2D(DXGI_FORMAT_R16G16_FLOAT, true, _hydroJfa[0], "WaterEffects/HydroJFA0") ||
			!createTex2D(DXGI_FORMAT_R16G16_FLOAT, true, _hydroJfa[1], "WaterEffects/HydroJFA1") ||
			!createTex2D(DXGI_FORMAT_R16G16B16A16_FLOAT, true, _hydroTemp, "WaterEffects/HydroTemp") ||
			!createTex2D(DXGI_FORMAT_R16G16B16A16_FLOAT, true, _hydroMap, "WaterEffects/WaterHydroMap") ||
			!createTex2D(DXGI_FORMAT_R16G16_FLOAT, true, _hydroFlow[0], "WaterEffects/WaterFlowMap0") ||
			!createTex2D(DXGI_FORMAT_R16G16_FLOAT, true, _hydroFlow[1], "WaterEffects/WaterFlowMap1")) {
			L->error("WaterEffects: failed to create 256x256 WaterHydroMap/WaterFlowMap GPU textures.");
			_hydroInitFailed = true;
			return false;
		}

		_hydroResourcesReady.store(true, std::memory_order_release);
		L->info("WaterEffects: 256x256 world-space WaterHydroMap & River WaterFlowMap GPU resources ready.");
		return true;
	}

	void WaterEffects::UpdateHydroMap(ID3D11DeviceContext* a_context)
	{
		if (!a_context || !EnsureHydroResources(GetDevice()))
			return;

		const auto* tes = RE::TES::GetSingleton();
		if (!tes || tes->interiorCell || !tes->gridCells || !tes->worldSpace) {
			_hydroReady.store(false, std::memory_order_release);
			return;
		}

		const std::int32_t gridX = tes->currentGridX;
		const std::int32_t gridY = tes->currentGridY;
		const std::uint32_t worldId = tes->worldSpace->GetFormID();
		const auto* grid = tes->gridCells;

		// Build 5x5 cell pointer table centered strictly on (tes->currentGridX, tes->currentGridY) —
		// never shifted by freecam offset so loaded boundaries stay 100% intact.
		std::array<const RE::TESObjectCELL*, 25> cells5x5{};
		std::uint32_t landMask = 0u;
		for (std::uint32_t gx = 0; gx < grid->dimension; ++gx) {
			for (std::uint32_t gy = 0; gy < grid->dimension; ++gy) {
				const auto* cell = grid->GetCell(gx, gy);
				const auto* coords = cell ? cell->GetCoordinates() : nullptr;
				if (!coords)
					continue;
				const std::int32_t tx = coords->cellX - gridX + 2;
				const std::int32_t ty = coords->cellY - gridY + 2;
				if (tx >= 0 && tx < 5 && ty >= 0 && ty < 5) {
					const auto idx = static_cast<std::size_t>(tx + ty * 5);
					cells5x5[idx] = cell;
					if (cell->cellLand && cell->cellLand->loadedData) {
						landMask |= (1u << idx);
					}
				}
			}
		}

		// Steady-state 0.00 ms/frame fast exit when grid center, worldspace, and loaded LAND set are unchanged.
		if (!_hydroForceRebuild && _hydroReady.load(std::memory_order_acquire) &&
			gridX == _hydroLastGridX && gridY == _hydroLastGridY &&
			worldId == _hydroLastWorldId && landMask == _hydroLastLandMask) {
			return;
		}

		// One-time runtime mathematical verification of TESObjectLAND::LoadedLandData quadrant layout.
		static bool s_verifiedLandLayout = false;
		if (!s_verifiedLandLayout) {
			for (int ty = 0; ty < 4 && !s_verifiedLandLayout; ++ty) {
				for (int tx = 0; tx < 4 && !s_verifiedLandLayout; ++tx) {
					const auto* c00 = cells5x5[static_cast<std::size_t>(tx + ty * 5)];
					const auto* c10 = cells5x5[static_cast<std::size_t>((tx + 1) + ty * 5)];
					const auto* c01 = cells5x5[static_cast<std::size_t>(tx + (ty + 1) * 5)];
					const auto* l00 = (c00 && c00->cellLand) ? c00->cellLand->loadedData : nullptr;
					const auto* l10 = (c10 && c10->cellLand) ? c10->cellLand->loadedData : nullptr;
					const auto* l01 = (c01 && c01->cellLand) ? c01->cellLand->loadedData : nullptr;
					if (!l00 || !l10 || !l01)
						continue;
					if (l00->heightExtends.y - l00->heightExtends.x < 10.0f)
						continue;
					float quadErr = 0.0f;
					for (int k = 0; k < 17; ++k) {
						quadErr = std::max(quadErr, std::fabs(l00->heights[0 * 289 + k * 17 + 16] - l00->heights[1 * 289 + k * 17 + 0]));
						quadErr = std::max(quadErr, std::fabs(l00->heights[0 * 289 + 16 * 17 + k] - l00->heights[2 * 289 + 0 * 17 + k]));
					}
					float eastErr = 0.0f;
					float northErr = 0.0f;
					for (int k = 0; k <= 32; ++k) {
						const float t = static_cast<float>(k) / 32.0f;
						eastErr = std::max(eastErr, std::fabs(SampleLoadedLandWorldZ(*l00, 1.0f, t) - SampleLoadedLandWorldZ(*l10, 0.0f, t)));
						northErr = std::max(northErr, std::fabs(SampleLoadedLandWorldZ(*l00, t, 1.0f) - SampleLoadedLandWorldZ(*l01, t, 0.0f)));
					}
					s_verifiedLandLayout = true;
					L->info("WaterHydroMap: verified TESObjectLAND layout on ({},{}) quadSeamErr={:.4f}, eastBorderErr={:.4f}, northBorderErr={:.4f}.",
						gridX - 2 + tx, gridY - 2 + ty, quadErr, eastErr, northErr);
				}
			}
		}

		const auto worldGrid = _hydroCache.GetWorldGrid(tes->worldSpace);
		if (!worldGrid) {
			_hydroReady.store(false, std::memory_order_release);
			return;
		}

		// Per-cell cache values over 5x5 + 1-cell border (7x7) for seamless bilinear macro fetch/downstream sampling.
		std::array<float, 49> cellFetch7{};
		std::array<float, 49> cellDownX7{};
		std::array<float, 49> cellDownY7{};
		std::array<float, 49> cellHasDown7{};
		cellFetch7.fill(0.0f);
		cellDownX7.fill(0.0f);
		cellDownY7.fill(0.0f);
		cellHasDown7.fill(0.0f);
		float regionalMaxFetch = 0.0f;

		for (int dy = -3; dy <= 3; ++dy) {
			for (int dx = -3; dx <= 3; ++dx) {
				const auto i7 = static_cast<std::size_t>((dy + 3) * 7 + (dx + 3));
				we::HydroCellRecord rec{};
				if (worldGrid->Lookup(gridX + dx, gridY + dy, rec)) {
					const float f = static_cast<float>(rec.openSeaFetch) / 255.0f;
					const float dxF = static_cast<float>(rec.downstreamX) / 127.0f;
					const float dyF = static_cast<float>(rec.downstreamY) / 127.0f;
					cellFetch7[i7] = f;
					cellDownX7[i7] = dxF;
					cellDownY7[i7] = dyF;
					cellHasDown7[i7] = (rec.downstreamX != 0 || rec.downstreamY != 0) ? 1.0f : 0.0f;
					if (dx >= -2 && dx <= 2 && dy >= -2 && dy <= 2) {
						regionalMaxFetch = std::max(regionalMaxFetch, f);
					}
				}
			}
		}

		auto sample7x7 = [&](const std::array<float, 49>& a_arr, float a_cx, float a_cy) noexcept -> float {
			// Cell center (tx, ty) in [0..4] sits at (tx + 0.5, ty + 0.5), mapped to 7x7 index (tx + 1, ty + 1).
			const float gx = std::clamp(a_cx + 0.5f, 0.0f, 6.0f);
			const float gy = std::clamp(a_cy + 0.5f, 0.0f, 6.0f);
			const int x0 = std::clamp(static_cast<int>(std::floor(gx)), 0, 6);
			const int y0 = std::clamp(static_cast<int>(std::floor(gy)), 0, 6);
			const int x1 = std::min(x0 + 1, 6);
			const int y1 = std::min(y0 + 1, 6);
			const float fx = gx - static_cast<float>(x0);
			const float fy = gy - static_cast<float>(y0);
			const float v00 = a_arr[static_cast<std::size_t>(y0 * 7 + x0)];
			const float v10 = a_arr[static_cast<std::size_t>(y0 * 7 + x1)];
			const float v01 = a_arr[static_cast<std::size_t>(y1 * 7 + x0)];
			const float v11 = a_arr[static_cast<std::size_t>(y1 * 7 + x1)];
			return (v00 * (1.0f - fx) + v10 * fx) * (1.0f - fy) + (v01 * (1.0f - fx) + v11 * fx) * fy;
		};

		// Wet-weighted bilinear downstream lookup so dry neighboring cells never dilute narrow 1-cell creeks.
		auto sampleDownstream7x7 = [&](float a_cx, float a_cy, float& a_outX, float& a_outY) noexcept {
			const float gx = std::clamp(a_cx + 0.5f, 0.0f, 6.0f);
			const float gy = std::clamp(a_cy + 0.5f, 0.0f, 6.0f);
			const int x0 = std::clamp(static_cast<int>(std::floor(gx)), 0, 6);
			const int y0 = std::clamp(static_cast<int>(std::floor(gy)), 0, 6);
			const int x1 = std::min(x0 + 1, 6);
			const int y1 = std::min(y0 + 1, 6);
			const float fx = gx - static_cast<float>(x0);
			const float fy = gy - static_cast<float>(y0);
			const std::size_t idx[4]{
				static_cast<std::size_t>(y0 * 7 + x0),
				static_cast<std::size_t>(y0 * 7 + x1),
				static_cast<std::size_t>(y1 * 7 + x0),
				static_cast<std::size_t>(y1 * 7 + x1)
			};
			const float bw[4]{
				(1.0f - fx) * (1.0f - fy),
				fx * (1.0f - fy),
				(1.0f - fx) * fy,
				fx * fy
			};
			float sx = 0.0f;
			float sy = 0.0f;
			float sw = 0.0f;
			for (int k = 0; k < 4; ++k) {
				const float w = bw[k] * cellHasDown7[idx[k]];
				sx += cellDownX7[idx[k]] * w;
				sy += cellDownY7[idx[k]] * w;
				sw += w;
			}
			if (sw > 0.05f) {
				a_outX = sx / sw;
				a_outY = sy / sw;
			} else {
				a_outX = 0.0f;
				a_outY = 0.0f;
			}
		};

		// Pack 256x256 CPU input buffer: R=signedWaterDepthM, G=cellOpenSeaFetch, BA=macroDownstreamXY.
		static std::vector<float> s_cpuInput(static_cast<std::size_t>(kHydroResolution) * kHydroResolution * 4u);
		const float invRes = 5.0f / static_cast<float>(kHydroResolution);
		for (UINT py = 0; py < kHydroResolution; ++py) {
			const float cy = (static_cast<float>(py) + 0.5f) * invRes;  // [0..5]
			const int ty = std::clamp(static_cast<int>(std::floor(cy)), 0, 4);
			const float localV = cy - static_cast<float>(ty);
			for (UINT px = 0; px < kHydroResolution; ++px) {
				const float cx = (static_cast<float>(px) + 0.5f) * invRes;  // [0..5]
				const int tx = std::clamp(static_cast<int>(std::floor(cx)), 0, 4);
				const float localU = cx - static_cast<float>(tx);

				const auto* cell = cells5x5[static_cast<std::size_t>(tx + ty * 5)];
				float signedDepthM = -10.0f;
				if (cell) {
					const float waterZ = cell->GetExteriorWaterHeight();
					if (std::isfinite(waterZ) && waterZ > -1.0e6f && waterZ < 50000.0f) {
						const auto* land = cell->cellLand;
						if (!land) {
							// Pure deep ocean cell with no LAND record -> deep submerged open water.
							signedDepthM = 12.0f;
						} else if (const auto* landData = land->loadedData) {
							const float landZ = SampleLoadedLandWorldZ(*landData, localU, localV);
							signedDepthM = (waterZ - landZ) * kUnitsToMeters;
						}
					}
				}

				const float fetchVal = sample7x7(cellFetch7, cx, cy);
				float downX = 0.0f;
				float downY = 0.0f;
				sampleDownstream7x7(cx, cy, downX, downY);

				const auto outIdx = (static_cast<std::size_t>(py) * kHydroResolution + px) * 4u;
				s_cpuInput[outIdx + 0u] = signedDepthM;
				s_cpuInput[outIdx + 1u] = fetchVal;
				s_cpuInput[outIdx + 2u] = downX;
				s_cpuInput[outIdx + 3u] = downY;
			}
		}

		cs::render::annotation::ScopedEvent hydroEvt("WaterEffects::UpdateHydroMap");
		a_context->UpdateSubresource(
			_hydroInput.texture.get(), 0u, nullptr, s_cpuInput.data(), kHydroResolution * 16u, 0u);

		// Unbind PS/DS hydro SRVs cleanly before writing UAVs (zero D3D11 SRV/UAV hazards).
		ID3D11ShaderResourceView* null2[2]{ nullptr, nullptr };
		a_context->PSSetShaderResources(cs::render::kWaterHydroSlot.first, 2u, null2);
		a_context->DSSetShaderResources(cs::render::kWaterHydroSlot.first, 2u, null2);

		auto updateCB = [&](std::uint32_t a_jfaStep) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(a_context->Map(_hydroCB.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
				WaterHydroCBData cb{};
				cb.gridSize = kHydroResolution;
				cb.jfaStep = a_jfaStep;
				cb.texelMeters = (5.0f * 4096.0f * kUnitsToMeters) / static_cast<float>(kHydroResolution);
				std::memcpy(mapped.pData, &cb, sizeof(cb));
				a_context->Unmap(_hydroCB.get(), 0u);
			}
		};

		ID3D11Buffer* cb = _hydroCB.get();
		a_context->CSSetConstantBuffers(0u, 1u, &cb);
		const UINT groups = kHydroResolution / 8u;
		ID3D11UnorderedAccessView* nullUav[1]{ nullptr };

		// Pass 1: Seed JFA on dry shoreline texels
		updateCB(0u);
		{
			ID3D11ShaderResourceView* srvs[1]{ _hydroInput.srv.get() };
			ID3D11UnorderedAccessView* uavs[1]{ _hydroJfa[0].uav.get() };
			a_context->CSSetShader(_hydroSeedCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 1u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			a_context->Dispatch(groups, groups, 1u);
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUav, nullptr);
			a_context->CSSetShaderResources(0u, 1u, null2);
		}

		// Pass 2: 8-pass Jump Flooding (step = 128, 64, 32, 16, 8, 4, 2, 1)
		std::uint32_t jfaSrc = 0u;
		a_context->CSSetShader(_hydroJfaCS.get(), nullptr, 0u);
		for (std::uint32_t step = kHydroResolution / 2u; step >= 1u; step >>= 1u) {
			const std::uint32_t jfaDst = 1u - jfaSrc;
			updateCB(step);
			ID3D11ShaderResourceView* srvs[1]{ _hydroJfa[jfaSrc].srv.get() };
			ID3D11UnorderedAccessView* uavs[1]{ _hydroJfa[jfaDst].uav.get() };
			a_context->CSSetShaderResources(0u, 1u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			a_context->Dispatch(groups, groups, 1u);
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUav, nullptr);
			a_context->CSSetShaderResources(0u, 1u, null2);
			jfaSrc = jfaDst;
		}

		// Pass 3a: Distance + smooth wet-weighted openSeaFetch -> _hydroTemp
		updateCB(0u);
		{
			ID3D11ShaderResourceView* srvs[2]{ _hydroInput.srv.get(), _hydroJfa[jfaSrc].srv.get() };
			ID3D11UnorderedAccessView* uavs[1]{ _hydroTemp.uav.get() };
			a_context->CSSetShader(_hydroDistFetchCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 2u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			a_context->Dispatch(groups, groups, 1u);
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUav, nullptr);
			a_context->CSSetShaderResources(0u, 2u, null2);
		}

		// Pass 3b: Gaussian-smoothed offshore normal + pack final WaterHydroMap (t113)
		{
			ID3D11ShaderResourceView* srvs[2]{ _hydroTemp.srv.get(), _hydroJfa[jfaSrc].srv.get() };
			ID3D11UnorderedAccessView* uavs[1]{ _hydroMap.uav.get() };
			a_context->CSSetShader(_hydroNormalPackCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 2u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			a_context->Dispatch(groups, groups, 1u);
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUav, nullptr);
			a_context->CSSetShaderResources(0u, 2u, null2);
		}

		// Pass 4: Initial riverbank-aligned downstream River FlowMap -> _hydroFlow[0]
		{
			ID3D11ShaderResourceView* srvs[2]{ _hydroInput.srv.get(), _hydroMap.srv.get() };
			ID3D11UnorderedAccessView* uavs[1]{ _hydroFlow[0].uav.get() };
			a_context->CSSetShader(_hydroFlowInitCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 2u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			a_context->Dispatch(groups, groups, 1u);
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUav, nullptr);
			a_context->CSSetShaderResources(0u, 2u, null2);
		}

		// Pass 5: 3-iteration bend-smoothing & zero-penetration cleanup -> final WaterFlowMap (t114)
		std::uint32_t flowSrc = 0u;
		a_context->CSSetShader(_hydroFlowSmoothCS.get(), nullptr, 0u);
		for (int iter = 0; iter < 3; ++iter) {
			const std::uint32_t flowDst = 1u - flowSrc;
			ID3D11ShaderResourceView* srvs[2]{ _hydroFlow[flowSrc].srv.get(), _hydroMap.srv.get() };
			ID3D11UnorderedAccessView* uavs[1]{ _hydroFlow[flowDst].uav.get() };
			a_context->CSSetShaderResources(0u, 2u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			a_context->Dispatch(groups, groups, 1u);
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUav, nullptr);
			a_context->CSSetShaderResources(0u, 2u, null2);
			flowSrc = flowDst;
		}
		_hydroFlowIndex = flowSrc;

		ID3D11Buffer* nullCb = nullptr;
		a_context->CSSetConstantBuffers(0u, 1u, &nullCb);
		a_context->CSSetShader(nullptr, nullptr, 0u);

		_hydroOriginWorldX = static_cast<float>(gridX - 2) * 4096.0f;
		_hydroOriginWorldY = static_cast<float>(gridY - 2) * 4096.0f;
		_hydroRegionalMaxFetch = regionalMaxFetch;
		_hydroLastGridX = gridX;
		_hydroLastGridY = gridY;
		_hydroLastWorldId = worldId;
		_hydroLastLandMask = landMask;
		_hydroForceRebuild = false;
		_hydroReady.store(true, std::memory_order_release);

		we::HydroCellRecord centerRec{};
		const bool hasCenter = worldGrid && worldGrid->Lookup(gridX, gridY, centerRec);
		L->info("WaterHydroMap: rebuilt grid=({},{}) world='{}' landMask=0x{:07x} regionalMaxFetch={:.3f} centerFetch={:.3f} centerClass={} centerDown=({:+.2f},{:+.2f}).",
			gridX, gridY, tes->worldSpace->editorID.c_str() ? tes->worldSpace->editorID.c_str() : "?",
			landMask, regionalMaxFetch,
			hasCenter ? static_cast<float>(centerRec.openSeaFetch) / 255.0f : -1.0f,
			hasCenter ? static_cast<unsigned>(centerRec.waterClass) : 0u,
			hasCenter ? static_cast<float>(centerRec.downstreamX) / 127.0f : 0.0f,
			hasCenter ? static_cast<float>(centerRec.downstreamY) / 127.0f : 0.0f);
	}

	void WaterEffects::Prepass()
	{
		if (auto* context = GetImmediateContext()) {
			const bool needWaves = CanBind() && (_settings.dynamicWaves || _settings.waterFlow || _settings.oceanDisplacement || _settings.waterFoam || _settings.shorelineWaves);
			const bool needHydro = needWaves || (CanBind() && (_settings.physicalWater || _settings.physicalCaustics));
			if (needWaves) {
				UpdateWaves(context);
			} else if (CanBind() && _settings.physicalCaustics) {
				EnsureW3AssetResources(GetDevice());
			}
			if (needHydro) {
				UpdateHydroMap(context);
			}
			const bool useEwCaustics = CanBind() && _settings.physicalCaustics && _causticsEWReady.load(std::memory_order_acquire) && _causticsEWSrv;
			auto* causticsSrv = CanBind() ? (useEwCaustics ? _causticsEWSrv.get() : _causticsSrv.get()) : nullptr;
			cs::engine::BindFrameShaderResources(context, cs::engine::ShaderStage::kPixel, cs::render::kWaterCausticsSlot.first, 1, &causticsSrv);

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
			const bool cnoidalLive = wavesLive && _settings.shorelineWaves && _cnoidalLutReady.load(std::memory_order_acquire) && _cnoidalLutSrv;
			ID3D11ShaderResourceView* foamSrvs[3]{
				foamLive ? _waveFoam[_waveFoamIndex].srv.get() : nullptr,
				(foamLive && _foamTileReady.load(std::memory_order_acquire)) ? _foamTileSrv.get() : nullptr,
				cnoidalLive ? _cnoidalLutSrv.get() : nullptr
			};
			cs::engine::BindFrameShaderResources(context, cs::engine::ShaderStage::kPixel, cs::render::kWaterFoamSlot.first, 3, foamSrvs);

			const bool hydroLive = needHydro && _hydroReady.load(std::memory_order_acquire) && _hydroMap.srv && _hydroFlow[_hydroFlowIndex].srv;
			ID3D11ShaderResourceView* hydroSrvs[2]{
				hydroLive ? _hydroMap.srv.get() : nullptr,
				hydroLive ? _hydroFlow[_hydroFlowIndex].srv.get() : nullptr
			};
			cs::engine::BindFrameShaderResources(context, cs::engine::ShaderStage::kPixel, cs::render::kWaterHydroSlot.first, 2, hydroSrvs);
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

	void WaterEffects::BindWaterSelfDepth(ID3D11DeviceContext* a_context, bool a_isSslrRayPass)
	{
		auto* device = GetDevice();
		if (!a_context || !device || cs::engine::IsInWaterUpdate())
			return;

		ID3D11RenderTargetView* rts[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
		ID3D11DepthStencilView* engineDsv = nullptr;
		a_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rts, &engineDsv);
		auto releaseRts = [&] {
			for (auto* rt : rts)
				if (rt)
					rt->Release();
			if (engineDsv)
				engineDsv->Release();
		};
		auto* mainDepthTex = cs::engine::GetDepthStencilTexture(RE::BSGraphics::DepthStencilTargetID::kMain);
		if (!engineDsv || !mainDepthTex) {
			static bool s_loggedNoDsv = false;
			if (!s_loggedNoDsv) {
				s_loggedNoDsv = true;
				L->info("WaterEffects/SelfDepth: skipped (engineDsv={}, mainDepthTex={}).",
					static_cast<const void*>(engineDsv), static_cast<const void*>(mainDepthTex));
			}
			releaseRts();
			return;
		}

		winrt::com_ptr<ID3D11Resource> depthRes;
		engineDsv->GetResource(depthRes.put());
		const auto engineDepthTex = depthRes.try_as<ID3D11Texture2D>();
		if (!engineDepthTex) {
			releaseRts();
			return;
		}

		D3D11_TEXTURE2D_DESC depthDesc{};
		engineDepthTex->GetDesc(&depthDesc);
		D3D11_TEXTURE2D_DESC mainDesc{};
		mainDepthTex->GetDesc(&mainDesc);
		D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
		engineDsv->GetDesc(&dsvDesc);

		// Main SURFACE/LOD strictly binds kMain; BSWATER_SSLR_RAY binds either kMain or its exact half-res
		// depth target (rejecting cubemap/planar-reflection depth targets).
		const bool isHalfOfMain =
			depthDesc.Width == ((mainDesc.Width + 1u) >> 1u) &&
			depthDesc.Height == ((mainDesc.Height + 1u) >> 1u);
		const bool depthTargetAllowed =
			depthDesc.ArraySize == 1u && depthDesc.SampleDesc.Count == 1u &&
			(a_isSslrRayPass ? (engineDepthTex.get() == mainDepthTex || isHalfOfMain) : (engineDepthTex.get() == mainDepthTex));
		if (!depthTargetAllowed) {
			static bool s_loggedOtherDsv = false;
			if (!s_loggedOtherDsv) {
				s_loggedOtherDsv = true;
				L->info("WaterEffects/SelfDepth: skipping non-main DSV {}x{} (sslr={}, array={}, samples={}, fmt={}).",
					depthDesc.Width, depthDesc.Height, a_isSslrRayPass ? 1 : 0, depthDesc.ArraySize,
					depthDesc.SampleDesc.Count, static_cast<unsigned>(depthDesc.Format));
			}
			releaseRts();
			return;
		}

		auto& slot = _waterDepthSlots[a_isSslrRayPass ? 1u : 0u];
		if (!slot.dsv || slot.width != depthDesc.Width || slot.height != depthDesc.Height ||
			slot.format != static_cast<std::uint32_t>(depthDesc.Format)) {
			slot.dsv = nullptr;
			slot.texture = nullptr;
			D3D11_TEXTURE2D_DESC copyDesc{};
			copyDesc.Width = depthDesc.Width;
			copyDesc.Height = depthDesc.Height;
			copyDesc.MipLevels = 1u;
			copyDesc.ArraySize = 1u;
			copyDesc.Format = depthDesc.Format;
			copyDesc.SampleDesc = depthDesc.SampleDesc;
			copyDesc.Usage = D3D11_USAGE_DEFAULT;
			copyDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
			if (FAILED(device->CreateTexture2D(&copyDesc, nullptr, slot.texture.put()))) {
				releaseRts();
				return;
			}
			D3D11_DEPTH_STENCIL_VIEW_DESC writableDsv{};
			writableDsv.Format = dsvDesc.Format;
			writableDsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
			writableDsv.Flags = 0u;
			writableDsv.Texture2D.MipSlice = 0u;
			if (FAILED(device->CreateDepthStencilView(slot.texture.get(), &writableDsv, slot.dsv.put()))) {
				slot.texture = nullptr;
				releaseRts();
				return;
			}
			slot.width = depthDesc.Width;
			slot.height = depthDesc.Height;
			slot.format = static_cast<std::uint32_t>(depthDesc.Format);
			slot.copiedFrame = UINT32_MAX;
			cs::render::annotation::SetName(slot.texture.get(), a_isSslrRayPass ? "WaterEffects/SelfDepthSSLR.Texture" : "WaterEffects/SelfDepth.Texture");
			cs::render::annotation::SetName(slot.dsv.get(), a_isSslrRayPass ? "WaterEffects/SelfDepthSSLR.DSV" : "WaterEffects/SelfDepth.DSV");
			L->info("WaterEffects: created {}x{} private water self-depth Z-buffer (pass={}, texFmt={}, dsvFmt={}).",
				depthDesc.Width, depthDesc.Height, a_isSslrRayPass ? "SSLR" : "Main",
				static_cast<unsigned>(depthDesc.Format), static_cast<unsigned>(dsvDesc.Format));
		}

		ID3D11DepthStencilState* engineDss = nullptr;
		UINT stencilRef = 0u;
		a_context->OMGetDepthStencilState(&engineDss, &stencilRef);

		ID3D11DepthStencilState* writeDss = engineDss;
		if (engineDss) {
			auto& cached = _waterDepthDssCache[engineDss];
			if (!cached) {
				D3D11_DEPTH_STENCIL_DESC dssDesc{};
				engineDss->GetDesc(&dssDesc);
				static bool s_loggedDss = false;
				if (!s_loggedDss) {
					s_loggedDss = true;
					L->info("WaterEffects/SelfDepth: engineDsvFlags={:#x}, DepthEnable={}, DepthWriteMask={}, DepthFunc={}, StencilEnable={}, StencilRef={}, FF(func={},pass={}), BF(func={},pass={}).",
						dsvDesc.Flags, static_cast<unsigned>(dssDesc.DepthEnable), static_cast<unsigned>(dssDesc.DepthWriteMask),
						static_cast<unsigned>(dssDesc.DepthFunc), static_cast<unsigned>(dssDesc.StencilEnable), stencilRef,
						static_cast<unsigned>(dssDesc.FrontFace.StencilFunc), static_cast<unsigned>(dssDesc.FrontFace.StencilPassOp),
						static_cast<unsigned>(dssDesc.BackFace.StencilFunc), static_cast<unsigned>(dssDesc.BackFace.StencilPassOp));
				}
				dssDesc.DepthEnable = TRUE;
				dssDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
				dssDesc.DepthFunc = D3D11_COMPARISON_LESS;
				// Bethesda's stock BSWater SURFACE DSS uses StencilFunc=NOT_EQUAL(ref=1, rMask=1) +
				// StencilPassOp=REPLACE(wMask=0xFF) as a first-draw-wins lock for flat read-only-depth water.
				// Under 3D wave displacement, whichever triangle rasterizes first (even a farther back-slope
				// or farther background sub-patch) writes stencil=1 and kills closer wave crests before the
				// hardware Z-test can overwrite them. Keep engine stencil reads (preserving prepass masks
				// such as RenderBatches(4)[3] bit 0) while disabling water self-writes so the writable
				// private Z-buffer strictly resolves overlapping 3D waves and coplanar cells by nearest Z.
				dssDesc.StencilWriteMask = 0u;
				dssDesc.FrontFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
				dssDesc.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
				dssDesc.FrontFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
				dssDesc.BackFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
				dssDesc.BackFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
				dssDesc.BackFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
				if (SUCCEEDED(device->CreateDepthStencilState(&dssDesc, cached.put()))) {
					cs::render::annotation::SetName(cached.get(), "WaterEffects/SelfDepth.DSS");
				}
			}
			if (cached)
				writeDss = cached.get();
		}

		cs::engine::CaptureShaderInjectionRenderTargets(a_context);
		cs::engine::CaptureShaderInjectionDepthStencilState(a_context);

		const std::uint32_t frameNum = cs::engine::GetFrameCount();
		if (slot.copiedFrame != frameNum) {
			// Detach engineDsv cleanly before CopyResource so there is zero D3D11 OM/Copy hazard.
			a_context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rts, nullptr);
			a_context->CopyResource(slot.texture.get(), engineDepthTex.get());
			slot.copiedFrame = frameNum;
		}
		a_context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rts, slot.dsv.get());
		a_context->OMSetDepthStencilState(writeDss, stencilRef);

		if (engineDss)
			engineDss->Release();
		releaseRts();
	}

	void WaterEffects::BindWaterNoCull(ID3D11DeviceContext* a_context)
	{
		auto* device = GetDevice();
		if (!a_context || !device)
			return;

		// Match UE 5.7 EasyWaterscape M_EasyWaterscape_Master_01 ("TwoSided": true) so steep 3D wave
		// crest-straddling triangles viewed at grazing angles are never back-face culled into silhouette holes;
		// paired with BindWaterSelfDepth's writable Z-buffer so front slopes strictly occlude back slopes.
		ID3D11RasterizerState* engineRs = nullptr;
		a_context->RSGetState(&engineRs);
		auto& cached = _waterNoCullRsCache[engineRs];
		if (!cached) {
			D3D11_RASTERIZER_DESC rsDesc{};
			if (engineRs) {
				engineRs->GetDesc(&rsDesc);
			} else {
				rsDesc.FillMode = D3D11_FILL_SOLID;
				rsDesc.CullMode = D3D11_CULL_BACK;
				rsDesc.DepthClipEnable = TRUE;
			}
			static bool s_loggedRs = false;
			if (!s_loggedRs) {
				s_loggedRs = true;
				L->info("WaterEffects/Tess: engine RS CullMode={}, FillMode={}, FrontCCW={} -> binding D3D11_CULL_NONE (UE5.7 TwoSided).",
					static_cast<unsigned>(rsDesc.CullMode), static_cast<unsigned>(rsDesc.FillMode),
					static_cast<unsigned>(rsDesc.FrontCounterClockwise));
			}
			rsDesc.CullMode = D3D11_CULL_NONE;
			if (SUCCEEDED(device->CreateRasterizerState(&rsDesc, cached.put()))) {
				cs::render::annotation::SetName(cached.get(), "WaterEffects/TwoSided.RS");
			}
		}
		if (cached) {
			cs::engine::CaptureShaderInjectionRasterizerState(a_context);
			a_context->RSSetState(cached.get());
		}
		if (engineRs)
			engineRs->Release();
	}

	void WaterEffects::BindWaterTessellation(ID3D11DeviceContext* a_context)
	{
		if (!a_context || !CanBind() || !_settings.oceanDisplacement ||
			!_waveResourcesReady.load(std::memory_order_acquire) || !_waveDisplacement.srv ||
			cs::engine::IsInWaterUpdate() || cs::engine::GetSkyReflectionCubeCapture()) {
			return;
		}

		// Stage W4B: Zero-cost inland fast path — when the 5x5-cell (~292 m) WaterHydroMap around the camera
		// contains no open-ocean water (rivers, creeks, marshes, Glowing Sea), skip both private depth-buffer
		// CopyResource calls and hardware tessellation completely (DS produces zero displacement when fetch == 0).
		if (_hydroReady.load(std::memory_order_acquire) && _hydroRegionalMaxFetch <= 1e-3f) {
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

		// Stage W3A + W3C: Enable pixel-exact 3D wave self-occlusion on BOTH above-water SURFACE/LOD draws
		// AND BSWATER_SSLR_RAY (half-res SSR prepass) via private writable Z-buffer copies, preventing
		// back-slopes of 3D coastal waves from overwriting front-slopes in kSSRPrepass/kSSRDepth.
		const bool isSslrRayPass =
			vertexDefines->contains("SSLR") && !vertexDefines->contains("REFLECTIONS");
		const bool isSelfDepthPass =
			!vertexDefines->contains("STENCIL") &&
			!vertexDefines->contains("STENCIL_DISPLACEMENT") &&
			!vertexDefines->contains("FOG") &&
			!vertexDefines->contains("SPECULAR") &&
			!vertexDefines->contains("INTERIOR") &&
			!vertexDefines->contains("VERTEX_ALPHA_DEPTH");
		if (isSelfDepthPass) {
			BindWaterSelfDepth(a_context, isSslrRayPass);
		}

		// Skip far LOD meshes, fog overlay, interior pools, and vertex-alpha shallow puddles.
		if (vertexDefines->contains("LOD") || vertexDefines->contains("FOG") ||
			vertexDefines->contains("INTERIOR") || vertexDefines->contains("VERTEX_ALPHA_DEPTH")) {
			return;
		}

		auto& entry = _tessellationCache[vertexId];
		if (!entry.hullFirst && !entry.failed) {
			auto* device = GetDevice();
			if (!device)
				return;

			auto buildVertexDefines = [&]() {
				cs::util::ShaderDefines defs;
				defs.reserve(vertexDefines->size() + 1);
				for (const auto& [name, value] : *vertexDefines) {
					defs.emplace_back(name.c_str(), value.c_str());
				}
				defs.emplace_back("BSWATER_SUBPATCH_INSTANCING", "1");
				return defs;
			};

			auto buildStageDefines = [&](const char* a_stageMacro, const char* a_bsWaterMacro, bool a_subPatch, const char* a_idOffset) {
				cs::util::ShaderDefines defs;
				defs.reserve(vertexDefines->size() + 5);
				for (const auto& [name, value] : *vertexDefines) {
					if (name == "VSHADER" || name == "BSWATER_VERTEX_SHADER")
						continue;
					defs.emplace_back(name.c_str(), value.c_str());
				}
				defs.emplace_back(a_stageMacro, "1");
				defs.emplace_back(a_bsWaterMacro, "1");
				if (a_subPatch) {
					defs.emplace_back("BSWATER_SUBPATCH_INSTANCING", "1");
					defs.emplace_back("SUBPATCH_ID_OFFSET", a_idOffset);
					if (isSslrRayPass) {
						defs.emplace_back("BSWATER_TESS_HALF_RES", "1");
					}
				}
				return defs;
			};

			std::string vsError;
			std::string hs0Error;
			std::string hs1Error;
			std::string dsError;
			const auto vsDefs = buildVertexDefines();
			const auto hs0Defs = buildStageDefines("HSHADER", "BSWATER_HULL_SHADER", true, "0");
			const auto hs1Defs = buildStageDefines("HSHADER", "BSWATER_HULL_SHADER", true, "1");
			const auto dsDefs = buildStageDefines("DSHADER", "BSWATER_DOMAIN_SHADER", false, "0");
			const auto vsBlob = cs::util::CompileShaderToBlob(kWaterShaderPath, vsDefs, "vs_5_0", "main", &vsError);
			const auto hs0Blob = cs::util::CompileShaderToBlob(kWaterShaderPath, hs0Defs, "hs_5_0", "HS_Main", &hs0Error);
			const auto hs1Blob = cs::util::CompileShaderToBlob(kWaterShaderPath, hs1Defs, "hs_5_0", "HS_Main", &hs1Error);
			const auto dsBlob = cs::util::CompileShaderToBlob(kWaterShaderPath, dsDefs, "ds_5_0", "DS_Main", &dsError);
			if (!vsBlob || !hs0Blob || !hs1Blob || !dsBlob) {
				L->warn(
					"WaterEffects: 4x4 sub-patch tessellation compile failed for Water VS 0x{:08X}: VS='{}' HS0='{}' HS1='{}' DS='{}'",
					vertexId, vsError, hs0Error, hs1Error, dsError);
				entry.failed = true;
				return;
			}

			cs::engine::ScopedNativeShaderObservationBypass bypassObservation;
			const HRESULT vsHr = device->CreateVertexShader(
				vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, entry.subPatchVertex.put());
			const HRESULT hs0Hr = device->CreateHullShader(
				hs0Blob->GetBufferPointer(), hs0Blob->GetBufferSize(), nullptr, entry.hullFirst.put());
			const HRESULT hs1Hr = device->CreateHullShader(
				hs1Blob->GetBufferPointer(), hs1Blob->GetBufferSize(), nullptr, entry.hullRest.put());
			const HRESULT dsHr = device->CreateDomainShader(
				dsBlob->GetBufferPointer(), dsBlob->GetBufferSize(), nullptr, entry.domain.put());
			if (FAILED(vsHr) || FAILED(hs0Hr) || FAILED(hs1Hr) || FAILED(dsHr) ||
				!entry.subPatchVertex || !entry.hullFirst || !entry.hullRest || !entry.domain) {
				L->warn(
					"WaterEffects: CreateVertex/Hull/DomainShader failed for Water VS 0x{:08X} (hr={:#x}/{:#x}/{:#x}/{:#x})",
					vertexId, static_cast<unsigned>(vsHr), static_cast<unsigned>(hs0Hr),
					static_cast<unsigned>(hs1Hr), static_cast<unsigned>(dsHr));
				entry.subPatchVertex = nullptr;
				entry.hullFirst = nullptr;
				entry.hullRest = nullptr;
				entry.domain = nullptr;
				entry.failed = true;
				return;
			}

			cs::render::annotation::SetName(entry.subPatchVertex.get(), std::format("WaterEffects/TessSub_{:08X}.VS", vertexId));
			cs::render::annotation::SetName(entry.hullFirst.get(), std::format("WaterEffects/TessSub0_{:08X}.HS", vertexId));
			cs::render::annotation::SetName(entry.hullRest.get(), std::format("WaterEffects/TessSub1_{:08X}.HS", vertexId));
			cs::render::annotation::SetName(entry.domain.get(), std::format("WaterEffects/Tess_{:08X}.DS", vertexId));
			L->info("WaterEffects: compiled 4x4 sub-patch hardware tessellation VS/HS/DS for Water VS 0x{:08X}.", vertexId);
		}

		if (entry.failed || !entry.subPatchVertex || !entry.hullFirst || !entry.hullRest || !entry.domain)
			return;

		if (!cs::engine::BindInjectionTessellation(
				a_context,
				entry.hullFirst.get(),
				entry.domain.get(),
				D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST,
				entry.subPatchVertex.get(),
				entry.hullRest.get(),
				kSubPatchInstances)) {
			return;
		}
		BindWaterNoCull(a_context);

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
		ID3D11ShaderResourceView* windNoiseSrv = _surfaceAssetsReady.load(std::memory_order_acquire) ? _windNoiseSrv.get() : nullptr;
		ID3D11ShaderResourceView* cnoidalSrv = (_settings.shorelineWaves && _cnoidalLutReady.load(std::memory_order_acquire)) ? _cnoidalLutSrv.get() : nullptr;
		const bool hydroLive = _hydroReady.load(std::memory_order_acquire) && _hydroMap.srv && _hydroInput.srv;
		ID3D11ShaderResourceView* hydroSrvs[2]{
			hydroLive ? _hydroMap.srv.get() : nullptr,
			hydroLive ? _hydroInput.srv.get() : nullptr
		};
		ID3D11SamplerState* dsSamplers[2]{ _causticsSampler.get(), cs::render::GetLinearClampSampler() };
		a_context->HSSetShaderResources(cs::render::kWaterHydroSlot.first, 1u, &hydroSrvs[0]);
		a_context->HSSetSamplers(1u, 1u, &dsSamplers[1]);
		a_context->DSSetShaderResources(cs::render::kCanonicalDepthSlot, 1u, &depthSrv);
		a_context->DSSetShaderResources(cs::render::kWaterWaveSlot.first, 1u, &dispSrv);
		a_context->DSSetShaderResources(cs::render::kWaterSurfaceAssetsSlot.first + 1u, 1u, &voronoiSrv);
		a_context->DSSetShaderResources(cs::render::kWaterSurfaceAssetsSlot.first + 3u, 1u, &windNoiseSrv);
		a_context->DSSetShaderResources(cs::render::kWaterFoamSlot.first + 2u, 1u, &cnoidalSrv);
		a_context->DSSetShaderResources(cs::render::kWaterHydroSlot.first, 2u, hydroSrvs);
		a_context->DSSetSamplers(0u, 2u, dsSamplers);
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
		if (a_fo4.EnabledWaterEffects && _settings.shorelineWaves && _waveResourcesReady.load(std::memory_order_acquire)) {
			flags |= we::kFlagShorelineWaves;
		}
		if (a_fo4.EnabledWaterEffects && _cnoidalLutReady.load(std::memory_order_acquire)) {
			flags |= we::kFlagCnoidalLutReady;
		}
		if (a_fo4.EnabledWaterEffects && _settings.physicalCaustics) {
			flags |= we::kFlagPhysicalCaustics;
		}
		if (a_fo4.EnabledWaterEffects && _causticsEWReady.load(std::memory_order_acquire)) {
			flags |= we::kFlagCausticsEWReady;
		}
		const bool hydroReady = a_fo4.EnabledWaterEffects && _hydroReady.load(std::memory_order_acquire);
		if (hydroReady) {
			flags |= we::kFlagHydroMapReady;
			a_fo4.WaterOpenSeaFetch = _hydroRegionalMaxFetch;
			a_fo4.WaterHydroOriginAndExtent = {
				_hydroOriginWorldX,
				_hydroOriginWorldY,
				1.0f / (5.0f * 4096.0f),
				1.0f
			};
		} else {
			a_fo4.WaterHydroOriginAndExtent = { 0.0f, 0.0f, 0.0f, 0.0f };
		}
		UpdateWeatherState();
		a_fo4.WaterWeatherState = { _oceanSeaState, _riverWindChop, _riverFlowScale, _rainImpact };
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
			.Field("ocean_sea_state", static_cast<double>(_oceanSeaState))
			.Field("river_wind_chop", static_cast<double>(_riverWindChop))
			.Field("river_flow_scale", static_cast<double>(_riverFlowScale))
			.Field("rain_impact", static_cast<double>(_rainImpact))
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
