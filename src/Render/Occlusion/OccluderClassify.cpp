#include "Render/Occlusion/OccluderClassify.h"

#include "Render/Occlusion/OccluderPasses.h"

#include <RE/B/BGSDestructibleObjectForm.h>
#include <RE/D/DestructibleObjectData.h>
#include <RE/T/TESBoundObject.h>
#include <RE/T/TESFormUtil.h>

#include <atomic>
#include <cstring>
#include <optional>

namespace cs::engine
{
	namespace
	{
		using ShaderFlag = RE::BSShaderProperty::EShaderPropertyFlag;
		using BsxFlag = RE::BSXFlags::Flag;

		std::atomic<bool> g_sceneEngineStaticPromotion{ false };

		[[nodiscard]] OccluderVerdict Rejected(OccluderReject a_reason) noexcept
		{
			return { .kind = OccluderVerdictKind::kReject, .reject = a_reason };
		}

		[[nodiscard]] const RE::NiAVObject* OwnerRoot(const RE::NiAVObject& a_object) noexcept
		{
			for (const RE::NiAVObject* node = &a_object; node; node = node->parent) {
				if (node->userData)
					return node;
			}
			return nullptr;
		}

		[[nodiscard]] bool BsxAny(const RE::NiAVObject& a_root, auto... a_flags)
		{
			static const RE::BSFixedString bsxKey{ "BSX" };
			const auto* bsx = a_root.GetExtraData<RE::BSXFlags>(bsxKey);
			return bsx && bsx->GetFlags().any(a_flags...);
		}

		// Whether a property builds occlusion passes; the base builder returns none.
		[[nodiscard]] bool BuildsOcclusionPasses(const RE::BSShaderProperty& a_property) noexcept
		{
			static const auto stub = reinterpret_cast<const std::uintptr_t*>(
				REL::Relocation<std::uintptr_t>{ RE::VTABLE::BSShaderProperty[0] }.address())[kOcclusionPassesSlot];
			return (*reinterpret_cast<const std::uintptr_t* const*>(&a_property))[kOcclusionPassesSlot] != stub;
		}

		[[nodiscard]] std::optional<OccluderReject> RejectOwner(const RE::BSGeometry& a_geometry) noexcept
		{
			const auto* owner = OwnerOf(a_geometry);
			if (!owner)
				return std::nullopt;
			if (NeverOccludes(*owner))
				return OccluderReject::kActor;
			if (IsDestructibleRef(*owner))
				return OccluderReject::kBsx;
			return std::nullopt;
		}

		[[nodiscard]] std::optional<OccluderReject> RejectLighting(
			const RE::BSLightingShaderProperty& a_property,
			const RE::BSGeometry& a_geometry,
			const OccluderPolicy& a_policy)
		{
			// FO4: the engine rejects skinned geometry before this builder runs.
			if (a_property.flags.any(ShaderFlag::kSkinned) && a_property.flags.none(ShaderFlag::kTreeAnim))
				return OccluderReject::kSkinned;

			const bool validOccluder = a_property.flags.any(ShaderFlag::kZBufferWrite) &&
			                           a_property.flags.none(
										   ShaderFlag::kRefraction,
										   ShaderFlag::kTempRefraction,
										   ShaderFlag::kLODLandscape,
										   ShaderFlag::kEyeReflect,
										   ShaderFlag::kDecal,
										   ShaderFlag::kDynamicDecal);
			if (!validOccluder)
				return OccluderReject::kFlags;
			if (!(a_geometry.worldBound.fRadius > a_policy.minOccluderRadius))
				return OccluderReject::kRadius;

			// Only occluders above a probe lie on its ray to the sky
			if (a_policy.BelowGrid(a_geometry.worldBound))
				return OccluderReject::kBelowGrid;
			if (const auto owner = RejectOwner(a_geometry))
				return owner;

			const RE::BSFadeNode* fadeNode = nullptr;
			for (const RE::NiAVObject* anc = &a_geometry; anc; anc = anc->parent) {
				if (IsDestructionNode(*anc))
					return OccluderReject::kBsx;
				if (!fadeNode && anc != &a_geometry)
					fadeNode = const_cast<RE::NiAVObject*>(anc)->IsFadeNode();
			}
			// FO4: only the REFR's root fade node carries userData, never leaf geometry.
			if (fadeNode) {
				if (BsxAny(*fadeNode, BsxFlag::kRagdoll, BsxFlag::kDynamic, BsxFlag::kNeedsTransformUpdate,
						BsxFlag::kMagicShaderParticles, BsxFlag::kBreakable, BsxFlag::kSearchedBreakable))
					return OccluderReject::kBsx;
				if (fadeNode->userData && BsxAny(*fadeNode, BsxFlag::kAddon, BsxFlag::kLights)) {
					// Phase G2s: controllerless kSTAT/kSCOL streetlamps and architecture carrying attached
					// light/addon markers are rigid static geometry (Workshop/script edits caught by TrySuppress).
					bool allowRigidStat = false;
					if (g_sceneEngineStaticPromotion.load(std::memory_order_acquire)) {
						const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(fadeNode->userData);
						const auto* base = ref ? ref->GetObjectReference() : nullptr;
						if (base) {
							const auto ft = base->GetFormType();
							allowRigidStat = (ft == RE::ENUM_FORM_ID::kSTAT || ft == RE::ENUM_FORM_ID::kSCOL);
						}
					}
					if (!allowRigidStat)
						return OccluderReject::kBsx;
				}
			}
			return std::nullopt;
		}

