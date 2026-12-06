#include "Atmosphere.h"
#include "AtmosphereInternal.h"

#include "Celestial.h"
#include "CloudShadows.h"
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
#include "SkySync.h"
#include "Telemetry/Telemetry.h"
#include "Utils/CSUtil.h"
#include "VolumetricShadows.h"
#include "World/Sky.h"
#include "World/SunPlacement.h"
#include "World/Weather/Core.h"

#include <DearModdingUI/Client.h>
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
		constexpr auto kCloudsPath = L"Data\\Shaders\\FO4\\Atmosphere\\CloudsCS.hlsl";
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

	namespace
	{
		// The first cloud provider: the game's 2D cloud layers, projected from Cloud Shadows' occlusion cube.
		class LayerCloudProvider final : public atmosphere::CloudProvider
		{
		public:
			bool Create()
			{
				_shader = Compile("Atmosphere/CloudShadowFromLayers.CS", "CS_CloudShadowFromLayers", kCloudsPath);
				_cb = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<CB>());
				_cb->SetName("Atmosphere/CloudMap.Buffer");
				return _shader != nullptr;
			}
			std::string_view Name() const override { return "Game cloud layers"; }
			bool Available() const override { return _shader && CloudShadows::GetSingleton()->GetOcclusionSRV(); }
			void RenderShadowSlice(ID3D11DeviceContext* a_context, const atmosphere::CloudMapView& a_view, UINT a_firstRow, UINT a_rows) override
			{
				const CB data{ .map = { a_view.originX, a_view.originY, a_view.extent, static_cast<float>(a_view.size) },
					.slice = { a_view.cameraX, a_view.cameraY, static_cast<float>(a_firstRow), static_cast<float>(a_rows) },
					// Cloud Shadows' opacity, so the air is shadowed as the ground is.
					.sun = { a_view.sunX, a_view.sunY, a_view.sunZ, CloudShadows::GetSingleton()->GetOpacity() } };
				_cb->Update(data);
				ID3D11Buffer* buffer = _cb->CB();
				a_context->CSSetConstantBuffers(0, 1, &buffer);
				ID3D11ShaderResourceView* cube = CloudShadows::GetSingleton()->GetOcclusionSRV();
				a_context->CSSetShaderResources(0, 1, &cube);
				ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
				a_context->CSSetSamplers(0, 1, &sampler);
				ID3D11UnorderedAccessView* uav = a_view.uav;
				a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
				a_context->CSSetShader(_shader.get(), nullptr, 0);
				a_context->Dispatch(Groups(a_view.size, 8), Groups(a_rows, 8), 1);
				uav = nullptr;
				a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
				cube = nullptr;
				a_context->CSSetShaderResources(0, 1, &cube);
			}

		private:
			using CB = atmosphere::CloudLayerShadowConstants;
			winrt::com_ptr<ID3D11ComputeShader> _shader;
			std::unique_ptr<buffer::ConstantBuffer> _cb;
		};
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
					a_registration.bind = [this](ID3D11DeviceContext* a_context) { BindConsumers(a_context); };
					// The sky keeps its ATMOSPHERE branch while the feature is off; the marker then holds it on the stock colors.
					a_registration.bindWhileDisabled = true;
				}
			})) {
			FailLoad(std::string(GetRegistrationFailureMessage()));
			return;
		}
		// The sky as drawn, for the sky-matched fog color (Fog.hlsli SkyMatch).
		_skyCubeConsumer = cs::engine::RegisterSkyReflectionCubeConsumer(*this, "Atmosphere", [this] {
			return IsEnabled() && (_settings.skyMatchedFog > 0.0f || _settings.skyMatchedHaze > 0.0f);
		});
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
		// Cloud providers that draw their own clouds composite them over the sky here (none does yet).
		cs::engine::RegisterPostForwardSky(*this, [this] {
			if (!CanRun() || !_produced.load(std::memory_order_acquire))
				return;
			auto* context = cs::engine::GetImmediateContext();
			if (!context)
				return;
			if (_volumetricClouds && _volumetricClouds->Traced())
				_volumetricClouds->Composite(context);
			if (_cloudProvider && _cloudProvider->RendersSky())
				_cloudProvider->RenderSky(context);
		});
		// Cloud Shadows fills its occlusion cube from the 2D layers with the sky (and clears the rest at the prepass); where
		// the volumetric clouds replace the layers, they write it before the lights, so every receiver takes their shadows.
		// The bright sources take the 2D layers' share from the cube first, while it still holds the layers as drawn.
		cs::engine::RegisterPostDeferredPrePass(
			*this, [this] {
				auto* context = cs::engine::GetImmediateContext();
				if (!CanRun() || _inputs.interior || !context)
					return;
				const auto* cloudShadows = CloudShadows::GetSingleton();
				if (_brightSources && _produced.load(std::memory_order_acquire))
					_brightSources->SampleLayers(context, _celestialSources, cloudShadows->GetOcclusionSRV());
				if (!_volumetricClouds || CloudLayersReplaced() <= 0.0f)
					return;
				const auto target = cloudShadows->GetOcclusionTarget();
				// Writing the cube unbinds it from the lights (Cloud Shadows' RebindOcclusion); bound again under GroundSunFromModel
				// (weather framework W3.4), which needs the shadows. Without it the volumetric clouds have shadowed no surface
				// since they took the cube over; the review decides whether every weather gets them back.
				if (_volumetricClouds->WriteLayerShadows(context, target.uav, target.size) && (_inputs.groundSunFromModel || _inputs.groundMoonFromModel))
					cloudShadows->RebindOcclusion(context);
			},
			cs::engine::HookPriority::Late);
		if (!cs::engine::RegisterPreDeferredComposite(*this, [this] { OnPreComposite(); }))
			L->warn("Sky & Atmosphere: no deferred-composite hook; the stock fog stays.");
		_registrationsReady.store(true, std::memory_order_release);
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
		const cs::util::ShaderDefines froxelDefines{ { "FO4CS_SUBSTRATE", "1" }, { "VOLUMETRIC_SHADOWS", "1" } };
		auto transmittance = Compile("Atmosphere/Transmittance.CS", "CS_Transmittance");
		auto multiScattering = Compile("Atmosphere/MultiScattering.CS", "CS_MultiScattering");
		auto skyView = Compile("Atmosphere/SkyView.CS", "CS_SkyView");
		auto ambient = Compile("Atmosphere/SkyAmbient.CS", "CS_SkyAmbient");
		auto aerial = Compile("Atmosphere/AerialPerspective.CS", "CS_AerialPerspective", kAerialPath, { { "FO4CS_SUBSTRATE", "1" } });
		auto inject = Compile("Atmosphere/FroxelInject.CS", "CS_FroxelInject", kFroxelPath, froxelDefines);
		auto integrate = Compile("Atmosphere/FroxelIntegrate.CS", "CS_FroxelIntegrate", kFroxelPath, froxelDefines);
		auto skyFog = Compile("Atmosphere/SkyFogCube.CS", "CS_SkyFogCube", kSkyFogPath);
		// CloudLitSun's only: without it the switch does nothing, the other passes run.
		if (auto cloudMean = Compile("Atmosphere/CloudOcclusionMean.CS", "CS_CloudOcclusionMean", kCloudsPath))
			_cloudMeanCS = std::move(cloudMean);
		// At startup a missing pass turns its consumer off; a reload keeps the previous set unless all compile.
		const bool complete = transmittance && multiScattering && skyView && ambient && aerial && inject && integrate && skyFog;
		if (!complete && _transmittanceCS)
			return false;
		_transmittanceCS = std::move(transmittance);
		_multiScatteringCS = std::move(multiScattering);
		_skyViewCS = std::move(skyView);
		_ambientCS = std::move(ambient);
		_aerialCS = std::move(aerial);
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
		if (_brightSources && !_brightSources->ReloadShaders()) {
			a_error = "a bright source shader did not compile (see the log); the previous shaders stay";
			return false;
		}
		at::FrameScheduler::Invalidate(_mediumTask);
		at::FrameScheduler::Invalidate(_skyViewTask);
		at::FrameScheduler::Invalidate(_cloudTask);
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
		// mean without the middle and high sheets (their own light).
		_ambient = cs::render::CreateComputeTexture(kAmbientTexels, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, "Atmosphere/Ambient");
		{
			// AmbientFromModel's copies of it, read back without waiting.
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
		_cloudMap = cs::render::CreateComputeTexture(kCloudMapSize, kCloudMapSize, DXGI_FORMAT_R16_FLOAT, "Atmosphere/CloudShadowMap");
		{
			// CloudLitSun's means: two floats, and staging copies to read them back without waiting.
			_cloudMeanCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<atmosphere::CloudMeanConstants>());
			_cloudMeanCB->SetName("Atmosphere/CloudOcclusionMean.Buffer");
			D3D11_BUFFER_DESC mean{};
			mean.ByteWidth = 2 * sizeof(float);
			mean.Usage = D3D11_USAGE_DEFAULT;
			mean.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			D3D11_UNORDERED_ACCESS_VIEW_DESC meanUAV{};
			meanUAV.Format = DXGI_FORMAT_R32_FLOAT;
			meanUAV.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			meanUAV.Buffer.NumElements = 2;
			D3D11_BUFFER_DESC staging{};
			staging.ByteWidth = 2 * sizeof(float);
			staging.Usage = D3D11_USAGE_STAGING;
			staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			bool created = SUCCEEDED(a_device->CreateBuffer(&mean, nullptr, _cloudMeanBuffer.put())) &&
			               SUCCEEDED(a_device->CreateUnorderedAccessView(_cloudMeanBuffer.get(), &meanUAV, _cloudMeanUAV.put()));
			for (auto& buffer : _cloudMeanStaging)
				created = created && SUCCEEDED(a_device->CreateBuffer(&staging, nullptr, buffer.put()));
			if (created) {
				cs::render::annotation::SetName(_cloudMeanBuffer.get(), "Atmosphere/CloudOcclusionMean");
			} else {
				_cloudMeanUAV = nullptr;
				L->warn("Sky & Atmosphere: the cloud occlusion mean buffers failed; Sunlight through the clouds does nothing.");
			}
		}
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
		if (auto sources = std::make_unique<atmosphere::celestial::BrightSources>(); sources->Create(a_device))
			_brightSources = std::move(sources);
		if (auto provider = std::make_unique<LayerCloudProvider>(); provider->Create())
			_cloudProvider = std::move(provider);
		_froxelCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<FroxelCB>());
		_froxelCB->SetName("Atmosphere/Froxel.Buffer");
		if (!_injectCS || !_integrateCS)
			L->warn("Sky & Atmosphere: the volumetric light did not compile; the analytic fog stays.");
		return _transmittanceCS && _multiScatteringCS && _skyViewCS;
	}

	void Atmosphere::OnEnabledChanged(bool) noexcept
	{
		at::FrameScheduler::Invalidate(_mediumTask);
		at::FrameScheduler::Invalidate(_skyViewTask);
		_produced.store(false, std::memory_order_release);
		cs::engine::SuppressSunLensFlare(false);
		ReleaseGroundSun();
	}

	// The callbacks stop but WriteSharedData still runs for an enabled feature: stop publishing the last parameters and
	// give the engine its own godrays back.
	void Atmosphere::OnRuntimeQuarantined(std::string_view, std::string_view) noexcept
	{
		_produced.store(false, std::memory_order_release);
		_froxelValid.store(false, std::memory_order_release);
		SkySync::GetSingleton()->RequestGodrayScale(1.0f);
		cs::engine::SuppressSunLensFlare(false);
		ReleaseGroundSun();
	}

	void Atmosphere::ResetHistory() noexcept
	{
		_historyValid = false;
		_snapFrames = 3;
		_skyFogValid.store(false, std::memory_order_release);
		if (_volumetricClouds)
			_volumetricClouds->Invalidate();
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
		// The weather's overrides of the settings, blended through its transition (indoors the live settings).
		_frameSettings = cs::weather::Evaluate(_weather, _live.Get());
		if (!CanRun() || (_inputs.interior && !(_settings.volumetricInteriors && _settings.fog)) || (!_inputs.interior && cs::engine::IsSkyHidden())) {
			_produced.store(false, std::memory_order_release);
			SkySync::GetSingleton()->RequestGodrayScale(1.0f);
			cs::engine::SuppressSunLensFlare(false);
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
		// Waiting, sleeping or setting the hour jumps the sky: a cut like a teleport.
		if (_lastGameHour >= 0.0f) {
			const float jump = std::abs(_inputs.gameHour - _lastGameHour);
			if ((std::min)(jump, 24.0f - jump) > 0.25f)
				ResetHistory();
		}
		_lastGameHour = _inputs.gameHour;
		_params = BuildParams();
		// The sky's own sun takes the camera's glare instead of the weather's painted lens flare.
		cs::engine::SuppressSunLensFlare(_params[ATMOSPHERE_ROW_CELESTIAL].z > 0.5f);
		if (_snapFrames > 0)
			--_snapFrames;
		CS_LOG_EVERY_MS(L, 3000, spdlog::level::info,
			"Sky & Atmosphere: hour {:.2f}, sun ({:.3f}, {:.3f}, {:.3f}) illuminance {:.3f}, light z {:.3f}, moon z {:.3f} illuminance {:.4f} ({}), camera {:.3f} km, visibility {:.2f}, haze {:.2f}, sky saturation {:.2f}, weather sky {:.2f}, climate {:.2f}-{:.2f} / {:.2f}-{:.2f}, lift {:.1f} deg, sky luminance physical {:.4f} ambient {:.4f} scale {:.2f}, ground sun x{:.2f} gain {:.2f} (cloud occlusion {:.2f} contrast {:.2f}, opacity {:.2f})",
			_inputs.gameHour, _inputs.sunDir.x, _inputs.sunDir.y, _inputs.sunDir.z, _inputs.sunIlluminance, _inputs.lightZ, _inputs.moonDir.z,
			_inputs.moonIlluminance, _inputs.moonVisible ? "visible" : "hidden", _inputs.cameraAltitudeKm, _inputs.visibility, _inputs.weatherHaze,
			_inputs.skySaturation, _inputs.weatherSkyBlend, _inputs.sunriseBegin, _inputs.sunriseEnd, _inputs.sunsetBegin, _inputs.sunsetEnd, _inputs.twilightLift * 180.0f / kPi,
			_inputs.physicalLuminance, _inputs.ambientSkyLuminance, _inputs.brightnessScale, _inputs.groundSunScale, _inputs.groundSunGain, _cloudOcclusion, _cloudContrast, _cloudLitOpacity);
		// AmbientFromModel's check: the model's up and down colours, against the ambient the weather line logs (the engine's
		// directional ambient facing up, which under the switch is the model's up colour).
		if (_modelAmbientActive)
			CS_LOG_EVERY_MS(L, 3000, spdlog::level::info, "Sky & Atmosphere: model ambient up ({:.4f}, {:.4f}, {:.4f}) down ({:.4f}, {:.4f}, {:.4f})",
				_modelAmbient[12], _modelAmbient[13], _modelAmbient[14], _modelAmbient[15], _modelAmbient[16], _modelAmbient[17]);
		CS_LOG_EVERY_MS(L, 3000, spdlog::level::info, "Sky & Atmosphere: weather {:08X}, interior {}, fog sigma {:.3f}/km, veil {:.2f}, max {:.2f}, authored fog ({:.3f}, {:.3f}, {:.3f}), scales near day {:.2f} night {:.2f} far day {:.2f} night {:.2f}, cloud template {} (from {}) coverage {:.2f} type {:.2f} base {:.2f} km thickness {:.2f} km density {:.0f} suppressed {:.2f}, deck {:.2f} tau {:.1f}",
			_inputs.weatherID, _inputs.interior, _inputs.fogSigma, _inputs.fogVeil, _inputs.fogMaxOpacity, _inputs.authoredFog.x, _inputs.authoredFog.y, _inputs.authoredFog.z, _fogScaleLog[0], _fogScaleLog[1], _fogScaleLog[2], _fogScaleLog[3],
			_inputs.cloudTemplate, _inputs.cloudLastTemplate, _inputs.cloudCoverage, _inputs.cloudType, _inputs.cloudBase, _inputs.cloudThickness, _inputs.cloudDensity, _inputs.cloudSuppress, _inputs.deckShare, _inputs.deckOpticalDepth);
		try {
			RenderLuts(context, _params);
		} catch (const std::exception& e) {
			CS_LOG_EVERY_MS(L, 5000, spdlog::level::err, "Sky & Atmosphere: frame skipped: {}", e.what());
			_produced.store(false, std::memory_order_release);
			return;
		}
		_produced.store(_mediumValid, std::memory_order_release);
	}

	Atmosphere::ConsumerViews Atmosphere::GetConsumerViews(bool a_cubeCapture) const
	{
		const bool ready = _produced.load(std::memory_order_acquire) && _transmittance && _skyViewSRV;
		const bool ambient = ready && _ambientValid && _ambient;
		const bool fog = ambient && _aerialValid.load(std::memory_order_acquire);
		ConsumerViews views;
		// The ambient also without the fog: the sky takes an overcast deck's colour from it (Fog.hlsli DeckLight).
		views.sky = { ready ? _transmittance->srv.get() : nullptr, ready ? _skyViewSRV.get() : nullptr, fog ? _aerialSRV.get() : nullptr,
			ambient ? _ambient->srv.get() : nullptr };
		views.froxel = { fog && _froxelValid.load(std::memory_order_acquire) ? _integratedSRV.get() : nullptr,
			fog && _skyFogWeight.load(std::memory_order_relaxed) > 0.0f ? _skyFogSRV.get() : nullptr };
		// The clouds for the reflection cube, only while the host renders it (the main view takes PostForwardSky's
		// composite), and their opacity over the main view for the stars, moon and sun behind them.
		const bool clouds = ready && _volumetricClouds && CloudLayersReplaced() > 0.0f;
		views.clouds = { clouds && a_cubeCapture ? _volumetricClouds->CloudCube() : nullptr, clouds && !a_cubeCapture ? _volumetricClouds->CloudMask() : nullptr };
		return views;
	}

	void Atmosphere::BindConsumers(ID3D11DeviceContext* a_context)
	{
		if (!a_context)
			return;
		auto views = GetConsumerViews(cs::engine::GetSkyReflectionCubeCapture().has_value());
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kAtmosphereSkySlot.first, 4, views.sky.data());
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kAtmosphereFroxelSlot.first, 2, views.froxel.data());
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kAtmosphereCloudSlot.first, 2, views.clouds.data());
	}

	void Atmosphere::OnPreComposite()
	{
		RenderClouds();
		UpdateCloudOcclusionMean();
		RenderFog();
		UpdateBrightSources();
	}

	void Atmosphere::WriteSharedData(cs::render::SharedFeatureDataCB&, cs::render::FO4SharedDataCB& a_fo4)
	{
		// GroundMoonFromModel: by night the clouds' shadows follow the moon that lights the ground. The host's sun disc
		// direction is the cloud shadows' (the shadow cube kernel traces toward it, the surfaces look the cube up along it),
		// and by night it points below the horizon.
		if (_inputs.groundMoonFromModel && _inputs.moonVisible && SkySync::GetSingleton()->LightsFromMoon())
			a_fo4.SunDiscDirection = { _inputs.moonDir.x, _inputs.moonDir.y, _inputs.moonDir.z, 0.0f };
		// The host has filled the engine's DALC rows (gamma 2.2 coefficients); an up-facing normal reads z + w.
		const auto& rows = a_fo4.DirectionalAmbient;
		const auto up = [](const DirectX::XMFLOAT4& a_row) { return std::pow((std::max)(a_row.z + a_row.w, 0.0f), 2.2f); };
		_ambientUp.store(Luminance(up(rows[0]), up(rows[1]), up(rows[2])), std::memory_order_relaxed);
		// A light color A lights a surface as albedo * A: the mean over the six axes is the FO4 radiance of the uniform
		// environment the scene's ambient stands for.
		for (int channel = 0; channel < 3; ++channel) {
			const auto& row = rows[channel];
			const auto read = [&row](float a_x, float a_y, float a_z) { return std::pow((std::max)(row.x * a_x + row.y * a_y + row.z * a_z + row.w, 0.0f), 2.2f); };
			_ambientMean[channel].store((read(1, 0, 0) + read(-1, 0, 0) + read(0, 1, 0) + read(0, -1, 0) + read(0, 0, 1) + read(0, 0, -1)) / 6.0f, std::memory_order_relaxed);
		}

		if (!_produced.load(std::memory_order_acquire))
			return;
		static_assert(sizeof(Params) == sizeof(a_fo4.AtmosphereData), "FO4SharedDataCB::AtmosphereData holds ATMOSPHERE_ROW_COUNT rows");
		std::memcpy(a_fo4.AtmosphereData, _params.data(), sizeof(a_fo4.AtmosphereData));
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
		a_sink.Field("brightness_scale", static_cast<double>(_inputs.brightnessScale));
		a_sink.Field("sun_fixed", _fixedSun.valid);
		a_sink.Field("sun_top", static_cast<double>(_fixedSun.top));
		a_sink.Field("sun_weather_factor", static_cast<double>(_fixedSun.factor));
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
		dmui::ui::TextDisabled("%s", std::format("Produced {}, sun z {:.3f}, moon z {:.3f} ({}), camera {:.3f} km",
										 _produced.load(), _inputs.sunDir.z, _inputs.moonDir.z, _inputs.moonVisible ? "visible" : "hidden", _inputs.cameraAltitudeKm)
										 .c_str());
		dmui::ui::TextDisabled("%s", std::format("Sun illuminance {:.3f}, moon {:.4f}, visibility {:.2f}, weather haze {:.2f}",
										 _inputs.sunIlluminance, _inputs.moonIlluminance, _inputs.visibility, _inputs.weatherHaze)
										 .c_str());
		dmui::ui::TextDisabled("%s", std::format("Cloud deck {:.2f}, optical depth {:.1f}; physical sky luminance {:.4f}", _inputs.deckShare, _inputs.deckOpticalDepth,
										 _inputs.physicalLuminance)
										 .c_str());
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
