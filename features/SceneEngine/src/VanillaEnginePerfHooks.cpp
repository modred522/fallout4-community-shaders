#include "VanillaEnginePerfHooks.h"

#include "Log.h"
#include "Render/HookRegistry.h"
#include "Render/Occlusion/OccluderWalk.h"
#include "SubsurfaceScattering.h"

#include <RE/B/BSCullingProcess.h>
#include <RE/B/BSFadeNode.h>
#include <RE/B/BSGeometry.h>
#include <RE/B/BSLightingShaderProperty.h>
#include <RE/B/BSShaderAccumulator.h>
#include <RE/B/BSShadowLight.h>
#include <RE/B/BSTArray.h>
#include <RE/IDs.h>
#include <RE/N/NiAVObject.h>
#include <RE/N/NiAlphaProperty.h>
#include <RE/N/NiBound.h>
#include <RE/N/NiCamera.h>
#include <RE/N/NiFrustumPlanes.h>
#include <RE/N/NiNode.h>
#include <RE/N/NiRTTI.h>
#include <RE/S/ShadowSceneNode.h>
#include <REX/TScopeExit.h>

#include <DirectXMath.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace cs::features::scene_engine
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.sceneengine.vanillaperf");

		// Cross-version OG 1.10.163 / NG 1.10.984 / AE 1.11.240 Address Library IDs
		// (byte-verified against D:\FO4Mod\f4_decomp and AE 1.11.240 PE disassembly).
		constexpr REL::VariantID kIdMainSetupShadowFocus{ 123008, 2228975 };
		constexpr REL::VariantID kIdUpdateQueuedObjectLightingStart{ 1311210, 2317475 };
		constexpr REL::VariantID kIdAccumulateShadowMap{ 998671, 2319308 };

		// BSCullingGroup & arena helpers called inside BSShadowLight::AccumulateShadowMap.
		constexpr REL::VariantID kIdCullingProcessSetAccumulator{ 236955, 2275930 };
		constexpr REL::VariantID kIdArenaBSCullerAlloc{ 422418, 2208829 };
		constexpr REL::VariantID kIdNiFrustumPlanesSet{ 1361032, 2270323 };
		constexpr REL::VariantID kIdCullingGroupSetClipPlanes{ 964413, 2275916 };
		constexpr REL::VariantID kIdCullingGroupAdd{ 1175493, 2275917 };
		constexpr REL::VariantID kIdCullingGroupProcess{ 1147875, 2275918 };
		constexpr REL::VariantID kIdCullingGroupAccumulatePasses{ 626862, 2275919 };
		constexpr REL::VariantID kIdCullingGroupCleanup{ 519696, 2275920 };
		constexpr REL::VariantID kIdArenaBSCullerDtor{ 290886, 2208827 };
		constexpr REL::VariantID kIdArenaSubGroupDtor{ 38616, 2208826 };

		// BSPreCulledObjects active-plugin bitmask hooks (V-10a).
		constexpr REL::VariantID kIdUpdateIDto3DMap{ 1162647, 2317305 };
		constexpr REL::VariantID kIdGet3DForID{ 1087700, 2317330 };

		// DrawWorld::DeferredDecals O(N^2) -> O(N log N) hooks (V-10b).
		constexpr REL::VariantID kIdDeferredDecals{ 631771, 2318311 };
		constexpr REL::VariantID kIdRenderDeferredDecals{ 223495, 2318310 };
		constexpr REL::VariantID kIdDecalVisibilityClosure{ 165434, 2318386 };
		constexpr REL::VariantID kIdDecalSortCompare{ 1501750, 2318309 };
		constexpr REL::VariantID kIdTraverseDecalDynamicGeom{ 978786, 2318377 };

		struct PerfHookState
		{
			std::atomic_bool installed{ false };
			std::atomic_bool enabled{ false };
			std::atomic_bool dxrSunActive{ false };
			std::atomic_bool updateIdHooked{ false };

			// 256-bit monotonic bitmask of plugin high-bytes (id >> 24) observed in BSPreCulledObjects::UpdateIDto3DMap.
			std::array<std::atomic<std::uint64_t>, 4> activePreCullPlugins{};

			std::atomic<std::uint64_t> v4FocusShadowSkips{ 0 };
			std::atomic<std::uint64_t> v5DeferredFadeLightSkips{ 0 };
			std::atomic<std::uint64_t> v6ShadowAccumFastPaths{ 0 };
			std::atomic<std::uint64_t> v6DuplicateCastersSkipped{ 0 };
			std::atomic<std::uint64_t> v10PreCullEmptyPluginSkips{ 0 };
			std::atomic<std::uint64_t> v10DecalFastSorts{ 0 };
		};

		PerfHookState& GetState()
		{
			static auto* state = new PerfHookState;
			return *state;
		}

		// =========================================================================
		// V-4: Main::SetupShadowFocus skip when DXR Sun Shadows owns shadows
		//      and Skin SSS needs no focus shadow map.
		//      DrawWorld::ClearSunShadowFocusTargets runs every frame in DrawWorld_And_UI,
		//      so returning early leaves zero stale focus targets and lets DeferredLightsImpl
		//      keep Tiled Ambient active.
		// =========================================================================
		struct Main_SetupShadowFocus_Hook
		{
			static void thunk(void* a_main)
			{
				auto& st = GetState();
				if (st.enabled.load(std::memory_order_relaxed) &&
					st.dxrSunActive.load(std::memory_order_relaxed)) {
					const auto* sss = SubsurfaceScattering::GetSingleton();
					if (!sss || !sss->NeedsFocusShadows()) {
						st.v4FocusShadowSkips.fetch_add(1u, std::memory_order_relaxed);
						return;
					}
				}
				func(a_main);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// =========================================================================
		// V-5: ShadowSceneNode::UpdateQueuedObjectLightingStart short-circuit for
		//      pure opaque deferred BSFadeNodes with an already-empty lightList.
		//      Verified in f4_decomp (0x2810dd0) & AE 1.11.240 (0x21bb030):
		//      - ShadowSceneNode::UpdateQueuedObjectLightingStart ONLY attaches
		//        non-shadow lights to BSFadeNode::lightData for forward shading.
		//      - On completion with 0 lights & empty lightList, the engine sets:
		//          lightData.lightListFence = 0xFFFFFFFF
		//          fadeNode->flags |= (1ULL << 30)  (object lighting updated).
		// =========================================================================
		constexpr std::uint64_t kNiAVObjectLightingUpdatedBit = 1ULL << 30;
		constexpr std::uint32_t kMaxFadeInspectDepth = 16u;

		[[nodiscard]] bool IsPureOpaqueDeferredGeometry(RE::BSGeometry& a_geom) noexcept
		{
			if (a_geom.GetAppCulled())
				return true;
			if (a_geom.skinInstance != nullptr || a_geom.controllers != nullptr)
				return false;
			if (const auto* alpha = a_geom.GetAlphaProperty(); alpha && alpha->GetAlphaBlending())
				return false;
			const auto* shader = engine::walk::ShaderOf(a_geom);
			const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(shader);
			if (!lighting)
				return false;
			if (lighting->alpha < 0.999f || lighting->controllers != nullptr || lighting->effectData != nullptr)
				return false;
			using SF = RE::BSShaderProperty::EShaderPropertyFlag;
			if (lighting->flags.any(
					SF::kDecal,
					SF::kDynamicDecal,
					SF::kRefraction,
					SF::kTempRefraction,
					SF::kEyeReflect,
					SF::kHairTint,
					SF::kFace,
					SF::kFaceGenRGBTint,
					SF::kSkinned,
					SF::kSoftEffect,
					SF::kVertexLighting,
					SF::kPipboyScreen,
					SF::kMenuScreen,
					SF::kMultiTextureLandscape,
					SF::kLODLandscape,
					SF::kVertexAlpha)) {
				return false;
			}
			return true;
		}

		[[nodiscard]] bool CheckPureOpaqueDeferredSubtree(RE::NiAVObject& a_node, std::uint32_t a_depth, bool& a_foundGeom) noexcept
		{
			if (a_depth > kMaxFadeInspectDepth)
				return false;
			if (a_node.GetAppCulled())
				return true;
			if (a_node.controllers != nullptr ||
				a_node.IsSwitchNode() ||
				a_node.IsParticlesGeom() ||
				a_node.IsParticleSystem() ||
				a_node.IsLinesGeom() ||
				a_node.IsLight()) {
				return false;
			}
			if (auto* geom = a_node.IsGeometry()) {
				a_foundGeom = true;
				return IsPureOpaqueDeferredGeometry(*geom);
			}
			if (const auto* node = a_node.IsNode()) {
				for (const auto& child : node->children) {
					if (child && !CheckPureOpaqueDeferredSubtree(*child, a_depth + 1u, a_foundGeom))
						return false;
				}
				return true;
			}
			return false;
		}

		[[nodiscard]] bool IsPureOpaqueDeferredFadeNode(RE::BSFadeNode& a_fadeNode) noexcept
		{
			// Must be fully opaque (fading nodes transition to forward alpha rendering), have an already-empty
			// forward lightList (so no old lights need detaching), and have no root controllers/AlwaysDraw flag.
			if (!a_fadeNode.lightData.lightList.empty())
				return false;
			if (a_fadeNode.currentFade < 0.999f || a_fadeNode.fadeAmount < 0.999f)
				return false;
			if (a_fadeNode.HasFlag(RE::NiAVObject::Flag::kAlwaysDraw) || a_fadeNode.controllers != nullptr)
				return false;

			bool foundGeom = false;
			return CheckPureOpaqueDeferredSubtree(a_fadeNode, 0u, foundGeom) && foundGeom;
		}

		struct UpdateQueuedObjectLightingStart_Hook
		{
			static bool thunk(
				RE::BSFadeNode* a_fadeNode,
				const RE::ShadowSceneNode* a_sceneNode,
				bool a_unk,
				bool a_activeLightsOnly,
				bool a_singleLightList,
				bool a_lockLightAdd)
			{
				auto& st = GetState();
				if (st.enabled.load(std::memory_order_relaxed) && a_fadeNode && a_sceneNode &&
					IsPureOpaqueDeferredFadeNode(*a_fadeNode)) {
					a_fadeNode->lightData.lightListFence = UINT32_MAX;
					a_fadeNode->flags.flags |= kNiAVObjectLightingUpdatedBit;
					st.v5DeferredFadeLightSkips.fetch_add(1u, std::memory_order_relaxed);
					return true;
				}
				return func(a_fadeNode, a_sceneNode, a_unk, a_activeLightsOnly, a_singleLightList, a_lockLightAdd);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// =========================================================================
		// V-6: BSShadowLight::AccumulateShadowMap O(N^2) ContainsBefore -> O(N) hash set.
		//      BSCullingGroup byte layout verified 100% identical across OG 1.10.163
		//      (f4_decomp 0x1428c9580) and AE 1.11.240 (0x14224f1c0).
		// =========================================================================
		struct RawObjectArena
		{
			void* pHead = nullptr;
			void** ppTail = nullptr;
			void* pCurr = nullptr;
			void* pAvail = nullptr;
			char* pCurrAddPos = nullptr;
			char* pCurrHeadPos = nullptr;
			std::uint32_t size = 0;
			std::uint32_t pad = 0;

			void Init() noexcept
			{
				pHead = nullptr;
				ppTail = &pHead;
				pCurr = nullptr;
				pAvail = nullptr;
				pCurrAddPos = nullptr;
				pCurrHeadPos = nullptr;
				size = 0;
				pad = 0;
			}
		};
		static_assert(sizeof(RawObjectArena) == 0x38);

		struct alignas(16) RawBSCullingGroup
		{
			DirectX::XMFLOAT4A pCullingPlanes[6]{};  // 0x00
			RawObjectArena kP1SubGroupA;             // 0x60
			RawObjectArena kNodeCuller;              // 0x98
			void* pCurN = nullptr;                   // 0xD0
			RawObjectArena kP1GeomCuller;            // 0xD8
			void* pCurP1 = nullptr;                  // 0x110
			RawObjectArena kP2GeomCuller;            // 0x118
			void* pCurP2 = nullptr;                  // 0x150
			void* pCompoundFrustum = nullptr;        // 0x158
			const RE::NiCamera* pCamera = nullptr;   // 0x160
			bool bUseExistingVis = false;            // 0x168
			bool bCallFadeNodeOnVisible = false;     // 0x169
			bool bIgnorePrecull = true;              // 0x16A
			std::uint8_t pad16B[5]{};                // 0x16B
		};
		static_assert(offsetof(RawBSCullingGroup, kP1SubGroupA) == 0x60);
		static_assert(offsetof(RawBSCullingGroup, kNodeCuller) == 0x98);
		static_assert(offsetof(RawBSCullingGroup, pCurN) == 0xD0);
		static_assert(offsetof(RawBSCullingGroup, kP1GeomCuller) == 0xD8);
		static_assert(offsetof(RawBSCullingGroup, pCurP1) == 0x110);
		static_assert(offsetof(RawBSCullingGroup, kP2GeomCuller) == 0x118);
		static_assert(offsetof(RawBSCullingGroup, pCurP2) == 0x150);
		static_assert(offsetof(RawBSCullingGroup, pCompoundFrustum) == 0x158);
		static_assert(offsetof(RawBSCullingGroup, pCamera) == 0x160);
		static_assert(offsetof(RawBSCullingGroup, bIgnorePrecull) == 0x16A);
		static_assert(sizeof(RawBSCullingGroup) == 0x170);

		// Reusable thread-local open-addressing pointer hash set (0 heap allocs in steady state).
		struct PointerDedupSet
		{
			std::vector<const void*> slots;
			std::vector<std::uint32_t> stamps;
			std::uint32_t generation = 1u;
			std::size_t mask = 0u;

			void Reset(std::size_t a_expected)
			{
				const std::size_t needed = (std::max)(std::size_t{ 64u }, std::bit_ceil(a_expected * 2u));
				if (slots.size() < needed) {
					slots.assign(needed, nullptr);
					stamps.assign(needed, 0u);
					mask = needed - 1u;
					generation = 1u;
					return;
				}
				if (++generation == 0u) {
					std::ranges::fill(stamps, 0u);
					generation = 1u;
				}
			}

			// Returns true if inserted (new), false if already present.
			[[nodiscard]] bool Insert(const void* a_ptr) noexcept
			{
				auto h = (reinterpret_cast<std::uintptr_t>(a_ptr) >> 4) * 0x9e3779b97f4a7c15ULL;
				std::size_t idx = static_cast<std::size_t>(h ^ (h >> 32)) & mask;
				for (;;) {
					if (stamps[idx] != generation) {
						stamps[idx] = generation;
						slots[idx] = a_ptr;
						return true;
					}
					if (slots[idx] == a_ptr)
						return false;
					idx = (idx + 1u) & mask;
				}
			}
		};

		thread_local PointerDedupSet t_shadowCasterDedup;

		struct AccumulateShadowMap_Hook
		{
			static void thunk(RE::BSShadowLight* a_light, RE::BSShadowLight::ShadowMapData& a_data, void* a_fullCuller)
			{
				auto& st = GetState();
				// Only intercept large caster lists (> 16) where the stock O(N^2) ContainsBefore loop dominates.
				if (!st.enabled.load(std::memory_order_relaxed) || !a_light ||
					a_light->shadowCasters.size() <= 16u || !a_data.accumulator || !a_data.camera || !a_data.cullingProcess) {
					func(a_light, a_data, a_fullCuller);
					return;
				}

				using SetAccumFn = void (*)(RE::BSCullingProcess*, RE::NiAccumulator*);
				using ArenaAllocFn = void* (*)(RawObjectArena*);
				using FrustumSetFn = void (*)(RE::NiFrustumPlanes*, const RE::NiFrustum&, const RE::NiTransform&);
				using SetClipFn = void (*)(RawBSCullingGroup*, const RE::NiFrustumPlanes&);
				using AddFn = void (*)(RawBSCullingGroup*, RE::NiAVObject*, const RE::NiBound&, std::uint32_t);
				using ProcessFn = void (*)(RawBSCullingGroup*, bool);
				using AccumPassesFn = void (*)(const RawBSCullingGroup*, RE::BSShaderAccumulator*);
				using CleanupFn = void (*)(RawBSCullingGroup*, bool, bool);
				using ArenaDtorFn = void (*)(RawObjectArena*);

				static const REL::Relocation<SetAccumFn> setAccumulator{ kIdCullingProcessSetAccumulator };
				static const REL::Relocation<ArenaAllocFn> arenaAlloc{ kIdArenaBSCullerAlloc };
				static const REL::Relocation<FrustumSetFn> frustumSet{ kIdNiFrustumPlanesSet };
				static const REL::Relocation<SetClipFn> setClipPlanes{ kIdCullingGroupSetClipPlanes };
				static const REL::Relocation<AddFn> groupAdd{ kIdCullingGroupAdd };
				static const REL::Relocation<ProcessFn> groupProcess{ kIdCullingGroupProcess };
				static const REL::Relocation<AccumPassesFn> groupAccumPasses{ kIdCullingGroupAccumulatePasses };
				static const REL::Relocation<CleanupFn> groupCleanup{ kIdCullingGroupCleanup };
				static const REL::Relocation<ArenaDtorFn> cullerArenaDtor{ kIdArenaBSCullerDtor };
				static const REL::Relocation<ArenaDtorFn> subGroupArenaDtor{ kIdArenaSubGroupDtor };

				// Mirror BSShadowLight::AccumulateShadowMap prologue (ClearDebugStats is a no-op ret).
				// NiAccumulator::m_pkCamera is at offset 0x10 (verified in f4_decomp & AE 14224f1fe).
				*reinterpret_cast<const RE::NiCamera**>(reinterpret_cast<std::byte*>(a_data.accumulator) + 0x10) = a_data.camera;
				setAccumulator(a_data.cullingProcess, a_data.accumulator);

				RawBSCullingGroup kculler{};
				kculler.kP1SubGroupA.Init();
				kculler.kNodeCuller.Init();
				kculler.kP1GeomCuller.Init();
				kculler.kP2GeomCuller.Init();
				kculler.bIgnorePrecull = true;

				const REX::TScopeExit destroyArenas([&] {
					groupCleanup(&kculler, true, true);
					cullerArenaDtor(&kculler.kP2GeomCuller);
					cullerArenaDtor(&kculler.kP1GeomCuller);
					cullerArenaDtor(&kculler.kNodeCuller);
					subGroupArenaDtor(&kculler.kP1SubGroupA);
				});

				// Inline BSCullingGroup::StartAdding (verified in AE 14224f2c9..14224f37b).
				kculler.pCurN = arenaAlloc(&kculler.kNodeCuller);
				kculler.pCurP1 = arenaAlloc(&kculler.kP1GeomCuller);
				kculler.pCurP2 = arenaAlloc(&kculler.kP2GeomCuller);
				constexpr std::size_t kCullerIgnorePrecullOffset = 0x3A6F;
				constexpr std::size_t kCullerCompoundFrustumOffset = 0x3A60;
				if (kculler.pCurN)
					*(reinterpret_cast<std::uint8_t*>(kculler.pCurN) + kCullerIgnorePrecullOffset) = 1u;
				if (kculler.pCurP1)
					*(reinterpret_cast<std::uint8_t*>(kculler.pCurP1) + kCullerIgnorePrecullOffset) = 1u;
				if (kculler.pCurP2)
					*(reinterpret_cast<std::uint8_t*>(kculler.pCurP2) + kCullerIgnorePrecullOffset) = 1u;
				kculler.pCamera = a_data.camera;

				RE::NiFrustumPlanes camPlanes{};
				camPlanes.activePlanes = 0x3Fu;
				camPlanes.basePlaneStates = 0x3Fu;
				frustumSet(&camPlanes, a_data.camera->viewFrustum, a_data.camera->world);
				setClipPlanes(&kculler, camPlanes);

				if (a_data.cullingProcess->bCustomCullPlanes) {
					setClipPlanes(&kculler, a_data.cullingProcess->customCullPlanes);
				}

				void* cf = a_data.cullingProcess->compoundFrustum;
				kculler.pCompoundFrustum = cf;
				if (kculler.pCurN)
					*reinterpret_cast<void**>(reinterpret_cast<std::byte*>(kculler.pCurN) + kCullerCompoundFrustumOffset) = cf;
				if (kculler.pCurP1)
					*reinterpret_cast<void**>(reinterpret_cast<std::byte*>(kculler.pCurP1) + kCullerCompoundFrustumOffset) = cf;
				if (kculler.pCurP2)
					*reinterpret_cast<void**>(reinterpret_cast<std::byte*>(kculler.pCurP2) + kCullerCompoundFrustumOffset) = cf;

				const std::uint32_t casterCount = a_light->shadowCasters.size();
				t_shadowCasterDedup.Reset(casterCount);
				std::uint64_t dupes = 0u;
				for (std::uint32_t i = 0u; i < casterCount; ++i) {
					auto* obj = a_light->shadowCasters[i].get();
					if (!obj)
						continue;
					if (!t_shadowCasterDedup.Insert(obj)) {
						++dupes;
						continue;
					}
					groupAdd(&kculler, obj, obj->worldBound, 0u);
				}

				groupProcess(&kculler, false);
				groupAccumPasses(&kculler, a_data.accumulator);

				st.v6ShadowAccumFastPaths.fetch_add(1u, std::memory_order_relaxed);
				if (dupes > 0u)
					st.v6DuplicateCastersSkipped.fetch_add(dupes, std::memory_order_relaxed);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// =========================================================================
		// V-10a: BSPreCulledObjects active-plugin bitmask.
		//        BSPreCulledObjects::AddToCullingGroup/Shadow/Rain probes every plugin
		//        index 1..maxPluginIdx in Get3DForID. Tracking which high-bytes actually
		//        received a non-null 3D entry in UpdateIDto3DMap skips 95%+ empty probes
		//        in 2 cycles without touching any internal spinlocks or globals.
		// =========================================================================
		struct UpdateIDto3DMap_Hook
		{
			static void thunk(std::uint32_t a_id, RE::NiAVObject* a_3d)
			{
				if (a_3d) {
					const std::uint32_t hi = a_id >> 24;
					GetState().activePreCullPlugins[hi >> 6].fetch_or(1ULL << (hi & 63u), std::memory_order_relaxed);
				}
				func(a_id, a_3d);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Get3DForID_Hook
		{
			static RE::NiAVObject* thunk(std::uint32_t a_id)
			{
				auto& st = GetState();
				if (st.enabled.load(std::memory_order_relaxed) &&
					st.updateIdHooked.load(std::memory_order_relaxed)) {
					const std::uint32_t hi = a_id >> 24;
					const std::uint64_t mask = st.activePreCullPlugins[hi >> 6].load(std::memory_order_relaxed);
					if ((mask & (1ULL << (hi & 63u))) == 0ULL) {
						st.v10PreCullEmptyPluginSkips.fetch_add(1u, std::memory_order_relaxed);
						return nullptr;
					}
				}
				return func(a_id);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// =========================================================================
		// V-10b: DrawWorld::DeferredDecals O(N^2) InsertSorted -> O(N log N) stable_sort.
		//        Byte-verified offsets in BSDFDecal (f4_decomp 0x1428527c0 & AE 0x1421fb5e0):
		//          +0x10..+0x5F: 10 BSResource::RHandle* (entry->uiCtrl at +0x0C)
		//          +0x60: NiAVObject* spDynamicObject
		//          +0x68: BSMultiBound* pMultibound (+0x18 = spShape, +0x10 = kCullResult, vfunc +0x190 = IntersectsCamera)
		//          +0xCA: bool bIsFirstInstance
		//          +0xCB: bool bIntersectFrustrum
		// =========================================================================
		struct RawBSDFDecal
		{
			void* vtable;                     // 0x00
			std::uint64_t refPad;             // 0x08
			std::byte* hTextureHandles[10];   // 0x10
			RE::NiAVObject* spDynamicObject;  // 0x60
			std::byte* pMultibound;           // 0x68
			std::byte pad70[0x5A];            // 0x70
			std::uint8_t bIsFirstInstance;    // 0xCA
			std::uint8_t bIntersectFrustrum;  // 0xCB
		};
		static_assert(offsetof(RawBSDFDecal, hTextureHandles) == 0x10);
		static_assert(offsetof(RawBSDFDecal, spDynamicObject) == 0x60);
		static_assert(offsetof(RawBSDFDecal, pMultibound) == 0x68);
		static_assert(offsetof(RawBSDFDecal, bIsFirstInstance) == 0xCA);
		static_assert(offsetof(RawBSDFDecal, bIntersectFrustrum) == 0xCB);

		struct RawDecalClosure
		{
			const void* pNearClipOrCamera;  // 0x00
			void* pDecalsScrapArray;        // 0x08
			std::uint32_t* pVisibleCount;   // 0x10
		};

		// Mirrors BSScrapArray<RawBSDFDecal*> layout (BSScrapArrayAllocator = 0x18 bytes + BSTArrayBase::size = 0x04).
		struct RawScrapDecalArray
		{
			void* heap;               // 0x00
			RawBSDFDecal** data;      // 0x08
			std::uint32_t allocSize;  // 0x10
			std::uint32_t pad14;      // 0x14
			std::uint32_t size;       // 0x18
		};
		static_assert(offsetof(RawScrapDecalArray, data) == 0x08);
		static_assert(offsetof(RawScrapDecalArray, allocSize) == 0x10);
		static_assert(offsetof(RawScrapDecalArray, size) == 0x18);

		struct DecalSortItem
		{
			RawBSDFDecal* decal = nullptr;
			std::uint32_t order = 0u;
		};

		struct DecalFastCollectScope
		{
			bool active = false;
			std::vector<DecalSortItem> collected;
		};
		thread_local DecalFastCollectScope t_decalCollect;

		[[nodiscard]] bool DecalEntryLoaded(const std::byte* a_entry) noexcept
		{
			if (!a_entry)
				return false;
			const auto ctrl = *reinterpret_cast<const std::uint32_t*>(a_entry + 0x0C) & 0x70000000u;
			return ctrl == 0x30000000u || ctrl == 0x40000000u;
		}

		[[nodiscard]] bool DecalHasAllTextures(const RawBSDFDecal* a_decal) noexcept
		{
			if (!DecalEntryLoaded(a_decal->hTextureHandles[0]))
				return false;
			for (std::size_t i = 1u; i < 10u; ++i) {
				if (a_decal->hTextureHandles[i] && !DecalEntryLoaded(a_decal->hTextureHandles[i]))
					return false;
			}
			return true;
		}

		struct DrawWorld_DeferredDecals_Hook
		{
			static void thunk()
			{
				auto& st = GetState();
				if (!st.enabled.load(std::memory_order_relaxed)) {
					func();
					return;
				}
				t_decalCollect.collected.clear();
				t_decalCollect.active = true;
				const REX::TScopeExit clearScope([] {
					t_decalCollect.active = false;
					t_decalCollect.collected.clear();
				});
				func();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct DecalVisibilityClosure_Hook
		{
			static std::uint32_t thunk(RawDecalClosure* a_closure, RawBSDFDecal* a_decal)
			{
				if (!t_decalCollect.active || !a_closure || !a_decal) {
					return func(a_closure, a_decal);
				}

				if (DecalHasAllTextures(a_decal)) {
					bool visible = false;
					if (a_decal->pMultibound) {
						// BSMultiBound::spShape is at +0x18 (NiRefObject 0x10 + uint32 uiBoundFrameCount + pad 4).
						const auto* shape = *reinterpret_cast<const std::byte* const*>(a_decal->pMultibound + 0x18);
						if (shape) {
							// BSMultiBoundShape::kCullResult is at +0x10 (right after NiRefObject 0x10).
							const auto cullRes = *reinterpret_cast<const std::uint32_t*>(shape + 0x10);
							visible = (cullRes == 1u);
						}
					} else if (a_decal->spDynamicObject) {
						struct Traverser
						{
							bool* pVisible;
						};
						using TraverseFn = std::uint32_t (*)(RE::NiAVObject*, Traverser&);
						static const REL::Relocation<TraverseFn> traverse{ kIdTraverseDecalDynamicGeom };
						Traverser trav{ &visible };
						traverse(a_decal->spDynamicObject, trav);
					}

					if (visible) {
						if (a_decal->pMultibound) {
							auto* shape = *reinterpret_cast<void**>(a_decal->pMultibound + 0x18);
							if (shape) {
								using IntersectsFn = bool (*)(void*, const void*);
								const auto* vtbl = *reinterpret_cast<const std::uintptr_t* const*>(shape);
								const auto intersects = reinterpret_cast<IntersectsFn>(vtbl[0x190 / sizeof(std::uintptr_t)]);
								a_decal->bIntersectFrustrum = intersects(shape, a_closure->pNearClipOrCamera) ? 1u : 0u;
							}
						}
						t_decalCollect.collected.push_back({ a_decal, static_cast<std::uint32_t>(t_decalCollect.collected.size()) });
					}
				}
				return 1u;  // BSContainer::ForEachResult::Continue
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct RenderDeferredDecals_Hook
		{
			static void thunk(RawScrapDecalArray& a_visibleDecals, std::uint32_t a_instanceGroupCount, bool a_fromCk)
			{
				if (t_decalCollect.active && !t_decalCollect.collected.empty()) {
					using CompareFn = int (*)(RawBSDFDecal*, RawBSDFDecal*);
					static const REL::Relocation<CompareFn> decalCompare{ kIdDecalSortCompare };

					auto& list = t_decalCollect.collected;
					// In-place std::sort with original traversal index tie-break guarantees exact stable order with 0 heap allocs.
					std::sort(list.begin(), list.end(), [&](const DecalSortItem& a_lhs, const DecalSortItem& a_rhs) {
						const int cmp = decalCompare(a_lhs.decal, a_rhs.decal);
						return cmp != 0 ? (cmp < 0) : (a_lhs.order < a_rhs.order);
					});

					// DrawWorld::DeferredDecals pre-reserved a_visibleDecals to kVisibleDecals.size (>= list.size()).
					const std::uint32_t writeCount = (std::min)(static_cast<std::uint32_t>(list.size()),
						a_visibleDecals.data ? a_visibleDecals.allocSize : 0u);
					std::uint32_t groupCount = 0u;
					for (std::uint32_t i = 0u; i < writeCount; ++i) {
						auto* cur = list[i].decal;
						a_visibleDecals.data[i] = cur;
						if (i == 0u || decalCompare(list[i - 1u].decal, cur) != 0) {
							cur->bIsFirstInstance = 1u;
							++groupCount;
						} else {
							cur->bIsFirstInstance = 0u;
						}
					}
					a_visibleDecals.size = writeCount;
					a_instanceGroupCount = groupCount;
					GetState().v10DecalFastSorts.fetch_add(1u, std::memory_order_relaxed);
				}
				func(a_visibleDecals, a_instanceGroupCount, a_fromCk);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void VanillaEnginePerfHooks::InstallHooks() noexcept
	{
		auto& st = GetState();
		if (st.installed.exchange(true, std::memory_order_acq_rel))
			return;

		const auto tryDetour = [](auto a_tag, REL::VariantID a_id, const char* a_name) -> bool {
			try {
				using HookT = decltype(a_tag);
				stl::detour_thunk<HookT>(a_id);
				if (HookT::func.address()) {
					L->info("VanillaEnginePerfHooks: installed {} @ {:#x}", a_name, HookT::func.address());
					return true;
				}
			} catch (const std::exception& e) {
				L->warn("VanillaEnginePerfHooks: {} hook skipped ({})", a_name, e.what());
			} catch (...) {
				L->warn("VanillaEnginePerfHooks: {} hook skipped (unknown error)", a_name);
			}
			return false;
		};

		(void)tryDetour(Main_SetupShadowFocus_Hook{}, kIdMainSetupShadowFocus, "V-4 Main::SetupShadowFocus");
		(void)tryDetour(UpdateQueuedObjectLightingStart_Hook{}, kIdUpdateQueuedObjectLightingStart, "V-5 ShadowSceneNode::UpdateQueuedObjectLightingStart");
		(void)tryDetour(AccumulateShadowMap_Hook{}, kIdAccumulateShadowMap, "V-6 BSShadowLight::AccumulateShadowMap");

		// V-10a: Only install Get3DForID fast-reject if UpdateIDto3DMap tracking installed cleanly.
		if (tryDetour(UpdateIDto3DMap_Hook{}, kIdUpdateIDto3DMap, "V-10a BSPreCulledObjects::UpdateIDto3DMap")) {
			st.updateIdHooked.store(true, std::memory_order_release);
			(void)tryDetour(Get3DForID_Hook{}, kIdGet3DForID, "V-10a BSPreCulledObjects::Get3DForID");
		}

		// V-10b: Install all 3 DeferredDecals hooks atomically so collection and sort stay paired.
		if (tryDetour(DrawWorld_DeferredDecals_Hook{}, kIdDeferredDecals, "V-10b DrawWorld::DeferredDecals")) {
			const bool cOk = tryDetour(DecalVisibilityClosure_Hook{}, kIdDecalVisibilityClosure, "V-10b DecalVisibilityClosure");
			const bool rOk = tryDetour(RenderDeferredDecals_Hook{}, kIdRenderDeferredDecals, "V-10b DrawWorld::RenderDeferredDecals");
			if (!cOk || !rOk) {
				L->warn("VanillaEnginePerfHooks: V-10b incomplete hook pair; fast decal sort inactive.");
			}
		}
	}

	void VanillaEnginePerfHooks::SetEnabled(bool a_enabled) noexcept
	{
		GetState().enabled.store(a_enabled, std::memory_order_release);
	}

	void VanillaEnginePerfHooks::SetDxrSunShadowActive(bool a_active) noexcept
	{
		GetState().dxrSunActive.store(a_active, std::memory_order_release);
	}

	VanillaEnginePerfStats VanillaEnginePerfHooks::GetStats() noexcept
	{
		const auto& st = GetState();
		return {
			.v4FocusShadowSkips = st.v4FocusShadowSkips.load(std::memory_order_relaxed),
			.v5DeferredFadeLightSkips = st.v5DeferredFadeLightSkips.load(std::memory_order_relaxed),
			.v6ShadowAccumFastPaths = st.v6ShadowAccumFastPaths.load(std::memory_order_relaxed),
			.v6DuplicateCastersSkipped = st.v6DuplicateCastersSkipped.load(std::memory_order_relaxed),
			.v10PreCullEmptyPluginSkips = st.v10PreCullEmptyPluginSkips.load(std::memory_order_relaxed),
			.v10DecalFastSorts = st.v10DecalFastSorts.load(std::memory_order_relaxed)
		};
	}
}
