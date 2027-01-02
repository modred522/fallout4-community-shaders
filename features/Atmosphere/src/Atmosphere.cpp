#include "Atmosphere.h"
#include "AtmosphereInternal.h"

#include "Celestial.h"
#include "LightLimitFix.h"
#include "Log.h"
#include "LogThrottle.h"
#include "Render/Annotation.h"
#include "Render/ComputePasses.h"
#include "Render/Engine.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/FrameProfiler.h"
#include "Render/FrameState.h"
#include "Render/RenderHooks.h"
#include "Render/ShaderInjection.h"
#include "Render/SharedData.h"
#include "Render/SharedDataLayout.h"
#include "Render/SkyReflectionCube.h"
#include "Render/SubstrateSlots.h"
#include "Render/SunShadowLights.h"
#include "SkySync.h"
#include "Telemetry/Telemetry.h"
#include "UI/NativeWidgetsBridge.h"
#include "Utils/CSUtil.h"
#include "World/Sky.h"
#include "World/SunPlacement.h"
#include "World/Weather/Core.h"

#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>

namespace cs::features
{
	using namespace atmosphere::detail;

	namespace
	{
		auto* L = cs::log::Get("cs.feature.atmosphere");
		namespace at = atmosphere;

		constexpr auto kLutPath = L"Data\\Shaders\\FO4\\Atmosphere\\LutCS.hlsl";
		constexpr auto kAerialPath = L"Data\\Shaders\\FO4\\Atmosphere\\AerialCS.hlsl";
		constexpr auto kFroxelPath = L"Data\\Shaders\\FO4\\Atmosphere\\FroxelCS.hlsl";
		constexpr auto kSkyFogPath = L"Data\\Shaders\\FO4\\Atmosphere\\SkyFogCS.hlsl";

		winrt::com_ptr<ID3D11ComputeShader> Compile(std::string_view a_name, const char* a_entry, const wchar_t* a_path = kLutPath, const cs::util::ShaderDefines& a_defines = {})
		{
			auto shader = cs::util::CompileShaderAs<ID3D11ComputeShader>(a_path, a_defines, a_entry);
			if (shader)
				cs::util::detail::SetShaderName(shader.get(), a_name);
			else
				L->error("Sky & Atmosphere: {} did not compile", a_name);
			return shader;
		}
	}

	Atmosphere* Atmosphere::GetSingleton()
	{
		static Atmosphere instance;
		return &instance;
	}

	bool Atmosphere::Configure(const toml::table& a_config, std::string& a_error)
	{
		if (!_live.Configure(a_config, a_error) || !_weather.Configure(a_config.get("weather"), a_error))
			return false;
		for (const auto& warning : _weather.Warnings())
			L->warn("Sky & Atmosphere: weather {}", warning);
		cs::weather::Attach(_weather, std::function<Settings()>([this] { return _live.Get(); }));
		_frameSettings = _live.Get();
		return true;
	}

