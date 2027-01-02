#include "WetnessEffects.h"

#include "Atmosphere.h"
#include "DynamicCubemaps.h"
#include "LightLimitFix.h"
#include "Log.h"
#include "Menu/I18n.h"
#include "Menu/Menu.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "RE/B/BSTimer.h"
#include "RE/P/Precipitation.h"
#include "Render/Annotation.h"
#include "Render/Engine.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameProfiler.h"
#include "Render/FrameState.h"
#include "Render/Occlusion/PrecipitationOcclusion.h"
#include "Render/RenderExtents.h"
#include "Render/RenderHooks.h"
#include "Render/ScopedContextState.h"
#include "Render/SharedData.h"
#include "Render/SharedDataLayout.h"
#include "Render/SkyReflectionCube.h"
#include "Render/SubstrateSlots.h"
#include "Skylighting.h"
#include "UI/NativeWidgetsBridge.h"
#include "Utils/CSUtil.h"
#include "Utils/ShaderCompile.h"
#include "World/Weather/Core.h"
#include "World/Weather/Simulation.h"

#include <DirectXTex.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <utility>
#include <vector>

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.wetnesseffects");

		constexpr auto kRainShaderPath = L"Data\\Shaders\\FO4\\WetnessEffects\\RainStreaks.hlsl";
		constexpr auto kSplashShaderPath = L"Data\\Shaders\\FO4\\WetnessEffects\\RainSplashes.hlsl";
		constexpr auto kCurtainShaderPath = L"Data\\Shaders\\FO4\\WetnessEffects\\RainCurtains.hlsl";
		constexpr auto kSurfaceWetShaderPath = L"Data\\Shaders\\FO4\\WetnessEffects\\SurfaceWetness.hlsl";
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
		// 2 nested forward-biased toroidal shells for distant wind-driven rain curtains (Stage B3: 14..275 m).
		constexpr double kCurtainFarBoxXY = 420.0;
		constexpr double kCurtainFarBoxZ = 110.0;
		constexpr double kCurtainFarFwdBias = 140.0;
		constexpr float kCurtainFarHeightOffset = 22.0f;
		constexpr double kCurtainMidBoxXY = 140.0;
		constexpr double kCurtainMidBoxZ = 52.0;
		constexpr double kCurtainMidFwdBias = 46.0;
		constexpr float kCurtainMidHeightOffset = 8.0f;
		// Real terminal fall speed for 2-4 mm raindrops (~8.5-10.5 m/s; Gunn & Kinzer 1949) + filmic shutter (~1/40 s).
		constexpr float kBaseFallSpeedMps = 9.6f;
		constexpr float kShutterSec = 0.026f;

		UINT Groups(UINT a_size, UINT a_group) noexcept
		{
			return (a_size + a_group - 1u) / a_group;
		}

		// Loads a standard DX10 .dds 2D or 3D texture (with pre-baked mipmaps when authored) via DirectXTex.
		winrt::com_ptr<ID3D11ShaderResourceView> LoadAssetDds(
			ID3D11Device* a_device, const wchar_t* a_file, std::string_view a_name)
		{
			if (!a_device || !a_file)
				return nullptr;
			const std::wstring path = std::wstring(kAssetRoot) + a_file;
			DirectX::ScratchImage img;
			DirectX::TexMetadata meta{};
			if (FAILED(DirectX::LoadFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, &meta, img)))
				return nullptr;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			if (FAILED(DirectX::CreateShaderResourceView(a_device, img.GetImages(), img.GetImageCount(), meta, srv.put())))
				return nullptr;
			cs::render::annotation::SetName(srv.get(), a_name);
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
		// Idempotent: guarantees CaptureOcclusion hooks are present for fallback zenith shelter if Skylighting is unloaded.
		(void)cs::engine::InstallOcclusionCaptureHooks();

		// Priority Default runs strictly after FrameBuffer::CaptureWorldCamera (-200) and SharedData::UpdateSharedData
		// (Early/-100), while kMain depth & 0x80 actor stencil are still intact before DeferredLights clears stencil.
		const bool postPrepass = cs::engine::RegisterPostDeferredPrePass(
			*this, [this] { OnPostDeferredPrePass(); }, cs::engine::HookPriority::Default);
		const bool postOcc = cs::engine::RegisterPostPrecipitationOcclusion(
			*this, [this] { OnPostPrecipitationOcclusion(); }, cs::engine::HookPriority::Late);
		const bool preImg = cs::engine::RegisterPreImagespace(
			*this, [this] { OnPreImagespace(); }, cs::engine::HookPriority::Early);
		_hooksReady.store(postPrepass && postOcc && preImg, std::memory_order_release);
		if (!postPrepass || !postOcc || !preImg) {
			L->warn("Rain & Wetness: failed to register render hooks (postPrepass={}, postOcc={}, preImg={})", postPrepass, postOcc, preImg);
		}
	}

	void WetnessEffects::CollectStartupShaders(std::vector<util::PrewarmShaderSpec>& a_out) const
	{
		a_out.push_back({ kSurfaceWetShaderPath, { { "FO4CS_SUBSTRATE", "1" }, { "SURFACE_WETNESS_PUDDLES_PS", "1" } }, "ps_5_0", "PS_SurfaceWetnessPuddles", true });
		a_out.push_back({ kSurfaceWetShaderPath, { { "FO4CS_SUBSTRATE", "1" }, { "SURFACE_WETNESS_PS", "1" } }, "ps_5_0", "PS_SurfaceWetness" });
		a_out.push_back({ kSurfaceWetShaderPath, { { "FO4CS_SUBSTRATE", "1" }, { "SURFACE_WETNESS_VS", "1" } }, "vs_5_0", "VS_SurfaceWetness" });
		a_out.push_back({ kRainShaderPath, { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_BACKLIGHT_CS", "1" } }, "cs_5_0", "CS_SceneBacklight" });
		a_out.push_back({ kRainShaderPath, { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_STREAK_VS", "1" } }, "vs_5_0", "VS_RainStreak" });
		a_out.push_back({ kRainShaderPath, { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_STREAK_PS", "1" } }, "ps_5_0", "PS_RainStreak" });
		a_out.push_back({ kSplashShaderPath, { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_BUILD_CS", "1" } }, "cs_5_0", "CS_BuildSplashes" });
		a_out.push_back({ kSplashShaderPath, { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_ARGS_CS", "1" } }, "cs_5_0", "CS_FinalizeSplashArgs" });
		a_out.push_back({ kSplashShaderPath, { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_STENCIL_CS", "1" } }, "cs_5_0", "CS_CopyPrepassStencil" });
		a_out.push_back({ kSplashShaderPath, { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_VS", "1" } }, "vs_5_0", "VS_RainSplash" });
		a_out.push_back({ kSplashShaderPath, { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_PS", "1" } }, "ps_5_0", "PS_RainSplash" });
		a_out.push_back({ kCurtainShaderPath, { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_CURTAIN_VS", "1" } }, "vs_5_0", "VS_RainCurtain" });
		a_out.push_back({ kCurtainShaderPath, { { "FO4CS_SUBSTRATE", "1" }, { "RAIN_CURTAIN_PS", "1" } }, "ps_5_0", "PS_RainCurtain" });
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

		const cs::util::ShaderDefines spBuildDef{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_BUILD_CS", "1" } };
		const cs::util::ShaderDefines spArgsDef{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_ARGS_CS", "1" } };
		const cs::util::ShaderDefines spStencilDef{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_STENCIL_CS", "1" } };
		const cs::util::ShaderDefines spVsDef{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_VS", "1" } };
		const cs::util::ShaderDefines spPsDef{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_SPLASH_PS", "1" } };

		auto spBuild = cs::util::CompileShaderAs<ID3D11ComputeShader>(kSplashShaderPath, spBuildDef, "CS_BuildSplashes");
		auto spArgs = cs::util::CompileShaderAs<ID3D11ComputeShader>(kSplashShaderPath, spArgsDef, "CS_FinalizeSplashArgs");
		auto spStencil = cs::util::CompileShaderAs<ID3D11ComputeShader>(kSplashShaderPath, spStencilDef, "CS_CopyPrepassStencil");
		auto spVs = cs::util::CompileShaderAs<ID3D11VertexShader>(kSplashShaderPath, spVsDef, "VS_RainSplash");
		auto spPs = cs::util::CompileShaderAs<ID3D11PixelShader>(kSplashShaderPath, spPsDef, "PS_RainSplash");
		if (!spBuild || !spArgs || !spStencil || !spVs || !spPs) {
			L->error("Rain & Wetness: RainSplashes shader failed to compile");
			return false;
		}
		cs::util::detail::SetShaderName(spBuild.get(), "WetnessEffects/BuildSplashes.CS");
		cs::util::detail::SetShaderName(spArgs.get(), "WetnessEffects/FinalizeSplashArgs.CS");
		cs::util::detail::SetShaderName(spStencil.get(), "WetnessEffects/CopyPrepassStencil.CS");
		cs::util::detail::SetShaderName(spVs.get(), "WetnessEffects/RainSplashes.VS");
		cs::util::detail::SetShaderName(spPs.get(), "WetnessEffects/RainSplashes.PS");

		const cs::util::ShaderDefines curVsDef{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_CURTAIN_VS", "1" } };
		const cs::util::ShaderDefines curPsDef{ { "FO4CS_SUBSTRATE", "1" }, { "RAIN_CURTAIN_PS", "1" } };
		auto curVs = cs::util::CompileShaderAs<ID3D11VertexShader>(kCurtainShaderPath, curVsDef, "VS_RainCurtain");
		auto curPs = cs::util::CompileShaderAs<ID3D11PixelShader>(kCurtainShaderPath, curPsDef, "PS_RainCurtain");
		if (!curVs || !curPs) {
			L->error("Rain & Wetness: RainCurtains shader failed to compile");
			return false;
		}
		cs::util::detail::SetShaderName(curVs.get(), "WetnessEffects/RainCurtains.VS");
		cs::util::detail::SetShaderName(curPs.get(), "WetnessEffects/RainCurtains.PS");

		const cs::util::ShaderDefines wetVsDef{ { "FO4CS_SUBSTRATE", "1" }, { "SURFACE_WETNESS_VS", "1" } };
		const cs::util::ShaderDefines wetPsDef{ { "FO4CS_SUBSTRATE", "1" }, { "SURFACE_WETNESS_PS", "1" } };
		const cs::util::ShaderDefines wetPuddlePsDef{ { "FO4CS_SUBSTRATE", "1" }, { "SURFACE_WETNESS_PUDDLES_PS", "1" } };
		auto wetVs = cs::util::CompileShaderAs<ID3D11VertexShader>(kSurfaceWetShaderPath, wetVsDef, "VS_SurfaceWetness");
		auto wetPs = cs::util::CompileShaderAs<ID3D11PixelShader>(kSurfaceWetShaderPath, wetPsDef, "PS_SurfaceWetness");
		auto wetPuddlePs = cs::util::CompileShaderAs<ID3D11PixelShader>(kSurfaceWetShaderPath, wetPuddlePsDef, "PS_SurfaceWetnessPuddles");
		if (!wetVs || !wetPs || !wetPuddlePs) {
			L->error("Rain & Wetness: SurfaceWetness shader failed to compile");
			return false;
		}
		cs::util::detail::SetShaderName(wetVs.get(), "WetnessEffects/SurfaceWetness.VS");
		cs::util::detail::SetShaderName(wetPs.get(), "WetnessEffects/SurfaceWetness.PS");
		cs::util::detail::SetShaderName(wetPuddlePs.get(), "WetnessEffects/SurfaceWetnessPuddles.PS");

		_backlightBlurCS = std::move(cs);
		_rainVS = std::move(vs);
		_rainPS = std::move(ps);
		_splashBuildCS = std::move(spBuild);
		_splashArgsCS = std::move(spArgs);
		_stencilCopyCS = std::move(spStencil);
		_splashVS = std::move(spVs);
		_splashPS = std::move(spPs);
		_curtainVS = std::move(curVs);
		_curtainPS = std::move(curPs);
		_surfaceWetVS = std::move(wetVs);
		_surfaceWetPS = std::move(wetPs);
		_surfaceWetPuddlesPS = std::move(wetPuddlePs);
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

		// Standard translucent alpha blend (SRC_ALPHA / INV_SRC_ALPHA):
		// water streaks replace Dst with refracted/lit color instead of double-adding on brights.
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

		D3D11_BLEND_DESC opaque{};
		opaque.IndependentBlendEnable = FALSE;
		opaque.RenderTarget[0].BlendEnable = FALSE;
		opaque.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		if (FAILED(a_device->CreateBlendState(&opaque, _opaqueBlend.put())))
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

		// Read-only hardware depth + stencil rejection for SurfaceWetness:
		//   - Depth: fullscreen quad at Z = 1 - 64/16777215 with GREATER rejects 100% of sky pixels via Hi-Z;
		//   - Stencil: (stencil & 0x80) == 0 rejects 100% of character/NPC/robot pixels before PS execution.
		D3D11_DEPTH_STENCIL_DESC reject{};
		reject.DepthEnable = TRUE;
		reject.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		reject.DepthFunc = D3D11_COMPARISON_GREATER;
		reject.StencilEnable = TRUE;
		reject.StencilReadMask = 0x80u;
		reject.StencilWriteMask = 0x00u;
		reject.FrontFace = { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_EQUAL };
		reject.BackFace = reject.FrontFace;
		(void)a_device->CreateDepthStencilState(&reject, _depthSkyActorReject.put());

		D3D11_SAMPLER_DESC samp{};
		samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samp.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		samp.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		samp.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		samp.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(a_device->CreateSamplerState(&samp, _linearWrapSampler.put())))
			return;

		// Hardware bilinear depth-comparison PCF sampler for smooth, stairstep-free roof/eave drip-line transitions.
		D3D11_SAMPLER_DESC cmpSamp{};
		cmpSamp.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
		cmpSamp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		cmpSamp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		cmpSamp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		cmpSamp.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
		cmpSamp.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(a_device->CreateSamplerState(&cmpSamp, _occCmpSampler.put())))
			return;

		_cb = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<wetness::RainStreaksConstants>());
		_cb->SetName("WetnessEffects/RainStreaks.CB");
		_splashCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<wetness::RainSplashesConstants>());
		_splashCB->SetName("WetnessEffects/RainSplashes.CB");
		_curtainCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<wetness::RainCurtainsConstants>());
		_curtainCB->SetName("WetnessEffects/RainCurtains.CB");
		_surfaceWetCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<wetness::SurfaceWetnessConstants>());
		_surfaceWetCB->SetName("WetnessEffects/SurfaceWetness.CB");
	}

	bool WetnessEffects::ReloadShaders(std::string& a_error)
	{
		if (!CompileShaders()) {
			a_error = "Rain & Wetness shader did not compile (see log)";
			return false;
		}
		return true;
	}

	bool WetnessEffects::EnsureLazyAssets(ID3D11Device* a_device, ID3D11DeviceContext*)
	{
		if (_assetsReady.load(std::memory_order_acquire))
			return true;
		if (_assetsAttempted)
			return false;
		_assetsAttempted = true;
		_focusSRV = LoadAssetDds(a_device, L"rain_focus.dds", "WetnessEffects/RainFocus");
		_outfocusSRV = LoadAssetDds(a_device, L"rain_outfocus.dds", "WetnessEffects/RainOutfocus");
		if (!_glimmerSRV)
			_glimmerSRV = LoadAssetDds(a_device, L"glimmer_32.dds", "WetnessEffects/Glimmer32");
		const bool ok = _focusSRV && _outfocusSRV && _glimmerSRV;
		_assetsReady.store(ok, std::memory_order_release);
		if (!ok) {
			L->warn("Rain & Wetness: missing rain streak .dds textures under Data\\Shaders\\FO4\\WetnessEffects\\Assets\\ (skipping GPU rain safely)");
		} else {
			L->info("Rain & Wetness: loaded rain streak DX10 DDS assets (rain_focus, rain_outfocus, glimmer_32)");
		}
		return ok;
	}

	bool WetnessEffects::EnsureLazySplashAssets(ID3D11Device* a_device, ID3D11DeviceContext*)
	{
		if (_splashAssetsReady.load(std::memory_order_acquire))
			return true;
		if (_splashAssetsAttempted)
			return false;
		_splashAssetsAttempted = true;
		_splashDropletsSRV = LoadAssetDds(a_device, L"splash_droplets.dds", "WetnessEffects/SplashDroplets");
		_splashScaleSRV = LoadAssetDds(a_device, L"splash_scale.dds", "WetnessEffects/SplashScale");
		_splashDotSRV = LoadAssetDds(a_device, L"splash_dot.dds", "WetnessEffects/SplashDot");
		if (!_glimmerSRV)
			_glimmerSRV = LoadAssetDds(a_device, L"glimmer_32.dds", "WetnessEffects/Glimmer32");
		const bool ok = _splashDropletsSRV && _splashScaleSRV && _splashDotSRV && _glimmerSRV;
		_splashAssetsReady.store(ok, std::memory_order_release);
		if (!ok) {
			L->warn("Rain & Wetness: missing splash .dds textures under Data\\Shaders\\FO4\\WetnessEffects\\Assets\\ (skipping splashes safely)");
		} else {
			L->info("Rain & Wetness: loaded splash DX10 DDS assets (splash_droplets, splash_scale, splash_dot)");
		}
		return ok;
	}

	bool WetnessEffects::EnsureLazyCurtainAssets(ID3D11Device* a_device, ID3D11DeviceContext*)
	{
		if (_curtainAssetsReady.load(std::memory_order_acquire))
			return true;
		if (_curtainAssetsAttempted)
			return false;
		_curtainAssetsAttempted = true;
		_curtainNoiseSRV = LoadAssetDds(a_device, L"curtain_noise_128.dds", "WetnessEffects/CurtainNoise128");
		_curtainMaskSRV = LoadAssetDds(a_device, L"curtain_mask.dds", "WetnessEffects/CurtainMask");
		const bool ok = _curtainNoiseSRV && _curtainMaskSRV;
		_curtainAssetsReady.store(ok, std::memory_order_release);
		if (!ok) {
			L->warn("Rain & Wetness: missing curtain .dds textures under Data\\Shaders\\FO4\\WetnessEffects\\Assets\\ (skipping curtains safely)");
		} else {
			L->info("Rain & Wetness: loaded curtain DX10 DDS assets (curtain_noise_128, curtain_mask)");
		}
		return ok;
	}

	bool WetnessEffects::EnsureLazyPuddleAssets(ID3D11Device* a_device, ID3D11DeviceContext*)
	{
		if (_puddleAssetsReady.load(std::memory_order_acquire))
			return true;
		if (_puddleAssetsAttempted)
			return false;
		_puddleAssetsAttempted = true;
		_puddleMaskSRV = LoadAssetDds(a_device, L"puddle_mask.dds", "WetnessEffects/PuddleMask");
		// Authored strictly with 1 mip so per-drop phase IDs in alpha stay crisp without cross-disk bleed.
		_puddleRainRippleSRV = LoadAssetDds(a_device, L"puddle_rain_ripple.dds", "WetnessEffects/PuddleRainRipple");
		_puddleWindSRV = LoadAssetDds(a_device, L"puddle_wind.dds", "WetnessEffects/PuddleWind");
		const bool ok = _puddleMaskSRV && _puddleRainRippleSRV && _puddleWindSRV;
		_puddleAssetsReady.store(ok, std::memory_order_release);
		if (!ok) {
			L->warn("Rain & Wetness: missing puddle .dds textures under Data\\Shaders\\FO4\\WetnessEffects\\Assets\\ (skipping puddles safely)");
		} else {
			L->info("Rain & Wetness: loaded puddle DX10 DDS assets (puddle_mask, puddle_rain_ripple, puddle_wind)");
		}
		return ok;
	}

	bool WetnessEffects::EnsureSplashBuffers(ID3D11Device* a_device)
	{
		if (_splashBuffersReady)
			return true;
		if (!a_device)
			return false;

		const D3D11_BUFFER_DESC instDesc{
			.ByteWidth = static_cast<UINT>(sizeof(wetness::SplashInstanceGPU) * wetness::kMaxSplashInstances),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			.StructureByteStride = static_cast<UINT>(sizeof(wetness::SplashInstanceGPU))
		};
		if (FAILED(a_device->CreateBuffer(&instDesc, nullptr, _splashInstancesBuf.put())))
			return false;
		cs::render::annotation::SetName(_splashInstancesBuf.get(), "WetnessEffects/SplashInstances");

		D3D11_SHADER_RESOURCE_VIEW_DESC instSrv{};
		instSrv.Format = DXGI_FORMAT_UNKNOWN;
		instSrv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		instSrv.Buffer.FirstElement = 0;
		instSrv.Buffer.NumElements = wetness::kMaxSplashInstances;
		if (FAILED(a_device->CreateShaderResourceView(_splashInstancesBuf.get(), &instSrv, _splashInstancesSRV.put())))
			return false;

		D3D11_UNORDERED_ACCESS_VIEW_DESC instUav{};
		instUav.Format = DXGI_FORMAT_UNKNOWN;
		instUav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		instUav.Buffer.FirstElement = 0;
		instUav.Buffer.NumElements = wetness::kMaxSplashInstances;
		instUav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_APPEND;
		if (FAILED(a_device->CreateUnorderedAccessView(_splashInstancesBuf.get(), &instUav, _splashInstancesUAV.put())))
			return false;

		const D3D11_BUFFER_DESC cntDesc{
			.ByteWidth = 16u,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE,
			.CPUAccessFlags = 0,
			.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS,
			.StructureByteStride = 0
		};
		if (FAILED(a_device->CreateBuffer(&cntDesc, nullptr, _splashCountBuf.put())))
			return false;
		cs::render::annotation::SetName(_splashCountBuf.get(), "WetnessEffects/SplashCount");

		D3D11_SHADER_RESOURCE_VIEW_DESC cntSrv{};
		cntSrv.Format = DXGI_FORMAT_R32_TYPELESS;
		cntSrv.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
		cntSrv.BufferEx.FirstElement = 0;
		cntSrv.BufferEx.NumElements = 4u;
		cntSrv.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
		if (FAILED(a_device->CreateShaderResourceView(_splashCountBuf.get(), &cntSrv, _splashCountSRV.put())))
			return false;

		const D3D11_BUFFER_DESC argsDesc{
			.ByteWidth = 16u,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS,
			.StructureByteStride = 0
		};
		if (FAILED(a_device->CreateBuffer(&argsDesc, nullptr, _splashIndirectBuf.put())))
			return false;
		cs::render::annotation::SetName(_splashIndirectBuf.get(), "WetnessEffects/SplashIndirectArgs");

		D3D11_UNORDERED_ACCESS_VIEW_DESC argsUav{};
		argsUav.Format = DXGI_FORMAT_R32_TYPELESS;
		argsUav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		argsUav.Buffer.FirstElement = 0;
		argsUav.Buffer.NumElements = 4u;
		argsUav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
		if (FAILED(a_device->CreateUnorderedAccessView(_splashIndirectBuf.get(), &argsUav, _splashIndirectUAV.put())))
			return false;

		_splashBuffersReady = true;
		RefreshVramEstimate();
		return true;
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
		if (FAILED(a_device->CreateTexture2D(&desc, nullptr, _backlightTex.put()))) {
			_backlightW = 0;
			_backlightH = 0;
			RefreshVramEstimate();
			return false;
		}
		if (FAILED(a_device->CreateShaderResourceView(_backlightTex.get(), nullptr, _backlightSRV.put())))
			return false;
		if (FAILED(a_device->CreateUnorderedAccessView(_backlightTex.get(), nullptr, _backlightUAV.put())))
			return false;
		cs::render::annotation::SetName(_backlightTex.get(), "WetnessEffects/SceneBacklight");
		_backlightW = w;
		_backlightH = h;
		RefreshVramEstimate();
		return true;
	}

	bool WetnessEffects::EnsurePrepassStencilTarget(ID3D11Device* a_device, UINT a_depthWidth, UINT a_depthHeight)
	{
		const UINT w = (std::max)(a_depthWidth / 2u, 1u);
		const UINT h = (std::max)(a_depthHeight / 2u, 1u);
		if (_prepassStencilTex && _prepassStencilSRV && _prepassStencilUAV && _prepassStencilW == w && _prepassStencilH == h)
			return true;
		_prepassStencilTex = nullptr;
		_prepassStencilSRV = nullptr;
		_prepassStencilUAV = nullptr;
		const D3D11_TEXTURE2D_DESC desc{
			.Width = w,
			.Height = h,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R8_UINT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		if (FAILED(a_device->CreateTexture2D(&desc, nullptr, _prepassStencilTex.put()))) {
			_prepassStencilW = 0;
			_prepassStencilH = 0;
			RefreshVramEstimate();
			return false;
		}
		if (FAILED(a_device->CreateShaderResourceView(_prepassStencilTex.get(), nullptr, _prepassStencilSRV.put())))
			return false;
		if (FAILED(a_device->CreateUnorderedAccessView(_prepassStencilTex.get(), nullptr, _prepassStencilUAV.put())))
			return false;
		cs::render::annotation::SetName(_prepassStencilTex.get(), "WetnessEffects/PrepassStencil");
		_prepassStencilW = w;
		_prepassStencilH = h;
		RefreshVramEstimate();
		return true;
	}

	bool WetnessEffects::EnsureWetnessGBufferCopies(
		ID3D11Device* a_device,
		UINT a_targetW, UINT a_targetH,
		ID3D11Texture2D* a_albedoTex, ID3D11ShaderResourceView* a_albedoSrcSRV,
		ID3D11Texture2D* a_ambientTex, ID3D11ShaderResourceView* a_ambientSrcSRV,
		ID3D11Texture2D* a_envTex, ID3D11ShaderResourceView* a_envSrcSRV,
		ID3D11Texture2D* a_normalTex, ID3D11ShaderResourceView* a_normalSrcSRV)
	{
		if (!a_device || !a_albedoTex || !a_albedoSrcSRV || !a_ambientTex || !a_ambientSrcSRV || !a_envTex || !a_envSrcSRV)
			return false;

		D3D11_TEXTURE2D_DESC albDesc{}, ambDesc{}, envDesc{}, nrmDesc{};
		a_albedoTex->GetDesc(&albDesc);
		a_ambientTex->GetDesc(&ambDesc);
		a_envTex->GetDesc(&envDesc);
		const bool wantNormal = a_normalTex && a_normalSrcSRV;
		if (wantNormal)
			a_normalTex->GetDesc(&nrmDesc);
		if (albDesc.Width == 0u || albDesc.Height == 0u ||
			ambDesc.Width != albDesc.Width || ambDesc.Height != albDesc.Height ||
			envDesc.Width != albDesc.Width || envDesc.Height != albDesc.Height ||
			(wantNormal && (nrmDesc.Width != albDesc.Width || nrmDesc.Height != albDesc.Height))) {
			return false;
		}

		// Phase P6-P2: Allocate GBuffer snapshot copies at active render extent (not full output extent)
		// so 4K DLSS Quality (2560x1440 render) saves ~73 MiB with bit-identical Load(int3(px, 0)) sampling.
		const UINT copyW = (std::min)(a_targetW > 0u ? a_targetW : albDesc.Width, albDesc.Width);
		const UINT copyH = (std::min)(a_targetH > 0u ? a_targetH : albDesc.Height, albDesc.Height);

		const bool baseReady = _wetAlbedoCopy && _wetAlbedoSRV && _wetAmbientCopy && _wetAmbientSRV && _wetEnvCopy && _wetEnvSRV &&
		                       _wetCopyW == copyW && _wetCopyH == copyH &&
		                       _wetAlbedoFmt == albDesc.Format && _wetAmbientFmt == ambDesc.Format && _wetEnvFmt == envDesc.Format;
		const bool normalReady = !wantNormal || (_wetNormalCopy && _wetNormalSRV && _wetNormalFmt == nrmDesc.Format);
		if (baseReady && normalReady)
			return true;

		// Match exact source Texture2D format (for CopySubresourceRegion/CopyResource) and exact source SRV format (preserves sRGB/TYPELESS).
		const auto makeCopy = [&](const D3D11_TEXTURE2D_DESC& srcTexDesc, ID3D11ShaderResourceView* srcSRV,
								  winrt::com_ptr<ID3D11Texture2D>& outTex, winrt::com_ptr<ID3D11ShaderResourceView>& outSRV,
								  std::string_view name) {
			D3D11_TEXTURE2D_DESC td = srcTexDesc;
			td.Width = copyW;
			td.Height = copyH;
			td.MipLevels = 1u;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			td.CPUAccessFlags = 0;
			td.MiscFlags = 0;
			if (FAILED(a_device->CreateTexture2D(&td, nullptr, outTex.put())))
				return false;
			cs::render::annotation::SetName(outTex.get(), name);

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			srcSRV->GetDesc(&sd);
			if (FAILED(a_device->CreateShaderResourceView(outTex.get(), &sd, outSRV.put())))
				return false;
			return true;
		};

		if (!baseReady) {
			_wetAlbedoCopy = nullptr;
			_wetAlbedoSRV = nullptr;
			_wetAmbientCopy = nullptr;
			_wetAmbientSRV = nullptr;
			_wetEnvCopy = nullptr;
			_wetEnvSRV = nullptr;
			_wetNormalCopy = nullptr;
			_wetNormalSRV = nullptr;
			_wetNormalFmt = DXGI_FORMAT_UNKNOWN;

			if (!makeCopy(albDesc, a_albedoSrcSRV, _wetAlbedoCopy, _wetAlbedoSRV, "WetnessEffects/GBufferAlbedoCopy") ||
				!makeCopy(ambDesc, a_ambientSrcSRV, _wetAmbientCopy, _wetAmbientSRV, "WetnessEffects/GBufferAmbientCopy") ||
				!makeCopy(envDesc, a_envSrcSRV, _wetEnvCopy, _wetEnvSRV, "WetnessEffects/GBufferEnvCopy")) {
				_wetAlbedoCopy = nullptr;
				_wetAlbedoSRV = nullptr;
				_wetAmbientCopy = nullptr;
				_wetAmbientSRV = nullptr;
				_wetEnvCopy = nullptr;
				_wetEnvSRV = nullptr;
				_wetCopyW = 0;
				_wetCopyH = 0;
				RefreshVramEstimate();
				return false;
			}
			_wetCopyW = copyW;
			_wetCopyH = copyH;
			_wetAlbedoFmt = albDesc.Format;
			_wetAmbientFmt = ambDesc.Format;
			_wetEnvFmt = envDesc.Format;
			L->info("Rain & Wetness: allocated Stage C1 GBuffer copies {}x{} (src={}x{}, albedoFmt={}, ambientFmt={}, envFmt={})",
				_wetCopyW, _wetCopyH, albDesc.Width, albDesc.Height,
				static_cast<int>(_wetAlbedoFmt), static_cast<int>(_wetAmbientFmt), static_cast<int>(_wetEnvFmt));
		}

		if (!wantNormal && (_wetNormalCopy || _wetNormalSRV)) {
			// Release Stage C2 normal snapshot whenever puddles are disabled to keep VRAM minimal in dense cells.
			_wetNormalCopy = nullptr;
			_wetNormalSRV = nullptr;
			_wetNormalFmt = DXGI_FORMAT_UNKNOWN;
		}
		if (wantNormal && (!_wetNormalCopy || !_wetNormalSRV || _wetNormalFmt != nrmDesc.Format)) {
			_wetNormalCopy = nullptr;
			_wetNormalSRV = nullptr;
			if (!makeCopy(nrmDesc, a_normalSrcSRV, _wetNormalCopy, _wetNormalSRV, "WetnessEffects/GBufferNormalCopy")) {
				_wetNormalCopy = nullptr;
				_wetNormalSRV = nullptr;
				RefreshVramEstimate();
				return false;
			}
			_wetNormalFmt = nrmDesc.Format;
			L->info("Rain & Wetness: allocated Stage C2 GBuffer normal copy {}x{} (normalFmt={})",
				_wetCopyW, _wetCopyH, static_cast<int>(_wetNormalFmt));
		}
		RefreshVramEstimate();
		return true;
	}

	void WetnessEffects::RefreshVramEstimate() noexcept
	{
		auto bpp = [](DXGI_FORMAT a_fmt) noexcept -> std::uint64_t {
			switch (a_fmt) {
			case DXGI_FORMAT_R8_UINT:
			case DXGI_FORMAT_R8_UNORM:
				return 1ull;
			case DXGI_FORMAT_R16_FLOAT:
			case DXGI_FORMAT_R16_UNORM:
			case DXGI_FORMAT_R16_TYPELESS:
			case DXGI_FORMAT_R8G8_UNORM:
				return 2ull;
			case DXGI_FORMAT_R16G16B16A16_FLOAT:
			case DXGI_FORMAT_R16G16B16A16_UNORM:
			case DXGI_FORMAT_R16G16B16A16_TYPELESS:
				return 8ull;
			case DXGI_FORMAT_R32G32B32A32_FLOAT:
				return 16ull;
			default:
				return 4ull;
			}
		};
		std::uint64_t total = 0ull;
		const std::uint64_t wetPx = static_cast<std::uint64_t>(_wetCopyW) * static_cast<std::uint64_t>(_wetCopyH);
		if (_wetAlbedoCopy)
			total += wetPx * bpp(_wetAlbedoFmt);
		if (_wetAmbientCopy)
			total += wetPx * bpp(_wetAmbientFmt);
		if (_wetEnvCopy)
			total += wetPx * bpp(_wetEnvFmt);
		if (_wetNormalCopy)
			total += wetPx * bpp(_wetNormalFmt);
		if (_backlightTex)
			total += static_cast<std::uint64_t>(_backlightW) * static_cast<std::uint64_t>(_backlightH) * 8ull;
		if (_prepassStencilTex)
			total += static_cast<std::uint64_t>(_prepassStencilW) * static_cast<std::uint64_t>(_prepassStencilH);
		if (_splashBuffersReady)
			total += static_cast<std::uint64_t>(sizeof(wetness::SplashInstanceGPU)) * wetness::kMaxSplashInstances;
		if (_fallbackZenithMap.Ready())
			total += static_cast<std::uint64_t>(cs::engine::kOcclusionMapSize) * cs::engine::kOcclusionMapSize * 2ull;
		_allocatedVramBytes.store(total, std::memory_order_relaxed);
	}

	void WetnessEffects::ReleaseWetnessGBufferCopies() noexcept
	{
		if (!_wetAlbedoCopy && !_wetAmbientCopy && !_wetEnvCopy && !_wetNormalCopy)
			return;
		_wetAlbedoCopy = nullptr;
		_wetAlbedoSRV = nullptr;
		_wetAmbientCopy = nullptr;
		_wetAmbientSRV = nullptr;
		_wetEnvCopy = nullptr;
		_wetEnvSRV = nullptr;
		_wetNormalCopy = nullptr;
		_wetNormalSRV = nullptr;
		_wetCopyW = 0;
		_wetCopyH = 0;
		_wetTargetW = 0;
		_wetTargetH = 0;
		_wetShrinkFrames = 0;
		_wetAlbedoFmt = DXGI_FORMAT_UNKNOWN;
		_wetAmbientFmt = DXGI_FORMAT_UNKNOWN;
		_wetEnvFmt = DXGI_FORMAT_UNKNOWN;
		_wetNormalFmt = DXGI_FORMAT_UNKNOWN;
		RefreshVramEstimate();
		L->info("Rain & Wetness: released idle Stage C1/C2 GBuffer snapshot copies during dry/interior state");
	}

	ID3D11DepthStencilView* WetnessEffects::ResolveMainReadOnlyDSV(ID3D11Device* a_device)
	{
		auto* depthTex = cs::engine::GetDepthStencilTexture(RE::BSGraphics::DepthStencilTargetID::kMain);
		if (!depthTex || !a_device)
			return nullptr;
		if (depthTex == _cachedMainDepthTex && _cachedMainReadOnlyDSV)
			return _cachedMainReadOnlyDSV.get();

		D3D11_TEXTURE2D_DESC td{};
		depthTex->GetDesc(&td);
		if (td.SampleDesc.Count != 1u || !(td.BindFlags & D3D11_BIND_DEPTH_STENCIL))
			return nullptr;
		DXGI_FORMAT dsvFmt = DXGI_FORMAT_UNKNOWN;
		if (td.Format == DXGI_FORMAT_R24G8_TYPELESS)
			dsvFmt = DXGI_FORMAT_D24_UNORM_S8_UINT;
		else if (td.Format == DXGI_FORMAT_R32G8X24_TYPELESS)
			dsvFmt = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
		else
			return nullptr;

		if (depthTex != _cachedMainDepthTex) {
			_cachedMainDepthTex = depthTex;
			_fallbackMainStencilSRV = nullptr;
		}
		_cachedMainReadOnlyDSV = nullptr;
		_cachedMainDepthW = td.Width;
		_cachedMainDepthH = td.Height;

		D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
		dsvDesc.Format = dsvFmt;
		dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
		dsvDesc.Flags = D3D11_DSV_READ_ONLY_DEPTH | D3D11_DSV_READ_ONLY_STENCIL;
		dsvDesc.Texture2D.MipSlice = 0;
		if (SUCCEEDED(a_device->CreateDepthStencilView(depthTex, &dsvDesc, _cachedMainReadOnlyDSV.put()))) {
			cs::render::annotation::SetName(_cachedMainReadOnlyDSV.get(), "WetnessEffects/MainReadOnly.DSV");
		}
		return _cachedMainReadOnlyDSV.get();
	}

	ID3D11ShaderResourceView* WetnessEffects::ResolveMainStencilSRV(ID3D11Device* a_device)
	{
		if (auto* engineStencil = cs::engine::GetDepthStencilStencilSRV(RE::BSGraphics::DepthStencilTargetID::kMain)) {
			if (!_loggedMainStencil) {
				D3D11_SHADER_RESOURCE_VIEW_DESC d{};
				engineStencil->GetDesc(&d);
				L->info("Rain & Wetness: using native kMain srViewStencil (format={})", static_cast<int>(d.Format));
				_loggedMainStencil = true;
			}
			return engineStencil;
		}
		auto* depthTex = cs::engine::GetDepthStencilTexture(RE::BSGraphics::DepthStencilTargetID::kMain);
		if (!depthTex || !a_device)
			return nullptr;
		if (depthTex != _cachedMainDepthTex) {
			_cachedMainDepthTex = depthTex;
			_fallbackMainStencilSRV = nullptr;
			_cachedMainReadOnlyDSV = nullptr;
			_cachedMainDepthW = 0;
			_cachedMainDepthH = 0;
			D3D11_TEXTURE2D_DESC td{};
			depthTex->GetDesc(&td);
			DXGI_FORMAT stencilFmt = DXGI_FORMAT_UNKNOWN;
			if (td.Format == DXGI_FORMAT_R24G8_TYPELESS) {
				stencilFmt = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
			} else if (td.Format == DXGI_FORMAT_R32G8X24_TYPELESS) {
				stencilFmt = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
			}
			if (stencilFmt != DXGI_FORMAT_UNKNOWN) {
				D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = stencilFmt;
				sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				sd.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 };
				if (SUCCEEDED(a_device->CreateShaderResourceView(depthTex, &sd, _fallbackMainStencilSRV.put()))) {
					cs::render::annotation::SetName(_fallbackMainStencilSRV.get(), "WetnessEffects/MainStencil.SRV");
					if (!_loggedMainStencil) {
						L->info("Rain & Wetness: created fallback kMain stencil SRV (texFmt={}, srvFmt={})",
							static_cast<int>(td.Format), static_cast<int>(stencilFmt));
						_loggedMainStencil = true;
					}
				}
			} else if (!_loggedMainStencil) {
				L->warn("Rain & Wetness: kMain depth texture format {} has no stencil plane", static_cast<int>(td.Format));
				_loggedMainStencil = true;
			}
		}
		return _fallbackMainStencilSRV.get();
	}

	void WetnessEffects::WriteSharedData(cs::render::SharedFeatureDataCB&, cs::render::FO4SharedDataCB& a_fo4)
	{
		const Settings s = _live.Get();
		const bool ready = IsActive() && IsEnabled() && _hooksReady.load(std::memory_order_acquire) &&
		                   _shadersReady.load(std::memory_order_acquire);
		const bool suppressStockRain = ready && s.rainStreaks && (!_assetsAttempted || _assetsReady.load(std::memory_order_acquire));
		const bool puddlesActive = ready && s.puddles && (!_puddleAssetsAttempted || _puddleAssetsReady.load(std::memory_order_acquire));
		const bool surfaceWetnessActive = ready && (s.surfaceWetness || puddlesActive);
		// Bits read by shaders: 1u Effect.hlsl stock rain suppression, 8u DFComposite/DFPrepass wetness, 16u ISSSLR puddles.
		a_fo4.EnabledWetnessEffects = (suppressStockRain ? 1u : 0u) | (surfaceWetnessActive ? 8u : 0u) | (puddlesActive ? 16u : 0u);
	}

	void WetnessEffects::OnPostDeferredPrePass()
	{
		if (!IsActive() || !IsEnabled() || !_shadersReady.load(std::memory_order_acquire) || !_contextState || !_device)
			return;
		if (cs::engine::GetSkyReflectionCubeCapture().has_value() || cs::engine::IsInWaterUpdate())
			return;
		if (cs::weather::Current().interior) {
			cs::render::profiling::MarkPassSkipped("WetnessEffects::SurfaceWetness");
			if (++_dryWetnessFrames >= 180u)
				ReleaseWetnessGBufferCopies();
			return;
		}

		const Settings frameSettings = cs::weather::Evaluate(_weather, _live.Get());
		const auto dynamic = cs::weather::CurrentDynamicState();
		const bool doStencilCopy = _stencilCopyCS && frameSettings.rainSplashes && frameSettings.splashOpacity > 0.0f &&
		                           wetness::ComputeSplashSpawnProbability(dynamic.rainIntensity, frameSettings.splashDensity) > 0.0f;
		const float effectiveWet = frameSettings.surfaceWetness ?
		                               wetness::ComputeEffectiveSurfaceWetness(dynamic.wetness, frameSettings.wetnessStrength) :
		                               0.0f;
		const float effectivePuddle = frameSettings.puddles ?
		                                  wetness::ComputeEffectivePuddleWetness(dynamic.puddleWetness, frameSettings.puddleCoverage) :
		                                  0.0f;
		const bool doSurfaceWetness = _surfaceWetVS && _surfaceWetPS && _surfaceWetCB && _opaqueBlend &&
		                              (effectiveWet > 0.0f || effectivePuddle > 0.0f);
		if (!doSurfaceWetness) {
			cs::render::profiling::MarkPassSkipped("WetnessEffects::SurfaceWetness");
			if (++_dryWetnessFrames >= 180u)
				ReleaseWetnessGBufferCopies();
		} else {
			_dryWetnessFrames = 0;
		}
		if (!doStencilCopy && !doSurfaceWetness)
			return;

		auto* context = cs::engine::GetImmediateContext();
		if (!context)
			return;

		const cs::render::ScopedContextState scope(context, _contextState.get());
		if (!scope.IsActive())
			return;

		// Unbind kMain DSV & GBuffer RTVs from OM so depth/stencil & GBuffer snapshots can be read cleanly (restored on exit).
		context->OMSetRenderTargets(0, nullptr, nullptr);

		auto* stencilSRV = ResolveMainStencilSRV(_device.get());
		const auto renderExtent = cs::render::GetRenderResolution().render;

		// Pass A (Stage B2 support): snapshot kMain hardware 0x80 actor stencil at 1/2-res before DeferredLights clears it.
		if (doStencilCopy) {
			auto* depthTex = cs::engine::GetDepthStencilTexture(RE::BSGraphics::DepthStencilTargetID::kMain);
			if (depthTex && stencilSRV) {
				D3D11_TEXTURE2D_DESC depthDesc{};
				depthTex->GetDesc(&depthDesc);
				if (depthDesc.Width > 0u && depthDesc.Height > 0u &&
					EnsurePrepassStencilTarget(_device.get(), depthDesc.Width, depthDesc.Height)) {
					const UINT activeDepthW = renderExtent.width > 0u ? (std::min)(renderExtent.width, depthDesc.Width) : depthDesc.Width;
					const UINT activeDepthH = renderExtent.height > 0u ? (std::min)(renderExtent.height, depthDesc.Height) : depthDesc.Height;
					const UINT activeStencilW = (std::min)((activeDepthW + 1u) / 2u, _prepassStencilW);
					const UINT activeStencilH = (std::min)((activeDepthH + 1u) / 2u, _prepassStencilH);
					cs::render::annotation::ScopedEvent event("WetnessEffects::PrepassStencilCopy");
					ID3D11ShaderResourceView* srvs[1]{ stencilSRV };
					context->CSSetShaderResources(0, 1, srvs);
					ID3D11UnorderedAccessView* uav = _prepassStencilUAV.get();
					context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
					context->CSSetShader(_stencilCopyCS.get(), nullptr, 0);
					context->Dispatch(Groups(activeStencilW, 8u), Groups(activeStencilH, 8u), 1u);

					uav = nullptr;
					context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
					ID3D11ShaderResourceView* nullSrv = nullptr;
					context->CSSetShaderResources(0, 1, &nullSrv);
					_prepassStencilFrame = cs::engine::GetFrameCount();
				}
			}
		}

		// Pass B (Stage C1 + Stage C2): physically based deferred surface wetness & standing horizontal puddles/ripples.
		if (doSurfaceWetness) {
			const bool drawPuddles = effectivePuddle > 0.0f && EnsureLazyPuddleAssets(_device.get(), context);
			if (effectiveWet <= 0.0f && !drawPuddles)
				return;

			const auto camera = cs::engine::GetCapturedWorldCameraRecord();
			auto* sceneDepth = cs::engine::GetSceneDepthSRV();
			auto* normalTex = cs::engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kGBufferNormal);
			auto* gbufferNormalSRV = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferNormal);
			auto* normalRTV = cs::engine::GetRenderTargetRTV(RE::BSGraphics::RenderTargetID::kGBufferNormal);
			auto* albedoTex = cs::engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kGBufferAlbedoSpecular);
			auto* albedoSRV = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferAlbedoSpecular);
			auto* albedoRTV = cs::engine::GetRenderTargetRTV(RE::BSGraphics::RenderTargetID::kGBufferAlbedoSpecular);
			auto* ambientTex = cs::engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kGBufferAmbient);
			auto* ambientSRV = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferAmbient);
			auto* ambientRTV = cs::engine::GetRenderTargetRTV(RE::BSGraphics::RenderTargetID::kGBufferAmbient);
			auto* envTex = cs::engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kGBufferEnvironment);
			auto* envSRV = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferEnvironment);
			auto* envRTV = cs::engine::GetRenderTargetRTV(RE::BSGraphics::RenderTargetID::kGBufferEnvironment);

			const bool needNormalCopy = drawPuddles && normalTex && normalRTV;
			D3D11_TEXTURE2D_DESC srcAlbDesc{};
			if (albedoTex)
				albedoTex->GetDesc(&srcAlbDesc);
			const UINT desiredWetW = renderExtent.width > 0u ? (std::min)(renderExtent.width, srcAlbDesc.Width) : srcAlbDesc.Width;
			const UINT desiredWetH = renderExtent.height > 0u ? (std::min)(renderExtent.height, srcAlbDesc.Height) : srcAlbDesc.Height;
			if (desiredWetW > 0u && desiredWetH > 0u) {
				if (desiredWetW > _wetTargetW || desiredWetH > _wetTargetH || _wetTargetW == 0u || _wetTargetH == 0u) {
					_wetTargetW = desiredWetW;
					_wetTargetH = desiredWetH;
					_wetShrinkFrames = 0u;
				} else if (desiredWetW < _wetTargetW || desiredWetH < _wetTargetH) {
					if (++_wetShrinkFrames >= 60u) {
						_wetTargetW = desiredWetW;
						_wetTargetH = desiredWetH;
						_wetShrinkFrames = 0u;
					}
				} else {
					_wetShrinkFrames = 0u;
				}
			}
			if (camera && sceneDepth && gbufferNormalSRV && albedoTex && albedoSRV && albedoRTV &&
				ambientTex && ambientSRV && ambientRTV && envTex && envSRV && envRTV &&
				EnsureWetnessGBufferCopies(_device.get(), _wetTargetW, _wetTargetH, albedoTex, albedoSRV, ambientTex, ambientSRV, envTex, envSRV,
					needNormalCopy ? normalTex : nullptr, needNormalCopy ? gbufferNormalSRV : nullptr)) {
				cs::render::annotation::ScopedEvent event("WetnessEffects::SurfaceWetness");

				const auto frameState = cs::render::GetFrameState();
				if (frameState.HasReset(cs::render::kWorldAnchoredResets)) {
					_hasOcclusionPosAdjust = false;
					_stockOccPending = false;
					_fallbackZenithValid = false;
					_fallbackZenithPending = false;
				}
				if (std::exchange(_stockOccPending, false)) {
					_occlusionPosAdjust = { camera->PosAdjust.x, camera->PosAdjust.y, camera->PosAdjust.z };
					_hasOcclusionPosAdjust = true;
				}
				if (std::exchange(_fallbackZenithPending, false)) {
					_fallbackZenithAnchor = { camera->PosAdjust.x, camera->PosAdjust.y, camera->PosAdjust.z };
					_fallbackZenithValid = true;
				}

				const float windLen = std::sqrt(dynamic.windVelX * dynamic.windVelX + dynamic.windVelY * dynamic.windVelY);
				const float windDirX = windLen > 1e-3f ? (dynamic.windVelX / windLen) : 1.0f;
				const float windDirY = windLen > 1e-3f ? (dynamic.windVelY / windLen) : 0.0f;

				// Integrate puddle rain/wind ripple time & wind UV scroll continuously even in post-rain clear weather.
				const std::uint32_t frameNum = cs::engine::GetFrameCount();
				if (frameNum != _lastWetnessFrame) {
					_lastWetnessFrame = frameNum;
					const auto* timer = RE::BSTimer::GetSingleton();
					const float dt = timer && !frameState.paused ? std::clamp(timer->realTimeDelta, 0.0f, 0.1f) : 0.0f;
					if (dt > 1e-6f) {
						_wetnessTimeSec += static_cast<double>(dt);
						// Dual cross-angled scrolling wind-ripple layers aligned to physical wind.
						const double speedNorm = std::clamp(static_cast<double>(windLen) / 8.0, 0.15, 2.5);
						const double vx = static_cast<double>(windDirX) * speedNorm;
						const double vy = static_cast<double>(windDirY) * speedNorm;
						const double px = -vy;
						const double py = vx;
						_puddleWindScrollA[0] -= vx * 0.20 * static_cast<double>(dt);
						_puddleWindScrollA[1] -= vy * 0.20 * static_cast<double>(dt);
						_puddleWindScrollB[0] -= (vx * 0.16 + px * 0.14) * static_cast<double>(dt);
						_puddleWindScrollB[1] -= (vy * 0.16 + py * 0.14) * static_cast<double>(dt);
					}
				}

				constexpr float kUnitsToM = 1.0f / 70.0f;
				const auto camOrigin = cs::engine::CameraWorldOrigin(*camera);
				auto wrapMod = [](double v, double period) {
					double r = std::fmod(v, period);
					if (r < 0.0)
						r += period;
					return static_cast<float>(r);
				};

				// Prefer Skylighting's all-weather top-down ZenithOcclusion map (512x512 @ 4096 units = 11.4 cm/texel,
				// PosAdjust-anchored, zero extra draw pass, stays live in post-rain clear weather). Fall back to our own
				// lazy zenith capture when Skylighting is disabled, and to stock kRainOcclusion only during active rain.
				ID3D11ShaderResourceView* shelterSRV = nullptr;
				DirectX::XMFLOAT4X4 shelterMatrix{};
				DirectX::XMFLOAT3 shelterAnchor{ camera->PosAdjust.x, camera->PosAdjust.y, camera->PosAdjust.z };
				bool hasRainOcc = false;

				if (auto* skylighting = Skylighting::GetSingleton()) {
					if (const auto zenith = skylighting->GetZenithOcclusion()) {
						shelterSRV = zenith->depthSRV;
						shelterMatrix = zenith->viewProj;
						shelterAnchor = zenith->anchorPosAdjust;
						hasRainOcc = shelterSRV != nullptr;
					}
				}
				if (!hasRainOcc && _fallbackZenithValid && _fallbackZenithMap.Ready()) {
					shelterSRV = _fallbackZenithMap.Target().depthSRV;
					shelterMatrix = _fallbackZenithMatrix;
					shelterAnchor = _fallbackZenithAnchor;
					hasRainOcc = shelterSRV != nullptr;
				}
				if (!hasRainOcc && dynamic.rainIntensity > 0.001f) {
					auto* stockOccSRV = cs::engine::GetDepthStencilDepthSRV(RE::BSGraphics::DepthStencilTargetID::kRainOcclusion);
					if (_hasOcclusionMatrix && _hasOcclusionPosAdjust && stockOccSRV != nullptr) {
						shelterSRV = stockOccSRV;
						shelterMatrix = _occlusionMatrix;
						shelterAnchor = _occlusionPosAdjust;
						hasRainOcc = true;
					}
				}

				DirectX::XMFLOAT3 occDeltaUnits{ 0.0f, 0.0f, 0.0f };
				float occUvPerUnit = 1.0f / 4096.0f;
				if (hasRainOcc) {
					occDeltaUnits.x = camera->PosAdjust.x - shelterAnchor.x;
					occDeltaUnits.y = camera->PosAdjust.y - shelterAnchor.y;
					occDeltaUnits.z = camera->PosAdjust.z - shelterAnchor.z;
					const float deltaLen = std::sqrt(occDeltaUnits.x * occDeltaUnits.x +
													 occDeltaUnits.y * occDeltaUnits.y +
													 occDeltaUnits.z * occDeltaUnits.z);
					const float row0Len = std::sqrt(shelterMatrix._11 * shelterMatrix._11 +
													shelterMatrix._12 * shelterMatrix._12 +
													shelterMatrix._13 * shelterMatrix._13);
					if (deltaLen > 2400.0f || row0Len <= 1e-7f) {
						hasRainOcc = false;
						occDeltaUnits = {};
					} else {
						occUvPerUnit = 0.5f * row0Len;
					}
				}

				auto* dc = DynamicCubemaps::GetSingleton();
				const bool hasLiveCubemap = dc && dc->IsActive() && dc->IsEnabled() && dc->GetReflectionsSRV() != nullptr;

				const UINT wetVpW = renderExtent.width > 0u ? (std::min)(renderExtent.width, _wetCopyW) : _wetCopyW;
				const UINT wetVpH = renderExtent.height > 0u ? (std::min)(renderExtent.height, _wetCopyH) : _wetCopyH;
				const wetness::SurfaceWetnessConstants wetData{
					.viewport = { static_cast<float>(wetVpW), static_cast<float>(wetVpH),
						1.0f / static_cast<float>(wetVpW), 1.0f / static_cast<float>(wetVpH) },
					.wetnessState = { frameSettings.surfaceWetness ? dynamic.wetness : 0.0f, dynamic.puddleWetness,
						dynamic.rainIntensity, frameSettings.wetnessStrength },
					.wetnessTuning = { frameSettings.wetnessDarkening, frameSettings.wetnessGlossiness, frameSettings.wetnessPorosity, kUnitsToM },
					.windAndFlags = { windDirX, windDirY, hasRainOcc ? 1.0f : 0.0f, hasLiveCubemap ? 1.0f : 0.0f },
					.camPosMod = { wrapMod(static_cast<double>(camOrigin.x) * static_cast<double>(kUnitsToM), 5120.0),
						wrapMod(static_cast<double>(camOrigin.y) * static_cast<double>(kUnitsToM), 5120.0),
						wrapMod(static_cast<double>(camOrigin.z) * static_cast<double>(kUnitsToM), 5120.0),
						stencilSRV ? 1.0f : 0.0f },
					.occCamDeltaUnits = { occDeltaUnits.x, occDeltaUnits.y, occDeltaUnits.z, occUvPerUnit },
					.occRow0 = { shelterMatrix._11, shelterMatrix._12, shelterMatrix._13, shelterMatrix._14 },
					.occRow1 = { shelterMatrix._21, shelterMatrix._22, shelterMatrix._23, shelterMatrix._24 },
					.occRow2 = { shelterMatrix._31, shelterMatrix._32, shelterMatrix._33, shelterMatrix._34 },
					.puddleParams = { frameSettings.puddleCoverage, frameSettings.puddleScale,
						frameSettings.puddleRainRipples, frameSettings.puddleWindRipples },
					.puddleTiming = { static_cast<float>(std::fmod(_wetnessTimeSec, 10000.0)), dynamic.rainRippleRate,
						dynamic.effectiveWindSpeed, needNormalCopy ? 1.0f : 0.0f },
					.puddleWindScroll = { wrapMod(_puddleWindScrollA[0], 1.0), wrapMod(_puddleWindScrollA[1], 1.0),
						wrapMod(_puddleWindScrollB[0], 1.0), wrapMod(_puddleWindScrollB[1], 1.0) }
				};
				_surfaceWetCB->Update(wetData);

				// Snapshot modified GBuffer targets (3 for C1 film only; 4 including kGBufferNormal when C2 puddles active).
				// Under dynamic resolution / upscaling, copy only the active viewport region to cut memory bandwidth.
				const bool fullCopy = (wetVpW == srcAlbDesc.Width && wetVpH == srcAlbDesc.Height &&
									   _wetCopyW == srcAlbDesc.Width && _wetCopyH == srcAlbDesc.Height);
				const D3D11_BOX activeBox{ 0u, 0u, 0u, wetVpW, wetVpH, 1u };
				auto copyGBuffer = [&](ID3D11Texture2D* dst, ID3D11Texture2D* src) {
					if (fullCopy)
						context->CopyResource(dst, src);
					else
						context->CopySubresourceRegion(dst, 0u, 0u, 0u, 0u, src, 0u, &activeBox);
				};
				copyGBuffer(_wetAlbedoCopy.get(), albedoTex);
				copyGBuffer(_wetAmbientCopy.get(), ambientTex);
				copyGBuffer(_wetEnvCopy.get(), envTex);
				if (needNormalCopy)
					copyGBuffer(_wetNormalCopy.get(), normalTex);

				auto* roDSV = _depthSkyActorReject ? ResolveMainReadOnlyDSV(_device.get()) : nullptr;
				const bool useHardwareReject = roDSV && _cachedMainDepthW == srcAlbDesc.Width && _cachedMainDepthH == srcAlbDesc.Height;

				const D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(wetVpW), static_cast<float>(wetVpH), 0.0f, 1.0f };
				context->RSSetViewports(1, &vp);
				context->RSSetState(_rasterizer.get());
				ID3D11RenderTargetView* rtvs[4]{ albedoRTV, ambientRTV, envRTV, normalRTV };
				context->OMSetRenderTargets(needNormalCopy ? 4u : 3u, rtvs, useHardwareReject ? roDSV : nullptr);
				context->OMSetDepthStencilState(useHardwareReject ? _depthSkyActorReject.get() : _depthDisabled.get(), 0u);
				constexpr float kBlendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
				context->OMSetBlendState(_opaqueBlend.get(), kBlendFactor, 0xFFFFFFFFu);
				context->IASetInputLayout(nullptr);
				context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

				cs::render::BindSharedData(context, cs::engine::ShaderStage::kPixel);
				ID3D11Buffer* cb = _surfaceWetCB->CB();
				context->PSSetConstantBuffers(0, 1, &cb);

				ID3D11SamplerState* psSamps[3]{ nullptr, _linearWrapSampler.get(), _occCmpSampler.get() };
				context->PSSetSamplers(0, 3, psSamps);
				ID3D11ShaderResourceView* psSrvs[10]{
					sceneDepth,
					_wetAlbedoSRV.get(),
					needNormalCopy ? _wetNormalSRV.get() : gbufferNormalSRV,
					_wetAmbientSRV.get(),
					_wetEnvSRV.get(),
					hasRainOcc ? shelterSRV : nullptr,
					stencilSRV,
					needNormalCopy ? _puddleMaskSRV.get() : nullptr,
					needNormalCopy ? _puddleRainRippleSRV.get() : nullptr,
					needNormalCopy ? _puddleWindSRV.get() : nullptr
				};
				context->PSSetShaderResources(0, 10, psSrvs);

				context->VSSetShader(_surfaceWetVS.get(), nullptr, 0);
				context->PSSetShader((needNormalCopy && _surfaceWetPuddlesPS) ? _surfaceWetPuddlesPS.get() : _surfaceWetPS.get(), nullptr, 0);
				context->Draw(3u, 0u);

				ID3D11RenderTargetView* nullRtvs[4]{};
				context->OMSetRenderTargets(4, nullRtvs, nullptr);
				ID3D11ShaderResourceView* nullPsSrvs[10]{};
				context->PSSetShaderResources(0, 10, nullPsSrvs);
			}
		}
	}

	void WetnessEffects::OnPostPrecipitationOcclusion()
	{
		if (!IsEnabled())
			return;
		const auto dynamic = cs::weather::CurrentDynamicState();
		if (auto* mat = RE::Precipitation::GetOcclusionMatrix()) {
			std::memcpy(&_occlusionMatrix, mat, sizeof(_occlusionMatrix));
			_hasOcclusionMatrix = true;
			if (dynamic.rainIntensity > 0.001f)
				_stockOccPending = true;
		}

		// When Skylighting is enabled it already maintains a 512x512 all-weather top-down ZenithOcclusion map.
		// Only capture our own lazy fallback zenith map if Skylighting is unavailable/disabled while surfaces are wet.
		auto* skylighting = Skylighting::GetSingleton();
		if (skylighting && skylighting->IsHealthy() && skylighting->IsEnabled())
			return;
		if (!_device || cs::weather::Current().interior)
			return;
		const Settings frameSettings = cs::weather::Evaluate(_weather, _live.Get());
		const float effectiveWet = frameSettings.surfaceWetness ?
		                               wetness::ComputeEffectiveSurfaceWetness(dynamic.wetness, frameSettings.wetnessStrength) :
		                               0.0f;
		const float effectivePuddle = frameSettings.puddles ?
		                                  wetness::ComputeEffectivePuddleWetness(dynamic.puddleWetness, frameSettings.puddleCoverage) :
		                                  0.0f;
		if (effectiveWet <= 0.0f && effectivePuddle <= 0.0f)
			return;

		bool needCapture = !_fallbackZenithValid || (++_fallbackZenithFrameCounter % 7u == 0u);
		if (!needCapture) {
			if (const auto cam = cs::engine::GetCapturedWorldCameraRecord()) {
				const float dx = cam->PosAdjust.x - _fallbackZenithAnchor.x;
				const float dy = cam->PosAdjust.y - _fallbackZenithAnchor.y;
				const float dz = cam->PosAdjust.z - _fallbackZenithAnchor.z;
				if ((dx * dx + dy * dy + dz * dz) > (1024.0f * 1024.0f))
					needCapture = true;
			}
		}
		if (!needCapture)
			return;

		if (!_fallbackZenithMap.Ready()) {
			try {
				_fallbackZenithMap.Create(_device.get(), "WetnessEffects/FallbackZenithOcclusion");
				RefreshVramEstimate();
			} catch (...) {
				return;
			}
		}

		const cs::engine::OcclusionCaptureRequest request{
			.boxSize = 4096.0f,
			.travelDirection = { 0.0f, 0.0f, -1.0f },
			.quadrant = std::nullopt,
			.occluders = {
				.minOccluderRadius = 32.0f,
				.belowGridMargin = 512.0f,
				.probeGridBottomZ = -3.402823466e+38f },
			.batching = { false, 0u },
			.target = _fallbackZenithMap.Target()
		};
		cs::engine::OcclusionCaptureResult result;
		if (cs::engine::CaptureOcclusion(request, result) == cs::engine::OcclusionCaptureStatus::kCaptured) {
			const auto& rows = result.matrix.m;
			bool finite = true;
			for (const auto& row : rows) {
				for (float v : row) {
					if (!std::isfinite(v))
						finite = false;
				}
			}
			if (finite) {
				_fallbackZenithMatrix = result.matrix;
				_fallbackZenithPending = true;
			}
		}
	}

	void WetnessEffects::OnPreImagespace()
	{
		_lastActiveInstances = 0;
		_lastActiveCurtains = 0;
		if (!IsActive() || !IsEnabled() || !_shadersReady.load(std::memory_order_acquire) || !_contextState || !_cb || !_splashCB || !_curtainCB)
			return;
		if (cs::engine::GetSkyReflectionCubeCapture().has_value() || cs::engine::IsInWaterUpdate())
			return;

		// Apply per-weather overrides through the single weather core (zero direct TESWeather reads).
		const Settings frameSettings = cs::weather::Evaluate(_weather, _live.Get());
		if (!frameSettings.rainStreaks && !frameSettings.rainSplashes && !frameSettings.rainCurtains)
			return;

		// Skip indoors or when dry (0 ms GPU, 0 VRAM allocation while dry).
		if (cs::weather::Current().interior)
			return;
		const auto dynamic = cs::weather::CurrentDynamicState();
		const std::uint32_t totalCount = frameSettings.rainStreaks ?
		                                     wetness::ComputeRainInstanceCount(dynamic.rainIntensity, frameSettings.rainDensity) :
		                                     0u;
		const float splashProb = frameSettings.rainSplashes && frameSettings.splashOpacity > 0.0f ?
		                             wetness::ComputeSplashSpawnProbability(dynamic.rainIntensity, frameSettings.splashDensity) :
		                             0.0f;
		const std::uint32_t curtainCount = frameSettings.rainCurtains && frameSettings.curtainOpacity > 0.0f ?
		                                       wetness::ComputeCurtainInstanceCount(dynamic.rainIntensity, frameSettings.curtainDensity) :
		                                       0u;
		if (totalCount == 0u && splashProb <= 0.0f && curtainCount == 0u)
			return;

		auto* context = cs::engine::GetImmediateContext();
		if (!context || !_device)
			return;

		const bool drawStreaks = totalCount > 0u && EnsureLazyAssets(_device.get(), context);
		const bool drawSplashes = splashProb > 0.0f && EnsureLazySplashAssets(_device.get(), context) && EnsureSplashBuffers(_device.get());
		const bool drawCurtains = curtainCount > 0u && EnsureLazyCurtainAssets(_device.get(), context);
		if (!drawStreaks && !drawSplashes && !drawCurtains)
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
		const auto render = cs::render::GetRenderResolution().render;
		const UINT activeW = render.width > 0u ? (std::min)(render.width, mainDesc.Width) : mainDesc.Width;
		const UINT activeH = render.height > 0u ? (std::min)(render.height, mainDesc.Height) : mainDesc.Height;
		if (activeW == 0u || activeH == 0u)
			return;
		const bool needBacklight = drawStreaks || drawSplashes;
		if (needBacklight && !EnsureBacklightTarget(_device.get(), activeW, activeH))
			return;

		// FO4 unit conversion (~1 unit = 1/70 m = 0.0142857 m; matches Atmosphere unitsToKm * 1000).
		constexpr float kUnitsToM = 1.0f / 70.0f;
		const auto camOrigin = cs::engine::CameraWorldOrigin(*camera);
		const double camWorldMD[3]{
			static_cast<double>(camOrigin.x) * static_cast<double>(kUnitsToM),
			static_cast<double>(camOrigin.y) * static_cast<double>(kUnitsToM),
			static_cast<double>(camOrigin.z) * static_cast<double>(kUnitsToM)
		};
		const DirectX::XMFLOAT3 camWorldM{
			static_cast<float>(camWorldMD[0]),
			static_cast<float>(camWorldMD[1]),
			static_cast<float>(camWorldMD[2])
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
		const float curtainSpeed = frameSettings.curtainSpeed;
		const float curtainWindX = dynamic.windVelX * 0.65f * curtainSpeed;
		const float curtainWindY = dynamic.windVelY * 0.65f * curtainSpeed;
		const float curtainFallMps = 7.5f * (0.85f + 0.25f * dynamic.rainIntensity) * curtainSpeed;
		if (frameNum != _lastFrame) {
			_lastFrame = frameNum;
			if (dt > 1e-6f) {
				_simTimeSec += static_cast<double>(dt);
				_fallTravelM[0] += static_cast<double>(rainVelX) * static_cast<double>(dt);
				_fallTravelM[1] += static_cast<double>(rainVelY) * static_cast<double>(dt);
				_fallTravelM[2] += static_cast<double>(rainVelZ) * static_cast<double>(dt);
				_curtainTravelM[0] += static_cast<double>(curtainWindX) * 0.70 * static_cast<double>(dt);
				_curtainTravelM[1] += static_cast<double>(curtainWindY) * 0.70 * static_cast<double>(dt);
				_curtainTravelM[2] += -1.8 * static_cast<double>(curtainSpeed) * static_cast<double>(dt);
				_curtainNoiseWindM[0] += static_cast<double>(curtainWindX) * static_cast<double>(dt);
				_curtainNoiseWindM[1] += static_cast<double>(curtainWindY) * static_cast<double>(dt);
				_curtainNoiseFallM += static_cast<double>(curtainFallMps) * static_cast<double>(dt);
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
		_lastActiveInstances = drawStreaks ? totalCount : 0u;
		_lastActiveCurtains = drawCurtains ? curtainCount : 0u;

		auto* rainOccSRV = cs::engine::GetDepthStencilDepthSRV(RE::BSGraphics::DepthStencilTargetID::kRainOcclusion);
		const bool hasRainOcc = _hasOcclusionMatrix && rainOccSRV != nullptr;

		auto* atmo = Atmosphere::GetSingleton();
		const bool hasAtmo = atmo && atmo->IsActive() && atmo->IsEnabled();
		Atmosphere::ConsumerViews atmoViews{};
		if (hasAtmo)
			atmoViews = atmo->GetConsumerViews(false);
		const bool hasAtmoSky = hasAtmo && atmoViews.sky[0] && atmoViews.sky[3];
		const bool hasAtmoFog = hasAtmoSky && atmoViews.sky[2] && atmoViews.froxel[0];

		ID3D11ShaderResourceView* clusterViews[4]{};
		ID3D11ShaderResourceView* localShadowViews[2]{};
		ID3D11Buffer* strictLights = nullptr;
		auto* llf = LightLimitFix::GetSingleton();
		const bool hasLocalLights = llf && llf->IsActive() && llf->GetClusterViews(clusterViews, localShadowViews, strictLights);

		// Wrap world camera pos mod 100 m (for B1/B2 3D glimmer) and mod 10000 m (for B3 rain curtains, <1 mm ULP).
		const auto wrapMod = [](double v, double period) {
			double r = std::fmod(v, period);
			if (r < 0.0)
				r += period;
			return static_cast<float>(r);
		};
		const auto wrap100 = [&](double v) { return wrapMod(v, 100.0); };

		if (needBacklight) {
			wetness::RainStreaksConstants cbData{
				.shell0Phase = {
					wetness::WrapPhase01(rel0X, kNearBoxXY),
					wetness::WrapPhase01(rel0Y, kNearBoxXY),
					wetness::WrapPhase01(relZ, kNearBoxZ),
					static_cast<float>(kNearBoxXY) },
				.shell1Phase = { wetness::WrapPhase01(rel1X, kMidBoxXY), wetness::WrapPhase01(rel1Y, kMidBoxXY), wetness::WrapPhase01(relZ, kMidBoxZ), static_cast<float>(kMidBoxXY) },
				.shell2Phase = { wetness::WrapPhase01(rel2X, kFarBoxXY), wetness::WrapPhase01(rel2Y, kFarBoxXY), wetness::WrapPhase01(relZ, kFarBoxZ), static_cast<float>(kFarBoxXY) },
				.shellHeights = { static_cast<float>(kNearBoxZ), static_cast<float>(kMidBoxZ), static_cast<float>(kFarBoxZ), static_cast<float>(totalCount) },
				.shellCounts = { static_cast<float>(nearEnd), static_cast<float>(midEnd), fwdX, fwdY },
				.shellBiases = { static_cast<float>(kNearFwdBias), static_cast<float>(kMidFwdBias), static_cast<float>(kFarFwdBias), kUnitsToM },
				.rainVel = { rainVelX, rainVelY, rainVelZ, kShutterSec },
				.camVel = { _smoothedCamVelM.x, _smoothedCamVelM.y, _smoothedCamVelM.z, dynamic.rainIntensity },
				.streakParams = { frameSettings.rainDropSize, frameSettings.rainOpacity, frameSettings.rainFocusDistance, frameSettings.rainGustBreakup },
				.opticalParams = { frameSettings.rainBacklight, frameSettings.rainGlimmer, static_cast<float>(std::fmod(_simTimeSec, 10000.0)), hasLocalLights ? 1.0f : 0.0f },
				.viewport = { static_cast<float>(activeW), static_cast<float>(activeH), 1.0f / static_cast<float>(activeW), 1.0f / static_cast<float>(activeH) },
				.camPosM = { wrap100(camWorldM.x), wrap100(camWorldM.y), wrap100(camWorldM.z), hasRainOcc ? 1.0f : 0.0f },
				.occRow0 = { _occlusionMatrix._11, _occlusionMatrix._12, _occlusionMatrix._13, _occlusionMatrix._14 },
				.occRow1 = { _occlusionMatrix._21, _occlusionMatrix._22, _occlusionMatrix._23, _occlusionMatrix._24 },
				.occRow2 = { _occlusionMatrix._31, _occlusionMatrix._32, _occlusionMatrix._33, _occlusionMatrix._34 },
				.blurAndAtmo = { static_cast<float>(_backlightW), static_cast<float>(_backlightH), hasAtmoSky ? 1.0f : 0.0f, hasAtmoFog ? 1.0f : 0.0f }
			};
			_cb->Update(cbData);
		}

		const cs::render::ScopedContextState scope(context, _contextState.get());
		if (!scope.IsActive())
			return;

		// Unbind any RTV/PS views left in _contextState from the previous frame before reading mainSRV in CS.
		context->OMSetRenderTargets(0, nullptr, nullptr);
		ID3D11ShaderResourceView* nullPsSrvs[7]{};
		context->PSSetShaderResources(0, 7, nullPsSrvs);

		// Pass 1: 1/4-res pre-blurred SceneColor for refractive backlighting (shared by streaks & splashes).
		if (needBacklight) {
			cs::render::annotation::ScopedEvent event("WetnessEffects::SceneBacklight");
			cs::render::BindSharedData(context, cs::engine::ShaderStage::kCompute);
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

		// Pass 2 (Stage B3): Distant wind-driven volumetric rain curtains (14..275 m, drawn BEFORE splashes & near
		// rain streaks so foreground precipitation naturally passes in front of distant rain walls).
		if (drawCurtains) {
			cs::render::annotation::ScopedEvent event("WetnessEffects::RainCurtains");
			const std::uint32_t farCurtainCount = (curtainCount * 54u) / 100u;
			const double cFarRelX = camWorldMD[0] + static_cast<double>(fwdX) * kCurtainFarFwdBias - _curtainTravelM[0];
			const double cFarRelY = camWorldMD[1] + static_cast<double>(fwdY) * kCurtainFarFwdBias - _curtainTravelM[1];
			const double cMidRelX = camWorldMD[0] + static_cast<double>(fwdX) * kCurtainMidFwdBias - _curtainTravelM[0];
			const double cMidRelY = camWorldMD[1] + static_cast<double>(fwdY) * kCurtainMidFwdBias - _curtainTravelM[1];
			const double cRelZ = camWorldMD[2] - _curtainTravelM[2];

			// Physical wind slant slope dx/dz = windXY / fallSpeed, clamped to 0.50 (~26.5 deg max storm tilt).
			const float fallMag = (std::max)(-rainVelZ, 4.0f);
			float slantX = rainVelX / fallMag;
			float slantY = rainVelY / fallMag;
			const float slantLen = std::sqrt(slantX * slantX + slantY * slantY);
			if (slantLen > 0.50f) {
				const float scale = 0.50f / slantLen;
				slantX *= scale;
				slantY *= scale;
			}

			const wetness::RainCurtainsConstants curData{
				.farShellPhase = {
					wetness::WrapPhase01(cFarRelX, kCurtainFarBoxXY),
					wetness::WrapPhase01(cFarRelY, kCurtainFarBoxXY),
					wetness::WrapPhase01(cRelZ, kCurtainFarBoxZ),
					static_cast<float>(kCurtainFarBoxXY) },
				.midShellPhase = { wetness::WrapPhase01(cMidRelX, kCurtainMidBoxXY), wetness::WrapPhase01(cMidRelY, kCurtainMidBoxXY), wetness::WrapPhase01(cRelZ, kCurtainMidBoxZ), static_cast<float>(kCurtainMidBoxXY) },
				.shellDims = { static_cast<float>(kCurtainFarBoxZ), static_cast<float>(kCurtainMidBoxZ), kCurtainFarHeightOffset, kCurtainMidHeightOffset },
				.shellCounts = { static_cast<float>(farCurtainCount), static_cast<float>(curtainCount), fwdX, fwdY },
				.shellBiases = { static_cast<float>(kCurtainFarFwdBias), static_cast<float>(kCurtainMidFwdBias), kUnitsToM, dynamic.rainIntensity },
				.windAndSlant = { slantX, slantY, dynamic.effectiveWindSpeed, frameSettings.rainGustBreakup },
				.noiseScroll = { wrapMod(_curtainNoiseWindM[0], 10000.0), wrapMod(_curtainNoiseWindM[1], 10000.0), wrapMod(_curtainNoiseFallM, 10000.0), static_cast<float>(std::fmod(_simTimeSec, 10000.0)) },
				.curtainParams = { frameSettings.curtainOpacity, frameSettings.curtainScale, frameSettings.curtainDensity, curtainSpeed },
				.viewport = { static_cast<float>(activeW), static_cast<float>(activeH), 1.0f / static_cast<float>(activeW), 1.0f / static_cast<float>(activeH) },
				.camPosM = { wrapMod(camWorldMD[0], 10000.0), wrapMod(camWorldMD[1], 10000.0), wrapMod(camWorldMD[2], 10000.0), hasRainOcc ? 1.0f : 0.0f },
				.occRow0 = { _occlusionMatrix._11, _occlusionMatrix._12, _occlusionMatrix._13, _occlusionMatrix._14 },
				.occRow1 = { _occlusionMatrix._21, _occlusionMatrix._22, _occlusionMatrix._23, _occlusionMatrix._24 },
				.occRow2 = { _occlusionMatrix._31, _occlusionMatrix._32, _occlusionMatrix._33, _occlusionMatrix._34 },
				.atmoFlags = { hasAtmoSky ? 1.0f : 0.0f, hasAtmoFog ? 1.0f : 0.0f, 0.0f, 0.0f }
			};
			_curtainCB->Update(curData);

			const D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(activeW), static_cast<float>(activeH), 0.0f, 1.0f };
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

			ID3D11Buffer* curCb = _curtainCB->CB();
			context->VSSetConstantBuffers(0, 1, &curCb);
			context->PSSetConstantBuffers(0, 1, &curCb);

			ID3D11SamplerState* pointClamp = cs::render::GetPointClampSampler();
			ID3D11SamplerState* linearClamp = cs::render::GetLinearClampSampler();
			ID3D11SamplerState* linearWrap = _linearWrapSampler.get();

			ID3D11ShaderResourceView* curPsSrvs[4]{
				sceneDepth,
				_curtainNoiseSRV.get(),
				_curtainMaskSRV.get(),
				rainOccSRV
			};
			context->PSSetShaderResources(0, 4, curPsSrvs);
			ID3D11SamplerState* curPsSamps[2]{ linearWrap, pointClamp };
			context->PSSetSamplers(0, 2, curPsSamps);
			context->PSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &linearClamp);

			// Physical Atmosphere lighting & Aerial/SkyFogTo haze are evaluated per-vertex in VS_RainCurtain.
			context->VSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &linearClamp);
			if (hasAtmoSky) {
				context->VSSetShaderResources(cs::render::kAtmosphereSkySlot.first, 4, atmoViews.sky.data());
				context->VSSetShaderResources(cs::render::kAtmosphereFroxelSlot.first, 2, atmoViews.froxel.data());
				context->VSSetShaderResources(cs::render::kAtmosphereShaftsSlot.first, 2, atmoViews.shafts.data());
			}

			context->VSSetShader(_curtainVS.get(), nullptr, 0);
			context->PSSetShader(_curtainPS.get(), nullptr, 0);
			context->Draw(curtainCount * 6u, 0u);

			context->OMSetRenderTargets(0, nullptr, nullptr);
			context->PSSetShaderResources(0, 4, nullPsSrvs);
		}

		// Pass 3 (Stage B2): World-locked ground, roof & water impact splashes (drawn BEFORE rain streaks so
		// foreground falling drops naturally pass in front of surface splashes).
		if (drawSplashes) {
			cs::render::annotation::ScopedEvent event("WetnessEffects::RainSplashes");
			auto* gbufferNormal = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferNormal);
			auto* prepassStencil = (_prepassStencilFrame == frameNum) ? _prepassStencilSRV.get() : nullptr;
			auto* gbufferAmbient = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferAmbient);
			const double camFloorX = std::floor(camWorldMD[0]);
			const double camFloorY = std::floor(camWorldMD[1]);
			const double camFloorZ = std::floor(camWorldMD[2]);
			const wetness::RainSplashesConstants spData{
				.viewport = { static_cast<float>(activeW), static_cast<float>(activeH),
					1.0f / static_cast<float>(activeW), 1.0f / static_cast<float>(activeH) },
				.gridDims = { static_cast<float>(wetness::kSplashGridW), static_cast<float>(wetness::kSplashGridH),
					1.0f / static_cast<float>(wetness::kSplashGridW), 1.0f / static_cast<float>(wetness::kSplashGridH) },
				.camCellBase = { static_cast<std::int32_t>(camFloorX), static_cast<std::int32_t>(camFloorY),
					static_cast<std::int32_t>(camFloorZ), static_cast<std::int32_t>(wetness::kMaxSplashInstances) },
				.camCellFrac = { static_cast<float>(camWorldMD[0] - camFloorX), static_cast<float>(camWorldMD[1] - camFloorY),
					static_cast<float>(camWorldMD[2] - camFloorZ), kUnitsToM },
				.camPosMod100 = { wrap100(camWorldMD[0]), wrap100(camWorldMD[1]), wrap100(camWorldMD[2]), hasRainOcc ? 1.0f : 0.0f },
				.rainVel = { rainVelX, rainVelY, rainVelZ, dynamic.rainIntensity },
				.splashParams = { splashProb, frameSettings.splashOpacity, frameSettings.splashScale, frameSettings.rainGustBreakup },
				.opticalParams = { frameSettings.rainBacklight, frameSettings.rainGlimmer, static_cast<float>(std::fmod(_simTimeSec, 10000.0)),
					hasLocalLights ? 1.0f : 0.0f },
				.atmoFlags = { hasAtmoSky ? 1.0f : 0.0f, hasAtmoFog ? 1.0f : 0.0f, gbufferNormal ? 1.0f : 0.0f, prepassStencil ? 1.0f : 0.0f },
				.occRow0 = { _occlusionMatrix._11, _occlusionMatrix._12, _occlusionMatrix._13, _occlusionMatrix._14 },
				.occRow1 = { _occlusionMatrix._21, _occlusionMatrix._22, _occlusionMatrix._23, _occlusionMatrix._24 },
				.occRow2 = { _occlusionMatrix._31, _occlusionMatrix._32, _occlusionMatrix._33, _occlusionMatrix._34 },
				.splashRanges = { 8.5f, 17.5f, 28.0f, 10.5f },
				.splashTuning = { frameSettings.splashDensity, gbufferAmbient ? 1.0f : 0.0f, 0.0f, 0.0f }
			};
			_splashCB->Update(spData);

			ID3D11Buffer* spCb = _splashCB->CB();
			ID3D11SamplerState* pointClamp = cs::render::GetPointClampSampler();
			ID3D11SamplerState* linearClamp = cs::render::GetLinearClampSampler();
			ID3D11SamplerState* linearWrap = _linearWrapSampler.get();

			// 2a. CS_BuildSplashes: world-locked coarse screen-grid surface probe -> AppendStructuredBuffer.
			cs::render::BindSharedData(context, cs::engine::ShaderStage::kCompute);
			context->CSSetConstantBuffers(0, 1, &spCb);
			ID3D11ShaderResourceView* buildSrvs[7]{
				sceneDepth,
				gbufferNormal,
				rainOccSRV,
				_splashScaleSRV.get(),
				_glimmerSRV.get(),
				prepassStencil,
				gbufferAmbient
			};
			context->CSSetShaderResources(0, 7, buildSrvs);
			ID3D11SamplerState* buildSamps[2]{ linearWrap, pointClamp };
			context->CSSetSamplers(0, 2, buildSamps);
			ID3D11UnorderedAccessView* appendUav = _splashInstancesUAV.get();
			const UINT zeroInit = 0u;
			context->CSSetUnorderedAccessViews(0, 1, &appendUav, &zeroInit);
			context->CSSetShader(_splashBuildCS.get(), nullptr, 0);
			context->Dispatch(Groups(wetness::kSplashGridW, 8u), Groups(wetness::kSplashGridH, 8u), 1u);

			// Unbind build UAV & SRVs before CopyStructureCount and indirect args pass.
			ID3D11UnorderedAccessView* nullUav = nullptr;
			context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
			ID3D11ShaderResourceView* nullBuildSrvs[7]{};
			context->CSSetShaderResources(0, 7, nullBuildSrvs);

			// 2b. Copy AppendStructuredBuffer counter -> clamp & build DrawInstancedIndirect args on GPU.
			context->CopyStructureCount(_splashCountBuf.get(), 0u, _splashInstancesUAV.get());
			ID3D11ShaderResourceView* cntSrv = _splashCountSRV.get();
			ID3D11UnorderedAccessView* argsUav = _splashIndirectUAV.get();
			context->CSSetShaderResources(0, 1, &cntSrv);
			context->CSSetUnorderedAccessViews(0, 1, &argsUav, nullptr);
			context->CSSetShader(_splashArgsCS.get(), nullptr, 0);
			context->Dispatch(1u, 1u, 1u);
			context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
			ID3D11ShaderResourceView* nullOneSrv = nullptr;
			context->CSSetShaderResources(0, 1, &nullOneSrv);

			// 2c. DrawInstancedIndirect: render Splashes_Large + Splashes_Small into kMain.
			const D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(activeW), static_cast<float>(activeH), 0.0f, 1.0f };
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
			context->VSSetConstantBuffers(0, 1, &spCb);
			context->PSSetConstantBuffers(0, 1, &spCb);

			ID3D11ShaderResourceView* instSrv = _splashInstancesSRV.get();
			context->VSSetShaderResources(0, 1, &instSrv);

			ID3D11ShaderResourceView* spPsSrvs[6]{
				sceneDepth,
				_splashDropletsSRV.get(),
				_splashDotSRV.get(),
				_glimmerSRV.get(),
				_backlightSRV.get(),
				prepassStencil
			};
			context->PSSetShaderResources(0, 6, spPsSrvs);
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

			context->VSSetShader(_splashVS.get(), nullptr, 0);
			context->PSSetShader(_splashPS.get(), nullptr, 0);
			context->DrawInstancedIndirect(_splashIndirectBuf.get(), 0u);

			context->OMSetRenderTargets(0, nullptr, nullptr);
			context->VSSetShaderResources(0, 1, &nullOneSrv);
			context->PSSetShaderResources(0, 6, nullPsSrvs);
		}

		// Pass 4 (Stage B1): GPU-instanced 3-shell 3D rain streaks into kMain.
		if (drawStreaks) {
			cs::render::annotation::ScopedEvent event("WetnessEffects::RainStreaks");
			const D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(activeW), static_cast<float>(activeH), 0.0f, 1.0f };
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
		const bool devMode = cs::Menu::Get().IsDeveloperMode();
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		constexpr ui::Collapsible closed{};

		if (const ui::Section section{ "wetness-quick", i18n::Tr("Rain & Wetness Core Toggles", "雨幕、潮湿与积水开关") }; section) {
			field(&Settings::rainStreaks, { .label = i18n::Tr("3D refracted rain streaks", "开启 3D 物理雨丝") });
			field(&Settings::rainSplashes, { .label = i18n::Tr("Ground raindrop splashes", "开启地面雨滴溅射") });
			field(&Settings::rainCurtains, { .label = i18n::Tr("Distant rain curtains", "开启远景风吹雨幕") });
			field(&Settings::surfaceWetness, { .label = i18n::Tr("Dynamic surface wetness", "开启建筑与地面动态潮湿") });
			field(&Settings::puddles, { .label = i18n::Tr("Rain puddles & ripples", "开启地面动态积水与涟漪") });
			if (_assetsAttempted && !_assetsReady.load(std::memory_order_acquire))
				ui::native::DrawNote(i18n::Tr("Assets missing under Data\\Shaders\\FO4\\WetnessEffects\\Assets\\; stock rain remains active.", "未找到雨天贴图资产，已自动回退至原版雨效。"));
		}
		if (const ui::Section section{ "wetness-rain-streaks", i18n::Tr("Rain Streaks Tuning (Advanced)", "雨丝精细调优 (高级)"), closed }; section) {
			field(&Settings::rainDensity, { .format = "%.2f" });
			field(&Settings::rainOpacity, { .format = "%.2f" });
			field(&Settings::rainDropSize, { .format = "%.2f" });
			field(&Settings::rainFocusDistance, { .format = "%.1f m" });
			field(&Settings::rainBacklight, { .format = "%.2f" });
			field(&Settings::rainGlimmer, { .format = "%.2f" });
			field(&Settings::rainGustBreakup, { .format = "%.2f" });
			if (devMode) {
				const auto dyn = cs::weather::CurrentDynamicState();
				ui::native::DrawNote(std::format("Rain intensity {:.2f}, active streaks {}, wind {:.1f} m/s", dyn.rainIntensity, _lastActiveInstances, dyn.effectiveWindSpeed));
			}
		}
		if (const ui::Section section{ "wetness-rain-splashes", i18n::Tr("Rain Splashes & Curtains (Advanced)", "溅射与雨幕微调 (高级)"), closed }; section) {
			field(&Settings::splashDensity, { .format = "%.2f" });
			field(&Settings::splashOpacity, { .format = "%.2f" });
			field(&Settings::splashScale, { .format = "%.2f" });
			field(&Settings::curtainDensity, { .format = "%.2f" });
			field(&Settings::curtainOpacity, { .format = "%.2f" });
			field(&Settings::curtainSpeed, { .format = "%.2f" });
			field(&Settings::curtainScale, { .format = "%.2f" });
		}
		if (const ui::Section section{ "wetness-surface-c1", i18n::Tr("Surface Wetness & Puddles (Advanced)", "材质潮湿与积水微调 (高级)"), closed }; section) {
			field(&Settings::wetnessStrength, { .format = "%.2f" });
			field(&Settings::wetnessDarkening, { .format = "%.2f" });
			field(&Settings::wetnessGlossiness, { .format = "%.2f" });
			field(&Settings::wetnessPorosity, { .format = "%.2f" });
			field(&Settings::puddleCoverage, { .format = "%.2f" });
			field(&Settings::puddleScale, { .format = "%.2f" });
			field(&Settings::puddleRainRipples, { .format = "%.2f" });
			field(&Settings::puddleWindRipples, { .format = "%.2f" });
			if (devMode) {
				const auto dyn = cs::weather::CurrentDynamicState();
				ui::native::DrawNote(std::format("Surface wetness {:.2f}, puddles {:.2f}, ripple rate {:.2f}", dyn.wetness, dyn.puddleWetness, dyn.rainRippleRate));
			}
		}
		if (devMode) {
			if (const ui::Section section{ "wetness-performance", i18n::Tr("Performance (Developer)", "Pass 耗时统计 (开发者)"), closed }; section) {
				cs::render::profiling::KeepActive();
				float total = 0.0f;
				for (const auto& result : cs::render::profiling::GetProfiler().GetResults()) {
					if (!result.valid || !result.name.starts_with("WetnessEffects::"))
						continue;
					total += result.gpuTimeMs;
					ui::native::DrawNote(std::format("{}: {:.3f} ms", result.name.substr(16), result.gpuTimeMs));
				}
				ui::native::DrawNote(std::format("Total: {:.3f} ms", total));
			}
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
