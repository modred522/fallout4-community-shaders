#include "GlobalIllumination.h"
#include "ScreenSpaceGI.h"

#include "Atmosphere.h"
#include "ImageBasedLighting.h"
#include "LightLimitFix.h"
#include "Log.h"
#include "LogThrottle.h"
#include "Menu/I18n.h"
#include "Menu/Menu.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "RE/D/DrawWorld.h"
#include "Render/Annotation.h"
#include "Render/CanonicalDepth.h"
#include "Render/ComputePasses.h"
#include "Render/Engine.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameProfiler.h"
#include "Render/Occlusion/OccluderBatch.h"
#include "Render/Occlusion/OccluderScene.h"
#include "Render/RenderExtents.h"
#include "Render/RenderHooks.h"
#include "Render/RendererContext.h"
#include "Render/ShaderInjection.h"
#include "Render/SharedData.h"
#include "Render/SharedDataLayout.h"
#include "Render/SubstrateSlots.h"
#include "SceneEngine.h"
#include "Skylighting.h"
#include "Telemetry/Telemetry.h"
#include "Utils/CSUtil.h"
#include "World/Sky.h"

#include <RE/E/EXTERIOR_DATA.h>
#include <RE/G/GridCellArray.h>
#include <RE/T/TES.h>
#include <RE/T/TESObjectCELL.h>
#include <RE/T/TESObjectLAND.h>
#include <RE/T/TESWorldSpace.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <exception>
#include <numbers>
#include <vector>

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.globalillumination");

		using RT = RE::BSGraphics::RenderTargetID;

		constexpr const wchar_t* kMaintenanceCSPath = L"Data\\Shaders\\FO4\\GlobalIllumination\\GIVoxelMaintenanceCS.hlsl";
		constexpr const wchar_t* kInjectSurfaceCSPath = L"Data\\Shaders\\FO4\\GlobalIllumination\\GISurfaceInjectCS.hlsl";
		constexpr const wchar_t* kRelightSurfaceCSPath = L"Data\\Shaders\\FO4\\GlobalIllumination\\GISurfaceRelightCS.hlsl";
		constexpr const wchar_t* kTraceProbesCSPath = L"Data\\Shaders\\FO4\\GlobalIllumination\\GIDDGITraceCS.hlsl";
		constexpr const wchar_t* kUpdateProbesCSPath = L"Data\\Shaders\\FO4\\GlobalIllumination\\GIDDGIUpdateCS.hlsl";
		constexpr const wchar_t* kRelocateProbesCSPath = L"Data\\Shaders\\FO4\\GlobalIllumination\\GIDDGIRelocateCS.hlsl";
		constexpr const wchar_t* kNearFieldCSPath = L"Data\\Shaders\\FO4\\GlobalIllumination\\GINearFieldCS.hlsl";
		constexpr const wchar_t* kDebugPSPath = L"Data\\Shaders\\FO4\\GlobalIllumination\\GIVoxelDebugPS.hlsl";
		constexpr float kGiMinOccluderRadiusUnits = 24.0f;          // ~0.34 m matching outdoor L0 0.4 m voxel resolution.
		constexpr float kGiInteriorMinOccluderRadiusUnits = 10.0f;  // ~0.14 m matching interior L0 0.15 m voxel resolution.
		constexpr float kGiBelowGridMarginUnits = 512.0f;
		constexpr float kOutdoorSunHalfExtentUnits = 204.8f * GlobalIllumination::kUnitsPerMeter;  // 409.6 m -> 0.20 m/texel
		constexpr float kOutdoorSunHalfDepthUnits = 350.0f * GlobalIllumination::kUnitsPerMeter;   // 700.0 m depth span
		constexpr float kInteriorSunHalfExtentUnits = 80.0f * GlobalIllumination::kUnitsPerMeter;  // 160.0 m -> 0.078 m/texel crisp skylight shafts
		constexpr float kInteriorSunHalfDepthUnits = 150.0f * GlobalIllumination::kUnitsPerMeter;  // 300.0 m depth span
		constexpr std::size_t kMaxPendingRegions = 256u;

		struct GIRayHitCPU
		{
			float radiance[3];
			float hitDist;
		};
		static_assert(sizeof(GIRayHitCPU) == 16);

		// Low-discrepancy R3 quasi-random sequence -> Shoemake (Graphics Gems III, 1992) uniform SO(3) rotation matrix.
		void BuildRayRotationMatrix(std::uint32_t a_frameIndex, float (&a_row0)[4], float (&a_row1)[4], float (&a_row2)[4]) noexcept
		{
			constexpr double kA1 = 0.8191725133961645;
			constexpr double kA2 = 0.6710436067037893;
			constexpr double kA3 = 0.5497004779019703;
			const double n = static_cast<double>(a_frameIndex + 1u);
			const auto frac = [](double a_v) noexcept -> float {
				return static_cast<float>(a_v - std::floor(a_v));
			};
			const float u1 = frac(0.5 + n * kA1);
			const float u2 = frac(0.5 + n * kA2);
			const float u3 = frac(0.5 + n * kA3);

			const float s1 = std::sqrt(std::max(0.0f, 1.0f - u1));
			const float s2 = std::sqrt(std::max(0.0f, u1));
			const float t1 = 2.0f * std::numbers::pi_v<float> * u2;
			const float t2 = 2.0f * std::numbers::pi_v<float> * u3;

			const float qx = s1 * std::sin(t1);
			const float qy = s1 * std::cos(t1);
			const float qz = s2 * std::sin(t2);
			const float qw = s2 * std::cos(t2);

			a_row0[0] = 1.0f - 2.0f * (qy * qy + qz * qz);
			a_row0[1] = 2.0f * (qx * qy - qz * qw);
			a_row0[2] = 2.0f * (qx * qz + qy * qw);
			a_row0[3] = 0.0f;

			a_row1[0] = 2.0f * (qx * qy + qz * qw);
			a_row1[1] = 1.0f - 2.0f * (qx * qx + qz * qz);
			a_row1[2] = 2.0f * (qy * qz - qx * qw);
			a_row1[3] = 0.0f;

			a_row2[0] = 2.0f * (qx * qz - qy * qw);
			a_row2[1] = 2.0f * (qy * qz + qx * qw);
			a_row2[2] = 1.0f - 2.0f * (qx * qx + qy * qy);
			a_row2[3] = 0.0f;
		}

		[[nodiscard]] bool CreateTexture2DUAV(
			ID3D11Device* a_device,
			std::uint32_t a_w,
			std::uint32_t a_h,
			DXGI_FORMAT a_format,
			const char* a_name,
			winrt::com_ptr<ID3D11Texture2D>& a_tex,
			winrt::com_ptr<ID3D11ShaderResourceView>& a_srv,
			winrt::com_ptr<ID3D11UnorderedAccessView>& a_uav)
		{
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = a_w;
			desc.Height = a_h;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = a_format;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

			if (FAILED(a_device->CreateTexture2D(&desc, nullptr, a_tex.put())))
				return false;
			if (FAILED(a_device->CreateShaderResourceView(a_tex.get(), nullptr, a_srv.put())))
				return false;
			if (FAILED(a_device->CreateUnorderedAccessView(a_tex.get(), nullptr, a_uav.put())))
				return false;
			cs::render::annotation::SetName(a_tex.get(), a_name);
			return true;
		}

		struct AutoRegister
		{
			AutoRegister() { cs::FeatureManager::Get().Register(GlobalIllumination::GetSingleton()); }
		} autoRegister;

		// Identical to WaterEffects::SampleLoadedLandWorldZ (exact TESObjectLAND 33x33 vertex height interpolation).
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

		[[nodiscard]] bool CreateTexture3D(
			ID3D11Device* a_device,
			std::uint32_t a_w,
			std::uint32_t a_h,
			std::uint32_t a_d,
			DXGI_FORMAT a_format,
			const char* a_name,
			winrt::com_ptr<ID3D11Texture3D>& a_tex,
			winrt::com_ptr<ID3D11ShaderResourceView>& a_srv,
			winrt::com_ptr<ID3D11UnorderedAccessView>& a_uav)
		{
			D3D11_TEXTURE3D_DESC desc{};
			desc.Width = a_w;
			desc.Height = a_h;
			desc.Depth = a_d;
			desc.MipLevels = 1;
			desc.Format = a_format;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

			if (FAILED(a_device->CreateTexture3D(&desc, nullptr, a_tex.put())))
				return false;
			if (FAILED(a_device->CreateShaderResourceView(a_tex.get(), nullptr, a_srv.put())))
				return false;
			if (FAILED(a_device->CreateUnorderedAccessView(a_tex.get(), nullptr, a_uav.put())))
				return false;
			cs::render::annotation::SetName(a_tex.get(), a_name);
			return true;
		}

		[[nodiscard]] std::uint32_t DivUp(std::uint32_t a_val, std::uint32_t a_div) noexcept
		{
			return (a_val + a_div - 1u) / a_div;
		}

		[[nodiscard]] float Dot3(const std::array<float, 3>& a_a, const std::array<float, 3>& a_b) noexcept
		{
			return a_a[0] * a_b[0] + a_a[1] * a_b[1] + a_a[2] * a_b[2];
		}

		[[nodiscard]] std::array<float, 3> Cross3(const std::array<float, 3>& a_a, const std::array<float, 3>& a_b) noexcept
		{
			return {
				a_a[1] * a_b[2] - a_a[2] * a_b[1],
				a_a[2] * a_b[0] - a_a[0] * a_b[2],
				a_a[0] * a_b[1] - a_a[1] * a_b[0]
			};
		}

		[[nodiscard]] std::array<float, 3> Normalize3(const std::array<float, 3>& a_v) noexcept
		{
			const float lenSq = Dot3(a_v, a_v);
			if (lenSq < 1e-12f)
				return { 0.0f, 0.0f, 1.0f };
			const float inv = 1.0f / std::sqrt(lenSq);
			return { a_v[0] * inv, a_v[1] * inv, a_v[2] * inv };
		}
	}

	GlobalIllumination* GlobalIllumination::GetSingleton()
	{
		static GlobalIllumination instance;
		return &instance;
	}

	bool GlobalIllumination::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	void GlobalIllumination::BindVoxelDensity(ID3D11DeviceContext* a_context) const
	{
		const bool ready = _voxelDensityReady.load(std::memory_order_acquire) && _voxelDensity[0].srv && _voxelDensity[1].srv;
		ID3D11ShaderResourceView* srvs[2]{
			ready ? _voxelDensity[0].srv.get() : nullptr,
			ready ? _voxelDensity[1].srv.get() : nullptr
		};
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kGlobalIlluminationVoxelDensitySlot.first, 2, srvs);
		ID3D11SamplerState* wrapSampler = _linearWrapSampler.get();
		cs::engine::BindInjectionSamplers(a_context, cs::render::kGlobalIlluminationVoxelWrapSamplerSlot.first, 1, &wrapSampler);
	}

	void GlobalIllumination::Load()
	{
		if (!cs::engine::RegisterFeatureShaderBindings(*this, [this](cs::engine::ShaderReplacementRegistration& registration) {
				switch (registration.targetId) {
				case cs::engine::ShaderInjectionTarget::kDfTiledLighting:
				case cs::engine::ShaderInjectionTarget::kBsdfLight:
					registration.bind = [this](ID3D11DeviceContext* context) { BindVoxelDensity(context); };
					break;
				default:
					break;
				}
			})) {
			FailLoad("Failed to register GlobalIllumination shader bindings.");
			return;
		}
		const auto hooks = cs::engine::InstallOccluderSceneHooks();
		bool hooksOk = true;
		for (const auto& hook : hooks)
			hooksOk = hooksOk && hook.installed;
		if (!hooksOk)
			L->warn("GlobalIllumination: one or more OccluderScene hooks unavailable; voxel updates may be partial.");

		if (!cs::engine::RegisterPreDeferredLightsImpl(
				*this, [this] { OnPreDeferredLights(); }, cs::engine::HookPriority::Default) ||
			!cs::engine::RegisterPostDeferredLightsImpl(
				*this, [this] { OnPostDeferredLights(); }, cs::engine::HookPriority::Default) ||
			!cs::engine::RegisterPreImagespace(
				*this, [this] { DrawDebugOverlay(); }, static_cast<cs::engine::HookPriority>(-50))) {
			FailLoad("Failed to register GlobalIllumination render hooks.");
			return;
		}
		_registrationsReady.store(true, std::memory_order_release);
		L->info("GlobalIllumination Phase 1-4 hooks registered (default enabled={}, probe slots t{}-t{}).",
			IsEnabled(), cs::render::kGlobalIlluminationSlot.first, cs::render::kGlobalIlluminationSlot.last());
	}

	void GlobalIllumination::OnDataLoaded()
	{
		cs::engine::RegisterOccluderSceneSinks();
	}

	void GlobalIllumination::OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device)
	{
		cs::engine::CreateOccluderBatchResources();
		if (!a_device)
			return;
		if (!CompileShaders(nullptr))
			return;
		if (!CreateResources(a_device))
			return;
		L->info("GlobalIllumination Phase 1-3 resources ready (brickmap 2.39 MB + sun shadow 16 MB + surface cache 30 MB + DDGI 31.10 MB = 79.49 MB).");
	}

	std::array<std::int32_t, 3> GlobalIllumination::ComputeDesiredProbeOrigin(const float (&a_camPos)[3], std::uint32_t a_cascade, bool a_interior) noexcept
	{
		const auto& spacings = ActiveProbeSpacingMeters(a_interior);
		const float spacingUnits = spacings[a_cascade] * kUnitsPerMeter;
		return {
			static_cast<std::int32_t>(std::floor(a_camPos[0] / spacingUnits)) - static_cast<std::int32_t>(kProbeDimX / 2u),
			static_cast<std::int32_t>(std::floor(a_camPos[1] / spacingUnits)) - static_cast<std::int32_t>(kProbeDimY / 2u),
			static_cast<std::int32_t>(std::floor(a_camPos[2] / spacingUnits)) - static_cast<std::int32_t>(kProbeDimZ / 2u)
		};
	}

	bool GlobalIllumination::ResolveGiDomain(bool& a_outInterior) const noexcept
	{
		const auto* tes = RE::TES::GetSingleton();
		if (!tes) {
			a_outInterior = false;
			return false;
		}
		if (tes->interiorCell != nullptr) {
			a_outInterior = true;
			return _settings.EnableInteriorGI;
		}
		a_outInterior = false;
		return true;
	}

	void GlobalIllumination::Prepass()
	{
		auto* context = cs::engine::GetImmediateContext();
		if (!context)
			return;
		bool inInterior = false;
		const bool domainActive = ResolveGiDomain(inInterior);
		const bool rtOverride = _externalRtGiOverride.load(std::memory_order_acquire);
		const bool ready = !rtOverride && IsEnabled() && domainActive && _settings.EnableSurfaceCache && _settings.EnableDDGI &&
		                   _resourcesReady.load(std::memory_order_acquire) &&
		                   _probesInitialized.load(std::memory_order_acquire);
		if (auto* ibl = ImageBasedLighting::GetSingleton())
			ibl->SetPureUpperHemisphereSky(!inInterior && (rtOverride || (ready && _settings.PurePhysicalSkyAmbient)));
		ID3D11ShaderResourceView* views[cs::render::kGlobalIlluminationSlot.count]{};
		if (ready) {
			views[0] = _ddgiBounceAtlas.srv.get();
			views[1] = _ddgiVisibilityAtlas.srv.get();
			views[2] = _ddgiProbeState.srv.get();
			views[3] = (_settings.EnableNearFieldTrace && _nfReady.load(std::memory_order_acquire)) ? _nfRaw.srv.get() : nullptr;
		}
		cs::engine::BindFrameShaderResources(
			context,
			cs::engine::ShaderStage::kPixel,
			cs::render::kGlobalIlluminationSlot.first,
			cs::render::kGlobalIlluminationSlot.count,
			views);
	}

	void GlobalIllumination::WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4)
	{
		bool inInterior = false;
		const bool domainActive = ResolveGiDomain(inInterior);
		const auto& spacings = ActiveProbeSpacingMeters(inInterior);

		a_fo4.GIProbeSpacingAndIntensity = {
			spacings[0] * kUnitsPerMeter,
			spacings[1] * kUnitsPerMeter,
			spacings[2] * kUnitsPerMeter,
			std::clamp(_settings.BounceIntensity, 0.0f, 2.0f)
		};

		const auto cam = cs::engine::GetCapturedWorldCameraRecord(cs::engine::GetFrameCount());
		const bool rtOverride = _externalRtGiOverride.load(std::memory_order_acquire);
		const bool bounceActive = !rtOverride && IsEnabled() && domainActive && cam.has_value() &&
		                          _settings.EnableSurfaceCache && _settings.EnableDDGI &&
		                          _resourcesReady.load(std::memory_order_acquire) &&
		                          _shadersReady.load(std::memory_order_acquire) &&
		                          _probesInitialized.load(std::memory_order_acquire);

		std::uint32_t flags = 0u;
		float interiorFloor = 1.0f;
		float interiorFakeFillScale = 1.0f;
		float interiorVoxelShadowStrength = 0.0f;
		const float interiorVoxelShadowSoftness = std::clamp(_settings.InteriorVoxelShadowSoftness, 0.04f, 0.30f);
		const auto& voxSizesM = ActiveVoxelSizeMeters(inInterior);
		const float voxC0Units = voxSizesM[0] * kUnitsPerMeter;
		const float voxC1Units = voxSizesM[1] * kUnitsPerMeter;
		DirectX::XMFLOAT4 c0OriginAndSize{ 0.0f, 0.0f, 0.0f, voxC0Units };
		DirectX::XMFLOAT4 c1OriginAndSize{ 0.0f, 0.0f, 0.0f, voxC1Units };
		if (rtOverride) {
			// Hardware RTGI owns indirect bounce; preserve pure 0-bounce sky & interior ambient decoupling
			// so SkyIBL/DALC never double-count lower-hemisphere ground bounce on top of RTGI.
			if (!inInterior) {
				flags |= 4u;
			} else {
				flags |= 16u;
				if (_settings.DecoupleInteriorAmbient) {
					flags |= 32u;
					interiorFloor = std::clamp(_settings.InteriorAmbientFloor, 0.0f, 1.0f);
				}
				if (_settings.InteriorLightOverhaul) {
					flags |= 64u;
					interiorFakeFillScale = std::clamp(_settings.InteriorFakeFillFloor, 0.0f, 1.0f);
				}
			}
			for (std::uint32_t c = 0; c < kProbeCascadeCount; ++c)
				a_fo4.GIProbeOrigin[c] = { 0, 0, 0, 0 };
		} else if (bounceActive) {
			flags |= 1u;
			if (_settings.MultiBounceStrength > 1e-4f)
				flags |= 2u;
			// PurePhysicalSkyAmbient stays strictly outdoor-only (UE 5.6 SkyLight lower hemisphere black).
			if (!inInterior && _settings.PurePhysicalSkyAmbient)
				flags |= 4u;
			if (_settings.EnableNearFieldTrace && _nfReady.load(std::memory_order_acquire))
				flags |= 8u;
			if (inInterior) {
				flags |= 16u;
				if (_settings.DecoupleInteriorAmbient) {
					flags |= 32u;
					interiorFloor = std::clamp(_settings.InteriorAmbientFloor, 0.0f, 1.0f);
				}
				if (_settings.InteriorLightOverhaul) {
					flags |= 64u;
					interiorFakeFillScale = std::clamp(_settings.InteriorFakeFillFloor, 0.0f, 1.0f);
					if (_settings.InteriorVoxelLocalShadows && _voxelDensityReady.load(std::memory_order_acquire)) {
						flags |= 128u;
						interiorVoxelShadowStrength = 1.0f;
					}
				}
			}
			const float camPos[3]{ cam->PosAdjust.x, cam->PosAdjust.y, cam->PosAdjust.z };
			for (std::uint32_t c = 0; c < kProbeCascadeCount; ++c) {
				const auto orig = ComputeDesiredProbeOrigin(camPos, c, inInterior);
				a_fo4.GIProbeOrigin[c] = { orig[0], orig[1], orig[2], 0 };
			}
			const float brick0 = voxC0Units * static_cast<float>(kBrickSize);
			const float brick1 = voxC1Units * static_cast<float>(kBrickSize);
			// Compute this frame's desired toroidal brick origin (matching OnPreDeferredLights scroll) so
			// FO4VoxelLocalShadow never reads a 1-frame-stale C0/C1 origin after _voxelDensity scrolls.
			c0OriginAndSize = {
				static_cast<float>(static_cast<std::int32_t>(std::floor(camPos[0] / brick0)) - static_cast<std::int32_t>(kBrickGridDim / 2u)) * brick0,
				static_cast<float>(static_cast<std::int32_t>(std::floor(camPos[1] / brick0)) - static_cast<std::int32_t>(kBrickGridDim / 2u)) * brick0,
				static_cast<float>(static_cast<std::int32_t>(std::floor(camPos[2] / brick0)) - static_cast<std::int32_t>(kBrickGridDim / 2u)) * brick0,
				voxC0Units
			};
			c1OriginAndSize = {
				static_cast<float>(static_cast<std::int32_t>(std::floor(camPos[0] / brick1)) - static_cast<std::int32_t>(kBrickGridDim / 2u)) * brick1,
				static_cast<float>(static_cast<std::int32_t>(std::floor(camPos[1] / brick1)) - static_cast<std::int32_t>(kBrickGridDim / 2u)) * brick1,
				static_cast<float>(static_cast<std::int32_t>(std::floor(camPos[2] / brick1)) - static_cast<std::int32_t>(kBrickGridDim / 2u)) * brick1,
				voxC1Units
			};
		} else {
			for (std::uint32_t c = 0; c < kProbeCascadeCount; ++c)
				a_fo4.GIProbeOrigin[c] = { 0, 0, 0, 0 };
		}

		a_fo4.GIParams = {
			std::clamp(_settings.NormalBias, 0.02f, 0.40f),
			std::clamp(_settings.ViewBias, 0.05f, 0.60f),
			kIrradianceGamma,
			std::bit_cast<float>(flags)
		};
		a_fo4.GIInteriorParams = { interiorFloor, interiorFakeFillScale, interiorVoxelShadowStrength, interiorVoxelShadowSoftness };
		a_fo4.GIVoxelC0OriginAndSize = c0OriginAndSize;
		a_fo4.GIVoxelC1OriginAndSize = c1OriginAndSize;
	}

	GlobalIllumination::InteriorFroxelBindings GlobalIllumination::GetInteriorFroxelBindings() const noexcept
	{
		InteriorFroxelBindings out{};
		if (!IsEnabled() || !_settings.EnableInteriorGI || !_interiorActive.load(std::memory_order_acquire) ||
			!_resourcesReady.load(std::memory_order_acquire) || !_gridInitialized.load(std::memory_order_acquire))
			return out;
		if (_solidBricks.srv && _occMip0.srv) {
			out.voxelValid = true;
			out.solidBricks = _solidBricks.srv.get();
			out.occMip0 = _occMip0.srv.get();
			for (std::uint32_t c = 0; c < 2u; ++c) {
				out.brickOrigin[c][0] = _brickOrigin[c][0];
				out.brickOrigin[c][1] = _brickOrigin[c][1];
				out.brickOrigin[c][2] = _brickOrigin[c][2];
				out.brickOrigin[c][3] = 0;
				out.voxelSizes[c] = kInteriorVoxelSizeMeters[c] * kUnitsPerMeter;
			}
		}
		if (_settings.EnableSurfaceCache && _settings.EnableDDGI && _probesInitialized.load(std::memory_order_acquire) &&
			_ddgiBounceAtlas.srv && _ddgiVisibilityAtlas.srv && _ddgiProbeState.srv) {
			out.ddgiValid = true;
			out.ddgiBounce = _ddgiBounceAtlas.srv.get();
			out.ddgiVisibility = _ddgiVisibilityAtlas.srv.get();
			out.ddgiProbeState = _ddgiProbeState.srv.get();
		}
		return out;
	}

	bool GlobalIllumination::IsBounceActiveThisDomain() const noexcept
	{
		bool inInterior = false;
		const bool domainActive = ResolveGiDomain(inInterior);
		return IsEnabled() && domainActive && _settings.EnableSurfaceCache && _settings.EnableDDGI &&
		       _resourcesReady.load(std::memory_order_acquire) &&
		       _shadersReady.load(std::memory_order_acquire) &&
		       _probesInitialized.load(std::memory_order_acquire);
	}

	void GlobalIllumination::SetExternalRtGiOverride(bool a_active) noexcept
	{
		const bool prev = _externalRtGiOverride.exchange(a_active, std::memory_order_acq_rel);
		if (!a_active && prev) {
			_forceRebuild.store(true, std::memory_order_release);
		}
	}

	void GlobalIllumination::ReleaseVoxelAndDdgiResources() noexcept
	{
		_solidBricks = {};
		_foliageBricks = {};
		_occMip0 = {};
		_occMip1 = {};
		_occMip2 = {};
		_terrainHeight = {};
		for (auto& vd : _voxelDensity)
			vd = {};
		_sunShadowMap = {};
		_surfaceAlbedo = {};
		_surfaceRadiance = {};
		_surfaceEmissive = {};
		_ddgiBounceAtlas = {};
		_ddgiVisibilityAtlas = {};
		_ddgiProbeState = {};
		_ddgiRayBuffer = {};
		_nfDepth = {};
		_nfPrevDepth = {};
		_nfRadiance = {};
		_nfRaw = {};
		_nfHistory[0] = {};
		_nfHistory[1] = {};
		_nfWidth = 0;
		_nfHeight = 0;
		_nfHistoryValid = false;
		_resourcesReady.store(false, std::memory_order_release);
		_gridInitialized.store(false, std::memory_order_release);
		_voxelDensityReady.store(false, std::memory_order_release);
		_probesInitialized.store(false, std::memory_order_release);
		_nfReady.store(false, std::memory_order_release);
		_terrainHasData = false;
		_sunShadowValid = false;
		if (_activeLastFrame) {
			cs::engine::SetOccluderSceneConsumer(cs::engine::OccluderSceneConsumer::kGlobalIllumination, false);
			_activeLastFrame = false;
		}
		UpdateVramBytes();
	}

	void GlobalIllumination::UpdateVramBytes() noexcept
	{
		std::uint64_t total = 0ull;
		if (_solidBricks.texture) {
			// Fixed Phase 1 (2.39 MiB) + VoxelDensity C0/C1 3-mip (4.56 MiB) + Phase 2 (46.00 MiB) + Phase 3 DDGI (31.10 MiB).
			total += 2ull * 64ull * 32ull * 128ull * 4ull;                                  // solid + foliage bricks
			total += 32ull * 32ull * 128ull + 16ull * 16ull * 64ull + 8ull * 8ull * 32ull;  // occ mips 0..2
			total += static_cast<std::uint64_t>(kTerrainRes) * kTerrainRes * 4ull;
			total += 2ull * (128ull * 128ull * 128ull + 64ull * 64ull * 64ull + 32ull * 32ull * 32ull);  // voxelDensity[0..1]
			total += static_cast<std::uint64_t>(kSunShadowRes) * kSunShadowRes * 4ull;
			total += 2ull * kSurfGridDim * kSurfGridDim * (kSurfGridDim * kSurfTotalSlices) * 4ull;           // surfaceAlbedo + surfaceRadiance
			total += static_cast<std::uint64_t>(kSurfGridDim) * kSurfGridDim * (kSurfGridDim * 2ull) * 4ull;  // surfaceEmissive
			total += static_cast<std::uint64_t>(kProbeAtlasCols * kBounceTileSize) * (kProbeAtlasRows * kBounceTileSize) * 4ull;
			total += static_cast<std::uint64_t>(kProbeAtlasCols * kVisTileSize) * (kProbeAtlasRows * kVisTileSize) * 4ull;
			total += static_cast<std::uint64_t>(kProbeAtlasCols) * kProbeAtlasRows * 8ull;
			total += static_cast<std::uint64_t>(kProbeBatchCount) * kMaxRaysPerProbe * 16ull;
		}
		if (_nfRaw.texture && _nfWidth > 0u && _nfHeight > 0u) {
			// nfDepth(R16F) + nfPrevDepth(R16F) + nfRadiance(R11G11B10F) + nfRaw(RGBA16F) + nfHistory[0..1](RGBA16F) = 32 B/px.
			total += static_cast<std::uint64_t>(_nfWidth) * static_cast<std::uint64_t>(_nfHeight) * 32ull;
		}
		_allocatedVramBytes.store(total, std::memory_order_relaxed);
	}

	void GlobalIllumination::OnEnabledChanged(bool a_enabled) noexcept
	{
		if (a_enabled) {
			_forceRebuild.store(true, std::memory_order_release);
			_nfHistoryValid = false;
		} else {
			_probesInitialized.store(false, std::memory_order_release);
			_nfReady.store(false, std::memory_order_release);
			_nfHistoryValid = false;
			if (auto* ibl = ImageBasedLighting::GetSingleton())
				ibl->SetPureUpperHemisphereSky(false);
			cs::engine::SetOccluderSceneConsumer(cs::engine::OccluderSceneConsumer::kGlobalIllumination, false);
		}
	}

	void GlobalIllumination::CollectStartupShaders(std::vector<util::PrewarmShaderSpec>& a_out) const
	{
		a_out.push_back({ kRelightSurfaceCSPath, { { "FO4CS_SUBSTRATE", "1" } }, "cs_5_0", "CS_RelightSurfaceCache", true });
		a_out.push_back({ kTraceProbesCSPath, { { "CS_TRACE_PROBES", "1" } }, "cs_5_0", "CS_TraceDDGIProbes", true });
		a_out.push_back({ kNearFieldCSPath, { { "FO4CS_SUBSTRATE", "1" }, { "CS_NF_TRACE", "1" } }, "cs_5_0", "CS_NFTrace", true });
		a_out.push_back({ kInjectSurfaceCSPath, { { "FO4CS_SUBSTRATE", "1" } }, "cs_5_0", "CS_InjectSurfaceGBuffer" });
		a_out.push_back({ kTraceProbesCSPath, { { "CS_CLEAR_PROBES", "1" } }, "cs_5_0", "CS_ClearScrolledProbes" });
		a_out.push_back({ kUpdateProbesCSPath, { { "CS_UPDATE_BOUNCE", "1" } }, "cs_5_0", "CS_UpdateDDGIBounce" });
		a_out.push_back({ kUpdateProbesCSPath, { { "CS_UPDATE_VISIBILITY", "1" } }, "cs_5_0", "CS_UpdateDDGIVisibility" });
		a_out.push_back({ kRelocateProbesCSPath, {}, "cs_5_0", "CS_RelocateAndClassifyProbes" });
		a_out.push_back({ kNearFieldCSPath, { { "FO4CS_SUBSTRATE", "1" }, { "CS_NF_PREPARE", "1" } }, "cs_5_0", "CS_NFPrepare" });
		a_out.push_back({ kNearFieldCSPath, { { "FO4CS_SUBSTRATE", "1" }, { "CS_NF_TEMPORAL", "1" } }, "cs_5_0", "CS_NFTemporal" });
		a_out.push_back({ kNearFieldCSPath, { { "FO4CS_SUBSTRATE", "1" }, { "CS_NF_BILATERAL", "1" } }, "cs_5_0", "CS_NFBilateral" });
		a_out.push_back({ kMaintenanceCSPath, { { "CS_CLEAR_REGION", "1" } }, "cs_5_0", "CS_ClearVoxelRegion" });
		a_out.push_back({ kMaintenanceCSPath, { { "CS_INJECT_TERRAIN", "1" } }, "cs_5_0", "CS_InjectTerrainVoxels" });
		a_out.push_back({ kMaintenanceCSPath, { { "CS_BUILD_MIP0", "1" } }, "cs_5_0", "CS_BuildOccupancyMip0" });
		a_out.push_back({ kMaintenanceCSPath, { { "CS_BUILD_MIP1", "1" } }, "cs_5_0", "CS_BuildOccupancyMip1" });
		a_out.push_back({ kMaintenanceCSPath, { { "CS_BUILD_MIP2", "1" } }, "cs_5_0", "CS_BuildOccupancyMip2" });
		a_out.push_back({ kMaintenanceCSPath, { { "CS_BUILD_DENSITY_MIPS", "1" } }, "cs_5_0", "CS_BuildDensityMips" });
	}

	bool GlobalIllumination::CompileShaders(std::string* a_error)
	{
		auto clearCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kMaintenanceCSPath, { { "CS_CLEAR_REGION", "1" } }, "CS_ClearVoxelRegion");
		auto injectCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kMaintenanceCSPath, { { "CS_INJECT_TERRAIN", "1" } }, "CS_InjectTerrainVoxels");
		auto mip0CS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kMaintenanceCSPath, { { "CS_BUILD_MIP0", "1" } }, "CS_BuildOccupancyMip0");
		auto mip1CS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kMaintenanceCSPath, { { "CS_BUILD_MIP1", "1" } }, "CS_BuildOccupancyMip1");
		auto mip2CS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kMaintenanceCSPath, { { "CS_BUILD_MIP2", "1" } }, "CS_BuildOccupancyMip2");
		auto densityMipsCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kMaintenanceCSPath, { { "CS_BUILD_DENSITY_MIPS", "1" } }, "CS_BuildDensityMips");
		auto injectSurfaceCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kInjectSurfaceCSPath, { { "FO4CS_SUBSTRATE", "1" } }, "CS_InjectSurfaceGBuffer");
		auto relightSurfaceCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kRelightSurfaceCSPath, { { "FO4CS_SUBSTRATE", "1" } }, "CS_RelightSurfaceCache");
		auto clearProbesCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kTraceProbesCSPath, { { "CS_CLEAR_PROBES", "1" } }, "CS_ClearScrolledProbes");
		auto traceProbesCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kTraceProbesCSPath, { { "CS_TRACE_PROBES", "1" } }, "CS_TraceDDGIProbes");
		auto updateBounceCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kUpdateProbesCSPath, { { "CS_UPDATE_BOUNCE", "1" } }, "CS_UpdateDDGIBounce");
		auto updateVisCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kUpdateProbesCSPath, { { "CS_UPDATE_VISIBILITY", "1" } }, "CS_UpdateDDGIVisibility");
		auto relocateProbesCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kRelocateProbesCSPath, {}, "CS_RelocateAndClassifyProbes");
		auto nfPrepareCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kNearFieldCSPath, { { "FO4CS_SUBSTRATE", "1" }, { "CS_NF_PREPARE", "1" } }, "CS_NFPrepare");
		auto nfTraceCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kNearFieldCSPath, { { "FO4CS_SUBSTRATE", "1" }, { "CS_NF_TRACE", "1" } }, "CS_NFTrace");
		auto nfTemporalCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kNearFieldCSPath, { { "FO4CS_SUBSTRATE", "1" }, { "CS_NF_TEMPORAL", "1" } }, "CS_NFTemporal");
		auto nfBilateralCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kNearFieldCSPath, { { "FO4CS_SUBSTRATE", "1" }, { "CS_NF_BILATERAL", "1" } }, "CS_NFBilateral");

		if (!clearCS || !injectCS || !mip0CS || !mip1CS || !mip2CS || !densityMipsCS || !injectSurfaceCS || !relightSurfaceCS ||
			!clearProbesCS || !traceProbesCS || !updateBounceCS || !updateVisCS || !relocateProbesCS ||
			!nfPrepareCS || !nfTraceCS || !nfTemporalCS || !nfBilateralCS) {
			if (a_error)
				*a_error = "GlobalIllumination shader compilation failed";
			L->error("GlobalIllumination shader compile failed (clear={}, inject={}, mips={}/{}/{}/dens={}, surf={}/{}, ddgi={}/{}/{}/{}/{}, nf={}/{}/{}/{}).",
				static_cast<bool>(clearCS), static_cast<bool>(injectCS), static_cast<bool>(mip0CS),
				static_cast<bool>(mip1CS), static_cast<bool>(mip2CS), static_cast<bool>(densityMipsCS), static_cast<bool>(injectSurfaceCS),
				static_cast<bool>(relightSurfaceCS), static_cast<bool>(clearProbesCS), static_cast<bool>(traceProbesCS),
				static_cast<bool>(updateBounceCS), static_cast<bool>(updateVisCS), static_cast<bool>(relocateProbesCS),
				static_cast<bool>(nfPrepareCS), static_cast<bool>(nfTraceCS), static_cast<bool>(nfTemporalCS),
				static_cast<bool>(nfBilateralCS));
			return false;
		}
		cs::render::annotation::SetName(clearCS.get(), "GlobalIllumination/ClearRegion.CS");
		cs::render::annotation::SetName(injectCS.get(), "GlobalIllumination/InjectTerrain.CS");
		cs::render::annotation::SetName(mip0CS.get(), "GlobalIllumination/OccMip0.CS");
		cs::render::annotation::SetName(mip1CS.get(), "GlobalIllumination/OccMip1.CS");
		cs::render::annotation::SetName(mip2CS.get(), "GlobalIllumination/OccMip2.CS");
		cs::render::annotation::SetName(densityMipsCS.get(), "GlobalIllumination/VoxelDensityMips.CS");
		cs::render::annotation::SetName(injectSurfaceCS.get(), "GlobalIllumination/SurfaceInject.CS");
		cs::render::annotation::SetName(relightSurfaceCS.get(), "GlobalIllumination/SurfaceRelight.CS");
		cs::render::annotation::SetName(clearProbesCS.get(), "GlobalIllumination/DDGIClearProbes.CS");
		cs::render::annotation::SetName(traceProbesCS.get(), "GlobalIllumination/DDGITrace.CS");
		cs::render::annotation::SetName(updateBounceCS.get(), "GlobalIllumination/DDGIUpdateBounce.CS");
		cs::render::annotation::SetName(updateVisCS.get(), "GlobalIllumination/DDGIUpdateVisibility.CS");
		cs::render::annotation::SetName(relocateProbesCS.get(), "GlobalIllumination/DDGIRelocate.CS");
		cs::render::annotation::SetName(nfPrepareCS.get(), "GlobalIllumination/NearFieldPrepare.CS");
		cs::render::annotation::SetName(nfTraceCS.get(), "GlobalIllumination/NearFieldTrace.CS");
		cs::render::annotation::SetName(nfTemporalCS.get(), "GlobalIllumination/NearFieldTemporal.CS");
		cs::render::annotation::SetName(nfBilateralCS.get(), "GlobalIllumination/NearFieldBilateral.CS");

		_clearCS = std::move(clearCS);
		_injectTerrainCS = std::move(injectCS);
		_mip0CS = std::move(mip0CS);
		_mip1CS = std::move(mip1CS);
		_mip2CS = std::move(mip2CS);
		_densityMipsCS = std::move(densityMipsCS);
		_injectSurfaceCS = std::move(injectSurfaceCS);
		_relightSurfaceCS = std::move(relightSurfaceCS);
		_clearProbesCS = std::move(clearProbesCS);
		_traceProbesCS = std::move(traceProbesCS);
		_updateBounceCS = std::move(updateBounceCS);
		_updateVisCS = std::move(updateVisCS);
		_relocateProbesCS = std::move(relocateProbesCS);
		_nfPrepareCS = std::move(nfPrepareCS);
		_nfTraceCS = std::move(nfTraceCS);
		_nfTemporalCS = std::move(nfTemporalCS);
		_nfBilateralCS = std::move(nfBilateralCS);
		// GIVoxelDebugPS.hlsl is compiled lazily only when a GI debug view is selected (saves ~16 s cold startup).
		_debugPS = nullptr;
		_debugPSFailed = false;
		_shadersReady.store(true, std::memory_order_release);
		return true;
	}

	bool GlobalIllumination::ReloadShaders(std::string& a_error)
	{
		if (!CompileShaders(&a_error))
			return false;
		if (!cs::engine::ReloadOccluderVoxelShaders(&a_error))
			return false;
		_forceRebuild.store(true, std::memory_order_release);
		return true;
	}

	bool GlobalIllumination::CreateResources(ID3D11Device* a_device)
	{
		try {
			const bool ok =
				CreateTexture3D(a_device, 64u, 32u, 128u, DXGI_FORMAT_R32_UINT, "GlobalIllumination/SolidBricks", _solidBricks.texture, _solidBricks.srv, _solidBricks.uav) &&
				CreateTexture3D(a_device, 64u, 32u, 128u, DXGI_FORMAT_R32_UINT, "GlobalIllumination/FoliageBricks", _foliageBricks.texture, _foliageBricks.srv, _foliageBricks.uav) &&
				CreateTexture3D(a_device, 32u, 32u, 128u, DXGI_FORMAT_R8_UINT, "GlobalIllumination/OccupancyMip0", _occMip0.texture, _occMip0.srv, _occMip0.uav) &&
				CreateTexture3D(a_device, 16u, 16u, 64u, DXGI_FORMAT_R8_UINT, "GlobalIllumination/OccupancyMip1", _occMip1.texture, _occMip1.srv, _occMip1.uav) &&
				CreateTexture3D(a_device, 8u, 8u, 32u, DXGI_FORMAT_R8_UINT, "GlobalIllumination/OccupancyMip2", _occMip2.texture, _occMip2.srv, _occMip2.uav) &&
				CreateTexture3D(a_device, kSurfGridDim, kSurfGridDim, kSurfGridDim * kSurfTotalSlices, DXGI_FORMAT_R8G8B8A8_UNORM, "GlobalIllumination/SurfaceAlbedo", _surfaceAlbedo.texture, _surfaceAlbedo.srv, _surfaceAlbedo.uav) &&
				CreateTexture3D(a_device, kSurfGridDim, kSurfGridDim, kSurfGridDim * kSurfTotalSlices, DXGI_FORMAT_R11G11B10_FLOAT, "GlobalIllumination/SurfaceRadiance", _surfaceRadiance.texture, _surfaceRadiance.srv, _surfaceRadiance.uav) &&
				CreateTexture3D(a_device, kSurfGridDim, kSurfGridDim, kSurfGridDim * 2u, DXGI_FORMAT_R11G11B10_FLOAT, "GlobalIllumination/SurfaceEmissive", _surfaceEmissive.texture, _surfaceEmissive.srv, _surfaceEmissive.uav);
			if (!ok) {
				L->error("GlobalIllumination 3D brickmap / surface cache resource allocation failed.");
				return false;
			}

			D3D11_TEXTURE2D_DESC landDesc{};
			landDesc.Width = kTerrainRes;
			landDesc.Height = kTerrainRes;
			landDesc.MipLevels = 1;
			landDesc.ArraySize = 1;
			landDesc.Format = DXGI_FORMAT_R32_FLOAT;
			landDesc.SampleDesc.Count = 1;
			landDesc.Usage = D3D11_USAGE_DEFAULT;
			landDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			if (FAILED(a_device->CreateTexture2D(&landDesc, nullptr, _terrainHeight.texture.put())) ||
				FAILED(a_device->CreateShaderResourceView(_terrainHeight.texture.get(), nullptr, _terrainHeight.srv.put()))) {
				L->error("GlobalIllumination terrain heightfield texture allocation failed.");
				return false;
			}
			cs::render::annotation::SetName(_terrainHeight.texture.get(), "GlobalIllumination/TerrainHeightMap");

			// 2048x2048 GI Sun Ortho Shadow Map (16.00 MB D32_FLOAT / R32_FLOAT).
			D3D11_TEXTURE2D_DESC shadowDesc{};
			shadowDesc.Width = kSunShadowRes;
			shadowDesc.Height = kSunShadowRes;
			shadowDesc.MipLevels = 1;
			shadowDesc.ArraySize = 1;
			shadowDesc.Format = DXGI_FORMAT_R32_TYPELESS;
			shadowDesc.SampleDesc.Count = 1;
			shadowDesc.Usage = D3D11_USAGE_DEFAULT;
			shadowDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
			D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
			dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
			dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Texture2D.MipLevels = 1;
			if (FAILED(a_device->CreateTexture2D(&shadowDesc, nullptr, _sunShadowMap.texture.put())) ||
				FAILED(a_device->CreateDepthStencilView(_sunShadowMap.texture.get(), &dsvDesc, _sunShadowMap.dsv.put())) ||
				FAILED(a_device->CreateShaderResourceView(_sunShadowMap.texture.get(), &srvDesc, _sunShadowMap.srv.put()))) {
				L->error("GlobalIllumination GI sun ortho shadow map allocation failed.");
				return false;
			}
			cs::render::annotation::SetName(_sunShadowMap.texture.get(), "GlobalIllumination/SunShadowMap");

			D3D11_SAMPLER_DESC cmpDesc{};
			cmpDesc.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
			cmpDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
			cmpDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
			cmpDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			cmpDesc.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
			cmpDesc.MaxLOD = D3D11_FLOAT32_MAX;
			if (FAILED(a_device->CreateSamplerState(&cmpDesc, _shadowCmpSampler.put()))) {
				L->error("GlobalIllumination shadow comparison sampler creation failed.");
				return false;
			}

			// Phase B Interior Light Overhaul: 3-mip toroidal R8_UNORM solid density volumes (C0 0.15 m, C1 0.30 m, 4.56 MB)
			// plus trilinear WRAP sampler for seamless toroidal cone marching.
			D3D11_SAMPLER_DESC wrapDesc{};
			wrapDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			wrapDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
			wrapDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
			wrapDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
			wrapDesc.MaxLOD = D3D11_FLOAT32_MAX;
			if (FAILED(a_device->CreateSamplerState(&wrapDesc, _linearWrapSampler.put()))) {
				L->error("GlobalIllumination linear wrap sampler creation failed.");
				return false;
			}
			for (std::uint32_t c = 0; c < 2u; ++c) {
				D3D11_TEXTURE3D_DESC dd{};
				dd.Width = kGridDim;
				dd.Height = kGridDim;
				dd.Depth = kGridDim;
				dd.MipLevels = 3;
				dd.Format = DXGI_FORMAT_R8_UNORM;
				dd.Usage = D3D11_USAGE_DEFAULT;
				dd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				if (FAILED(a_device->CreateTexture3D(&dd, nullptr, _voxelDensity[c].texture.put()))) {
					L->error("GlobalIllumination VoxelDensity C{} texture creation failed.", c);
					return false;
				}
				D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
				srvd.Format = DXGI_FORMAT_R8_UNORM;
				srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
				srvd.Texture3D.MostDetailedMip = 0;
				srvd.Texture3D.MipLevels = 3;
				if (FAILED(a_device->CreateShaderResourceView(_voxelDensity[c].texture.get(), &srvd, _voxelDensity[c].srv.put()))) {
					L->error("GlobalIllumination VoxelDensity C{} SRV creation failed.", c);
					return false;
				}
				for (std::uint32_t m = 0; m < 3u; ++m) {
					D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
					uavd.Format = DXGI_FORMAT_R8_UNORM;
					uavd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
					uavd.Texture3D.MipSlice = m;
					uavd.Texture3D.FirstWSlice = 0;
					uavd.Texture3D.WSize = kGridDim >> m;
					if (FAILED(a_device->CreateUnorderedAccessView(_voxelDensity[c].texture.get(), &uavd, _voxelDensity[c].mipUavs[m].put()))) {
						L->error("GlobalIllumination VoxelDensity C{} Mip{} UAV creation failed.", c, m);
						return false;
					}
				}
				cs::render::annotation::SetName(_voxelDensity[c].texture.get(), c == 0u ? "GlobalIllumination/VoxelDensityC0" : "GlobalIllumination/VoxelDensityC1");
			}

			// Phase 3 DDGI probe atlases & pluggable ray trace buffer (31.10 MB).
			const bool ddgiOk =
				CreateTexture2DUAV(a_device, kProbeAtlasCols * kBounceTileSize, kProbeAtlasRows * kBounceTileSize,
					DXGI_FORMAT_R11G11B10_FLOAT, "GlobalIllumination/DDGIBounceAtlas",
					_ddgiBounceAtlas.texture, _ddgiBounceAtlas.srv, _ddgiBounceAtlas.uav) &&
				CreateTexture2DUAV(a_device, kProbeAtlasCols * kVisTileSize, kProbeAtlasRows * kVisTileSize,
					DXGI_FORMAT_R16G16_FLOAT, "GlobalIllumination/DDGIVisibilityAtlas",
					_ddgiVisibilityAtlas.texture, _ddgiVisibilityAtlas.srv, _ddgiVisibilityAtlas.uav) &&
				CreateTexture2DUAV(a_device, kProbeAtlasCols, kProbeAtlasRows,
					DXGI_FORMAT_R16G16B16A16_FLOAT, "GlobalIllumination/DDGIProbeState",
					_ddgiProbeState.texture, _ddgiProbeState.srv, _ddgiProbeState.uav);
			if (!ddgiOk) {
				L->error("GlobalIllumination DDGI atlas allocation failed.");
				return false;
			}

			const std::uint32_t totalRaySlots = kProbeBatchCount * kMaxRaysPerProbe;
			D3D11_BUFFER_DESC rayDesc{};
			rayDesc.ByteWidth = totalRaySlots * sizeof(GIRayHitCPU);
			rayDesc.Usage = D3D11_USAGE_DEFAULT;
			rayDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			rayDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			rayDesc.StructureByteStride = sizeof(GIRayHitCPU);
			D3D11_SHADER_RESOURCE_VIEW_DESC raySrvDesc{};
			raySrvDesc.Format = DXGI_FORMAT_UNKNOWN;
			raySrvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			raySrvDesc.Buffer.FirstElement = 0;
			raySrvDesc.Buffer.NumElements = totalRaySlots;
			D3D11_UNORDERED_ACCESS_VIEW_DESC rayUavDesc{};
			rayUavDesc.Format = DXGI_FORMAT_UNKNOWN;
			rayUavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			rayUavDesc.Buffer.FirstElement = 0;
			rayUavDesc.Buffer.NumElements = totalRaySlots;
			if (FAILED(a_device->CreateBuffer(&rayDesc, nullptr, _ddgiRayBuffer.buffer.put())) ||
				FAILED(a_device->CreateShaderResourceView(_ddgiRayBuffer.buffer.get(), &raySrvDesc, _ddgiRayBuffer.srv.put())) ||
				FAILED(a_device->CreateUnorderedAccessView(_ddgiRayBuffer.buffer.get(), &rayUavDesc, _ddgiRayBuffer.uav.put()))) {
				L->error("GlobalIllumination DDGI ray trace buffer allocation failed.");
				return false;
			}
			cs::render::annotation::SetName(_ddgiRayBuffer.buffer.get(), "GlobalIllumination/DDGIRayBuffer");

			_maintenanceCB = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<MaintenanceCB>(false));
			_maintenanceCB->SetName("GlobalIllumination/Maintenance.CB");
			_injectCB = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<SurfaceInjectCB>(false));
			_injectCB->SetName("GlobalIllumination/SurfaceInject.CB");
			_relightCB = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<SurfaceRelightCB>(false));
			_relightCB->SetName("GlobalIllumination/SurfaceRelight.CB");
			_clearProbesCB = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<ClearProbesCB>(false));
			_clearProbesCB->SetName("GlobalIllumination/ClearProbes.CB");
			_traceProbesCB = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<TraceProbesCB>(false));
			_traceProbesCB->SetName("GlobalIllumination/TraceProbes.CB");
			_updateProbesCB = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<UpdateProbesCB>(false));
			_updateProbesCB->SetName("GlobalIllumination/UpdateProbes.CB");
			_relocateProbesCB = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<RelocateProbesCB>(false));
			_relocateProbesCB->SetName("GlobalIllumination/RelocateProbes.CB");
			_nearFieldCB = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<NearFieldCB>(false));
			_nearFieldCB->SetName("GlobalIllumination/NearField.CB");
			_debugCB = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<DebugCB>(false));
			_debugCB->SetName("GlobalIllumination/Debug.CB");

			_fullscreenPass.Create(a_device);
			_resourcesReady.store(true, std::memory_order_release);
			UpdateVramBytes();
			return true;
		} catch (const std::exception& e) {
			L->error("GlobalIllumination CreateResources exception: {}", e.what());
			return false;
		}
	}

	void GlobalIllumination::UpdateTerrainHeightmap(ID3D11DeviceContext* a_context)
	{
		const auto* tes = RE::TES::GetSingleton();
		if (!tes || tes->interiorCell || !tes->worldSpace || !tes->gridCells) {
			_terrainHasData = false;
			_terrainReady.store(0u, std::memory_order_relaxed);
			return;
		}

		const std::int32_t gridX = tes->currentGridX;
		const std::int32_t gridY = tes->currentGridY;
		const std::uint32_t worldId = tes->worldSpace->GetFormID();
		const auto* grid = tes->gridCells;

		std::array<const RE::TESObjectLAND::LoadedLandData*, 25> cellLand{};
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
					if (cell->cellLand && cell->cellLand->loadedData) {
						cellLand[idx] = cell->cellLand->loadedData;
						landMask |= (1u << idx);
					}
				}
			}
		}

		if (landMask == 0u) {
			_terrainHasData = false;
			_terrainReady.store(0u, std::memory_order_relaxed);
			return;
		}

		// Steady-state 0.00 ms/frame exit when grid center, worldspace, and loaded LAND mask are unchanged.
		if (_terrainHasData && gridX == _terrainGridX && gridY == _terrainGridY &&
			worldId == _terrainWorldId && landMask == _terrainLandMask) {
			return;
		}

		static std::vector<float> cpuHeights(static_cast<std::size_t>(kTerrainRes) * kTerrainRes);
		const float invRes = 1.0f / static_cast<float>(kTerrainRes);
		for (std::uint32_t py = 0; py < kTerrainRes; ++py) {
			const float fy = (static_cast<float>(py) + 0.5f) * invRes * 5.0f;
			const int cy = std::clamp(static_cast<int>(std::floor(fy)), 0, 4);
			const float localV = fy - static_cast<float>(cy);
			for (std::uint32_t px = 0; px < kTerrainRes; ++px) {
				const float fx = (static_cast<float>(px) + 0.5f) * invRes * 5.0f;
				const int cx = std::clamp(static_cast<int>(std::floor(fx)), 0, 4);
				const float localU = fx - static_cast<float>(cx);
				const auto* land = cellLand[static_cast<std::size_t>(cx + cy * 5)];
				cpuHeights[static_cast<std::size_t>(py) * kTerrainRes + px] =
					land ? SampleLoadedLandWorldZ(*land, localU, localV) : -1.0e8f;
			}
		}

		a_context->UpdateSubresource(_terrainHeight.texture.get(), 0u, nullptr, cpuHeights.data(), kTerrainRes * sizeof(float), 0u);
		_terrainOriginX = static_cast<float>(gridX - 2) * 4096.0f;
		_terrainOriginY = static_cast<float>(gridY - 2) * 4096.0f;
		_terrainGridX = gridX;
		_terrainGridY = gridY;
		_terrainWorldId = worldId;
		_terrainLandMask = landMask;
		_terrainHasData = true;
		_terrainReady.store(1u, std::memory_order_relaxed);
	}

	bool GlobalIllumination::UpdateSunShadowMap(ID3D11DeviceContext* a_context, const float (&a_camPos)[3], bool a_interior, bool a_hasSunShadows, bool a_forceRefresh)
	{
		if (!_settings.EnableSurfaceCache || !_sunShadowMap.dsv || !a_hasSunShadows) {
			_sunShadowValid = false;
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::SunShadow");
			return false;
		}

		const float targetHalfExtent = a_interior ? kInteriorSunHalfExtentUnits : kOutdoorSunHalfExtentUnits;
		const float targetHalfDepth = a_interior ? kInteriorSunHalfDepthUnits : kOutdoorSunHalfDepthUnits;
		const bool extentChanged = (_sunHalfExtent != targetHalfExtent || _sunHalfDepth != targetHalfDepth);
		_sunHalfExtent = targetHalfExtent;
		_sunHalfDepth = targetHalfDepth;

		// Match SharedData.cpp:150 exactly: DirLightDirection = (-sunX, -sunY, -sunZ) points toward the sun/moon.
		float sunX = 0.0f, sunY = 0.0f, sunZ = -1.0f;
		if (!cs::engine::TryGetSunDirectionWS(sunX, sunY, sunZ)) {
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::SunShadow");
			return false;
		}
		const std::array<float, 3> toSun = Normalize3({ -sunX, -sunY, -sunZ });
		const std::array<float, 3> cam{ a_camPos[0], a_camPos[1], a_camPos[2] };

		const float angleRad = std::clamp(_settings.SunShadowAngleThresholdDeg, 0.1f, 5.0f) * (std::numbers::pi_v<float> / 180.0f);
		const float cosThresh = std::cos(angleRad);
		const float moveThreshUnits = std::clamp(_settings.SunShadowMoveThresholdM, 2.0f, 32.0f) * kUnitsPerMeter;
		const float dx = cam[0] - _sunAnchorPos[0];
		const float dy = cam[1] - _sunAnchorPos[1];
		const float dz = cam[2] - _sunAnchorPos[2];
		const float moveDistSq = dx * dx + dy * dy + dz * dz;

		const bool needsRefresh = a_forceRefresh || extentChanged || !_sunShadowValid ||
		                          Dot3(toSun, _sunLastDir) < cosThresh ||
		                          moveDistSq >= moveThreshUnits * moveThreshUnits;
		if (!needsRefresh) {
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::SunShadow");
			return false;
		}

		const std::array<float, 3> depthAxis{ -toSun[0], -toSun[1], -toSun[2] };
		const std::array<float, 3> upHint = (std::abs(toSun[2]) < 0.99f) ? std::array<float, 3>{ 0.0f, 0.0f, 1.0f } : std::array<float, 3>{ 0.0f, 1.0f, 0.0f };
		const std::array<float, 3> rightAxis = Normalize3(Cross3(upHint, depthAxis));
		const std::array<float, 3> upAxis = Normalize3(Cross3(depthAxis, rightAxis));

		// Snap origin onto the exact 0.20 m shadow texel lattice to eliminate shadow swimming during camera travel.
		const float texelUnits = (2.0f * _sunHalfExtent) / static_cast<float>(kSunShadowRes);
		const float rx = std::floor(Dot3(cam, rightAxis) / texelUnits) * texelUnits;
		const float ry = std::floor(Dot3(cam, upAxis) / texelUnits) * texelUnits;
		const float rz = Dot3(cam, depthAxis);
		const std::array<float, 3> snappedOrigin{
			rightAxis[0] * rx + upAxis[0] * ry + depthAxis[0] * rz,
			rightAxis[1] * rx + upAxis[1] * ry + depthAxis[1] * rz,
			rightAxis[2] * rx + upAxis[2] * ry + depthAxis[2] * rz
		};

		cs::render::annotation::ScopedEvent shadowEvt("GlobalIllumination::SunShadow");
		a_context->ClearDepthStencilView(_sunShadowMap.dsv.get(), D3D11_CLEAR_DEPTH, 1.0f, 0);

		cs::engine::SunShadowDraw draw{};
		for (int i = 0; i < 3; ++i) {
			draw.sunOrigin[i] = snappedOrigin[i];
			draw.sunRight[i] = rightAxis[i];
			draw.sunUp[i] = upAxis[i];
			draw.sunDepth[i] = depthAxis[i];
		}
		draw.halfExtent = _sunHalfExtent;
		draw.halfDepth = _sunHalfDepth;
		draw.resolution = kSunShadowRes;
		draw.includeAlpha = _settings.IncludeFoliage;

		cs::engine::DrawOccluderSceneForGiSun(_sunShadowMap.dsv.get(), draw, _settings.IncludeExtraStatic);
		if (!a_interior) {
			if (auto* se = SceneEngine::GetSingleton()) {
				se->DrawDistantGiSunShadow(
					a_context, _sunShadowMap.dsv.get(), kSunShadowRes,
					snappedOrigin, rightAxis, upAxis, depthAxis, _sunHalfExtent, _sunHalfDepth);
			}
		}

		_sunAnchorPos = snappedOrigin;
		_sunLastDir = toSun;
		_sunRight = rightAxis;
		_sunUp = upAxis;
		_sunDepth = depthAxis;
		_sunShadowValid = true;
		_sunShadowUpdatesTotal.fetch_add(1u, std::memory_order_relaxed);
		return true;
	}

	void GlobalIllumination::InjectSurfaceGBuffer(ID3D11DeviceContext* a_context, bool a_interior)
	{
		if (!_settings.EnableSurfaceCache || !_injectSurfaceCS) {
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::SurfaceInject");
			return;
		}
		auto* depthSrv = cs::render::GetCanonicalSceneDepthSRV();
		auto* albedoSrv = cs::engine::GetRenderTargetSRV(RT::kGBufferAlbedoSpecular);
		auto* normalSrv = cs::engine::GetRenderTargetSRV(RT::kGBufferNormal);
		auto* emissiveSrv = cs::engine::GetRenderTargetSRV(RT::kGBufferEmissive);
		auto* materialSrv = cs::engine::GetRenderTargetSRV(RT::kGBufferAmbient);
		const auto resolution = cs::render::GetRenderResolution();
		if (!depthSrv || !albedoSrv || !normalSrv || !emissiveSrv || !materialSrv || !resolution.render.IsValid()) {
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::SurfaceInject");
			return;
		}

		const auto& voxSizesM = ActiveVoxelSizeMeters(a_interior);
		SurfaceInjectCB cb{};
		for (std::uint32_t c = 0; c < kCascadeCount; ++c) {
			cb.CascadeBrickOrigin[c][0] = _brickOrigin[c][0];
			cb.CascadeBrickOrigin[c][1] = _brickOrigin[c][1];
			cb.CascadeBrickOrigin[c][2] = _brickOrigin[c][2];
			cb.CascadeBrickOrigin[c][3] = 0;
			cb.CascadeVoxelSize[c] = voxSizesM[c] * kUnitsPerMeter;
		}
		// 16-frame coprime jitter covering every pixel of each 4x4 tile.
		const std::uint32_t jitterIdx = _surfaceFrameIndex & 15u;
		cb.RenderDimsAndJitter[0] = resolution.render.width;
		cb.RenderDimsAndJitter[1] = resolution.render.height;
		cb.RenderDimsAndJitter[2] = (jitterIdx * 5u) & 3u;
		cb.RenderDimsAndJitter[3] = (jitterIdx * 3u) & 3u;
		_injectCB->Update(cb);

		cs::render::annotation::ScopedEvent evt("GlobalIllumination::SurfaceInject");
		cs::engine::ComputeOMScope scope(a_context, 6, 1, 2, 0);
		cs::render::BindSharedData(a_context, cs::engine::ShaderStage::kCompute);
		ID3D11Buffer* cbBuf = _injectCB->CB();
		ID3D11ShaderResourceView* srvs[6]{ depthSrv, albedoSrv, normalSrv, emissiveSrv, _occMip0.srv.get(), materialSrv };
		ID3D11UnorderedAccessView* uavs[2]{ _surfaceAlbedo.uav.get(), _surfaceEmissive.uav.get() };
		a_context->CSSetShader(_injectSurfaceCS.get(), nullptr, 0);
		a_context->CSSetConstantBuffers(0, 1, &cbBuf);
		a_context->CSSetShaderResources(0, 6, srvs);
		a_context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
		const std::uint32_t qW = DivUp(resolution.render.width, 4u);
		const std::uint32_t qH = DivUp(resolution.render.height, 4u);
		a_context->Dispatch(DivUp(qW, 8u), DivUp(qH, 8u), 1u);

		ID3D11UnorderedAccessView* nullUavs[2]{};
		ID3D11ShaderResourceView* nullSrvs[6]{};
		a_context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
		a_context->CSSetShaderResources(0, 6, nullSrvs);
	}

	void GlobalIllumination::RelightSurfaceCache(ID3D11DeviceContext* a_context, bool a_interior, bool a_hasSunShadows, bool a_relightAll)
	{
		if (!_settings.EnableSurfaceCache || !_relightSurfaceCS) {
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::SurfaceRelight");
			return;
		}

		// Read-only SRVs from sibling features; every one degrades cleanly to nullptr when disabled.
		ID3D11ShaderResourceView* cloudSrv = !a_interior ? Atmosphere::GetSingleton()->GetCloudShadowsSRV() : nullptr;
		ID3D11ShaderResourceView* skylightSrv = !a_interior ? Skylighting::GetSingleton()->GetBindableProbeArraySRV() : nullptr;
		ID3D11ShaderResourceView* skyIblSrv = !a_interior ? ImageBasedLighting::GetSingleton()->GetSkyIBLSRV() : nullptr;

		std::uint32_t flags = 0u;
		if (a_hasSunShadows && _sunShadowValid && _sunShadowMap.srv)
			flags |= 1u;
		if (cloudSrv)
			flags |= 2u;
		if (skylightSrv)
			flags |= 4u;
		if (skyIblSrv)
			flags |= 8u;
		const bool useMultiBounce = _settings.EnableDDGI && _probesInitialized.load(std::memory_order_relaxed) &&
		                            _settings.MultiBounceStrength > 1e-4f && _ddgiBounceAtlas.srv &&
		                            _ddgiVisibilityAtlas.srv && _ddgiProbeState.srv;
		if (useMultiBounce)
			flags |= 16u;
		if (!a_interior && _settings.PurePhysicalSkyAmbient && _settings.EnableDDGI)
			flags |= 32u;

		ID3D11ShaderResourceView* llfWorld[2]{};
		ID3D11ShaderResourceView* llfShadows[2]{};
		std::uint32_t localLightCount = 0u;
		bool hasLocalShadows = false;
		if (_settings.EnableLocalLightGI) {
			if (auto* llf = LightLimitFix::GetSingleton(); llf && llf->GetWorldLightViews(llfWorld, llfShadows, localLightCount)) {
				localLightCount = std::min(localLightCount, 512u);
				if (localLightCount > 0u && llfWorld[0] && llfWorld[1]) {
					flags |= 64u;
					if (llfShadows[0] && llfShadows[1]) {
						hasLocalShadows = true;
						flags |= 512u;
					}
				} else {
					localLightCount = 0u;
				}
			}
		}
		if (a_interior)
			flags |= 128u;
		if (a_interior && a_hasSunShadows)
			flags |= 256u;
		if (a_interior && _settings.InteriorLightOverhaul)
			flags |= 1024u;

		const auto& voxSizesM = ActiveVoxelSizeMeters(a_interior);
		const auto& probeSpacingsM = ActiveProbeSpacingMeters(a_interior);

		SurfaceRelightCB cb{};
		for (std::uint32_t c = 0; c < kCascadeCount; ++c) {
			cb.CascadeBrickOrigin[c][0] = _brickOrigin[c][0];
			cb.CascadeBrickOrigin[c][1] = _brickOrigin[c][1];
			cb.CascadeBrickOrigin[c][2] = _brickOrigin[c][2];
			cb.CascadeBrickOrigin[c][3] = 0;
			cb.CascadeVoxelSize[c] = voxSizesM[c] * kUnitsPerMeter;
		}
		for (int i = 0; i < 3; ++i) {
			cb.SunOrigin[i] = _sunAnchorPos[i];
			cb.SunRight[i] = _sunRight[i];
			cb.SunUp[i] = _sunUp[i];
			cb.SunDepth[i] = _sunDepth[i];
		}
		cb.SunOrigin[3] = (2.0f * _sunHalfExtent) / static_cast<float>(kSunShadowRes);
		cb.SunRight[3] = 1.0f / std::max(_sunHalfExtent, 1.0f);
		cb.SunUp[3] = 1.0f / std::max(_sunHalfDepth * 2.0f, 1.0f);
		cb.SunDepth[3] = 1.0f / static_cast<float>(kSunShadowRes);
		cb.CascadeAndFlags[1] = flags;
		cb.CascadeAndFlags[2] = localLightCount;
		cb.CascadeAndFlags[3] = 0u;
		// Pass the previous frame's probe origins matching the current DDGI atlas contents before scrolling.
		for (std::uint32_t c = 0; c < kProbeCascadeCount; ++c) {
			cb.PrevProbeOrigin[c][0] = _probeOrigin[c][0];
			cb.PrevProbeOrigin[c][1] = _probeOrigin[c][1];
			cb.PrevProbeOrigin[c][2] = _probeOrigin[c][2];
			cb.PrevProbeOrigin[c][3] = 0;
		}
		cb.PrevProbeSpacingsAndMultiBounce[0] = probeSpacingsM[0] * kUnitsPerMeter;
		cb.PrevProbeSpacingsAndMultiBounce[1] = probeSpacingsM[1] * kUnitsPerMeter;
		cb.PrevProbeSpacingsAndMultiBounce[2] = probeSpacingsM[2] * kUnitsPerMeter;
		cb.PrevProbeSpacingsAndMultiBounce[3] = std::clamp(_settings.MultiBounceStrength, 0.0f, 1.0f);
		cb.PrevProbeParams[0] = std::clamp(_settings.NormalBias, 0.02f, 0.40f);
		cb.PrevProbeParams[1] = std::clamp(_settings.ViewBias, 0.05f, 0.60f);
		cb.PrevProbeParams[2] = kIrradianceGamma;
		cb.PrevProbeParams[3] = 1.0f;

		cs::render::annotation::ScopedEvent evt("GlobalIllumination::SurfaceRelight");
		cs::engine::ComputeOMScope scope(a_context, 15, 1, 1, 2);
		cs::render::BindSharedData(a_context, cs::engine::ShaderStage::kCompute);

		ID3D11ShaderResourceView* srvs[15]{
			_solidBricks.srv.get(),
			_foliageBricks.srv.get(),
			_occMip0.srv.get(),
			_occMip1.srv.get(),
			_surfaceAlbedo.srv.get(),
			_surfaceEmissive.srv.get(),
			(a_hasSunShadows && _sunShadowValid) ? _sunShadowMap.srv.get() : nullptr,
			cloudSrv,
			skylightSrv,
			skyIblSrv,
			useMultiBounce ? _ddgiBounceAtlas.srv.get() : nullptr,
			useMultiBounce ? _ddgiVisibilityAtlas.srv.get() : nullptr,
			useMultiBounce ? _ddgiProbeState.srv.get() : nullptr,
			(localLightCount > 0u) ? llfWorld[0] : nullptr,
			(localLightCount > 0u) ? llfWorld[1] : nullptr
		};
		ID3D11SamplerState* samplers[2]{ _shadowCmpSampler.get(), cs::render::GetLinearClampSampler() };
		ID3D11UnorderedAccessView* outRad = _surfaceRadiance.uav.get();

		a_context->CSSetShader(_relightSurfaceCS.get(), nullptr, 0);
		a_context->CSSetShaderResources(0, 15, srvs);
		if (hasLocalShadows)
			a_context->CSSetShaderResources(cs::render::kLlfLocalShadowSlot.first, 2, llfShadows);
		a_context->CSSetSamplers(0, 2, samplers);
		a_context->CSSetUnorderedAccessViews(0, 1, &outRad, nullptr);

		auto dispatchCascade = [&](std::uint32_t a_cascade) {
			cb.CascadeAndFlags[0] = a_cascade;
			_relightCB->Update(cb);
			ID3D11Buffer* cbBuf = _relightCB->CB();
			a_context->CSSetConstantBuffers(0, 1, &cbBuf);
			// 16x16x16 groups of 4x4x4 = 64^3 surface cells (each group maps to 2x2x2 bricks -> OccupancyMip1 early-out).
			a_context->Dispatch(16u, 16u, 16u);
		};

		if (a_relightAll) {
			for (std::uint32_t c = 0; c < kCascadeCount; ++c)
				dispatchCascade(c);
		} else {
			// Always refresh L0 (near 51.2 m outdoor / 19.2 m interior) + round-robin 1 far cascade (L1 -> L2 -> L3) per frame.
			dispatchCascade(0u);
			dispatchCascade(_relightFarCursor);
			_relightFarCursor = (_relightFarCursor >= 3u) ? 1u : (_relightFarCursor + 1u);
		}

		ID3D11UnorderedAccessView* nullUav = nullptr;
		ID3D11ShaderResourceView* nullSrvs[15]{};
		a_context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
		a_context->CSSetShaderResources(0, 15, nullSrvs);
		if (hasLocalShadows) {
			ID3D11ShaderResourceView* noShadows[2]{};
			a_context->CSSetShaderResources(cs::render::kLlfLocalShadowSlot.first, 2, noShadows);
		}
	}

	void GlobalIllumination::ClearProbeBox(
		ID3D11DeviceContext* a_context,
		std::uint32_t a_cascade,
		std::int32_t a_x0, std::int32_t a_x1,
		std::int32_t a_y0, std::int32_t a_y1,
		std::int32_t a_z0, std::int32_t a_z1)
	{
		if (a_x0 >= a_x1 || a_y0 >= a_y1 || a_z0 >= a_z1 || !_clearProbesCS)
			return;
		const std::uint32_t dx = static_cast<std::uint32_t>(a_x1 - a_x0);
		const std::uint32_t dy = static_cast<std::uint32_t>(a_y1 - a_y0);
		const std::uint32_t dz = static_cast<std::uint32_t>(a_z1 - a_z0);
		ClearProbesCB cb{};
		cb.MinProbeAndCascade[0] = a_x0;
		cb.MinProbeAndCascade[1] = a_y0;
		cb.MinProbeAndCascade[2] = a_z0;
		cb.MinProbeAndCascade[3] = static_cast<std::int32_t>(a_cascade);
		cb.ProbeDimsAndFlags[0] = dx;
		cb.ProbeDimsAndFlags[1] = dy;
		cb.ProbeDimsAndFlags[2] = dz;
		cb.ProbeDimsAndFlags[3] = 0u;
		_clearProbesCB->Update(cb);

		cs::engine::ComputeOMScope scope(a_context, 0, 1, 3, 0);
		ID3D11Buffer* cbBuf = _clearProbesCB->CB();
		ID3D11UnorderedAccessView* uavs[3]{
			_ddgiBounceAtlas.uav.get(),
			_ddgiVisibilityAtlas.uav.get(),
			_ddgiProbeState.uav.get()
		};
		a_context->CSSetShader(_clearProbesCS.get(), nullptr, 0);
		a_context->CSSetConstantBuffers(0, 1, &cbBuf);
		a_context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
		a_context->Dispatch(DivUp(dx, 4u), DivUp(dy, 4u), DivUp(dz, 2u));
		ID3D11UnorderedAccessView* nullUavs[3]{};
		a_context->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
	}

	void GlobalIllumination::UpdateDDGIProbes(
		ID3D11DeviceContext* a_context,
		const float (&a_camPos)[3],
		bool a_interior,
		bool a_forceReset,
		bool a_geometryChanged)
	{
		if (!_settings.EnableSurfaceCache || !_settings.EnableDDGI ||
			!_traceProbesCS || !_updateBounceCS || !_updateVisCS || !_relocateProbesCS) {
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::DDGITrace");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::DDGIUpdate");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::DDGIRelocate");
			return;
		}

		const auto& voxSizesM = ActiveVoxelSizeMeters(a_interior);
		const auto& probeSpacingsM = ActiveProbeSpacingMeters(a_interior);
		const float maxRayCapUnits = (a_interior ? 120.0f : 240.0f) * kUnitsPerMeter;

		const bool coldStart = a_forceReset || !_probesInitialized.load(std::memory_order_relaxed);
		bool outerCascadeScrolled = false;
		if (coldStart) {
			for (std::uint32_t c = 0; c < kProbeCascadeCount; ++c) {
				_probeOrigin[c] = ComputeDesiredProbeOrigin(a_camPos, c, a_interior);
				ClearProbeBox(a_context, c,
					_probeOrigin[c][0], _probeOrigin[c][0] + static_cast<std::int32_t>(kProbeDimX),
					_probeOrigin[c][1], _probeOrigin[c][1] + static_cast<std::int32_t>(kProbeDimY),
					_probeOrigin[c][2], _probeOrigin[c][2] + static_cast<std::int32_t>(kProbeDimZ));
			}
		} else {
			for (std::uint32_t c = 0; c < kProbeCascadeCount; ++c) {
				const auto newOrigin = ComputeDesiredProbeOrigin(a_camPos, c, a_interior);
				if (newOrigin == _probeOrigin[c])
					continue;
				if (c == kProbeCascadeCount - 1u)
					outerCascadeScrolled = true;
				const auto oldOrigin = _probeOrigin[c];
				_probeOrigin[c] = newOrigin;

				const std::int32_t dx = newOrigin[0] - oldOrigin[0];
				const std::int32_t dy = newOrigin[1] - oldOrigin[1];
				const std::int32_t dz = newOrigin[2] - oldOrigin[2];
				const std::int32_t nx0 = newOrigin[0], nx1 = nx0 + static_cast<std::int32_t>(kProbeDimX);
				const std::int32_t ny0 = newOrigin[1], ny1 = ny0 + static_cast<std::int32_t>(kProbeDimY);
				const std::int32_t nz0 = newOrigin[2], nz1 = nz0 + static_cast<std::int32_t>(kProbeDimZ);

				if (std::abs(dx) >= static_cast<std::int32_t>(kProbeDimX) ||
					std::abs(dy) >= static_cast<std::int32_t>(kProbeDimY) ||
					std::abs(dz) >= static_cast<std::int32_t>(kProbeDimZ)) {
					ClearProbeBox(a_context, c, nx0, nx1, ny0, ny1, nz0, nz1);
				} else {
					if (dx > 0)
						ClearProbeBox(a_context, c, nx1 - dx, nx1, ny0, ny1, nz0, nz1);
					else if (dx < 0)
						ClearProbeBox(a_context, c, nx0, nx0 - dx, ny0, ny1, nz0, nz1);
					if (dy > 0)
						ClearProbeBox(a_context, c, nx0, nx1, ny1 - dy, ny1, nz0, nz1);
					else if (dy < 0)
						ClearProbeBox(a_context, c, nx0, nx1, ny0, ny0 - dy, nz0, nz1);
					if (dz > 0)
						ClearProbeBox(a_context, c, nx0, nx1, ny0, ny1, nz1 - dz, nz1);
					else if (dz < 0)
						ClearProbeBox(a_context, c, nx0, nx1, ny0, ny1, nz0, nz0 - dz);
				}
			}
		}

		// Quantize rays per probe to multiples of 32 within [32..128] (default 64).
		const std::uint32_t raysPerProbe = std::clamp(
			static_cast<std::uint32_t>(((_settings.RaysPerProbe + 16) / 32) * 32),
			32u,
			kMaxRaysPerProbe);
		const std::uint32_t traceFlags =
			(_settings.IncludeFoliage ? 1u : 0u) |
			((coldStart || a_geometryChanged) ? 2u : 0u);
		// Run all 4 batch slices on cold start OR when outermost Cascade 2 scrolls (once every 18 m of travel)
		// so newly scrolled far-field slabs initialize in 1 frame with zero 3-frame uninitialized holes.
		const bool runAllSlices = coldStart || outerCascadeScrolled;
		const std::uint32_t slicesToRun = runAllSlices ? kProbeBatchStride : 1u;

		for (std::uint32_t s = 0u; s < slicesToRun; ++s) {
			const std::uint32_t frameIdx = _ddgiFrameIndex++;
			const std::uint32_t sliceIndex = runAllSlices ? s : (frameIdx & (kProbeBatchStride - 1u));

			float rot0[4]{}, rot1[4]{}, rot2[4]{};
			BuildRayRotationMatrix(frameIdx, rot0, rot1, rot2);

			// 1) Pluggable Ray-Trace Pass (Hierarchical 3D DDA -> RayTraceBuffer).
			{
				TraceProbesCB tcb{};
				for (std::uint32_t c = 0; c < kCascadeCount; ++c) {
					tcb.CascadeBrickOrigin[c][0] = _brickOrigin[c][0];
					tcb.CascadeBrickOrigin[c][1] = _brickOrigin[c][1];
					tcb.CascadeBrickOrigin[c][2] = _brickOrigin[c][2];
					tcb.CascadeBrickOrigin[c][3] = 0;
					tcb.CascadeVoxelSize[c] = voxSizesM[c] * kUnitsPerMeter;
				}
				for (std::uint32_t c = 0; c < kProbeCascadeCount; ++c) {
					tcb.ProbeOrigin[c][0] = _probeOrigin[c][0];
					tcb.ProbeOrigin[c][1] = _probeOrigin[c][1];
					tcb.ProbeOrigin[c][2] = _probeOrigin[c][2];
					tcb.ProbeOrigin[c][3] = 0;
					tcb.ProbeSpacings[c] = probeSpacingsM[c] * kUnitsPerMeter;
				}
				tcb.ProbeSpacings[3] = maxRayCapUnits;
				for (int i = 0; i < 4; ++i) {
					tcb.RayRotRow0[i] = rot0[i];
					tcb.RayRotRow1[i] = rot1[i];
					tcb.RayRotRow2[i] = rot2[i];
				}
				tcb.TraceParams[0] = raysPerProbe;
				tcb.TraceParams[1] = sliceIndex;
				tcb.TraceParams[2] = frameIdx;
				tcb.TraceParams[3] = traceFlags;
				_traceProbesCB->Update(tcb);

				cs::render::annotation::ScopedEvent evt("GlobalIllumination::DDGITrace");
				cs::engine::ComputeOMScope scope(a_context, 7, 1, 1, 0);
				ID3D11Buffer* cbBuf = _traceProbesCB->CB();
				ID3D11ShaderResourceView* srvs[7]{
					_solidBricks.srv.get(),
					_foliageBricks.srv.get(),
					_occMip0.srv.get(),
					_occMip1.srv.get(),
					_occMip2.srv.get(),
					_surfaceRadiance.srv.get(),
					_ddgiProbeState.srv.get()
				};
				ID3D11UnorderedAccessView* uav = _ddgiRayBuffer.uav.get();
				a_context->CSSetShader(_traceProbesCS.get(), nullptr, 0);
				a_context->CSSetConstantBuffers(0, 1, &cbBuf);
				a_context->CSSetShaderResources(0, 7, srvs);
				a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
				a_context->Dispatch(kProbeBatchCount, DivUp(raysPerProbe, 64u), 1u);
				ID3D11UnorderedAccessView* nullUav = nullptr;
				ID3D11ShaderResourceView* nullSrvs[7]{};
				a_context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
				a_context->CSSetShaderResources(0, 7, nullSrvs);
			}

			// 2) Octahedral Bounce Irradiance & Chebyshev Visibility Atlas Convolution.
			{
				UpdateProbesCB ucb{};
				for (std::uint32_t c = 0; c < kProbeCascadeCount; ++c) {
					ucb.ProbeOrigin[c][0] = _probeOrigin[c][0];
					ucb.ProbeOrigin[c][1] = _probeOrigin[c][1];
					ucb.ProbeOrigin[c][2] = _probeOrigin[c][2];
					ucb.ProbeOrigin[c][3] = 0;
					ucb.ProbeSpacings[c] = probeSpacingsM[c] * kUnitsPerMeter;
				}
				ucb.ProbeSpacings[3] = kIrradianceGamma;
				for (int i = 0; i < 4; ++i) {
					ucb.RayRotRow0[i] = rot0[i];
					ucb.RayRotRow1[i] = rot1[i];
					ucb.RayRotRow2[i] = rot2[i];
				}
				ucb.BlendParams[0] = std::clamp(_settings.Hysteresis, 0.80f, 0.99f);
				ucb.BlendParams[1] = 25.0f;  // Majercik 2019 §4.2 visibility lobe sharpness for 64 rays
				ucb.BlendParams[2] = 0.18f;  // Majercik 2019 §4.3 adaptive hysteresis threshold (crisp local-light & time response)
				ucb.BlendParams[3] = 0.0f;
				ucb.UpdateParams[0] = raysPerProbe;
				ucb.UpdateParams[1] = sliceIndex;
				ucb.UpdateParams[2] = frameIdx;
				ucb.UpdateParams[3] = traceFlags;
				_updateProbesCB->Update(ucb);

				cs::render::annotation::ScopedEvent evt("GlobalIllumination::DDGIUpdate");
				cs::engine::ComputeOMScope scope(a_context, 2, 1, 1, 0);
				ID3D11Buffer* cbBuf = _updateProbesCB->CB();
				ID3D11ShaderResourceView* srvs[2]{ _ddgiRayBuffer.srv.get(), _ddgiProbeState.srv.get() };
				ID3D11UnorderedAccessView* bounceUav = _ddgiBounceAtlas.uav.get();
				ID3D11UnorderedAccessView* visUav = _ddgiVisibilityAtlas.uav.get();
				ID3D11UnorderedAccessView* nullUav = nullptr;

				a_context->CSSetConstantBuffers(0, 1, &cbBuf);
				a_context->CSSetShaderResources(0, 2, srvs);

				a_context->CSSetShader(_updateBounceCS.get(), nullptr, 0);
				a_context->CSSetUnorderedAccessViews(0, 1, &bounceUav, nullptr);
				a_context->Dispatch(kProbeBatchCount, 1u, 1u);

				a_context->CSSetShader(_updateVisCS.get(), nullptr, 0);
				a_context->CSSetUnorderedAccessViews(0, 1, &visUav, nullptr);
				a_context->Dispatch(kProbeBatchCount, 1u, 1u);

				ID3D11ShaderResourceView* nullSrvs[2]{};
				a_context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
				a_context->CSSetShaderResources(0, 2, nullSrvs);
			}

			// 3) Majercik 2021 Probe Relocation & Active/Inactive Classification.
			{
				RelocateProbesCB rcb{};
				for (std::uint32_t c = 0; c < kCascadeCount; ++c) {
					rcb.CascadeBrickOrigin[c][0] = _brickOrigin[c][0];
					rcb.CascadeBrickOrigin[c][1] = _brickOrigin[c][1];
					rcb.CascadeBrickOrigin[c][2] = _brickOrigin[c][2];
					rcb.CascadeBrickOrigin[c][3] = 0;
					rcb.CascadeVoxelSize[c] = voxSizesM[c] * kUnitsPerMeter;
				}
				for (std::uint32_t c = 0; c < kProbeCascadeCount; ++c) {
					rcb.ProbeOrigin[c][0] = _probeOrigin[c][0];
					rcb.ProbeOrigin[c][1] = _probeOrigin[c][1];
					rcb.ProbeOrigin[c][2] = _probeOrigin[c][2];
					rcb.ProbeOrigin[c][3] = 0;
					rcb.ProbeSpacings[c] = probeSpacingsM[c] * kUnitsPerMeter;
				}
				rcb.ProbeSpacings[3] = maxRayCapUnits;
				for (int i = 0; i < 4; ++i) {
					rcb.RayRotRow0[i] = rot0[i];
					rcb.RayRotRow1[i] = rot1[i];
					rcb.RayRotRow2[i] = rot2[i];
				}
				rcb.RelocateParams[0] = raysPerProbe;
				rcb.RelocateParams[1] = sliceIndex;
				rcb.RelocateParams[2] = frameIdx;
				rcb.RelocateParams[3] = traceFlags;
				_relocateProbesCB->Update(rcb);

				cs::render::annotation::ScopedEvent evt("GlobalIllumination::DDGIRelocate");
				cs::engine::ComputeOMScope scope(a_context, 3, 1, 1, 0);
				ID3D11Buffer* cbBuf = _relocateProbesCB->CB();
				ID3D11ShaderResourceView* srvs[3]{
					_ddgiRayBuffer.srv.get(),
					_solidBricks.srv.get(),
					_occMip0.srv.get()
				};
				ID3D11UnorderedAccessView* uav = _ddgiProbeState.uav.get();
				a_context->CSSetShader(_relocateProbesCS.get(), nullptr, 0);
				a_context->CSSetConstantBuffers(0, 1, &cbBuf);
				a_context->CSSetShaderResources(0, 3, srvs);
				a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
				a_context->Dispatch(DivUp(kProbeBatchCount, 64u), 1u, 1u);
				ID3D11UnorderedAccessView* nullUav = nullptr;
				ID3D11ShaderResourceView* nullSrvs[3]{};
				a_context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
				a_context->CSSetShaderResources(0, 3, nullSrvs);
			}
		}

		_probesInitialized.store(true, std::memory_order_release);
		_ddgiUpdatesTotal.fetch_add(slicesToRun, std::memory_order_relaxed);
	}

	void GlobalIllumination::BindCompositeResources(ID3D11DeviceContext* a_context, bool a_ready)
	{
		if (!a_context)
			return;
		ID3D11ShaderResourceView* giViews[cs::render::kGlobalIlluminationSlot.count]{};
		if (a_ready) {
			giViews[0] = _ddgiBounceAtlas.srv.get();
			giViews[1] = _ddgiVisibilityAtlas.srv.get();
			giViews[2] = _ddgiProbeState.srv.get();
			giViews[3] = (_settings.EnableNearFieldTrace && _nfReady.load(std::memory_order_acquire)) ? _nfRaw.srv.get() : nullptr;
		}
		cs::engine::BindFrameShaderResources(
			a_context,
			cs::engine::ShaderStage::kPixel,
			cs::render::kGlobalIlluminationSlot.first,
			cs::render::kGlobalIlluminationSlot.count,
			giViews);

		if (a_ready) {
			// Ensure G-Buffer SRVs (t78-t81) are bound for DFComposite standalone GI path when SSGI is disabled.
			ID3D11ShaderResourceView* gbufViews[cs::render::kGBufferViewSlot.count]{
				cs::engine::GetRenderTargetSRV(RT::kGBufferAlbedoSpecular),
				cs::engine::GetRenderTargetSRV(RT::kGBufferNormal),
				cs::engine::GetRenderTargetSRV(RT::kGBufferAmbient),
				cs::engine::GetRenderTargetSRV(RT::kGBufferEmissive)
			};
			cs::engine::BindFrameShaderResources(
				a_context,
				cs::engine::ShaderStage::kPixel,
				cs::render::kGBufferViewSlot.first,
				cs::render::kGBufferViewSlot.count,
				gbufViews);
		}
	}

	void GlobalIllumination::QueueFullCascadeRebuild(std::uint32_t a_cascade)
	{
		// Split 32x32x32 bricks into 2x2x2 = 8 octants (16x16x16 bricks = 64^3 voxels each) for spike-free amortization.
		const auto& o = _brickOrigin[a_cascade];
		for (std::int32_t oz = 0; oz < 2; ++oz) {
			for (std::int32_t oy = 0; oy < 2; ++oy) {
				for (std::int32_t ox = 0; ox < 2; ++ox) {
					DirtyBrickRegion r{};
					r.cascade = a_cascade;
					r.minBrick[0] = o[0] + ox * 16;
					r.minBrick[1] = o[1] + oy * 16;
					r.minBrick[2] = o[2] + oz * 16;
					r.maxBrick[0] = r.minBrick[0] + 16;
					r.maxBrick[1] = r.minBrick[1] + 16;
					r.maxBrick[2] = r.minBrick[2] + 16;
					_pendingRegions.push_back(r);
				}
			}
		}
	}

	void GlobalIllumination::QueueScrollSlabs(
		std::uint32_t a_cascade,
		const std::array<std::int32_t, 3>& a_oldOrigin,
		const std::array<std::int32_t, 3>& a_newOrigin)
	{
		const std::int32_t dx = a_newOrigin[0] - a_oldOrigin[0];
		const std::int32_t dy = a_newOrigin[1] - a_oldOrigin[1];
		const std::int32_t dz = a_newOrigin[2] - a_oldOrigin[2];
		if (std::abs(dx) >= static_cast<std::int32_t>(kBrickGridDim) ||
			std::abs(dy) >= static_cast<std::int32_t>(kBrickGridDim) ||
			std::abs(dz) >= static_cast<std::int32_t>(kBrickGridDim)) {
			QueueFullCascadeRebuild(a_cascade);
			return;
		}
		auto pushSlab = [&](std::int32_t a_x0, std::int32_t a_x1, std::int32_t a_y0, std::int32_t a_y1, std::int32_t a_z0, std::int32_t a_z1) {
			if (a_x0 >= a_x1 || a_y0 >= a_y1 || a_z0 >= a_z1)
				return;
			DirtyBrickRegion r{};
			r.cascade = a_cascade;
			r.minBrick[0] = a_x0;
			r.minBrick[1] = a_y0;
			r.minBrick[2] = a_z0;
			r.maxBrick[0] = a_x1;
			r.maxBrick[1] = a_y1;
			r.maxBrick[2] = a_z1;
			_pendingRegions.push_back(r);
		};
		const std::int32_t nx0 = a_newOrigin[0], nx1 = nx0 + static_cast<std::int32_t>(kBrickGridDim);
		const std::int32_t ny0 = a_newOrigin[1], ny1 = ny0 + static_cast<std::int32_t>(kBrickGridDim);
		const std::int32_t nz0 = a_newOrigin[2], nz1 = nz0 + static_cast<std::int32_t>(kBrickGridDim);
		if (dx > 0)
			pushSlab(nx1 - dx, nx1, ny0, ny1, nz0, nz1);
		else if (dx < 0)
			pushSlab(nx0, nx0 - dx, ny0, ny1, nz0, nz1);
		if (dy > 0)
			pushSlab(nx0, nx1, ny1 - dy, ny1, nz0, nz1);
		else if (dy < 0)
			pushSlab(nx0, nx1, ny0, ny0 - dy, nz0, nz1);
		if (dz > 0)
			pushSlab(nx0, nx1, ny0, ny1, nz1 - dz, nz1);
		else if (dz < 0)
			pushSlab(nx0, nx1, ny0, ny1, nz0, nz0 - dz);
	}

	void GlobalIllumination::QueueDirtyBound(const RE::NiBound& a_bound, bool a_interior)
	{
		if (a_bound.fRadius <= 0.0f)
			return;
		const auto& voxSizesM = ActiveVoxelSizeMeters(a_interior);
		for (std::uint32_t c = 0; c < kCascadeCount; ++c) {
			if (_pendingRegions.size() >= kMaxPendingRegions) {
				_forceRebuild.store(true, std::memory_order_release);
				return;
			}
			const float brickUnits = voxSizesM[c] * kUnitsPerMeter * static_cast<float>(kBrickSize);
			const float invBrick = 1.0f / brickUnits;
			const auto& o = _brickOrigin[c];
			const std::int32_t minB[3]{
				std::max(o[0], static_cast<std::int32_t>(std::floor((a_bound.center.x - a_bound.fRadius) * invBrick))),
				std::max(o[1], static_cast<std::int32_t>(std::floor((a_bound.center.y - a_bound.fRadius) * invBrick))),
				std::max(o[2], static_cast<std::int32_t>(std::floor((a_bound.center.z - a_bound.fRadius) * invBrick)))
			};
			const std::int32_t maxB[3]{
				std::min(o[0] + static_cast<std::int32_t>(kBrickGridDim), static_cast<std::int32_t>(std::floor((a_bound.center.x + a_bound.fRadius) * invBrick)) + 1),
				std::min(o[1] + static_cast<std::int32_t>(kBrickGridDim), static_cast<std::int32_t>(std::floor((a_bound.center.y + a_bound.fRadius) * invBrick)) + 1),
				std::min(o[2] + static_cast<std::int32_t>(kBrickGridDim), static_cast<std::int32_t>(std::floor((a_bound.center.z + a_bound.fRadius) * invBrick)) + 1)
			};
			if (minB[0] < maxB[0] && minB[1] < maxB[1] && minB[2] < maxB[2]) {
				DirtyBrickRegion r{};
				r.cascade = c;
				for (int i = 0; i < 3; ++i) {
					r.minBrick[i] = minB[i];
					r.maxBrick[i] = maxB[i];
				}
				_pendingRegions.push_back(r);
			}
		}
	}

	void GlobalIllumination::OnPreDeferredLights()
	{
		if (_externalRtGiOverride.load(std::memory_order_acquire)) {
			// Release D3D11 voxel/DDGI buffers strictly on the render thread (~96 MB reclaimed while RTGI runs).
			if (_resourcesReady.load(std::memory_order_acquire) || _nfReady.load(std::memory_order_acquire)) {
				ReleaseVoxelAndDdgiResources();
			}
			// Hardware RTGI owns t123 GINearField and frees D3D11 voxel/DDGI memory (~96 MB).
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::VoxelUpdate");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::OccupancyMips");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::VoxelDensityMips");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::SunShadow");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::SurfaceInject");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::SurfaceRelight");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::DDGITrace");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::DDGIUpdate");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::DDGIRelocate");
			return;
		}
		if (!_resourcesReady.load(std::memory_order_acquire) && IsEnabled()) {
			if (auto* dev = cs::engine::GetDevice()) {
				(void)CreateResources(dev);
			}
		}
		bool inInterior = false;
		const bool domainActive = ResolveGiDomain(inInterior);
		if (!IsEnabled() || !domainActive || !_resourcesReady.load(std::memory_order_acquire) || !_shadersReady.load(std::memory_order_acquire)) {
			if (_activeLastFrame) {
				cs::engine::SetOccluderSceneConsumer(cs::engine::OccluderSceneConsumer::kGlobalIllumination, false);
				_activeLastFrame = false;
			}
			_interiorActive.store(false, std::memory_order_relaxed);
			_voxelDensityReady.store(false, std::memory_order_release);
			_voxelDensityStale = true;
			_probesInitialized.store(false, std::memory_order_release);
			_nfReady.store(false, std::memory_order_release);
			_nfHistoryValid = false;
			if (auto* ibl = ImageBasedLighting::GetSingleton())
				ibl->SetPureUpperHemisphereSky(false);
			BindCompositeResources(cs::engine::GetImmediateContext(), false);
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::VoxelUpdate");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::OccupancyMips");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::VoxelDensityMips");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::SunShadow");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::SurfaceInject");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::SurfaceRelight");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::DDGITrace");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::DDGIUpdate");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::DDGIRelocate");
			return;
		}

		auto* context = cs::engine::GetImmediateContext();
		const auto cam = cs::engine::GetCapturedWorldCameraRecord(cs::engine::GetFrameCount());
		if (!context || !cam) {
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::VoxelUpdate");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::OccupancyMips");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::SunShadow");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::SurfaceInject");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::SurfaceRelight");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::DDGITrace");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::DDGIUpdate");
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::DDGIRelocate");
			return;
		}

		const auto* tes = RE::TES::GetSingleton();
		const RE::TESFormID curInteriorId = (inInterior && tes && tes->interiorCell) ? tes->interiorCell->GetFormID() : 0u;
		const bool domainChanged = !_activeLastFrame || (inInterior != _lastInteriorMode) || (curInteriorId != _lastInteriorCellId);
		if (domainChanged) {
			cs::engine::RequestOccluderSceneRebuild();
			_sunShadowValid = false;
			_nfHistoryValid = false;
			_lastLightingValid = false;
			_voxelDensityStale = true;
			_voxelDensityReady.store(false, std::memory_order_release);
			_probesInitialized.store(false, std::memory_order_release);
		}
		_lastInteriorMode = inInterior;
		_lastInteriorCellId = curInteriorId;
		_interiorActive.store(inInterior, std::memory_order_relaxed);

		cs::engine::SyncOccluderSceneForConsumer(
			cs::engine::OccluderSceneConsumer::kGlobalIllumination,
			{ .minOccluderRadius = inInterior ? kGiInteriorMinOccluderRadiusUnits : kGiMinOccluderRadiusUnits,
				.belowGridMargin = kGiBelowGridMarginUnits });
		_activeLastFrame = true;
		++_surfaceFrameIndex;

		const bool useTerrain = !inInterior && _settings.InjectTerrainHeight;
		if (useTerrain) {
			UpdateTerrainHeightmap(context);
		} else {
			_terrainHasData = false;
			_terrainReady.store(0u, std::memory_order_relaxed);
		}

		bool sceneFullRebuild = false;
		_scratchDirtyBounds.clear();
		cs::engine::ConsumeOccluderSceneDirty(sceneFullRebuild, _scratchDirtyBounds);

		const std::uint32_t settingsMask =
			(_settings.IncludeFoliage ? 1u : 0u) |
			(_settings.IncludeExtraStatic ? 2u : 0u) |
			(useTerrain ? 4u : 0u) |
			(inInterior ? 8u : 0u);
		const bool settingsChanged = (_lastSettingsMask != 0xFFFFFFFFu && _lastSettingsMask != settingsMask);
		_lastSettingsMask = settingsMask;

		const bool needFullRebuild = _forceRebuild.exchange(false, std::memory_order_acq_rel) || domainChanged || sceneFullRebuild || settingsChanged || !_gridInitialized.load(std::memory_order_relaxed);
		const float camPos[3]{ cam->PosAdjust.x, cam->PosAdjust.y, cam->PosAdjust.z };
		const auto& voxSizesM = ActiveVoxelSizeMeters(inInterior);

		if (needFullRebuild) {
			_pendingRegions.clear();
			for (std::uint32_t c = 0; c < kCascadeCount; ++c) {
				const float brickUnits = voxSizesM[c] * kUnitsPerMeter * static_cast<float>(kBrickSize);
				for (int i = 0; i < 3; ++i)
					_brickOrigin[c][i] = static_cast<std::int32_t>(std::floor(camPos[i] / brickUnits)) - static_cast<std::int32_t>(kBrickGridDim / 2u);
				QueueFullCascadeRebuild(c);
			}
			_gridInitialized.store(true, std::memory_order_release);
		} else {
			for (std::uint32_t c = 0; c < kCascadeCount; ++c) {
				const float brickUnits = voxSizesM[c] * kUnitsPerMeter * static_cast<float>(kBrickSize);
				std::array<std::int32_t, 3> newOrigin{};
				for (int i = 0; i < 3; ++i)
					newOrigin[i] = static_cast<std::int32_t>(std::floor(camPos[i] / brickUnits)) - static_cast<std::int32_t>(kBrickGridDim / 2u);
				if (newOrigin != _brickOrigin[c]) {
					const auto oldOrigin = _brickOrigin[c];
					_brickOrigin[c] = newOrigin;
					QueueScrollSlabs(c, oldOrigin, newOrigin);
				}
			}
			for (const auto& bound : _scratchDirtyBounds)
				QueueDirtyBound(bound, inInterior);
		}

		const std::uint32_t budget = static_cast<std::uint32_t>(std::clamp(_settings.MaxDirtyRegionsPerFrame, 1, 64));
		std::uint32_t processed = 0u;

		if (!_pendingRegions.empty()) {
			cs::render::annotation::ScopedEvent voxelEvt("GlobalIllumination::VoxelUpdate");
			while (!_pendingRegions.empty() && processed < budget) {
				DirtyBrickRegion reg = _pendingRegions.front();
				_pendingRegions.pop_front();

				// Clamp region against current cascade bounds in case camera scrolled while queued.
				const auto& o = _brickOrigin[reg.cascade];
				for (int i = 0; i < 3; ++i) {
					reg.minBrick[i] = std::max(reg.minBrick[i], o[i]);
					reg.maxBrick[i] = std::min(reg.maxBrick[i], o[i] + static_cast<std::int32_t>(kBrickGridDim));
				}
				if (reg.minBrick[0] >= reg.maxBrick[0] || reg.minBrick[1] >= reg.maxBrick[1] || reg.minBrick[2] >= reg.maxBrick[2])
					continue;

				const std::uint32_t bDimX = static_cast<std::uint32_t>(reg.maxBrick[0] - reg.minBrick[0]);
				const std::uint32_t bDimY = static_cast<std::uint32_t>(reg.maxBrick[1] - reg.minBrick[1]);
				const std::uint32_t bDimZ = static_cast<std::uint32_t>(reg.maxBrick[2] - reg.minBrick[2]);
				const float voxelSizeUnits = voxSizesM[reg.cascade] * kUnitsPerMeter;

				MaintenanceCB mcb{};
				mcb.MinBrickAndCascade[0] = reg.minBrick[0];
				mcb.MinBrickAndCascade[1] = reg.minBrick[1];
				mcb.MinBrickAndCascade[2] = reg.minBrick[2];
				mcb.MinBrickAndCascade[3] = static_cast<std::int32_t>(reg.cascade);
				mcb.BrickDimsAndFlags[0] = bDimX;
				mcb.BrickDimsAndFlags[1] = bDimY;
				mcb.BrickDimsAndFlags[2] = bDimZ;
				mcb.BrickDimsAndFlags[3] =
					((useTerrain && _terrainHasData) ? 1u : 0u) |
					(_settings.EnableSurfaceCache ? 2u : 0u);
				mcb.TerrainOriginAndInv[0] = _terrainOriginX;
				mcb.TerrainOriginAndInv[1] = _terrainOriginY;
				mcb.TerrainOriginAndInv[2] = 1.0f / (5.0f * 4096.0f);
				mcb.TerrainOriginAndInv[3] = voxelSizeUnits;
				_maintenanceCB->Update(mcb);

				// 1) Clear target brick box in solid & foliage brickmaps + matching 2x2x2 surface cache cells.
				{
					cs::engine::ComputeOMScope scope(context, 0, 1, 5, 0);
					ID3D11Buffer* cb = _maintenanceCB->CB();
					ID3D11UnorderedAccessView* uavs[5]{
						_solidBricks.uav.get(),
						_foliageBricks.uav.get(),
						_surfaceAlbedo.uav.get(),
						_surfaceRadiance.uav.get(),
						_surfaceEmissive.uav.get()
					};
					context->CSSetShader(_clearCS.get(), nullptr, 0);
					context->CSSetConstantBuffers(0, 1, &cb);
					context->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
					context->Dispatch(DivUp(bDimX, 4u), DivUp(bDimY, 4u), DivUp(bDimZ, 4u));
					ID3D11UnorderedAccessView* null5[5]{};
					context->CSSetUnorderedAccessViews(0, 5, null5, nullptr);
				}

				// 2) Dominant-axis conservative rasterization from shared OccluderScene.
				cs::engine::VoxelRegionDraw draw{};
				draw.cascadeIndex = reg.cascade;
				draw.voxelSizeUnits = voxelSizeUnits;
				draw.includeOpaque = true;
				draw.includeAlpha = _settings.IncludeFoliage;
				for (int i = 0; i < 3; ++i) {
					draw.regionMinVoxel[i] = reg.minBrick[i] * static_cast<std::int32_t>(kBrickSize);
					draw.regionMaxVoxel[i] = reg.maxBrick[i] * static_cast<std::int32_t>(kBrickSize);
					draw.boxMinWorld[i] = static_cast<float>(draw.regionMinVoxel[i]) * voxelSizeUnits;
					draw.boxMaxWorld[i] = static_cast<float>(draw.regionMaxVoxel[i]) * voxelSizeUnits;
				}
				cs::engine::VoxelizeOccluderScene(draw, _settings.IncludeExtraStatic, _solidBricks.uav.get(), _foliageBricks.uav.get());

				// Phase G3b: Event-driven 360-degree distant .snan occupancy & unseen-face albedo seeding (0.00 ms steady state).
				if (!inInterior) {
					if (auto* se = SceneEngine::GetSingleton()) {
						scene_engine::GiRegionInjectionDesc giDesc{};
						giDesc.cascadeIndex = reg.cascade;
						giDesc.voxelSizeUnits = voxelSizeUnits;
						for (int i = 0; i < 3; ++i) {
							giDesc.boxMinWorld[i] = draw.boxMinWorld[i];
							giDesc.boxMaxWorld[i] = draw.boxMaxWorld[i];
							giDesc.regionMinVoxel[i] = draw.regionMinVoxel[i];
							giDesc.regionMaxVoxel[i] = draw.regionMaxVoxel[i];
						}
						giDesc.includeFoliage = _settings.IncludeFoliage;
						giDesc.writeOccupancy = true;
						giDesc.writeAlbedo = _settings.EnableSurfaceCache;
						se->InjectDistantGiRegion(
							context, giDesc, _solidBricks.uav.get(), _foliageBricks.uav.get(), _surfaceAlbedo.uav.get());
					}
				}

				// 3) Analytic waterproof TESObjectLAND ground crust injection (exteriors only).
				if (useTerrain && _terrainHasData) {
					cs::engine::ComputeOMScope scope(context, 1, 1, 1, 1);
					ID3D11Buffer* cb = _maintenanceCB->CB();
					ID3D11ShaderResourceView* landSrv = _terrainHeight.srv.get();
					ID3D11SamplerState* linearSamp = cs::render::GetLinearClampSampler();
					ID3D11UnorderedAccessView* solidUav = _solidBricks.uav.get();
					context->CSSetShader(_injectTerrainCS.get(), nullptr, 0);
					context->CSSetConstantBuffers(0, 1, &cb);
					context->CSSetShaderResources(0, 1, &landSrv);
					context->CSSetSamplers(0, 1, &linearSamp);
					context->CSSetUnorderedAccessViews(0, 1, &solidUav, nullptr);
					context->Dispatch(DivUp(bDimX, 4u), DivUp(bDimY, 4u), DivUp(bDimZ, 4u));
					ID3D11UnorderedAccessView* nullUav = nullptr;
					ID3D11ShaderResourceView* nullSrv = nullptr;
					context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
					context->CSSetShaderResources(0, 1, &nullSrv);
				}

				++processed;
			}
		} else {
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::VoxelUpdate");
		}

		// Rebuild 3-level occupancy OR mip pyramid whenever any voxel region changed (< 0.02 ms).
		if (processed > 0u) {
			cs::render::annotation::ScopedEvent mipEvt("GlobalIllumination::OccupancyMips");
			cs::engine::ComputeOMScope scope(context, 2, 0, 1, 0);
			ID3D11ShaderResourceView* nullSrvs[2]{};
			ID3D11UnorderedAccessView* nullUav = nullptr;

			// Mip0: 32x32x128
			ID3D11ShaderResourceView* m0Srvs[2]{ _solidBricks.srv.get(), _foliageBricks.srv.get() };
			ID3D11UnorderedAccessView* m0Uav = _occMip0.uav.get();
			context->CSSetShader(_mip0CS.get(), nullptr, 0);
			context->CSSetShaderResources(0, 2, m0Srvs);
			context->CSSetUnorderedAccessViews(0, 1, &m0Uav, nullptr);
			context->Dispatch(8u, 8u, 32u);
			context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
			context->CSSetShaderResources(0, 2, nullSrvs);

			// Mip1: 16x16x64
			ID3D11ShaderResourceView* m1Srv = _occMip0.srv.get();
			ID3D11UnorderedAccessView* m1Uav = _occMip1.uav.get();
			context->CSSetShader(_mip1CS.get(), nullptr, 0);
			context->CSSetShaderResources(0, 1, &m1Srv);
			context->CSSetUnorderedAccessViews(0, 1, &m1Uav, nullptr);
			context->Dispatch(4u, 4u, 16u);
			context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
			context->CSSetShaderResources(0, 1, nullSrvs);

			// Mip2: 8x8x32
			ID3D11ShaderResourceView* m2Srv = _occMip1.srv.get();
			ID3D11UnorderedAccessView* m2Uav = _occMip2.uav.get();
			context->CSSetShader(_mip2CS.get(), nullptr, 0);
			context->CSSetShaderResources(0, 1, &m2Srv);
			context->CSSetUnorderedAccessViews(0, 1, &m2Uav, nullptr);
			context->Dispatch(2u, 2u, 8u);
			context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
			context->CSSetShaderResources(0, 1, nullSrvs);
		} else {
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::OccupancyMips");
		}

		// Phase B: Event-driven 3-mip toroidal R8_UNORM solid density volumes for unshadowed local-light soft cone shadows.
		// Latch stale whenever SolidBricks mutated (even while toggled off) so re-enabling or crossing interior->interior
		// cells never samples stale voxels from a previous room, while steady state stays 0.00 ms/frame.
		if (processed > 0u || needFullRebuild)
			_voxelDensityStale = true;
		const bool wantVoxelDensity = inInterior && _settings.InteriorLightOverhaul && _settings.InteriorVoxelLocalShadows && _densityMipsCS &&
		                              _voxelDensity[0].srv && _voxelDensity[1].srv;
		if (wantVoxelDensity && (_voxelDensityStale || !_voxelDensityReady.load(std::memory_order_relaxed))) {
			cs::render::annotation::ScopedEvent densEvt("GlobalIllumination::VoxelDensityMips");
			cs::engine::ComputeOMScope scope(context, 1, 1, 3, 0);
			ID3D11ShaderResourceView* solidSrv = _solidBricks.srv.get();
			ID3D11ShaderResourceView* nullSrv = nullptr;
			ID3D11UnorderedAccessView* null3[3]{};
			context->CSSetShader(_densityMipsCS.get(), nullptr, 0);
			context->CSSetShaderResources(0, 1, &solidSrv);
			for (std::uint32_t c = 0u; c < 2u; ++c) {
				MaintenanceCB dcb{};
				dcb.MinBrickAndCascade[3] = static_cast<std::int32_t>(c);
				_maintenanceCB->Update(dcb);
				ID3D11Buffer* cbBuf = _maintenanceCB->CB();
				ID3D11UnorderedAccessView* uavs[3]{
					_voxelDensity[c].mipUavs[0].get(),
					_voxelDensity[c].mipUavs[1].get(),
					_voxelDensity[c].mipUavs[2].get()
				};
				context->CSSetConstantBuffers(0, 1, &cbBuf);
				context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
				context->Dispatch(kBrickGridDim, kBrickGridDim, kBrickGridDim);
				context->CSSetUnorderedAccessViews(0, 3, null3, nullptr);
			}
			context->CSSetShaderResources(0, 1, &nullSrv);
			_voxelDensityStale = false;
			_voxelDensityReady.store(true, std::memory_order_release);
		} else {
			if (!inInterior) {
				_voxelDensityStale = true;
				_voxelDensityReady.store(false, std::memory_order_release);
			}
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::VoxelDensityMips");
		}

		const bool hasSunShadows = !inInterior || cs::engine::HasSunShadows();

		// Detect wait/sleep/fast-travel/time-slider sky cuts (>6 deg sun jump or >2.5x direct light jump)
		// or live Interior Light Overhaul toggle flips so residual bounce never lingers across the transition.
		const bool interiorOverhaulNow = inInterior && _settings.InteriorLightOverhaul;
		bool lightingCut = (interiorOverhaulNow != _lastInteriorOverhaulActive);
		_lastInteriorOverhaulActive = interiorOverhaulNow;
		if (hasSunShadows) {
			float curSunX = 0.0f, curSunY = 0.0f, curSunZ = 1.0f;
			DirectX::XMFLOAT3 curSunCol{};
			if (cs::engine::TryGetSunDirectionWS(curSunX, curSunY, curSunZ) && cs::engine::TryGetSunLightColor(curSunCol)) {
				const auto curDir = Normalize3({ -curSunX, -curSunY, -curSunZ });
				const float curLuma = std::max(0.0f, 0.2126f * curSunCol.x + 0.7152f * curSunCol.y + 0.0722f * curSunCol.z);
				if (_lastLightingValid) {
					const float cosJump = Dot3(curDir, _lastLightDir);
					const float lumaRatio = (std::max(curLuma, _lastLightLuma) + 0.015f) / (std::min(curLuma, _lastLightLuma) + 0.015f);
					if (cosJump < 0.9945f || lumaRatio > 2.5f)
						lightingCut = true;
				}
				_lastLightDir = curDir;
				_lastLightLuma = curLuma;
				_lastLightingValid = true;
			}
		}
		if (lightingCut)
			_nfHistoryValid = false;

		// Phase 2: Event-driven GI Sun Ortho Shadow Map + G-Buffer Albedo Injection + 6-Face Surface Cache Relighting
		// Phase G7-3: Stagger routine SunShadow refreshes 1 frame away from heavy VoxelUpdate frames to flatten 1% Low spikes.
		const bool allowSunShadowThisFrame = needFullRebuild || lightingCut || !_sunShadowValid || processed == 0u;
		const bool sunRefreshed = allowSunShadowThisFrame ?
		                              UpdateSunShadowMap(context, camPos, inInterior, hasSunShadows, needFullRebuild || lightingCut || !_scratchDirtyBounds.empty()) :
		                              (cs::render::profiling::MarkPassSkipped("GlobalIllumination::SunShadow"), false);
		InjectSurfaceGBuffer(context, inInterior);
		RelightSurfaceCache(context, inInterior, hasSunShadows, sunRefreshed || lightingCut || processed > 0u);

		// Phase 3: 3-cascade 24x24x10 DDGI probe tracing, octahedral convolution, relocation & composite binding.
		UpdateDDGIProbes(context, camPos, inInterior, needFullRebuild || lightingCut, processed > 0u || sunRefreshed || lightingCut);
		BindCompositeResources(
			context,
			_settings.EnableSurfaceCache && _settings.EnableDDGI && _probesInitialized.load(std::memory_order_relaxed));

		_pendingCount.store(static_cast<std::uint32_t>(_pendingRegions.size()), std::memory_order_relaxed);
		_regionsUpdatedLastFrame.store(processed, std::memory_order_relaxed);
		if (processed > 0u)
			_regionsUpdatedTotal.fetch_add(processed, std::memory_order_relaxed);
	}

	bool GlobalIllumination::EnsureNearFieldResources(ID3D11Device* a_device, std::uint32_t a_renderW, std::uint32_t a_renderH)
	{
		if (!a_device || a_renderW == 0u || a_renderH == 0u)
			return false;
		// Keep trace density consistent (~960x540) across 1080p/1440p/4K (strictly <= 16.59 MB VRAM -> <= 96.08 MB total).
		const std::uint32_t scale = (a_renderW > 2200u || a_renderH > 1240u) ? 4u : 2u;
		const std::uint32_t nfW = std::max(1u, DivUp(a_renderW, scale));
		const std::uint32_t nfH = std::max(1u, DivUp(a_renderH, scale));
		if (_nfWidth == nfW && _nfHeight == nfH && _nfScale == scale && _nfRaw.srv && _nfHistory[0].srv && _nfHistory[1].srv)
			return true;

		_nfDepth = {};
		_nfPrevDepth = {};
		_nfRadiance = {};
		_nfRaw = {};
		_nfHistory = {};
		_nfHistoryValid = false;
		_nfHistoryIndex = 0u;

		const bool ok =
			CreateTexture2DUAV(a_device, nfW, nfH, DXGI_FORMAT_R16_FLOAT, "GlobalIllumination/NFDepth", _nfDepth.texture, _nfDepth.srv, _nfDepth.uav) &&
			CreateTexture2DUAV(a_device, nfW, nfH, DXGI_FORMAT_R16_FLOAT, "GlobalIllumination/NFPrevDepth", _nfPrevDepth.texture, _nfPrevDepth.srv, _nfPrevDepth.uav) &&
			CreateTexture2DUAV(a_device, nfW, nfH, DXGI_FORMAT_R11G11B10_FLOAT, "GlobalIllumination/NFRadiance", _nfRadiance.texture, _nfRadiance.srv, _nfRadiance.uav) &&
			CreateTexture2DUAV(a_device, nfW, nfH, DXGI_FORMAT_R16G16B16A16_FLOAT, "GlobalIllumination/NFRaw", _nfRaw.texture, _nfRaw.srv, _nfRaw.uav) &&
			CreateTexture2DUAV(a_device, nfW, nfH, DXGI_FORMAT_R16G16B16A16_FLOAT, "GlobalIllumination/NFHistory0", _nfHistory[0].texture, _nfHistory[0].srv, _nfHistory[0].uav) &&
			CreateTexture2DUAV(a_device, nfW, nfH, DXGI_FORMAT_R16G16B16A16_FLOAT, "GlobalIllumination/NFHistory1", _nfHistory[1].texture, _nfHistory[1].srv, _nfHistory[1].uav);
		if (!ok) {
			L->error("GlobalIllumination Phase 4A near-field resource allocation failed ({}x{}).", nfW, nfH);
			_nfWidth = 0u;
			_nfHeight = 0u;
			UpdateVramBytes();
			return false;
		}
		_nfWidth = nfW;
		_nfHeight = nfH;
		_nfScale = scale;
		UpdateVramBytes();
		L->info("GlobalIllumination Phase 4A near-field buffers ready ({}x{}, scale 1/{}, <=16.59 MB).", nfW, nfH, scale);
		return true;
	}

	void GlobalIllumination::OnPostDeferredLights()
	{
		bool inInterior = false;
		const bool domainActive = ResolveGiDomain(inInterior);
		const bool ddgiReady = IsEnabled() && domainActive && _settings.EnableSurfaceCache && _settings.EnableDDGI &&
		                       _resourcesReady.load(std::memory_order_acquire) &&
		                       _shadersReady.load(std::memory_order_acquire) &&
		                       _probesInitialized.load(std::memory_order_acquire);
		if (!ddgiReady || !_settings.EnableNearFieldTrace || !_nfPrepareCS || !_nfTraceCS || !_nfTemporalCS || !_nfBilateralCS || !_nearFieldCB) {
			_nfReady.store(false, std::memory_order_release);
			_nfHistoryValid = false;
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::NearField");
			return;
		}

		auto* context = cs::engine::GetImmediateContext();
		auto* device = cs::engine::GetDevice();
		const auto resolution = cs::render::GetRenderResolution();
		if (!context || !device || !resolution.render.IsValid() || !cs::render::IsSharedDataReady()) {
			_nfReady.store(false, std::memory_order_release);
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::NearField");
			return;
		}
		if (!EnsureNearFieldResources(device, resolution.render.width, resolution.render.height)) {
			_nfReady.store(false, std::memory_order_release);
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::NearField");
			return;
		}

		auto* canDepth = cs::render::GetCanonicalSceneDepthSRV();
		auto* rawDepth = cs::engine::GetSceneDepthSRV();
		auto* albedo = cs::engine::GetRenderTargetSRV(RT::kGBufferAlbedoSpecular);
		auto* normal = cs::engine::GetRenderTargetSRV(RT::kGBufferNormal);
		auto* emissive = cs::engine::GetRenderTargetSRV(RT::kGBufferEmissive);
		auto* diffuse = cs::engine::GetRenderTargetSRV(RT::kDiffuseLight);
		auto* diffuseTiled = cs::engine::GetRenderTargetSRV(RT::kDiffuseLightTiled);
		auto* motion = cs::engine::GetRenderTargetSRV(RT::kGBufferMotionVectors);
		if (!canDepth || !rawDepth || !albedo || !normal || !emissive || !diffuse || !motion) {
			_nfReady.store(false, std::memory_order_release);
			cs::render::profiling::MarkPassSkipped("GlobalIllumination::NearField");
			return;
		}

		const bool tiled = RE::DrawWorld::QTiledLighting() && diffuseTiled != nullptr;
		const auto sharedHalfDepth = ScreenSpaceGI::GetSingleton()->GetSharedHalfDepthPyramid();
		const std::uint32_t sharedMip = (_nfScale == 4u) ? 1u : 0u;
		const std::uint32_t expectedMipW = sharedHalfDepth.halfWidth ? std::max(1u, sharedHalfDepth.halfWidth >> sharedMip) : 0u;
		const std::uint32_t expectedMipH = sharedHalfDepth.halfHeight ? std::max(1u, sharedHalfDepth.halfHeight >> sharedMip) : 0u;
		const bool useSharedDepth = sharedHalfDepth.srv != nullptr &&
		                            sharedHalfDepth.renderWidth == resolution.render.width &&
		                            sharedHalfDepth.renderHeight == resolution.render.height &&
		                            (_nfScale == 2u || _nfScale == 4u) &&
		                            expectedMipW == _nfWidth && expectedMipH == _nfHeight;
		const std::uint32_t gx = DivUp(_nfWidth, 8u);
		const std::uint32_t gy = DivUp(_nfHeight, 8u);

		NearFieldCB cb{};
		cb.Dims[0] = _nfWidth;
		cb.Dims[1] = _nfHeight;
		cb.Dims[2] = resolution.render.width;
		cb.Dims[3] = resolution.render.height;
		cb.InvDims[0] = 1.0f / static_cast<float>(_nfWidth);
		cb.InvDims[1] = 1.0f / static_cast<float>(_nfHeight);
		cb.InvDims[2] = 1.0f / static_cast<float>(resolution.render.width);
		cb.InvDims[3] = 1.0f / static_cast<float>(resolution.render.height);
		const float activeRangeM = inInterior ? std::min(std::clamp(_settings.NearFieldRangeM, 1.0f, 5.0f), 1.8f) : std::clamp(_settings.NearFieldRangeM, 1.0f, 5.0f);
		cb.Params[0] = activeRangeM;
		cb.Params[1] = 0.88f;
		cb.Params[2] = static_cast<float>(_nfScale);
		cb.Params[3] = static_cast<float>(_nfFrameIndex);
		cb.Flags[0] = (tiled ? 1u : 0u) | (_nfHistoryValid ? 2u : 0u) | (useSharedDepth ? 4u : 0u);
		cb.Flags[1] = _nfScale;
		cb.Flags[2] = _nfFrameIndex++;
		cb.Flags[3] = sharedMip;
		_nearFieldCB->Update(cb);

		cs::render::annotation::ScopedEvent evt("GlobalIllumination::NearField");
		cs::engine::ComputeOMScope scope(context, 11, 1, 2, 1);
		cs::render::BindSharedData(context, cs::engine::ShaderStage::kCompute);

		ID3D11Buffer* cbBuf = _nearFieldCB->CB();
		ID3D11SamplerState* linearSamp = cs::render::GetLinearClampSampler();
		context->CSSetConstantBuffers(0, 1, &cbBuf);
		context->CSSetSamplers(0, 1, &linearSamp);

		ID3D11ShaderResourceView* nullSrvs[11]{};
		ID3D11UnorderedAccessView* nullUavs[2]{};

		// 1) Prepare half/quarter-res depth (m) & current-frame deferred diffuse + DDGI multi-bounce radiance (zero 1-frame lag).
		{
			ID3D11ShaderResourceView* srvs[11]{
				canDepth,
				rawDepth,
				albedo,
				diffuse,
				tiled ? diffuseTiled : nullptr,
				emissive,
				normal,
				_ddgiBounceAtlas.srv.get(),
				_ddgiVisibilityAtlas.srv.get(),
				_ddgiProbeState.srv.get(),
				useSharedDepth ? sharedHalfDepth.srv : nullptr
			};
			ID3D11UnorderedAccessView* uavs[2]{ _nfDepth.uav.get(), _nfRadiance.uav.get() };
			context->CSSetShader(_nfPrepareCS.get(), nullptr, 0);
			context->CSSetShaderResources(0, 11, srvs);
			context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
			context->Dispatch(gx, gy, 1u);
			context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
			context->CSSetShaderResources(0, 11, nullSrvs);
		}

		// 2) Trace 6 stratified cosine-weighted near-field hemisphere rays [0.10 m .. NearFieldRangeM].
		{
			ID3D11ShaderResourceView* srvs[4]{ _nfDepth.srv.get(), _nfRadiance.srv.get(), canDepth, normal };
			ID3D11UnorderedAccessView* uav = _nfRaw.uav.get();
			context->CSSetShader(_nfTraceCS.get(), nullptr, 0);
			context->CSSetShaderResources(0, 4, srvs);
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			context->Dispatch(gx, gy, 1u);
			context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
			context->CSSetShaderResources(0, 4, nullSrvs);
		}

		// 3) Temporal reprojection with 3x3 neighborhood variance clamping (Salvi 2016 / SVGF).
		const std::uint32_t nextHist = 1u - _nfHistoryIndex;
		{
			ID3D11ShaderResourceView* srvs[5]{
				_nfRaw.srv.get(), _nfHistory[_nfHistoryIndex].srv.get(),
				_nfDepth.srv.get(), _nfPrevDepth.srv.get(), motion
			};
			ID3D11UnorderedAccessView* uav = _nfHistory[nextHist].uav.get();
			context->CSSetShader(_nfTemporalCS.get(), nullptr, 0);
			context->CSSetShaderResources(0, 5, srvs);
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			context->Dispatch(gx, gy, 1u);
			context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
			context->CSSetShaderResources(0, 5, nullSrvs);
		}
		_nfHistoryIndex = nextHist;
		_nfHistoryValid = true;

		// 4) Edge-preserving A-Trous bilateral spatial denoise -> _nfRaw (bound to t123 before DFComposite).
		{
			ID3D11ShaderResourceView* srvs[3]{ _nfHistory[_nfHistoryIndex].srv.get(), _nfDepth.srv.get(), normal };
			ID3D11UnorderedAccessView* uav = _nfRaw.uav.get();
			context->CSSetShader(_nfBilateralCS.get(), nullptr, 0);
			context->CSSetShaderResources(0, 3, srvs);
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			context->Dispatch(gx, gy, 1u);
			context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
			context->CSSetShaderResources(0, 3, nullSrvs);
		}
		// Zero-copy ping-pong: current frame's depth becomes next frame's previous depth (replaces CopyResource).
		std::swap(_nfDepth, _nfPrevDepth);

		_nfReady.store(true, std::memory_order_release);
		BindCompositeResources(context, true);
	}

	void GlobalIllumination::DrawDebugOverlay()
	{
		const std::uint32_t activeDebug = _settings.DebugView != 0u ? _settings.DebugView : _uiDebugView.load(std::memory_order_acquire);
		if (!IsEnabled() || !_activeLastFrame || activeDebug == 0u || !_gridInitialized.load(std::memory_order_acquire) ||
			!_fullscreenPass.Ready() || cs::engine::IsInWaterUpdate()) {
			return;
		}
		if (!_debugPS) {
			if (_debugPSFailed)
				return;
			_debugPS = cs::util::CompileShaderAs<ID3D11PixelShader>(kDebugPSPath, { { "FO4CS_SUBSTRATE", "1" } }, "main");
			if (!_debugPS) {
				_debugPSFailed = true;
				L->error("GlobalIllumination: GIVoxelDebugPS lazy compilation failed.");
				return;
			}
			cs::render::annotation::SetName(_debugPS.get(), "GlobalIllumination/VoxelDebug.PS");
		}

		auto* context = cs::engine::GetImmediateContext();
		auto* mainRTV = cs::engine::GetRenderTargetRTV(RT::kMain);
		auto* canonicalDepth = cs::render::GetCanonicalSceneDepthSRV();
		if (!context || !mainRTV || !canonicalDepth)
			return;

		const auto resolution = cs::render::GetRenderResolution();
		if (!resolution.render.IsValid())
			return;

		const auto& voxSizesM = ActiveVoxelSizeMeters(_lastInteriorMode);
		const auto& probeSpacingsM = ActiveProbeSpacingMeters(_lastInteriorMode);
		DebugCB cb{};
		for (std::uint32_t c = 0; c < kCascadeCount; ++c) {
			cb.CascadeBrickOrigin[c][0] = _brickOrigin[c][0];
			cb.CascadeBrickOrigin[c][1] = _brickOrigin[c][1];
			cb.CascadeBrickOrigin[c][2] = _brickOrigin[c][2];
			cb.CascadeBrickOrigin[c][3] = 0;
			cb.CascadeVoxelSize[c] = voxSizesM[c] * kUnitsPerMeter;
		}
		cb.RenderDimsAndMode[0] = resolution.render.width;
		cb.RenderDimsAndMode[1] = resolution.render.height;
		cb.RenderDimsAndMode[2] = activeDebug;
		cb.RenderDimsAndMode[3] = _settings.IncludeFoliage ? 1u : 0u;
		for (int i = 0; i < 3; ++i) {
			cb.SunOrigin[i] = _sunAnchorPos[i];
			cb.SunRight[i] = _sunRight[i];
			cb.SunUp[i] = _sunUp[i];
			cb.SunDepth[i] = _sunDepth[i];
		}
		cb.SunRight[3] = 1.0f / std::max(_sunHalfExtent, 1.0f);
		cb.SunUp[3] = 1.0f / std::max(_sunHalfDepth * 2.0f, 1.0f);
		cb.SunDepth[3] = 1.0f / static_cast<float>(kSunShadowRes);
		for (std::uint32_t c = 0; c < kProbeCascadeCount; ++c) {
			cb.ProbeOrigin[c][0] = _probeOrigin[c][0];
			cb.ProbeOrigin[c][1] = _probeOrigin[c][1];
			cb.ProbeOrigin[c][2] = _probeOrigin[c][2];
			cb.ProbeOrigin[c][3] = 0;
		}
		cb.ProbeSpacingsAndIntensity[0] = probeSpacingsM[0] * kUnitsPerMeter;
		cb.ProbeSpacingsAndIntensity[1] = probeSpacingsM[1] * kUnitsPerMeter;
		cb.ProbeSpacingsAndIntensity[2] = probeSpacingsM[2] * kUnitsPerMeter;
		cb.ProbeSpacingsAndIntensity[3] = std::clamp(_settings.BounceIntensity, 0.0f, 2.0f);
		cb.ProbeParams[0] = std::clamp(_settings.NormalBias, 0.02f, 0.40f);
		cb.ProbeParams[1] = std::clamp(_settings.ViewBias, 0.05f, 0.60f);
		cb.ProbeParams[2] = kIrradianceGamma;
		cb.ProbeParams[3] = 0.0f;
		_debugCB->Update(cb);

		cs::render::annotation::ScopedEvent event("GlobalIllumination::VoxelDebug");
		cs::render::FullscreenPass::Scope scope(_fullscreenPass, context, mainRTV, resolution.render.width, resolution.render.height);
		if (!scope.IsActive())
			return;

		cs::render::BindSharedData(context, cs::engine::ShaderStage::kPixel);
		ID3D11Buffer* cbBuf = _debugCB->CB();
		ID3D11ShaderResourceView* srvs[14]{
			_solidBricks.srv.get(),
			_foliageBricks.srv.get(),
			_occMip0.srv.get(),
			_occMip1.srv.get(),
			_occMip2.srv.get(),
			canonicalDepth,
			_surfaceAlbedo.srv.get(),
			_surfaceRadiance.srv.get(),
			_sunShadowMap.srv.get(),
			cs::engine::GetRenderTargetSRV(RT::kGBufferNormal),
			_ddgiBounceAtlas.srv.get(),
			_ddgiVisibilityAtlas.srv.get(),
			_ddgiProbeState.srv.get(),
			_nfReady.load(std::memory_order_acquire) ? _nfRaw.srv.get() : nullptr
		};
		ID3D11SamplerState* samplers[2]{ _shadowCmpSampler.get(), cs::render::GetLinearClampSampler() };
		context->PSSetConstantBuffers(0, 1, &cbBuf);
		context->PSSetShaderResources(0, 14, srvs);
		context->PSSetSamplers(0, 2, samplers);
		scope.Draw(_debugPS.get());
	}

	void GlobalIllumination::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		constexpr ui::Collapsible closed{};
		if (const ui::Section section{ "gi-core", i18n::Tr("Real-Time Global Illumination", "实时全局光照") }; section) {
			field(&Settings::EnableDDGI, { .label = i18n::Tr("Enable 3-cascade DDGI bounce", "启用三级 DDGI 间接弹跳光") });
			field(&Settings::BounceIntensity, { .label = i18n::Tr("Indirect bounce intensity", "间接弹跳光强度"), .format = "%.2f" });
			field(&Settings::EnableNearFieldTrace, { .label = i18n::Tr("Near-field screen trace (0-2.5 m)", "近场屏幕短距色渗 (0–2.5 m)") });
			field(&Settings::EnableLocalLightGI, { .label = i18n::Tr("Local light bounce (LLF)", "局部灯光间接反弹 (LLF)") });
		}
		if (const ui::Section section{ "gi-interior", i18n::Tr("Interior Lighting Overhaul", "室内光影大改") }; section) {
			field(&Settings::EnableInteriorGI, { .label = i18n::Tr("Enable interior real-time GI", "启用室内实时全局光照") });
			{
				const ui::native::DisabledScope gInt(!_live.Draft().EnableInteriorGI);
				field(&Settings::DecoupleInteriorAmbient, { .label = i18n::Tr("Decouple interior ambient floor", "解耦室内平铺环境光") });
				{
					const ui::native::DisabledScope gDec(!_live.Draft().EnableInteriorGI || !_live.Draft().DecoupleInteriorAmbient);
					field(&Settings::InteriorAmbientFloor, { .label = i18n::Tr("Interior ambient floor", "室内环境底光保留比例"), .format = "%.2f" });
				}
				field(&Settings::InteriorLightOverhaul, { .label = i18n::Tr("Vanilla interior light overhaul", "原版室内灯光物理重构") });
				{
					const ui::native::DisabledScope gOvh(!_live.Draft().EnableInteriorGI || !_live.Draft().InteriorLightOverhaul);
					field(&Settings::InteriorFakeFillFloor, { .label = i18n::Tr("Fake fill light floor", "假补光基底保留比例"), .format = "%.2f" });
					field(&Settings::InteriorVoxelLocalShadows, { .label = i18n::Tr("Voxel soft local shadows", "无阴影局部灯体素软阴影") });
					{
						const ui::native::DisabledScope gVox(!_live.Draft().EnableInteriorGI || !_live.Draft().InteriorLightOverhaul || !_live.Draft().InteriorVoxelLocalShadows);
						field(&Settings::InteriorVoxelShadowSoftness, { .label = i18n::Tr("Local shadow softness", "局部软阴影半影柔度"), .format = "%.2f" });
					}
				}
			}
		}
		if (const ui::Section section{ "gi-phase1-voxels", i18n::Tr("Voxel, Cache & Probe Tuning (Advanced)", "体素、探针与物理细节 (高级)"), closed }; section) {
			field(&Settings::PurePhysicalSkyAmbient, { .label = i18n::Tr("Pure 0-bounce sky decoupling", "纯物理零弹射天光解耦") });
			field(&Settings::MultiBounceStrength, { .label = i18n::Tr("Multi-bounce feedback", "无限次多弹射反馈"), .format = "%.2f" });
			field(&Settings::NearFieldRangeM, { .label = i18n::Tr("Near-field trace range (m)", "近场追踪物理半径 (m)"), .format = "%.1f m" });
			field(&Settings::RaysPerProbe, { .label = i18n::Tr("Rays per probe (32-128)", "每探针追踪射线数") });
			field(&Settings::IncludeFoliage, { .label = i18n::Tr("Include foliage & tree canopies", "纳入树冠与透空植被体素") });
			field(&Settings::IncludeExtraStatic, { .label = i18n::Tr("Include static-pose trees & props", "纳入风动树木与动件静态基姿") });
			field(&Settings::InjectTerrainHeight, { .label = i18n::Tr("Inject exact terrain heightfield", "注入精确地形地基") });
			field(&Settings::EnableSurfaceCache, { .label = i18n::Tr("Enable 6-face surface cache & GI sun shadow", "启用六向表面缓存与 GI 太阳正交阴影") });
			field(&Settings::Hysteresis, { .label = i18n::Tr("Temporal hysteresis", "时间平滑迟滞"), .format = "%.2f" });
			field(&Settings::NormalBias, { .label = i18n::Tr("Probe normal bias", "探针法线偏移"), .format = "%.2f" });
			field(&Settings::ViewBias, { .label = i18n::Tr("Probe view bias", "探针视角偏移"), .format = "%.2f" });
			field(&Settings::MaxDirtyRegionsPerFrame, { .label = i18n::Tr("Max dirty regions per frame", "每帧最大脏区重建数") });
			field(&Settings::SunShadowAngleThresholdDeg, { .label = i18n::Tr("GI shadow sun-angle threshold (deg)", "GI 太阳阴影重绘角度阈值 (°)"), .format = "%.2f°" });
			field(&Settings::SunShadowMoveThresholdM, { .label = i18n::Tr("GI shadow travel threshold (m)", "GI 太阳阴影重绘移动阈值 (m)"), .format = "%.1f m" });
			if (cs::Menu::Get().IsDeveloperMode())
				field(&Settings::DebugView, { .label = i18n::Tr("Debug view (0-10)", "开发者调试视图 (0–10)") });
		}
	}

	std::span<const FeatureDebugView> GlobalIllumination::GetDebugViews() const noexcept
	{
		static constexpr std::array views{
			FeatureDebugView{ .id = "voxel_dda", .label = "GI Voxel World (3D DDA)", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "voxel_coverage", .label = "GI Voxel Coverage Audit", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "voxel_steps", .label = "GI DDA Step Heatmap", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "surface_albedo", .label = "GI 6-Face Surface Albedo", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "gi_sun_shadow", .label = "GI Sun Ortho Shadow World", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "surface_radiance", .label = "GI 6-Face Lit Surface Cache", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "gi_bounce_only", .label = "GI DDGI Indirect Bounce Only", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "gi_probe_spheres", .label = "GI DDGI 3D Probe Spheres", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "gi_probe_state", .label = "GI DDGI Cascade Audit", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "gi_near_field", .label = "GI Phase 4A Near-Field Screen Trace", .kind = FeatureDebugViewKind::kFullscreen }
		};
		return views;
	}

	void GlobalIllumination::SetDebugView(std::string_view a_view) noexcept
	{
		std::uint32_t mode = 0u;
		if (a_view == "voxel_dda")
			mode = 1u;
		else if (a_view == "voxel_coverage")
			mode = 2u;
		else if (a_view == "voxel_steps")
			mode = 3u;
		else if (a_view == "surface_albedo")
			mode = 4u;
		else if (a_view == "gi_sun_shadow")
			mode = 5u;
		else if (a_view == "surface_radiance")
			mode = 6u;
		else if (a_view == "gi_bounce_only")
			mode = 7u;
		else if (a_view == "gi_probe_spheres")
			mode = 8u;
		else if (a_view == "gi_probe_state")
			mode = 9u;
		else if (a_view == "gi_near_field")
			mode = 10u;
		_uiDebugView.store(mode, std::memory_order_release);
	}

	void GlobalIllumination::CollectTelemetry(cs::telemetry::Sink& a_sink) const
	{
		const auto occ = cs::engine::GetOccluderSceneGiStats();
		a_sink
			.Field("resources_ready", _resourcesReady.load(std::memory_order_relaxed))
			.Field("shaders_ready", _shadersReady.load(std::memory_order_relaxed))
			.Field("grid_initialized", _gridInitialized.load(std::memory_order_relaxed))
			.Field("probes_initialized", _probesInitialized.load(std::memory_order_relaxed))
			.Field("interior_active", _interiorActive.load(std::memory_order_relaxed))
			.Field("terrain_ready", _terrainReady.load(std::memory_order_relaxed))
			.Field("pending_regions", _pendingCount.load(std::memory_order_relaxed))
			.Field("regions_last_frame", _regionsUpdatedLastFrame.load(std::memory_order_relaxed))
			.Field("regions_total", _regionsUpdatedTotal.load(std::memory_order_relaxed))
			.Field("sun_shadow_updates", _sunShadowUpdatesTotal.load(std::memory_order_relaxed))
			.Field("ddgi_updates_total", _ddgiUpdatesTotal.load(std::memory_order_relaxed))
			.Field("scene_cells", occ.cells)
			.Field("scene_leaves", occ.leaves)
			.Field("scene_core_records", occ.coreRecords)
			.Field("scene_extra_records", occ.extraRecords)
			.Field("scene_core_alpha_groups", occ.coreAlphaGroups)
			.Field("scene_extra_alpha_groups", occ.extraAlphaGroups);
	}
}
