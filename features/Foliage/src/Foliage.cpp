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
#include "Render/RendererContext.h"
#include "Render/ShaderSubclassHooks.h"
#include "Render/SharedDataLayout.h"
#include "Render/SubstrateSlots.h"
#include "Telemetry/Telemetry.h"
#include "Utils/CSUtil.h"

namespace cs::features
{
	namespace
	{
		constexpr const wchar_t* kBendFieldShaderPath = L"Data\\Shaders\\FO4\\Foliage\\FoliageBendFieldCS.hlsl";
		constexpr float kUnitsToMeters = 1.0f / Foliage::kUnitsPerMeter;
		constexpr float kMaxBendMeters = 0.78f;

		// Formats whose sampled RGB carries an explicit Blue channel (BC7/RGBA/BC1..BC3).
		// Two-channel BC5_UNORM returns B == 0 by D3D11 spec, so checking format distinguishes
		// Next-Gen BC7 leaf atlases (where B == 0 means opaque woody twigs!) from vanilla BC5 leaves.
		[[nodiscard]] bool HasBlueChannel(DXGI_FORMAT a_format) noexcept
		{
			switch (a_format) {
			case DXGI_FORMAT_BC1_UNORM:
			case DXGI_FORMAT_BC1_UNORM_SRGB:
			case DXGI_FORMAT_BC2_UNORM:
			case DXGI_FORMAT_BC2_UNORM_SRGB:
			case DXGI_FORMAT_BC3_UNORM:
			case DXGI_FORMAT_BC3_UNORM_SRGB:
			case DXGI_FORMAT_BC7_UNORM:
			case DXGI_FORMAT_BC7_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8X8_UNORM:
			case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
			case DXGI_FORMAT_R11G11B10_FLOAT:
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
			const bool isTwoSidedBacklitLeaf =
				isAlphaTest && property->flags.any(Flag::kTwoSided) && material &&
				(material->subSurfaceLightRolloff > 0.01f || material->backLightPower > 0.01f);

			if (!(isGrass || (isTreeAnim && isAlphaTest) || isTwoSidedBacklitLeaf))
				return 0.0f;

			const bool hasBlue = material && HasBlueChannel(cs::engine::GetTextureFormat(material->smoothnessSpecMaskTexture.get()));
			return hasBlue ? -2.0f : -1.0f;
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
			return;
		}

		const bool ready = _bendCB && _bendCapsules && _bendDisp[0] && _bendDisp[1] && _bendVel && _bendWrapSampler && _bendFieldCS;
		_bendResourcesReady.store(ready, std::memory_order_release);
		_bendResetQueued.store(true, std::memory_order_release);
	}

	bool Foliage::ReloadShaders(std::string& a_error)
	{
		if (!CompileBendFieldShader(a_error))
			return false;
		const bool ready = _bendCB && _bendCapsules && _bendDisp[0] && _bendDisp[1] && _bendVel && _bendWrapSampler && _bendFieldCS;
		_bendResourcesReady.store(ready, std::memory_order_release);
		_bendResetQueued.store(true, std::memory_order_release);
		return true;
	}

	void Foliage::BindBendField(ID3D11DeviceContext* a_context) const noexcept
	{
		if (!a_context || !_bendResourcesReady.load(std::memory_order_acquire))
			return;
		const std::uint32_t currIdx = _bendCurrIndex & 1u;
		const std::uint32_t prevIdx = currIdx ^ 1u;
		ID3D11ShaderResourceView* srvs[2] = {
			_bendDisp[currIdx]->srv.get(),
			_bendDisp[prevIdx]->srv.get(),
		};
		engine::BindFrameShaderResources(a_context, engine::ShaderStage::kVertex, render::kFoliageBendFieldSlot, 2, srvs);
		ID3D11SamplerState* sampler = _bendWrapSampler.get();
		engine::SetStageBindings(a_context, engine::ShaderStage::kVertex, render::kFoliageBendSamplerSlot, 1, &sampler);
	}

