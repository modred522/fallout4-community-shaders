#include "Foliage.h"

#include <d3d11.h>
#include <dxgiformat.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>

#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "RE/A/Actor.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSRenderPass.h"
#include "RE/B/BSShaderProperty.h"
#include "RE/B/BSTimer.h"
#include "RE/N/NiAVObject.h"
#include "RE/N/NiRTTI.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/P/ProcessLists.h"
#include "RE/T/TES.h"
#include "RE/T/TESObjectCELL.h"
#include "RE/T/TESWorldSpace.h"
#include "Render/Annotation.h"
#include "Render/ComputePasses.h"
#include "Render/Engine.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/FrameBindings.h"
#include "Render/FrameProfiler.h"
#include "Render/FrameState.h"
#include "Render/PrepassTechnique.h"
#include "Render/RenderHooks.h"
#include "Render/RendererContext.h"
#include "Render/ShaderObservers.h"
#include "Render/ShaderSubclassHooks.h"
#include "Render/SharedData.h"
#include "Render/SharedDataLayout.h"
#include "Render/SubstrateSlots.h"
#include "Telemetry/Telemetry.h"
#include "Utils/CSUtil.h"
#include "World/Weather/Core.h"

namespace cs::features
{
	namespace
	{
		constexpr const wchar_t* kBendFieldShaderPath = L"Data\\Shaders\\FO4\\Foliage\\FoliageBendFieldCS.hlsl";
		constexpr const wchar_t* kWindFieldShaderPath = L"Data\\Shaders\\FO4\\Foliage\\FoliageWindFieldCS.hlsl";
		constexpr float kUnitsToMeters = 1.0f / Foliage::kUnitsPerMeter;
		constexpr float kMaxBendMeters = 0.78f;

		// Lock-free per-worldspace/cell tracker of opaque TREE_ANIM bark rigs (TREE_ANIM && !ALPHA_TEST).
		// Vanilla Fallout 4 has 0 opaque TREE_ANIM materials (all 60 vanilla tree=True BGSMs are alpha-tested),
		// so split-mesh vanilla trees (e.g. treemapleforest1..6) whose static mapleatlas01 trunks lack TREE_ANIM
		// stay safely vc.a-gated on L0, while articulated Next-Gen tree rigs (whose opaque bark + leaf shapes
		// share TREE_ANIM) automatically activate full whole-tree L0 cantilever bend per worldspace.
		std::array<std::atomic<std::uint32_t>, 8> g_animatedBarkSpaces{};
		// Phase P5-D (C-8): Tracks latest frame that actually drew foliage geometry (used to sleep interior Wind/Bend cleanly).
		std::atomic<std::uint32_t> g_lastFoliageDrawFrame{ 0u };

		[[nodiscard]] std::uint32_t QueryCurrentSpaceId() noexcept
		{
			if (const auto* tes = RE::TES::GetSingleton()) {
				if (tes->interiorCell)
					return tes->interiorCell->GetFormID();
				if (tes->worldSpace)
					return tes->worldSpace->GetFormID();
			}
			return 0u;
		}

		void RecordAnimatedBarkInCurrentSpace() noexcept
		{
			const std::uint32_t spaceId = QueryCurrentSpaceId();
			if (spaceId == 0u)
				return;
			for (auto& slot : g_animatedBarkSpaces) {
				std::uint32_t cur = slot.load(std::memory_order_acquire);
				if (cur == spaceId)
					return;
				if (cur == 0u && slot.compare_exchange_strong(cur, spaceId, std::memory_order_acq_rel, std::memory_order_acquire))
					return;
			}
		}

		[[nodiscard]] bool HasAnimatedBarkInSpace(std::uint32_t a_spaceId) noexcept
		{
			if (a_spaceId == 0u)
				return false;
			for (const auto& slot : g_animatedBarkSpaces) {
				if (slot.load(std::memory_order_acquire) == a_spaceId)
					return true;
			}
			return false;
		}

		// Formats carrying an explicit Next-Gen _s.B LeafTranslucencyMask (BC7/RGBA8).
		// Vanilla FO4 _s.dds are BC5_UNORM (D3D11 B == 0) or legacy BC1_UNORM (unused grayscale B remnant,
		// e.g. deadshrub01_s.dds / bramble01_s.dds); both must use VanillaFallbackLeafMask rather than raw _s.B.
		[[nodiscard]] bool HasLeafMaskChannel(DXGI_FORMAT a_format) noexcept
		{
			switch (a_format) {
			case DXGI_FORMAT_BC7_UNORM:
			case DXGI_FORMAT_BC7_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
				return true;
			default:
				return false;
			}
		}

		// Writes disjoint negative lane codes into PrepassFeatureLane.w (Skin owns > 0):
		//   -2.0f : Next-Gen 3/4-channel _s.dds (BC7/RGBA) -> pixel-exact _s.B LeafTranslucencyMask (0 = wood!)
		//   -1.0f : Vanilla 2-channel BC5 _s.dds           -> graceful procedural leaf fallback mask.
		//    0.0f : Non-foliage (solid bark, stone, metal, terrain, skin, hair, etc.).
		float ClassifyFoliageDraw(cs::engine::PrepassDrawContext& a_draw) noexcept
		{
			namespace pt = cs::engine::prepass_technique;
			auto* pass = a_draw.pass;
			if (!pass)
				return 0.0f;

			const std::uint32_t e = pass->passEnum;
			constexpr std::uint32_t kExcludedBits =
				pt::kBlend | pt::kLandscape | pt::kLodLandscape | pt::kFace | pt::kSkinTint |
				pt::kHair | pt::kEye | pt::kPipboyScreen | pt::kMenuScreen | pt::kSkinned;
			if ((e & kExcludedBits) != 0u)
				return 0.0f;

			const auto* property = netimmerse_cast<RE::BSLightingShaderProperty*>(pass->GetShaderProperty());
			if (!property)
				return 0.0f;

			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			if (property->flags.any(Flag::kDecal, Flag::kDynamicDecal, Flag::kLODLandscape,
					Flag::kFace, Flag::kHairTint, Flag::kEyeReflect, Flag::kPipboyScreen, Flag::kMenuScreen))
				return 0.0f;

			const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
			const bool isGrass = (e & pt::kGrass) != 0u;
			const bool isAlphaTest = (e & pt::kAlphaTest) != 0u || property->flags.any(Flag::kAlphaTest);
			const bool isTreeAnim = (e & pt::kTreeAnim) != 0u || property->flags.any(Flag::kTreeAnim);
			const bool hasBacklitParam = material && (material->subSurfaceLightRolloff > 0.01f || material->backLightPower > 0.01f);
			const bool isTwoSidedBacklitLeaf = isAlphaTest && property->flags.any(Flag::kTwoSided) && hasBacklitParam;

			if (isTreeAnim && !isAlphaTest && !isGrass) {
				RecordAnimatedBarkInCurrentSpace();
				return 0.0f;
			}

			const bool hasLeafMask = material && HasLeafMaskChannel(cs::engine::GetTextureFormat(material->smoothnessSpecMaskTexture.get()));
			// Vanilla dead bare-twig cards carry TREE_ANIM + ALPHA_TEST with zero backlight/SSS and no BC7 _s.B leaf mask;
			// exclude them from translucent leaf classification so backlit woody twigs never glow flat bright yellow.
			const bool isAnimatedLeaf = isTreeAnim && isAlphaTest && (hasLeafMask || hasBacklitParam);
			if (!(isGrass || isAnimatedLeaf || isTwoSidedBacklitLeaf))
				return 0.0f;

			g_lastFoliageDrawFrame.store(cs::engine::GetFrameCount(), std::memory_order_relaxed);
			return hasLeafMask ? -2.0f : -1.0f;
		}
	}

