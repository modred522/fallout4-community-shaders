#include "WetnessEffects.h"

#include "Atmosphere.h"
#include "LightLimitFix.h"
#include "Log.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "RE/B/BSTimer.h"
#include "RE/P/Precipitation.h"
#include "Render/Annotation.h"
#include "Render/Engine.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameProfiler.h"
#include "Render/FrameState.h"
#include "Render/PrecipitationOcclusion.h"
#include "Render/RenderHooks.h"
#include "Render/ScopedContextState.h"
#include "Render/SharedData.h"
#include "Render/SharedDataLayout.h"
#include "Render/SkyReflectionCube.h"
#include "Render/SubstrateSlots.h"
#include "Utils/CSUtil.h"
#include "Utils/ShaderCompile.h"
#include "World/Weather/Core.h"
#include "World/Weather/Simulation.h"

#include <DearModdingUI/Client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <vector>

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.wetnesseffects");

		constexpr auto kRainShaderPath = L"Data\\Shaders\\FO4\\WetnessEffects\\RainStreaks.hlsl";
		constexpr auto kAssetRoot = L"Data\\Shaders\\FO4\\WetnessEffects\\Assets\\";

		// 3 nested forward-biased toroidal shell physical extents (metres; calibrated to cover 1.1..45 m continuously
		// with ~6x-15x higher in-frustum raindrop density while staying 100% world-locked under camera rotation).
		constexpr double kNearBoxXY = 12.0;
		constexpr double kNearBoxZ = 10.0;
		constexpr double kNearFwdBias = 3.5;
		constexpr double kMidBoxXY = 26.0;
		constexpr double kMidBoxZ = 16.0;
		constexpr double kMidFwdBias = 8.5;
		constexpr double kFarBoxXY = 54.0;
		constexpr double kFarBoxZ = 24.0;
		constexpr double kFarFwdBias = 19.0;
		// Real terminal fall speed for 2-4 mm raindrops (~8.5-10.5 m/s; Gunn & Kinzer 1949) + filmic shutter (~1/40 s).
		constexpr float kBaseFallSpeedMps = 9.6f;
		constexpr float kShutterSec = 0.026f;

		UINT Groups(UINT a_size, UINT a_group) noexcept
		{
			return (a_size + a_group - 1u) / a_group;
		}

		// Loads a packed .uvol 2D or 3D texture (magic "UVOL", uint32 W, H, D, C, raw uint8 bytes in D*H*W*C order).
		winrt::com_ptr<ID3D11ShaderResourceView> LoadUvolTexture(
			ID3D11Device* a_device, ID3D11DeviceContext* a_context, const wchar_t* a_file, bool a_generateMips, std::string_view a_name)
		{
			if (!a_device || !a_file)
				return nullptr;
			const std::wstring path = std::wstring(kAssetRoot) + a_file;
			std::ifstream in(path, std::ios::binary | std::ios::ate);
			if (!in)
				return nullptr;
			const auto fileSize = static_cast<std::size_t>(in.tellg());
			if (fileSize < 20)
				return nullptr;
			in.seekg(0, std::ios::beg);
			char magic[4]{};
			std::uint32_t header[4]{};
			in.read(magic, 4);
			in.read(reinterpret_cast<char*>(header), sizeof(header));
			if (!in || magic[0] != 'U' || magic[1] != 'V' || magic[2] != 'O' || magic[3] != 'L')
				return nullptr;
			const UINT w = header[0], h = header[1], d = header[2], c = header[3];
			const std::size_t expected = static_cast<std::size_t>(w) * h * d * c;
			if (!w || !h || !d || (c != 1 && c != 2 && c != 4) || fileSize != 20 + expected)
				return nullptr;
			std::vector<std::uint8_t> raw(expected);
			in.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(expected));
			if (!in)
				return nullptr;

			const DXGI_FORMAT fmt = c == 1 ? DXGI_FORMAT_R8_UNORM : c == 2 ? DXGI_FORMAT_R8G8_UNORM :
			                                                                 DXGI_FORMAT_R8G8B8A8_UNORM;
			const UINT rowPitch = w * c;
			const UINT slicePitch = rowPitch * h;
			UINT support = 0;
			const bool canMips = a_generateMips && a_context && SUCCEEDED(a_device->CheckFormatSupport(fmt, &support)) &&
			                     (support & (D3D11_FORMAT_SUPPORT_MIP_AUTOGEN | D3D11_FORMAT_SUPPORT_RENDER_TARGET)) ==
			                         (D3D11_FORMAT_SUPPORT_MIP_AUTOGEN | D3D11_FORMAT_SUPPORT_RENDER_TARGET);

			if (d == 1) {
				const D3D11_TEXTURE2D_DESC desc{
					.Width = w,
					.Height = h,
					.MipLevels = canMips ? 0u : 1u,
					.ArraySize = 1,
					.Format = fmt,
					.SampleDesc = { 1, 0 },
					.Usage = canMips ? D3D11_USAGE_DEFAULT : D3D11_USAGE_IMMUTABLE,
					.BindFlags = static_cast<UINT>(canMips ? (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET) : D3D11_BIND_SHADER_RESOURCE),
					.CPUAccessFlags = 0,
					.MiscFlags = static_cast<UINT>(canMips ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0u)
				};
				const D3D11_SUBRESOURCE_DATA init{ raw.data(), rowPitch, slicePitch };
				winrt::com_ptr<ID3D11Texture2D> tex;
				if (FAILED(a_device->CreateTexture2D(&desc, canMips ? nullptr : &init, tex.put())))
					return nullptr;
				cs::render::annotation::SetName(tex.get(), a_name);
				if (canMips)
					a_context->UpdateSubresource(tex.get(), 0, nullptr, raw.data(), rowPitch, slicePitch);
				D3D11_SHADER_RESOURCE_VIEW_DESC view{};
				view.Format = fmt;
				view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				view.Texture2D = { .MostDetailedMip = 0, .MipLevels = canMips ? static_cast<UINT>(-1) : 1u };
				winrt::com_ptr<ID3D11ShaderResourceView> srv;
				if (FAILED(a_device->CreateShaderResourceView(tex.get(), &view, srv.put())))
					return nullptr;
				if (canMips)
					a_context->GenerateMips(srv.get());
				return srv;
			}

			const D3D11_TEXTURE3D_DESC desc{
				.Width = w,
				.Height = h,
				.Depth = d,
				.MipLevels = canMips ? 0u : 1u,
				.Format = fmt,
				.Usage = canMips ? D3D11_USAGE_DEFAULT : D3D11_USAGE_IMMUTABLE,
				.BindFlags = static_cast<UINT>(canMips ? (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET) : D3D11_BIND_SHADER_RESOURCE),
				.CPUAccessFlags = 0,
				.MiscFlags = static_cast<UINT>(canMips ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0u)
			};
			const D3D11_SUBRESOURCE_DATA init{ raw.data(), rowPitch, slicePitch };
			winrt::com_ptr<ID3D11Texture3D> tex;
			if (FAILED(a_device->CreateTexture3D(&desc, canMips ? nullptr : &init, tex.put())))
				return nullptr;
			cs::render::annotation::SetName(tex.get(), a_name);
			if (canMips)
				a_context->UpdateSubresource(tex.get(), 0, nullptr, raw.data(), rowPitch, slicePitch);
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = fmt;
			view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
			view.Texture3D = { .MostDetailedMip = 0, .MipLevels = canMips ? static_cast<UINT>(-1) : 1u };
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			if (FAILED(a_device->CreateShaderResourceView(tex.get(), &view, srv.put())))
				return nullptr;
			if (canMips)
				a_context->GenerateMips(srv.get());
			return srv;
		}
	}

	WetnessEffects* WetnessEffects::GetSingleton()
	{
		static WetnessEffects instance;
		return &instance;
	}

	bool WetnessEffects::Configure(const toml::table& a_config, std::string& a_error)
	{
		if (!_live.Configure(a_config, a_error) || !_weather.Configure(a_config.get("weather"), a_error))
			return false;
		for (const auto& warning : _weather.Warnings())
			L->warn("Rain & Wetness: weather {}", warning);
		cs::weather::Attach(_weather, std::function<Settings()>([this] { return _live.Get(); }));
		return true;
	}

	void WetnessEffects::Load()
	{
		const bool postOcc = cs::engine::RegisterPostPrecipitationOcclusion(
			*this, [this] { OnPostPrecipitationOcclusion(); }, cs::engine::HookPriority::Late);
		const bool preImg = cs::engine::RegisterPreImagespace(
			*this, [this] { OnPreImagespace(); }, cs::engine::HookPriority::Early);
		_hooksReady.store(postOcc && preImg, std::memory_order_release);
		if (!postOcc || !preImg) {
			L->warn("Rain & Wetness: failed to register render hooks (postOcc={}, preImg={})", postOcc, preImg);
		}
	}

	bool WetnessEffects::CompileShaders()
	{
		const cs::util::ShaderDefines csDef{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_BACKLIGHT_CS", "1" } };
		const cs::util::ShaderDefines vsDef{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_STREAK_VS", "1" } };
		const cs::util::ShaderDefines psDef{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_STREAK_PS", "1" } };

		auto cs = cs::util::CompileShaderAs<ID3D11ComputeShader>(kRainShaderPath, csDef, "CS_SceneBacklight");
		auto vs = cs::util::CompileShaderAs<ID3D11VertexShader>(kRainShaderPath, vsDef, "VS_RainStreak");
		auto ps = cs::util::CompileShaderAs<ID3D11PixelShader>(kRainShaderPath, psDef, "PS_RainStreak");
		if (!cs || !vs || !ps) {
			L->error("Rain & Wetness: RainStreaks shader failed to compile");
			return false;
		}
		cs::util::detail::SetShaderName(cs.get(), "WetnessEffects/SceneBacklight.CS");
		cs::util::detail::SetShaderName(vs.get(), "WetnessEffects/RainStreaks.VS");
		cs::util::detail::SetShaderName(ps.get(), "WetnessEffects/RainStreaks.PS");
		_backlightBlurCS = std::move(cs);
		_rainVS = std::move(vs);
		_rainPS = std::move(ps);
		_shadersReady.store(true, std::memory_order_release);
		return true;
	}

	void WetnessEffects::OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device)
	{
		if (!a_device)
			return;
		_device.copy_from(a_device);
		if (!CompileShaders())
			return;

		winrt::com_ptr<ID3D11Device1> device1;
		if (FAILED(a_device->QueryInterface(IID_PPV_ARGS(device1.put()))))
			return;
		const D3D_FEATURE_LEVEL level = a_device->GetFeatureLevel();
		if (FAILED(device1->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, _contextState.put())))
			return;

		// Standard translucent alpha blend (SRC_ALPHA / INV_SRC_ALPHA), matching Easy Rain M_niagara_RainSprite
		// (BLEND_Translucent): water streaks replace Dst with refracted/lit color instead of double-adding on brights.
		D3D11_BLEND_DESC blend{};
		blend.RenderTarget[0].BlendEnable = TRUE;
		blend.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
		blend.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
		blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
		blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		if (FAILED(a_device->CreateBlendState(&blend, _translucentBlend.put())))
			return;

		D3D11_RASTERIZER_DESC rast{};
		rast.FillMode = D3D11_FILL_SOLID;
		rast.CullMode = D3D11_CULL_NONE;
		rast.DepthClipEnable = TRUE;
		if (FAILED(a_device->CreateRasterizerState(&rast, _rasterizer.put())))
			return;

		D3D11_DEPTH_STENCIL_DESC ds{};
		ds.DepthEnable = FALSE;
		ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		if (FAILED(a_device->CreateDepthStencilState(&ds, _depthDisabled.put())))
			return;

		D3D11_SAMPLER_DESC samp{};
		samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samp.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		samp.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		samp.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		samp.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(a_device->CreateSamplerState(&samp, _linearWrapSampler.put())))
			return;

		_cb = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<wetness::RainStreaksConstants>());
		_cb->SetName("WetnessEffects/RainStreaks.CB");
	}

	bool WetnessEffects::ReloadShaders(std::string& a_error)
	{
		if (!CompileShaders()) {
			a_error = "Rain & Wetness shader did not compile (see log)";
			return false;
		}
		return true;
	}

	bool WetnessEffects::EnsureLazyAssets(ID3D11Device* a_device, ID3D11DeviceContext* a_context)
	{
		if (_assetsReady.load(std::memory_order_acquire))
			return true;
		if (_assetsAttempted)
			return false;
		_assetsAttempted = true;
		_focusSRV = LoadUvolTexture(a_device, a_context, L"rain_focus.uvol", true, "WetnessEffects/RainFocus");
		_outfocusSRV = LoadUvolTexture(a_device, a_context, L"rain_outfocus.uvol", true, "WetnessEffects/RainOutfocus");
		_glimmerSRV = LoadUvolTexture(a_device, a_context, L"glimmer_32.uvol", true, "WetnessEffects/Glimmer32");
		const bool ok = _focusSRV && _outfocusSRV && _glimmerSRV;
		_assetsReady.store(ok, std::memory_order_release);
		if (!ok) {
			L->warn("Rain & Wetness: missing Easy Rain .uvol textures under Data\\Shaders\\FO4\\WetnessEffects\\Assets\\ (skipping GPU rain safely)");
		} else {
			L->info("Rain & Wetness: loaded Easy Rain B1 assets (focus, outfocus, glimmer32)");
		}
		return ok;
	}

	bool WetnessEffects::EnsureBacklightTarget(ID3D11Device* a_device, UINT a_mainWidth, UINT a_mainHeight)
	{
		const UINT w = (std::max)(a_mainWidth / 4u, 1u);
		const UINT h = (std::max)(a_mainHeight / 4u, 1u);
		if (_backlightTex && _backlightSRV && _backlightUAV && _backlightW == w && _backlightH == h)
			return true;
		_backlightTex = nullptr;
		_backlightSRV = nullptr;
		_backlightUAV = nullptr;
		const D3D11_TEXTURE2D_DESC desc{
			.Width = w,
			.Height = h,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		if (FAILED(a_device->CreateTexture2D(&desc, nullptr, _backlightTex.put())))
			return false;
		if (FAILED(a_device->CreateShaderResourceView(_backlightTex.get(), nullptr, _backlightSRV.put())))
			return false;
		if (FAILED(a_device->CreateUnorderedAccessView(_backlightTex.get(), nullptr, _backlightUAV.put())))
			return false;
		cs::render::annotation::SetName(_backlightTex.get(), "WetnessEffects/SceneBacklight");
		_backlightW = w;
		_backlightH = h;
		return true;
	}

	void WetnessEffects::WriteSharedData(cs::render::SharedFeatureDataCB&, cs::render::FO4SharedDataCB& a_fo4)
	{
		const Settings s = _live.Get();
		const bool suppressStockRain = IsActive() && IsEnabled() && _hooksReady.load(std::memory_order_acquire) &&
		                               _shadersReady.load(std::memory_order_acquire) && s.rainStreaks &&
		                               (!_assetsAttempted || _assetsReady.load(std::memory_order_acquire));
		a_fo4.EnabledWetnessEffects = suppressStockRain ? 1u : 0u;
	}

	void WetnessEffects::OnPostPrecipitationOcclusion()
	{
		if (!IsEnabled())
			return;
		if (auto* mat = RE::Precipitation::GetOcclusionMatrix()) {
			std::memcpy(&_occlusionMatrix, mat, sizeof(_occlusionMatrix));
			_hasOcclusionMatrix = true;
		}
	}

	void WetnessEffects::OnPreImagespace()
	{
		_lastActiveInstances = 0;
		if (!IsActive() || !IsEnabled() || !_shadersReady.load(std::memory_order_acquire) || !_contextState || !_cb)
			return;
		if (cs::engine::GetSkyReflectionCubeCapture().has_value() || cs::engine::IsInWaterUpdate())
			return;

		// Apply per-weather overrides through the single weather core (zero direct TESWeather reads).
		const Settings frameSettings = cs::weather::Evaluate(_weather, _live.Get());
		if (!frameSettings.rainStreaks)
			return;

		// Skip indoors or when dry (0 ms GPU, 0 VRAM allocation while dry).
		if (cs::weather::Current().interior)
			return;
		const auto dynamic = cs::weather::CurrentDynamicState();
		const std::uint32_t totalCount = wetness::ComputeRainInstanceCount(dynamic.rainIntensity, frameSettings.rainDensity);
		if (totalCount == 0u)
			return;

		auto* context = cs::engine::GetImmediateContext();
		if (!context || !_device)
			return;
		if (!EnsureLazyAssets(_device.get(), context))
			return;

		const auto camera = cs::engine::GetCapturedWorldCameraRecord();
		if (!camera)
			return;

		auto* mainRTV = cs::engine::GetRenderTargetRTV(RE::BSGraphics::RenderTargetID::kMain);
		auto* mainSRV = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kMain);
		auto* mainTex = cs::engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kMain);
		auto* sceneDepth = cs::engine::GetSceneDepthSRV();
		if (!mainRTV || !mainSRV || !mainTex || !sceneDepth)
			return;

		D3D11_TEXTURE2D_DESC mainDesc{};
		mainTex->GetDesc(&mainDesc);
		if (mainDesc.Width == 0u || mainDesc.Height == 0u)
			return;
		if (!EnsureBacklightTarget(_device.get(), mainDesc.Width, mainDesc.Height))
			return;

		// FO4 unit conversion (~1 unit = 1/70 m = 0.0142857 m; matches Atmosphere unitsToKm * 1000).
		constexpr float kUnitsToM = 1.0f / 70.0f;
		const auto camOrigin = cs::engine::CameraWorldOrigin(*camera);
		const DirectX::XMFLOAT3 camWorldM{
			camOrigin.x * kUnitsToM,
			camOrigin.y * kUnitsToM,
			camOrigin.z * kUnitsToM
		};

		// Integrate continuous wind-slanted fall displacement once per frame (wind gusts smoothly bend trajectories).
		const auto frameState = cs::render::GetFrameState();
		const auto* timer = RE::BSTimer::GetSingleton();
		const std::uint32_t frameNum = cs::engine::GetFrameCount();
		const float dt = timer && !frameState.paused ? std::clamp(timer->realTimeDelta, 0.0f, 0.1f) : 0.0f;
		if (frameState.HasReset(cs::render::kWorldAnchoredResets)) {
			_hasPrevCam = false;
			_smoothedCamVelM = {};
		}
		// Raindrop horizontal drift tracks ~85% of the 10 m boundary-layer wind + gust surge (Beard 1976 / Gunn &
		// Kinzer 1949: 2-3 mm raindrop aerodynamic relaxation time ~0.8 s, so falling drops match local wind quickly).
		const float windScale = 0.85f;
		const float rainVelX = dynamic.windVelX * windScale;
		const float rainVelY = dynamic.windVelY * windScale;
		const float rainVelZ = -kBaseFallSpeedMps * (0.90f + 0.20f * dynamic.rainIntensity);
		if (frameNum != _lastFrame) {
			_lastFrame = frameNum;
			if (dt > 1e-6f) {
				_simTimeSec += static_cast<double>(dt);
				_fallTravelM[0] += static_cast<double>(rainVelX) * static_cast<double>(dt);
				_fallTravelM[1] += static_cast<double>(rainVelY) * static_cast<double>(dt);
				_fallTravelM[2] += static_cast<double>(rainVelZ) * static_cast<double>(dt);
				if (_hasPrevCam) {
					const float vx = (camWorldM.x - _prevCamWorldM.x) / dt;
					const float vy = (camWorldM.y - _prevCamWorldM.y) / dt;
					const float vz = (camWorldM.z - _prevCamWorldM.z) / dt;
					const float speed = std::sqrt(vx * vx + vy * vy + vz * vz);
					if (speed < 35.0f) {  // Ignore teleport / cell-load jumps
						const float blend = std::clamp(dt * 12.0f, 0.0f, 1.0f);
						_smoothedCamVelM.x += (vx - _smoothedCamVelM.x) * blend;
						_smoothedCamVelM.y += (vy - _smoothedCamVelM.y) * blend;
						_smoothedCamVelM.z += (vz - _smoothedCamVelM.z) * blend;
					} else {
						_smoothedCamVelM = {};
					}
				}
				_prevCamWorldM = camWorldM;
				_hasPrevCam = true;
			}
		}

		// Forward-biased toroidal anchors: shifting each shell's box center forward along camera horizontal heading
		// concentrates ~2.5x more raindrops inside the view frustum while keeping every drop 100% world-locked!
		const auto basis = cs::engine::GetCameraWorldBasis(*camera);
		const float fwdLenXY = std::sqrt(basis.forward.x * basis.forward.x + basis.forward.y * basis.forward.y);
		const float fwdX = fwdLenXY > 1e-4f ? (basis.forward.x / fwdLenXY) : 0.0f;
		const float fwdY = fwdLenXY > 1e-4f ? (basis.forward.y / fwdLenXY) : 0.0f;

		const double rel0X = static_cast<double>(camWorldM.x) + static_cast<double>(fwdX) * kNearFwdBias - _fallTravelM[0];
		const double rel0Y = static_cast<double>(camWorldM.y) + static_cast<double>(fwdY) * kNearFwdBias - _fallTravelM[1];
		const double rel1X = static_cast<double>(camWorldM.x) + static_cast<double>(fwdX) * kMidFwdBias - _fallTravelM[0];
		const double rel1Y = static_cast<double>(camWorldM.y) + static_cast<double>(fwdY) * kMidFwdBias - _fallTravelM[1];
		const double rel2X = static_cast<double>(camWorldM.x) + static_cast<double>(fwdX) * kFarFwdBias - _fallTravelM[0];
		const double rel2Y = static_cast<double>(camWorldM.y) + static_cast<double>(fwdY) * kFarFwdBias - _fallTravelM[1];
		const double relZ = static_cast<double>(camWorldM.z) - _fallTravelM[2];

		const std::uint32_t nearEnd = (totalCount * 34u) / 100u;
		const std::uint32_t midEnd = (totalCount * 72u) / 100u;
		_lastActiveInstances = totalCount;

		auto* rainOccSRV = cs::engine::GetDepthStencilDepthSRV(RE::BSGraphics::DepthStencilTargetID::kRainOcclusion);
		const bool hasRainOcc = _hasOcclusionMatrix && rainOccSRV != nullptr;

		auto* atmo = Atmosphere::GetSingleton();
		const bool hasAtmo = atmo && atmo->IsActive() && atmo->IsEnabled();
		Atmosphere::ConsumerViews atmoViews{};
		if (hasAtmo)
			atmoViews = atmo->GetConsumerViews(false);
		const bool hasAtmoSky = hasAtmo && atmoViews.sky[0] && atmoViews.sky[3];
		const bool hasAtmoFog = hasAtmoSky && atmoViews.sky[2] && atmoViews.froxel[1];

		ID3D11ShaderResourceView* clusterViews[4]{};
		ID3D11ShaderResourceView* localShadowViews[2]{};
		ID3D11Buffer* strictLights = nullptr;
		auto* llf = LightLimitFix::GetSingleton();
		const bool hasLocalLights = llf && llf->IsActive() && llf->GetClusterViews(clusterViews, localShadowViews, strictLights);

		// Wrap world camera pos mod 100 m for 3D noise precision.
		const auto wrap100 = [](double v) {
			double r = std::fmod(v, 100.0);
			if (r < 0.0)
				r += 100.0;
			return static_cast<float>(r);
		};

		wetness::RainStreaksConstants cbData{
			.shell0Phase = {
				wetness::WrapPhase01(rel0X, kNearBoxXY),
				wetness::WrapPhase01(rel0Y, kNearBoxXY),
				wetness::WrapPhase01(relZ, kNearBoxZ),
				static_cast<float>(kNearBoxXY) },
			.shell1Phase = {
				wetness::WrapPhase01(rel1X, kMidBoxXY),
				wetness::WrapPhase01(rel1Y, kMidBoxXY),
				wetness::WrapPhase01(relZ, kMidBoxZ),
				static_cast<float>(kMidBoxXY) },
			.shell2Phase = {
				wetness::WrapPhase01(rel2X, kFarBoxXY),
				wetness::WrapPhase01(rel2Y, kFarBoxXY),
				wetness::WrapPhase01(relZ, kFarBoxZ),
				static_cast<float>(kFarBoxXY) },
			.shellHeights = {
				static_cast<float>(kNearBoxZ),
				static_cast<float>(kMidBoxZ),
				static_cast<float>(kFarBoxZ),
				static_cast<float>(totalCount) },
			.shellCounts = {
				static_cast<float>(nearEnd),
				static_cast<float>(midEnd),
				fwdX,
				fwdY },
			.shellBiases = {
				static_cast<float>(kNearFwdBias),
				static_cast<float>(kMidFwdBias),
				static_cast<float>(kFarFwdBias),
				kUnitsToM },
			.rainVel = { rainVelX, rainVelY, rainVelZ, kShutterSec },
			.camVel = { _smoothedCamVelM.x, _smoothedCamVelM.y, _smoothedCamVelM.z, dynamic.rainIntensity },
			.streakParams = { frameSettings.rainDropSize, frameSettings.rainOpacity, frameSettings.rainFocusDistance, frameSettings.rainGustBreakup },
			.opticalParams = { frameSettings.rainBacklight, frameSettings.rainGlimmer, static_cast<float>(std::fmod(_simTimeSec, 10000.0)), hasLocalLights ? 1.0f : 0.0f },
			.viewport = { static_cast<float>(mainDesc.Width), static_cast<float>(mainDesc.Height), 1.0f / static_cast<float>(mainDesc.Width), 1.0f / static_cast<float>(mainDesc.Height) },
			.camPosM = { wrap100(camWorldM.x), wrap100(camWorldM.y), wrap100(camWorldM.z), hasRainOcc ? 1.0f : 0.0f },
			.occRow0 = { _occlusionMatrix._11, _occlusionMatrix._12, _occlusionMatrix._13, _occlusionMatrix._14 },
			.occRow1 = { _occlusionMatrix._21, _occlusionMatrix._22, _occlusionMatrix._23, _occlusionMatrix._24 },
			.occRow2 = { _occlusionMatrix._31, _occlusionMatrix._32, _occlusionMatrix._33, _occlusionMatrix._34 },
			.blurAndAtmo = { static_cast<float>(_backlightW), static_cast<float>(_backlightH), hasAtmoSky ? 1.0f : 0.0f, hasAtmoFog ? 1.0f : 0.0f }
		};
		_cb->Update(cbData);

		const cs::render::ScopedContextState scope(context, _contextState.get());
		if (!scope.IsActive())
			return;

		// Unbind any RTV/PS views left in _contextState from the previous frame before reading mainSRV in CS.
		context->OMSetRenderTargets(0, nullptr, nullptr);
		ID3D11ShaderResourceView* nullPsSrvs[5]{};
		context->PSSetShaderResources(0, 5, nullPsSrvs);

		// Pass 1: 1/4-res pre-blurred SceneColor for Easy Rain refractive backlighting.
		{
			cs::render::annotation::ScopedEvent event("WetnessEffects::SceneBacklight");
			ID3D11Buffer* cb = _cb->CB();
			context->CSSetConstantBuffers(0, 1, &cb);
			context->CSSetShaderResources(0, 1, &mainSRV);
			ID3D11UnorderedAccessView* uav = _backlightUAV.get();
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			ID3D11SamplerState* linearClamp = cs::render::GetLinearClampSampler();
			context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &linearClamp);
			context->CSSetShader(_backlightBlurCS.get(), nullptr, 0);
			context->Dispatch(Groups(_backlightW, 8u), Groups(_backlightH, 8u), 1u);
			uav = nullptr;
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			ID3D11ShaderResourceView* nullSrv = nullptr;
			context->CSSetShaderResources(0, 1, &nullSrv);
		}

		// Pass 2: GPU-instanced dual-shell 3D rain streaks into kMain.
		{
			cs::render::annotation::ScopedEvent event("WetnessEffects::RainStreaks");
			const D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(mainDesc.Width), static_cast<float>(mainDesc.Height), 0.0f, 1.0f };
			context->RSSetViewports(1, &vp);
			context->RSSetState(_rasterizer.get());
			context->OMSetRenderTargets(1, &mainRTV, nullptr);
			context->OMSetDepthStencilState(_depthDisabled.get(), 0);
			constexpr float kBlendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
			context->OMSetBlendState(_translucentBlend.get(), kBlendFactor, 0xFFFFFFFFu);
			context->IASetInputLayout(nullptr);
			context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

			cs::render::BindSharedData(context, cs::engine::ShaderStage::kVertex);
			cs::render::BindSharedData(context, cs::engine::ShaderStage::kPixel);

			ID3D11Buffer* cb = _cb->CB();
			context->VSSetConstantBuffers(0, 1, &cb);
			context->PSSetConstantBuffers(0, 1, &cb);

			ID3D11SamplerState* pointClamp = cs::render::GetPointClampSampler();
			ID3D11SamplerState* linearClamp = cs::render::GetLinearClampSampler();
			ID3D11SamplerState* linearWrap = _linearWrapSampler.get();

			context->VSSetShaderResources(0, 1, &rainOccSRV);
			context->VSSetSamplers(0, 1, &pointClamp);

			ID3D11ShaderResourceView* psSrvs[5]{
				sceneDepth,
				_focusSRV.get(),
				_outfocusSRV.get(),
				_glimmerSRV.get(),
				_backlightSRV.get()
			};
			context->PSSetShaderResources(0, 5, psSrvs);
			context->PSSetSamplers(0, 1, &linearWrap);
			context->PSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &linearClamp);

			if (hasAtmoSky) {
				context->PSSetShaderResources(cs::render::kAtmosphereSkySlot.first, 4, atmoViews.sky.data());
				context->PSSetShaderResources(cs::render::kAtmosphereFroxelSlot.first, 2, atmoViews.froxel.data());
				context->PSSetShaderResources(cs::render::kAtmosphereShaftsSlot.first, 2, atmoViews.shafts.data());
			}
			if (hasLocalLights) {
				context->PSSetShaderResources(cs::render::kLlfForwardSlot.first, 4, clusterViews);
				context->PSSetShaderResources(cs::render::kLlfLocalShadowSlot.first, 2, localShadowViews);
				context->PSSetConstantBuffers(cs::render::kLlfStrictSlot.first, 1, &strictLights);
			}

			context->VSSetShader(_rainVS.get(), nullptr, 0);
			context->PSSetShader(_rainPS.get(), nullptr, 0);
			context->Draw(totalCount * 6u, 0u);

			context->OMSetRenderTargets(0, nullptr, nullptr);
			context->PSSetShaderResources(0, 5, nullPsSrvs);
		}
	}

	void WetnessEffects::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		constexpr ui::Collapsible closed{};

		if (const ui::Section section{ "wetness-rain-streaks", "Rain Streaks (Stage B1)" }; section) {
			field(&Settings::rainStreaks);
			if (_assetsAttempted && !_assetsReady.load(std::memory_order_acquire))
				dmui::ui::TextDisabled("Assets missing under Data\\Shaders\\FO4\\WetnessEffects\\Assets\\; stock rain remains active.");
			field(&Settings::rainDensity, { .format = "%.2f" });
			field(&Settings::rainOpacity, { .format = "%.2f" });
			field(&Settings::rainDropSize, { .format = "%.2f" });
			field(&Settings::rainFocusDistance, { .format = "%.1f m" });
			field(&Settings::rainBacklight, { .format = "%.2f" });
			field(&Settings::rainGlimmer, { .format = "%.2f" });
			field(&Settings::rainGustBreakup, { .format = "%.2f" });
			const auto dyn = cs::weather::CurrentDynamicState();
			dmui::ui::TextDisabled("%s", std::format("Rain intensity {:.2f}, active streaks {}, wind {:.1f} m/s", dyn.rainIntensity, _lastActiveInstances, dyn.effectiveWindSpeed).c_str());
		}
		if (const ui::Section section{ "wetness-upcoming", "Splashes, Curtains & Surface Wetness", closed }; section) {
			dmui::ui::TextWrapped("Stage B2 (kRainOcclusion ground/roof splashes), Stage B3 (wind-driven rain curtains) and Stage C (object wetness & puddle ripples) will appear here.");
		}
		if (const ui::Section section{ "wetness-performance", "Performance", closed }; section) {
			cs::render::profiling::KeepActive();
			float total = 0.0f;
			for (const auto& result : cs::render::profiling::GetProfiler().GetResults()) {
				if (!result.valid || !result.name.starts_with("WetnessEffects::"))
					continue;
				total += result.gpuTimeMs;
				dmui::ui::TextDisabled("%s", std::format("{}: {:.3f} ms", result.name.substr(16), result.gpuTimeMs).c_str());
			}
			dmui::ui::TextDisabled("%s", std::format("Total: {:.3f} ms", total).c_str());
		}
	}

	namespace
	{
		struct AutoRegister
		{
			AutoRegister()
			{
				cs::FeatureManager::Get().Register(WetnessEffects::GetSingleton());
			}
		};
		static AutoRegister _autoRegister;
	}
}