		// Engine-animated transforms change without a scene event.
		[[nodiscard]] bool MovesUnseen(const RE::BSGeometry& a_geometry)
		{
			const bool promoteStatics = g_sceneEngineStaticPromotion.load(std::memory_order_acquire);
			for (const RE::NiAVObject* node = &a_geometry; node; node = node->parent) {
				if (node->controllers)
					return true;
				if (node->userData) {
					if (!BsxAny(*node, BsxFlag::kAnimated, BsxFlag::kArticulated))
						return false;
					if (promoteStatics) {
						// Phase G1 root-cause fix (G0 RenderDoc audit): ~87.2% of un-precombined Boston static
						// architecture (kSTAT/kSCOL) carries exporter-dirty BSXFlags::kAnimated/kArticulated
						// despite having zero NiTimeControllers. Keep doors/activators/movables conservative;
						// Workshop/script moves of kSTAT/kSCOL are caught immediately by SetTransform hooks + TrySuppress.
						const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(node->userData);
						const auto* base = ref ? ref->GetObjectReference() : nullptr;
						if (base) {
							const auto ft = base->GetFormType();
							if (ft == RE::ENUM_FORM_ID::kSTAT || ft == RE::ENUM_FORM_ID::kSCOL)
								return false;
						}
					}
					return true;
				}
			}
			return false;
		}
	}

	void SetSceneEngineStaticPromotion(bool a_enabled) noexcept
	{
		g_sceneEngineStaticPromotion.store(a_enabled, std::memory_order_release);
	}

	bool IsSceneEngineStaticPromotionEnabled() noexcept
	{
		return g_sceneEngineStaticPromotion.load(std::memory_order_acquire);
	}

	const RE::TESObjectREFR* OwnerOf(const RE::NiAVObject& a_object) noexcept
	{
		const auto* root = OwnerRoot(a_object);
		return root ? reinterpret_cast<const RE::TESObjectREFR*>(root->userData) : nullptr;
	}

	bool NeverOccludes(const RE::TESObjectREFR& a_ref) noexcept
	{
		// Actors move every frame; accumulated probes would smear their parts.
		return a_ref.GetFormType() == RE::ENUM_FORM_ID::kACHR;
	}

	bool IsDestructibleRef(const RE::TESObjectREFR& a_ref) noexcept
	{
		const auto* base = a_ref.GetObjectReference();
		if (!base)
			return false;
		const auto* destr = base->As<RE::BGSDestructibleObjectForm>();
		return destr && destr->data && destr->data->numStages > 0;
	}

	bool IsDestructionNode(const RE::NiAVObject& a_node) noexcept
	{
		const char* name = a_node.name.c_str();
		return name && ::_stricmp(name, "DestructionNode") == 0;
	}

	OccluderVerdict ClassifyOccluder(
		const RE::BSShaderProperty* a_property,
		RE::BSGeometry& a_geometry,
		const OccluderPolicy& a_policy,
		ClassifyStage a_stage)
	{
		const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(a_property);
		if (!lighting && !(a_property && BuildsOcclusionPasses(*a_property)))
			return Rejected(OccluderReject::kNoPasses);
		if (const auto reject = lighting ? RejectLighting(*lighting, a_geometry, a_policy) : RejectOwner(a_geometry))
			return Rejected(*reject);
		OccluderVerdict verdict;
		if (!lighting || a_stage == ClassifyStage::kRejectOnly)
			return verdict;
		verdict.kind = OccluderVerdictKind::kFallback;
		if (MovesUnseen(a_geometry)) {
			verdict.batch.fallback = BatchFallback::kMoving;
			return verdict;
		}
		verdict.batch = ClassifyBatchable(*lighting, a_geometry, OcclusionTechnique(*lighting, a_geometry));
		if (!verdict.batch.fallback)
			verdict.kind = OccluderVerdictKind::kRecord;
		return verdict;
	}
}