	Foliage* Foliage::GetSingleton()
	{
		static Foliage instance;
		return &instance;
	}

	bool Foliage::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	void Foliage::Load()
	{
		if (!cs::engine::RegisterFeatureShaderBindings(*this, [](cs::engine::ShaderReplacementRegistration&) {})) {
			FailLoad("Foliage shader contribution registration failed.");
			return;
		}
		if (!cs::engine::RegisterFeatureShaderBindings("FoliageVS", _vertexDefines, [](cs::engine::ShaderReplacementRegistration&) {})) {
			FailLoad("Foliage vertex shader contribution registration failed.");
			return;
		}
		if (!cs::engine::RegisterPrepassDrawValueClassifier(*this, cs::engine::PrepassLaneComponent::kW, &ClassifyFoliageDraw)) {
			FailLoad("Foliage prepass draw classifier registration failed.");
			return;
		}
		// Ensure BSUtilityShader TREE_ANIM shadow-map passes (directional, spot, omni & depth)
		// always see the exact same SharedData (b4-b7), FoliageWind (t126-t127), FoliageBend (t101-t102),
		// and wrap sampler (s12) as DFPrepass.hlsl.
		auto bindShadowVS = [this] {
			if (!IsEnabled() || !_injectionsOperational.load(std::memory_order_acquire))
				return;
			BindShadowVertexResources(engine::GetImmediateContext());
		};
		(void)engine::RegisterPostResetState([this] {
			if (!IsEnabled() || !_injectionsOperational.load(std::memory_order_acquire))
				return;
			auto* ctx = engine::GetImmediateContext();
			BindBendField(ctx);
			BindWindField(ctx);
		});
		for (const auto kind : { engine::ShadowLightKind::kDirectional, engine::ShadowLightKind::kFrustum, engine::ShadowLightKind::kParabolic }) {
			(void)engine::RegisterPreShadowLightRender(kind, bindShadowVS, engine::HookPriority::Late);
		}
		engine::ObserveShaderGeometry(
			engine::ShaderInjectionTarget::kUtility,
			{ .setup = [](RE::BSShader*, RE::BSRenderPass*) noexcept {
				auto* self = GetSingleton();
				if (!self->IsEnabled() || !self->_injectionsOperational.load(std::memory_order_acquire))
					return;
				auto* ctx = engine::GetImmediateContext();
				if (!ctx)
					return;
				thread_local std::uint64_t t_boundEpoch = UINT64_MAX;
				const std::uint64_t epoch = engine::GetFrameBindingEpoch();
				if (t_boundEpoch == epoch)
					return;
				t_boundEpoch = epoch;
				self->BindShadowVertexResources(ctx);
			} });
		// Guarantee DFPrepass always sees VS s12 (_bendWrapSampler), t101..102 (BendField), and t126..127 (WindField)
		// even if engine ResetState or an upstream occlusion pass overwrote s12 (SubstrateSlots: engine owns s0-s15).
		engine::ObserveShaderGeometry(
			engine::ShaderInjectionTarget::kDeferredPrepass,
			{ .setup = [](RE::BSShader*, RE::BSRenderPass*) noexcept {
				auto* self = GetSingleton();
				if (!self->IsEnabled() || !self->_injectionsOperational.load(std::memory_order_acquire))
					return;
				auto* ctx = engine::GetImmediateContext();
				if (!ctx)
					return;
				thread_local std::uint64_t t_prepassBoundEpoch = UINT64_MAX;
				const std::uint64_t epoch = engine::GetFrameBindingEpoch();
				if (t_prepassBoundEpoch == epoch)
					return;
				t_prepassBoundEpoch = epoch;
				self->BindBendField(ctx);
				self->BindWindField(ctx);
			} });
		_registrationsReady.store(true, std::memory_order_release);
	}

	bool Foliage::CompileBendFieldShader(std::string& a_error)
	{
		auto compiled = util::CompileShaderAs<ID3D11ComputeShader>("Foliage/FoliageBendField.CS", kBendFieldShaderPath, {});
		if (!compiled) {
			a_error = "Failed to compile Data\\Shaders\\FO4\\Foliage\\FoliageBendFieldCS.hlsl";
			return false;
		}
		_bendFieldCS = std::move(compiled);
		return true;
	}

	bool Foliage::CompileWindFieldShader(std::string& a_error)
	{
		auto compiled = util::CompileShaderAs<ID3D11ComputeShader>("Foliage/FoliageWindField.CS", kWindFieldShaderPath, {});
		if (!compiled) {
			a_error = "Failed to compile Data\\Shaders\\FO4\\Foliage\\FoliageWindFieldCS.hlsl";
			return false;
		}
		_windFieldCS = std::move(compiled);
		return true;
	}

