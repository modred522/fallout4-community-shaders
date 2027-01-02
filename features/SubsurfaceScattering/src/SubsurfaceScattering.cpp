#include "SubsurfaceScattering.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <span>

#include "Log.h"
#include "LogThrottle.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "Render/Annotation.h"
#include "Render/CanonicalDepth.h"
#include "Render/ComputePasses.h"
#include "Render/Engine.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/FrameBindings.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameProfiler.h"
#include "Render/PrepassExtraTargets.h"
#include "Render/PrepassTechnique.h"
#include "Render/RenderExtents.h"
#include "Render/RenderHooks.h"
#include "Render/RendererContext.h"
#include "Render/ShaderSubclassHooks.h"
#include "Render/ShadowCascades.h"
#include "Render/SharedData.h"
#include "Render/SharedDataLayout.h"
#include "Render/SubstrateSlots.h"
#include "Render/SunShadowLights.h"
#include "Render/TemporalRenderer.h"
#include "SkinProfile.h"
#include "SubsurfaceScatteringKernel.h"
#include "Telemetry/Telemetry.h"
#include "Utils/CSUtil.h"
#include <RE/B/BSGraphics.h>
#include <RE/B/BSShaderManager.h>
#include <RE/B/BSShadowDirectionalLight.h>
#include <RE/N/NiTexture.h>
#include <RE/S/ShadowSceneNode.h>