	void Atmosphere::Load()
	{
		if (!cs::engine::RegisterFeatureShaderBindings(*this, [this](cs::engine::ShaderReplacementRegistration& a_registration) {
				using Target = cs::engine::ShaderInjectionTarget;
				const auto target = a_registration.targetId;
				if (target == Target::kBsSky || target == Target::kBsdfComposite || target == Target::kEffect || target == Target::kDistantTree || target == Target::kBsWater) {
					const bool isWater = (target == Target::kBsWater);
					a_registration.bind = [this, isWater](ID3D11DeviceContext* a_context) { BindConsumers(a_context, isWater); };
					// The sky keeps its ATMOSPHERE branch while the feature is off; the marker then holds it on the stock colors.
					a_registration.bindWhileDisabled = true;
				}
			})) {
			FailLoad(std::string(GetRegistrationFailureMessage()));
			return;
		}
		if (!cs::engine::RegisterFeatureShaderBindings("AtmosphereCloudShadows", _cloudShadowsDefines,
				[this](cs::engine::ShaderReplacementRegistration& a_registration) {
					a_registration.bind = [this](ID3D11DeviceContext* a_context) { BindCloudShadows(a_context); };
				})) {
			FailLoad("Sky & Atmosphere could not register its volumetric cloud shadow shader define.");
			return;
		}
		if (!cs::engine::AcquireSunCascadeMirror())
			L->warn("Sky & Atmosphere: no shared sun cascade mirror; volumetric fog runs without sun shadows.");
		// The sky as drawn, for the kept weathers' fog color (Fog.hlsli SkyMatch).
		_skyCubeConsumer = cs::engine::RegisterSkyReflectionCubeConsumer(*this, "Atmosphere",
			[this] { return IsEnabled() && _needsSkyFog.load(std::memory_order_relaxed); });
		if (!_skyCubeConsumer)
			L->warn("Sky & Atmosphere: no sky reflection cube; the fog keeps its own colors.");
		// Before the sky reflection cube (default priority) draws the sky at the same hook.
		if (!cs::engine::RegisterPreWaterUpdate(*this, [this] { OnFrame(); }, cs::engine::HookPriority::Early)) {
			FailLoad("Sky & Atmosphere needs the water-update render hook.");
			return;
		}
		// Interiors run no water update; the prepass hook (before the shared data upload) covers them, once a frame.
		if (!cs::engine::RegisterPreDeferredPrePass(*this, [this] { OnFrame(); }, cs::engine::HookPriority::Early))
			L->warn("Sky & Atmosphere: no prepass hook; interiors keep the stock fog.");
		// Composite volumetric clouds and procedural 3D lightning bolts over the sky after the sky draws.
		cs::engine::RegisterPostForwardSky(*this, [this] {
			if (!CanRun() || !_produced.load(std::memory_order_acquire))
				return;
			auto* context = cs::engine::GetImmediateContext();
			if (!context)
				return;
			if (_volumetricClouds && _volumetricClouds->Traced()) {
				_volumetricClouds->Composite(context);
				if (_lightningBolt && !_inputs.interior && _settings.cloudLightning && _settings.cloudLightningBolts) {
					const float physicalShare = 1.0f - std::clamp(_inputs.keptSkyBlend, 0.0f, 1.0f);
					const auto dynamic = cs::weather::CurrentDynamicState();
					if (physicalShare > 0.0f && dynamic.lightningActive && dynamic.lightningBoltPulse > 0.0f &&
						dynamic.lightningBoltKind != cs::weather::lightning::BoltKind::kSheet) {
						// Anchored strictly to climate white TOA sun calibration (FO4 light units; estimate ~26x TOA sun,
						// calibrated so the razor I7 plasma core stays blazing white without detonating downstream bloom
						// while unified atmospheric corona/APSF softly illuminates trunk and all branches together).
						constexpr float kBoltCoreSunScale = 26.0f;
						const float sunRef = _inputs.sunIlluminance > 0.0f ? _inputs.sunIlluminance : _settings.sunIlluminance;
						const float coreScale = sunRef * kBoltCoreSunScale * std::clamp(_settings.lightningIntensity, 0.0f, 4.0f) * physicalShare;
						const float cloudBaseRelKm = (std::max)(dynamic.lightningCloudBaseKm - (std::max)(_inputs.cameraZKm, 0.0f), 0.35f);
						const atmosphere::LightningBoltInputs boltInputs{
							.strikeId = dynamic.lightningStrikeId,
							.seed = dynamic.lightningSeed,
							.kind = dynamic.lightningBoltKind,
							.anchorRelKm = { dynamic.lightningRelKm[0], dynamic.lightningRelKm[1], dynamic.lightningRelKm[2] },
							.cloudBaseRelKm = cloudBaseRelKm,
							.groundZRelKm = dynamic.lightningGroundZRelKm,
							.baseLightRgb = { dynamic.lightningColor[0] * coreScale, dynamic.lightningColor[1] * coreScale,
								dynamic.lightningColor[2] * coreScale },
							.trunkPulse = dynamic.lightningBoltPulse,
							.branchPulse = dynamic.lightningBranchPulse,
							.leaderProgress = dynamic.lightningLeaderProgress,
							.returnWave = dynamic.lightningReturnWave,
							.dartProgress = dynamic.lightningDartProgress,
							.elapsedSec = dynamic.lightningElapsedSec
						};
						const auto consumer = GetConsumerViews(false);
						const atmosphere::LightningBoltViews boltViews{
							.sceneDepth = cs::engine::GetDepthStencilDepthSRV(RE::BSGraphics::DepthStencilTargetID::kMain),
							.cloudHistory = _volumetricClouds->CloudHistory(),
							.cloudMask = _volumetricClouds->CloudMask(),
							.transmittance = consumer.sky[0],
							.skyView = consumer.sky[1],
							.aerial = consumer.sky[2],
							.ambient = consumer.sky[3],
							.froxel = consumer.froxel[0],
							.skyFog = consumer.froxel[1],
							.farFog = consumer.shafts[0],
							.skyShadow = consumer.shafts[1]
						};
						_lightningBolt->Render(context, boltInputs, boltViews);
					}
				}
			}
		});
		if (!cs::engine::RegisterPreDeferredComposite(*this, [this] { OnPreComposite(); }))
			L->warn("Sky & Atmosphere: no deferred-composite hook; the stock fog stays.");
		_registrationsReady.store(true, std::memory_order_release);
	}

	bool Atmosphere::PrepareInjectionVariants(std::string& a_error)
	{
		return cs::engine::ValidateShaderInjectionRoutes("AtmosphereCloudShadows", a_error);
	}

	ID3D11ShaderResourceView* Atmosphere::GetCloudShadowsSRV() const noexcept
	{
		const bool active = CanRun() && !_inputs.interior && _settings.volumetricClouds && _settings.cloudShadows &&
		                    _settings.cloudReplaceLayers && (_inputs.groundSunFromModel || _inputs.groundMoonFromModel);
		return active && _volumetricClouds ? _volumetricClouds->OcclusionCubeSRV() : nullptr;
	}

