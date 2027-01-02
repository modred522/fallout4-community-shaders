#include "WaterEffects.h"
#include "Atmosphere.h"
#include "DynamicCubemaps.h"
#include "LightLimitFix.h"
#include "Menu/I18n.h"
#include "Menu/Section.h"
#include "Render/FrameBuffer.h"
#include "Render/SharedDataLayout.h"
#include "Render/SubstrateSlots.h"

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

#include <RE/A/Actor.h>
#include <RE/B/BSEffectShaderProperty.h>
#include <RE/B/BSFadeNode.h>
#include <RE/B/BSGeometry.h>
#include <RE/B/BSTimer.h>
#include <RE/E/EXTERIOR_DATA.h>
#include <RE/G/GridCellArray.h>
#include <RE/P/PlayerCharacter.h>
#include <RE/P/ProcessLists.h>
#include <RE/T/TES.h>
#include <RE/T/TESObjectCELL.h>
#include <RE/T/TESObjectLAND.h>
#include <RE/T/TESWaterForm.h>
#include <RE/T/TESWaterReflections.h>
#include <RE/T/TESWaterSystem.h>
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
#include "Render/FrameProfiler.h"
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

		constexpr const wchar_t* kWaveCsPath =
			L"Data\\Shaders\\FO4\\WaterEffects\\WaterWaveCS.hlsl";
		constexpr const wchar_t* kHydroCsPath =
			L"Data\\Shaders\\FO4\\WaterEffects\\WaterHydroCS.hlsl";
		constexpr const wchar_t* kRipplesCsPath =
			L"Data\\Shaders\\FO4\\WaterEffects\\WaterRipplesCS.hlsl";
		constexpr const wchar_t* kSplashesShaderPath =
			L"Data\\Shaders\\FO4\\WaterEffects\\WaterSplashes.hlsl";
		constexpr const wchar_t* kWaterShaderPath =
			L"Data\\Shaders\\Water.hlsl";
		constexpr const wchar_t* kAssetSplashFoamPath =
			L"Data\\Shaders\\FO4\\WaterEffects\\Assets\\WaterSplashFoam.dds";
		constexpr const wchar_t* kAssetSplashFlipbookPath =
			L"Data\\Shaders\\FO4\\WaterEffects\\Assets\\WaterSplashFlipbook.dds";
		constexpr const wchar_t* kAssetSplashDropPath =
			L"Data\\Shaders\\FO4\\WaterEffects\\Assets\\WaterSplashDrop.dds";
		constexpr UINT kSplashGridDim = 112u;
		constexpr float kSplashCellMeters = 0.55f;
		constexpr UINT kHydroResolution = 512u;
		constexpr UINT kRippleResolution = 512u;
		constexpr float kRippleWorldSizeM = 24.0f;
		constexpr float kRippleWorldSizeUnits = kRippleWorldSizeM * 70.0f;
		constexpr float kRippleTexelMeters = kRippleWorldSizeM / static_cast<float>(kRippleResolution);
		constexpr float kRippleTexelUnits = kRippleWorldSizeUnits / static_cast<float>(kRippleResolution);
		constexpr float kRippleSubstepSec = 1.0f / 60.0f;
		constexpr std::uint32_t kMaxRippleSubsteps = 3u;
		constexpr float kUnitsToMeters = 1.0f / 70.0f;
		// Must match WaterWaveCS.hlsl kWavePeriodSec (Tessendorf 2001 exact frequency quantization period).
		constexpr double kWavePeriodSec = 2000.0;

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
		constexpr const wchar_t* kAssetRiverDetailWavePath =
			L"Data\\Shaders\\FO4\\WaterEffects\\Assets\\WaterRiverDetailWave.dds";
		constexpr const wchar_t* kAssetRiverFoamNshPath =
			L"Data\\Shaders\\FO4\\WaterEffects\\Assets\\WaterRiverFoamNSH.dds";
		constexpr UINT kWaveResolution = 512u;
		constexpr UINT kWaveCascades = 2u;
		constexpr UINT kSubPatchInstances = 4u;  // 2x2 exact binary barycentric sub-patch subdivision (58.5 m -> 29.25 m / 64 = 0.457 m)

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
		// Heap-allocated intentional leak-on-exit singleton: prevents ~WaterFftD3D12() from
		// waiting on D3D12 fences or locking DeferredRelease under LdrpLoaderLock during ExitProcess / OG qqq.
		static auto* instance = new WaterEffects();
		return instance;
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
		constexpr ui::Collapsible closed{};
		if (const ui::Section section{ "water-ocean-waves", i18n::Tr("Ocean, Waves & Interaction", "海洋、浪花与水体交互") }; section) {
			field(&Settings::dynamicWaves, { .label = i18n::Tr("Dynamic waves", "动态水面波浪") });
			field(&Settings::asyncComputeWaves, { .label = i18n::Tr("D3D12 AsyncCompute FFT waves", "D3D12 异步计算海浪 FFT") });
			field(&Settings::oceanDisplacement, { .label = i18n::Tr("3D ocean wave displacement", "3D 海洋立体起伏") });
			field(&Settings::waterFoam, { .label = i18n::Tr("Wave & obstacle foam", "浪尖与礁石泡沫") });
			field(&Settings::shorelineWaves, { .label = i18n::Tr("3D shoreline breaking waves", "3D 海岸碎浪") });
			field(&Settings::interactiveRipples, { .label = i18n::Tr("Interactive wading ripples", "角色涉水交互涟漪") });
		}
		if (const ui::Section section{ "water-rivers-splashes", i18n::Tr("Rivers, Flow & Splashes", "河流流动与水花粒子") }; section) {
			field(&Settings::waterFlow, { .label = i18n::Tr("Physical flowmap advection", "全图物理流向平流") });
			field(&Settings::fluidRiverSurface, { .label = i18n::Tr("Clear river surface & rapids", "清澈溪流法线与急流") });
			field(&Settings::fluidRiverOpticsFoam, { .label = i18n::Tr("River depth optics & foam", "河流深度光学与泡沫") });
			field(&Settings::waterSplashes, { .label = i18n::Tr("3D GPU water splash particles", "3D 急流水花飞溅粒子") });
		}
		if (const ui::Section section{ "water-advanced", i18n::Tr("Advanced Surface Tuning", "高级表面参数"), closed }; section) {
			field(&Settings::normalMipBias, { .label = i18n::Tr("Normal mip bias", "水面法线 Mip 偏移"), .format = "%.1f" });
		}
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
			L->info("WaterEffects: registered vanilla shoreline wave/foam suppression filter (active only when 3D ShorelineWaves, Cnoidal LUT, and open-sea HydroMap are ready).");
		} else {
			L->warn("WaterEffects: failed to register vanilla shoreline wave/foam suppression filter.");
		}

		if (cs::engine::RegisterPreImagespace(
				*this, [this] { OnPreImagespace(); }, cs::engine::HookPriority::Early)) {
			L->info("WaterEffects: registered PreImagespace hook for Stage R5B GPU 3D Water Splashes.");
		} else {
			L->warn("WaterEffects: failed to register PreImagespace hook; GPU 3D Water Splashes unavailable.");
		}

		// Phase P5-A (V-3): When PhysicalWater + DynamicCubemaps are active outdoors, Water.hlsl forces
		// reflectionAmount = 0 and never reads vanilla TESWaterReflections cubemaps -> skip ClickCubeMap (2 faces/frame).
		if (cs::engine::RegisterPreWaterUpdate(
				*this,
				[this] {
					if (!IsEnabled())
						return;
					const auto* dc = DynamicCubemaps::GetSingleton();
					if (!dc || !dc->IsEnabled() || !dc->GetReflectionsSRV())
						return;
					const auto* tes = RE::TES::GetSingleton();
					if (!tes || tes->interiorCell)
						return;
					auto* waterSystem = RE::TESWaterSystem::GetSingleton();
					if (!waterSystem)
						return;
					for (auto& reflection : waterSystem->reflections) {
						if (reflection && reflection->flags.any(RE::TESWaterReflections::Flags::kDynamicCubemap)) {
							reflection->flags.set(RE::TESWaterReflections::Flags::kDontUpdate);
						}
					}
				},
				cs::engine::HookPriority::Default)) {
			L->info("WaterEffects: registered PreWaterUpdate hook to skip unused vanilla water cubemap faces (Phase P5-A V-3).");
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
		if (!a_device) {
			a_error = "no D3D11 device";
			return false;
		}

		// Caustics texture comes solely from optional WaterCausticsEW.dds (loaded lazily in
		// EnsureW3AssetResources); when absent, t65 binds nullptr so WaterEffectsConsumer falls back cleanly to 1.0 (P1-12).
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
			_causticsSampler = nullptr;
			SetValidationDetail(error);
			L->error("Water caustics sampler failed: {}", error);
			return;
		}
		_resourcesReady.store(true, std::memory_order_release);
		L->info("Water caustics sampler ready.");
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
		if (a_context) {
			_waveFftD3D12.PublishToD3D11(
				a_context, _waveDisplacement.texture.get(), _waveDerivatives.texture.get(), _waveFoam[_waveFoamIndex].texture.get());
		}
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
		auto* texture = (_causticsEWReady.load(std::memory_order_acquire) && _causticsEWSrv) ? _causticsEWSrv.get() : nullptr;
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

	void WaterEffects::UpdateVramBytes() noexcept
	{
		std::uint64_t total = 0ull;
		if (_waveResourcesReady.load(std::memory_order_acquire)) {
			const std::uint64_t wavePx = static_cast<std::uint64_t>(kWaveResolution) * kWaveResolution * kWaveCascades;
			// H0 + Spec + Ping (3x RGBA16F, 1 mip) + Disp + Deriv (2x RGBA16F, mip chain) + Foam[2] (2x RG16F, mip chain)
			total += wavePx * (3ull * 8ull) + (wavePx * (2ull * 8ull + 2ull * 4ull) * 4ull / 3ull);
		}
		if (_hydroResourcesReady.load(std::memory_order_acquire)) {
			const std::uint64_t hPx = static_cast<std::uint64_t>(kHydroResolution) * kHydroResolution;
			// input(RGBA32F=16) + JFA[2](RG16F=8) + Temp+Map+Flow[2](4x RGBA16F=32) + 6-lvl MG (RG16F+2xR32F=12 * 4/3)
			total += hPx * (16ull + 8ull + 32ull) + (hPx * 12ull * 4ull / 3ull);
		}
		if (_rippleResourcesReady.load(std::memory_order_acquire)) {
			total += 3ull * static_cast<std::uint64_t>(kRippleResolution) * kRippleResolution * 8ull;
		}
		if (_splashResourcesReady.load(std::memory_order_acquire)) {
			total += static_cast<std::uint64_t>(we::kMaxWaterSplashInstances) * (64ull + 48ull);
		}
		for (const auto& slot : _waterDepthSlots) {
			if (slot.texture && slot.width > 0u && slot.height > 0u) {
				total += static_cast<std::uint64_t>(slot.width) * static_cast<std::uint64_t>(slot.height) * 4ull;
			}
		}
		_allocatedVramBytes.store(total, std::memory_order_relaxed);
	}

	bool WaterEffects::CanBind() const noexcept
	{
		return _injectionsOperational.load(std::memory_order_acquire) && IsEnabled() && _resourcesReady.load(std::memory_order_acquire) && _causticsSampler;
	}

	bool WaterEffects::ShouldSuppressVanillaShoreWave(
		const RE::BSEffectShaderProperty* a_property,
		const RE::BSGeometry* a_geometry) const noexcept
	{
		// Only suppress vanilla 2D coastal wave/foam meshes when their 3D physical Cnoidal shoreline replacement
		// is actually active and ready in an open-sea region (P1-10).
		if (!CanBind() || !_settings.shorelineWaves ||
			!_cnoidalLutReady.load(std::memory_order_acquire) ||
			!_hydroReady.load(std::memory_order_acquire) ||
			_hydroRegionalMaxFetch <= 0.05f) {
			return false;
		}

		// Cache interned BSFixedString pointers per thread to avoid repeating substring scans on every effect draw (P2-14).
		thread_local std::unordered_map<const char*, bool> s_matchCache;

		auto matchNode = [this](const RE::NiAVObject* a_obj) noexcept -> bool {
			if (!a_obj)
				return false;
			const char* rawName = a_obj->name.c_str();
			if (!rawName || !*rawName)
				return false;
			bool matched = false;
			if (const auto it = s_matchCache.find(rawName); it != s_matchCache.end()) {
				matched = it->second;
			} else {
				if (s_matchCache.size() > 4096u)
					s_matchCache.clear();
				matched = IsVanillaShoreWaveNodeName(rawName);
				s_matchCache.emplace(rawName, matched);
			}
			if (!matched)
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
		_rippleShadersDirty.store(true, std::memory_order_release);
		_splashShadersDirty.store(true, std::memory_order_release);
		_hydroForceRebuild = true;
		_rippleForceClear = true;
		_waveInitFailed = false;
		_hydroInitFailed = false;
		_rippleInitFailed = false;
		_splashInitFailed = false;
		if (!_settings.dynamicWaves && !_settings.waterFlow && !_settings.oceanDisplacement &&
			!_settings.waterFoam && !_settings.shorelineWaves && !_settings.interactiveRipples && !_settings.waterSplashes)
			return true;
		if (_settings.dynamicWaves || _settings.waterFlow || _settings.oceanDisplacement || _settings.waterFoam || _settings.shorelineWaves) {
			if (!CompileWaveShaders()) {
				a_error = "WaterWaveCS.hlsl compile failed";
				return false;
			}
			if (_waveFftD3D12.IsAllocated()) {
				(void)_waveFftD3D12.ReloadShaders(&a_error);
			}
			if (!CompileHydroShaders()) {
				a_error = "WaterHydroCS.hlsl compile failed";
				return false;
			}
		}
		if (_settings.interactiveRipples) {
			if (!CompileRippleShaders()) {
				a_error = "WaterRipplesCS.hlsl compile failed";
				return false;
			}
		}
		if (_settings.waterSplashes) {
			if (!CompileSplashShaders()) {
				a_error = "WaterSplashes.hlsl compile failed";
				return false;
			}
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
		cbDesc.ByteWidth = sizeof(we::WaterWaveCBData);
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
		UpdateVramBytes();
		L->info("WaterEffects: {}-slice {}x{} full-spectrum GPU FFT wave & foam resources ready.", kWaveCascades, kWaveResolution, kWaveResolution);
		EnsureSurfaceAssetResources(a_device);
		EnsureW3AssetResources(a_device);
		EnsureRiverAssetResources(a_device);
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
			L->warn("WaterEffects: optional ocean surface assets missing under Data\\Shaders\\FO4\\WaterEffects\\Assets; running pure FFT fallback.");
			return false;
		}
		_surfaceAssetsReady.store(true, std::memory_order_release);
		L->info("WaterEffects: loaded ocean surface assets (DetailNormals, VoronoiLut, SeaCurrentNoise, WindNoise).");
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
		L->info("WaterEffects: W3 ocean assets loaded (FoamTile={}, CnoidalLut={}, CausticsEW={}).",
			_foamTileReady.load(std::memory_order_acquire),
			_cnoidalLutReady.load(std::memory_order_acquire),
			_causticsEWReady.load(std::memory_order_acquire));
		if (!_causticsEWReady.load(std::memory_order_acquire)) {
			L->warn("WaterEffects: caustics asset not found (Data\\Shaders\\FO4\\WaterEffects\\Assets\\WaterCausticsEW.dds); caustics disabled.");
		}
		return _foamTileReady.load(std::memory_order_acquire) ||
		       _cnoidalLutReady.load(std::memory_order_acquire) ||
		       _causticsEWReady.load(std::memory_order_acquire);
	}

	bool WaterEffects::EnsureRiverAssetResources(ID3D11Device* a_device)
	{
		if (_riverAssetsAttempted)
			return _riverDetailWaveReady.load(std::memory_order_acquire) ||
			       _riverFoamNshReady.load(std::memory_order_acquire);
		if (!a_device)
			return false;
		_riverAssetsAttempted = true;

		auto loadOptional = [&](const wchar_t* a_path, const char* a_debugName, winrt::com_ptr<ID3D11ShaderResourceView>& a_outSrv, std::atomic_bool& a_outReady, const char* a_label) {
			DirectX::ScratchImage img;
			DirectX::TexMetadata meta{};
			if (SUCCEEDED(DirectX::LoadFromDDSFile(a_path, DirectX::DDS_FLAGS_NONE, &meta, img)) &&
				SUCCEEDED(DirectX::CreateShaderResourceView(a_device, img.GetImages(), img.GetImageCount(), meta, a_outSrv.put()))) {
				cs::render::annotation::SetName(a_outSrv.get(), a_debugName);
				a_outReady.store(true, std::memory_order_release);
				L->info("WaterEffects: loaded river asset {} ({}x{}, {} mips).",
					a_label, meta.width, meta.height, meta.mipLevels);
				return true;
			}
			a_outSrv = nullptr;
			a_outReady.store(false, std::memory_order_release);
			L->warn("WaterEffects: optional river asset {} not found under Data\\Shaders\\FO4\\WaterEffects\\Assets; river path will fall back cleanly.", a_label);
			return false;
		};

		const bool detailOk = loadOptional(kAssetRiverDetailWavePath, "WaterEffects/RiverDetailWave.SRV", _riverDetailWaveSrv, _riverDetailWaveReady, "WaterRiverDetailWave.dds");
		const bool foamOk = loadOptional(kAssetRiverFoamNshPath, "WaterEffects/RiverFoamNSH.SRV", _riverFoamNshSrv, _riverFoamNshReady, "WaterRiverFoamNSH.dds");
		return detailOk || foamOk;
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
			// Stage W4A: WeatherCore Layer 2 physical telemetry -> empirical marine sea-state & inland chop indices
			// (estimates bridging WeatherCore's global land windSpeed [1.96..9.78 m/s] to open-ocean swell regimes;
			// desc.authoredSky is strictly excluded as a non-physical rendering flag; full WaterCore marine-wind
			// decoupling is deferred to the WaterCore phase).
			const float rainActive = std::clamp(std::max(dyn.rainIntensity, dyn.rainRippleRate), 0.0f, 1.0f);
			const float meanWind = std::max(desc.windSpeed, 0.0f);
			const float windNorm = std::clamp((meanWind - 2.5f) / 7.0f, 0.0f, 1.0f);
			const float dryFogCalm = std::clamp((desc.fogLayerExtinction * (1.0f - rainActive)) / 1.6f, 0.0f, 1.0f);
			const float wetMistDamp = std::clamp((desc.fogLayerExtinction * rainActive) / 1.4f, 0.0f, 1.0f);
			const float overcastFront =
				std::clamp((desc.lowCoverage - 0.30f) / 0.65f, 0.0f, 1.0f) *
				(1.0f - dryFogCalm) * (1.0f - rainActive);
			const float rainSquall = rainActive * (0.40f + 0.36f * windNorm) * (1.0f - 0.35f * wetMistDamp);
			const float gust = std::clamp(dyn.gustFactor, 0.0f, 1.0f);
			const float puddleRunoff = std::clamp(dyn.puddleWetness, 0.0f, 1.0f);

			const float oceanBase = (0.27f + 0.19f * windNorm) * (1.0f - 0.82f * dryFogCalm);
			targetOceanSea = std::clamp(oceanBase + 0.26f * overcastFront + rainSquall, 0.04f, 1.0f);
			targetRiverChop = std::clamp(
				(0.16f + 0.24f * windNorm + 0.30f * overcastFront + 0.44f * rainActive * (1.0f - 0.25f * wetMistDamp) +
					0.16f * gust) *
					(1.0f - 0.86f * dryFogCalm),
				0.02f, 1.0f);
			targetRiverFlow = std::clamp(
				0.98f - 0.18f * dryFogCalm + 0.12f * overcastFront + 0.34f * rainActive + 0.22f * puddleRunoff,
				0.78f, 1.65f);
			targetRainImpact = rainActive;
		}

		const auto* timer = RE::BSTimer::GetSingleton();
		const float dt = (timer && !frameState.paused && !frameState.worldFrozen) ? std::clamp(timer->delta, 0.0f, 0.25f) : 0.0f;
		// Snap only on first frame or world-anchored resets (never snap during pause / dt == 0, P2-5).
		const bool snap = !_weatherStateInitialized || frameState.HasReset(cs::render::kWorldAnchoredResets);
		if (snap) {
			_oceanSeaState = targetOceanSea;
			_riverWindChop = targetRiverChop;
			_riverFlowScale = targetRiverFlow;
			_rainImpact = targetRainImpact;
			_weatherStateInitialized = true;
			if (frameState.HasReset(cs::render::kWorldAnchoredResets)) {
				_waveFoamNeedsClear = true;
			}
		} else if (dt > 0.0f) {
			auto damp = [dt](float a_cur, float a_target, float a_tauSec) noexcept {
				const float alpha = 1.0f - std::exp(-dt / a_tauSec);
				return a_cur + (a_target - a_cur) * alpha;
			};
			// Temporal smoothing time constants (estimates chosen for smooth interactive weather transitions).
			_oceanSeaState = damp(_oceanSeaState, targetOceanSea, 2.5f);
			_riverWindChop = damp(_riverWindChop, targetRiverChop, 1.0f);
			_riverFlowScale = damp(_riverFlowScale, targetRiverFlow, 3.0f);
			_rainImpact = damp(_rainImpact, targetRainImpact, 0.35f);
		}
	}

	void WaterEffects::UpdateWaves(ID3D11DeviceContext* a_context)
	{
		_asyncWaveActiveThisFrame = false;
		if (!_settings.asyncComputeWaves && _waveFftD3D12.IsAllocated()) {
			_waveFftD3D12.ReleaseAll();
			_waveSpectrumDirty = true;
			_waveFoamNeedsClear = true;
		}
		if (!a_context)
			return;

		const bool tryAsyncD3D12 = _settings.asyncComputeWaves && we::WaterFftD3D12::IsSupported();
		if (!EnsureWaveResources(GetDevice()))
			return;

		UpdateWeatherState();

		const std::uint32_t frameNum = cs::engine::GetFrameCount();
		if (frameNum != _lastWaveFrame) {
			_lastWaveFrame = frameNum;
			const auto frameState = cs::render::GetFrameState();
			const auto* timer = RE::BSTimer::GetSingleton();
			// Share identical pause / world-freeze clock gating with UpdateWeatherState (P2-5).
			const float dt = (timer && !frameState.paused && !frameState.worldFrozen) ? std::clamp(timer->delta, 0.0f, 0.1f) : 0.0f;
			_lastWaveDt = dt;
			_waveTimeSec += static_cast<double>(dt);
		} else {
			_lastWaveDt = 0.0f;
		}

		const auto dyn = cs::weather::CurrentDynamicState();
		const float rawWind = std::hypot(dyn.windVelX, dyn.windVelY);
		// Empirical sea-state -> effective marine wind speed (estimate matching signed-off W4A CalmLake -> StormySea swells).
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

		// Phase P5-D (C-8): When paused/frozen (dt == 0) with clean spectrum & valid wave outputs, reuse existing
		// displacement/derivatives/foam buffers with zero FFT compute & GenerateMips cost!
		const bool foamUpToDate = (!_settings.waterFoam && _waveFoamNeedsClear) ||
		                          (_settings.waterFoam && !_waveFoamNeedsClear && _activeWaveFoamSrv != nullptr);
		if (_lastWaveDt <= 0.0f && !_waveSpectrumDirty && foamUpToDate &&
			_activeWaveDispSrv != nullptr && _activeWaveDerivSrv != nullptr) {
			cs::render::profiling::MarkPassSkipped("WaterEffects::FFT_Waves_512");
			return;
		}

		// Stage W3A + W4A: 2-slice 512x512 FFT (Slice 0 = 64.0 m ocean, Slice 1 = 11.3 m glitter/river).
		const float chop = InterpSeaState4(sea, 0.80f, 1.15f, 1.21f, 1.26f);
		const float normalStrength = std::lerp(0.76f, 1.08f, sea);
		we::WaterWaveCBData cbData{};
		cbData.windAndTime[0] = windSpeed;
		cbData.windAndTime[1] = windDirX;
		cbData.windAndTime[2] = windDirY;
		cbData.windAndTime[3] = static_cast<float>(std::fmod(_waveTimeSec, kWavePeriodSec));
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
		// Sea-state-interpolated persistent open-ocean whitecap decay (calm -> gentle 0.95 -> storm 0.97).
		cbData.foamParams[0] = _lastWaveDt;
		cbData.foamParams[1] = sea;
		cbData.foamParams[2] = std::lerp(0.938f, 0.976f, sea);
		cbData.foamParams[3] = 0.0f;

		// Phase D3-B: True D3D12 AsyncComputeQueue SM6.6 FP16-LDS FFT (zero JoinD3D11 flush, overlapped with deferred frame).
		if (tryAsyncD3D12) {
			if (_waveFftD3D12.DispatchAsync(
					cbData, _waveSpectrumDirty, _settings.waterFoam, _waveFoamNeedsClear)) {
				_waveSpectrumDirty = false;
				_waveFoamNeedsClear = !_settings.waterFoam;
				_activeWaveDispSrv = _waveDisplacement.srv.get();
				_activeWaveDerivSrv = _waveDerivatives.srv.get();
				_activeWaveFoamSrv = (_settings.waterFoam && _waveFoam[_waveFoamIndex].srv) ? _waveFoam[_waveFoamIndex].srv.get() : nullptr;
				_asyncWaveActiveThisFrame = true;
				cs::render::profiling::MarkPassSkipped("WaterEffects::FFT_Waves_512");
				return;
			}
		}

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
		_activeWaveDispSrv = _waveDisplacement.srv.get();
		_activeWaveDerivSrv = _waveDerivatives.srv.get();
		_activeWaveFoamSrv = (_settings.waterFoam && _waveFoam[_waveFoamIndex].srv) ? _waveFoam[_waveFoamIndex].srv.get() : nullptr;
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
		auto mgInitCS = compile("CS_HYDRO_MG_INIT", "WaterEffects/HydroMgInit.CS");
		auto mgRestrictCoeffCS = compile("CS_HYDRO_MG_RESTRICT_COEFF", "WaterEffects/HydroMgRestrictCoeff.CS");
		auto mgSmoothCS = compile("CS_HYDRO_MG_SMOOTH", "WaterEffects/HydroMgSmooth.CS");
		auto mgResRestrictCS = compile("CS_HYDRO_MG_RESIDUAL_RESTRICT", "WaterEffects/HydroMgResidualRestrict.CS");
		auto mgProlongCS = compile("CS_HYDRO_MG_PROLONGATE", "WaterEffects/HydroMgProlongate.CS");
		auto flowInitCS = compile("CS_HYDRO_FLOW_INIT", "WaterEffects/HydroFlowInit.CS");
		auto flowSmoothCS = compile("CS_HYDRO_FLOW_SMOOTH", "WaterEffects/HydroFlowSmooth.CS");
		auto foamAdvectCS = compile("CS_HYDRO_FOAM_ADVECT", "WaterEffects/HydroFoamAdvect.CS");
		if (!seedCS || !jfaCS || !distCS || !normCS || !mgInitCS || !mgRestrictCoeffCS || !mgSmoothCS ||
			!mgResRestrictCS || !mgProlongCS || !flowInitCS || !flowSmoothCS || !foamAdvectCS)
			return false;

		_hydroSeedCS = std::move(seedCS);
		_hydroJfaCS = std::move(jfaCS);
		_hydroDistFetchCS = std::move(distCS);
		_hydroNormalPackCS = std::move(normCS);
		_hydroMgInitCS = std::move(mgInitCS);
		_hydroMgRestrictCoeffCS = std::move(mgRestrictCoeffCS);
		_hydroMgSmoothCS = std::move(mgSmoothCS);
		_hydroMgResidualRestrictCS = std::move(mgResRestrictCS);
		_hydroMgProlongateCS = std::move(mgProlongCS);
		_hydroFlowInitCS = std::move(flowInitCS);
		_hydroFlowSmoothCS = std::move(flowSmoothCS);
		_hydroFoamAdvectCS = std::move(foamAdvectCS);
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
		cbDesc.ByteWidth = sizeof(we::WaterHydroCBData);
		cbDesc.Usage = D3D11_USAGE_DYNAMIC;
		cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(a_device->CreateBuffer(&cbDesc, nullptr, _hydroCB.put()))) {
			_hydroInitFailed = true;
			return false;
		}
		cs::render::annotation::SetName(_hydroCB.get(), "WaterEffects/HydroParams.CB");

		auto createTex2DSize = [&](UINT a_size, DXGI_FORMAT a_fmt, bool a_needUav, WaveTextureArray& a_out, const char* a_name) -> bool {
			D3D11_TEXTURE2D_DESC td{};
			td.Width = a_size;
			td.Height = a_size;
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
		auto createTex2D = [&](DXGI_FORMAT a_fmt, bool a_needUav, WaveTextureArray& a_out, const char* a_name) -> bool {
			return createTex2DSize(kHydroResolution, a_fmt, a_needUav, a_out, a_name);
		};

		if (!createTex2D(DXGI_FORMAT_R32G32B32A32_FLOAT, false, _hydroInput, "WaterEffects/HydroInput") ||
			!createTex2D(DXGI_FORMAT_R16G16_FLOAT, true, _hydroJfa[0], "WaterEffects/HydroJFA0") ||
			!createTex2D(DXGI_FORMAT_R16G16_FLOAT, true, _hydroJfa[1], "WaterEffects/HydroJFA1") ||
			!createTex2D(DXGI_FORMAT_R16G16B16A16_FLOAT, true, _hydroTemp, "WaterEffects/HydroTemp") ||
			!createTex2D(DXGI_FORMAT_R16G16B16A16_FLOAT, true, _hydroMap, "WaterEffects/WaterHydroMap") ||
			!createTex2D(DXGI_FORMAT_R16G16B16A16_FLOAT, true, _hydroFlow[0], "WaterEffects/WaterFlowMap0") ||
			!createTex2D(DXGI_FORMAT_R16G16B16A16_FLOAT, true, _hydroFlow[1], "WaterEffects/WaterFlowMap1")) {
			L->error("WaterEffects: failed to create {}x{} WaterHydroMap/WaterFlowMap GPU textures.", kHydroResolution, kHydroResolution);
			_hydroInitFailed = true;
			return false;
		}

		for (std::uint32_t lvl = 0u; lvl < kHydroMgLevels; ++lvl) {
			const UINT lvlSize = kHydroResolution >> lvl;
			if (!createTex2DSize(lvlSize, DXGI_FORMAT_R16G16_FLOAT, true, _hydroMgCoeff[lvl], "WaterEffects/HydroMgCoeff") ||
				!createTex2DSize(lvlSize, DXGI_FORMAT_R32_FLOAT, true, _hydroMgPhi[lvl], "WaterEffects/HydroMgPhi") ||
				!createTex2DSize(lvlSize, DXGI_FORMAT_R32_FLOAT, true, _hydroMgRhs[lvl], "WaterEffects/HydroMgRhs")) {
				L->error("WaterEffects: failed to create Multigrid level {} ({}x{}) GPU textures.", lvl, lvlSize, lvlSize);
				_hydroInitFailed = true;
				return false;
			}
		}

		_hydroResourcesReady.store(true, std::memory_order_release);
		UpdateVramBytes();
		L->info("WaterEffects: {}x{} world-space WaterHydroMap & River WaterFlowMap (RGBA16F) GPU resources ready.", kHydroResolution, kHydroResolution);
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
		// Runs on the main render thread inside Prepass() synchronously with FO4's loaded TES gridCells.
		if (!_hydroForceRebuild && _hydroReady.load(std::memory_order_acquire) &&
			gridX == _hydroLastGridX && gridY == _hydroLastGridY &&
			worldId == _hydroLastWorldId && landMask == _hydroLastLandMask) {
			return;
		}

		const auto worldGrid = _hydroCache.GetWorldGrid(tes->worldSpace);
		if (!worldGrid) {
			_hydroReady.store(false, std::memory_order_release);
			return;
		}

		// Per-cell cache values over 5x5 + 1-cell border (7x7) for seamless bilinear macro fetch & geodesic potential sampling.
		std::array<float, 49> cellFetch7{};
		std::array<float, 49> cellGeoPot7{};
		std::array<float, 49> cellHasFlow7{};
		cellFetch7.fill(0.0f);
		cellGeoPot7.fill(0.0f);
		cellHasFlow7.fill(0.0f);
		float regionalMaxFetch = 0.0f;

		for (int dy = -3; dy <= 3; ++dy) {
			for (int dx = -3; dx <= 3; ++dx) {
				const auto i7 = static_cast<std::size_t>((dy + 3) * 7 + (dx + 3));
				we::HydroCellRecord rec{};
				if (worldGrid->Lookup(gridX + dx, gridY + dy, rec)) {
					const float f = static_cast<float>(rec.openSeaFetch) / 255.0f;
					cellFetch7[i7] = f;
					if (rec.geoPotential >= 0.0f) {
						cellGeoPot7[i7] = rec.geoPotential;
						cellHasFlow7[i7] = 1.0f;
					}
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

		// Wet-weighted bilinear geodesic potential lookup so dry neighboring cells never dilute narrow 1-cell creeks.
		auto sampleGeoPot7x7 = [&](float a_cx, float a_cy, float& a_outPhi, float& a_outHasFlow) noexcept {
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
			float sPhi = 0.0f;
			float sw = 0.0f;
			for (int k = 0; k < 4; ++k) {
				const float w = bw[k] * cellHasFlow7[idx[k]];
				sPhi += cellGeoPot7[idx[k]] * w;
				sw += w;
			}
			if (sw > 0.05f) {
				a_outPhi = sPhi / sw;
				a_outHasFlow = 1.0f;
			} else {
				a_outPhi = 0.0f;
				a_outHasFlow = 0.0f;
			}
		};

		// Hoist per-cell water height & LAND pointers out of the 65,536-texel loop (25 queries instead of 65,536, P2-14).
		std::array<float, 25> cellWaterZ{};
		std::array<bool, 25> cellHasValidWater{};
		std::array<bool, 25> cellHasNoLand{};
		std::array<const RE::TESObjectLAND::LoadedLandData*, 25> cellLandData{};
		for (std::size_t idx = 0; idx < 25; ++idx) {
			const auto* cell = cells5x5[idx];
			if (!cell)
				continue;
			const float wz = cell->GetExteriorWaterHeight();
			if (std::isfinite(wz) && wz > -1.0e6f && wz < 50000.0f) {
				cellWaterZ[idx] = wz;
				cellHasValidWater[idx] = true;
				if (!cell->cellLand) {
					cellHasNoLand[idx] = true;
				} else {
					cellLandData[idx] = cell->cellLand->loadedData;
				}
			}
		}

		// Pack 256x256 CPU input buffer: R=signedWaterDepthM, G=cellOpenSeaFetch, BA=macroDownstreamXY.
		// Sentinel depths (-10 m dry/missing cell, +12 m deep ocean cell without LAND record) are conservative estimates.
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

				const auto cellIdx = static_cast<std::size_t>(tx + ty * 5);
				float signedDepthM = -10.0f;
				if (cellHasValidWater[cellIdx]) {
					if (cellHasNoLand[cellIdx]) {
						signedDepthM = 12.0f;
					} else if (const auto* landData = cellLandData[cellIdx]) {
						const float landZ = SampleLoadedLandWorldZ(*landData, localU, localV);
						signedDepthM = (cellWaterZ[cellIdx] - landZ) * kUnitsToMeters;
					}
				}

				const float fetchVal = sample7x7(cellFetch7, cx, cy);
				float macroPhi = 0.0f;
				float hasFlow = 0.0f;
				sampleGeoPot7x7(cx, cy, macroPhi, hasFlow);

				const auto outIdx = (static_cast<std::size_t>(py) * kHydroResolution + px) * 4u;
				s_cpuInput[outIdx + 0u] = signedDepthM;
				s_cpuInput[outIdx + 1u] = fetchVal;
				s_cpuInput[outIdx + 2u] = macroPhi;
				s_cpuInput[outIdx + 3u] = hasFlow;
			}
		}

		cs::render::annotation::ScopedEvent hydroEvt("WaterEffects::UpdateHydroMap");
		a_context->UpdateSubresource(
			_hydroInput.texture.get(), 0u, nullptr, s_cpuInput.data(), kHydroResolution * 16u, 0u);

		// Unbind PS/HS/DS hydro SRVs across all 3 slots (t113..t115) cleanly before writing UAVs (P2-2).
		ID3D11ShaderResourceView* null3[3]{ nullptr, nullptr, nullptr };
		ID3D11ShaderResourceView* null2[2]{ nullptr, nullptr };
		a_context->PSSetShaderResources(cs::render::kWaterHydroSlot.first, cs::render::kWaterHydroSlot.count, null3);
		a_context->HSSetShaderResources(cs::render::kWaterHydroSlot.first, cs::render::kWaterHydroSlot.count, null3);
		a_context->DSSetShaderResources(cs::render::kWaterHydroSlot.first, cs::render::kWaterHydroSlot.count, null3);

		const float baseTexelMeters = (5.0f * 4096.0f * kUnitsToMeters) / static_cast<float>(kHydroResolution);
		auto updateCBFull = [&](std::uint32_t a_gridSize, std::uint32_t a_stepOrParity, float a_texelMeters, float a_omega) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(a_context->Map(_hydroCB.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
				we::WaterHydroCBData cb{};
				cb.gridSize = a_gridSize;
				cb.jfaStep = a_stepOrParity;
				cb.texelMeters = a_texelMeters;
				cb.pad0 = a_omega;
				std::memcpy(mapped.pData, &cb, sizeof(cb));
				a_context->Unmap(_hydroCB.get(), 0u);
			}
		};
		auto updateCB = [&](std::uint32_t a_jfaStep) {
			updateCBFull(kHydroResolution, a_jfaStep, baseTexelMeters, 0.0f);
		};

		ID3D11Buffer* cb = _hydroCB.get();
		a_context->CSSetConstantBuffers(0u, 1u, &cb);
		const UINT groups = kHydroResolution / 8u;
		ID3D11ShaderResourceView* null4[4]{ nullptr, nullptr, nullptr, nullptr };
		ID3D11UnorderedAccessView* nullUav1[1]{ nullptr };
		ID3D11UnorderedAccessView* nullUav3[3]{ nullptr, nullptr, nullptr };
		auto* nullUav = nullUav1;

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

		// Pass 3c: Stage R5A 6-level GPU Geometric Multigrid Screened-Darcy Potential Flow Solver
		// Solves -div(c(h)*grad(phi)) + (c(h)/L_screen^2)*(phi - phi_macro) = 0 with exact d(phi)/dn = 0
		// on dry banks, islands, and sandbars (runs ONCE on cell transition, 0.00 ms/frame steady state).
		{
			updateCBFull(kHydroResolution, 0u, baseTexelMeters, 0.0f);
			ID3D11ShaderResourceView* srvs[2]{ _hydroInput.srv.get(), _hydroMap.srv.get() };
			ID3D11UnorderedAccessView* uavs[3]{ _hydroMgCoeff[0].uav.get(), _hydroMgPhi[0].uav.get(), _hydroMgRhs[0].uav.get() };
			a_context->CSSetShader(_hydroMgInitCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 2u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 3u, uavs, nullptr);
			a_context->Dispatch(groups, groups, 1u);
			a_context->CSSetUnorderedAccessViews(0u, 3u, nullUav3, nullptr);
			a_context->CSSetShaderResources(0u, 2u, null2);
		}

		// Build coarse conductance/pin pyramid (256 -> 128 -> 64 -> 32 -> 16)
		a_context->CSSetShader(_hydroMgRestrictCoeffCS.get(), nullptr, 0u);
		for (std::uint32_t lvl = 0u; lvl + 1u < kHydroMgLevels; ++lvl) {
			const UINT coarseN = kHydroResolution >> (lvl + 1u);
			const UINT cg = std::max(coarseN / 8u, 1u);
			updateCBFull(coarseN, 0u, baseTexelMeters * static_cast<float>(1u << (lvl + 1u)), 0.0f);
			ID3D11ShaderResourceView* srvs[1]{ _hydroMgCoeff[lvl].srv.get() };
			ID3D11UnorderedAccessView* uavs[1]{ _hydroMgCoeff[lvl + 1u].uav.get() };
			a_context->CSSetShaderResources(0u, 1u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			a_context->Dispatch(cg, cg, 1u);
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUav1, nullptr);
			a_context->CSSetShaderResources(0u, 1u, null2);
		}

		auto smoothLevel = [&](std::uint32_t a_lvl, int a_iters, float a_omega) {
			const UINT n = kHydroResolution >> a_lvl;
			const UINT g = std::max(n / 8u, 1u);
			const float dxM = baseTexelMeters * static_cast<float>(1u << a_lvl);
			ID3D11ShaderResourceView* srvs[2]{ _hydroMgCoeff[a_lvl].srv.get(), _hydroMgRhs[a_lvl].srv.get() };
			ID3D11UnorderedAccessView* uavs[1]{ _hydroMgPhi[a_lvl].uav.get() };
			a_context->CSSetShader(_hydroMgSmoothCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 2u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			for (int it = 0; it < a_iters; ++it) {
				updateCBFull(n, 0u, dxM, a_omega);
				a_context->Dispatch(g, g, 1u);
				updateCBFull(n, 1u, dxM, a_omega);
				a_context->Dispatch(g, g, 1u);
			}
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUav1, nullptr);
			a_context->CSSetShaderResources(0u, 2u, null2);
		};

		// 2 full Geometric Multigrid V-cycles -> <1e-5 residual across entire 292 m x 292 m domain
		for (int vcycle = 0; vcycle < 2; ++vcycle) {
			// Downward restriction arm: 512 -> 256 -> 128 -> 64 -> 32 -> 16
			for (std::uint32_t lvl = 0u; lvl + 1u < kHydroMgLevels; ++lvl) {
				smoothLevel(lvl, 6, 1.25f);
				const UINT coarseN = kHydroResolution >> (lvl + 1u);
				const UINT cg = std::max(coarseN / 8u, 1u);
				const float fineDxM = baseTexelMeters * static_cast<float>(1u << lvl);
				updateCBFull(coarseN, 0u, fineDxM, 0.0f);
				ID3D11ShaderResourceView* srvs[4]{
					_hydroMgCoeff[lvl].srv.get(),
					_hydroMgPhi[lvl].srv.get(),
					_hydroMgRhs[lvl].srv.get(),
					_hydroMgCoeff[lvl + 1u].srv.get()
				};
				ID3D11UnorderedAccessView* uavs[2]{ _hydroMgRhs[lvl + 1u].uav.get(), _hydroMgPhi[lvl + 1u].uav.get() };
				a_context->CSSetShader(_hydroMgResidualRestrictCS.get(), nullptr, 0u);
				a_context->CSSetShaderResources(0u, 4u, srvs);
				a_context->CSSetUnorderedAccessViews(0u, 2u, uavs, nullptr);
				a_context->Dispatch(cg, cg, 1u);
				a_context->CSSetUnorderedAccessViews(0u, 2u, nullUav3, nullptr);
				a_context->CSSetShaderResources(0u, 4u, null4);
			}

			// Exact coarse-grid solve on 16x16
			smoothLevel(kHydroMgLevels - 1u, 24, 1.25f);

			// Upward prolongation arm: 16 -> 32 -> 64 -> 128 -> 256 -> 512
			for (std::int32_t lvl = static_cast<std::int32_t>(kHydroMgLevels) - 2; lvl >= 0; --lvl) {
				const auto uLvl = static_cast<std::uint32_t>(lvl);
				const UINT fineN = kHydroResolution >> uLvl;
				const UINT fg = std::max(fineN / 8u, 1u);
				updateCBFull(fineN, 0u, baseTexelMeters * static_cast<float>(1u << uLvl), 0.0f);
				ID3D11ShaderResourceView* srvs[2]{ _hydroMgCoeff[uLvl].srv.get(), _hydroMgPhi[uLvl + 1u].srv.get() };
				ID3D11UnorderedAccessView* uavs[1]{ _hydroMgPhi[uLvl].uav.get() };
				a_context->CSSetShader(_hydroMgProlongateCS.get(), nullptr, 0u);
				a_context->CSSetShaderResources(0u, 2u, srvs);
				a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
				a_context->Dispatch(fg, fg, 1u);
				a_context->CSSetUnorderedAccessViews(0u, 1u, nullUav1, nullptr);
				a_context->CSSetShaderResources(0u, 2u, null2);

				smoothLevel(uLvl, 6, 1.25f);
			}
		}

		// Pass 4: Construct divergence-free River FlowMap from solved potential -grad(phi) -> _hydroFlow[0]
		updateCB(0u);
		{
			ID3D11ShaderResourceView* srvs[4]{ _hydroInput.srv.get(), _hydroMap.srv.get(), _hydroMgPhi[0].srv.get(), _hydroMgCoeff[0].srv.get() };
			ID3D11UnorderedAccessView* uavs[1]{ _hydroFlow[0].uav.get() };
			a_context->CSSetShader(_hydroFlowInitCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 4u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			a_context->Dispatch(groups, groups, 1u);
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUav1, nullptr);
			a_context->CSSetShaderResources(0u, 4u, null4);
		}

		// Pass 5: 2-iteration wet-only gentle smoothing + 1-texel shoreline apron extrapolation for clean bilinear filtering
		std::uint32_t flowSrc = 0u;
		a_context->CSSetShader(_hydroFlowSmoothCS.get(), nullptr, 0u);
		for (int iter = 0; iter < 2; ++iter) {
			const std::uint32_t flowDst = 1u - flowSrc;
			ID3D11ShaderResourceView* srvs[3]{ _hydroFlow[flowSrc].srv.get(), _hydroMap.srv.get(), _hydroInput.srv.get() };
			ID3D11UnorderedAccessView* uavs[1]{ _hydroFlow[flowDst].uav.get() };
			a_context->CSSetShaderResources(0u, 3u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			a_context->Dispatch(groups, groups, 1u);
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUav1, nullptr);
			a_context->CSSetShaderResources(0u, 3u, null3);
			flowSrc = flowDst;
		}

		// Pass 6: 16-iteration steady-state streamline foam advection -> WaterFlowMap (t114)
		a_context->CSSetShader(_hydroFoamAdvectCS.get(), nullptr, 0u);
		for (int iter = 0; iter < 16; ++iter) {
			const std::uint32_t flowDst = 1u - flowSrc;
			ID3D11ShaderResourceView* srvs[3]{ _hydroFlow[flowSrc].srv.get(), _hydroMap.srv.get(), _hydroInput.srv.get() };
			ID3D11UnorderedAccessView* uavs[1]{ _hydroFlow[flowDst].uav.get() };
			a_context->CSSetShaderResources(0u, 3u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			a_context->Dispatch(groups, groups, 1u);
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUav, nullptr);
			a_context->CSSetShaderResources(0u, 3u, null3);
			flowSrc = flowDst;
		}
		_hydroFlowIndex = flowSrc;

		ID3D11Buffer* nullCb = nullptr;
		a_context->CSSetConstantBuffers(0u, 1u, &nullCb);
		a_context->CSSetShader(nullptr, nullptr, 0u);

		_hydroOriginWorldX = static_cast<float>(gridX - 2) * 4096.0f;
		_hydroOriginWorldY = static_cast<float>(gridY - 2) * 4096.0f;
		_hydroRegionalMaxFetch = regionalMaxFetch;
		_hydroCellWaterZ = cellWaterZ;
		_hydroCellValidWater = cellHasValidWater;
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

	bool WaterEffects::CompileRippleShaders()
	{
		auto stepCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kRipplesCsPath, {}, "CS_RippleStep");
		auto resolveCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kRipplesCsPath, {}, "CS_RippleResolve");
		if (!stepCS || !resolveCS)
			return false;

		cs::render::annotation::SetName(stepCS.get(), "WaterEffects/RippleStep.CS");
		cs::render::annotation::SetName(resolveCS.get(), "WaterEffects/RippleResolve.CS");

		_rippleStepCS = std::move(stepCS);
		_rippleResolveCS = std::move(resolveCS);
		_rippleShadersDirty.store(false, std::memory_order_release);
		_rippleForceClear = true;
		return true;
	}

	bool WaterEffects::EnsureRippleResources(ID3D11Device* a_device)
	{
		if (!a_device || _rippleInitFailed)
			return false;

		if (_rippleShadersDirty.load(std::memory_order_acquire)) {
			if (!CompileRippleShaders()) {
				L->error("WaterEffects: failed to compile WaterRipplesCS.hlsl; interactive ripples disabled.");
				_rippleInitFailed = true;
				return false;
			}
		}

		if (_rippleResourcesReady.load(std::memory_order_acquire))
			return true;

		D3D11_BUFFER_DESC cbDesc{};
		cbDesc.ByteWidth = sizeof(we::WaterRippleCBData);
		cbDesc.Usage = D3D11_USAGE_DYNAMIC;
		cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(a_device->CreateBuffer(&cbDesc, nullptr, _rippleCB.put()))) {
			_rippleInitFailed = true;
			return false;
		}
		cs::render::annotation::SetName(_rippleCB.get(), "WaterEffects/RippleParams.CB");

		auto createRippleTex = [&](WaveTextureArray& a_out, const char* a_name) -> bool {
			D3D11_TEXTURE2D_DESC td{};
			td.Width = kRippleResolution;
			td.Height = kRippleResolution;
			td.MipLevels = 1u;
			td.ArraySize = 1u;
			td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			td.SampleDesc.Count = 1u;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			if (FAILED(a_device->CreateTexture2D(&td, nullptr, a_out.texture.put())))
				return false;
			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = td.Format;
			sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			sd.Texture2D.MipLevels = 1u;
			if (FAILED(a_device->CreateShaderResourceView(a_out.texture.get(), &sd, a_out.srv.put())))
				return false;
			D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
			ud.Format = td.Format;
			ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			if (FAILED(a_device->CreateUnorderedAccessView(a_out.texture.get(), &ud, a_out.uav.put())))
				return false;
			cs::render::annotation::SetName(a_out.texture.get(), a_name);
			return true;
		};

		if (!createRippleTex(_rippleState[0], "WaterEffects/RippleState0") ||
			!createRippleTex(_rippleState[1], "WaterEffects/RippleState1") ||
			!createRippleTex(_rippleOutput, "WaterEffects/WaterInteractionMap")) {
			L->error("WaterEffects: failed to create 512x512 WaterInteractionMap GPU textures.");
			_rippleInitFailed = true;
			return false;
		}

		_rippleResourcesReady.store(true, std::memory_order_release);
		_rippleForceClear = true;
		UpdateVramBytes();
		L->info("WaterEffects: 512x512 world-space GPU interactive wading ripple resources ready (24 m window, 60 Hz fixed step).");
		return true;
	}

	void WaterEffects::UpdateRipples(ID3D11DeviceContext* a_context)
	{
		if (!a_context || !EnsureRippleResources(GetDevice())) {
			_rippleReady.store(false, std::memory_order_release);
			return;
		}

		const auto* tes = RE::TES::GetSingleton();
		if (!tes) {
			_rippleReady.store(false, std::memory_order_release);
			return;
		}

		const std::uint32_t frameNum = cs::engine::GetFrameCount();
		if (frameNum == _rippleLastFrame && _rippleInitialized) {
			return;
		}
		_rippleLastFrame = frameNum;

		const auto frameState = cs::render::GetFrameState();
		const auto* timer = RE::BSTimer::GetSingleton();
		const float dt = (timer && !frameState.paused && !frameState.worldFrozen) ? std::clamp(timer->delta, 0.0f, 0.1f) : 0.0f;

		// Anchor the 24 m x 24 m simulation window on the player (immune to camera yaw/pitch/frustum culling
		// and preserved cleanly when orbiting in 3rd-person or free camera); fall back to camera if player absent.
		auto* player = RE::PlayerCharacter::GetSingleton();
		float centerX = 0.0f;
		float centerY = 0.0f;
		bool haveCenter = false;
		if (player && player->Is3DLoaded()) {
			const auto p = player->GetPosition();
			centerX = p.x;
			centerY = p.y;
			haveCenter = true;
		} else if (const auto cam = cs::engine::GetCapturedWorldCameraRecord(frameNum)) {
			centerX = cam->PosAdjust.x;
			centerY = cam->PosAdjust.y;
			haveCenter = true;
		}
		if (!haveCenter) {
			_rippleReady.store(false, std::memory_order_release);
			return;
		}

		const std::uint64_t spaceId = tes->interiorCell ?
		                                  (0x100000000ull | static_cast<std::uint64_t>(tes->interiorCell->GetFormID())) :
		                                  (tes->worldSpace ? static_cast<std::uint64_t>(tes->worldSpace->GetFormID()) : 0ull);

		const std::int64_t newOriginTexX = static_cast<std::int64_t>(std::floor((centerX - 0.5f * kRippleWorldSizeUnits) / kRippleTexelUnits));
		const std::int64_t newOriginTexY = static_cast<std::int64_t>(std::floor((centerY - 0.5f * kRippleWorldSizeUnits) / kRippleTexelUnits));
		const std::int64_t rawShiftX = newOriginTexX - _rippleOriginTexX;
		const std::int64_t rawShiftY = newOriginTexY - _rippleOriginTexY;

		const bool needReset =
			!_rippleInitialized ||
			_rippleForceClear ||
			frameState.HasReset(cs::render::kWorldAnchoredResets) ||
			spaceId != _rippleLastSpaceId ||
			std::abs(rawShiftX) >= 128 ||
			std::abs(rawShiftY) >= 128;

		std::uint32_t substeps = 0u;
		if (!needReset && dt > 0.0f) {
			_rippleAccumSec = std::min(_rippleAccumSec + dt, kRippleSubstepSec * static_cast<float>(kMaxRippleSubsteps));
			while (_rippleAccumSec >= kRippleSubstepSec && substeps < kMaxRippleSubsteps) {
				_rippleAccumSec -= kRippleSubstepSec;
				++substeps;
			}
		}

		// On alternate high-FPS (>60 fps) or paused frames with 0 substeps and no reset, keep the existing
		// WaterInteractionMap and integer-texel world origin pinned in place (zero scroll jitter, 0.00 ms GPU cost).
		if (!needReset && substeps == 0u) {
			cs::render::profiling::MarkPassSkipped("WaterEffects::InteractiveRipples_512");
			return;
		}

		const std::int32_t shiftX = needReset ? 0 : static_cast<std::int32_t>(rawShiftX);
		const std::int32_t shiftY = needReset ? 0 : static_cast<std::int32_t>(rawShiftY);
		_rippleOriginTexX = newOriginTexX;
		_rippleOriginTexY = newOriginTexY;
		_rippleOriginWorldX = static_cast<float>(_rippleOriginTexX) * kRippleTexelUnits;
		_rippleOriginWorldY = static_cast<float>(_rippleOriginTexY) * kRippleTexelUnits;
		_rippleLastSpaceId = spaceId;

		// Helper: read water surface Z (FO4 units) at an actor's world XY from interiorCell or loaded exterior gridCells.
		auto queryWaterHeightAt = [tes](float a_x, float a_y, float& a_outZ) noexcept -> bool {
			if (tes->interiorCell) {
				const float wz = tes->interiorCell->GetExteriorWaterHeight();
				if (std::isfinite(wz) && wz > -1.0e6f && wz < 50000.0f) {
					a_outZ = wz;
					return true;
				}
				return false;
			}
			const auto* grid = tes->gridCells;
			if (!grid)
				return false;
			const auto cx = static_cast<std::int32_t>(std::floor(a_x / 4096.0f));
			const auto cy = static_cast<std::int32_t>(std::floor(a_y / 4096.0f));
			for (std::uint32_t gx = 0; gx < grid->dimension; ++gx) {
				for (std::uint32_t gy = 0; gy < grid->dimension; ++gy) {
					const auto* cell = grid->GetCell(gx, gy);
					const auto* coords = cell ? cell->GetCoordinates() : nullptr;
					if (!coords || coords->cellX != cx || coords->cellY != cy)
						continue;
					const float wz = cell->GetExteriorWaterHeight();
					if (std::isfinite(wz) && wz > -1.0e6f && wz < 50000.0f) {
						a_outZ = wz;
						return true;
					}
					return false;
				}
			}
			return false;
		};

		we::WaterRippleCBData cbData{};
		cbData.simParams[0] = kRippleTexelMeters;
		cbData.simParams[1] = kRippleSubstepSec;
		cbData.simParams[2] = 0.65f;   // 9-point isotropic Laplacian wave speed c = 1.24 m/s (CFL limit = 2.50)
		cbData.simParams[3] = 0.990f;  // 2D Verlet ripple wave damping factor
		cbData.originAndShift[0] = _rippleOriginWorldX;
		cbData.originAndShift[1] = _rippleOriginWorldY;
		cbData.originAndShift[2] = static_cast<float>(shiftX);
		cbData.originAndShift[3] = static_cast<float>(shiftY);

		const bool hasHydro = !tes->interiorCell && _hydroReady.load(std::memory_order_acquire) &&
		                      _hydroFlow[_hydroFlowIndex].srv && _hydroInput.srv;
		cbData.hydroOriginAndFlow[0] = _hydroOriginWorldX;
		cbData.hydroOriginAndFlow[1] = _hydroOriginWorldY;
		cbData.hydroOriginAndFlow[2] = 1.0f / (5.0f * 4096.0f);
		cbData.hydroOriginAndFlow[3] = hasHydro ? std::clamp(_riverFlowScale, 0.65f, 1.80f) : 0.0f;

		std::uint32_t emitterCount = 0u;
		if (needReset) {
			_trackedRippleActors.clear();
			_rippleAccumSec = 0.0f;
		} else {
			struct ActorCandidate
			{
				RE::Actor* actor;
				float distSq;
			};
			std::array<ActorCandidate, 64> candidates{};
			std::size_t candCount = 0;
			const float maxRangeUnits = 0.5f * kRippleWorldSizeUnits - 40.0f;
			const float maxRangeSq = maxRangeUnits * maxRangeUnits;

			auto considerActor = [&](RE::Actor* a_actor) {
				if (!a_actor || !a_actor->Is3DLoaded() || candCount >= candidates.size())
					return;
				const auto p = a_actor->GetPosition();
				const float dx = p.x - centerX;
				const float dy = p.y - centerY;
				const float d2 = dx * dx + dy * dy;
				if (d2 > maxRangeSq)
					return;
				candidates[candCount++] = { a_actor, d2 };
			};

			if (player) {
				considerActor(player);
			}
			if (const auto* processLists = RE::ProcessLists::GetSingleton()) {
				for (const auto& handle : processLists->highActorHandles) {
					const auto actorPtr = handle.get();
					if (actorPtr && actorPtr.get() != player) {
						considerActor(actorPtr.get());
					}
				}
			}

			if (candCount > 1) {
				std::sort(candidates.begin(), candidates.begin() + static_cast<std::ptrdiff_t>(candCount),
					[](const ActorCandidate& a_a, const ActorCandidate& a_b) { return a_a.distSq < a_b.distSq; });
			}

			const float velAlpha = (dt > 1e-4f) ? (1.0f - std::exp(-dt / 0.045f)) : 0.0f;
			for (std::size_t i = 0; i < candCount && emitterCount < we::kMaxRippleEmitters; ++i) {
				auto* actor = candidates[i].actor;
				const auto pos = actor->GetPosition();
				float waterZ = 0.0f;
				const bool hasWater = queryWaterHeightAt(pos.x, pos.y, waterZ);
				const float submersionM = hasWater ? ((waterZ - pos.z) * kUnitsToMeters) : -10.0f;

				float bodyScale = 1.0f;
				if (const auto* root = actor->Get3D(false)) {
					const float boundM = root->worldBound.fRadius * kUnitsToMeters;
					if (std::isfinite(boundM) && boundM > 0.30f && boundM < 8.0f) {
						bodyScale = std::clamp(boundM / 1.05f, 0.55f, 2.6f);
					}
				}
				const float actorHeightM = 1.82f * bodyScale;

				const std::uint32_t formId = actor->GetFormID();
				auto [it, inserted] = _trackedRippleActors.try_emplace(formId);
				auto& tr = it->second;

				float splash = 0.0f;
				if (inserted || (frameNum - tr.lastFrame) > 8u) {
					tr.lastX = pos.x;
					tr.lastY = pos.y;
					tr.lastZ = pos.z;
					tr.velX = 0.0f;
					tr.velY = 0.0f;
					tr.lastSubmersionM = submersionM;
					tr.stridePhase = static_cast<float>(formId & 0xFFu) * (6.2831853f / 256.0f);
					tr.splashStrideDistM = 0.0f;
					tr.splashFootParity = formId & 1u;
				} else if (dt > 1e-4f) {
					const float dpx = pos.x - tr.lastX;
					const float dpy = pos.y - tr.lastY;
					const float dpz = pos.z - tr.lastZ;
					const float moveM = std::hypot(dpx, dpy) * kUnitsToMeters;
					if (moveM > 4.0f) {
						tr.velX = 0.0f;
						tr.velY = 0.0f;
						tr.splashStrideDistM = 0.0f;
					} else {
						const float instVx = (dpx * kUnitsToMeters) / dt;
						const float instVy = (dpy * kUnitsToMeters) / dt;
						const float instVz = (dpz * kUnitsToMeters) / dt;
						tr.velX += (instVx - tr.velX) * velAlpha;
						tr.velY += (instVy - tr.velY) * velAlpha;
						const float speedMps = std::hypot(tr.velX, tr.velY);
						tr.stridePhase = std::fmod(tr.stridePhase + speedMps * dt * 1.45f, 6.2831853f);

						if (tr.lastSubmersionM <= 0.03f && submersionM > 0.05f && submersionM < actorHeightM + 0.25f) {
							splash = std::clamp(0.32f + std::max(-instVz, 0.0f) * 0.25f + speedMps * 0.08f, 0.30f, 1.0f);
						} else if (submersionM > 0.10f && submersionM < actorHeightM + 0.25f && instVz < -1.8f) {
							splash = std::clamp((-instVz - 1.5f) * 0.30f, 0.0f, 1.0f);
						}

						if (_settings.waterSplashes && hasWater && submersionM > 0.03f && submersionM < actorHeightM + 0.20f) {
							if (splash > 0.15f) {
								const float power = std::clamp(0.85f + splash * 0.75f, 0.85f, 1.60f);
								PushActorSplashEvent(pos.x, pos.y, waterZ, tr.velX, tr.velY, power, formId ^ (++_splashEventSeq * 2654435761u));
								if (splash > 0.35f) {
									PushActorSplashEvent(pos.x + 4.0f, pos.y - 4.0f, waterZ, -tr.velX * 0.25f, -tr.velY * 0.25f, power * 0.85f, formId ^ (++_splashEventSeq * 2246822519u));
								}
								tr.splashStrideDistM = 0.0f;
							} else if (speedMps > 0.45f && submersionM < 1.35f) {
								// Monotonic physical distance accumulator: fires 1 clean alternating footstep every 0.72 m (zero wrap double-fire!)
								tr.splashStrideDistM += moveM;
								if (tr.splashStrideDistM >= 0.72f) {
									tr.splashStrideDistM = std::fmod(tr.splashStrideDistM, 0.72f);
									tr.splashFootParity ^= 1u;
									const float sideSign = tr.splashFootParity ? 1.0f : -1.0f;
									const float invSpd = 1.0f / std::max(speedMps, 1e-3f);
									const float footLatUnits = (0.16f * sideSign) / kUnitsToMeters;
									const float fx = pos.x - (tr.velY * invSpd) * footLatUnits;
									const float fy = pos.y + (tr.velX * invSpd) * footLatUnits;
									const float depthFade = 1.0f - std::clamp((submersionM - 0.90f) / 0.45f, 0.0f, 1.0f);
									const float power = std::clamp((0.48f + (speedMps - 0.45f) * 0.32f) * depthFade, 0.45f, 1.25f);
									PushActorSplashEvent(fx, fy, waterZ, tr.velX, tr.velY, power, formId ^ (++_splashEventSeq * 2246822519u));
								}
							}
						} else {
							tr.splashStrideDistM = 0.0f;
						}
					}
					tr.lastX = pos.x;
					tr.lastY = pos.y;
					tr.lastZ = pos.z;
					tr.lastSubmersionM = submersionM;
				}
				tr.lastFrame = frameNum;

				if (!hasWater || submersionM <= 0.02f || submersionM >= actorHeightM + 0.25f)
					continue;

				const float enterW = std::clamp((submersionM - 0.02f) / 0.16f, 0.0f, 1.0f);
				const float diveW = 1.0f - std::clamp((submersionM - (actorHeightM - 0.10f)) / 0.30f, 0.0f, 1.0f);
				const float submersionW = enterW * diveW;
				if (submersionW <= 1e-3f)
					continue;

				const float radiusM = std::lerp(0.20f, 0.36f, std::clamp(submersionM / 1.25f, 0.0f, 1.0f)) *
				                      std::clamp(bodyScale, 0.65f, 2.2f);
				cbData.emitterPosRadius[emitterCount][0] = (pos.x - _rippleOriginWorldX) * kUnitsToMeters;
				cbData.emitterPosRadius[emitterCount][1] = (pos.y - _rippleOriginWorldY) * kUnitsToMeters;
				cbData.emitterPosRadius[emitterCount][2] = radiusM;
				cbData.emitterPosRadius[emitterCount][3] = submersionW;
				cbData.emitterVelMisc[emitterCount][0] = tr.velX;
				cbData.emitterVelMisc[emitterCount][1] = tr.velY;
				cbData.emitterVelMisc[emitterCount][2] = splash;
				cbData.emitterVelMisc[emitterCount][3] = tr.stridePhase;
				++emitterCount;
			}

			// Periodically prune stale actors that left the area.
			if (_trackedRippleActors.size() > 64u) {
				std::erase_if(_trackedRippleActors, [frameNum](const auto& a_kv) {
					return (frameNum - a_kv.second.lastFrame) > 300u;
				});
			}
		}

		_rippleActiveEmitters = emitterCount;
		cbData.controlParams[0] = static_cast<float>(emitterCount);
		cbData.controlParams[1] = needReset ? 1.0f : 0.0f;
		cbData.controlParams[3] = 0.962f;  // 60 Hz wakeFoam decay (~1.2 s wispy trailing bubble mist)

		// Phase O1-1: Quiescent auto-sleep (bit-exact zero-loss).
		// When buffers are already exact zero and no actor is wading (emitterCount == 0), skip all 512^2 PDE
		// dispatches (0.000 ms GPU). After the last wader exits water, let waves decay 600 substeps (10 s @ 60 Hz:
		// 0.990^600 = 0.0024 amplitude, 0.962^600 < 1e-10 foam), then cleanly zero UAVs and enter sleep.
		constexpr std::uint32_t kRippleQuiescentSteps = 600u;
		auto clearRippleBuffersToZero = [&]() {
			const float zero4[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
			ID3D11ShaderResourceView* nullSrv1[1]{ nullptr };
			cs::engine::BindFrameShaderResources(a_context, cs::engine::ShaderStage::kPixel, cs::render::kWaterRipplesSlot.first, 1u, nullSrv1);
			if (_rippleState[0].uav)
				a_context->ClearUnorderedAccessViewFloat(_rippleState[0].uav.get(), zero4);
			if (_rippleState[1].uav)
				a_context->ClearUnorderedAccessViewFloat(_rippleState[1].uav.get(), zero4);
			if (_rippleOutput.uav)
				a_context->ClearUnorderedAccessViewFloat(_rippleOutput.uav.get(), zero4);
			_rippleHasEnergy = false;
			_rippleQuietSteps = 0u;
			_rippleInitialized = true;
			_rippleForceClear = false;
			_rippleReady.store(true, std::memory_order_release);
		};

		if (emitterCount > 0u) {
			_rippleHasEnergy = true;
			_rippleQuietSteps = 0u;
		} else {
			if (!_rippleInitialized || _rippleForceClear || needReset) {
				if (!_rippleInitialized || _rippleForceClear || _rippleHasEnergy) {
					clearRippleBuffersToZero();
				} else {
					_rippleInitialized = true;
					_rippleForceClear = false;
					_rippleReady.store(true, std::memory_order_release);
				}
				cs::render::profiling::MarkPassSkipped("WaterEffects::InteractiveRipples_512");
				return;
			}
			if (!_rippleHasEnergy) {
				cs::render::profiling::MarkPassSkipped("WaterEffects::InteractiveRipples_512");
				return;
			}
			_rippleQuietSteps += substeps;
			if (_rippleQuietSteps >= kRippleQuiescentSteps) {
				clearRippleBuffersToZero();
				cs::render::profiling::MarkPassSkipped("WaterEffects::InteractiveRipples_512");
				return;
			}
		}

		cs::render::annotation::ScopedEvent annotation("WaterEffects::InteractiveRipples_512");

		// Unbind WaterInteractionMap (t116) from pixel stage cleanly before writing UAVs.
		ID3D11ShaderResourceView* nullSrv1[1]{ nullptr };
		ID3D11ShaderResourceView* nullSrv3[3]{ nullptr, nullptr, nullptr };
		ID3D11UnorderedAccessView* nullUav1[1]{ nullptr };
		ID3D11SamplerState* nullSamp1[1]{ nullptr };
		ID3D11Buffer* nullCb1[1]{ nullptr };
		cs::engine::BindFrameShaderResources(a_context, cs::engine::ShaderStage::kPixel, cs::render::kWaterRipplesSlot.first, 1u, nullSrv1);

		ID3D11Buffer* cb = _rippleCB.get();
		ID3D11SamplerState* linearClamp = cs::render::GetLinearClampSampler();
		a_context->CSSetConstantBuffers(0u, 1u, &cb);
		a_context->CSSetSamplers(0u, 1u, &linearClamp);

		const std::uint32_t dispatchSteps = needReset ? 1u : substeps;
		for (std::uint32_t s = 0u; s < dispatchSteps; ++s) {
			if (s > 0u) {
				cbData.originAndShift[2] = 0.0f;
				cbData.originAndShift[3] = 0.0f;
				for (std::uint32_t e = 0u; e < emitterCount; ++e) {
					cbData.emitterVelMisc[e][2] = 0.0f;  // One-shot splash fires on substep 0 only.
				}
			}
			_rippleSimTimeSec = std::fmod(_rippleSimTimeSec + static_cast<double>(kRippleSubstepSec), 3600.0);
			cbData.controlParams[2] = static_cast<float>(_rippleSimTimeSec);

			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(a_context->Map(_rippleCB.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)))
				break;
			std::memcpy(mapped.pData, &cbData, sizeof(cbData));
			a_context->Unmap(_rippleCB.get(), 0u);

			const std::uint32_t nextIdx = 1u - _rippleStateIndex;
			ID3D11ShaderResourceView* srvs[3]{
				_rippleState[_rippleStateIndex].srv.get(),
				hasHydro ? _hydroFlow[_hydroFlowIndex].srv.get() : nullptr,
				hasHydro ? _hydroInput.srv.get() : nullptr
			};
			ID3D11UnorderedAccessView* uavs[1]{ _rippleState[nextIdx].uav.get() };
			a_context->CSSetShader(_rippleStepCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 3u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			a_context->Dispatch(kRippleResolution / 8u, kRippleResolution / 8u, 1u);
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUav1, nullptr);
			a_context->CSSetShaderResources(0u, 3u, nullSrv3);
			_rippleStateIndex = nextIdx;
		}

		// Resolve Sobel 3x3 metric slopes + Gaussian-smoothed wakeFoam into WaterInteractionMap (t116).
		{
			ID3D11ShaderResourceView* srvs[1]{ _rippleState[_rippleStateIndex].srv.get() };
			ID3D11UnorderedAccessView* uavs[1]{ _rippleOutput.uav.get() };
			a_context->CSSetShader(_rippleResolveCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 1u, srvs);
			a_context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			a_context->Dispatch(kRippleResolution / 8u, kRippleResolution / 8u, 1u);
			a_context->CSSetUnorderedAccessViews(0u, 1u, nullUav1, nullptr);
			a_context->CSSetShaderResources(0u, 1u, nullSrv1);
		}

		a_context->CSSetShader(nullptr, nullptr, 0u);
		a_context->CSSetSamplers(0u, 1u, nullSamp1);
		a_context->CSSetConstantBuffers(0u, 1u, nullCb1);

		_rippleInitialized = true;
		_rippleForceClear = false;
		_rippleReady.store(true, std::memory_order_release);
	}

	void WaterEffects::PushActorSplashEvent(
		float a_worldX,
		float a_worldY,
		float a_waterZ,
		float a_velX,
		float a_velY,
		float a_intensity,
		std::uint32_t a_seed)
	{
		if (_pendingSplashEventCount >= we::kMaxActorSplashEvents)
			return;
		auto& ev = _pendingSplashEvents[_pendingSplashEventCount++];
		ev.worldX = a_worldX;
		ev.worldY = a_worldY;
		ev.waterZ = a_waterZ;
		ev.birthTimeSec = static_cast<float>(_splashSimTimeSec);
		ev.velX = a_velX;
		ev.velY = a_velY;
		ev.intensity = a_intensity;
		ev.seed = a_seed;
	}

	bool WaterEffects::CompileSplashShaders()
	{
		const cs::util::ShaderDefines clearDef{ { "FO4CS_SUBSTRATE", "1" }, { "WATER_SPLASH_CLEAR_CS", "1" } };
		const cs::util::ShaderDefines surfDef{ { "FO4CS_SUBSTRATE", "1" }, { "WATER_SPLASH_SURFACE_CS", "1" } };
		const cs::util::ShaderDefines actDef{ { "FO4CS_SUBSTRATE", "1" }, { "WATER_SPLASH_ACTOR_CS", "1" } };
		const cs::util::ShaderDefines simDef{ { "FO4CS_SUBSTRATE", "1" }, { "WATER_SPLASH_SIM_CS", "1" } };
		const cs::util::ShaderDefines argsDef{ { "FO4CS_SUBSTRATE", "1" }, { "WATER_SPLASH_ARGS_CS", "1" } };
		const cs::util::ShaderDefines vsDef{ { "FO4CS_SUBSTRATE", "1" }, { "WATER_SPLASH_VS", "1" } };
		const cs::util::ShaderDefines psDef{ { "FO4CS_SUBSTRATE", "1" }, { "WATER_SPLASH_PS", "1" } };

		auto clearCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kSplashesShaderPath, clearDef, "CS_ClearSplashes");
		auto surfCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kSplashesShaderPath, surfDef, "CS_EmitSurfaceSplashes");
		auto actCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kSplashesShaderPath, actDef, "CS_EmitActorSplashes");
		auto simCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kSplashesShaderPath, simDef, "CS_SimulateSplashes");
		auto argsCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kSplashesShaderPath, argsDef, "CS_FinalizeSplashArgs");
		auto vs = cs::util::CompileShaderAs<ID3D11VertexShader>(kSplashesShaderPath, vsDef, "VS_WaterSplash");
		auto ps = cs::util::CompileShaderAs<ID3D11PixelShader>(kSplashesShaderPath, psDef, "PS_WaterSplash");
		if (!clearCS || !surfCS || !actCS || !simCS || !argsCS || !vs || !ps)
			return false;

		cs::render::annotation::SetName(clearCS.get(), "WaterEffects/SplashClear.CS");
		cs::render::annotation::SetName(surfCS.get(), "WaterEffects/SplashEmitSurface.CS");
		cs::render::annotation::SetName(actCS.get(), "WaterEffects/SplashEmitActor.CS");
		cs::render::annotation::SetName(simCS.get(), "WaterEffects/SplashSimulate.CS");
		cs::render::annotation::SetName(argsCS.get(), "WaterEffects/SplashArgs.CS");
		cs::render::annotation::SetName(vs.get(), "WaterEffects/WaterSplashes.VS");
		cs::render::annotation::SetName(ps.get(), "WaterEffects/WaterSplashes.PS");

		_splashClearCS = std::move(clearCS);
		_splashSurfaceCS = std::move(surfCS);
		_splashActorCS = std::move(actCS);
		_splashSimulateCS = std::move(simCS);
		_splashArgsCS = std::move(argsCS);
		_splashVS = std::move(vs);
		_splashPS = std::move(ps);
		_splashPoolNeedsClear = true;
		_splashShadersDirty.store(false, std::memory_order_release);
		return true;
	}

	void WaterEffects::EnsureSplashAssets(ID3D11Device* a_device)
	{
		if (_splashAssetsAttempted || !a_device)
			return;
		_splashAssetsAttempted = true;
		_splashAssetMask = 0u;

		auto loadOpt = [&](const wchar_t* a_path, const char* a_name, std::uint32_t a_bit, winrt::com_ptr<ID3D11ShaderResourceView>& a_srv) {
			DirectX::ScratchImage img;
			DirectX::TexMetadata meta{};
			if (SUCCEEDED(DirectX::LoadFromDDSFile(a_path, DirectX::DDS_FLAGS_NONE, &meta, img)) &&
				SUCCEEDED(DirectX::CreateShaderResourceView(a_device, img.GetImages(), img.GetImageCount(), meta, a_srv.put()))) {
				cs::render::annotation::SetName(a_srv.get(), a_name);
				_splashAssetMask |= a_bit;
				L->info("WaterEffects: loaded splash asset {} ({}x{}, {} mips).", a_name, meta.width, meta.height, meta.mipLevels);
			} else {
				a_srv = nullptr;
				L->info("WaterEffects: optional splash asset {} absent; procedural fallback active.", a_name);
			}
		};

		loadOpt(kAssetSplashFoamPath, "WaterSplashFoam.dds", 1u, _splashFoamSrv);
		loadOpt(kAssetSplashFlipbookPath, "WaterSplashFlipbook.dds", 2u, _splashFlipbookSrv);
		loadOpt(kAssetSplashDropPath, "WaterSplashDrop.dds", 4u, _splashDropSrv);
	}

	bool WaterEffects::EnsureSplashResources(ID3D11Device* a_device)
	{
		if (!a_device || _splashInitFailed)
			return false;

		if (_splashShadersDirty.load(std::memory_order_acquire)) {
			if (!CompileSplashShaders()) {
				L->error("WaterEffects: failed to compile WaterSplashes.hlsl; GPU 3D water splashes disabled.");
				_splashInitFailed = true;
				return false;
			}
		}

		EnsureSplashAssets(a_device);

		if (_splashResourcesReady.load(std::memory_order_acquire))
			return true;

		try {
			_splashContextState = cs::render::CreateContextState(a_device);
		} catch (...) {
			_splashInitFailed = true;
			return false;
		}
		if (!_splashContextState) {
			_splashInitFailed = true;
			return false;
		}

		D3D11_BUFFER_DESC cbDesc{};
		cbDesc.ByteWidth = sizeof(we::WaterSplashCBData);
		cbDesc.Usage = D3D11_USAGE_DYNAMIC;
		cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(a_device->CreateBuffer(&cbDesc, nullptr, _splashCB.put()))) {
			_splashInitFailed = true;
			return false;
		}
		cs::render::annotation::SetName(_splashCB.get(), "WaterEffects/SplashParams.CB");

		// Persistent GPU particle pool (WaterSplashParticle: 4 x float4 = 64 bytes x 8192 = 512 KB)
		constexpr UINT kParticleStride = 64u;
		D3D11_BUFFER_DESC poolDesc{};
		poolDesc.ByteWidth = kParticleStride * we::kMaxWaterSplashInstances;
		poolDesc.Usage = D3D11_USAGE_DEFAULT;
		poolDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		poolDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		poolDesc.StructureByteStride = kParticleStride;
		if (FAILED(a_device->CreateBuffer(&poolDesc, nullptr, _splashPoolBuf.put()))) {
			_splashInitFailed = true;
			return false;
		}
		cs::render::annotation::SetName(_splashPoolBuf.get(), "WaterEffects/SplashParticlePool");

		D3D11_UNORDERED_ACCESS_VIEW_DESC poolUav{};
		poolUav.Format = DXGI_FORMAT_UNKNOWN;
		poolUav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		poolUav.Buffer.FirstElement = 0u;
		poolUav.Buffer.NumElements = we::kMaxWaterSplashInstances;
		if (FAILED(a_device->CreateUnorderedAccessView(_splashPoolBuf.get(), &poolUav, _splashPoolUAV.put()))) {
			_splashInitFailed = true;
			return false;
		}

		// Atomic ring-buffer spawn cursor (4 bytes)
		D3D11_BUFFER_DESC curDesc{};
		curDesc.ByteWidth = 16u;
		curDesc.Usage = D3D11_USAGE_DEFAULT;
		curDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		curDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		if (FAILED(a_device->CreateBuffer(&curDesc, nullptr, _splashCursorBuf.put()))) {
			_splashInitFailed = true;
			return false;
		}
		D3D11_UNORDERED_ACCESS_VIEW_DESC curUav{};
		curUav.Format = DXGI_FORMAT_R32_TYPELESS;
		curUav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		curUav.Buffer.FirstElement = 0u;
		curUav.Buffer.NumElements = 4u;
		curUav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
		if (FAILED(a_device->CreateUnorderedAccessView(_splashCursorBuf.get(), &curUav, _splashCursorUAV.put()))) {
			_splashInitFailed = true;
			return false;
		}

		// Per-frame compacted render instance buffer (WaterSplashInstance: 3 x float4 = 48 bytes)
		constexpr UINT kInstanceStride = 48u;
		D3D11_BUFFER_DESC instDesc{};
		instDesc.ByteWidth = kInstanceStride * we::kMaxWaterSplashInstances;
		instDesc.Usage = D3D11_USAGE_DEFAULT;
		instDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		instDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		instDesc.StructureByteStride = kInstanceStride;
		if (FAILED(a_device->CreateBuffer(&instDesc, nullptr, _splashInstancesBuf.put()))) {
			_splashInitFailed = true;
			return false;
		}
		cs::render::annotation::SetName(_splashInstancesBuf.get(), "WaterEffects/SplashInstances");

		D3D11_SHADER_RESOURCE_VIEW_DESC instSrv{};
		instSrv.Format = DXGI_FORMAT_UNKNOWN;
		instSrv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		instSrv.Buffer.FirstElement = 0u;
		instSrv.Buffer.NumElements = we::kMaxWaterSplashInstances;
		if (FAILED(a_device->CreateShaderResourceView(_splashInstancesBuf.get(), &instSrv, _splashInstancesSRV.put()))) {
			_splashInitFailed = true;
			return false;
		}

		D3D11_UNORDERED_ACCESS_VIEW_DESC instUav{};
		instUav.Format = DXGI_FORMAT_UNKNOWN;
		instUav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		instUav.Buffer.FirstElement = 0u;
		instUav.Buffer.NumElements = we::kMaxWaterSplashInstances;
		instUav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_APPEND;
		if (FAILED(a_device->CreateUnorderedAccessView(_splashInstancesBuf.get(), &instUav, _splashInstancesUAV.put()))) {
			_splashInitFailed = true;
			return false;
		}

		D3D11_BUFFER_DESC cntDesc{};
		cntDesc.ByteWidth = 16u;
		cntDesc.Usage = D3D11_USAGE_DEFAULT;
		cntDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		cntDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		if (FAILED(a_device->CreateBuffer(&cntDesc, nullptr, _splashCountBuf.put()))) {
			_splashInitFailed = true;
			return false;
		}
		D3D11_SHADER_RESOURCE_VIEW_DESC cntSrv{};
		cntSrv.Format = DXGI_FORMAT_R32_TYPELESS;
		cntSrv.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
		cntSrv.BufferEx.FirstElement = 0u;
		cntSrv.BufferEx.NumElements = 4u;
		cntSrv.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
		if (FAILED(a_device->CreateShaderResourceView(_splashCountBuf.get(), &cntSrv, _splashCountSRV.put()))) {
			_splashInitFailed = true;
			return false;
		}

		D3D11_BUFFER_DESC argsDesc{};
		argsDesc.ByteWidth = 16u;
		argsDesc.Usage = D3D11_USAGE_DEFAULT;
		argsDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		argsDesc.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		if (FAILED(a_device->CreateBuffer(&argsDesc, nullptr, _splashIndirectBuf.put()))) {
			_splashInitFailed = true;
			return false;
		}
		D3D11_UNORDERED_ACCESS_VIEW_DESC argsUav{};
		argsUav.Format = DXGI_FORMAT_R32_TYPELESS;
		argsUav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		argsUav.Buffer.FirstElement = 0u;
		argsUav.Buffer.NumElements = 4u;
		argsUav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
		if (FAILED(a_device->CreateUnorderedAccessView(_splashIndirectBuf.get(), &argsUav, _splashIndirectUAV.put()))) {
			_splashInitFailed = true;
			return false;
		}

		D3D11_BLEND_DESC blendDesc{};
		blendDesc.RenderTarget[0].BlendEnable = TRUE;
		blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
		blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
		blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		if (FAILED(a_device->CreateBlendState(&blendDesc, _splashBlendState.put()))) {
			_splashInitFailed = true;
			return false;
		}

		D3D11_DEPTH_STENCIL_DESC dsDesc{};
		dsDesc.DepthEnable = FALSE;
		dsDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		dsDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
		if (FAILED(a_device->CreateDepthStencilState(&dsDesc, _splashDepthDisabled.put()))) {
			_splashInitFailed = true;
			return false;
		}

		D3D11_RASTERIZER_DESC rsDesc{};
		rsDesc.FillMode = D3D11_FILL_SOLID;
		rsDesc.CullMode = D3D11_CULL_NONE;
		rsDesc.DepthClipEnable = TRUE;
		if (FAILED(a_device->CreateRasterizerState(&rsDesc, _splashRasterizer.put()))) {
			_splashInitFailed = true;
			return false;
		}

		_splashResourcesReady.store(true, std::memory_order_release);
		L->info("WaterEffects: Stage R5B GPU 3D Water Splashes resources ready (assetMask=0x{:x}).", _splashAssetMask);
		return true;
	}

	void WaterEffects::OnPreImagespace()
	{
		if (!CanBind() || !_settings.waterSplashes) {
			_splashWasEnabled = false;
			_pendingSplashEventCount = 0u;
			return;
		}
		if (cs::engine::GetSkyReflectionCubeCapture().has_value() || cs::engine::IsInWaterUpdate())
			return;

		auto* device = GetDevice();
		auto* context = GetImmediateContext();
		if (!device || !context || !EnsureSplashResources(device))
			return;

		const auto frameState = cs::render::GetFrameState();
		const std::uint32_t frameNum = cs::engine::GetFrameCount();
		const auto* tes = RE::TES::GetSingleton();
		const bool isInterior = tes && tes->interiorCell != nullptr;
		const std::uint64_t spaceId = isInterior ?
		                                  (0x100000000ull | static_cast<std::uint64_t>(tes->interiorCell->GetFormID())) :
		                                  ((tes && tes->worldSpace) ? static_cast<std::uint64_t>(tes->worldSpace->GetFormID()) : 0ull);

		const bool needClear =
			_splashPoolNeedsClear ||
			!_splashWasEnabled ||
			frameState.HasReset(cs::render::kWorldAnchoredResets) ||
			(spaceId != _splashLastSpaceId);
		_splashWasEnabled = true;
		_splashLastSpaceId = spaceId;

		// Phase G7-4: Dry interiors have no water surface; once the pool is cleared, skip all splash GPU work (0.000 ms).
		float interiorWZ = -1.0e9f;
		if (isInterior && tes->interiorCell) {
			const float iwz = tes->interiorCell->GetExteriorWaterHeight();
			if (std::isfinite(iwz) && iwz > -1.0e6f && iwz < 50000.0f)
				interiorWZ = iwz;
		}
		if (isInterior && interiorWZ < -1.0e8f && _pendingSplashEventCount == 0u && !needClear && _splashPoolClean) {
			return;
		}

		const double prevSimTimeSec = _splashSimTimeSec;
		float dt = 0.0f;
		if (frameNum != _splashLastFrame) {
			_splashLastFrame = frameNum;
			const auto* timer = RE::BSTimer::GetSingleton();
			dt = (timer && !frameState.paused && !frameState.worldFrozen) ? std::clamp(timer->delta, 0.0f, 0.1f) : 0.0f;
			if (!needClear) {
				_splashSimTimeSec += static_cast<double>(dt);
			}
		}

		if (needClear) {
			_pendingSplashEventCount = 0u;
			dt = 0.0f;
		}

		const bool hasHydro = !isInterior && _hydroReady.load(std::memory_order_acquire) &&
		                      _hydroInput.srv && _hydroMap.srv && _hydroFlow[_hydroFlowIndex].srv;

		const std::uint32_t newEventCount = (std::min)(_pendingSplashEventCount, we::kMaxActorSplashEvents);
		const float simNow = static_cast<float>(_splashSimTimeSec);

		const auto camera = cs::engine::GetCapturedWorldCameraRecord();
		if (!camera) {
			_pendingSplashEventCount = 0u;
			return;
		}

		auto* mainRTV = cs::engine::GetRenderTargetRTV(RE::BSGraphics::RenderTargetID::kMain);
		auto* mainTex = cs::engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kMain);
		auto* sceneDepth = cs::engine::GetSceneDepthSRV();
		if (!mainRTV || !mainTex || !sceneDepth) {
			_pendingSplashEventCount = 0u;
			return;
		}

		D3D11_TEXTURE2D_DESC mainDesc{};
		mainTex->GetDesc(&mainDesc);
		if (mainDesc.Width == 0u || mainDesc.Height == 0u) {
			_pendingSplashEventCount = 0u;
			return;
		}
		const auto render = cs::render::GetRenderResolution().render;
		const UINT activeW = render.width > 0u ? (std::min)(render.width, mainDesc.Width) : mainDesc.Width;
		const UINT activeH = render.height > 0u ? (std::min)(render.height, mainDesc.Height) : mainDesc.Height;
		if (activeW == 0u || activeH == 0u) {
			_pendingSplashEventCount = 0u;
			return;
		}

		const auto camOrigin = cs::engine::CameraWorldOrigin(*camera);
		const float camM[3]{ camOrigin.x * kUnitsToMeters, camOrigin.y * kUnitsToMeters, camOrigin.z * kUnitsToMeters };

		// Skip above-water splash rendering while camera is submerged underwater.
		if (hasHydro) {
			const int ctx = std::clamp(static_cast<int>(std::floor((camOrigin.x - _hydroOriginWorldX) / 4096.0f)), 0, 4);
			const int cty = std::clamp(static_cast<int>(std::floor((camOrigin.y - _hydroOriginWorldY) / 4096.0f)), 0, 4);
			const auto cIdx = static_cast<std::size_t>(cty * 5 + ctx);
			if (_hydroCellValidWater[cIdx] && (camOrigin.z < _hydroCellWaterZ[cIdx] - 5.6f)) {
				_pendingSplashEventCount = 0u;
				return;
			}
		}

		auto* atmo = Atmosphere::GetSingleton();
		const bool hasAtmo = atmo && atmo->IsActive() && atmo->IsEnabled();
		Atmosphere::ConsumerViews atmoViews{};
		if (hasAtmo)
			atmoViews = atmo->GetConsumerViews(false);
		const bool hasAtmoSky = !isInterior && hasAtmo && atmoViews.sky[0] && atmoViews.sky[3];
		const bool hasAtmoFog = hasAtmoSky && atmoViews.sky[2] && atmoViews.froxel[0];

		ID3D11ShaderResourceView* clusterViews[4]{};
		ID3D11ShaderResourceView* localShadowViews[2]{};
		ID3D11Buffer* strictLights = nullptr;
		auto* llf = LightLimitFix::GetSingleton();
		const bool hasLocalLights = llf && llf->IsActive() && llf->GetClusterViews(clusterViews, localShadowViews, strictLights);

		we::WaterSplashCBData cb{};
		cb.viewport[0] = static_cast<float>(activeW);
		cb.viewport[1] = static_cast<float>(activeH);
		cb.viewport[2] = 1.0f / static_cast<float>(activeW);
		cb.viewport[3] = 1.0f / static_cast<float>(activeH);
		cb.camOriginM[0] = camM[0];
		cb.camOriginM[1] = camM[1];
		cb.camOriginM[2] = camM[2];
		cb.camOriginM[3] = kUnitsToMeters;
		cb.gridAnchor[0] = std::floor(camM[0] / kSplashCellMeters) * kSplashCellMeters;
		cb.gridAnchor[1] = std::floor(camM[1] / kSplashCellMeters) * kSplashCellMeters;
		cb.gridAnchor[2] = kSplashCellMeters;
		cb.gridAnchor[3] = static_cast<float>(kSplashGridDim);
		cb.hydroOriginAndExtent[0] = _hydroOriginWorldX;
		cb.hydroOriginAndExtent[1] = _hydroOriginWorldY;
		cb.hydroOriginAndExtent[2] = 1.0f / (5.0f * 4096.0f);
		cb.hydroOriginAndExtent[3] = hasHydro ? std::clamp(_riverFlowScale, 0.65f, 1.80f) : 0.0f;
		cb.simAndWeather[0] = simNow;
		cb.simAndWeather[1] = std::clamp(_oceanSeaState, 0.0f, 1.0f);
		cb.simAndWeather[2] = _lastWaveWindDirX;
		cb.simAndWeather[3] = _lastWaveWindDirY;
		cb.flagsAndCounts[0] = hasAtmoSky ? 1.0f : 0.0f;
		cb.flagsAndCounts[1] = hasAtmoFog ? 1.0f : 0.0f;
		cb.flagsAndCounts[2] = hasLocalLights ? 1.0f : 0.0f;
		cb.flagsAndCounts[3] = static_cast<float>(we::kMaxWaterSplashInstances);
		cb.assetAndEventMeta[0] = static_cast<float>(_splashAssetMask);
		cb.assetAndEventMeta[1] = static_cast<float>(newEventCount);
		cb.assetAndEventMeta[2] = std::max(_lastWaveWindSpeed, 0.0f);
		cb.assetAndEventMeta[3] = interiorWZ;
		_splashPoolClean = needClear && isInterior && (interiorWZ < -1.0e8f) && (newEventCount == 0u);
		if (auto* player = RE::PlayerCharacter::GetSingleton()) {
			const auto pPos = player->GetPosition();
			cb.playerPosAndMask[0] = pPos.x * kUnitsToMeters;
			cb.playerPosAndMask[1] = pPos.y * kUnitsToMeters;
			cb.playerPosAndMask[2] = pPos.z * kUnitsToMeters;
			cb.playerPosAndMask[3] = 1.0f;
		} else {
			cb.playerPosAndMask[0] = 0.0f;
			cb.playerPosAndMask[1] = 0.0f;
			cb.playerPosAndMask[2] = 0.0f;
			cb.playerPosAndMask[3] = 0.0f;
		}
		cb.simStepParams[0] = dt;
		cb.simStepParams[1] = static_cast<float>(prevSimTimeSec);
		cb.simStepParams[2] = static_cast<float>(we::kMaxWaterSplashInstances);
		cb.simStepParams[3] = static_cast<float>(frameNum & 0x00FFFFFFu);

		for (std::uint32_t i = 0u; i < 28u; ++i) {
			const float zVal = (i < 25u && _hydroCellValidWater[i]) ? _hydroCellWaterZ[i] : -1.0e9f;
			cb.cellWaterZ[i >> 2u][i & 3u] = zVal;
		}
		for (std::uint32_t i = 0u; i < newEventCount; ++i) {
			cb.actorEventPosBirth[i][0] = _pendingSplashEvents[i].worldX;
			cb.actorEventPosBirth[i][1] = _pendingSplashEvents[i].worldY;
			cb.actorEventPosBirth[i][2] = _pendingSplashEvents[i].waterZ;
			cb.actorEventPosBirth[i][3] = _pendingSplashEvents[i].birthTimeSec;
			cb.actorEventVelPower[i][0] = _pendingSplashEvents[i].velX;
			cb.actorEventVelPower[i][1] = _pendingSplashEvents[i].velY;
			cb.actorEventVelPower[i][2] = _pendingSplashEvents[i].intensity;
			cb.actorEventVelPower[i][3] = static_cast<float>(_pendingSplashEvents[i].seed & 0x00FFFFFFu);
		}
		_pendingSplashEventCount = 0u;

		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(context->Map(_splashCB.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)))
			return;
		std::memcpy(mapped.pData, &cb, sizeof(cb));
		context->Unmap(_splashCB.get(), 0u);

		cs::render::annotation::ScopedEvent evt("WaterEffects::WaterSplashes");
		cs::render::ScopedContextState guard(context, _splashContextState.get());
		if (!guard.IsActive())
			return;

		ID3D11Buffer* spCb = _splashCB.get();
		ID3D11SamplerState* linearClamp = cs::render::GetLinearClampSampler();
		ID3D11SamplerState* linearWrap = _causticsSampler.get();
		ID3D11UnorderedAccessView* nullUavs2[2]{ nullptr, nullptr };
		ID3D11ShaderResourceView* nullSrvs[4]{};

		cs::render::BindSharedData(context, cs::engine::ShaderStage::kCompute);
		context->CSSetConstantBuffers(0u, 1u, &spCb);

		// Pass 0: Clear persistent GPU particle pool on init / reset / cell-space switch / shader reload
		if (needClear) {
			ID3D11UnorderedAccessView* clearUavs[2]{ _splashPoolUAV.get(), _splashCursorUAV.get() };
			context->CSSetUnorderedAccessViews(0u, 2u, clearUavs, nullptr);
			context->CSSetShader(_splashClearCS.get(), nullptr, 0u);
			context->Dispatch((we::kMaxWaterSplashInstances + 63u) / 64u, 1u, 1u);
			context->CSSetUnorderedAccessViews(0u, 2u, nullUavs2, nullptr);
			_splashPoolNeedsClear = false;
		}

		// Pass 1a: Fixed-clock edge-triggered surface emitter (waterfalls, 3D obstacles, breaking coastal surf)
		if (!needClear && hasHydro && dt > 1e-5f) {
			ID3D11ShaderResourceView* surfSrvs[4]{
				_hydroInput.srv.get(),
				_hydroMap.srv.get(),
				_hydroFlow[_hydroFlowIndex].srv.get(),
				sceneDepth
			};
			ID3D11UnorderedAccessView* emitUavs[2]{ _splashPoolUAV.get(), _splashCursorUAV.get() };
			context->CSSetShaderResources(0u, 4u, surfSrvs);
			context->CSSetSamplers(0u, 1u, &linearClamp);
			context->CSSetUnorderedAccessViews(0u, 2u, emitUavs, nullptr);
			context->CSSetShader(_splashSurfaceCS.get(), nullptr, 0u);
			context->Dispatch((kSplashGridDim + 7u) / 8u, (kSplashGridDim + 7u) / 8u, 1u);
			context->CSSetUnorderedAccessViews(0u, 2u, nullUavs2, nullptr);
			context->CSSetShaderResources(0u, 4u, nullSrvs);
		}

		// Pass 1b: One-shot actor splash emitter (only newly triggered footsteps/jump-ins from this frame!)
		if (!needClear && newEventCount > 0u) {
			ID3D11UnorderedAccessView* emitUavs[2]{ _splashPoolUAV.get(), _splashCursorUAV.get() };
			context->CSSetUnorderedAccessViews(0u, 2u, emitUavs, nullptr);
			context->CSSetShader(_splashActorCS.get(), nullptr, 0u);
			const UINT totalThreads = newEventCount * we::kParticlesPerActorEvent;
			context->Dispatch((totalThreads + 63u) / 64u, 1u, 1u);
			context->CSSetUnorderedAccessViews(0u, 2u, nullUavs2, nullptr);
		}

		// Pass 2: Simulate all alive particles (exact damped ballistics) & compact visible live instances
		{
			ID3D11UnorderedAccessView* simUavs[2]{ _splashPoolUAV.get(), _splashInstancesUAV.get() };
			const UINT simInitCounts[2]{ static_cast<UINT>(-1), 0u };
			context->CSSetUnorderedAccessViews(0u, 2u, simUavs, simInitCounts);
			context->CSSetShader(_splashSimulateCS.get(), nullptr, 0u);
			context->Dispatch((we::kMaxWaterSplashInstances + 63u) / 64u, 1u, 1u);
			context->CSSetUnorderedAccessViews(0u, 2u, nullUavs2, nullptr);
		}

		// Pass 3: Build DrawInstancedIndirect arguments on GPU
		context->CopyStructureCount(_splashCountBuf.get(), 0u, _splashInstancesUAV.get());
		ID3D11ShaderResourceView* cntSrv = _splashCountSRV.get();
		ID3D11UnorderedAccessView* argsUav = _splashIndirectUAV.get();
		context->CSSetShaderResources(0u, 1u, &cntSrv);
		context->CSSetUnorderedAccessViews(0u, 1u, &argsUav, nullptr);
		context->CSSetShader(_splashArgsCS.get(), nullptr, 0u);
		context->Dispatch(1u, 1u, 1u);
		context->CSSetUnorderedAccessViews(0u, 1u, nullUavs2, nullptr);
		context->CSSetShaderResources(0u, 1u, nullSrvs);

		// Render GPU-instanced 3D water splashes into kMain HDR buffer
		const D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(activeW), static_cast<float>(activeH), 0.0f, 1.0f };
		context->RSSetViewports(1u, &vp);
		context->RSSetState(_splashRasterizer.get());
		context->OMSetRenderTargets(1u, &mainRTV, nullptr);
		context->OMSetDepthStencilState(_splashDepthDisabled.get(), 0u);
		constexpr float kBlendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
		context->OMSetBlendState(_splashBlendState.get(), kBlendFactor, 0xFFFFFFFFu);
		context->IASetInputLayout(nullptr);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		cs::render::BindSharedData(context, cs::engine::ShaderStage::kVertex);
		cs::render::BindSharedData(context, cs::engine::ShaderStage::kPixel);
		context->VSSetConstantBuffers(0u, 1u, &spCb);
		context->PSSetConstantBuffers(0u, 1u, &spCb);

		ID3D11ShaderResourceView* instSrv = _splashInstancesSRV.get();
		context->VSSetShaderResources(0u, 1u, &instSrv);

		ID3D11ShaderResourceView* psSrvs[4]{
			sceneDepth,
			_splashFoamSrv.get(),
			_splashFlipbookSrv.get(),
			_splashDropSrv.get()
		};
		context->PSSetShaderResources(0u, 4u, psSrvs);
		context->PSSetSamplers(0u, 1u, &linearWrap);
		context->PSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1u, &linearClamp);

		if (hasAtmoSky) {
			context->PSSetShaderResources(cs::render::kAtmosphereSkySlot.first, 4u, atmoViews.sky.data());
			context->PSSetShaderResources(cs::render::kAtmosphereFroxelSlot.first, 2u, atmoViews.froxel.data());
			context->PSSetShaderResources(cs::render::kAtmosphereShaftsSlot.first, 2u, atmoViews.shafts.data());
		}
		if (hasLocalLights) {
			context->PSSetShaderResources(cs::render::kLlfForwardSlot.first, 4u, clusterViews);
			context->PSSetShaderResources(cs::render::kLlfLocalShadowSlot.first, 2u, localShadowViews);
			context->PSSetConstantBuffers(cs::render::kLlfStrictSlot.first, 1u, &strictLights);
		}

		context->VSSetShader(_splashVS.get(), nullptr, 0u);
		context->PSSetShader(_splashPS.get(), nullptr, 0u);
		context->DrawInstancedIndirect(_splashIndirectBuf.get(), 0u);

		context->OMSetRenderTargets(0u, nullptr, nullptr);
		context->VSSetShaderResources(0u, 1u, nullSrvs);
		context->PSSetShaderResources(0u, 4u, nullSrvs);
	}

	void WaterEffects::Prepass()
	{
		if (auto* context = GetImmediateContext()) {
			const bool active = CanBind();
			// Dry interior cells (e.g., ConcordMuseum01, Vaults, buildings without flag kHasWater) contain zero
			// water surfaces; skip 512^2 FFT ocean/river waves, hydro updates, and interactive ripples completely.
			bool dryInteriorCell = false;
			if (const auto* tes = RE::TES::GetSingleton(); tes && tes->interiorCell) {
				dryInteriorCell = !tes->interiorCell->HasWater();
			}
			const bool activeWithWater = active && !dryInteriorCell;
			const bool needWaves = activeWithWater && (_settings.dynamicWaves || _settings.waterFlow || _settings.oceanDisplacement || _settings.waterFoam || _settings.shorelineWaves || _settings.fluidRiverSurface || _settings.fluidRiverOpticsFoam);
			if (needWaves) {
				UpdateWaves(context);
			} else {
				_asyncWaveActiveThisFrame = false;
				if ((!active || !_settings.asyncComputeWaves) && _waveFftD3D12.IsAllocated()) {
					_waveFftD3D12.ReleaseAll();
				}
				cs::render::profiling::MarkPassSkipped("WaterEffects::FFT_Waves_512");
				if (activeWithWater) {
					EnsureW3AssetResources(GetDevice());
					EnsureRiverAssetResources(GetDevice());
				}
			}
			if (activeWithWater) {
				UpdateHydroMap(context);
			}
			if (activeWithWater && _settings.interactiveRipples) {
				UpdateRipples(context);
			} else {
				cs::render::profiling::MarkPassSkipped("WaterEffects::InteractiveRipples_512");
				_rippleForceClear = true;
				_rippleHasEnergy = false;
				_rippleQuietSteps = 0u;
				_rippleReady.store(false, std::memory_order_release);
			}
			const bool useEwCaustics = active && _causticsEWReady.load(std::memory_order_acquire) && _causticsEWSrv;
			auto* causticsSrv = useEwCaustics ? _causticsEWSrv.get() : nullptr;
			cs::engine::BindFrameShaderResources(context, cs::engine::ShaderStage::kPixel, cs::render::kWaterCausticsSlot.first, 1, &causticsSrv);

			const bool wavesLive = needWaves && _waveResourcesReady.load(std::memory_order_acquire) &&
			                       _activeWaveDispSrv != nullptr && _activeWaveDerivSrv != nullptr;
			ID3D11ShaderResourceView* waveSrvs[2]{
				wavesLive ? _activeWaveDispSrv : nullptr,
				wavesLive ? _activeWaveDerivSrv : nullptr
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

			const bool foamLive = wavesLive && _settings.waterFoam && _activeWaveFoamSrv != nullptr;
			const bool cnoidalLive = wavesLive && _settings.shorelineWaves && _cnoidalLutReady.load(std::memory_order_acquire) && _cnoidalLutSrv;
			ID3D11ShaderResourceView* foamSrvs[3]{
				foamLive ? _activeWaveFoamSrv : nullptr,
				(foamLive && _foamTileReady.load(std::memory_order_acquire)) ? _foamTileSrv.get() : nullptr,
				cnoidalLive ? _cnoidalLutSrv.get() : nullptr
			};
			cs::engine::BindFrameShaderResources(context, cs::engine::ShaderStage::kPixel, cs::render::kWaterFoamSlot.first, 3, foamSrvs);

			const bool hydroLive = active && _hydroReady.load(std::memory_order_acquire) &&
			                       _hydroMap.srv && _hydroFlow[_hydroFlowIndex].srv && _hydroInput.srv;
			ID3D11ShaderResourceView* hydroSrvs[3]{
				hydroLive ? _hydroMap.srv.get() : nullptr,
				hydroLive ? _hydroFlow[_hydroFlowIndex].srv.get() : nullptr,
				hydroLive ? _hydroInput.srv.get() : nullptr
			};
			cs::engine::BindFrameShaderResources(context, cs::engine::ShaderStage::kPixel, cs::render::kWaterHydroSlot.first, cs::render::kWaterHydroSlot.count, hydroSrvs);

			const bool ripplesLive = active && _settings.interactiveRipples &&
			                         _rippleReady.load(std::memory_order_acquire) && _rippleOutput.srv;
			ID3D11ShaderResourceView* rippleSrv = ripplesLive ? _rippleOutput.srv.get() : nullptr;
			cs::engine::BindFrameShaderResources(context, cs::engine::ShaderStage::kPixel, cs::render::kWaterRipplesSlot.first, 1u, &rippleSrv);

			const bool riverDetailLive = active && _riverDetailWaveReady.load(std::memory_order_acquire) && _riverDetailWaveSrv;
			const bool riverFoamLive = active && _riverFoamNshReady.load(std::memory_order_acquire) && _riverFoamNshSrv;
			ID3D11ShaderResourceView* riverAssetSrvs[2]{
				riverDetailLive ? _riverDetailWaveSrv.get() : nullptr,
				riverFoamLive ? _riverFoamNshSrv.get() : nullptr
			};
			cs::engine::BindFrameShaderResources(context, cs::engine::ShaderStage::kPixel, cs::render::kWaterRiverAssetsSlot.first, cs::render::kWaterRiverAssetsSlot.count, riverAssetSrvs);
		}
	}

	void WaterEffects::BindCaustics(ID3D11DeviceContext* a_context)
	{
		if (!a_context || !CanBind())
			return;
		_waveFftD3D12.PublishToD3D11(
			a_context, _waveDisplacement.texture.get(), _waveDerivatives.texture.get(), _waveFoam[_waveFoamIndex].texture.get());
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
			UpdateVramBytes();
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

		// Disable back-face culling (two-sided water surface) so steep 3D wave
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
		if (a_context) {
			_waveFftD3D12.PublishToD3D11(
				a_context, _waveDisplacement.texture.get(), _waveDerivatives.texture.get(), _waveFoam[_waveFoamIndex].texture.get());
		}
		if (!a_context || !CanBind() || !_settings.oceanDisplacement ||
			!_waveResourcesReady.load(std::memory_order_acquire) || !_activeWaveDispSrv ||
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
		// Skip far LOD meshes, fog overlay, interior pools, vertex-alpha shallow puddles, and vanilla WADING overlay patches.
		// Root-cause mixed-estuary fix (Stage R1): TESWaterDisplacement::displacementGeometry (WADING) is a small mismatched
		// quad coplanar with the cell water mesh; excluding it from tessellation/BindWaterSelfDepth prevents coplanar Z-fighting
		// when InteractiveRipples=false (preserving kMain Stencil=1 lock) and avoids wasted HS/DS work when InteractiveRipples=true.
		if (vertexDefines->contains("FOG") || vertexDefines->contains("INTERIOR") ||
			vertexDefines->contains("VERTEX_ALPHA_DEPTH") || vertexDefines->contains("WADING")) {
			return;
		}
		if (vertexDefines->contains("LOD")) {
			// LOD water intentionally shares the private writable Z-buffer with nearby tessellated water
			// (explicit isolated branch so compile/bind failures below never leak self-depth state, P2-1).
			if (isSelfDepthPass) {
				BindWaterSelfDepth(a_context, isSslrRayPass);
			}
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
					"WaterEffects: 2x2 sub-patch tessellation compile failed for Water VS 0x{:08X}: VS='{}' HS0='{}' HS1='{}' DS='{}'",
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
			L->info("WaterEffects: compiled 2x2 sub-patch hardware tessellation VS/HS/DS for Water VS 0x{:08X}.", vertexId);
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
		// Bind private writable Z-buffer and TwoSided RS strictly as an atomic group AFTER tessellation succeeds (P2-1).
		if (isSelfDepthPass) {
			BindWaterSelfDepth(a_context, isSslrRayPass);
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
		ID3D11ShaderResourceView* dispSrv = _activeWaveDispSrv;
		ID3D11ShaderResourceView* voronoiSrv = _surfaceAssetsReady.load(std::memory_order_acquire) ? _voronoiLutSrv.get() : nullptr;
		ID3D11ShaderResourceView* windNoiseSrv = _surfaceAssetsReady.load(std::memory_order_acquire) ? _windNoiseSrv.get() : nullptr;
		ID3D11ShaderResourceView* cnoidalSrv = (_settings.shorelineWaves && _cnoidalLutReady.load(std::memory_order_acquire)) ? _cnoidalLutSrv.get() : nullptr;
		const bool hydroLive = _hydroReady.load(std::memory_order_acquire) && _hydroMap.srv && _hydroInput.srv;
		// Bind WaterHydroMap at t113 and dedicated WaterHydroInput (LAND signed depth) at t115; leave t114 (WaterFlowMap) null in DS (P2-2).
		ID3D11ShaderResourceView* dsHydroSrvs[3]{
			hydroLive ? _hydroMap.srv.get() : nullptr,
			nullptr,
			hydroLive ? _hydroInput.srv.get() : nullptr
		};
		ID3D11SamplerState* dsSamplers[2]{ _causticsSampler.get(), cs::render::GetLinearClampSampler() };
		a_context->HSSetShaderResources(cs::render::kWaterHydroSlot.first, 1u, &dsHydroSrvs[0]);
		a_context->HSSetSamplers(1u, 1u, &dsSamplers[1]);
		a_context->DSSetShaderResources(cs::render::kCanonicalDepthSlot, 1u, &depthSrv);
		a_context->DSSetShaderResources(cs::render::kWaterWaveSlot.first, 1u, &dispSrv);
		a_context->DSSetShaderResources(cs::render::kWaterSurfaceAssetsSlot.first + 1u, 1u, &voronoiSrv);
		a_context->DSSetShaderResources(cs::render::kWaterSurfaceAssetsSlot.first + 3u, 1u, &windNoiseSrv);
		a_context->DSSetShaderResources(cs::render::kWaterFoamSlot.first + 2u, 1u, &cnoidalSrv);
		a_context->DSSetShaderResources(cs::render::kWaterHydroSlot.first, cs::render::kWaterHydroSlot.count, dsHydroSrvs);
		a_context->DSSetSamplers(0u, 2u, dsSamplers);
	}

	void WaterEffects::WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4)
	{
		a_fo4.EnabledWaterEffects = _injectionsOperational.load(std::memory_order_acquire) ? 1u : 0u;
		a_fo4.WaterNormalMipBias = a_fo4.EnabledWaterEffects ? _settings.normalMipBias : 0.0f;
		std::uint32_t flags = 0u;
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
			// Derive the 5x5 camera-centered cell ocean mask strictly from WaterHydroCache (P1-4 single model).
			if (const auto* tes = RE::TES::GetSingleton(); tes && !tes->interiorCell && tes->worldSpace) {
				if (const auto worldGrid = _hydroCache.GetWorldGrid(tes->worldSpace)) {
					std::int32_t camCellX = tes->currentGridX;
					std::int32_t camCellY = tes->currentGridY;
					if (const auto cam = cs::engine::GetCapturedWorldCameraRecord(cs::engine::GetFrameCount())) {
						camCellX = static_cast<std::int32_t>(std::floor(cam->PosAdjust.x / 4096.0f));
						camCellY = static_cast<std::int32_t>(std::floor(cam->PosAdjust.y / 4096.0f));
					}
					std::uint32_t hydroOceanMask = 0u;
					for (std::int32_t dy = -2; dy <= 2; ++dy) {
						for (std::int32_t dx = -2; dx <= 2; ++dx) {
							we::HydroCellRecord rec{};
							if (worldGrid->Lookup(camCellX + dx, camCellY + dy, rec) && rec.openSeaFetch > 0u) {
								const auto tile = static_cast<std::uint32_t>((dx + 2) + (dy + 2) * 5);
								hydroOceanMask |= (1u << tile);
							}
						}
					}
					a_fo4.WaterCellOceanMask = hydroOceanMask;
				}
			}
		} else {
			a_fo4.WaterHydroOriginAndExtent = { 0.0f, 0.0f, 0.0f, 0.0f };
		}
		UpdateWeatherState();
		a_fo4.WaterWeatherState = { _oceanSeaState, _riverWindChop, _riverFlowScale, _rainImpact };
		const bool ripplesReady = a_fo4.EnabledWaterEffects && _settings.interactiveRipples &&
		                          _rippleReady.load(std::memory_order_acquire);
		if (ripplesReady) {
			flags |= we::kFlagInteractiveRipples;
			a_fo4.WaterRippleOriginAndInvSize = {
				_rippleOriginWorldX,
				_rippleOriginWorldY,
				1.0f / kRippleWorldSizeUnits,
				1.0f
			};
		} else {
			a_fo4.WaterRippleOriginAndInvSize = { 0.0f, 0.0f, 0.0f, 0.0f };
		}
		if (a_fo4.EnabledWaterEffects && _settings.fluidRiverSurface) {
			flags |= we::kFlagFluidRiverSurface;
		}
		if (a_fo4.EnabledWaterEffects && _riverDetailWaveReady.load(std::memory_order_acquire)) {
			flags |= we::kFlagRiverDetailReady;
		}
		if (a_fo4.EnabledWaterEffects && _settings.fluidRiverOpticsFoam) {
			flags |= we::kFlagFluidRiverOpticsFoam;
		}
		if (a_fo4.EnabledWaterEffects && _riverFoamNshReady.load(std::memory_order_acquire)) {
			flags |= we::kFlagRiverFoamReady;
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
			.Field("ocean_sea_state", static_cast<double>(_oceanSeaState))
			.Field("river_wind_chop", static_cast<double>(_riverWindChop))
			.Field("river_flow_scale", static_cast<double>(_riverFlowScale))
			.Field("rain_impact", static_cast<double>(_rainImpact))
			.Field("ripples_ready", _rippleReady.load(std::memory_order_relaxed))
			.Field("ripple_emitters", static_cast<std::int64_t>(_rippleActiveEmitters))
			.Field("async_wave_fft_active", _asyncWaveActiveThisFrame)
			.Field("async_wave_fft_vram_mib", _waveFftD3D12.GetVramMiB())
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