	void Foliage::OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device)
	{
		if (!a_device)
			return;

		_bendCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<BendFieldCB>());
		_bendCB->SetName("Foliage::BendFieldCB");

		_bendCapsules = std::make_unique<buffer::StructuredBuffer>(
			buffer::StructuredBufferDesc<BendCapsule>(kMaxBendCapsules, false, true), kMaxBendCapsules);
		_bendCapsules->CreateSRV();
		_bendCapsules->SetName("Foliage::BendCapsules");

		_bendDisp[0] = render::CreateComputeTexture(
			kBendFieldSize, kBendFieldSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "Foliage::BendDisp0");
		_bendDisp[1] = render::CreateComputeTexture(
			kBendFieldSize, kBendFieldSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "Foliage::BendDisp1");
		_bendVel = render::CreateComputeTexture(
			kBendFieldSize, kBendFieldSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "Foliage::BendVel");

		_windCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<WindFieldCB>());
		_windCB->SetName("Foliage::WindFieldCB");
		_windField[0] = render::CreateComputeTexture(
			kWindFieldSize, kWindFieldSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "Foliage::WindField0");
		_windField[1] = render::CreateComputeTexture(
			kWindFieldSize, kWindFieldSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "Foliage::WindField1");

		D3D11_SAMPLER_DESC sampDesc{};
		sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
		sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
		winrt::com_ptr<ID3D11SamplerState> samp;
		if (SUCCEEDED(a_device->CreateSamplerState(&sampDesc, samp.put()))) {
			render::annotation::SetName(samp.get(), "Foliage::BendWrapSampler");
			_bendWrapSampler = std::move(samp);
		}

		std::string err;
		if (!CompileBendFieldShader(err)) {
			logger::warn("Foliage: FoliageBendFieldCS unavailable ({}); interactive bending disabled gracefully.", err);
			_bendResourcesReady.store(false, std::memory_order_release);
		} else {
			const bool bendReady = _bendCB && _bendCapsules && _bendDisp[0] && _bendDisp[1] && _bendVel && _bendWrapSampler && _bendFieldCS;
			_bendResourcesReady.store(bendReady, std::memory_order_release);
			_bendResetQueued.store(true, std::memory_order_release);
		}

		std::string windErr;
		if (!CompileWindFieldShader(windErr)) {
			logger::warn("Foliage: FoliageWindFieldCS unavailable ({}); Next-Gen wind disabled gracefully.", windErr);
			_windResourcesReady.store(false, std::memory_order_release);
		} else {
			const bool windReady = _windCB && _windField[0] && _windField[1] && _bendWrapSampler && _windFieldCS;
			_windResourcesReady.store(windReady, std::memory_order_release);
			_windResetQueued.store(true, std::memory_order_release);
		}
	}

	bool Foliage::ReloadShaders(std::string& a_error)
	{
		bool ok = true;
		std::string bendErr;
		if (!CompileBendFieldShader(bendErr)) {
			a_error = bendErr;
			ok = false;
		}
		std::string windErr;
		if (!CompileWindFieldShader(windErr)) {
			if (!a_error.empty())
				a_error += "; ";
			a_error += windErr;
			ok = false;
		}
		const bool bendReady = _bendCB && _bendCapsules && _bendDisp[0] && _bendDisp[1] && _bendVel && _bendWrapSampler && _bendFieldCS;
		_bendResourcesReady.store(bendReady, std::memory_order_release);
		_bendResetQueued.store(true, std::memory_order_release);
		const bool windReady = _windCB && _windField[0] && _windField[1] && _bendWrapSampler && _windFieldCS;
		_windResourcesReady.store(windReady, std::memory_order_release);
		_windResetQueued.store(true, std::memory_order_release);
		return ok;
	}

	void Foliage::BindBendField(ID3D11DeviceContext* a_context) const noexcept
	{
		if (!a_context)
			return;
		if (_bendResourcesReady.load(std::memory_order_acquire)) {
			const std::uint32_t currIdx = _bendCurrIndex & 1u;
			const std::uint32_t prevIdx = currIdx ^ 1u;
			ID3D11ShaderResourceView* srvs[2] = {
				_bendDisp[currIdx]->srv.get(),
				_bendDisp[prevIdx]->srv.get(),
			};
			engine::BindFrameShaderResources(a_context, engine::ShaderStage::kVertex, render::kFoliageBendFieldSlot, 2, srvs);
		}
		if (_bendWrapSampler) {
			ID3D11SamplerState* sampler = _bendWrapSampler.get();
			engine::SetStageBindings(a_context, engine::ShaderStage::kVertex, render::kFoliageBendSamplerSlot, 1, &sampler);
		}
	}

	void Foliage::BindWindField(ID3D11DeviceContext* a_context) const noexcept
	{
		if (!a_context || !_windResourcesReady.load(std::memory_order_acquire))
			return;
		const std::uint32_t currIdx = _windCurrIndex & 1u;
		const std::uint32_t prevIdx = currIdx ^ 1u;
		ID3D11ShaderResourceView* srvs[2] = {
			_windField[currIdx]->srv.get(),
			_windField[prevIdx]->srv.get(),
		};
		engine::BindFrameShaderResources(a_context, engine::ShaderStage::kVertex, render::kFoliageWindFieldSlot, 2, srvs);
	}

	void Foliage::BindShadowVertexResources(ID3D11DeviceContext* a_context) const noexcept
	{
		if (!a_context)
			return;
		render::BindSharedData(a_context, engine::ShaderStage::kVertex);
		BindBendField(a_context);
		BindWindField(a_context);
	}

	void Foliage::UpdateWindField(
		ID3D11DeviceContext* a_context,
		std::uint32_t a_frameNum,
		float a_centerX,
		float a_centerY,
		std::uint32_t a_spaceId,
		float a_dt)
	{
		if (!_windResourcesReady.load(std::memory_order_acquire))
			return;

		const bool windWanted = _settings.EnableFoliageOverhaul && _settings.EnableNextGenWind && _settings.WindStrength > 1e-4f;
		if (!windWanted) {
			if (_windWasActive) {
				_windWasActive = false;
				_windResetQueued.store(true, std::memory_order_release);
				_windLastSpeedMps.store(0.0f, std::memory_order_relaxed);
			}
			render::profiling::MarkPassSkipped("Foliage::WindField");
			return;
		}

		if (a_frameNum == _windLastFrame)
			return;
		_windLastFrame = a_frameNum;

		const auto dyn = cs::weather::CurrentDynamicState();
		const auto desc = cs::weather::CurrentDescription();

		const float windSpeed = std::max(dyn.effectiveWindSpeed, 0.0f);
		float dirX = _windLastDirX;
		float dirY = _windLastDirY;
		if (windSpeed > 0.05f) {
			const float invS = 1.0f / std::max(std::hypot(dyn.windVelX, dyn.windVelY), 1e-4f);
			dirX = dyn.windVelX * invS;
			dirY = dyn.windVelY * invS;
			_windLastDirX = dirX;
			_windLastDirY = dirY;
		}
		_windLastSpeedMps.store(windSpeed, std::memory_order_relaxed);

		const std::int32_t centerCellX = static_cast<std::int32_t>(std::floor(a_centerX / kWindCellUnits));
		const std::int32_t centerCellY = static_cast<std::int32_t>(std::floor(a_centerY / kWindCellUnits));
		const std::int32_t nextOriginX = centerCellX - static_cast<std::int32_t>(kWindFieldSize / 2u);
		const std::int32_t nextOriginY = centerCellY - static_cast<std::int32_t>(kWindFieldSize / 2u);

		const bool needReset =
			!_windInitialized || !_windWasActive ||
			_windResetQueued.exchange(false, std::memory_order_acquire) ||
			(a_spaceId != 0u && a_spaceId != _windLastSpaceId);

		// Phase P5-D (C-8): Sleep WindField in foliage-free interiors (once initialized) and while paused (after 1 freeze frame
		// so Curr == Prev guarantees zero vertex motion vectors!).
		const auto* windTes = RE::TES::GetSingleton();
		const bool inInterior = (windTes && windTes->interiorCell != nullptr);
		const std::uint32_t lastFoliageFrame = g_lastFoliageDrawFrame.load(std::memory_order_relaxed);
		const bool noRecentFoliage = (a_frameNum > lastFoliageFrame) && ((a_frameNum - lastFoliageFrame) > 8u);
		if (!needReset && _windInitialized && inInterior && noRecentFoliage) {
			if (!_windInteriorIdle) {
				_windClockPrevSec = _windClockSec;
				a_context->CopyResource(_windField[(_windCurrIndex ^ 1u) & 1u]->resource.get(), _windField[_windCurrIndex & 1u]->resource.get());
				_windInteriorIdle = true;
			}
			render::profiling::MarkPassSkipped("Foliage::WindField");
			return;
		}
		_windInteriorIdle = false;

		if (!needReset && _windInitialized && a_dt <= 0.0f &&
			nextOriginX == _windOriginCellX && nextOriginY == _windOriginCellY) {
			if (!_windPausedMirrored) {
				_windClockPrevSec = _windClockSec;
				a_context->CopyResource(_windField[(_windCurrIndex ^ 1u) & 1u]->resource.get(), _windField[_windCurrIndex & 1u]->resource.get());
				_windPausedMirrored = true;
			}
			render::profiling::MarkPassSkipped("Foliage::WindField");
			return;
		}
		_windPausedMirrored = false;

		_windWasActive = true;
		_windLastSpaceId = a_spaceId;
		_windOriginCellX = nextOriginX;
		_windOriginCellY = nextOriginY;

		_windClockPrevSec = _windClockSec;
		_windClockSec += static_cast<double>(a_dt);
		// Continuously integrate Lagrangian advection offset (meters) so gentle wind direction meander never snaps waves.
		constexpr double kAdvectScale = 1.20;
		_windAdvectXM += static_cast<double>(dyn.windVelX) * static_cast<double>(a_dt) * kAdvectScale;
		_windAdvectYM += static_cast<double>(dyn.windVelY) * static_cast<double>(a_dt) * kAdvectScale;
		// Keep double offsets bounded over very long sessions while preserving wave continuity across periods.
		if (std::fabs(_windAdvectXM) > 100000.0)
			_windAdvectXM = std::fmod(_windAdvectXM, 10000.0);
		if (std::fabs(_windAdvectYM) > 100000.0)
			_windAdvectYM = std::fmod(_windAdvectYM, 10000.0);

		const std::uint32_t nextIdx = (_windCurrIndex ^ 1u) & 1u;
		WindFieldCB cb{};
		cb.OriginCell[0] = _windOriginCellX;
		cb.OriginCell[1] = _windOriginCellY;
		cb.WindVelMps[0] = dyn.windVelX;
		cb.WindVelMps[1] = dyn.windVelY;
		cb.AdvectPosM[0] = static_cast<float>(_windAdvectXM);
		cb.AdvectPosM[1] = static_cast<float>(_windAdvectYM);
		cb.WindDir[0] = dirX;
		cb.WindDir[1] = dirY;
		cb.WindSpeedMps = windSpeed;
		cb.GlobalGustFactor = std::clamp(dyn.gustFactor, 0.0f, 1.0f);
		cb.Turbulence = std::clamp(0.18f + 0.35f * dyn.gustFactor + 0.30f * dyn.rainIntensity + 0.15f * desc.lowCoverage, 0.15f, 1.0f);
		cb.SimTimeSec = static_cast<float>(std::fmod(_windClockSec, 100000.0));
		_windCB->Update(cb);

		{
			ID3D11ShaderResourceView* nullVsSrvs[2] = { nullptr, nullptr };
			engine::BindFrameShaderResources(a_context, engine::ShaderStage::kVertex, render::kFoliageWindFieldSlot, 2, nullVsSrvs);

			render::annotation::ScopedEvent event("Foliage::WindField");
			engine::ComputeOMScope scope(a_context, 0, 0, 1, 1);

			ID3D11Buffer* cbs[1] = { _windCB->CB() };
			a_context->CSSetConstantBuffers(0, 1, cbs);
			ID3D11UnorderedAccessView* uavs[1] = { _windField[nextIdx]->uav.get() };
			a_context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
			a_context->CSSetShader(_windFieldCS.get(), nullptr, 0);
			a_context->Dispatch(kWindFieldSize / 8u, kWindFieldSize / 8u, 1u);
		}

		// On first activation or cell jump, mirror Curr into Prev so frame-0 motion vectors are identically zero.
		if (needReset) {
			a_context->CopyResource(_windField[_windCurrIndex & 1u]->resource.get(), _windField[nextIdx]->resource.get());
			_windClockPrevSec = _windClockSec;
			_windInitialized = true;
		}
		_windCurrIndex = nextIdx;
	}

	void Foliage::Prepass()
	{
		if (!IsEnabled() || !_injectionsOperational.load(std::memory_order_acquire))
			return;
		if (!_bendResourcesReady.load(std::memory_order_acquire) && !_windResourcesReady.load(std::memory_order_acquire))
			return;

		auto* context = engine::GetImmediateContext();
		if (!context)
			return;

		const std::uint32_t frameNum = engine::GetFrameCount();
		auto* player = RE::PlayerCharacter::GetSingleton();
		const auto camRecord = engine::GetCapturedWorldCameraRecord(frameNum);

		float bendCenterX = 0.0f;
		float bendCenterY = 0.0f;
		float bendCenterZ = 0.0f;
		bool haveBendCenter = false;
		if (player && player->Is3DLoaded()) {
			const auto p = player->GetPosition();
			bendCenterX = p.x;
			bendCenterY = p.y;
			bendCenterZ = p.z;
			haveBendCenter = true;
		} else if (camRecord) {
			bendCenterX = camRecord->PosAdjust.x;
			bendCenterY = camRecord->PosAdjust.y;
			bendCenterZ = camRecord->PosAdjust.z;
			haveBendCenter = true;
		}

		const float windCenterX = camRecord ? camRecord->PosAdjust.x : bendCenterX;
		const float windCenterY = camRecord ? camRecord->PosAdjust.y : bendCenterY;

		std::uint32_t spaceId = 0u;
		if (const auto* tes = RE::TES::GetSingleton()) {
			if (tes->interiorCell)
				spaceId = tes->interiorCell->GetFormID();
			else if (tes->worldSpace)
				spaceId = tes->worldSpace->GetFormID();
		}

		const auto* timer = RE::BSTimer::GetSingleton();
		const bool paused = render::GetFrameState().paused;
		const float dt = paused ? 0.0f : std::clamp(timer ? timer->delta : 0.0f, 0.0f, 1.0f / 30.0f);

		// Phase F3: Update 128 m WeatherCore-driven 2D traveling wind gust field (centered on camera).
		if (haveBendCenter || camRecord) {
			UpdateWindField(context, frameNum, windCenterX, windCenterY, spaceId, dt);
		}

		// Phase F2: Update 32 m actor spring-damper bend field (centered on player).
		const bool interactionWanted =
			_bendResourcesReady.load(std::memory_order_acquire) &&
			_settings.EnableFoliageOverhaul && _settings.EnableFoliageInteraction;
		if (!interactionWanted) {
			if (_bendWasActive) {
				_bendWasActive = false;
				_bendResetQueued.store(true, std::memory_order_release);
				_bendActiveCapsules.store(0u, std::memory_order_relaxed);
			}
			render::profiling::MarkPassSkipped("Foliage::BendField");
			BindBendField(context);
			BindWindField(context);
			return;
		}

		if (frameNum != _bendLastFrame && haveBendCenter) {
			_bendLastFrame = frameNum;

			const float centerX = bendCenterX;
			const float centerY = bendCenterY;
			const float centerZ = bendCenterZ;

			const std::int32_t centerCellX = static_cast<std::int32_t>(std::floor(centerX / kBendCellUnits));
			const std::int32_t centerCellY = static_cast<std::int32_t>(std::floor(centerY / kBendCellUnits));
			const std::int32_t nextOriginX = centerCellX - static_cast<std::int32_t>(kBendFieldSize / 2u);
			const std::int32_t nextOriginY = centerCellY - static_cast<std::int32_t>(kBendFieldSize / 2u);

			const bool jumpedCells =
				_bendInitialized &&
				(std::abs(nextOriginX - _bendOriginCellX) >= static_cast<std::int32_t>(kBendFieldSize) ||
					std::abs(nextOriginY - _bendOriginCellY) >= static_cast<std::int32_t>(kBendFieldSize) ||
					std::fabs(centerZ - _bendFieldRefZ) > 35000.0f);

			const bool needReset =
				!_bendInitialized || !_bendWasActive ||
				_bendResetQueued.exchange(false, std::memory_order_acquire) ||
				(spaceId != 0u && spaceId != _bendLastSpaceId) ||
				jumpedCells;

			// Phase P5-D (C-8): Sleep BendField in foliage-free interiors and when paused (after mirroring Curr -> Prev for 0 MV).
			const auto* bendTes = RE::TES::GetSingleton();
			const bool inInterior = (bendTes && bendTes->interiorCell != nullptr);
			const std::uint32_t lastFoliageFrame = g_lastFoliageDrawFrame.load(std::memory_order_relaxed);
			const bool noRecentFoliage = (frameNum > lastFoliageFrame) && ((frameNum - lastFoliageFrame) > 8u);
			if (!needReset && _bendInitialized && inInterior && noRecentFoliage) {
				if (!_bendInteriorIdle) {
					ID3D11ShaderResourceView* nullVsSrvs[2] = { nullptr, nullptr };
					engine::BindFrameShaderResources(context, engine::ShaderStage::kVertex, render::kFoliageBendFieldSlot, 2, nullVsSrvs);
					const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
					context->ClearUnorderedAccessViewFloat(_bendDisp[0]->uav.get(), zero);
					context->ClearUnorderedAccessViewFloat(_bendDisp[1]->uav.get(), zero);
					context->ClearUnorderedAccessViewFloat(_bendVel->uav.get(), zero);
					_bendActiveCapsules.store(0u, std::memory_order_relaxed);
					_bendInteriorIdle = true;
				}
				render::profiling::MarkPassSkipped("Foliage::BendField");
				BindBendField(context);
				BindWindField(context);
				return;
			}
			_bendInteriorIdle = false;

			if (!needReset && _bendInitialized && dt <= 0.0f &&
				nextOriginX == _bendOriginCellX && nextOriginY == _bendOriginCellY) {
				if (!_bendPausedMirrored) {
					context->CopyResource(_bendDisp[(_bendCurrIndex ^ 1u) & 1u]->resource.get(), _bendDisp[_bendCurrIndex & 1u]->resource.get());
					_bendPausedMirrored = true;
				}
				render::profiling::MarkPassSkipped("Foliage::BendField");
				BindBendField(context);
				BindWindField(context);
				return;
			}
			_bendPausedMirrored = false;

			_bendWasActive = true;
			_bendLastSpaceId = spaceId;

			const std::int32_t prevOriginX = needReset ? nextOriginX : _bendOriginCellX;
			const std::int32_t prevOriginY = needReset ? nextOriginY : _bendOriginCellY;
			_bendOriginCellX = nextOriginX;
			_bendOriginCellY = nextOriginY;
			if (needReset) {
				_bendFieldRefZ = std::floor(centerZ / kUnitsPerMeter) * kUnitsPerMeter;
				_trackedActors.clear();
				_bendInitialized = true;
				const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				context->ClearUnorderedAccessViewFloat(_bendDisp[0]->uav.get(), zero);
				context->ClearUnorderedAccessViewFloat(_bendDisp[1]->uav.get(), zero);
				context->ClearUnorderedAccessViewFloat(_bendVel->uav.get(), zero);
			}

			// Gather up to 32 nearby active actor capsules + smoothed horizontal velocity (zero Havok lock contention).
			std::array<BendCapsule, kMaxBendCapsules> capsules{};
			std::uint32_t capsuleCount = 0u;

			struct ActorCandidate
			{
				RE::Actor* actor;
				float distSq;
			};
			std::array<ActorCandidate, 64> candidates{};
			std::size_t candCount = 0u;
			const float maxRangeUnits = 0.5f * kBendWorldUnits - 35.0f;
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

			if (player)
				considerActor(player);
			if (const auto* processLists = RE::ProcessLists::GetSingleton()) {
				for (const auto& handle : processLists->highActorHandles) {
					const auto actorPtr = handle.get();
					if (actorPtr && actorPtr.get() != player)
						considerActor(actorPtr.get());
				}
			}

			if (candCount > 1u) {
				std::sort(candidates.begin(), candidates.begin() + static_cast<std::ptrdiff_t>(candCount),
					[](const ActorCandidate& a_a, const ActorCandidate& a_b) { return a_a.distSq < a_b.distSq; });
			}

			const float velAlpha = (dt > 1e-4f) ? (1.0f - std::exp(-dt / 0.045f)) : 0.0f;
			for (std::size_t i = 0; i < candCount && capsuleCount < kMaxBendCapsules; ++i) {
				auto* actor = candidates[i].actor;
				const auto pos = actor->GetPosition();
				if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z))
					continue;

				float bodyScale = 1.0f;
				if (const auto* root = actor->Get3D(false)) {
					const float boundM = root->worldBound.fRadius * kUnitsToMeters;
					if (std::isfinite(boundM) && boundM > 0.30f && boundM < 8.0f) {
						bodyScale = std::clamp(boundM / 1.05f, 0.55f, 2.40f);
					}
				}
				const float radiusM = std::clamp(0.42f * bodyScale, 0.28f, 1.35f);
				const float heightM = std::clamp(1.82f * bodyScale, 0.75f, 3.80f);

				const std::uint32_t formId = actor->GetFormID();
				auto [it, inserted] = _trackedActors.try_emplace(formId);
				auto& tr = it->second;
				if (inserted || (frameNum - tr.lastFrame) > 8u) {
					tr.lastX = pos.x;
					tr.lastY = pos.y;
					tr.lastZ = pos.z;
					tr.velX = 0.0f;
					tr.velY = 0.0f;
				} else if (dt > 1e-4f) {
					const float dpx = pos.x - tr.lastX;
					const float dpy = pos.y - tr.lastY;
					const float moveM = std::hypot(dpx, dpy) * kUnitsToMeters;
					if (moveM > 4.0f) {
						tr.velX = 0.0f;
						tr.velY = 0.0f;
					} else {
						const float instVx = (dpx * kUnitsToMeters) / dt;
						const float instVy = (dpy * kUnitsToMeters) / dt;
						tr.velX += (instVx - tr.velX) * velAlpha;
						tr.velY += (instVy - tr.velY) * velAlpha;
					}
					tr.lastX = pos.x;
					tr.lastY = pos.y;
					tr.lastZ = pos.z;
				}
				tr.lastFrame = frameNum;

				auto& dst = capsules[capsuleCount++];
				dst.PosAndRadius[0] = pos.x;
				dst.PosAndRadius[1] = pos.y;
				dst.PosAndRadius[2] = pos.z;
				dst.PosAndRadius[3] = radiusM;
				dst.VelAndHeight[0] = tr.velX;
				dst.VelAndHeight[1] = tr.velY;
				dst.VelAndHeight[2] = heightM;
				dst.VelAndHeight[3] = 1.0f;
			}

			// Prune stale actor history periodically to keep map bounded.
			if (_trackedActors.size() > 96u) {
				std::erase_if(_trackedActors, [frameNum](const auto& a_kv) {
					return (frameNum - a_kv.second.lastFrame) > 120u;
				});
			}

			_bendActiveCapsules.store(capsuleCount, std::memory_order_relaxed);
			if (capsuleCount > 0u) {
				_bendCapsules->Update(capsules.data(), sizeof(BendCapsule) * capsuleCount);
			}

			// Ping-pong: read from prevIdx, write new frame state to nextIdx.
			const std::uint32_t prevIdx = _bendCurrIndex & 1u;
			const std::uint32_t nextIdx = prevIdx ^ 1u;

			BendFieldCB cb{};
			cb.OriginCell[0] = _bendOriginCellX;
			cb.OriginCell[1] = _bendOriginCellY;
			cb.PrevOriginCell[0] = prevOriginX;
			cb.PrevOriginCell[1] = prevOriginY;
			cb.FieldRefZUnits = _bendFieldRefZ;
			cb.DeltaTime = dt;
			cb.Stiffness = std::clamp(_settings.InteractionStiffness, 1.50f, 8.00f);
			cb.Damping = std::clamp(_settings.InteractionDamping, 0.35f, 1.20f);
			cb.CapsuleCount = capsuleCount;
			cb.ResetField = needReset ? 1u : 0u;
			cb.MaxBendMeters = kMaxBendMeters;
			_bendCB->Update(cb);

			{
				// Unbind VS slots before writing UAV so D3D11 never sees simultaneous SRV+UAV hazard.
				ID3D11ShaderResourceView* nullVsSrvs[2] = { nullptr, nullptr };
				engine::BindFrameShaderResources(context, engine::ShaderStage::kVertex, render::kFoliageBendFieldSlot, 2, nullVsSrvs);

				render::annotation::ScopedEvent event("Foliage::BendField");
				engine::ComputeOMScope scope(context, 2, 0, 1, 2);

				ID3D11Buffer* cbs[1] = { _bendCB->CB() };
				context->CSSetConstantBuffers(0, 1, cbs);
				ID3D11ShaderResourceView* srvs[2] = {
					_bendCapsules->SRV(),
					_bendDisp[prevIdx]->srv.get(),
				};
				context->CSSetShaderResources(0, 2, srvs);
				ID3D11UnorderedAccessView* uavs[2] = {
					_bendDisp[nextIdx]->uav.get(),
					_bendVel->uav.get(),
				};
				context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
				context->CSSetShader(_bendFieldCS.get(), nullptr, 0);
				context->Dispatch(kBendFieldSize / 8u, kBendFieldSize / 8u, 1u);
			}

			_bendCurrIndex = nextIdx;
		}

		BindBendField(context);
		BindWindField(context);
	}

	std::span<const FeatureDebugView> Foliage::GetDebugViews() const noexcept
	{
		static constexpr std::array views{
			FeatureDebugView{
				.id = "bend_field",
				.label = "Foliage bend field",
				.kind = FeatureDebugViewKind::kTexturePreview,
				.textureProvider = [](const Feature& a_feature) {
					return static_cast<const Foliage&>(a_feature).GetBendFieldDebugTexture();
				} },
			FeatureDebugView{ .id = "wind_field", .label = "Foliage wind gust field", .kind = FeatureDebugViewKind::kTexturePreview, .textureProvider = [](const Feature& a_feature) {
								 return static_cast<const Foliage&>(a_feature).GetWindFieldDebugTexture();
							 } }
		};
		return views;
	}

	void Foliage::SetDebugView(std::string_view a_view) noexcept
	{
		_bendDebugSelected.store(a_view == "bend_field", std::memory_order_release);
		_windDebugSelected.store(a_view == "wind_field", std::memory_order_release);
	}

	FeatureDebugTexture Foliage::GetBendFieldDebugTexture() const
	{
		FeatureDebugTexture texture{ .unavailableText = "Foliage bend field not allocated." };
		const std::uint32_t currIdx = _bendCurrIndex & 1u;
		if (!_bendDebugSelected.load(std::memory_order_acquire) || !_bendResourcesReady.load(std::memory_order_acquire) || !_bendDisp[currIdx])
			return texture;
		texture.texture = _bendDisp[currIdx]->srv.get();
		texture.width = kBendFieldSize;
		texture.height = kBendFieldSize;
		return texture;
	}

	FeatureDebugTexture Foliage::GetWindFieldDebugTexture() const
	{
		FeatureDebugTexture texture{ .unavailableText = "Foliage wind gust field not allocated." };
		const std::uint32_t currIdx = _windCurrIndex & 1u;
		if (!_windDebugSelected.load(std::memory_order_acquire) || !_windResourcesReady.load(std::memory_order_acquire) || !_windField[currIdx])
			return texture;
		texture.texture = _windField[currIdx]->srv.get();
		texture.width = kWindFieldSize;
		texture.height = kWindFieldSize;
		return texture;
	}

	void Foliage::CollectTelemetry(cs::telemetry::Sink& a_sink) const
	{
		a_sink
			.Field("operational", _injectionsOperational.load(std::memory_order_relaxed))
			.Field("overhaul_active", _settings.EnableFoliageOverhaul)
			.Field("grass_lighting", _settings.EnableGrassLighting)
			.Field("interaction_active", _settings.EnableFoliageInteraction && _bendResourcesReady.load(std::memory_order_relaxed))
			.Field("bend_capsules", static_cast<std::int64_t>(_bendActiveCapsules.load(std::memory_order_relaxed)))
			.Field("nextgen_wind_active", _settings.EnableNextGenWind && _windResourcesReady.load(std::memory_order_relaxed))
			.Field("wind_speed_mps", _windLastSpeedMps.load(std::memory_order_relaxed))
			.Field("whole_tree_cantilever", HasAnimatedBarkInSpace(_windLastSpaceId));
	}

	void Foliage::WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4)
	{
		std::uint32_t flags = 0u;
		const bool active = IsEnabled() && _injectionsOperational.load(std::memory_order_acquire) && _settings.EnableFoliageOverhaul;
		const float transStrength = std::clamp(_settings.TranslucencyStrength, 0.0f, 2.5f);
		const float transWrap = std::clamp(_settings.TranslucencyWrap, 0.10f, 0.85f);
		const float alphaSharpen = std::clamp(_settings.AlphaSharpenStrength, 0.0f, 1.0f);
		const float colorVar = std::clamp(_settings.InstanceColorVariation, 0.0f, 1.0f);
		const float grassUpBlend = std::clamp(_settings.GrassNormalUpBlend, 0.0f, 1.0f);
		const float grassRootAO = std::clamp(_settings.GrassRootAmbientOcclusion, 0.0f, 0.80f);
		const float grassRoughFloor = std::clamp(_settings.GrassRoughnessFloor, 0.30f, 0.95f);
		const float interactionStrength = std::clamp(_settings.InteractionStrength, 0.0f, 1.50f);
		const float shrubMaxHeightM = std::clamp(_settings.ShrubMaxHeightM, 1.00f, 3.50f);
		const float windStrength = std::clamp(_settings.WindStrength, 0.0f, 2.0f);
		const float trunkBendStrength = std::clamp(_settings.TrunkBendStrength, 0.0f, 2.0f);
		const float branchSwayStrength = std::clamp(_settings.BranchSwayStrength, 0.0f, 2.0f);
		const float leafFlutterStrength = std::clamp(_settings.LeafFlutterStrength, 0.0f, 2.0f);
		const float grassWindStrength = std::clamp(_settings.GrassWindStrength, 0.0f, 2.0f);

		if (active) {
			flags |= 1u;
			if (_settings.EnableTranslucency && transStrength > 1e-4f)
				flags |= 2u;
			if (_settings.DecoupleCanopyVertexAO)
				flags |= 4u;
			if (_settings.EnableAntiFlickerAlpha && alphaSharpen > 1e-4f)
				flags |= 8u;
			if (colorVar > 1e-4f)
				flags |= 16u;
			if (_settings.EnableGrassLighting)
				flags |= 32u;
			if (_settings.EnableFoliageInteraction && interactionStrength > 1e-4f && _bendResourcesReady.load(std::memory_order_acquire) && _bendInitialized)
				flags |= 64u;
			if (_settings.EnableNextGenWind && windStrength > 1e-4f && _windResourcesReady.load(std::memory_order_acquire) && _windInitialized) {
				flags |= 128u;
				if (HasAnimatedBarkInSpace(_windLastSpaceId))
					flags |= 256u;
			}
		}

		const float originWorldX = static_cast<float>(_bendOriginCellX) * kBendCellUnits;
		const float originWorldY = static_cast<float>(_bendOriginCellY) * kBendCellUnits;
		const float originWrapX = static_cast<float>(static_cast<std::uint32_t>(_bendOriginCellX) & (kBendFieldSize - 1u)) / static_cast<float>(kBendFieldSize);
		const float originWrapY = static_cast<float>(static_cast<std::uint32_t>(_bendOriginCellY) & (kBendFieldSize - 1u)) / static_cast<float>(kBendFieldSize);

		const float windOriginWorldX = static_cast<float>(_windOriginCellX) * kWindCellUnits;
		const float windOriginWorldY = static_cast<float>(_windOriginCellY) * kWindCellUnits;
		const float windOriginWrapX = static_cast<float>(static_cast<std::uint32_t>(_windOriginCellX) & (kWindFieldSize - 1u)) / static_cast<float>(kWindFieldSize);
		const float windOriginWrapY = static_cast<float>(static_cast<std::uint32_t>(_windOriginCellY) & (kWindFieldSize - 1u)) / static_cast<float>(kWindFieldSize);

		// Keep floating-point wind clocks tightly paired (prev = curr - dt) while wrapping cleanly on long sessions.
		const double clockWrap = std::floor(_windClockSec / 100000.0) * 100000.0;
		const float windClockCurr = static_cast<float>(_windClockSec - clockWrap);
		const float windClockPrev = static_cast<float>(_windClockPrevSec - clockWrap);

		a_fo4.FoliageParams0 = { transStrength, transWrap, alphaSharpen, std::bit_cast<float>(flags) };
		a_fo4.FoliageParams1 = { colorVar, grassUpBlend, grassRootAO, grassRoughFloor };
		a_fo4.FoliageBendOrigin = { originWorldX, originWorldY, originWrapX, originWrapY };
		a_fo4.FoliageBendParams = { interactionStrength, shrubMaxHeightM, _bendFieldRefZ, 1.0f / kBendWorldUnits };
		a_fo4.FoliageWindOrigin = { windOriginWorldX, windOriginWorldY, windOriginWrapX, windOriginWrapY };
		a_fo4.FoliageWindParams0 = { windStrength, trunkBendStrength, branchSwayStrength, leafFlutterStrength };
		a_fo4.FoliageWindParams1 = { grassWindStrength, windClockCurr, windClockPrev, 1.0f / kWindWorldUnits };
	}

	void Foliage::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		if (const ui::Section section{ "foliage-optics", "Next-Gen Foliage Optics" }; section) {
			field(&Settings::EnableFoliageOverhaul);
			if (_settings.EnableFoliageOverhaul) {
				field(&Settings::EnableTranslucency);
				if (_settings.EnableTranslucency) {
					field(&Settings::TranslucencyStrength, { .format = "%.2f" });
					field(&Settings::TranslucencyWrap, { .format = "%.2f" });
				}
				field(&Settings::DecoupleCanopyVertexAO);
				field(&Settings::EnableAntiFlickerAlpha);
				if (_settings.EnableAntiFlickerAlpha) {
					field(&Settings::AlphaSharpenStrength, { .format = "%.2f" });
				}
				field(&Settings::InstanceColorVariation, { .format = "%.2f" });
			}
		}
		if (_settings.EnableFoliageOverhaul) {
			if (const ui::Section section{ "foliage-grass-interaction", "Grass Lighting & Physical Interaction" }; section) {
				field(&Settings::EnableGrassLighting);
				if (_settings.EnableGrassLighting) {
					field(&Settings::GrassNormalUpBlend, { .format = "%.2f" });
					field(&Settings::GrassRootAmbientOcclusion, { .format = "%.2f" });
					field(&Settings::GrassRoughnessFloor, { .format = "%.2f" });
				}
				field(&Settings::EnableFoliageInteraction);
				if (_settings.EnableFoliageInteraction) {
					field(&Settings::InteractionStrength, { .format = "%.2f" });
					field(&Settings::InteractionStiffness, { .format = "%.2f" });
					field(&Settings::InteractionDamping, { .format = "%.2f" });
					field(&Settings::ShrubMaxHeightM, { .format = "%.2f m" });
				}
			}
			if (const ui::Section section{ "foliage-wind", "Next-Gen Hierarchical Wind" }; section) {
				field(&Settings::EnableNextGenWind);
				if (_settings.EnableNextGenWind) {
					field(&Settings::WindStrength, { .format = "%.2f" });
					field(&Settings::TrunkBendStrength, { .format = "%.2f" });
					field(&Settings::BranchSwayStrength, { .format = "%.2f" });
					field(&Settings::LeafFlutterStrength, { .format = "%.2f" });
					field(&Settings::GrassWindStrength, { .format = "%.2f" });
				}
			}
		}
	}

	namespace
	{
		struct AutoRegister
		{
			AutoRegister() { FeatureManager::Get().Register(Foliage::GetSingleton()); }
		};
		static AutoRegister _autoRegister;
	}
}