	void Atmosphere::BindCloudShadows(ID3D11DeviceContext* a_context) const noexcept
	{
		if (!a_context)
			return;
		ID3D11ShaderResourceView* srv = GetCloudShadowsSRV();
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kCloudShadowsSlot.first, 1, &srv);
	}

	void Atmosphere::CollectStartupShaders(std::vector<util::PrewarmShaderSpec>& a_out) const
	{
		if (!_registrationsReady)
			return;
		const std::vector<std::pair<std::string, std::string>> substrate{ { "FO4CS_SUBSTRATE", "1" } };
		at::VolumetricClouds::CollectStartupShaders(a_out);
		a_out.push_back({ kFroxelPath, substrate, "cs_5_0", "CS_FroxelInject", true });
		a_out.push_back({ kFroxelPath, substrate, "cs_5_0", "CS_FroxelIntegrate" });
		a_out.push_back({ kAerialPath, substrate, "cs_5_0", "CS_AerialPerspective" });
		a_out.push_back({ kAerialPath, substrate, "cs_5_0", "CS_AerialPerspectiveShafts" });
		a_out.push_back({ kLutPath, {}, "cs_5_0", "CS_Transmittance" });
		a_out.push_back({ kLutPath, {}, "cs_5_0", "CS_MultiScattering" });
		a_out.push_back({ kLutPath, {}, "cs_5_0", "CS_SkyView" });
		a_out.push_back({ kLutPath, {}, "cs_5_0", "CS_SkyAmbient" });
		a_out.push_back({ kSkyFogPath, {}, "cs_5_0", "CS_SkyFogCube" });
		a_out.push_back({ L"Data\\Shaders\\FO4\\Atmosphere\\CelestialCS.hlsl", substrate, "cs_5_0", "CS_CelestialLayers" });
		a_out.push_back({ L"Data\\Shaders\\FO4\\Atmosphere\\CelestialCS.hlsl", substrate, "cs_5_0", "CS_CelestialSources" });
		a_out.push_back({ L"Data\\Shaders\\FO4\\Atmosphere\\LightningBolt.hlsl", { { "FO4CS_SUBSTRATE", "1" }, { "LIGHTNING_BOLT_VS", "1" } }, "vs_5_0", "VS_LightningBolt" });
		a_out.push_back({ L"Data\\Shaders\\FO4\\Atmosphere\\LightningBolt.hlsl", { { "FO4CS_SUBSTRATE", "1" }, { "LIGHTNING_BOLT_PS", "1" } }, "ps_5_0", "PS_LightningBolt" });
	}

	void Atmosphere::OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device)
	{
		if (!_registrationsReady || !a_device)
			return;
		try {
			_failed = !CreateResources(a_device);
		} catch (const std::exception& e) {
			L->error("Sky & Atmosphere: resource setup failed: {}", e.what());
			_failed = true;
		}
		if (_failed)
			L->error("Sky & Atmosphere is off: the stock sky stays.");
	}

	bool Atmosphere::CompilePasses()
	{
		const cs::util::ShaderDefines froxelDefines{ { "FO4CS_SUBSTRATE", "1" } };
		auto transmittance = Compile("Atmosphere/Transmittance.CS", "CS_Transmittance");
		auto multiScattering = Compile("Atmosphere/MultiScattering.CS", "CS_MultiScattering");
		auto skyView = Compile("Atmosphere/SkyView.CS", "CS_SkyView");
		auto ambient = Compile("Atmosphere/SkyAmbient.CS", "CS_SkyAmbient");
		auto aerial = Compile("Atmosphere/AerialPerspective.CS", "CS_AerialPerspective", kAerialPath, { { "FO4CS_SUBSTRATE", "1" } });
		auto aerialShafts = Compile("Atmosphere/AerialPerspectiveShafts.CS", "CS_AerialPerspectiveShafts", kAerialPath, { { "FO4CS_SUBSTRATE", "1" } });
		auto inject = Compile("Atmosphere/FroxelInject.CS", "CS_FroxelInject", kFroxelPath, froxelDefines);
		auto integrate = Compile("Atmosphere/FroxelIntegrate.CS", "CS_FroxelIntegrate", kFroxelPath, froxelDefines);
		auto skyFog = Compile("Atmosphere/SkyFogCube.CS", "CS_SkyFogCube", kSkyFogPath);
		// At startup a missing pass turns its consumer off; a reload keeps the previous set unless all compile.
		const bool complete = transmittance && multiScattering && skyView && ambient && aerial && aerialShafts && inject && integrate && skyFog;
		if (!complete && _transmittanceCS)
			return false;
		_transmittanceCS = std::move(transmittance);
		_multiScatteringCS = std::move(multiScattering);
		_skyViewCS = std::move(skyView);
		_ambientCS = std::move(ambient);
		_aerialCS = std::move(aerial);
		_aerialShaftsCS = std::move(aerialShafts);
		_injectCS = std::move(inject);
		_integrateCS = std::move(integrate);
		_skyFogCS = std::move(skyFog);
		return complete;
	}

	bool Atmosphere::ReloadShaders(std::string& a_error)
	{
		if (_failed || !_transmittanceCS) {
			a_error = "the feature's resources are not set up";
			return false;
		}
		if (!CompilePasses()) {
			a_error = "an atmosphere pass did not compile (see the log); the previous shaders stay";
			return false;
		}
		if (_volumetricClouds && !_volumetricClouds->ReloadShaders()) {
			a_error = "a volumetric cloud shader did not compile (see the log); the previous shaders stay";
			return false;
		}
		if (_lightningBolt && !_lightningBolt->ReloadShaders()) {
			a_error = "a lightning bolt shader did not compile (see the log); the previous shaders stay";
			return false;
		}
		if (_brightSources && !_brightSources->ReloadShaders()) {
			a_error = "a bright source shader did not compile (see the log); the previous shaders stay";
			return false;
		}
		at::FrameScheduler::Invalidate(_mediumTask);
		at::FrameScheduler::Invalidate(_skyViewTask);
		L->info("Sky & Atmosphere: shaders reloaded");
		return true;
	}

	bool Atmosphere::CreateResources(ID3D11Device* a_device)
	{
		_lutCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<LutCB>());
		_lutCB->SetName("Atmosphere/Lut.Buffer");
		_transmittance = cs::render::CreateComputeTexture(kTransmittanceWidth, kTransmittanceHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, "Atmosphere/Transmittance");
		_multiScattering = cs::render::CreateComputeTexture(kMultiScatteringSize, kMultiScatteringSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "Atmosphere/MultiScattering");
		if (!_transmittance || !_multiScattering)
			return false;

		const D3D11_TEXTURE2D_DESC skyView{
			.Width = kSkyViewWidth,
			.Height = kSkyViewHeight,
			.MipLevels = 1,
			.ArraySize = kSkyViewSlices,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		const D3D11_SHADER_RESOURCE_VIEW_DESC srv{
			.Format = skyView.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY,
			.Texture2DArray = { .MostDetailedMip = 0, .MipLevels = 1, .FirstArraySlice = 0, .ArraySize = kSkyViewSlices }
		};
		const D3D11_UNORDERED_ACCESS_VIEW_DESC uav{
			.Format = skyView.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY,
			.Texture2DArray = { .MipSlice = 0, .FirstArraySlice = 0, .ArraySize = kSkyViewSlices }
		};
		if (FAILED(a_device->CreateTexture2D(&skyView, nullptr, _skyView.put())) ||
			FAILED(a_device->CreateShaderResourceView(_skyView.get(), &srv, _skyViewSRV.put())) ||
			FAILED(a_device->CreateUnorderedAccessView(_skyView.get(), &uav, _skyViewUAV.put())))
			return false;
		cs::render::annotation::SetName(_skyView.get(), "Atmosphere/SkyView");
		_skyViewMoonFilled = false;

		CompilePasses();

		// Texel 0 the mean radiance over the sphere, 1-3 its first moment per axis (L1 harmonics: the clouds' sky light by direction),
		// 4 the light on a level white surface above the clouds (an overcast deck's colour), 5-7 the light under the deck, 8 the
		// mean without the middle and high sheets (their own light), 9-10 the ground-free upper-hemisphere sky mean and Z moment.
		_ambient = cs::render::CreateComputeTexture(kAmbientTexels, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, "Atmosphere/Ambient");
		{
			// The ground ambient's copies of it (W3.5), read back without waiting.
			D3D11_TEXTURE2D_DESC staging{};
			staging.Width = kAmbientTexels;
			staging.Height = 1;
			staging.MipLevels = 1;
			staging.ArraySize = 1;
			staging.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			staging.SampleDesc.Count = 1;
			staging.Usage = D3D11_USAGE_STAGING;
			staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			for (auto& texture : _ambientStaging) {
				if (SUCCEEDED(a_device->CreateTexture2D(&staging, nullptr, texture.put())))
					cs::render::annotation::SetName(texture.get(), "Atmosphere/Ambient.Readback");
			}
		}
		const D3D11_TEXTURE3D_DESC aerial{
			.Width = kAerialSize,
			.Height = kAerialSize,
			.Depth = kAerialSize,
			.MipLevels = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		if (!_ambient || FAILED(a_device->CreateTexture3D(&aerial, nullptr, _aerial.put())) ||
			FAILED(a_device->CreateShaderResourceView(_aerial.get(), nullptr, _aerialSRV.put())) ||
			FAILED(a_device->CreateUnorderedAccessView(_aerial.get(), nullptr, _aerialUAV.put())))
			return false;
		cs::render::annotation::SetName(_aerial.get(), "Atmosphere/AerialPerspective");
		if (!_ambientCS || !_aerialCS)
			L->warn("Sky & Atmosphere: the fog passes did not compile; the stock fog stays.");
		{
			const D3D11_TEXTURE2D_DESC skyFog{
				.Width = kSkyFogSize,
				.Height = kSkyFogSize,
				.MipLevels = kSkyFogMips,
				.ArraySize = 6,
				.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
				.SampleDesc = { 1, 0 },
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS,
				.CPUAccessFlags = 0,
				.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE | D3D11_RESOURCE_MISC_GENERATE_MIPS
			};
			D3D11_SHADER_RESOURCE_VIEW_DESC skyFogSRV{ .Format = skyFog.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE };
			skyFogSRV.TextureCube = { .MostDetailedMip = 0, .MipLevels = kSkyFogMips };
			const D3D11_UNORDERED_ACCESS_VIEW_DESC skyFogUAV{
				.Format = skyFog.Format,
				.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY,
				.Texture2DArray = { .MipSlice = 0, .FirstArraySlice = 0, .ArraySize = 6 }
			};
			_skyFogCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<SkyFogCB>());
			_skyFogCB->SetName("Atmosphere/SkyFog.Buffer");
			if (!_skyFogCS || FAILED(a_device->CreateTexture2D(&skyFog, nullptr, _skyFog.put())) ||
				FAILED(a_device->CreateShaderResourceView(_skyFog.get(), &skyFogSRV, _skyFogSRV.put())) ||
				FAILED(a_device->CreateUnorderedAccessView(_skyFog.get(), &skyFogUAV, _skyFogUAV.put()))) {
				_skyFogSRV = nullptr;
				_skyFogUAV = nullptr;
				L->warn("Sky & Atmosphere: the sky-matched fog cube is unavailable; the fog keeps its own colors.");
			} else {
				cs::render::annotation::SetName(_skyFog.get(), "Atmosphere/SkyFogCube");
			}
		}
		if (auto clouds = std::make_unique<atmosphere::VolumetricClouds>(); clouds->Create(a_device))
			_volumetricClouds = std::move(clouds);
		if (auto bolt = std::make_unique<atmosphere::LightningBoltRenderer>(); bolt->Create(a_device))
			_lightningBolt = std::move(bolt);
		if (auto sources = std::make_unique<atmosphere::celestial::BrightSources>(); sources->Create(a_device))
			_brightSources = std::move(sources);
		_froxelCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<FroxelCB>());
		_froxelCB->SetName("Atmosphere/Froxel.Buffer");
		_beerShadowCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<BeerShadowCB>());
		_beerShadowCB->SetName("Atmosphere/BeerShadow.Buffer");
		_beerShadowCB->Update(BeerShadowCB{});
		if (!_injectCS || !_integrateCS)
			L->warn("Sky & Atmosphere: the volumetric light did not compile; the analytic fog stays.");
		return _transmittanceCS && _multiScatteringCS && _skyViewCS;
	}

	void Atmosphere::OnEnabledChanged(bool) noexcept
	{
		at::FrameScheduler::Invalidate(_mediumTask);
		at::FrameScheduler::Invalidate(_skyViewTask);
		_produced.store(false, std::memory_order_release);
		_physicalGroundIrradiance.store(0.0f, std::memory_order_relaxed);
		_bsmValid = false;
		_farShaftsValid.store(false, std::memory_order_release);
		cs::engine::SuppressSunLensFlare(false);
		ReleaseGroundSun();
	}

	// The callbacks stop but WriteSharedData still runs for an enabled feature: stop publishing the last parameters and
	// give the engine its own godrays back.
	void Atmosphere::OnRuntimeQuarantined(std::string_view, std::string_view) noexcept
	{
		_produced.store(false, std::memory_order_release);
		_physicalGroundIrradiance.store(0.0f, std::memory_order_relaxed);
		_froxelValid.store(false, std::memory_order_release);
		_bsmValid = false;
		_farShaftsValid.store(false, std::memory_order_release);
		SkySync::GetSingleton()->RequestGodrayScale(1.0f);
		cs::engine::SuppressSunLensFlare(false);
		ReleaseGroundSun();
	}

	void Atmosphere::ResetHistory() noexcept
	{
		_historyValid = false;
		_bsmValid = false;
		_farShaftsValid.store(false, std::memory_order_release);
		_snapFrames = 3;
		_skyFogValid.store(false, std::memory_order_release);
		at::FrameScheduler::Invalidate(_mediumTask);
		at::FrameScheduler::Invalidate(_skyFogTask);
		if (_volumetricClouds)
			_volumetricClouds->Invalidate();
		if (_lightningBolt)
			_lightningBolt->Invalidate();
		if (_brightSources)
			_brightSources->Reset();
	}

	void Atmosphere::OnFrame()
	{
		const auto frame = cs::engine::GetFrameCount();
		if (frame == _lastFrame)
			return;
		_lastFrame = frame;
		_inputs.interior = cs::engine::IsInterior();
		// Evaluate per-weather overrides against neutral defaults, then compose user's global sliders on top so
		// per-weather TOMLs never silently overwrite FogDensity, Haze, CloudAmbient, etc. outdoors.
		const auto userSettings = _live.Get();
		const auto weatherOnly = cs::weather::Evaluate(_weather, atmosphere::Settings{});
		_frameSettings = atmosphere::ComposeWeatherAndUserSettings(userSettings, weatherOnly);
		if (!CanRun() || (_inputs.interior && !(_settings.volumetricInteriors && _settings.fog)) || (!_inputs.interior && cs::engine::IsSkyHidden())) {
			_produced.store(false, std::memory_order_release);
			_physicalGroundIrradiance.store(0.0f, std::memory_order_relaxed);
			SkySync::GetSingleton()->RequestGodrayScale(1.0f);
			cs::engine::SuppressSunLensFlare(false);
			if (CanRun() && _inputs.interior && _settings.syncExteriorWeatherIndoors)
				UpdateInteriorWeatherSync();
			else
				ReleaseGroundSun();
			return;
		}
		auto* context = cs::engine::GetImmediateContext();
		if (!context)
			return;
		_scheduler.BeginFrame(++_frames);
		if (cs::render::GetFrameState().HasReset(cs::render::kWorldAnchoredResets))
			ResetHistory();
		UpdateInputs();
		// Waiting, sleeping, setting the hour or instant weather cuts jump the sky: FO4 updates sky->currentGameHour on
		// the cut frame and updates the sun/moon node transforms one tick later, so detect discontinuities in hour,
		// light direction (> 2 deg/frame) and instant weather switches to avoid multi-frame stale cloud lighting.
		bool skyCut = false;
		if (_lastGameHour >= 0.0f) {
			const float jump = std::abs(_inputs.gameHour - _lastGameHour);
			if ((std::min)(jump, 24.0f - jump) > 0.25f)
				skyCut = true;
		}
		constexpr float kDirectionCutCos = 0.9994f;  // cos(2 deg); normal sky drift is < 0.01 deg/frame
		if (_lastSunValid && (_inputs.sunDir.x * _lastSunDir.x + _inputs.sunDir.y * _lastSunDir.y + _inputs.sunDir.z * _lastSunDir.z) < kDirectionCutCos)
			skyCut = true;
		if (_inputs.moonVisible && _lastMoonVisible &&
			(_inputs.moonDir.x * _lastMoonDir.x + _inputs.moonDir.y * _lastMoonDir.y + _inputs.moonDir.z * _lastMoonDir.z) < kDirectionCutCos)
			skyCut = true;
		if (_lastWeatherID != 0 && _inputs.weatherID != 0 && _inputs.weatherID != _lastWeatherID && cs::weather::Current().pct >= 0.999f)
			skyCut = true;
		if (skyCut)
			ResetHistory();
		_lastGameHour = _inputs.gameHour;
		_lastSunDir = _inputs.sunDir;
		_lastSunValid = true;
		_lastMoonDir = _inputs.moonDir;
		_lastMoonVisible = _inputs.moonVisible;
		_lastWeatherID = _inputs.weatherID;
		_params = BuildParams();
		UpdateGroundLight();
		// The sky's own sun takes the camera's glare instead of the weather's painted lens flare.
		cs::engine::SuppressSunLensFlare(_params[ATMOSPHERE_ROW_CELESTIAL].z > 0.5f);
		if (_snapFrames > 0)
			--_snapFrames;
		CS_LOG_EVERY_MS(L, 3000, spdlog::level::info,
			"Sky & Atmosphere: hour {:.2f}, sun ({:.3f}, {:.3f}, {:.3f}) illuminance {:.3f}, light z {:.3f}, moon z {:.3f} illuminance {:.4f} ({}), camera {:.3f} km, visibility {:.2f}, haze {:.2f}, climate {:.2f}-{:.2f} / {:.2f}-{:.2f}, lift {:.1f} deg, sky luminance {:.4f}, ground sun {} ({:.3f}, {:.3f}, {:.3f})",
			_inputs.gameHour, _inputs.sunDir.x, _inputs.sunDir.y, _inputs.sunDir.z, _inputs.sunIlluminance, _inputs.lightZ, _inputs.moonDir.z,
			_inputs.moonIlluminance, _inputs.moonVisible ? "visible" : "hidden", _inputs.cameraAltitudeKm, _inputs.visibility, _inputs.weatherHaze,
			_inputs.sunriseBegin, _inputs.sunriseEnd, _inputs.sunsetBegin, _inputs.sunsetEnd, _inputs.twilightLift * 180.0f / kPi,
			_inputs.physicalLuminance, _inputs.groundSunFromModel ? "model" : "game", _groundSunLight[0], _groundSunLight[1], _groundSunLight[2]);
		// The ground ambient's check (W3.5): the model's up and down colours, against the ambient the weather line logs (the
		// engine's directional ambient facing up, the model's up colour wherever Sky Sync takes it).
		if (_modelAmbientActive)
			CS_LOG_EVERY_MS(L, 3000, spdlog::level::info, "Sky & Atmosphere: model ambient up ({:.4f}, {:.4f}, {:.4f}) down ({:.4f}, {:.4f}, {:.4f})",
				_modelAmbient[12], _modelAmbient[13], _modelAmbient[14], _modelAmbient[15], _modelAmbient[16], _modelAmbient[17]);
		CS_LOG_EVERY_MS(L, 3000, spdlog::level::info, "Sky & Atmosphere: weather {:08X}, interior {}, fog sigma {:.3f}/km, veil {:.2f}, max {:.2f}, authored fog ({:.3f}, {:.3f}, {:.3f}), cloud template {} (from {}) coverage {:.2f} type {:.2f} base {:.2f} km thickness {:.2f} km density {:.0f} kept {:.2f}, deck {:.2f} tau {:.1f}",
			_inputs.weatherID, _inputs.interior, _inputs.fogSigma, _inputs.fogVeil, _inputs.fogMaxOpacity, _inputs.authoredFog.x, _inputs.authoredFog.y, _inputs.authoredFog.z,
			_inputs.cloudTemplate, _inputs.cloudLastTemplate, _inputs.cloudCoverage, _inputs.cloudType, _inputs.cloudBase, _inputs.cloudThickness, _inputs.cloudDensity, _inputs.keptSkyBlend, _inputs.deckShare, _inputs.deckOpticalDepth);
		try {
			RenderLuts(context, _params);
		} catch (const std::exception& e) {
			CS_LOG_EVERY_MS(L, 5000, spdlog::level::err, "Sky & Atmosphere: frame skipped: {}", e.what());
			_produced.store(false, std::memory_order_release);
			return;
		}
		_produced.store(_mediumValid, std::memory_order_release);
	}

	Atmosphere::ConsumerViews Atmosphere::GetConsumerViews(bool a_cubeCapture, bool a_waterReflection) const
	{
		const bool ready = _produced.load(std::memory_order_acquire) && _transmittance && _skyViewSRV;
		const bool ambient = ready && _ambientValid && _ambient;
		const bool fog = ambient && _aerialValid.load(std::memory_order_acquire);
		const bool shafts = fog && _farShaftsValid.load(std::memory_order_acquire) && _aerialShaftsSRV && _farFogSRV && _skyShadow;
		ConsumerViews views;
		// The ambient also without the fog: the sky takes an overcast deck's colour from it (Fog.hlsli DeckLight).
		views.sky = { ready ? _transmittance->srv.get() : nullptr, ready ? _skyViewSRV.get() : nullptr, shafts ? _aerialShaftsSRV.get() : (fog ? _aerialSRV.get() : nullptr),
			ambient ? _ambient->srv.get() : nullptr };
		views.froxel = { fog && _froxelValid.load(std::memory_order_acquire) ? _integratedSRV.get() : nullptr,
			fog && _skyFogWeight.load(std::memory_order_relaxed) > 0.0f ? _skyFogSRV.get() : nullptr };
		// The clouds for the reflection cube and water sky reflections (kBsSky main view takes PostForwardSky's
		// composite so CloudCube stays unbound there), plus their opacity over the main view for celestial bodies.
		const bool clouds = ready && _volumetricClouds && CloudLayersReplaced() > 0.0f;
		views.clouds = { clouds && (a_cubeCapture || a_waterReflection) ? _volumetricClouds->CloudCube() : nullptr, clouds && !a_cubeCapture ? _volumetricClouds->CloudMask() : nullptr };
		views.shafts = { shafts && !a_cubeCapture ? _farFogSRV.get() : nullptr, shafts && !a_cubeCapture ? _skyShadow->srv.get() : nullptr };
		return views;
	}

	void Atmosphere::BindConsumers(ID3D11DeviceContext* a_context, bool a_waterReflection)
	{
		if (!a_context)
			return;
		const bool offscreenReflection = cs::engine::GetSkyReflectionCubeCapture().has_value() || cs::engine::IsInWaterUpdate();
		auto views = GetConsumerViews(offscreenReflection, a_waterReflection);
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kAtmosphereSkySlot.first, 4, views.sky.data());
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kAtmosphereFroxelSlot.first, 2, views.froxel.data());
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kAtmosphereCloudSlot.first, 2, views.clouds.data());
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kAtmosphereShaftsSlot.first, 2, views.shafts.data());
	}

	void Atmosphere::OnPreComposite()
	{
		if (!_inputs.interior && _settings.volumetricClouds) {
			UINT width = 0, height = 0;
			const auto cloudInputs = PrepareCloudInputs(width, height);
			if (auto* context = cs::engine::GetImmediateContext())
				UpdateBeerShadowMap(context, cloudInputs ? &*cloudInputs : nullptr);
			RenderFog();
			RenderClouds(cloudInputs ? &*cloudInputs : nullptr, width, height);
			UpdateBrightSources();
			return;
		}
		_bsmValid = false;
		_farShaftsValid.store(false, std::memory_order_release);
		RenderClouds();
		RenderFog();
		UpdateBrightSources();
	}

	void Atmosphere::WriteSharedData(cs::render::SharedFeatureDataCB& a_feature, cs::render::FO4SharedDataCB& a_fo4)
	{
		// By night the clouds' shadows follow the moon that lights the ground (W3.5). The host's sun disc
		// direction is the cloud shadows' (the shadow cube kernel traces toward it, the surfaces look the cube up along it),
		// and by night it points below the horizon.
		if (_inputs.groundMoonFromModel && _inputs.moonVisible && SkySync::GetSingleton()->LightsFromMoon())
			a_fo4.SunDiscDirection = { _inputs.moonDir.x, _inputs.moonDir.y, _inputs.moonDir.z, 0.0f };
		const bool produced = _produced.load(std::memory_order_acquire);
		const float replaced = CloudLayersReplaced();
		const bool surfaceCloudShadows = produced && CanRun() && !_inputs.interior && _settings.volumetricClouds &&
		                                 _settings.cloudShadows && _settings.cloudReplaceLayers && replaced > 0.0f &&
		                                 (_inputs.groundSunFromModel || _inputs.groundMoonFromModel) &&
		                                 _volumetricClouds && _volumetricClouds->OcclusionCubeSRV() != nullptr;
		a_feature.cloudShadowsSettings = { .Opacity = surfaceCloudShadows ? std::clamp(_settings.cloudShadowStrength * replaced, 0.0f, 1.0f) : 0.0f };
		if (!produced)
			return;
		static_assert(sizeof(Params) == sizeof(a_fo4.AtmosphereData), "FO4SharedDataCB::AtmosphereData holds ATMOSPHERE_ROW_COUNT rows");
		std::memcpy(a_fo4.AtmosphereData, _params.data(), sizeof(a_fo4.AtmosphereData));
		if (!_inputs.interior && _settings.cloudLightning) {
			const float physicalShare = 1.0f - std::clamp(_inputs.keptSkyBlend, 0.0f, 1.0f);
			const auto dynamic = cs::weather::CurrentDynamicState();
			if (physicalShare > 0.0f && dynamic.lightningActive && dynamic.lightningPulse > 0.0f && dynamic.lightningRadiusKm > 0.0f) {
				// Anchored solely to the climate's white TOA sun calibration (FO4 light units * km^2, i.e., luminous
				// intensity I so E(d) = I / (d^2 + R^2) conserves optical energy independently of core radius R).
				// Turman 1978 (JGR 83:5019) & Guo & Krider 1982 (JGR 87:8913): strong thunderstorm discharges reach
				// peak optical power ~3e9 W -> luminous intensity I ~ 2.4e10 cd ~ 0.24 * E_sun * km^2 (at 100k lux);
				// paired with branched core radius R ~ 0.83 km so core peak E(0) ~ 0.35 E_sun stays clip-free while
				// illuminating surrounding 2-3 km thunderhead billows cleanly.
				constexpr float kLightningSunIntensityKm2 = 0.24f;
				const float sunRef = _inputs.sunIlluminance > 0.0f ? _inputs.sunIlluminance : _settings.sunIlluminance;
				const float intensityKm2 = sunRef * kLightningSunIntensityKm2 * std::clamp(_settings.lightningIntensity, 0.0f, 4.0f) *
				                           dynamic.lightningPulse * physicalShare;
				a_fo4.WeatherLightningPos = { dynamic.lightningRelKm[0], dynamic.lightningRelKm[1], dynamic.lightningRelKm[2], dynamic.lightningRadiusKm };
				a_fo4.WeatherLightningLight = { dynamic.lightningColor[0] * intensityKm2, dynamic.lightningColor[1] * intensityKm2,
					dynamic.lightningColor[2] * intensityKm2, dynamic.lightningPulse * physicalShare };
			}
		}
	}

	void Atmosphere::CollectTelemetry(cs::telemetry::Sink& a_sink) const
	{
		a_sink.Field("produced", _produced.load(std::memory_order_acquire));
		a_sink.Field("sun_dir_z", static_cast<double>(_inputs.sunDir.z));
		a_sink.Field("moon_dir_z", static_cast<double>(_inputs.moonDir.z));
		a_sink.Field("moon_visible", _inputs.moonVisible);
		a_sink.Field("camera_altitude_km", static_cast<double>(_inputs.cameraAltitudeKm));
		a_sink.Field("sun_illuminance", static_cast<double>(_inputs.sunIlluminance));
		a_sink.Field("moon_illuminance", static_cast<double>(_inputs.moonIlluminance));
		a_sink.Field("sun_fixed", _fixedSun.valid);
		a_sink.Field("sun_top", static_cast<double>(_fixedSun.top));
		a_sink.Field("noon_sun_z", static_cast<double>(_fixedSun.noonZ));
		a_sink.Field("visibility", static_cast<double>(_inputs.visibility));
		a_sink.Field("weather_haze", static_cast<double>(_inputs.weatherHaze));
		a_sink.Field("deck_share", static_cast<double>(_inputs.deckShare));
		a_sink.Field("deck_optical_depth", static_cast<double>(_inputs.deckOpticalDepth));
		a_sink.Field("physical_luminance", static_cast<double>(_inputs.physicalLuminance));
		a_sink.Field("medium_rebuilds", static_cast<std::int64_t>(_mediumTask.runs));
		cs::render::profiling::CollectPassTimings(a_sink, *this);
	}

	void Atmosphere::DrawDebug()
	{
		ui::native::DrawNote(std::format("Produced {}, sun z {:.3f}, moon z {:.3f} ({}), camera {:.3f} km",
			_produced.load(), _inputs.sunDir.z, _inputs.moonDir.z, _inputs.moonVisible ? "visible" : "hidden", _inputs.cameraAltitudeKm));
		ui::native::DrawNote(std::format("Sun illuminance {:.3f}, moon {:.4f}, visibility {:.2f}, weather haze {:.2f}",
			_inputs.sunIlluminance, _inputs.moonIlluminance, _inputs.visibility, _inputs.weatherHaze));
		ui::native::DrawNote(std::format("Cloud deck {:.2f}, optical depth {:.1f}; physical sky luminance {:.4f}",
			_inputs.deckShare, _inputs.deckOpticalDepth, _inputs.physicalLuminance));
	}

	namespace
	{
		struct AutoRegister
		{
			AutoRegister() { FeatureManager::Get().Register(Atmosphere::GetSingleton()); }
		};
		static AutoRegister _autoRegister;
	}
}
