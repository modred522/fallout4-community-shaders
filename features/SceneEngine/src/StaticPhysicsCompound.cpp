#include "StaticPhysicsCompound.h"

#include "Log.h"
#include "Render/HookRegistry.h"
#include "Render/Occlusion/OccluderScene.h"

#include <RE/B/BSSpinLock.h>
#include <RE/B/bhkNPCollisionObject.h>
#include <RE/B/bhkPhysicsSystem.h>
#include <RE/B/bhkPickData.h>
#include <RE/B/bhkWorld.h>
#include <RE/B/bhkWorldM.h>
#include <RE/C/CFilter.h>
#include <RE/C/COL_LAYER.h>
#include <RE/G/GridCellArray.h>
#include <RE/H/hkContainerHeapAllocator.h>
#include <RE/H/hkTransform.h>
#include <RE/H/hknpBSWorld.h>
#include <RE/H/hknpBody.h>
#include <RE/H/hknpBodyCinfo.h>
#include <RE/H/hknpBodyId.h>
#include <RE/H/hknpCollisionFlags.h>
#include <RE/H/hknpMaskedShape.h>
#include <RE/H/hknpPhysicsSystem.h>
#include <RE/H/hknpShape.h>
#include <RE/H/hknpShapeInstance.h>
#include <RE/H/hknpShapeInstanceId.h>
#include <RE/H/hknpShapeType.h>
#include <RE/H/hknpStaticCompoundShape.h>
#include <RE/H/hknpStaticCompoundShapeKeyMask.h>
#include <RE/H/hknpWorld.h>
#include <RE/N/NiAVObject.h>
#include <RE/N/NiNode.h>
#include <RE/T/TES.h>
#include <RE/T/TESBoundObject.h>
#include <RE/T/TESObjectCELL.h>
#include <RE/T/TESObjectREFR.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cs::features::scene_engine
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.sceneengine.physics");

		// Capped at 256 instances per compound body (<= 8 shapeKey bits), leaving >= 24 bits for child shapes
		// so 32-bit Havok shapeKeys never overflow (verified <= 22 child shapeKey bits).
		constexpr std::size_t kMaxInstancesPerCompound = 256u;
		constexpr std::size_t kMinGroupSizeToCompound = 4u;
		constexpr std::uint8_t kMaxChildShapeKeyBits = 22u;
		constexpr std::uint32_t kMaxCellsToCompoundPerStep = 4u;
		constexpr std::uint32_t kInvalidBroadPhaseId = 0xFFFFFFFFu;
		constexpr std::uint32_t kInvalidBodyIdValue = 0x7FFFFFFFu;
		constexpr std::uint32_t kDefaultShapeInstanceFlags = 0x3F000040u;
		constexpr std::size_t kBhkNPCollisionRemoveFromWorldSlot = 0x2F;
		constexpr std::size_t kBhkWorldDtorVtableSlot = 0x00;
		constexpr std::uint32_t kScanIntervalSteps = 10u;

		// Verified OG 1.10.163 (f4_decomp byte-matched + version-1-10-163-0.bin) & AE/NG (1.11.240 disassembly) IDs.
		inline constexpr REL::VariantID kIdShapeInstanceSetShape{ 868770, 2257218 };
		inline constexpr REL::VariantID kIdShapeInstanceSetTransform{ 1387039, 2257219 };
		inline constexpr REL::VariantID kIdCompoundShapeCinfoCtor{ 1066123, 2257225 };
		inline constexpr REL::VariantID kIdStaticCompoundShapeCtor{ 184740, 2280860 };
		inline constexpr REL::VariantID kIdMaskedShapeCtor{ 236588, 2280866 };
		inline constexpr REL::VariantID kIdWorldDestroyBodies{ 1037327, 2255684 };

		struct CompoundShapeCinfo
		{
			const RE::hknpShapeInstance* m_instances = nullptr;   // 0x00
			std::int32_t m_numInstances = 0;                      // 0x08
			std::int32_t m_maxNumInstances = 0;                   // 0x0C
			bool m_isMutable = false;                             // 0x10
			std::byte pad11[7]{};                                 // 0x11
			const void* m_mutationSignals = nullptr;              // 0x18
			RE::hknpShapeInstanceId* m_instanceIdsOut = nullptr;  // 0x20
		};
		static_assert(sizeof(CompoundShapeCinfo) == 0x28);

		struct HavokBuilderApi
		{
			using SetShapeFn = void (*)(RE::hknpShapeInstance*, const RE::hknpShape*);
			using SetTransformFn = void (*)(RE::hknpShapeInstance*, const RE::hkTransformf&);
			using CinfoCtorFn = CompoundShapeCinfo* (*)(CompoundShapeCinfo*, const RE::hknpShapeInstance*, std::int32_t, const void*);
			using StaticCompoundCtorFn = RE::hknpStaticCompoundShape* (*)(RE::hknpStaticCompoundShape*, const CompoundShapeCinfo&);
			using MaskedShapeCtorFn = RE::hknpMaskedShape* (*)(RE::hknpMaskedShape*, const RE::hknpShape*);
			using CreateBodyFn = RE::hknpBodyId& (*)(RE::hknpWorld*,
				RE::hknpBodyId&,
				const RE::hknpBodyCinfo&,
				RE::hknpWorld::AdditionMode,
				RE::hkFlags<RE::hknpWorld::AdditionFlagsEnum, std::uint8_t>);
			using DestroyBodiesFn = void (*)(RE::hknpWorld*, const RE::hknpBodyId*, std::int32_t, std::int32_t);

			SetShapeFn setShape = nullptr;
			SetTransformFn setTransform = nullptr;
			CinfoCtorFn cinfoCtor = nullptr;
			StaticCompoundCtorFn staticCompoundCtor = nullptr;
			MaskedShapeCtorFn maskedShapeCtor = nullptr;
			CreateBodyFn createBody = nullptr;
			DestroyBodiesFn destroyBodies = nullptr;
			bool resolved = false;

			bool Resolve()
			{
				if (resolved)
					return true;

				setShape = reinterpret_cast<SetShapeFn>(kIdShapeInstanceSetShape.address());
				setTransform = reinterpret_cast<SetTransformFn>(kIdShapeInstanceSetTransform.address());
				cinfoCtor = reinterpret_cast<CinfoCtorFn>(kIdCompoundShapeCinfoCtor.address());
				staticCompoundCtor = reinterpret_cast<StaticCompoundCtorFn>(kIdStaticCompoundShapeCtor.address());
				maskedShapeCtor = reinterpret_cast<MaskedShapeCtorFn>(kIdMaskedShapeCtor.address());
				createBody = reinterpret_cast<CreateBodyFn>(RE::ID::hknpWorld::CreateBody.address());
				destroyBodies = reinterpret_cast<DestroyBodiesFn>(kIdWorldDestroyBodies.address());

				resolved = setShape && setTransform && cinfoCtor &&
				           staticCompoundCtor && maskedShapeCtor && createBody && destroyBodies;
				return resolved;
			}
		};

		// Virtual calls on hknpStaticCompoundShapeKeyMask (verified in AE vtable slots 0x02 & 0x03).
		void KeyMaskSetShapeKeyEnabled(RE::hknpShapeKeyMask* a_mask, std::uint32_t a_shapeKey, bool a_enabled) noexcept
		{
			if (!a_mask)
				return;
			using fn_t = void (*)(RE::hknpShapeKeyMask*, std::uint32_t, bool);
			auto** vtbl = *reinterpret_cast<void***>(a_mask);
			reinterpret_cast<fn_t>(vtbl[2])(a_mask, a_shapeKey, a_enabled);
		}

		void KeyMaskUpdateInternalState(RE::hknpShapeKeyMask* a_mask) noexcept
		{
			if (!a_mask)
				return;
			using fn_t = void (*)(RE::hknpShapeKeyMask*);
			auto** vtbl = *reinterpret_cast<void***>(a_mask);
			reinterpret_cast<fn_t>(vtbl[3])(a_mask);
		}

		struct GroupKey
		{
			// Low 16 bits of CFilter (COL_LAYER + BIPED_PART + flags); non-linked static bodies only
			// require a non-zero non-dynamic systemGroup (verified in hknpBSCustomCollisionFilter+0x188A903).
			std::uint16_t filterLow16 = 0;
			bool zeroSystemGroup = false;
			std::uint16_t materialId = 0;
			std::uint8_t qualityId = 0;
			std::int32_t bodyFlags = 0;

			bool operator==(const GroupKey& a_rhs) const noexcept = default;
		};

		struct GroupKeyHash
		{
			std::size_t operator()(const GroupKey& a_k) const noexcept
			{
				std::size_t h = std::hash<std::uint16_t>{}(a_k.filterLow16);
				h ^= std::hash<bool>{}(a_k.zeroSystemGroup) + 0x9e3779b9u + (h << 6) + (h >> 2);
				h ^= std::hash<std::uint16_t>{}(a_k.materialId) + 0x9e3779b9u + (h << 6) + (h >> 2);
				h ^= std::hash<std::uint8_t>{}(a_k.qualityId) + 0x9e3779b9u + (h << 6) + (h >> 2);
				h ^= std::hash<std::int32_t>{}(a_k.bodyFlags) + 0x9e3779b9u + (h << 6) + (h >> 2);
				return h;
			}
		};

		struct CandidateBody
		{
			RE::TESFormID refFormId = 0;
			RE::ObjectRefHandle refHandle{};
			RE::bhkNPCollisionObject* colObj = nullptr;
			RE::hknpPhysicsSystem* origSystem = nullptr;
			RE::hknpBodyId origBodyId{};
			const RE::hknpShape* shape = nullptr;
			RE::hkTransformf transform{};
			RE::NiBound worldBound{};
			std::uint32_t rawCollisionFilterInfo = 0;
			GroupKey groupKey{};
		};

		struct CompoundMember
		{
			RE::TESFormID refFormId = 0;
			RE::ObjectRefHandle refHandle{};
			RE::bhkNPCollisionObject* colObj = nullptr;
			std::int16_t instanceId = -1;
			RE::NiBound worldBound{};
			bool maskedOut = false;
		};

		struct CompoundRecord
		{
			RE::TESFormID cellFormId = 0;
			RE::bhkWorld* bhkWorld = nullptr;
			RE::hknpBSWorld* hknpWorld = nullptr;
			RE::hknpBodyId bodyId{};
			RE::hknpMaskedShape* maskedShape = nullptr;              // owns 1 refcount
			const RE::hknpStaticCompoundShape* coreShape = nullptr;  // borrowed from maskedShape
			std::uint8_t numShapeKeyBits = 0;
			std::uint32_t collisionFilterInfo = 0;
			std::vector<CompoundMember> members;
			// Indexed by instanceId -> index into members (O(1) pick resolution).
			std::vector<std::int32_t> instanceIdToMember;
		};

		struct MemberLocator
		{
			std::uint32_t compoundBodyId = kInvalidBodyIdValue;
			std::uint32_t memberIndex = 0;
		};

		struct QueuedSyncEvent
		{
			engine::SceneEventKind kind = engine::SceneEventKind::kRef;
			bool attach = false;
			RE::TESFormID formId = 0;
			bool restoreIndividual = false;
		};

		struct PendingColEviction
		{
			const RE::bhkNPCollisionObject* colObj = nullptr;
			bool restoreIndividual = false;
			bool hasTransform = false;
			RE::hkTransformf transform{};
		};

		struct WorldBucket
		{
			RE::bhkWorld* bhkWorld = nullptr;
			RE::hknpBSWorld* hknpWorld = nullptr;
			std::unordered_map<std::uint32_t, std::unique_ptr<CompoundRecord>> byBodyId;
			std::unordered_map<RE::TESFormID, std::vector<std::uint32_t>> byCellId;
			std::unordered_map<RE::TESFormID, std::vector<MemberLocator>> byRefId;
			std::unordered_map<const RE::bhkNPCollisionObject*, MemberLocator> byColObj;
			std::unordered_set<RE::TESFormID> processedCells;
			std::unordered_set<RE::TESFormID> evictedRefs;
		};

		struct CompoundState
		{
			HavokBuilderApi api;
			std::atomic<bool> hooksInstalled{ false };
			std::atomic<bool> enabled{ false };
			std::atomic<bool> active{ false };
			std::atomic<bool> firstBatchLogged{ false };
			std::atomic<bool> worldAuditLogged{ false };
			std::atomic<bool> extCellAuditLogged{ false };
			std::atomic<bool> intCellAuditLogged{ false };

			std::atomic<std::uint32_t> compoundedCells{ 0 };
			std::atomic<std::uint32_t> compoundBodies{ 0 };
			std::atomic<std::uint32_t> compoundedInstances{ 0 };
			std::atomic<std::uint32_t> broadPhaseBodiesLive{ 0 };
			std::atomic<std::uint32_t> totalAllocatedBodies{ 0 };
			std::atomic<std::uint64_t> keyMaskEvictions{ 0 };
			std::atomic<std::uint64_t> restoredBodies{ 0 };
			std::atomic<std::uint64_t> pickResolutions{ 0 };
			std::atomic<float> lastBuildMs{ 0.0f };

			// Guarded by mapLock for pick queries (shared_lock) and main-thread updates (unique_lock).
			// Partitioned per live bhkWorld* so interior <-> exterior transitions never orphan still-live compounds.
			std::shared_mutex mapLock;
			RE::bhkWorld* activeBhkWorld = nullptr;
			RE::hknpBSWorld* activeHknpWorld = nullptr;
			std::unordered_map<RE::bhkWorld*, WorldBucket> worlds;
			std::unordered_map<RE::hknpBSWorld*, RE::bhkWorld*> hknpToBhk;

			std::mutex queueLock;
			std::vector<QueuedSyncEvent> pendingEvents;
			std::vector<PendingColEviction> pendingColEvictions;
			std::atomic<bool> pendingTeardownAll{ false };
			std::atomic<bool> pendingTeardownRestore{ true };

			std::uint32_t stepCounter = 0u;
		};

		thread_local bool t_inInternalPhysicsMutation = false;

		struct InternalMutationGuard
		{
			bool prev;
			InternalMutationGuard() noexcept : prev(t_inInternalPhysicsMutation) { t_inInternalPhysicsMutation = true; }
			~InternalMutationGuard() noexcept { t_inInternalPhysicsMutation = prev; }
		};

		CompoundState& GetState()
		{
			static auto* state = new CompoundState;
			return *state;
		}

		void KeyMaskDeleteChild(RE::hknpShapeKeyMask* a_mask) noexcept
		{
			if (!a_mask)
				return;
			using dtor_t = void (*)(RE::hknpShapeKeyMask*, std::uint32_t);
			auto** vtbl = *reinterpret_cast<void***>(a_mask);
			reinterpret_cast<dtor_t>(vtbl[0])(a_mask, 1u);
		}

		[[nodiscard]] bool IsStaticWorldCollisionLayer(RE::COL_LAYER a_layer) noexcept
		{
			using Lyr = RE::COL_LAYER;
			switch (a_layer) {
			case Lyr::kStatic:
			case Lyr::kTransparent:
			case Lyr::kTrees:
			case Lyr::kProps:
			case Lyr::kTerrain:
			case Lyr::kGround:
			case Lyr::kTransparentSmall:
			case Lyr::kInvisibleWall:
			case Lyr::kStairHelper:
			case Lyr::kCollisionBox:
			case Lyr::kLOS:
				return true;
			default:
				return false;
			}
		}

		[[nodiscard]] bool IsEligibleChildShapeType(RE::hknpShapeType::Enum a_type) noexcept
		{
			using T = RE::hknpShapeType::Enum;
			switch (a_type) {
			case T::kConvex:
			case T::kConvexPolytope:
			case T::kSphere:
			case T::kCapsule:
			case T::kTriangle:
			case T::kCompressedMesh:
			case T::kExternMesh:
			case T::kStaticCompound:
			case T::kScaledConvex:
				return true;
			default:
				return false;
			}
		}

		[[nodiscard]] bool IsEligibleStaticRef(RE::TESObjectREFR& a_ref) noexcept
		{
			if (a_ref.IsDeleted() || a_ref.IsDisabled())
				return false;
			const auto* base = a_ref.GetObjectReference();
			if (!base)
				return false;
			const auto ft = base->GetFormType();
			// Strictly rigid world architecture/static collections/trees; never doors, containers, activators, furniture, clutter, traps, lights.
			if (ft != RE::ENUM_FORM_ID::kSTAT && ft != RE::ENUM_FORM_ID::kSCOL && ft != RE::ENUM_FORM_ID::kTREE)
				return false;
			return true;
		}

		void CollectCollisionObjects(
			RE::NiAVObject* a_obj,
			std::vector<RE::bhkNPCollisionObject*>& a_out,
			std::uint32_t a_depth) noexcept
		{
			if (!a_obj || a_depth > 4u)
				return;
			// Skip any node carrying time controllers (animated static props/machinery).
			if (a_obj->controllers)
				return;

			if (auto* colBase = a_obj->collisionObject.get()) {
				if (auto* npCol = netimmerse_cast<RE::bhkNPCollisionObject*>(colBase)) {
					a_out.push_back(npCol);
				}
			}
			if (auto* node = a_obj->IsNode()) {
				for (const auto& child : node->children) {
					if (child) {
						CollectCollisionObjects(child.get(), a_out, a_depth + 1u);
					}
				}
			}
		}

		[[nodiscard]] RE::bhkWorld* GetActiveGameplayWorld() noexcept
		{
			const auto* tes = RE::TES::GetSingleton();
			if (!tes)
				return nullptr;
			if (tes->interiorCell && tes->interiorCell->IsAttached()) {
				return tes->interiorCell->GetbhkWorld();
			}
			if (const auto* grid = tes->gridCells; grid && grid->dimension > 0u) {
				const std::uint32_t center = grid->dimension / 2u;
				if (const auto* cell = grid->GetCell(center, center); cell && cell->IsAttached()) {
					return cell->GetbhkWorld();
				}
			}
			return nullptr;
		}

		void RefreshStatsLocked(CompoundState& a_st, RE::hknpBSWorld* a_world) noexcept
		{
			std::uint32_t totalCells = 0u;
			std::uint32_t totalBodies = 0u;
			std::uint32_t activeInstances = 0u;
			for (const auto& [wPtr, wb] : a_st.worlds) {
				totalCells += static_cast<std::uint32_t>(wb.byCellId.size());
				totalBodies += static_cast<std::uint32_t>(wb.byBodyId.size());
				for (const auto& [id, rec] : wb.byBodyId) {
					for (const auto& m : rec->members) {
						if (!m.maskedOut)
							++activeInstances;
					}
				}
			}
			a_st.compoundedCells.store(totalCells, std::memory_order_relaxed);
			a_st.compoundBodies.store(totalBodies, std::memory_order_relaxed);
			a_st.compoundedInstances.store(activeInstances, std::memory_order_relaxed);
			a_st.active.store(totalBodies > 0u, std::memory_order_relaxed);

			if (a_world) {
				RE::BSAutoReadLock rlock(a_world->m_worldLock);
				const auto& bodies = a_world->m_bodyManager.m_bodies;
				std::uint32_t inBp = 0u;
				const std::int32_t count = bodies.size();
				for (std::int32_t i = 0; i < count; ++i) {
					const auto& b = bodies[i];
					if (b.m_flags.any(RE::hknpCollisionFlags::kIsStatic, RE::hknpCollisionFlags::kIsDynamic) &&
						b.m_broadPhaseId != kInvalidBroadPhaseId) {
						++inBp;
					}
				}
				a_st.broadPhaseBodiesLive.store(inBp, std::memory_order_relaxed);
				a_st.totalAllocatedBodies.store(a_world->m_bodyManager.m_numAllocatedBodies, std::memory_order_relaxed);
			}
		}

		// Restores an individual ref's original single-body hknpPhysicsSystem to bhkWorld (main thread).
		void RestoreMemberBodyIfAlive(
			RE::bhkWorld* a_bhkWorld,
			const CompoundMember& a_member,
			const RE::hkTransformf* a_overrideTransform = nullptr) noexcept
		{
			if (!a_bhkWorld || !a_member.colObj)
				return;
			const auto ref = a_member.refHandle.get();
			if (!ref || ref->IsDeleted() || ref->IsDisabled())
				return;
			auto* root3D = ref->Get3D();
			if (!root3D)
				return;
			// Confirm the collision object is still attached to this ref's live 3D tree (prevents UAF).
			std::vector<RE::bhkNPCollisionObject*> liveCols;
			CollectCollisionObjects(root3D, liveCols, 0u);
			for (auto* col : liveCols) {
				if (col == a_member.colObj) {
					if (auto* sys = col->system.get(); sys && sys->systemInstance) {
						a_bhkWorld->AddPhysicsSystem(sys->systemInstance.get(), /*a_startActive=*/false);
						if (a_overrideTransform) {
							RE::hkTransformf xform = *a_overrideTransform;
							(void)col->SetTransform(xform);
						}
						GetState().restoredBodies.fetch_add(1u, std::memory_order_relaxed);
					}
					break;
				}
			}
		}

		// Masks out a single compounded member via 1-bit hknpStaticCompoundShapeKeyMask + contact cache rebuild
		// and dispatches dirty bounds to Render/Shadow/GI (4-end atomic sync).
		bool MaskOutMemberLocked(
			CompoundState& a_st,
			WorldBucket& a_wb,
			const MemberLocator& a_loc,
			bool a_restoreIndividual,
			const RE::hkTransformf* a_overrideTransform = nullptr) noexcept
		{
			auto it = a_wb.byBodyId.find(a_loc.compoundBodyId);
			if (it == a_wb.byBodyId.end())
				return false;
			auto& rec = *it->second;
			if (a_loc.memberIndex >= rec.members.size())
				return false;
			auto& member = rec.members[a_loc.memberIndex];
			if (member.maskedOut)
				return false;

			member.maskedOut = true;
			if (rec.maskedShape && rec.maskedShape->m_mask && rec.hknpWorld && rec.numShapeKeyBits > 0u && member.instanceId >= 0) {
				const std::uint32_t shift = 32u - static_cast<std::uint32_t>(rec.numShapeKeyBits);
				const std::uint32_t shapeKey = static_cast<std::uint32_t>(member.instanceId) << shift;
				{
					RE::BSAutoWriteLock wlock(rec.hknpWorld->m_worldLock);
					// For composite children (e.g. hknpCompressedMeshShape), hknpStaticCompoundShapeKeyMask::ctor
					// populates m_instanceMasks[instanceId]. Drop that child mask first so SetShapeKeyEnabled
					// clears the entire instance's BVH leaf bit instead of only sub-triangle 0.
					auto* compoundMask = static_cast<RE::hknpStaticCompoundShapeKeyMask*>(rec.maskedShape->m_mask);
					if (member.instanceId < compoundMask->m_instanceMasks.size()) {
						auto*& childMask = compoundMask->m_instanceMasks[member.instanceId];
						if (childMask) {
							KeyMaskDeleteChild(childMask);
							childMask = nullptr;
						}
					}
					KeyMaskSetShapeKeyEnabled(rec.maskedShape->m_mask, shapeKey, /*a_enabled=*/false);
					KeyMaskUpdateInternalState(rec.maskedShape->m_mask);
					rec.hknpWorld->SetBodyCollisionFilterInfo(
						rec.bodyId,
						rec.collisionFilterInfo,
						RE::hknpWorld::RebuildCachesMode::kRebuild);
				}
				a_st.keyMaskEvictions.fetch_add(1u, std::memory_order_relaxed);
			}

			if (member.worldBound.fRadius > 0.0f) {
				engine::NoteOccluderSceneDirtyBound(member.worldBound);
				engine::StaticSceneRegistry::NoteExternalShadowDirty(member.worldBound);
			}

			if (a_restoreIndividual && rec.bhkWorld) {
				RestoreMemberBodyIfAlive(rec.bhkWorld, member, a_overrideTransform);
			}
			return true;
		}

		void DestroyCompoundRecordLocked(
			CompoundState& a_st,
			WorldBucket& a_wb,
			CompoundRecord& a_rec,
			bool a_restoreOriginalBodies,
			bool a_canTouchHknpWorld = true) noexcept
		{
			// 1. Destroy our compound body in hknpWorld (removes from broadphase & releases world's shape ref).
			if (a_canTouchHknpWorld && a_rec.hknpWorld && a_rec.bodyId.m_value != kInvalidBodyIdValue && a_st.api.destroyBodies) {
				RE::BSAutoWriteLock wlock(a_rec.hknpWorld->m_worldLock);
				a_st.api.destroyBodies(a_rec.hknpWorld, &a_rec.bodyId, 1, 1);
				a_rec.bodyId.m_value = kInvalidBodyIdValue;
			}
			// 2. Release our owned refcount on hknpMaskedShape (cascades to m_mask + hknpStaticCompoundShape).
			if (a_rec.maskedShape) {
				a_rec.maskedShape->RemoveReference();
				a_rec.maskedShape = nullptr;
				a_rec.coreShape = nullptr;
			}
			// 3. Optionally restore non-evicted original individual bodies (e.g. when user toggles setting OFF).
			if (a_canTouchHknpWorld && a_restoreOriginalBodies && a_rec.bhkWorld) {
				for (const auto& m : a_rec.members) {
					if (!m.maskedOut) {
						RestoreMemberBodyIfAlive(a_rec.bhkWorld, m);
					}
				}
			}
			// 4. Clean secondary lookup tables.
			for (const auto& m : a_rec.members) {
				a_wb.byColObj.erase(m.colObj);
				a_wb.byRefId.erase(m.refFormId);
			}
		}

		void TeardownCellLocked(CompoundState& a_st, WorldBucket& a_wb, RE::TESFormID a_cellId, bool a_restoreOriginalBodies) noexcept
		{
			a_wb.processedCells.erase(a_cellId);
			auto it = a_wb.byCellId.find(a_cellId);
			if (it == a_wb.byCellId.end())
				return;
			for (const auto bodyIdVal : it->second) {
				if (auto bit = a_wb.byBodyId.find(bodyIdVal); bit != a_wb.byBodyId.end()) {
					DestroyCompoundRecordLocked(a_st, a_wb, *bit->second, a_restoreOriginalBodies);
					a_wb.byBodyId.erase(bit);
				}
			}
			a_wb.byCellId.erase(it);
		}

		void TeardownWorldLocked(
			CompoundState& a_st,
			RE::bhkWorld* a_bhkWorld,
			bool a_restoreOriginalBodies,
			bool a_worldStillAlive) noexcept
		{
			auto it = a_st.worlds.find(a_bhkWorld);
			if (it == a_st.worlds.end())
				return;
			auto& wb = it->second;
			const bool canTouchHknp = a_worldStillAlive && a_bhkWorld && wb.hknpWorld &&
			                          (a_bhkWorld->GetWorld() == wb.hknpWorld);
			for (auto& [bodyIdVal, rec] : wb.byBodyId) {
				DestroyCompoundRecordLocked(a_st, wb, *rec, a_restoreOriginalBodies, canTouchHknp);
			}
			if (wb.hknpWorld) {
				if (auto hit = a_st.hknpToBhk.find(wb.hknpWorld); hit != a_st.hknpToBhk.end() && hit->second == a_bhkWorld) {
					a_st.hknpToBhk.erase(hit);
				}
			}
			if (a_st.activeBhkWorld == a_bhkWorld) {
				a_st.activeBhkWorld = nullptr;
				a_st.activeHknpWorld = nullptr;
			}
			a_st.worlds.erase(it);
		}

		void TeardownAllLocked(CompoundState& a_st, bool a_restoreOriginalBodies) noexcept
		{
			for (auto& [bhkWorld, wb] : a_st.worlds) {
				const bool canTouchHknp = bhkWorld && wb.hknpWorld && (bhkWorld->GetWorld() == wb.hknpWorld);
				for (auto& [bodyIdVal, rec] : wb.byBodyId) {
					DestroyCompoundRecordLocked(a_st, wb, *rec, a_restoreOriginalBodies, canTouchHknp);
				}
			}
			a_st.worlds.clear();
			a_st.hknpToBhk.clear();
			a_st.activeBhkWorld = nullptr;
			a_st.activeHknpWorld = nullptr;
			a_st.compoundedCells.store(0u, std::memory_order_relaxed);
			a_st.compoundBodies.store(0u, std::memory_order_relaxed);
			a_st.compoundedInstances.store(0u, std::memory_order_relaxed);
			a_st.active.store(false, std::memory_order_relaxed);
		}

		// Builds one hknpStaticCompoundShape + hknpMaskedShape body for a homogeneous batch of <= 256 bodies.
		bool BuildCompoundBatchLocked(
			CompoundState& a_st,
			WorldBucket& a_wb,
			RE::TESFormID a_cellId,
			RE::bhkWorld* a_bhkWorld,
			RE::hknpBSWorld* a_hknpWorld,
			const GroupKey& a_key,
			const std::vector<CandidateBody>& a_batch)
		{
			if (a_batch.size() < kMinGroupSizeToCompound || a_batch.size() > kMaxInstancesPerCompound)
				return false;

			auto* hkAlloc = RE::hkContainerHeapAllocator::GetSingleton();
			if (!hkAlloc)
				return false;

			// 1. Prepare hknpShapeInstance array using Havok's exact verified setters.
			std::vector<RE::hknpShapeInstance> instances(a_batch.size());
			std::vector<RE::hknpShapeInstanceId> outInstanceIds(a_batch.size());
			for (std::size_t i = 0; i < a_batch.size(); ++i) {
				auto& inst = instances[i];
				std::memset(&inst, 0, sizeof(inst));
				inst.m_transform.m_rotation.m_col[0] = { 1.0f, 0.0f, 0.0f, 0.0f };
				inst.m_transform.m_rotation.m_col[1] = { 0.0f, 1.0f, 0.0f, 0.0f };
				inst.m_transform.m_rotation.m_col[2] = { 0.0f, 0.0f, 1.0f, 0.0f };
				inst.m_transform.m_translation = { 0.0f, 0.0f, 0.0f, 0.0f };
				std::memcpy(reinterpret_cast<std::byte*>(&inst) + 0x0C, &kDefaultShapeInstanceFlags, sizeof(kDefaultShapeInstanceFlags));
				inst.m_scale = { 1.0f, 1.0f, 1.0f, 1.0f };
				inst.m_shapeTag = 0xFFFFu;
				inst.m_destructionTag = 0xFFFFu;

				a_st.api.setShape(&inst, a_batch[i].shape);
				a_st.api.setTransform(&inst, a_batch[i].transform);
			}

			// 2. Construct hknpStaticCompoundShape (builds hkcdStaticTreeCodec3Axis6 BVH & updates AABB).
			CompoundShapeCinfo shapeCinfo{};
			a_st.api.cinfoCtor(&shapeCinfo, instances.data(), static_cast<std::int32_t>(instances.size()), nullptr);
			shapeCinfo.m_instanceIdsOut = outInstanceIds.data();

			auto* rawStatic = static_cast<RE::hknpStaticCompoundShape*>(hkAlloc->BlockAlloc(sizeof(RE::hknpStaticCompoundShape)));
			if (!rawStatic) {
				// RE::hkRefPtr::~hkRefPtr releases each shape reference identically to ~hknpShapeInstance() (f4_decomp 0x0239EF0).
				instances.clear();
				return false;
			}
			auto* staticCompound = a_st.api.staticCompoundCtor(rawStatic, shapeCinfo);

			// Release our temporary instance array shape refs now that staticCompound holds its own refs.
			instances.clear();

			if (!staticCompound || !staticCompound->m_boundingVolumeData) {
				if (staticCompound)
					staticCompound->RemoveReference();
				return false;
			}

			// 3. Wrap with hknpMaskedShape (allocates hknpStaticCompoundShapeKeyMask with all bits enabled).
			auto* rawMasked = static_cast<RE::hknpMaskedShape*>(hkAlloc->BlockAlloc(sizeof(RE::hknpMaskedShape)));
			if (!rawMasked) {
				staticCompound->RemoveReference();
				return false;
			}
			auto* maskedShape = a_st.api.maskedShapeCtor(rawMasked, staticCompound);
			// hknpMaskedShape::ctor AddRef'd staticCompound; drop our initial creation ref so maskedShape owns it.
			staticCompound->RemoveReference();

			if (!maskedShape || !maskedShape->m_mask) {
				if (maskedShape)
					maskedShape->RemoveReference();
				return false;
			}

			// 4. Create the single compound static body in hknpWorld (at identity transform).
			// Verified against Fallout4.exe+1267160: hknpWorld::createBody branches on [cinfo+0x0C] == 0
			// (hknpMotionId::STATIC_MOTION_ID == 0); default hknpBodyCinfo::ctor leaves m_motionId = 0x7FFFFFFF.
			// Use a_batch[0].rawCollisionFilterInfo so the compound body inherits the exact low-16 layer/flags
			// AND a guaranteed non-dynamic static systemGroup from one of the removed single-body static refs.
			const std::uint32_t compoundFilterInfo = a_batch[0].rawCollisionFilterInfo;
			RE::hknpBodyCinfo bodyCinfo;
			bodyCinfo.m_shape = maskedShape;
			bodyCinfo.m_motionId.m_value = 0u;
			bodyCinfo.m_collisionFilterInfo = compoundFilterInfo;
			bodyCinfo.m_materialId.m_value = a_key.materialId;
			bodyCinfo.m_qualityId.m_value = a_key.qualityId;
			const auto cleanFlags = static_cast<RE::hknpCollisionFlagsEnum>(
				(a_key.bodyFlags & ~static_cast<std::int32_t>(RE::hknpCollisionFlagsEnum::kMaskTempFlags) &
					~static_cast<std::int32_t>(RE::hknpCollisionFlagsEnum::kIsActive)) |
				static_cast<std::int32_t>(RE::hknpCollisionFlagsEnum::kIsStatic));
			bodyCinfo.m_flags.reset();
			bodyCinfo.m_flags.set(cleanFlags);
			bodyCinfo.m_position = { 0.0f, 0.0f, 0.0f, 0.0f };
			bodyCinfo.m_orientation.m_vec = { 0.0f, 0.0f, 0.0f, 1.0f };
			bodyCinfo.m_userData = 0u;  // null-safe for Getbhk(); bhkPickData::GetNiAVObject resolves exact ref via shapeKey!

			RE::hknpBodyId createdId{};
			createdId.m_value = kInvalidBodyIdValue;
			{
				RE::BSAutoWriteLock wlock(a_hknpWorld->m_worldLock);
				a_st.api.createBody(
					a_hknpWorld,
					createdId,
					bodyCinfo,
					RE::hknpWorld::AdditionMode::kAddBodyNow,
					RE::hknpWorld::AdditionFlagsEnum::kNoFlags);
			}
			if (createdId.m_value == kInvalidBodyIdValue) {
				maskedShape->RemoveReference();
				return false;
			}

			// 5. Remove original individual single-body physics systems from broadphase (idempotent on cell unload!).
			for (const auto& cand : a_batch) {
				if (cand.origSystem) {
					a_bhkWorld->RemovePhysicsSystem(cand.origSystem);
				}
			}

			// 6. Register lookup structures for O(1) raycast pick resolution & 1-bit KeyMask eviction.
			auto rec = std::make_unique<CompoundRecord>();
			rec->cellFormId = a_cellId;
			rec->bhkWorld = a_bhkWorld;
			rec->hknpWorld = a_hknpWorld;
			rec->bodyId = createdId;
			rec->maskedShape = maskedShape;
			rec->coreShape = staticCompound;
			rec->numShapeKeyBits = staticCompound->m_numShapeKeyBits;
			rec->collisionFilterInfo = compoundFilterInfo;
			rec->members.reserve(a_batch.size());

			std::int16_t maxInstId = -1;
			for (std::size_t i = 0; i < a_batch.size(); ++i) {
				maxInstId = std::max(maxInstId, outInstanceIds[i].m_value);
			}
			rec->instanceIdToMember.assign(static_cast<std::size_t>(std::max<std::int16_t>(maxInstId, 0) + 1), -1);

			for (std::size_t i = 0; i < a_batch.size(); ++i) {
				const auto& c = a_batch[i];
				const std::int16_t instId = outInstanceIds[i].m_value;
				const auto memberIdx = static_cast<std::uint32_t>(rec->members.size());
				rec->members.push_back(CompoundMember{
					.refFormId = c.refFormId,
					.refHandle = c.refHandle,
					.colObj = c.colObj,
					.instanceId = instId,
					.worldBound = c.worldBound,
					.maskedOut = false,
				});
				if (instId >= 0 && static_cast<std::size_t>(instId) < rec->instanceIdToMember.size()) {
					rec->instanceIdToMember[static_cast<std::size_t>(instId)] = static_cast<std::int32_t>(memberIdx);
				}
				const MemberLocator loc{ .compoundBodyId = createdId.m_value, .memberIndex = memberIdx };
				a_wb.byRefId[c.refFormId].push_back(loc);
				a_wb.byColObj[c.colObj] = loc;
			}

			a_wb.byCellId[a_cellId].push_back(createdId.m_value);
			a_wb.byBodyId.emplace(createdId.m_value, std::move(rec));
			if (!a_st.firstBatchLogged.exchange(true, std::memory_order_relaxed)) {
				L->info("StaticPhysicsCompound: first compound body active (cell=0x{:08X}, bodyId={}, instances={}, shapeKeyBits={}, filter=0x{:08X}).",
					a_cellId, createdId.m_value, a_batch.size(), staticCompound->m_numShapeKeyBits, compoundFilterInfo);
			}
			return true;
		}

		// Scans one attached cell and compounds its eligible uncombined static rigid bodies.
		std::uint32_t CompoundCellLocked(
			CompoundState& a_st,
			WorldBucket& a_wb,
			RE::TESObjectCELL& a_cell,
			RE::bhkWorld* a_bhkWorld,
			RE::hknpBSWorld* a_hknpWorld)
		{
			const auto cellId = a_cell.GetFormID();
			if (a_wb.processedCells.contains(cellId))
				return 0u;

			std::unordered_map<GroupKey, std::vector<CandidateBody>, GroupKeyHash> groups;
			std::vector<RE::bhkNPCollisionObject*> colScratch;
			colScratch.reserve(8u);

			// One-time diagnostic counters for the first heavy exterior / interior cell to verify real coverage.
			std::uint32_t dTotalRefs = 0, dIneligibleRef = 0, dNo3D = 0, dCtrl = 0, dNoCol = 0;
			std::uint32_t dSysNull = 0, dMultiBody = 0, dUserData = 0, dNotStatic = 0, dBadFlags = 0;
			std::uint32_t dBadShape = 0, dKeyBits = 0, dBadLayer = 0, dLinked = 0, dAccepted = 0;
			std::uint32_t dShapeTypeCounts[24]{};

			a_cell.ForEachReference([&](RE::TESObjectREFR* a_ref) {
				++dTotalRefs;
				if (!a_ref || !IsEligibleStaticRef(*a_ref)) {
					++dIneligibleRef;
					return RE::BSContainer::ForEachResult::kContinue;
				}
				const auto refId = a_ref->GetFormID();
				if (!refId || a_wb.evictedRefs.contains(refId))
					return RE::BSContainer::ForEachResult::kContinue;

				auto* root3D = a_ref->Get3D();
				if (!root3D) {
					++dNo3D;
					return RE::BSContainer::ForEachResult::kContinue;
				}
				if (root3D->controllers) {
					++dCtrl;
					return RE::BSContainer::ForEachResult::kContinue;
				}

				colScratch.clear();
				CollectCollisionObjects(root3D, colScratch, 0u);
				if (colScratch.empty()) {
					++dNoCol;
					return RE::BSContainer::ForEachResult::kContinue;
				}

				const auto refHandle = a_ref->GetHandle();
				for (auto* colObj : colScratch) {
					if (!colObj || a_wb.byColObj.contains(colObj))
						continue;
					auto* bhkSys = colObj->system.get();
					if (!bhkSys || colObj->systemBodyIdx != 0u) {
						++dSysNull;
						continue;
					}
					auto* hkSys = bhkSys->systemInstance.get();
					if (!hkSys || hkSys->m_world.get() != a_hknpWorld) {
						++dSysNull;
						continue;
					}
					if (hkSys->m_bodyIds.size() != 1 || !hkSys->m_constraintIds.empty()) {
						++dMultiBody;
						continue;
					}

					const RE::hknpBodyId bodyId = hkSys->m_bodyIds[0];
					if (bodyId.m_value == kInvalidBodyIdValue)
						continue;

					CandidateBody cand{};
					{
						RE::BSAutoReadLock rlock(a_hknpWorld->m_worldLock);
						const auto* body = a_hknpWorld->GetBody(bodyId);
						if (!body || body->m_broadPhaseId == kInvalidBroadPhaseId)
							continue;
						// Strict 1:1 ownership check: body must belong exclusively to this bhkNPCollisionObject.
						if (body->m_userData != reinterpret_cast<std::uint64_t>(colObj)) {
							++dUserData;
							continue;
						}
						if (!body->m_flags.any(RE::hknpCollisionFlags::kIsStatic)) {
							++dNotStatic;
							continue;
						}
						if (body->m_flags.any(
								RE::hknpCollisionFlags::kIsDynamic,
								RE::hknpCollisionFlags::kIsKeyframed,
								RE::hknpCollisionFlags::kDontCollide,
								RE::hknpCollisionFlags::kRaiseTriggerEvents,
								RE::hknpCollisionFlags::kIsBreakable)) {
							++dBadFlags;
							continue;
						}
						const auto* shape = body->m_shape;
						if (!shape)
							continue;
						const auto stEnum = shape->GetType();
						const auto stIdx = static_cast<std::uint32_t>(stEnum);
						if (stIdx < 24u)
							++dShapeTypeCounts[stIdx];
						if (shape->m_numShapeKeyBits > kMaxChildShapeKeyBits) {
							++dKeyBits;
							continue;
						}
						if (!IsEligibleChildShapeType(stEnum)) {
							++dBadShape;
							continue;
						}

						RE::CFilter cf{};
						cf.filter = body->m_collisionFilterInfo;
						if (cf.QNoCollision() || !IsStaticWorldCollisionLayer(cf.GetCollisionLayer())) {
							++dBadLayer;
							continue;
						}
						if (cf.QLinkedGroup()) {
							++dLinked;
							continue;
						}

						cand.refFormId = refId;
						cand.refHandle = refHandle;
						cand.colObj = colObj;
						cand.origSystem = hkSys;
						cand.origBodyId = bodyId;
						cand.shape = shape;
						cand.transform = body->m_transform;
						cand.worldBound = root3D->worldBound;
						cand.rawCollisionFilterInfo = body->m_collisionFilterInfo;
						cand.groupKey = GroupKey{
							.filterLow16 = static_cast<std::uint16_t>(body->m_collisionFilterInfo & 0xFFFFu),
							.zeroSystemGroup = (cf.GetSystemGroup() == 0u),
							.materialId = body->m_materialId.m_value,
							.qualityId = body->m_qualityId.m_value,
							.bodyFlags = static_cast<std::int32_t>(body->m_flags.underlying()) &
							             ~static_cast<std::int32_t>(RE::hknpCollisionFlagsEnum::kMaskTempFlags),
						};
					}
					groups[cand.groupKey].push_back(cand);
					++dAccepted;
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});

			a_wb.processedCells.insert(cellId);

			std::uint32_t createdCount = 0u;
			std::uint32_t compoundedNow = 0u;
			std::uint32_t skippedSmallGroups = 0u;
			for (auto& [key, list] : groups) {
				if (list.size() < kMinGroupSizeToCompound) {
					skippedSmallGroups += static_cast<std::uint32_t>(list.size());
					continue;
				}
				for (std::size_t off = 0; off < list.size(); off += kMaxInstancesPerCompound) {
					const std::size_t n = std::min(kMaxInstancesPerCompound, list.size() - off);
					if (n < kMinGroupSizeToCompound) {
						skippedSmallGroups += static_cast<std::uint32_t>(n);
						break;
					}
					std::vector<CandidateBody> chunk(list.begin() + static_cast<std::ptrdiff_t>(off), list.begin() + static_cast<std::ptrdiff_t>(off + n));
					if (BuildCompoundBatchLocked(a_st, a_wb, cellId, a_bhkWorld, a_hknpWorld, key, chunk)) {
						++createdCount;
						compoundedNow += static_cast<std::uint32_t>(n);
					}
				}
			}

			const bool isInt = a_cell.IsInterior();
			auto& auditFlag = isInt ? a_st.intCellAuditLogged : a_st.extCellAuditLogged;
			if (dTotalRefs >= 100u && !auditFlag.exchange(true, std::memory_order_relaxed)) {
				L->info(
					"StaticPhysicsCompound cell audit (0x{:08X}, int={}): refs={} ineligRef={} no3D={} ctrl={} noCol={} "
					"sysNull={} multiBody={} userData={} notStatic={} badFlags={} badShape={} keyBits={} badLayer={} "
					"linked={} accepted={} groups={} smallSkip={} compounded={} bodiesCreated={} "
					"[shapes: cvx={} poly={} compMesh={} staticCmp={} dynCmp={} scaledCvx={} masked={}]",
					cellId, isInt, dTotalRefs, dIneligibleRef, dNo3D, dCtrl, dNoCol,
					dSysNull, dMultiBody, dUserData, dNotStatic, dBadFlags, dBadShape, dKeyBits, dBadLayer,
					dLinked, dAccepted, groups.size(), skippedSmallGroups, compoundedNow, createdCount,
					dShapeTypeCounts[0], dShapeTypeCounts[1], dShapeTypeCounts[5], dShapeTypeCounts[7],
					dShapeTypeCounts[8], dShapeTypeCounts[11], dShapeTypeCounts[12]);
			}

			if (!isInt && !a_st.worldAuditLogged.exchange(true, std::memory_order_relaxed)) {
				RE::BSAutoReadLock rlock(a_hknpWorld->m_worldLock);
				const auto& bodies = a_hknpWorld->m_bodyManager.m_bodies;
				std::uint32_t bpStatic = 0, bpDyn = 0, bpZeroUd = 0;
				std::uint32_t wShapes[24]{};
				for (std::int32_t i = 0; i < bodies.size(); ++i) {
					const auto& b = bodies[i];
					if (b.m_broadPhaseId == kInvalidBroadPhaseId)
						continue;
					if (b.m_flags.any(RE::hknpCollisionFlags::kIsStatic))
						++bpStatic;
					else if (b.m_flags.any(RE::hknpCollisionFlags::kIsDynamic))
						++bpDyn;
					if (b.m_userData == 0u)
						++bpZeroUd;
					if (b.m_shape) {
						const auto idx = static_cast<std::uint32_t>(b.m_shape->GetType());
						if (idx < 24u)
							++wShapes[idx];
					}
				}
				L->info(
					"StaticPhysicsCompound world broadphase audit: static={} dyn={} zeroUserData={} "
					"[shapes: cvx={} poly={} compMesh={} staticCmp={} dynCmp={} scaledCvx={} masked={} hf={}]",
					bpStatic, bpDyn, bpZeroUd,
					wShapes[0], wShapes[1], wShapes[5], wShapes[7], wShapes[8], wShapes[11], wShapes[12], wShapes[9]);
			}

			return createdCount;
		}

		// Hook 1: bhkPickData::GetNiAVObject -> O(1) compound sub-instance resolution back to exact original NiAVObject*.
		struct BhkPickData_GetNiAVObject_Hook
		{
			static RE::NiAVObject* thunk(RE::bhkPickData* a_this)
			{
				auto& st = GetState();
				if (a_this && st.active.load(std::memory_order_acquire) && a_this->result.hitResult.val() != 0u) {
					const std::uint32_t bodyIdVal = a_this->result.hitBodyInfo.bodyId.m_value;
					if (bodyIdVal != kInvalidBodyIdValue) {
						RE::ObjectRefHandle hitHandle{};
						bool matched = false;
						{
							std::shared_lock rlock(st.mapLock);
							RE::hknpBSWorld* pickWorld = a_this->castWorld.get();
							if (!pickWorld)
								pickWorld = st.activeHknpWorld;
							if (auto hit = st.hknpToBhk.find(pickWorld); hit != st.hknpToBhk.end()) {
								if (auto wit = st.worlds.find(hit->second); wit != st.worlds.end()) {
									const auto& wb = wit->second;
									if (auto it = wb.byBodyId.find(bodyIdVal); it != wb.byBodyId.end()) {
										const auto& rec = *it->second;
										if (rec.numShapeKeyBits > 0u) {
											const std::uint32_t shapeKey = a_this->result.hitBodyInfo.shapeKey.val();
											const std::uint32_t instId = shapeKey >> (32u - static_cast<std::uint32_t>(rec.numShapeKeyBits));
											if (instId < rec.instanceIdToMember.size()) {
												const std::int32_t memberIdx = rec.instanceIdToMember[instId];
												if (memberIdx >= 0 && static_cast<std::size_t>(memberIdx) < rec.members.size()) {
													const auto& m = rec.members[static_cast<std::size_t>(memberIdx)];
													if (!m.maskedOut) {
														hitHandle = m.refHandle;
														matched = true;
													}
												}
											}
										}
									}
								}
							}
						}
						if (matched) {
							st.pickResolutions.fetch_add(1u, std::memory_order_relaxed);
							if (const auto ref = hitHandle.get()) {
								if (auto* obj = ref->Get3D())
									return obj;
							}
						}
					}
				}
				return func(a_this);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Hook 2: bhkNPCollisionObject::RemoveFromWorld (vslot 0x2F) -> immediate 1-bit KeyMask removal on scrap/disable/delete.
		struct BhkNPCollisionObject_RemoveFromWorld_Hook
		{
			static void thunk(RE::bhkNPCollisionObject* a_this)
			{
				auto& st = GetState();
				if (a_this && !t_inInternalPhysicsMutation && st.active.load(std::memory_order_acquire)) {
					bool tracked = false;
					{
						std::shared_lock rlock(st.mapLock);
						for (const auto& [wPtr, wb] : st.worlds) {
							if (wb.byColObj.contains(a_this)) {
								tracked = true;
								break;
							}
						}
					}
					if (tracked) {
						std::scoped_lock qlock(st.queueLock);
						st.pendingColEvictions.push_back(PendingColEviction{
							.colObj = a_this,
							.restoreIndividual = false,
							.hasTransform = false,
						});
					}
				}
				func(a_this);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Hook 3: bhkNPCollisionObject::SetTransform -> mask bit out & restore original body on Workshop move/rotate.
		struct BhkNPCollisionObject_SetTransform_Hook
		{
			static bool thunk(RE::bhkNPCollisionObject* a_this, RE::hkTransformf& a_transform)
			{
				auto& st = GetState();
				if (a_this && !t_inInternalPhysicsMutation && st.active.load(std::memory_order_acquire)) {
					bool tracked = false;
					{
						std::shared_lock rlock(st.mapLock);
						for (const auto& [wPtr, wb] : st.worlds) {
							if (wb.byColObj.contains(a_this)) {
								tracked = true;
								break;
							}
						}
					}
					if (tracked) {
						std::scoped_lock qlock(st.queueLock);
						st.pendingColEvictions.push_back(PendingColEviction{
							.colObj = a_this,
							.restoreIndividual = true,
							.hasTransform = true,
							.transform = a_transform,
						});
					}
				}
				return func(a_this, a_transform);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Hook 4: bhkWorld / bhkWorldM scalar deleting destructor -> cleanly tear down that world's compounds
		// BEFORE m_worldNP is destroyed (save reload, new game, buffered interior eviction), while preserving
		// still-live exterior/buffered worlds across interior <-> exterior transitions.
		struct BhkWorld_Dtor_Hook
		{
			static void* thunk(RE::bhkWorld* a_this, std::uint32_t a_flags)
			{
				auto& st = GetState();
				if (a_this && st.hooksInstalled.load(std::memory_order_acquire)) {
					InternalMutationGuard mutGuard;
					std::unique_lock wlock(st.mapLock);
					if (st.worlds.contains(a_this)) {
						TeardownWorldLocked(st, a_this, /*a_restoreOriginalBodies=*/false, /*a_worldStillAlive=*/true);
						RefreshStatsLocked(st, nullptr);
					}
				}
				return func(a_this, a_flags);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BhkWorldM_Dtor_Hook
		{
			static void* thunk(RE::bhkWorld* a_this, std::uint32_t a_flags)
			{
				auto& st = GetState();
				if (a_this && st.hooksInstalled.load(std::memory_order_acquire)) {
					InternalMutationGuard mutGuard;
					std::unique_lock wlock(st.mapLock);
					if (st.worlds.contains(a_this)) {
						TeardownWorldLocked(st, a_this, /*a_restoreOriginalBodies=*/false, /*a_worldStillAlive=*/true);
						RefreshStatsLocked(st, nullptr);
					}
				}
				return func(a_this, a_flags);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	StaticPhysicsCompound* StaticPhysicsCompound::GetSingleton() noexcept
	{
		static StaticPhysicsCompound instance;
		return &instance;
	}

	bool StaticPhysicsCompound::InstallHooks()
	{
		auto& st = GetState();
		if (st.hooksInstalled.load(std::memory_order_acquire))
			return true;

		static std::once_flag once;
		std::call_once(once, [&]() {
			if (!st.api.Resolve()) {
				L->info("StaticPhysicsCompound: runtime hknpStaticCompoundShape builder symbols unavailable on this runtime; staying on G2a.");
				return;
			}

			const auto pickHook = engine::InstallDetourHook<BhkPickData_GetNiAVObject_Hook>(
				RE::ID::bhkPickData::GetNiAVObject, "bhkPickData::GetNiAVObject");
			const auto setXformHook = engine::InstallDetourHook<BhkNPCollisionObject_SetTransform_Hook>(
				RE::ID::bhkNPCollisionObject::SetTransform, "bhkNPCollisionObject::SetTransform");
			stl::write_vfunc<kBhkNPCollisionRemoveFromWorldSlot, BhkNPCollisionObject_RemoveFromWorld_Hook>(
				RE::VTABLE::bhkNPCollisionObject[0]);
			stl::write_vfunc<kBhkWorldDtorVtableSlot, BhkWorld_Dtor_Hook>(RE::VTABLE::bhkWorld[0]);
			stl::write_vfunc<kBhkWorldDtorVtableSlot, BhkWorldM_Dtor_Hook>(RE::VTABLE::bhkWorldM[0]);

			const bool ok = pickHook.installed && setXformHook.installed &&
			                BhkNPCollisionObject_RemoveFromWorld_Hook::func.address() != 0 &&
			                (BhkWorld_Dtor_Hook::func.address() != 0 || BhkWorldM_Dtor_Hook::func.address() != 0);
			st.hooksInstalled.store(ok, std::memory_order_release);
			if (ok) {
				engine::StaticSceneRegistry::SetPhysicsSceneEventSink(
					[](engine::SceneEventKind a_kind, bool a_attach, std::uint32_t a_formId) {
						StaticPhysicsCompound::GetSingleton()->OnSceneEvent(a_kind, a_attach, a_formId);
					});
				L->info("StaticPhysicsCompound: Phase G2b hknpStaticCompoundShape + KeyMask + PickData hooks installed.");
			} else {
				L->warn("StaticPhysicsCompound: hook installation incomplete (pick={}, setXform={}); falling back to G2a.",
					pickHook.installed, setXformHook.installed);
			}
		});
		return st.hooksInstalled.load(std::memory_order_acquire);
	}

	void StaticPhysicsCompound::SetEnabled(bool a_enabled) noexcept
	{
		auto& st = GetState();
		const bool canRun = a_enabled && st.hooksInstalled.load(std::memory_order_acquire);
		const bool prev = st.enabled.exchange(canRun, std::memory_order_acq_rel);
		if (prev && !canRun) {
			st.pendingTeardownRestore.store(true, std::memory_order_release);
			st.pendingTeardownAll.store(true, std::memory_order_release);
		}
	}

	void StaticPhysicsCompound::OnSceneEvent(engine::SceneEventKind a_kind, bool a_attach, std::uint32_t a_formId)
	{
		auto& st = GetState();
		if (!a_formId || (!st.enabled.load(std::memory_order_acquire) && !st.active.load(std::memory_order_acquire)))
			return;

		std::scoped_lock qlock(st.queueLock);
		st.pendingEvents.push_back(QueuedSyncEvent{
			.kind = a_kind,
			.attach = a_attach,
			.formId = a_formId,
			.restoreIndividual = (a_kind == engine::SceneEventKind::kMove),
		});
	}

	void StaticPhysicsCompound::TeardownAll(bool a_restoreOriginalBodies)
	{
		auto& st = GetState();
		st.pendingTeardownRestore.store(a_restoreOriginalBodies, std::memory_order_release);
		st.pendingTeardownAll.store(true, std::memory_order_release);
	}

	void StaticPhysicsCompound::OnPreWorldUpdate(RE::bhkWorld* a_world)
	{
		auto& st = GetState();
		if (!a_world || !st.hooksInstalled.load(std::memory_order_acquire))
			return;

		auto* hknpWorld = a_world->GetWorld();
		if (!hknpWorld)
			return;

		// Only operate on the live gameplay world (skip Pip-Boy / inventory / loading-screen preview worlds).
		auto* activeWorld = GetActiveGameplayWorld();
		if (!activeWorld || a_world != activeWorld)
			return;

		const bool wantEnabled = st.enabled.load(std::memory_order_acquire);
		const bool needTeardown = st.pendingTeardownAll.exchange(false, std::memory_order_acq_rel);

		if (needTeardown || !wantEnabled) {
			{
				InternalMutationGuard mutGuard;
				std::unique_lock wlock(st.mapLock);
				if (!st.worlds.empty() || st.active.load(std::memory_order_acquire)) {
					const bool restore = st.pendingTeardownRestore.load(std::memory_order_acquire);
					TeardownAllLocked(st, restore);
					RefreshStatsLocked(st, hknpWorld);
				}
			}
			// Drain queued events so they don't accumulate while disabled.
			std::scoped_lock qlock(st.queueLock);
			st.pendingEvents.clear();
			st.pendingColEvictions.clear();
			return;
		}

		// Operate on the active world's dedicated bucket while keeping still-live exterior / buffered worlds intact.
		{
			InternalMutationGuard mutGuard;
			std::unique_lock wlock(st.mapLock);
			auto& wb = st.worlds[a_world];
			if (wb.hknpWorld && wb.hknpWorld != hknpWorld) {
				// Same bhkWorld* re-initialized with a fresh hknpBSWorld*: drop stale trackers without touching old hknpWorld.
				TeardownWorldLocked(st, a_world, /*a_restoreOriginalBodies=*/false, /*a_worldStillAlive=*/false);
			}
			auto& curWb = st.worlds[a_world];
			curWb.bhkWorld = a_world;
			curWb.hknpWorld = hknpWorld;
			st.hknpToBhk[hknpWorld] = a_world;
			st.activeBhkWorld = a_world;
			st.activeHknpWorld = hknpWorld;

			// 1. Drain queued cell/ref/move and bhkNPCollisionObject eviction events atomically BEFORE Havok steps!
			std::vector<QueuedSyncEvent> events;
			std::vector<PendingColEviction> colEvictions;
			{
				std::scoped_lock qlock(st.queueLock);
				events.swap(st.pendingEvents);
				colEvictions.swap(st.pendingColEvictions);
			}

			for (const auto& ev : colEvictions) {
				for (auto& [wPtr, bucket] : st.worlds) {
					if (auto it = bucket.byColObj.find(ev.colObj); it != bucket.byColObj.end()) {
						const auto loc = it->second;
						if (auto bit = bucket.byBodyId.find(loc.compoundBodyId);
							bit != bucket.byBodyId.end() && loc.memberIndex < bit->second->members.size()) {
							bucket.evictedRefs.insert(bit->second->members[loc.memberIndex].refFormId);
						}
						MaskOutMemberLocked(st, bucket, loc, ev.restoreIndividual, ev.hasTransform ? &ev.transform : nullptr);
						break;
					}
				}
			}

			for (const auto& ev : events) {
				if (ev.kind == engine::SceneEventKind::kCell) {
					if (!ev.attach) {
						for (auto& [wPtr, bucket] : st.worlds) {
							TeardownCellLocked(st, bucket, ev.formId, /*a_restoreOriginalBodies=*/false);
						}
					} else {
						// Cell freshly attached: allow rescan on next scan step.
						for (auto& [wPtr, bucket] : st.worlds) {
							bucket.processedCells.erase(ev.formId);
						}
					}
				} else {
					// kRef detach or kMove (Workshop scrap/grab/move/disable).
					if (!ev.attach || ev.kind == engine::SceneEventKind::kMove) {
						curWb.evictedRefs.insert(ev.formId);
						for (auto& [wPtr, bucket] : st.worlds) {
							if (auto it = bucket.byRefId.find(ev.formId); it != bucket.byRefId.end()) {
								bucket.evictedRefs.insert(ev.formId);
								const auto locs = it->second;
								for (const auto& loc : locs) {
									MaskOutMemberLocked(st, bucket, loc, ev.restoreIndividual);
								}
							}
						}
					}
				}
			}

			// 2. Evict any compounded cell in the active world that is no longer attached (safety net for fast travel / worldspace swap).
			std::vector<RE::TESFormID> detachedCells;
			for (const auto& [cellId, bodyIds] : curWb.byCellId) {
				const auto* cell = RE::TESForm::GetFormByID<RE::TESObjectCELL>(cellId);
				if (!cell || !cell->IsAttached() || cell->GetbhkWorld() != a_world) {
					detachedCells.push_back(cellId);
				}
			}
			for (const auto cellId : detachedCells) {
				TeardownCellLocked(st, curWb, cellId, /*a_restoreOriginalBodies=*/false);
			}

			// 3. Amortized scan: compound up to kMaxCellsToCompoundPerStep newly attached cells per scan tick.
			const bool doScan = (st.stepCounter++ % kScanIntervalSteps) == 0u || curWb.byBodyId.empty();
			if (doScan) {
				const auto t0 = std::chrono::steady_clock::now();
				std::uint32_t compoundedNow = 0u;
				const auto* tes = RE::TES::GetSingleton();
				if (tes) {
					if (auto* interior = tes->interiorCell; interior && interior->IsAttached() && interior->GetbhkWorld() == a_world) {
						if (!curWb.processedCells.contains(interior->GetFormID())) {
							(void)CompoundCellLocked(st, curWb, *interior, a_world, hknpWorld);
							++compoundedNow;
						}
					} else if (const auto* grid = tes->gridCells; grid && grid->dimension > 0u) {
						for (std::uint32_t x = 0u; x < grid->dimension && compoundedNow < kMaxCellsToCompoundPerStep; ++x) {
							for (std::uint32_t y = 0u; y < grid->dimension && compoundedNow < kMaxCellsToCompoundPerStep; ++y) {
								auto* cell = grid->GetCell(x, y);
								if (!cell || !cell->IsAttached() || cell->IsInterior() || cell->GetbhkWorld() != a_world)
									continue;
								if (curWb.processedCells.contains(cell->GetFormID()))
									continue;
								(void)CompoundCellLocked(st, curWb, *cell, a_world, hknpWorld);
								++compoundedNow;
							}
						}
					}
				}
				if (compoundedNow > 0u) {
					const auto t1 = std::chrono::steady_clock::now();
					st.lastBuildMs.store(std::chrono::duration<float, std::milli>(t1 - t0).count(), std::memory_order_relaxed);
				}
				RefreshStatsLocked(st, hknpWorld);
			}
		}
	}

	StaticPhysicsCompoundStats StaticPhysicsCompound::GetStats() const noexcept
	{
		const auto& st = GetState();
		return {
			.supported = st.api.resolved,
			.hooksInstalled = st.hooksInstalled.load(std::memory_order_relaxed),
			.active = st.active.load(std::memory_order_relaxed),
			.compoundedCells = st.compoundedCells.load(std::memory_order_relaxed),
			.compoundBodies = st.compoundBodies.load(std::memory_order_relaxed),
			.compoundedInstances = st.compoundedInstances.load(std::memory_order_relaxed),
			.broadPhaseBodiesLive = st.broadPhaseBodiesLive.load(std::memory_order_relaxed),
			.totalAllocatedBodies = st.totalAllocatedBodies.load(std::memory_order_relaxed),
			.keyMaskEvictions = st.keyMaskEvictions.load(std::memory_order_relaxed),
			.restoredBodies = st.restoredBodies.load(std::memory_order_relaxed),
			.pickResolutions = st.pickResolutions.load(std::memory_order_relaxed),
			.lastBuildMs = st.lastBuildMs.load(std::memory_order_relaxed),
		};
	}
}