	void Foliage::Prepass()
	{
		if (!IsEnabled() || !_injectionsOperational.load(std::memory_order_acquire) || !_bendResourcesReady.load(std::memory_order_acquire))
			return;

		auto* context = engine::GetImmediateContext();
		if (!context)
			return;

		const bool interactionWanted = _settings.EnableFoliageOverhaul && _settings.EnableFoliageInteraction;
		if (!interactionWanted) {
			if (_bendWasActive) {
				_bendWasActive = false;
				_bendResetQueued.store(true, std::memory_order_release);
				_bendActiveCapsules.store(0u, std::memory_order_relaxed);
			}
			// Keep valid bound views so toggling interaction live mid-frame never reads unbound SRVs.
			render::profiling::MarkPassSkipped("Foliage::BendField");
			BindBendField(context);
			return;
		}

		const std::uint32_t frameNum = engine::GetFrameCount();
		if (frameNum != _bendLastFrame) {
			_bendLastFrame = frameNum;

			auto* player = RE::PlayerCharacter::GetSingleton();
			const auto camRecord = engine::GetCapturedWorldCameraRecord(frameNum);

			float centerX = 0.0f;
			float centerY = 0.0f;
			float centerZ = 0.0f;
			bool haveCenter = false;
			if (player && player->Is3DLoaded()) {
				const auto p = player->GetPosition();
				centerX = p.x;
				centerY = p.y;
				centerZ = p.z;
				haveCenter = true;
			} else if (camRecord) {
				centerX = camRecord->PosAdjust.x;
				centerY = camRecord->PosAdjust.y;
				centerZ = camRecord->PosAdjust.z;
				haveCenter = true;
			}

			if (!haveCenter) {
				BindBendField(context);
				return;
			}

			// Detect worldspace / interior cell transitions or large teleports for clean 1-frame reset.
			std::uint32_t spaceId = 0u;
			if (const auto* tes = RE::TES::GetSingleton()) {
				if (tes->interiorCell)
					spaceId = tes->interiorCell->GetFormID();
				else if (tes->worldSpace)
					spaceId = tes->worldSpace->GetFormID();
			}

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

			const auto* timer = RE::BSTimer::GetSingleton();
			const bool paused = render::GetFrameState().paused;
			const float dt = paused ? 0.0f : std::clamp(timer ? timer->delta : 0.0f, 0.0f, 1.0f / 30.0f);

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
				} }
		};
		return views;
	}

	void Foliage::SetDebugView(std::string_view a_view) noexcept
	{
		_bendDebugSelected.store(a_view == "bend_field", std::memory_order_release);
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

	void Foliage::CollectTelemetry(cs::telemetry::Sink& a_sink) const
	{
		a_sink
			.Field("operational", _injectionsOperational.load(std::memory_order_relaxed))
			.Field("overhaul_active", _settings.EnableFoliageOverhaul)
			.Field("grass_lighting", _settings.EnableGrassLighting)
			.Field("interaction_active", _settings.EnableFoliageInteraction && _bendResourcesReady.load(std::memory_order_relaxed))
			.Field("bend_capsules", static_cast<std::int64_t>(_bendActiveCapsules.load(std::memory_order_relaxed)));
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
		}

		const float originWorldX = static_cast<float>(_bendOriginCellX) * kBendCellUnits;
		const float originWorldY = static_cast<float>(_bendOriginCellY) * kBendCellUnits;
		const float originWrapX = static_cast<float>(static_cast<std::uint32_t>(_bendOriginCellX) & (kBendFieldSize - 1u)) / static_cast<float>(kBendFieldSize);
		const float originWrapY = static_cast<float>(static_cast<std::uint32_t>(_bendOriginCellY) & (kBendFieldSize - 1u)) / static_cast<float>(kBendFieldSize);

		a_fo4.FoliageParams0 = { transStrength, transWrap, alphaSharpen, std::bit_cast<float>(flags) };
		a_fo4.FoliageParams1 = { colorVar, grassUpBlend, grassRootAO, grassRoughFloor };
		a_fo4.FoliageBendOrigin = { originWorldX, originWorldY, originWrapX, originWrapY };
		a_fo4.FoliageBendParams = { interactionStrength, shrubMaxHeightM, _bendFieldRefZ, 1.0f / kBendWorldUnits };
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