#include <DirectXPackedVector.h>
#include <DirectXTex.h>
#include <filesystem>
#include <vector>

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.subsurfacescattering");
		using RT = RE::BSGraphics::RenderTargetID;
		using cs::render::ComputePasses;
		using cs::render::CreateComputeTexture;
		namespace sss = subsurface_scattering;

		// Separable radii are millimetres: one kernel unit of the d'Eon profile is 1 mm (1 game unit = 14.28 mm).
		constexpr float kGameUnitsPerMillimetre = 0.1f / 1.428f;

		// Burley and the vertical pass read the target they write.
		bool SupportsTypedUAV(ID3D11Device* a_device, DXGI_FORMAT a_format)
		{
			D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support{ a_format, 0 };
			constexpr UINT required = D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE;
			return a_device && SUCCEEDED(a_device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))) &&
			       (support.OutFormatSupport2 & required) == required;
		}
	}

	SubsurfaceScattering* SubsurfaceScattering::GetSingleton()
	{
		static SubsurfaceScattering instance;
		return &instance;
	}

	bool SubsurfaceScattering::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	void SubsurfaceScattering::Load()
	{
		if (!cs::engine::RegisterFeatureShaderBindings(*this, cs::engine::AttachPrepassExtraTargets)) {
			FailLoad("Subsurface Scattering shader contribution registration failed.");
			return;
		}
		_profileTarget = cs::engine::RegisterPrepassExtraTarget(*this, { .name = "SubsurfaceScattering/Profile", .rtvSlot = cs::render::kSssProfileTargetSlot.first, .format = DXGI_FORMAT_R8G8_UNORM, .active = [this] { return CanRun(); } });
		if (!_profileTarget || !cs::engine::RegisterPrepassDrawValueClassifier(*this, cs::engine::PrepassLaneComponent::kW, &sss::ClassifySkinDraw)) {
			FailLoad("Subsurface Scattering skin profile registration failed.");
			return;
		}
		if (!cs::engine::RegisterPreDeferredPrePass(*this, [] { GetSingleton()->BindSkinMicro(); }) ||
			!cs::engine::RegisterPreDeferredLightsImpl(*this, [] { GetSingleton()->ApplyNativeControls(); }) ||
			!cs::engine::RegisterPreDeferredComposite(*this, [] { GetSingleton()->OnPreDeferredComposite(); }) ||
			!cs::engine::RegisterPreSecondDeferredComposite(*this, [] { GetSingleton()->OnPreSecondDeferredComposite(); })) {
			FailLoad("Subsurface Scattering render hooks could not register.");
			return;
		}
		// Transmission: thickness from each focus shadow map, once the frame's G-buffer and depth exist.
		if (!cs::engine::RegisterPostDeferredPrePass(*this, [] { GetSingleton()->OnPostDeferredPrePass(); }, cs::engine::HookPriority::Late) || !cs::engine::RegisterPostSunShadowRender(*this, [] { GetSingleton()->OnSunShadowRendered(); }, cs::engine::HookPriority::Late) || !cs::engine::RegisterPostDirectionalShadowLightRender(*this, [](RE::BSShadowDirectionalLight& a_light, std::uint32_t a_mask) { GetSingleton()->OnDirectionalShadowRendered(a_light, a_mask); })) {
			FailLoad("Subsurface Scattering transmission hooks could not register.");
			return;
		}
		// FO4 focus shadows: orthographic frustum lights along the sun that are not scene lights.
		if (!cs::engine::RegisterPostLocalShadowLightRender(*this, [](RE::BSShadowLight& a_light, cs::engine::ShadowLightKind a_kind) {
				if (a_kind != cs::engine::ShadowLightKind::kFrustum || !a_light.shadowMapCount || !a_light.shadowMapData)
					return;
				const auto& w = a_light.shadowMapData[0].worldToShadow;
				if (w[0][3] != 0.0f || w[1][3] != 0.0f || w[2][3] != 0.0f || w[3][3] != 1.0f)
					return;
				if (const auto* scene = cs::engine::GetWorldShadowSceneNode())
					for (const auto& entry : scene->shadowLights)
						if (entry.get() == &a_light)
							return;
				GetSingleton()->MeasureFocusMap(a_light, 0);
			})) {
			FailLoad("Subsurface Scattering focus shadow hook could not register.");
			return;
		}
		if (!cs::engine::RegisterPostLightingRenderPasses(*this, &OnLightingRenderPasses)) {
			FailLoad("Subsurface Scattering skin bounds hook could not register.");
			return;
		}
		_registrationsReady = true;
	}

	void SubsurfaceScattering::OnDataLoaded()
	{
		sss::ResolveBaseRaceKeywords();
	}

	void SubsurfaceScattering::CollectStartupShaders(std::vector<util::PrewarmShaderSpec>& a_out) const
	{
		if (!_registrationsReady)
			return;
		constexpr auto extract = L"Data\\Shaders\\SubsurfaceScattering\\DiffuseExtractionCS.hlsl";
		constexpr auto separable = L"Data\\Shaders\\FO4\\SubsurfaceScattering\\SeparableSSSCS.hlsl";
		constexpr auto transmission = L"Data\\Shaders\\FO4\\SubsurfaceScattering\\TransmissionCS.hlsl";
		constexpr auto transmissionBlur = L"Data\\Shaders\\FO4\\SubsurfaceScattering\\TransmissionBlurCS.hlsl";

		a_out.push_back({ L"Data\\Shaders\\FO4\\SubsurfaceScattering\\ThicknessCS.hlsl", {}, "cs_5_0", "main", true });
		a_out.push_back({ separable, { { "BURLEY", "" } }, "cs_5_0", "main", true });
		a_out.push_back({ separable, { { "HORIZONTAL", "" } }, "cs_5_0", "main" });
		a_out.push_back({ separable, {}, "cs_5_0", "main" });
		a_out.push_back({ extract, {}, "cs_5_0", "main" });
		a_out.push_back({ extract, { { "BURLEY", "" } }, "cs_5_0", "main" });
		a_out.push_back({ L"Data\\Shaders\\FO4\\SubsurfaceScattering\\PrepareCS.hlsl", {}, "cs_5_0", "main" });
		a_out.push_back({ transmission, {}, "cs_5_0", "main" });
		a_out.push_back({ transmission, { { "DEBUG", "" } }, "cs_5_0", "main" });
		a_out.push_back({ transmissionBlur, { { "HORIZONTAL", "" } }, "cs_5_0", "main" });
		a_out.push_back({ transmissionBlur, {}, "cs_5_0", "main" });
		a_out.push_back({ L"Data\\Shaders\\FO4\\SubsurfaceScattering\\RegionPackCS.hlsl", {}, "cs_5_0", "main" });
		a_out.push_back({ L"Data\\Shaders\\FO4\\SubsurfaceScattering\\EnvCopyCS.hlsl", {}, "cs_5_0", "main" });
	}

	bool SubsurfaceScattering::CompileShaders()
	{
		constexpr auto extract = L"Data\\Shaders\\SubsurfaceScattering\\DiffuseExtractionCS.hlsl";
		// FO4 copy: deterministic, aspect-correct separable blur; Burley is the shared one.
		constexpr auto separable = L"Data\\Shaders\\FO4\\SubsurfaceScattering\\SeparableSSSCS.hlsl";
		_prepare = cs::util::CompileComputeShader("SubsurfaceScattering/Prepare.CS", L"Data\\Shaders\\FO4\\SubsurfaceScattering\\PrepareCS.hlsl");
		_extract = cs::util::CompileComputeShader("SubsurfaceScattering/DiffuseExtraction.CS", extract);
		_extractBurley = cs::util::CompileComputeShader("SubsurfaceScattering/DiffuseExtractionBurley.CS", extract, { { "BURLEY", "" } });
		_horizontal = cs::util::CompileComputeShader("SubsurfaceScattering/HorizontalBlur.CS", separable, { { "HORIZONTAL", "" } });
		_vertical = cs::util::CompileComputeShader("SubsurfaceScattering/VerticalBlur.CS", separable);
		_burley = cs::util::CompileComputeShader("SubsurfaceScattering/Burley.CS", separable, { { "BURLEY", "" } });
		constexpr auto transmission = L"Data\\Shaders\\FO4\\SubsurfaceScattering\\TransmissionCS.hlsl";
		_thicknessCS = cs::util::CompileComputeShader("SubsurfaceScattering/Thickness.CS", L"Data\\Shaders\\FO4\\SubsurfaceScattering\\ThicknessCS.hlsl");
		_transmissionCS = cs::util::CompileComputeShader("SubsurfaceScattering/Transmission.CS", transmission);
		_transmissionDebugCS = cs::util::CompileComputeShader("SubsurfaceScattering/TransmissionDebug.CS", transmission, { { "DEBUG", "" } });
		constexpr auto transmissionBlur = L"Data\\Shaders\\FO4\\SubsurfaceScattering\\TransmissionBlurCS.hlsl";
		_blurHCS = cs::util::CompileComputeShader("SubsurfaceScattering/TransmissionBlurH.CS", transmissionBlur, { { "HORIZONTAL", "" } });
		_blurVCS = cs::util::CompileComputeShader("SubsurfaceScattering/TransmissionBlurV.CS", transmissionBlur);
		_regionPackCS = cs::util::CompileComputeShader("SubsurfaceScattering/RegionPack.CS", L"Data\\Shaders\\FO4\\SubsurfaceScattering\\RegionPackCS.hlsl");
		_envCopyCS = cs::util::CompileComputeShader("SubsurfaceScattering/EnvCopy.CS", L"Data\\Shaders\\FO4\\SubsurfaceScattering\\EnvCopyCS.hlsl");
		if (!_thicknessCS || !_transmissionCS || !_transmissionDebugCS || !_envCopyCS || !_blurHCS || !_blurVCS)
			L->warn("Skin transmission shaders failed to compile; transmission stays off");
		const bool ready = static_cast<bool>(_prepare) && static_cast<bool>(_extract) && static_cast<bool>(_extractBurley) && static_cast<bool>(_horizontal) && static_cast<bool>(_vertical) && static_cast<bool>(_burley);
		return ready;
	}

	void SubsurfaceScattering::OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device)
	{
		if (!_registrationsReady || !a_device)
			return;
		try {
			_constants = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<sss::Constants>());
			_consumer = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<ConsumerCB>());
			_consumerData.reset();
			_constants->SetName("SubsurfaceScattering/Constants.Buffer");
			_consumer->SetName("SubsurfaceScattering/Consumer.Buffer");
			_thicknessCB = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<ThicknessCB>());
			_transmissionCB = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<TransmissionCB>());
			_thicknessCB->SetName("SubsurfaceScattering/Thickness.Buffer");
			_transmissionCB->SetName("SubsurfaceScattering/Transmission.Buffer");
			_envCopyCB = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<EnvCopyCB>());
			_envCopyCB->SetName("SubsurfaceScattering/EnvCopy.Buffer");
			_regionCB = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<RegionPackCB>());
			_regionCB->SetName("SubsurfaceScattering/RegionPack.Buffer");
			_failed = !CompileShaders();
			BuildPreintegratedLut(_settings.preintegratedScatter);
			BuildMicroNormal(a_device);
		} catch (const std::exception& e) {
			_failed = true;
			L->error("Subsurface Scattering initialization failed: {}", e.what());
		}
	}

	bool SubsurfaceScattering::EnsureResources(ID3D11Texture2D* a_target)
	{
		D3D11_TEXTURE2D_DESC target{};
		a_target->GetDesc(&target);
		const auto renderExt = cs::render::GetRenderResolution().render;
		const UINT allocW = renderExt.IsValid() ? (std::min)(renderExt.width, target.Width) : target.Width;
		const UINT allocH = renderExt.IsValid() ? (std::min)(renderExt.height, target.Height) : target.Height;
		if (_resourcesReady && allocW == _textures.width && allocH == _textures.height && target.Format == _textures.format)
			return true;
		_resourcesReady = false;
		if (!SupportsTypedUAV(cs::engine::GetDevice(), target.Format)) {
			_unsupported = true;
			L->error("Subsurface Scattering is unavailable: the device lacks typed UAV loads for DXGI format {}.", static_cast<int>(target.Format));
			return false;
		}
		try {
			Resources resources;
			resources.width = allocW;
			resources.height = allocH;
			resources.format = target.Format;
			resources.mask = CreateComputeTexture(allocW, allocH, DXGI_FORMAT_R8G8_UNORM, "SubsurfaceScattering/Mask");
			resources.normal = CreateComputeTexture(allocW, allocH, DXGI_FORMAT_R16G16_FLOAT, "SubsurfaceScattering/Normal");
			resources.albedo = CreateComputeTexture(allocW, allocH, DXGI_FORMAT_R16G16B16A16_FLOAT, "SubsurfaceScattering/Albedo");
			resources.diffuseNoAlbedo = CreateComputeTexture(allocW, allocH, target.Format, "SubsurfaceScattering/DiffuseNoAlbedo");
			_textures = std::move(resources);
			_resourcesReady = true;
			return true;
		} catch (const std::exception& e) {
			_failed = true;
			L->error("Subsurface Scattering resource creation failed: {}", e.what());
			return false;
		}
	}

	void SubsurfaceScattering::UpdateKernels()
	{
		const auto& s = _settings;
		const std::array<float, 12> key{
			s.baseProfileStrength[0], s.baseProfileStrength[1], s.baseProfileStrength[2],
			s.baseProfileFalloff[0], s.baseProfileFalloff[1], s.baseProfileFalloff[2],
			s.humanProfileStrength[0], s.humanProfileStrength[1], s.humanProfileStrength[2],
			s.humanProfileFalloff[0], s.humanProfileFalloff[1], s.humanProfileFalloff[2]
		};
		if (_kernelsBuilt && key == _kernelKey)
			return;
		const std::span kernels{ _data.Kernels };
		sss::CalculateKernel(s.baseProfileStrength, s.baseProfileFalloff, kernels.first<sss::kKernelSamples>());
		sss::CalculateKernel(s.humanProfileStrength, s.humanProfileFalloff, kernels.last<sss::kKernelSamples>());
		_kernelKey = key;
		_kernelsBuilt = true;
	}

	void SubsurfaceScattering::UpdateConstants(const cs::engine::WorldCameraRecord& a_camera, const cs::render::PixelRect& a_rect)
	{
		const auto& s = _settings;
		UpdateKernels();
		// FO4: row-vector projections keep upstream's m[0][0] at _11.
		_data.SSSS_FOVY = std::atan(1.0f / a_camera.Projection._11) * 2.0f * (180.0f / 3.14159265359f);
		// The blur steps by 1 / tan(fov / 2), half the view height, so a world unit spans two of its units:
		// half a millimetre per unit of radius puts a tap at kernel offset a (mm) a * radius mm away.
		_data.BaseProfile = { s.baseProfileBlurRadius * kGameUnitsPerMillimetre * 0.5f, s.baseProfileThickness, 0, 0 };
		_data.HumanProfile = { s.humanProfileBlurRadius * kGameUnitsPerMillimetre * 0.5f, s.humanProfileThickness, 0, 0 };
		_data.BurleySamples = s.burleySamples;
		// Burley always removes and reapplies the full albedo.
		_data.ScatterMode = s.ssMode == sss::kSeparable ?
		                        static_cast<std::uint32_t>(std::clamp(s.scatterMode, static_cast<int>(sss::kPreScatter), static_cast<int>(sss::kPreAndPostScatter))) :
		                        static_cast<std::uint32_t>(sss::kPostScatter);
		_data.MeanFreePathBase = { s.meanFreePathBase[0], s.meanFreePathBase[1], s.meanFreePathBase[2], s.meanFreePathBase[3] };
		_data.MeanFreePathHuman = { s.meanFreePathHuman[0], s.meanFreePathHuman[1], s.meanFreePathHuman[2], s.meanFreePathHuman[3] };
		_data.DispatchOrigin = { a_rect.x0, a_rect.y0 };
		_constants->Update(_data);
	}

	void SubsurfaceScattering::ApplyNativeControls()
	{
		BindSkinShading();
		const auto controls = cs::engine::GetNativeSubsurfaceControls();
		if (!controls)
			return;
		// A feature that cannot dispatch must leave the native pipeline stock.
		if (!CanRun()) {
			RestoreNativeControls();
			return;
		}
		if (!_native)
			_native = NativeSnapshot{ controls->screenSpaceSubsurfaceScatteringEnabled, controls->characterLightEnabled,
				controls->characterLightParams.r, controls->characterLightParams.g };
		// FO4: the t15 hook needs the native flag, which adds a second composite pass.
		controls->screenSpaceSubsurfaceScatteringEnabled = SkinDrawnThisFrame();
		controls->characterLightEnabled = _settings.enableCharacterLighting;
		if (_settings.enableCharacterLighting) {
			// FO4: DFLight reads only the rim (x) and fill (y) character light lanes.
			controls->characterLightParams.r = _native->rim * _settings.characterLightingStrength;
			controls->characterLightParams.g = _native->fill * _settings.characterLightingStrength;
		}
		_nativeApplied = true;
	}

	void SubsurfaceScattering::RestoreNativeControls() noexcept
	{
		const auto controls = cs::engine::GetNativeSubsurfaceControls();
		if (controls && _native) {
			controls->screenSpaceSubsurfaceScatteringEnabled = _native->screenSpaceSubsurfaceScattering;
			controls->characterLightEnabled = _native->characterLight;
			controls->characterLightParams.r = _native->rim;
			controls->characterLightParams.g = _native->fill;
		}
		_native.reset();
		_nativeApplied = false;
	}

	void SubsurfaceScattering::UpdateConsumer(bool a_produced)
	{
		// Forcing the native flag on must not blur skin the user's INI left unblurred.
		const ConsumerCB data{ .Produced = a_produced, .NativeDisabled = _native && !_native->screenSpaceSubsurfaceScattering };
		if (_consumerData == data)
			return;
		_consumer->Update(data);
		_consumerData = data;
	}

	void SubsurfaceScattering::OnLightingRenderPasses(const cs::engine::LightingRenderPassesCall& a_call, const RE::BSShaderProperty::RenderPassArray* a_passes) noexcept
	{
		namespace pt = cs::engine::prepass_technique;
		auto* self = GetSingleton();
		const auto* accumulator = a_call.accumulator;
		if (!a_passes || !a_call.geometry || !accumulator || accumulator->renderMode != RE::BSShaderManager::etRenderMode::kDeferredGBuffer || !self->CanRun())
			return;
		static const auto prepassVtable = REL::Relocation<std::uintptr_t>{ RE::VTABLE::BSDFPrePassShader[0] }.address();
		// FO4: skin replays from command buffers; bound it from the pass list.
		bool skin = false;
		for (const auto* pass = a_passes->passList; pass && !skin; pass = pass->propertyNext)
			skin = pass->passEnum != UINT32_MAX && (pass->passEnum & (pt::kSkinTint | pt::kFace)) && pass->shader &&
			       *reinterpret_cast<const std::uintptr_t*>(pass->shader) == prepassVtable;
		if (!skin)
			return;
		self->_skinFrame.store(cs::engine::GetFrameCount(), std::memory_order_relaxed);
		// FO4: Prepare masks out first-person skin, so it never needs a dispatch.
		if (accumulator->firstPerson || !cs::engine::IsWorldAccumulator(accumulator))
			return;
		const auto& bound = a_call.geometry->worldBound;
		// A fixed, empty or non-finite bound may miss the skin; go full screen.
		if (a_call.geometry->HasFlag(RE::NiAVObject::Flag::kFixedWorldBound) || !(bound.fRadius > 0.0f) || !std::isfinite(bound.fRadius + bound.center.x + bound.center.y + bound.center.z))
			self->_skinFullScreen.store(true, std::memory_order_relaxed);
		const auto index = self->_skinBoundCount.fetch_add(1, std::memory_order_relaxed);
		if (index < kMaxSkinBounds)
			self->_skinBounds[index] = { { bound.center.x, bound.center.y, bound.center.z }, bound.fRadius };
	}

	render::PixelRect SubsurfaceScattering::ResolveSkinRect()
	{
		// Overflow keeps counting, so a full buffer widens to the whole frame.
		const auto count = _skinBoundCount.exchange(0, std::memory_order_relaxed);
		const bool fullScreen = _skinFullScreen.exchange(false, std::memory_order_relaxed);
		if (!count)
			return {};
		const auto extent = cs::render::GetRenderResolution().render;
		const auto full = cs::render::PixelRect::Full(extent);
		const auto camera = cs::engine::GetCapturedWorldCameraRecord(cs::engine::GetFrameCount());
		if (!camera || !extent.IsValid() || count > kMaxSkinBounds || fullScreen)
			return full;
		// Separable taps reach 3 mm per unit of blur radius past the skin.
		const float reach = _settings.ssMode == sss::kSeparable ? 3.0f * kGameUnitsPerMillimetre * (std::max)(_settings.baseProfileBlurRadius, _settings.humanProfileBlurRadius) : 0.0f;
		cs::render::PixelRect rect;
		for (std::uint32_t i = 0; i < count; ++i) {
			const auto& bound = _skinBounds[i];
			const auto projected = cs::engine::ProjectSphereToPixelRect(*camera, bound.center, bound.radius + reach, extent);
			if (!projected)
				return full;
			rect.Union(*projected);
		}
		return rect;
	}

	void SubsurfaceScattering::OnPreDeferredComposite()
	{
		_produced = false;
		if (!_skinRect.IsEmpty())
			_lastSkinRect = _skinRect;
		_skinRect = ResolveSkinRect();
		_skinRectPixels.store(_skinRect.Width() * _skinRect.Height(), std::memory_order_relaxed);
		auto* context = cs::engine::GetImmediateContext();
		if (!context || !_consumer)
			return;
		// Every frame starts on the stock blur; the dispatch opts out of it.
		UpdateConsumer(false);
		auto* cb = _consumer->CB();
		cs::engine::BindFrameConstantBuffers(context, cs::engine::ShaderStage::kPixel, cs::render::kSssConsumerSlot.first, 1, &cb);
	}

	void SubsurfaceScattering::OnPreSecondDeferredComposite()
	{
		auto* context = cs::engine::GetImmediateContext();
		if (!CanRun() || !context || !_consumer ||
			!_prepare || !_extract || !_extractBurley || !_horizontal || !_vertical || !_burley)
			return;
		// Upstream dispatches only on frames that drew skin.
		if (_skinRect.IsEmpty()) {
			_skippedFrames.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		const auto camera = cs::engine::GetCapturedWorldCameraRecord(cs::engine::GetFrameCount());
		auto* depth = cs::render::GetCanonicalSceneDepthSRV();
		// FO4: raw depth marks first-person pixels, which canonical depth cannot.
		auto* rawDepth = cs::engine::GetSceneDepthSRV();
		auto* normals = cs::engine::GetRenderTargetSRV(RT::kGBufferNormal);
		// FO4: GBufferAmbient carries the material class in its alpha.
		auto* material = cs::engine::GetRenderTargetSRV(RT::kGBufferAmbient);
		auto* albedo = cs::engine::GetRenderTargetSRV(RT::kGBufferAlbedoSpecular);
		auto* profile = _profileTarget ? cs::engine::GetPrepassExtraTargetSRV(*_profileTarget) : nullptr;
		auto* color = cs::engine::GetRenderTargetSRV(RT::kMainCopy);
		auto* colorUAV = cs::engine::GetRenderTargetUAV(RT::kMainCopy);
		auto* colorTexture = cs::engine::GetRenderTargetTexture(RT::kMainCopy);
		if (!camera || !depth || !rawDepth || !normals || !material || !albedo || !profile || !color || !colorUAV || !colorTexture ||
			!cs::render::IsSharedDataReady() || !EnsureResources(colorTexture))
			return;
		auto& t = _textures;
		const UINT width = _skinRect.Width();
		const UINT height = _skinRect.Height();
		try {
			UpdateConstants(*camera, _skinRect);
			// FO4: the main copy is the second composite's t10; blur it in place.
			cs::engine::ComputeOMScope scope(context, 8, 2, 6, 2);
			cs::render::ScopedComputeSharedDataBinding substrate(context);
			auto* sampler = cs::render::GetPointClampSampler();
			context->CSSetSamplers(0, 1, &sampler);
			auto* constants = _constants->CB();
			context->CSSetConstantBuffers(cs::render::kSssConstantsSlot.first, 1, &constants);
			ComputePasses pass(context);
			cs::render::annotation::ScopedEvent dispatch("SubsurfaceScattering::Dispatch", false);
			const bool separable = _settings.ssMode == sss::kSeparable;
			// Separable reads albedo off skin; Prepare writes it only under the mask.
			auto* scatterAlbedo = separable ? albedo : t.albedo->srv.get();
			const auto scatter = [&](ID3D11ComputeShader* a_shader, ID3D11ShaderResourceView* a_input,
									 ID3D11UnorderedAccessView* a_output, const char* a_name) {
				pass.Run(a_shader, { a_input, depth, t.mask->srv.get(), scatterAlbedo, t.normal->srv.get() },
					{ a_output }, width, height, 8, a_name);
			};
			// The passes below touch only the rect; the mask must read zero beyond it.
			constexpr float kClear[4]{};
			context->ClearUnorderedAccessViewFloat(t.mask->uav.get(), kClear);
			// Keeps the preview free of stale texels beyond the rect.
			if (_preview == Preview::kDiffuse)
				context->ClearUnorderedAccessViewFloat(t.diffuseNoAlbedo->uav.get(), kClear);
			pass.Run(_prepare.get(), { normals, material, albedo, rawDepth, profile },
				{ t.mask->uav.get(), t.normal->uav.get(), t.albedo->uav.get() }, width, height, 8, "SubsurfaceScattering::Prepare");
			pass.Run(separable ? _extract.get() : _extractBurley.get(), { color, nullptr, separable ? nullptr : t.mask->srv.get(), scatterAlbedo },
				{ t.diffuseNoAlbedo->uav.get() }, width, height, 8, "SubsurfaceScattering::DiffuseExtraction");
			const bool transmit = TransmissionOn() && _thicknessWrittenFrame == cs::engine::GetFrameCount() && _thickness && _transmissionCS && _transmissionCB;
			TransmissionCB transmissionData{};
			// Smooth what is left of the shadow map's texels (the diagnostics view stays raw).
			if (_thicknessWrittenFrame == cs::engine::GetFrameCount() && _thickness && _blurHCS && _blurVCS && _transmissionCB && _fullscreenView.load() != 5u) {
				if (!_thicknessTemp || _thicknessTemp->desc.Width != _thickness->desc.Width || _thicknessTemp->desc.Height != _thickness->desc.Height)
					_thicknessTemp = CreateComputeTexture(_thickness->desc.Width, _thickness->desc.Height, DXGI_FORMAT_R16G16B16A16_FLOAT, "SubsurfaceScattering/TransmittanceBlur");
				transmissionData.Params = { 0.0f, 0.0f, 2.0f / 14.28f, 0.0f };
				transmissionData.Origin[0] = _skinRect.x0;
				transmissionData.Origin[1] = _skinRect.y0;
				_transmissionCB->Update(transmissionData);
				auto* buffer = _transmissionCB->CB();
				context->CSSetConstantBuffers(cs::render::kSkinTransmissionConstantsSlot.first, 1, &buffer);
				pass.Run(_blurHCS.get(), { _thickness->srv.get(), t.mask->srv.get(), rawDepth }, { _thicknessTemp->uav.get() }, width, height, 8, "SubsurfaceScattering::TransmissionBlurH");
				pass.Run(_blurVCS.get(), { _thicknessTemp->srv.get(), t.mask->srv.get(), rawDepth }, { _thickness->uav.get() }, width, height, 8, "SubsurfaceScattering::TransmissionBlurV");
			}
			if (transmit) {
				transmissionData.Params = { _settings.transmissionStrength, 0.0f, 0.0f, 0.0f };
				transmissionData.Origin[0] = _skinRect.x0;
				transmissionData.Origin[1] = _skinRect.y0;
				_transmissionCB->Update(transmissionData);
				auto* buffer = _transmissionCB->CB();
				context->CSSetConstantBuffers(cs::render::kSkinTransmissionConstantsSlot.first, 1, &buffer);
				pass.Run(_transmissionCS.get(), { _thickness->srv.get(), t.mask->srv.get() },
					{ t.diffuseNoAlbedo->uav.get() }, width, height, 8, "SubsurfaceScattering::Transmission");
				_transmissionRuns.fetch_add(1, std::memory_order_relaxed);
			}
			if (separable) {
				if (!t.horizontal)
					t.horizontal = CreateComputeTexture(t.width, t.height, t.format, "SubsurfaceScattering/BlurHorizontalTemp");
				scatter(_horizontal.get(), t.diffuseNoAlbedo->srv.get(), t.horizontal->uav.get(), "SubsurfaceScattering::HorizontalBlur");
				scatter(_vertical.get(), t.horizontal->srv.get(), colorUAV, "SubsurfaceScattering::VerticalBlur");
			} else {
				scatter(_burley.get(), t.diffuseNoAlbedo->srv.get(), colorUAV, "SubsurfaceScattering::Burley");
			}
			// Thickness view (debug 4): drawn over the skin once it is final.
			if ((_fullscreenView.load() == 4u || _fullscreenView.load() == 5u) && _thickness && _transmissionDebugCS && _transmissionCB) {
				transmissionData.Params.y = _fullscreenView.load() == 5u ? 1.0f : 0.0f;
				transmissionData.Origin[0] = _skinRect.x0;
				transmissionData.Origin[1] = _skinRect.y0;
				_transmissionCB->Update(transmissionData);
				auto* buffer = _transmissionCB->CB();
				context->CSSetConstantBuffers(cs::render::kSkinTransmissionConstantsSlot.first, 1, &buffer);
				if (_thicknessWrittenFrame != cs::engine::GetFrameCount()) {
					// No focus map this frame: show every skin pixel as uncovered.
					constexpr float kUncovered[4]{};
					context->ClearUnorderedAccessViewFloat(_thickness->uav.get(), kUncovered);
				}
				pass.Run(_transmissionDebugCS.get(), { _thickness->srv.get(), t.mask->srv.get() },
					{ colorUAV }, width, height, 8, "SubsurfaceScattering::ThicknessView");
			}
			_lastMode = static_cast<std::uint8_t>(_settings.ssMode);
		} catch (const std::exception& e) {
			CS_LOG_EVERY_MS(L, 2000, spdlog::level::err, "Subsurface Scattering dispatch failed: {}", e.what());
			return;
		}
		// UAV write unbound the main copy behind engine t10/t3 shadow state.
		cs::engine::ResubmitPixelShaderResource(color);
		// The second composite's proxy copy predates this write.
		cs::render::TemporalRenderer::GetSingleton()->InvalidateProxy(RT::kMainCopy);
		++_dispatches;
		_produced = true;
		UpdateConsumer(true);
	}

	namespace
	{
		// d'Eon and Luebke 2007 skin diffusion profile: six Gaussians (variance in mm^2) with RGB weights.
		constexpr std::array<float, 6> kSkinVariance{ 0.0064f, 0.0484f, 0.187f, 0.567f, 1.99f, 7.41f };
		constexpr std::array<std::array<float, 3>, 6> kSkinWeight{ { { 0.233f, 0.455f, 0.649f }, { 0.100f, 0.336f, 0.344f },
			{ 0.118f, 0.198f, 0.0f }, { 0.113f, 0.007f, 0.007f }, { 0.358f, 0.004f, 0.0f }, { 0.078f, 0.0f, 0.0f } } };
		constexpr UINT kLutWidth = 128, kLutHeight = 64;
		// Matches the prepass and Skin.hlsli: v = curvature per game unit / kCurvatureMax.
		constexpr float kCurvatureMax = 2.0f;
		constexpr float kMillimetresPerUnit = 14.28f;
		constexpr float kPi = 3.14159265358979f;

		// The profile across the terminator: each Gaussian's 1D marginal, so every lobe keeps its surface energy.
		// Penner's slice of the 2D profile weights a lobe by 1 / sigma and under-weights the wide red lobes about 4x.
		std::array<float, 3> SkinProfileMarginal(float a_r)
		{
			std::array<float, 3> sum{};
			for (std::size_t i = 0; i < kSkinVariance.size(); ++i) {
				const float g = std::exp(-a_r * a_r / (2.0f * kSkinVariance[i])) / std::sqrt(2.0f * kPi * kSkinVariance[i]);
				for (std::size_t c = 0; c < 3; ++c)
					sum[c] += kSkinWeight[i][c] * g;
			}
			return sum;
		}
	}

	// Penner 2011 pre-integrated skin: diffuse on a sphere of radius 1/curvature, convolved with the skin profile
	// along the arc through the terminator.
	void SubsurfaceScattering::BuildPreintegratedLut(float a_scatter)
	{
		auto* device = cs::engine::GetDevice();
		if (!device)
			return;
		const float scatter = std::clamp(a_scatter, 0.25f, 4.0f);
		std::vector<DirectX::PackedVector::XMHALF4> texels(kLutWidth * kLutHeight);
		constexpr int kSteps = 256;
		for (UINT y = 0; y < kLutHeight; ++y) {
			const float curvature = (y + 0.5f) / kLutHeight * kCurvatureMax;
			// Sphere radius in mm; a wider scatter setting shrinks the effective radius.
			const float radius = kMillimetresPerUnit / curvature / scatter;
			// The profile is negligible past about 12 mm, so integrate that arc or the whole circle.
			const float halfAngle = (std::min)(kPi, 12.0f / radius);
			for (UINT x = 0; x < kLutWidth; ++x) {
				const float theta = std::acos((x + 0.5f) / kLutWidth * 2.0f - 1.0f);
				std::array<float, 3> num{}, den{};
				for (int s = 0; s < kSteps; ++s) {
					const float a = -halfAngle + (s + 0.5f) * (2.0f * halfAngle / kSteps);
					const auto p = SkinProfileMarginal(2.0f * radius * std::sin(std::abs(a) * 0.5f));
					const float light = (std::max)(std::cos(theta + a), 0.0f);
					for (int c = 0; c < 3; ++c) {
						num[c] += light * p[c];
						den[c] += p[c];
					}
				}
				texels[y * kLutWidth + x] = DirectX::PackedVector::XMHALF4(num[0] / (std::max)(den[0], 1e-12f),
					num[1] / (std::max)(den[1], 1e-12f), num[2] / (std::max)(den[2], 1e-12f), 1.0f);
			}
		}
		const D3D11_TEXTURE2D_DESC desc{ kLutWidth, kLutHeight, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, { 1, 0 },
			D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
		const D3D11_SUBRESOURCE_DATA data{ texels.data(), static_cast<UINT>(kLutWidth * sizeof(DirectX::PackedVector::XMHALF4)), 0 };
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		if (FAILED(device->CreateTexture2D(&desc, &data, texture.put())) ||
			FAILED(device->CreateShaderResourceView(texture.get(), nullptr, srv.put()))) {
			L->error("Skin: pre-integrated terminator lookup creation failed");
			return;
		}
		_lut = std::move(texture);
		_lutSRV = std::move(srv);
		_lutScatter = a_scatter;
	}

	// Curvature (the prepass profile target) and the lookup for the light passes, bound before deferred lights.
	void SubsurfaceScattering::BindSkinShading()
	{
		auto* context = cs::engine::GetImmediateContext();
		if (!context)
			return;
		ID3D11ShaderResourceView* views[2]{};
		if (CanRun() && _settings.skinShading) {
			if (_lutScatter != _settings.preintegratedScatter)
				BuildPreintegratedLut(_settings.preintegratedScatter);
			views[0] = _profileTarget ? cs::engine::GetPrepassExtraTargetSRV(*_profileTarget) : nullptr;
			views[1] = _lutSRV.get();
		}
		cs::engine::BindFrameShaderResources(context, cs::engine::ShaderStage::kPixel, cs::render::kSkinShadingSlot.first, 2, views);
	}

	// Face micro relief from a tiling tangent-space normal (RG = XY): Data\Shaders\FO4\Skin\SkinMicroNormal.dds,
	// which a user may replace with a scan they own. Its mip 0 slope variance drives the distant gloss compensation.
	// Without the file the relief stays off.
	void SubsurfaceScattering::BuildMicroNormal(ID3D11Device* a_device)
	{
		_microSRV = nullptr;
		const auto variance = [](const DirectX::Image& a_image) {
			double sum = 0.0;
			std::size_t count = 0;
			for (std::size_t y = 0; y < a_image.height; y += 2) {
				for (std::size_t x = 0; x < a_image.width; x += 2) {
					const std::uint8_t* texel = a_image.pixels + y * a_image.rowPitch + x * 4;
					const float nx = texel[0] / 127.5f - 1.0f, ny = texel[1] / 127.5f - 1.0f;
					const float nz2 = (std::max)(1.0f - nx * nx - ny * ny, 1e-4f);
					sum += (nx * nx + ny * ny) / nz2;
					++count;
				}
			}
			return count ? static_cast<float>(sum / count) : 0.0f;
		};

		DirectX::ScratchImage loaded;
		DirectX::TexMetadata metadata{};
		// A user scan (_User) wins over the shipped normal.
		const wchar_t* path = L"Data\\Shaders\\FO4\\Skin\\SkinMicroNormal_User.dds";
		HRESULT read = DirectX::LoadFromDDSFile(path, DirectX::DDS_FLAGS_NONE, &metadata, loaded);
		if (FAILED(read)) {
			path = L"Data\\Shaders\\FO4\\Skin\\SkinMicroNormal.dds";
			read = DirectX::LoadFromDDSFile(path, DirectX::DDS_FLAGS_NONE, &metadata, loaded);
		}
		if (SUCCEEDED(read) && metadata.dimension == DirectX::TEX_DIMENSION_TEXTURE2D && metadata.arraySize == 1) {
			DirectX::ScratchImage rgba;
			const DirectX::Image* top = loaded.GetImage(0, 0, 0);
			HRESULT converted = E_FAIL;
			if (DirectX::IsCompressed(metadata.format))
				converted = DirectX::Decompress(*top, DXGI_FORMAT_R8G8B8A8_UNORM, rgba);
			else if (metadata.format == DXGI_FORMAT_R8G8B8A8_UNORM)
				converted = rgba.InitializeFromImage(*top);  // Convert rejects an unchanged format.
			else
				converted = DirectX::Convert(*top, DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, rgba);
			DirectX::ScratchImage mipped;
			const DirectX::ScratchImage* source = &loaded;
			if (metadata.mipLevels <= 1 && SUCCEEDED(converted) &&
				SUCCEEDED(DirectX::GenerateMipMaps(*rgba.GetImage(0, 0, 0), DirectX::TEX_FILTER_BOX, 0, mipped)))
				source = &mipped;
			if (SUCCEEDED(converted) &&
				SUCCEEDED(DirectX::CreateShaderResourceView(a_device, source->GetImages(), source->GetImageCount(), source->GetMetadata(), _microSRV.put()))) {
				_microVariance = variance(*rgba.GetImage(0, 0, 0));
				_microSize = static_cast<float>(metadata.width);
				L->info("Skin micro relief: {} {}x{}, slope variance {:.3f}", std::filesystem::path(path).filename().string(), metadata.width, metadata.height, _microVariance);
				return;
			}
			L->warn("Skin micro relief: {} (DXGI format {}) could not be used; the relief stays off", std::filesystem::path(path).filename().string(), static_cast<int>(metadata.format));
			return;
		}
		L->info("Skin micro relief: no Data\\Shaders\\FO4\\Skin\\SkinMicroNormal.dds; the relief stays off");
	}

	// After the prepass and canonical depth: focus maps rendered from here on can be measured.
	// Thickness targets allocate and clear lazily inside MeasureFocusMap so frames with no focus shadows pay zero VRAM/GPU cost.
	void SubsurfaceScattering::OnPostDeferredPrePass()
	{
		LogTransmission();
		if (!TransmissionOn() || !_thicknessCS)
			return;
		_thicknessFrame = cs::engine::GetFrameCount();
		_thicknessClearedFrame = UINT32_MAX;
	}

	ID3D11ShaderResourceView* SubsurfaceScattering::FocusShadowView(ID3D11Texture2D* a_texture)
	{
		if (_focusTexture.get() == a_texture && _focusSRV)
			return _focusSRV.get();
		_focusTexture = nullptr;
		_focusSRV = nullptr;
		D3D11_TEXTURE2D_DESC desc{};
		a_texture->GetDesc(&desc);
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		switch (desc.Format) {
		case DXGI_FORMAT_R16_TYPELESS:
			format = DXGI_FORMAT_R16_UNORM;
			break;
		case DXGI_FORMAT_R32_TYPELESS:
			format = DXGI_FORMAT_R32_FLOAT;
			break;
		case DXGI_FORMAT_R24G8_TYPELESS:
			format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
			break;
		default:
			break;
		}
		auto* device = cs::engine::GetDevice();
		if (format == DXGI_FORMAT_UNKNOWN || !device || !(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) || desc.SampleDesc.Count != 1)
			return nullptr;
		const D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{
			.Format = format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY,
			.Texture2DArray = { .MostDetailedMip = 0, .MipLevels = 1, .FirstArraySlice = 0, .ArraySize = desc.ArraySize }
		};
		if (FAILED(device->CreateShaderResourceView(a_texture, &srvDesc, _focusSRV.put())))
			return nullptr;
		_focusTexture.copy_from(a_texture);
		L->info("Skin transmission: focus shadow array {}x{}x{} DXGI {}", desc.Width, desc.Height, desc.ArraySize, static_cast<int>(desc.Format));
		return _focusSRV.get();
	}

	// Every directional shadow render; all but the main sun's cascades (mask 7) are focus maps of nearby actors.
	void SubsurfaceScattering::OnDirectionalShadowRendered(RE::BSShadowDirectionalLight& a_light, std::uint32_t a_mask)
	{
		if (!TransmissionOn() || !_thicknessCS || !_thicknessCB)
			return;
		const auto* scene = cs::engine::GetWorldShadowSceneNode();
		constexpr std::uint32_t kMainSunMask = 7;
		if (scene && scene->directionalShadowLight == &a_light && a_mask == kMainSunMask)
			return;
		MeasureFocusMap(a_light, a_mask);
	}

	void SubsurfaceScattering::MeasureFocusMap(const RE::BSShadowLight& a_light, std::uint32_t a_mask)
	{
		if (!TransmissionOn() || !_thicknessCS || !_thicknessCB)
			return;
		_focusRenders.fetch_add(1, std::memory_order_relaxed);
		const auto frame = cs::engine::GetFrameCount();
		if (_thicknessFrame != frame) {
			_focusEarly.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		auto* normalTex = cs::engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kGBufferNormal);
		if (!normalTex) {
			_focusRejected.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		D3D11_TEXTURE2D_DESC normalDesc{};
		normalTex->GetDesc(&normalDesc);
		const RE::BSShadowLight& light = a_light;
		auto* context = cs::engine::GetImmediateContext();
		const auto camera = cs::engine::GetCapturedWorldCameraRecord(frame);
		if (!context || !camera || light.shadowMapCount == 0 || !light.shadowMapData) {
			_focusRejected.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		const auto& map = light.shadowMapData[0];
		if (map.depthStencilTarget >= static_cast<std::uint32_t>(RE::BSGraphics::DepthStencilTargetID::kCount)) {
			_focusRejected.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		auto* texture = cs::engine::GetDepthStencilTexture(static_cast<RE::BSGraphics::DepthStencilTargetID>(map.depthStencilTarget));
		auto* shadowSRV = texture ? FocusShadowView(texture) : nullptr;
		auto* normal = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferNormal);
		auto* material = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferAmbient);
		auto* rawDepth = cs::engine::GetSceneDepthSRV();
		if (!shadowSRV || !normal || !material || !rawDepth) {
			_focusRejected.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		D3D11_TEXTURE2D_DESC shadowDesc{};
		texture->GetDesc(&shadowDesc);
		if (map.arraySlice >= shadowDesc.ArraySize) {
			_focusRejected.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		// Depth is linear along the light (orthographic): the z column's gradient is depth per game unit.
		const auto& w = map.worldToShadow;
		const float gradient = std::sqrt(w[0][2] * w[0][2] + w[1][2] * w[1][2] + w[2][2] * w[2][2]);
		if (!std::isfinite(gradient) || gradient <= 0.0f) {
			_focusRejected.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		auto* albedo = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferAlbedoSpecular);
		if (!albedo) {
			_focusRejected.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		ThicknessCB data{};
		static_assert(sizeof(map.worldToShadow) == sizeof(data.WorldToShadow));
		std::memcpy(&data.WorldToShadow, map.worldToShadow, sizeof(map.worldToShadow));
		constexpr float kUnitsPerMillimetre = 1.0f / 14.28f;
		const float width = static_cast<float>(shadowDesc.Width), height = static_cast<float>(shadowDesc.Height);
		// The u column's length is UV per game unit; depth grows away from the light along the z column.
		const float uGradient = std::sqrt(w[0][0] * w[0][0] + w[1][0] * w[1][0] + w[2][0] * w[2][0]);
		const float texelUnits = 1.0f / (uGradient * width);
		const float spread = _settings.transmissionSpread * kUnitsPerMillimetre;
		data.ShadowParams = { static_cast<float>(map.arraySlice), 1.0f / gradient, _settings.transmissionInset * kUnitsPerMillimetre, spread / texelUnits };
		// Viewport: left, right, top, bottom with y up from the texture's bottom edge; the matrix's UV is top-down.
		const auto [u0, u1] = std::minmax(map.viewport[0], map.viewport[1]);
		const auto [y0, y1] = std::minmax(map.viewport[2], map.viewport[3]);
		data.ViewportUV = { u0 / width, u1 / width, 1.0f - y1 / height, 1.0f - y0 / height };
		data.LightDir = { -w[0][2] / gradient, -w[1][2] / gradient, -w[2][2] / gradient, texelUnits };
		{
			// Test tooling reads this: the heading that faces the sun (0 north, 90 east) and its elevation.
			constexpr float kDegrees = 57.2957795f;
			const float heading = std::fmod(std::atan2(data.LightDir.x, data.LightDir.y) * kDegrees + 360.0f, 360.0f);
			const float elevation = std::asin(std::clamp(data.LightDir.z, -1.0f, 1.0f)) * kDegrees;
			if (std::abs(heading - _loggedSunHeading) > 2.0f || std::abs(elevation - _loggedSunElevation) > 2.0f) {
				_loggedSunHeading = heading;
				_loggedSunElevation = elevation;
				L->info("Skin transmission: sun heading {:.1f} elevation {:.1f}", heading, elevation);
			}
		}
		// Burley scattering distance per unit of measured path: the transmission colour times its distance.
		const auto& tint = _settings.transmissionColor;
		const float distance = _settings.transmissionDistance * kUnitsPerMillimetre / (std::max)(_settings.transmissionThickness, 0.01f);
		data.ScatterDistance = { (std::max)(tint[0], 0.01f) * distance, (std::max)(tint[1], 0.01f) * distance, (std::max)(tint[2], 0.01f) * distance, spread };
		const bool env = _envFrame == frame && _envCopy && _envUnitsPerDepth > 0.0f;
		if (env) {
			data.EnvWorldToShadow = _envMatrix;
			// About two centimetres of bias: the cascade's texels are several millimetres wide.
			data.EnvParams = { static_cast<float>(_envOrigin[0]), static_cast<float>(_envOrigin[1]), 1.0f, 1.5f / _envUnitsPerDepth };
			data.EnvSize = { static_cast<float>(_envFullSize[0]), static_cast<float>(_envFullSize[1]), static_cast<float>(_envCopySize[0]), static_cast<float>(_envCopySize[1]) };
		}
		// View 5: path, entry cosine and visibility instead of transmittance.
		data.EnvLift = { 2.0f, _fullscreenView.load() == 5u ? 1.0f : 0.0f, 0.0f, 0.0f };
		data.ShadowSize[0] = shadowDesc.Width;
		data.ShadowSize[1] = shadowDesc.Height;
		// Only the casters' screen rect: each focus map follows one actor (sized to active render resolution).
		const auto renderExt = cs::render::GetRenderResolution().render;
		const UINT thickW = renderExt.IsValid() ? (std::min)(renderExt.width, normalDesc.Width) : normalDesc.Width;
		const UINT thickH = renderExt.IsValid() ? (std::min)(renderExt.height, normalDesc.Height) : normalDesc.Height;
		const cs::render::Extent extent{ thickW, thickH };
		cs::render::PixelRect rect;
		bool full = light.shadowCasters.empty();
		for (const auto& caster : light.shadowCasters) {
			if (!caster)
				continue;
			const auto& bound = caster->worldBound;
			const auto projected = cs::engine::ProjectSphereToPixelRect(*camera, { bound.center.x, bound.center.y, bound.center.z }, bound.fRadius, extent);
			if (!projected) {
				full = true;
				break;
			}
			rect.Union(*projected);
		}
		if (full)
			rect = cs::render::PixelRect::Full(extent);
		// Focus frustum maps list no casters: the previous frame's skin rect, widened, bounds the actor.
		if (light.shadowCasters.empty() && !_lastSkinRect.IsEmpty()) {
			constexpr std::uint32_t kMargin = 64;
			rect = { _lastSkinRect.x0 > kMargin ? _lastSkinRect.x0 - kMargin : 0, _lastSkinRect.y0 > kMargin ? _lastSkinRect.y0 - kMargin : 0,
				(std::min)(_lastSkinRect.x1 + kMargin, extent.width), (std::min)(_lastSkinRect.y1 + kMargin, extent.height) };
		}
		if (rect.IsEmpty())
			return;
		try {
			if (!_thickness || _thickness->desc.Width != thickW || _thickness->desc.Height != thickH)
				_thickness = CreateComputeTexture(thickW, thickH, DXGI_FORMAT_R16G16B16A16_FLOAT, "SubsurfaceScattering/Transmittance");
		} catch (const std::exception& e) {
			CS_LOG_EVERY_MS(L, 5000, spdlog::level::err, "Skin transmission: thickness texture failed: {}", e.what());
			return;
		}
		if (_thicknessClearedFrame != frame) {
			constexpr float kUncovered[4]{};
			context->ClearUnorderedAccessViewFloat(_thickness->uav.get(), kUncovered);
			_thicknessClearedFrame = frame;
		}
		data.Origin[0] = rect.x0;
		data.Origin[1] = rect.y0;
		_thicknessCB->Update(data);
		{
			cs::engine::ComputeOMScope scope(context, 6, 1, 1, 1);
			cs::render::ScopedComputeSharedDataBinding shared(context);
			auto* buffer = _thicknessCB->CB();
			context->CSSetConstantBuffers(cs::render::kSkinTransmissionConstantsSlot.first, 1, &buffer);
			cs::render::ComputePasses pass(context);
			pass.Run(_thicknessCS.get(), { normal, material, rawDepth, shadowSRV, env ? _envCopy->srv.get() : nullptr, albedo }, { _thickness->uav.get() },
				rect.Width(), rect.Height(), 8, "SubsurfaceScattering::Thickness");
		}
		_thicknessWrittenFrame = frame;
		_focusUsed.fetch_add(1, std::memory_order_relaxed);
		if (_focusInfo.empty() || (frame % 300) == 0)
			_focusInfo = std::format("mask {} slice {} viewport [{},{},{},{}] of {}x{}x{}, {:.2f} mm/texel, kernel {:.1f} texels, {:.1f} units per depth, rect {}x{}, environment {}",
				a_mask, map.arraySlice, map.viewport[0], map.viewport[1], map.viewport[2], map.viewport[3], shadowDesc.Width, shadowDesc.Height,
				shadowDesc.ArraySize, texelUnits * 14.28f, spread / texelUnits, 1.0f / gradient, rect.Width(), rect.Height(), env ? _envInfo : std::string("off"));
	}

	// Right after the main sun's cascades render: copy the near cascade around the skin before the focus maps reuse the
	// array, so transmission can test entry points for environment shade (focus maps hold only actors).
	void SubsurfaceScattering::OnSunShadowRendered()
	{
		if (!TransmissionOn() || !_envCopyCS || !_envCopyCB)
			return;
		cs::engine::SunCascadeSnapshot snapshot;
		ID3D11ShaderResourceView* source = nullptr;
		const auto& sunState = cs::engine::GetSunShadowLightState();
		if (sunState.published && sunState.status == cs::engine::SunCascadeStatus::kOk && sunState.snapshot.count > 0) {
			snapshot = sunState.snapshot;
			source = cs::engine::GetSunCascadeArraySRV();
		} else if (cs::engine::TryGetSunCascades(snapshot) == cs::engine::SunCascadeStatus::kOk && snapshot.count > 0 && snapshot.texture) {
			source = FocusShadowView(snapshot.texture);
		} else {
			return;
		}
		auto* context = cs::engine::GetImmediateContext();
		const auto frame = cs::engine::GetFrameCount();
		const auto camera = cs::engine::GetCapturedWorldCameraRecord(frame);
		if (!context || !camera || !source)
			return;
		winrt::com_ptr<ID3D11Resource> srcRes;
		source->GetResource(srcRes.put());
		auto srcTex = srcRes.try_as<ID3D11Texture2D>();
		if (!srcTex)
			return;
		D3D11_TEXTURE2D_DESC desc{};
		srcTex->GetDesc(&desc);
		const auto& m = snapshot.worldToShadow[0];
		const float uGradient = std::sqrt(m._11 * m._11 + m._21 * m._21 + m._31 * m._31);
		const float zGradient = std::sqrt(m._13 * m._13 + m._23 * m._23 + m._33 * m._33);
		if (!(uGradient > 0.0f) || !(zGradient > 0.0f))
			return;
		const float width = static_cast<float>(desc.Width), height = static_cast<float>(desc.Height);
		// Skin bounds near the camera (focus shadows reach 450 units), in cascade texels.
		const auto count = (std::min)(_skinBoundCount.load(std::memory_order_relaxed), kMaxSkinBounds);
		float x0 = width, y0 = height, x1 = 0.0f, y1 = 0.0f, nearest = 1e30f;
		float nx0 = 0.0f, ny0 = 0.0f, nx1 = 0.0f, ny1 = 0.0f;
		for (std::uint32_t i = 0; i < count; ++i) {
			const auto& b = _skinBounds[i];
			const float dx = b.center.x - camera->PosAdjust.x, dy = b.center.y - camera->PosAdjust.y, dz = b.center.z - camera->PosAdjust.z;
			const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
			if (distance > 900.0f)
				continue;
			const float u = (b.center.x * m._11 + b.center.y * m._21 + b.center.z * m._31 + m._41) * width;
			const float v = (b.center.x * m._12 + b.center.y * m._22 + b.center.z * m._32 + m._42) * height;
			const float r = b.radius * uGradient * width + 8.0f;
			x0 = (std::min)(x0, u - r);
			y0 = (std::min)(y0, v - r);
			x1 = (std::max)(x1, u + r);
			y1 = (std::max)(y1, v + r);
			if (distance < nearest) {
				nearest = distance;
				nx0 = u - r, ny0 = v - r, nx1 = u + r, ny1 = v + r;
			}
		}
		if (nearest >= 1e30f)
			return;
		constexpr float kMaxCopy = 2048.0f;
		if (x1 - x0 > kMaxCopy || y1 - y0 > kMaxCopy) {
			x0 = nx0, y0 = ny0, x1 = nx1, y1 = ny1;
		}
		const auto clampTo = [](float a_value, float a_max) { return static_cast<std::uint32_t>(std::clamp(a_value, 0.0f, a_max)); };
		const std::uint32_t bx0 = clampTo(std::floor(x0), width), by0 = clampTo(std::floor(y0), height);
		const std::uint32_t bx1 = (std::min)(clampTo(std::ceil(x1), width), bx0 + 2048u), by1 = (std::min)(clampTo(std::ceil(y1), height), by0 + 2048u);
		if (bx1 <= bx0 || by1 <= by0)
			return;
		try {
			if (!_envCopy)
				_envCopy = CreateComputeTexture(2048, 2048, DXGI_FORMAT_R16_UNORM, "SubsurfaceScattering/EnvironmentShadow");
		} catch (const std::exception& e) {
			CS_LOG_EVERY_MS(L, 5000, spdlog::level::err, "Skin transmission: environment shadow texture failed: {}", e.what());
			return;
		}
		EnvCopyCB copy{};
		copy.Box[0] = bx0, copy.Box[1] = by0, copy.Box[2] = bx1 - bx0, copy.Box[3] = by1 - by0;
		_envCopyCB->Update(copy);
		{
			cs::engine::ComputeOMScope scope(context, 1, 1, 1, 1);
			auto* buffer = _envCopyCB->CB();
			context->CSSetConstantBuffers(cs::render::kSkinTransmissionConstantsSlot.first, 1, &buffer);
			cs::render::ComputePasses pass(context);
			pass.Run(_envCopyCS.get(), { source }, { _envCopy->uav.get() }, copy.Box[2], copy.Box[3], 8, "SubsurfaceScattering::EnvironmentShadowCopy");
		}
		_envMatrix = m;
		_envOrigin[0] = bx0, _envOrigin[1] = by0;
		_envCopySize[0] = copy.Box[2], _envCopySize[1] = copy.Box[3];
		_envFullSize[0] = desc.Width, _envFullSize[1] = desc.Height;
		_envUnitsPerDepth = 1.0f / zGradient;
		_envFrame = frame;
		if (_envInfo.empty() || (frame % 300) == 0)
			_envInfo = std::format("cascade 0 {}x{} at {},{} of {}x{}, viewport [{},{},{},{}], {:.1f} mm/texel", copy.Box[2], copy.Box[3], bx0, by0, desc.Width, desc.Height,
				snapshot.viewport[0][0], snapshot.viewport[0][1], snapshot.viewport[0][2], snapshot.viewport[0][3], 14.28f / (uGradient * width));
	}

	void SubsurfaceScattering::LogTransmission()
	{
		const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
		if (now - _transmissionLogTick < 60000)
			return;
		_transmissionLogTick = now;
		const auto renders = _focusRenders.exchange(0), used = _focusUsed.exchange(0), early = _focusEarly.exchange(0), rejected = _focusRejected.exchange(0);
		const auto runs = _transmissionRuns.exchange(0);
		if (renders || runs)
			L->info("Skin transmission (60 s): {} focus renders, {} measured, {} before the prepass, {} rejected, {} transmission passes; last: {}",
				renders, used, early, rejected, runs, _focusInfo);
	}

	// Fallout 4's face tint region masks (the makeup and skin tone system), loaded through the engine so archives, loose
	// files and higher-resolution face packs all resolve, packed once into two RGBA targets in the head's UV layout.
	bool SubsurfaceScattering::BuildRegionMasks()
	{
		if (_regionsBuilt)
			return true;
		if (_regionsFailed || !_regionPackCS || !_regionCB)
			return false;
		static constexpr std::array<const char*, 8> kMasks{ "ForeheadMask", "NoseMask", "CheekMask", "EyesMask", "MouthMask", "LipColor1", "EarsMask", "NeckMask" };
		std::array<RE::NiPointer<RE::NiTexture>, 8> textures;
		std::array<ID3D11ShaderResourceView*, 8> views{};
		std::uint32_t size = 0;
		for (std::size_t i = 0; i < kMasks.size(); ++i) {
			for (const char* prefix : { "Actors\\Character\\Character Assets\\TintMasks\\", "Textures\\Actors\\Character\\Character Assets\\TintMasks\\" }) {
				const std::string path = std::string(prefix) + kMasks[i] + ".dds";
				RE::BSShaderManager::GetTexture(path.c_str(), true, textures[i], false, false, false);
				auto* renderer = textures[i] ? textures[i]->rendererTexture : nullptr;
				if (renderer && renderer->srView) {
					views[i] = reinterpret_cast<ID3D11ShaderResourceView*>(renderer->srView);
					D3D11_TEXTURE2D_DESC desc{};
					if (renderer->texture)
						reinterpret_cast<ID3D11Texture2D*>(renderer->texture)->GetDesc(&desc);
					size = (std::max)(size, desc.Width);
					break;
				}
			}
			if (!views[i]) {
				_regionsFailed = true;
				L->warn("Skin regions: {} could not be loaded; regional roughness stays off", kMasks[i]);
				return false;
			}
		}
		size = std::clamp(size, 256u, 1024u);
		auto* context = cs::engine::GetImmediateContext();
		if (!context)
			return false;
		try {
			_regionA = CreateComputeTexture(size, size, DXGI_FORMAT_R8G8B8A8_UNORM, "SubsurfaceScattering/RegionA");
			_regionB = CreateComputeTexture(size, size, DXGI_FORMAT_R8G8B8A8_UNORM, "SubsurfaceScattering/RegionB");
		} catch (const std::exception& e) {
			_regionsFailed = true;
			L->error("Skin regions: target creation failed: {}", e.what());
			return false;
		}
		RegionPackCB data{};
		data.Size[0] = data.Size[1] = size;
		_regionCB->Update(data);
		{
			cs::engine::ComputeOMScope scope(context, 8, 1, 2, 1);
			auto* buffer = _regionCB->CB();
			context->CSSetConstantBuffers(cs::render::kSkinTransmissionConstantsSlot.first, 1, &buffer);
			auto* sampler = cs::render::GetLinearClampSampler();
			context->CSSetSamplers(0, 1, &sampler);
			context->CSSetShaderResources(0, 8, views.data());
			ID3D11UnorderedAccessView* uavs[2]{ _regionA->uav.get(), _regionB->uav.get() };
			context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
			context->CSSetShader(_regionPackCS.get(), nullptr, 0);
			context->Dispatch((size + 7) / 8, (size + 7) / 8, 1);
		}
		_regionsBuilt = true;
		L->info("Skin regions: packed 8 face tint masks at {}x{}", size, size);
		return true;
	}

	// Before the deferred prepass, where face draws read it.
	void SubsurfaceScattering::BindSkinMicro()
	{
		auto* context = cs::engine::GetImmediateContext();
		if (!context)
			return;
		ID3D11ShaderResourceView* view = (CanRun() && _settings.skinShading && _settings.microStrength > 0.0f) ? _microSRV.get() : nullptr;
		cs::engine::BindFrameShaderResources(context, cs::engine::ShaderStage::kPixel, cs::render::kSkinMicroSlot.first, 1, &view);
		const bool regions = CanRun() && _settings.skinShading && _settings.regionStrength > 0.0f && (_regionsBuilt || BuildRegionMasks());
		ID3D11ShaderResourceView* regionViews[2]{ regions ? _regionA->srv.get() : nullptr, regions ? _regionB->srv.get() : nullptr };
		cs::engine::BindFrameShaderResources(context, cs::engine::ShaderStage::kPixel, cs::render::kSkinRegionSlot.first, 2, regionViews);
	}

	void SubsurfaceScattering::WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4)
	{
		const auto& s = _settings;
		const bool on = s.skinShading && CanRun();
		a_fo4.SkinParams0 = { on ? 1.0f : 0.0f, static_cast<float>(s.specularModel), s.rimLight, s.singleAlbedo ? 1.0f : 0.0f };
		a_fo4.SkinParams1 = { s.skinF0, s.lobe0Roughness, s.lobe1Roughness, s.lobeMix };
		a_fo4.SkinParams2 = { s.specularMapScale, s.specularMapInfluence, s.ambientSpecular, s.nativeBroadExponent };
		a_fo4.SkinParams3 = { (on && _lutSRV) ? s.preintegratedStrength : 0.0f, s.curvatureScale, s.nativeSharpExponent, s.nativeSharpShare };
		a_fo4.SkinParams4 = { (on && _microSRV) ? s.microStrength : 0.0f, s.microTiling, _microVariance, _microSize };
		a_fo4.SkinParams5 = { s.microBodyTiling, on ? s.specularAntialiasing : 0.0f, on ? s.sheenStrength : 0.0f, s.sheenRoughness };
		a_fo4.SkinParams6 = { s.sheenColor[0], s.sheenColor[1], s.sheenColor[2], on ? s.specularOcclusion : 0.0f };
		a_fo4.SkinParams7 = { (on && _regionsBuilt) ? s.regionStrength : 0.0f, on ? s.specularScale : 1.0f, on ? s.grazingFresnel : 0.0f, on ? s.grazingSoftness : 0.0f };
		a_fo4.SkinParams8 = { s.regionForehead, s.regionNose, s.regionCheeks, s.regionEyelids };
		a_fo4.SkinParams9 = { s.regionAroundMouth, s.regionLips, s.regionEars, s.regionNeck };
		a_fo4.SkinParams10 = { s.regionLipSpecular, 0.0f, 0.0f, 0.0f };
	}

	std::span<const FeatureDebugView> SubsurfaceScattering::GetDebugViews() const noexcept
	{
		static constexpr std::array views{
			FeatureDebugView{ .id = "mask", .label = "Skin mask", .kind = FeatureDebugViewKind::kTexturePreview, .textureProvider = [](const Feature& a_feature) {
								 return static_cast<const SubsurfaceScattering&>(a_feature).GetDebugTexture(Preview::kMask);
							 } },
			FeatureDebugView{ .id = "diffuse", .label = "Diffuse without albedo", .kind = FeatureDebugViewKind::kTexturePreview, .textureProvider = [](const Feature& a_feature) {
								 return static_cast<const SubsurfaceScattering&>(a_feature).GetDebugTexture(Preview::kDiffuse);
							 } },
			FeatureDebugView{ .id = "curvature", .label = "Skin curvature (blue flat, red curved)", .kind = FeatureDebugViewKind::kFullscreen }, FeatureDebugView{ .id = "terminator", .label = "Terminator scattering (grey none, red added)", .kind = FeatureDebugViewKind::kFullscreen }, FeatureDebugView{ .id = "pass", .label = "Light pass per skin pixel (R/G/B sun splits, yellow unshadowed, cyan ambient, white deferred)", .kind = FeatureDebugViewKind::kFullscreen }, FeatureDebugView{ .id = "thickness", .label = "Transmittance (orange thin, dark red thick, black none; teal outside focus maps)", .kind = FeatureDebugViewKind::kFullscreen }, FeatureDebugView{ .id = "regions", .label = "Skin regions (yellow forehead, red nose, green cheeks, cyan eyelids, magenta mouth, crimson lips, blue ears, grey neck)", .kind = FeatureDebugViewKind::kFullscreen }, FeatureDebugView{ .id = "gloss", .label = "Skin gloss after regions (white glossy)", .kind = FeatureDebugViewKind::kFullscreen }, FeatureDebugView{ .id = "transmission-terms", .label = "Transmission terms (red path / 20 mm, green entry cosine, blue own shadow x environment)", .kind = FeatureDebugViewKind::kFullscreen }
		};
		return views;
	}

	void SubsurfaceScattering::SetDebugView(std::string_view a_view) noexcept
	{
		_preview = a_view == "mask"    ? Preview::kMask :
		           a_view == "diffuse" ? Preview::kDiffuse :
		                                 Preview::kNone;
		_fullscreenView = a_view == "curvature"          ? 1u :
		                  a_view == "terminator"         ? 2u :
		                  a_view == "pass"               ? 3u :
		                  a_view == "thickness"          ? 4u :
		                  a_view == "transmission-terms" ? 5u :
		                  a_view == "regions"            ? 6u :
		                  a_view == "gloss"              ? 7u :
		                                                   0u;
	}

	FullscreenDebugData SubsurfaceScattering::GetFullscreenDebugData() const noexcept
	{
		return { .owner = FullscreenDebugOwner::Skin, .mode = _fullscreenView.load() };
	}

	FeatureDebugTexture SubsurfaceScattering::GetDebugTexture(Preview a_view) const
	{
		FeatureDebugTexture result{ .unavailableText = "Buffer not allocated." };
		if (_preview == a_view && _resourcesReady) {
			result.texture = (a_view == Preview::kMask ? _textures.mask : _textures.diffuseNoAlbedo)->srv.get();
			result.width = _textures.width;
			result.height = _textures.height;
		}
		return result;
	}

	void SubsurfaceScattering::CollectTelemetry(cs::telemetry::Sink& a_sink) const
	{
		a_sink.Field("hooks_registered", _registrationsReady.load()).Field("resources_ready", _resourcesReady.load()).Field("resource_init_failed", _failed.load()).Field("typed_uav_unsupported", _unsupported.load()).Field("produced", _produced.load()).Field("dispatches", static_cast<std::int64_t>(_dispatches.load())).Field("skin_drawn", SkinDrawnThisFrame()).Field("world_skin_drawn", _skinRectPixels.load(std::memory_order_relaxed) != 0).Field("skin_rect_pixels", static_cast<std::int64_t>(_skinRectPixels.load(std::memory_order_relaxed))).Field("skipped_frames", static_cast<std::int64_t>(_skippedFrames.load(std::memory_order_relaxed))).Field("mode", _lastMode.load() == sss::kSeparable ? "separable" : "burley").Field("native_controls_applied", _nativeApplied.load()).Dimensions("working", _textures.width, _textures.height);
		cs::render::profiling::CollectPassTimings(a_sink, *this);
	}

	void SubsurfaceScattering::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		// The mean free path member splits into a color and a distance field.
		const auto meanFreePath = [&](settings::Color4 Settings::* a_member) {
			auto& value = field.Values().*a_member;
			const Settings defaultSettings = _live.DefaultSettings();
			const auto& defaults = defaultSettings.*a_member;
			const std::string key(sss::kSchema.Find(a_member).key);
			settings::Float3 color{ value[0], value[1], value[2] };
			const settings::Float3 defaultColor{ defaults[0], defaults[1], defaults[2] };
			if (edit.Apply(ui::EditSetting({ key + "-color", { .label = "Mean Free Path Color", .help = "How far light travels under the surface in red, green and blue; scaled by the distance." } }, color, defaultColor)))
				std::ranges::copy(color, value.begin());
			edit.Apply(ui::EditSetting({ key + "-distance", { .label = "Mean Free Path Distance", .help = "Distance that the mean free path color travels under the surface.", .format = "%.2f" } },
				value[3], defaults[3], settings::Range{ 0.01f, 10.0f }));
		};
		if (_unsupported)
			ui::native::DrawNote("Unavailable: this GPU lacks typed UAV loads for the main color format.");
		constexpr ui::Collapsible closed{};
		if (const ui::Section section{ "skin-shading", "Skin Shading" }; section) {
			field(&Settings::skinShading, { .label = "Skin Shading", .help = "Skin terms in the light passes. Off keeps native lighting; scattering below still applies." });
			if (_live.Draft().skinShading) {
				field(&Settings::preintegratedStrength, { .label = "Terminator Scattering", .help = "Pre-integrated diffuse: light bleeds across the shadow terminator, wider on curved areas. 0 is native.", .format = "%.2f" });
				field(&Settings::microStrength, { .label = "Micro Relief", .help = "Tiled pores and fine furrows on the face; distant detail turns into broader highlights instead of shimmer. 0 is off.", .format = "%.2f" });
				field(&Settings::sheenStrength, { .label = "Peach Fuzz", .help = "A soft sheen of fine facial hair, brightest at grazing angles and in rim light. 0 is off.", .format = "%.2f" });
				field(&Settings::transmissionStrength, { .label = "Transmission", .help = "Sunlight through ears, nostrils and fingers, measured in the focus shadow maps of nearby characters. 0 is off.", .format = "%.2f" });
				field(&Settings::regionStrength, { .label = "Regional Roughness", .help = "Per-region roughness on vanilla-UV heads from the game's face tint region masks: an oilier T-zone, moist lips, rougher cheeks and ears. 0 is off.", .format = "%.2f" });
			}
		}
		if (_live.Draft().skinShading) {
			if (const ui::Section section{ "skin-shading-advanced", "Shading Fine-Tuning", closed }; section) {
				field(&Settings::curvatureScale, { .label = "Curvature Scale", .help = "Scales the measured curvature that widens the terminator.", .format = "%.2f" });
				field(&Settings::preintegratedScatter, { .label = "Terminator Radius", .help = "Scales the skin diffusion radius used for the terminator lookup.", .format = "%.2f" });
				field(&Settings::microTiling, { .label = "Micro Relief Tiling", .help = "Repeats over the face texture; higher makes pores smaller.", .format = "%.1f" });
				field(&Settings::microBodyTiling, { .label = "Micro Relief Tiling (Hands, Body)", .help = "Repeats over hand and body textures.", .format = "%.1f" });
				field(&Settings::specularAntialiasing, { .label = "Specular Antialiasing", .help = "Widens skin highlights where the normal varies inside a pixel, so distant or moving faces do not sparkle. 0 is off.", .format = "%.2f" });
				field(&Settings::sheenRoughness, { .label = "Peach Fuzz Roughness", .format = "%.2f" });
				field(&Settings::sheenColor, { .label = "Peach Fuzz Colour" });
				field(&Settings::specularOcclusion, { .label = "Specular Occlusion", .help = "Screen-space visibility darkens skin highlights in eye sockets and folds. 0 is off.", .format = "%.2f" });
				field(&Settings::specularScale, { .label = "Specular Scale", .help = "Scales native skin highlights; 1 is native.", .format = "%.2f" });
				field(&Settings::grazingFresnel, { .label = "Grazing Fresnel", .help = "Skin reflects more at grazing angles, as real skin does. 0 is native.", .format = "%.2f" });
				field(&Settings::grazingSoftness, { .label = "Grazing Softness", .help = "Highlights roughen at grazing angles so the rim stays a soft sheen. 0 is native.", .format = "%.2f" });
				field(&Settings::rimLight, { .label = "Native Rim Lobe", .help = "Fallout 4's fixed rim term on skin; 1 is native.", .format = "%.2f" });
				field(&Settings::singleAlbedo, { .label = "Single Albedo On Wrap And Backlight", .help = "Native wrap and backlight lobes multiply albedo twice." });
			}
			if (_live.Draft().transmissionStrength > 0.0f) {
				if (const ui::Section section{ "skin-transmission", "Transmission Details", closed }; section) {
					field(&Settings::transmissionThickness, { .label = "Transmission Thickness", .help = "Multiplies the measured path through the skin; higher is redder and dimmer.", .format = "%.2f" });
					field(&Settings::transmissionColor, { .label = "Transmission Colour", .help = "How far light travels through the skin in red, green and blue; greener and bluer reads more orange." });
					field(&Settings::transmissionDistance, { .label = "Transmission Distance (mm)", .help = "Scattering distance for the transmission colour; larger lets light through thicker parts.", .format = "%.1f" });
					field(&Settings::transmissionInset, { .label = "Transmission Inset (mm)", .help = "Moves the receiver inside the skin so it does not occlude itself.", .format = "%.2f" });
					field(&Settings::transmissionSpread, { .label = "Transmission Spread (mm)", .help = "Lateral spread of transmitted light; larger is softer.", .format = "%.1f" });
				}
			}
			if (_live.Draft().regionStrength > 0.0f) {
				if (const ui::Section section{ "skin-regions", "Regional Roughness Masks", closed }; section) {
					field(&Settings::regionForehead, { .label = "Forehead", .format = "%.2f" });
					field(&Settings::regionNose, { .label = "Nose", .format = "%.2f" });
					field(&Settings::regionCheeks, { .label = "Cheeks", .format = "%.2f" });
					field(&Settings::regionEyelids, { .label = "Eyelids", .format = "%.2f" });
					field(&Settings::regionAroundMouth, { .label = "Around The Mouth", .format = "%.2f" });
					field(&Settings::regionLips, { .label = "Lips", .format = "%.2f" });
					field(&Settings::regionEars, { .label = "Ears", .format = "%.2f" });
					field(&Settings::regionNeck, { .label = "Neck", .format = "%.2f" });
					field(&Settings::regionLipSpecular, { .label = "Lip Specular", .format = "%.2f" });
				}
			}
			if (const ui::Section section{ "skin-specular", "Skin Specular", closed }; section) {
				static const std::array models{
					ui::ChoiceOption<int>{ 0, "Native (Blinn-Phong)", "native" },
					ui::ChoiceOption<int>{ 1, "GGX Dual Lobe", "ggx" },
					ui::ChoiceOption<int>{ 2, "Native Dual Lobe", "native-dual" }
				};
				field.Choice(&Settings::specularModel, models, { .label = "Model" });
				if (_live.Draft().specularModel == 2) {
					field(&Settings::nativeSharpExponent, { .label = "Sharp Lobe Exponent", .help = "Multiple of the native exponent: a tight oily highlight.", .format = "%.2f" });
					field(&Settings::nativeBroadExponent, { .label = "Broad Lobe Exponent", .help = "Multiple of the native exponent: a soft sheen.", .format = "%.2f" });
					field(&Settings::nativeSharpShare, { .label = "Sharp Lobe Share", .help = "The energy stays native; this splits it between the lobes.", .format = "%.2f" });
				}
				if (_live.Draft().specularModel == 1) {
					field(&Settings::skinF0, { .label = "F0", .format = "%.3f" });
					field(&Settings::lobe0Roughness, { .label = "Sharp Lobe Roughness", .format = "%.2f" });
					field(&Settings::lobe1Roughness, { .label = "Broad Lobe Roughness", .format = "%.2f" });
					field(&Settings::lobeMix, { .label = "Broad Lobe Share", .format = "%.2f" });
					field(&Settings::specularMapScale, { .label = "Specular Map Scale", .format = "%.2f" });
					field(&Settings::specularMapInfluence, { .label = "Specular Map Influence", .format = "%.2f" });
					field(&Settings::ambientSpecular, { .label = "Ambient Highlight", .format = "%.2f" });
				}
			}
		}
		if (const ui::Section section{ "sss-method", "Scattering Method & Profiles", closed }; section) {
			static const std::array modes{
				ui::ChoiceOption<int>{ sss::kSeparable, "Separable SSS", "separable" },
				ui::ChoiceOption<int>{ sss::kBurley, "Burley", "burley" }
			};
			field.Choice(&Settings::ssMode, modes, { .label = "Mode" });
			if (_live.Draft().ssMode == sss::kSeparable) {
				static const std::array scatter{
					ui::ChoiceOption<int>{ sss::kPreScatter, "Pre-scatter", "pre" },
					ui::ChoiceOption<int>{ sss::kPostScatter, "Post-scatter", "post" },
					ui::ChoiceOption<int>{ sss::kPreAndPostScatter, "Pre and Post", "pre-post" }
				};
				field.Choice(&Settings::scatterMode, scatter, { .label = "Albedo Handling" });
				field(&Settings::baseProfileBlurRadius, { .label = "Base Blur Radius (mm)", .format = "%.2f" });
				field(&Settings::baseProfileThickness, { .label = "Base Thickness", .format = "%.2f" });
				field(&Settings::baseProfileStrength, { .label = "Base Strength" });
				field(&Settings::baseProfileFalloff, { .label = "Base Falloff" });
				field(&Settings::humanProfileBlurRadius, { .label = "Human Blur Radius (mm)", .format = "%.2f" });
				field(&Settings::humanProfileThickness, { .label = "Human Thickness", .format = "%.2f" });
				field(&Settings::humanProfileStrength, { .label = "Human Strength" });
				field(&Settings::humanProfileFalloff, { .label = "Human Falloff" });
			} else {
				field(&Settings::burleySamples, { .label = "Burley Samples" });
				ui::native::DrawNote("Base Profile");
				meanFreePath(&Settings::meanFreePathBase);
				ui::native::DrawNote("Human Profile");
				meanFreePath(&Settings::meanFreePathHuman);
			}
		}
		if (const ui::Section section{ "sss-character-light", "Character Light", closed }; section) {
			field(&Settings::enableCharacterLighting, { .label = "Enable Character Lighting" });
			if (_live.Draft().enableCharacterLighting)
				field(&Settings::characterLightingStrength, { .label = "Strength", .format = "%.2f" });
		}
	}

	namespace
	{
		struct AutoRegister
		{
			AutoRegister() { cs::FeatureManager::Get().Register(SubsurfaceScattering::GetSingleton()); }
		};
		static AutoRegister _autoRegister;
	}
}
