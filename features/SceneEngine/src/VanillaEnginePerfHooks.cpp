#include "VanillaEnginePerfHooks.h"

#include "Log.h"
#include "Render/Engine.h"
#include "Render/HookRegistry.h"
#include "Render/Occlusion/OccluderWalk.h"
#include "SubsurfaceScattering.h"
#include "Utils/HookOwner.h"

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
#include <d3d11_1.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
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
		constexpr REL::VariantID kIdNiFrustumPlanesSet{ 656803, 2270323 };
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
			std::atomic_bool decalFastSortReady{ false };

			// 256-bit monotonic bitmask of plugin high-bytes (id >> 24) observed in BSPreCulledObjects::UpdateIDto3DMap.
			std::array<std::atomic<std::uint64_t>, 4> activePreCullPlugins{};

			std::atomic<std::uint64_t> v4FocusShadowSkips{ 0 };
			std::atomic<std::uint64_t> v5DeferredFadeLightSkips{ 0 };
			std::atomic<std::uint64_t> v6ShadowAccumFastPaths{ 0 };
			std::atomic<std::uint64_t> v6DuplicateCastersSkipped{ 0 };
			std::atomic<std::uint64_t> v10PreCullEmptyPluginSkips{ 0 };
			std::atomic<std::uint64_t> v10DecalFastSorts{ 0 };
			std::atomic<std::uint64_t> v8ShadowCacheHits{ 0 };
			std::atomic<std::uint64_t> v8RingBatches{ 0 };
			std::atomic<std::uint64_t> v8RingDrawsPacked{ 0 };
			std::atomic<std::uint64_t> v8ZPrepassPsCbSkips{ 0 };

			// Phase P5-C (V-8): Lazy immediate-context D3D11.1 submission state (render-thread owned).
			std::once_flag v8ContextOnce;
			std::atomic_bool v8ContextHooked{ false };
			ID3D11DeviceContext* v8HookedCtx = nullptr;
			winrt::com_ptr<ID3D11DeviceContext1> v8Ctx1;
			ID3D11Device* v8RingDevice = nullptr;
			winrt::com_ptr<ID3D11Buffer> v8RingCB;
			UINT v8RingBytes = 0u;
			UINT v8RingOffset = 0u;
			bool v8RingSupported = false;
			bool v8RingSupportsNoOverwrite = false;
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
				if (!st.enabled.load(std::memory_order_relaxed) ||
					!st.decalFastSortReady.load(std::memory_order_acquire)) {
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

		// =========================================================================
		// V-8: ProcessCommandBuffer & DoZPrePass D3D11.1 Submission Optimization
		//      (100% cross-version OG 1.10.163 / NG 1.10.984 / AE 1.11.240).
		//      Verified byte-for-byte against f4_decomp (0x141d13a10, 0x141d12980,
		//      0x141d1b730, 0x141d1bb00) and AE 1.11.240 (0x141820bf0, 0x14181faa0):
		//        1) ProcessCommandBuffer VS b2 (pvconstants) -> 4 MiB dynamic ring CB
		//           with 1 Map(WRITE_NO_OVERWRITE/DISCARD) + 1 Unmap per batch, and
		//           VSSetConstantBuffers1(2, 1, &ringCB, &firstConst, &numConst) per draw.
		//        2) DoZPrePass 16-byte alpha-test PS b2 (DAT_1461ddc30) bitwise dedup
		//           skipping identical Map(WRITE_DISCARD) + Unmap calls.
		//        3) Scoped in-pass redundant-bind shadow cache for PS SRV[0..15],
		//           VS SRV[0..15], PS CB[0..3], IA VB[0..1], and IA IB.
		// =========================================================================
		struct RawCmdBufCommand
		{
			std::uint32_t uiVertexConstantSize;  // 0x00
			std::uint8_t ucDrawCount;            // 0x04
			std::uint8_t ucTextureCount;         // 0x05
			std::uint8_t ucBufferCount;          // 0x06
			std::uint8_t ucStencilRef;           // 0x07
			std::uint32_t uiConstantSize;        // 0x08
			std::int32_t iRasterState;           // 0x0C
			std::int32_t iDepthStencilState;     // 0x10
			std::uint32_t uiStartIndex[10];      // 0x14
			std::uint32_t uiIndexCount[10];      // 0x3C
			std::uint32_t unk064;                // 0x64
			void* pDynamicTriShape;              // 0x68
			void* pIndexBuffer;                  // 0x70
			std::uint64_t unk078;                // 0x78
			std::uint64_t unk080;                // 0x80
			std::byte Data[1];                   // 0x88
		};
		static_assert(offsetof(RawCmdBufCommand, uiVertexConstantSize) == 0x00);
		static_assert(offsetof(RawCmdBufCommand, ucDrawCount) == 0x04);
		static_assert(offsetof(RawCmdBufCommand, uiConstantSize) == 0x08);
		static_assert(offsetof(RawCmdBufCommand, uiIndexCount) == 0x3C);
		static_assert(offsetof(RawCmdBufCommand, Data) == 0x88);

		constexpr UINT kV8TrackedSrvSlots = 16u;
		constexpr UINT kV8TrackedPsCbSlots = 4u;
		constexpr UINT kV8TrackedVbSlots = 2u;
		constexpr UINT kV8RingPreferredBytes = 4u * 1024u * 1024u;
		constexpr UINT kV8RingFallbackBytes = 1u * 1024u * 1024u;

		struct V8ThreadScope
		{
			ID3D11DeviceContext* ctx = nullptr;
			bool active = false;        // True inside ProcessCommandBuffer or DoZPrePass
			bool shadowActive = false;  // True once pass enters draw loop (after initial SetDirtyStates in ProcessCommandBuffer)
			bool inCmdBuf = false;
			bool inZPrePass = false;

			// ProcessCommandBuffer VS b2 ring state
			bool cmdBufPendingInit = false;
			char** cmdBufApBuffer = nullptr;
			bool ringActive = false;
			ID3D11Buffer* ringTargetBuf = nullptr;
			UINT ringBaseConst = 0u;
			UINT ringStrideConst = 0u;
			UINT ringSlotBytes = 0u;
			std::uint32_t ringCount = 0u;
			std::uint32_t ringCursor = 0u;
			std::vector<std::byte> dummySink;

			// DoZPrePass 16-byte alpha-test PS b2 identical-upload dedup state
			ID3D11Buffer* psSmallTarget = nullptr;
			bool psSmallValid = false;
			bool psSmallMapped = false;
			alignas(16) std::uint8_t psSmallStaging[16]{};
			alignas(16) std::uint8_t psSmallLast[16]{};

			// Scoped D3D11 shadow cache (all valid masks cleared on pass entry)
			std::array<ID3D11ShaderResourceView*, kV8TrackedSrvSlots> psSrvs{};
			std::uint16_t psSrvValid = 0u;
			std::array<ID3D11ShaderResourceView*, kV8TrackedSrvSlots> vsSrvs{};
			std::uint16_t vsSrvValid = 0u;
			std::array<ID3D11Buffer*, kV8TrackedPsCbSlots> psCbs{};
			std::uint8_t psCbValid = 0u;
			std::array<ID3D11Buffer*, kV8TrackedVbSlots> iaVbs{};
			std::array<UINT, kV8TrackedVbSlots> iaVbStrides{};
			std::array<UINT, kV8TrackedVbSlots> iaVbOffsets{};
			std::uint8_t iaVbValid = 0u;
			ID3D11Buffer* iaIb = nullptr;
			DXGI_FORMAT iaIbFormat = DXGI_FORMAT_UNKNOWN;
			UINT iaIbOffset = 0u;
			bool iaIbValid = false;

			std::uint64_t localCacheHits = 0u;
			std::uint64_t localPsCbSkips = 0u;

			void ResetShadowCache() noexcept
			{
				psSrvValid = 0u;
				vsSrvValid = 0u;
				psCbValid = 0u;
				iaVbValid = 0u;
				iaIbValid = false;
			}
		};

		thread_local V8ThreadScope t_v8;

		[[nodiscard]] bool CommandHasDrawableIndices(const RawCmdBufCommand* a_cmd) noexcept
		{
			if (!a_cmd || a_cmd->ucDrawCount == 0u)
				return false;
			const std::uint32_t n = (std::min<std::uint32_t>)(a_cmd->ucDrawCount, 10u);
			for (std::uint32_t i = 0u; i < n; ++i) {
				if (a_cmd->uiIndexCount[i] > 0u)
					return true;
			}
			return false;
		}

		[[nodiscard]] UINT GetCachedBufferByteWidth(ID3D11Buffer* a_buf) noexcept
		{
			if (!a_buf)
				return 0u;
			D3D11_BUFFER_DESC desc{};
			a_buf->GetDesc(&desc);
			return desc.ByteWidth;
		}

		void EnsureV8RingBuffer(ID3D11DeviceContext* a_ctx) noexcept
		{
			auto& st = GetState();
			winrt::com_ptr<ID3D11Device> dev;
			a_ctx->GetDevice(dev.put());
			if (!dev)
				return;
			if (st.v8RingDevice == dev.get() && st.v8RingCB)
				return;

			st.v8RingDevice = dev.get();
			st.v8RingCB = nullptr;
			st.v8Ctx1 = nullptr;
			st.v8RingBytes = 0u;
			st.v8RingOffset = 0u;
			st.v8RingSupported = false;
			st.v8RingSupportsNoOverwrite = false;

			if (FAILED(a_ctx->QueryInterface(IID_PPV_ARGS(st.v8Ctx1.put()))) || !st.v8Ctx1)
				return;

			D3D11_FEATURE_DATA_D3D11_OPTIONS opts{};
			if (FAILED(dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &opts, sizeof(opts))) ||
				!opts.ConstantBufferOffsetting) {
				return;
			}

			for (const UINT candidateBytes : { kV8RingPreferredBytes, kV8RingFallbackBytes }) {
				D3D11_BUFFER_DESC bd{};
				bd.ByteWidth = candidateBytes;
				bd.Usage = D3D11_USAGE_DYNAMIC;
				bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
				bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
				if (SUCCEEDED(dev->CreateBuffer(&bd, nullptr, st.v8RingCB.put())) && st.v8RingCB) {
					st.v8RingBytes = candidateBytes;
					st.v8RingSupported = true;
					st.v8RingSupportsNoOverwrite = (opts.MapNoOverwriteOnDynamicConstantBuffer != FALSE);
					L->info("VanillaEnginePerfHooks: V-8 D3D11.1 VS b2 ring CB ready ({} KiB, NoOverwrite={}).",
						candidateBytes / 1024u, st.v8RingSupportsNoOverwrite);
					return;
				}
			}
		}

		// Forward-declared Map/Unmap hooks so PrepareCmdBufRing and PsCb dedup call original driver methods directly.
		struct Ctx_VSSetConstantBuffers_Hook
		{
			static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_ctx, UINT a_startSlot, UINT a_numBuffers, ID3D11Buffer* const* a_ppBuffers);
			static inline void(STDMETHODCALLTYPE* func)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*) = nullptr;
		};

		struct Ctx_Map_Hook
		{
			static HRESULT STDMETHODCALLTYPE thunk(
				ID3D11DeviceContext* a_ctx,
				ID3D11Resource* a_pResource,
				UINT a_subresource,
				D3D11_MAP a_mapType,
				UINT a_mapFlags,
				D3D11_MAPPED_SUBRESOURCE* a_pMapped);
			static inline HRESULT(STDMETHODCALLTYPE* func)(
				ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*) = nullptr;
		};

		struct Ctx_Unmap_Hook
		{
			static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_ctx, ID3D11Resource* a_pResource, UINT a_subresource);
			static inline void(STDMETHODCALLTYPE* func)(ID3D11DeviceContext*, ID3D11Resource*, UINT) = nullptr;
		};

		struct Ctx_PSSetShaderResources_Hook
		{
			static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_ctx, UINT a_startSlot, UINT a_numViews, ID3D11ShaderResourceView* const* a_ppViews)
			{
				if (t_v8.shadowActive && a_ctx == t_v8.ctx && a_startSlot < kV8TrackedSrvSlots && a_numViews > 0u) {
					const UINT end = (std::min)(a_startSlot + a_numViews, kV8TrackedSrvSlots);
					if (a_ppViews) {
						if (a_startSlot + a_numViews <= kV8TrackedSrvSlots) {
							bool allMatch = true;
							for (UINT i = 0u; i < a_numViews; ++i) {
								const UINT slot = a_startSlot + i;
								const auto bit = static_cast<std::uint16_t>(1u << slot);
								if ((t_v8.psSrvValid & bit) == 0u || t_v8.psSrvs[slot] != a_ppViews[i]) {
									allMatch = false;
									break;
								}
							}
							if (allMatch) {
								++t_v8.localCacheHits;
								return;
							}
						}
						for (UINT slot = a_startSlot; slot < end; ++slot) {
							t_v8.psSrvs[slot] = a_ppViews[slot - a_startSlot];
							t_v8.psSrvValid |= static_cast<std::uint16_t>(1u << slot);
						}
					} else {
						for (UINT slot = a_startSlot; slot < end; ++slot) {
							t_v8.psSrvValid &= static_cast<std::uint16_t>(~(1u << slot));
						}
					}
				}
				func(a_ctx, a_startSlot, a_numViews, a_ppViews);
			}
			static inline void(STDMETHODCALLTYPE* func)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*) = nullptr;
		};

		struct Ctx_VSSetShaderResources_Hook
		{
			static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_ctx, UINT a_startSlot, UINT a_numViews, ID3D11ShaderResourceView* const* a_ppViews)
			{
				if (t_v8.shadowActive && a_ctx == t_v8.ctx && a_startSlot < kV8TrackedSrvSlots && a_numViews > 0u) {
					const UINT end = (std::min)(a_startSlot + a_numViews, kV8TrackedSrvSlots);
					if (a_ppViews) {
						if (a_startSlot + a_numViews <= kV8TrackedSrvSlots) {
							bool allMatch = true;
							for (UINT i = 0u; i < a_numViews; ++i) {
								const UINT slot = a_startSlot + i;
								const auto bit = static_cast<std::uint16_t>(1u << slot);
								if ((t_v8.vsSrvValid & bit) == 0u || t_v8.vsSrvs[slot] != a_ppViews[i]) {
									allMatch = false;
									break;
								}
							}
							if (allMatch) {
								++t_v8.localCacheHits;
								return;
							}
						}
						for (UINT slot = a_startSlot; slot < end; ++slot) {
							t_v8.vsSrvs[slot] = a_ppViews[slot - a_startSlot];
							t_v8.vsSrvValid |= static_cast<std::uint16_t>(1u << slot);
						}
					} else {
						for (UINT slot = a_startSlot; slot < end; ++slot) {
							t_v8.vsSrvValid &= static_cast<std::uint16_t>(~(1u << slot));
						}
					}
				}
				func(a_ctx, a_startSlot, a_numViews, a_ppViews);
			}
			static inline void(STDMETHODCALLTYPE* func)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*) = nullptr;
		};

		struct Ctx_PSSetConstantBuffers_Hook
		{
			static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_ctx, UINT a_startSlot, UINT a_numBuffers, ID3D11Buffer* const* a_ppBuffers)
			{
				if (t_v8.active && a_ctx == t_v8.ctx) {
					// Track DoZPrePass 16-byte alpha-test PS b2 buffer for identical-upload dedup.
					if (t_v8.inZPrePass && a_startSlot <= 2u && (a_startSlot + a_numBuffers) > 2u) {
						ID3D11Buffer* b2 = a_ppBuffers ? a_ppBuffers[2u - a_startSlot] : nullptr;
						ID3D11Buffer* nextTarget = (b2 && GetCachedBufferByteWidth(b2) == 16u) ? b2 : nullptr;
						if (nextTarget != t_v8.psSmallTarget) {
							t_v8.psSmallTarget = nextTarget;
							t_v8.psSmallValid = false;
							t_v8.psSmallMapped = false;
						}
					}
					if (t_v8.shadowActive && a_startSlot < kV8TrackedPsCbSlots && a_numBuffers > 0u) {
						const UINT end = (std::min)(a_startSlot + a_numBuffers, kV8TrackedPsCbSlots);
						if (a_ppBuffers) {
							if (a_startSlot + a_numBuffers <= kV8TrackedPsCbSlots) {
								bool allMatch = true;
								for (UINT i = 0u; i < a_numBuffers; ++i) {
									const UINT slot = a_startSlot + i;
									const auto bit = static_cast<std::uint8_t>(1u << slot);
									if ((t_v8.psCbValid & bit) == 0u || t_v8.psCbs[slot] != a_ppBuffers[i]) {
										allMatch = false;
										break;
									}
								}
								if (allMatch) {
									++t_v8.localCacheHits;
									return;
								}
							}
							for (UINT slot = a_startSlot; slot < end; ++slot) {
								t_v8.psCbs[slot] = a_ppBuffers[slot - a_startSlot];
								t_v8.psCbValid |= static_cast<std::uint8_t>(1u << slot);
							}
						} else {
							for (UINT slot = a_startSlot; slot < end; ++slot) {
								t_v8.psCbValid &= static_cast<std::uint8_t>(~(1u << slot));
							}
						}
					}
				}
				func(a_ctx, a_startSlot, a_numBuffers, a_ppBuffers);
			}
			static inline void(STDMETHODCALLTYPE* func)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*) = nullptr;
		};

		struct Ctx_IASetVertexBuffers_Hook
		{
			static void STDMETHODCALLTYPE thunk(
				ID3D11DeviceContext* a_ctx,
				UINT a_startSlot,
				UINT a_numBuffers,
				ID3D11Buffer* const* a_ppVbs,
				const UINT* a_pStrides,
				const UINT* a_pOffsets)
			{
				if (t_v8.shadowActive && a_ctx == t_v8.ctx && a_startSlot < kV8TrackedVbSlots) {
					if (a_numBuffers > 0u && a_ppVbs && a_pStrides && a_pOffsets) {
						const UINT end = (std::min)(a_startSlot + a_numBuffers, kV8TrackedVbSlots);
						if (a_startSlot + a_numBuffers <= kV8TrackedVbSlots) {
							bool allMatch = true;
							for (UINT i = 0u; i < a_numBuffers; ++i) {
								const UINT slot = a_startSlot + i;
								const auto bit = static_cast<std::uint8_t>(1u << slot);
								if ((t_v8.iaVbValid & bit) == 0u ||
									t_v8.iaVbs[slot] != a_ppVbs[i] ||
									t_v8.iaVbStrides[slot] != a_pStrides[i] ||
									t_v8.iaVbOffsets[slot] != a_pOffsets[i]) {
									allMatch = false;
									break;
								}
							}
							if (allMatch) {
								++t_v8.localCacheHits;
								return;
							}
						}
						for (UINT slot = a_startSlot; slot < end; ++slot) {
							const UINT i = slot - a_startSlot;
							t_v8.iaVbs[slot] = a_ppVbs[i];
							t_v8.iaVbStrides[slot] = a_pStrides[i];
							t_v8.iaVbOffsets[slot] = a_pOffsets[i];
							t_v8.iaVbValid |= static_cast<std::uint8_t>(1u << slot);
						}
					} else {
						t_v8.iaVbValid = 0u;
					}
				}
				func(a_ctx, a_startSlot, a_numBuffers, a_ppVbs, a_pStrides, a_pOffsets);
			}
			static inline void(STDMETHODCALLTYPE* func)(
				ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*) = nullptr;
		};

		struct Ctx_IASetIndexBuffer_Hook
		{
			static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* a_ctx, ID3D11Buffer* a_pIb, DXGI_FORMAT a_format, UINT a_offset)
			{
				if (t_v8.shadowActive && a_ctx == t_v8.ctx) {
					if (t_v8.iaIbValid && t_v8.iaIb == a_pIb && t_v8.iaIbFormat == a_format && t_v8.iaIbOffset == a_offset) {
						++t_v8.localCacheHits;
						return;
					}
					t_v8.iaIb = a_pIb;
					t_v8.iaIbFormat = a_format;
					t_v8.iaIbOffset = a_offset;
					t_v8.iaIbValid = true;
				}
				func(a_ctx, a_pIb, a_format, a_offset);
			}
			static inline void(STDMETHODCALLTYPE* func)(ID3D11DeviceContext*, ID3D11Buffer*, DXGI_FORMAT, UINT) = nullptr;
		};

		bool TryPrepareCmdBufRing(ID3D11DeviceContext* a_ctx, ID3D11Buffer* a_pvconstants, char** a_apBuffer) noexcept
		{
			auto& st = GetState();
			if (!a_pvconstants || !a_apBuffer || !*a_apBuffer || !st.v8RingSupported || !st.v8RingCB || !st.v8Ctx1)
				return false;

			const UINT cbWidth = GetCachedBufferByteWidth(a_pvconstants);
			if (cbWidth == 0u || cbWidth > 65536u)
				return false;
			const UINT slotBytes = (cbWidth + 255u) & ~255u;
			const UINT strideConst = slotBytes / 16u;
			if (strideConst == 0u || strideConst > 4096u)
				return false;

			std::uint32_t validDraws = 0u;
			std::uint32_t maxVcs = 0u;
			for (char** p = a_apBuffer; *p != nullptr; ++p) {
				const auto* cmd = reinterpret_cast<const RawCmdBufCommand*>(*p);
				if (!CommandHasDrawableIndices(cmd))
					continue;
				++validDraws;
				if (cmd->uiVertexConstantSize > maxVcs)
					maxVcs = cmd->uiVertexConstantSize;
			}
			if (validDraws < 2u || maxVcs > slotBytes)
				return false;

			const std::uint64_t batchBytes64 = static_cast<std::uint64_t>(validDraws) * slotBytes;
			if (batchBytes64 > st.v8RingBytes)
				return false;
			const UINT batchBytes = static_cast<UINT>(batchBytes64);

			if (t_v8.dummySink.size() < slotBytes) {
				try {
					t_v8.dummySink.resize(slotBytes);
				} catch (...) {
					return false;
				}
			}

			D3D11_MAP mapType = D3D11_MAP_WRITE_DISCARD;
			UINT startOffset = 0u;
			if (st.v8RingSupportsNoOverwrite && (st.v8RingOffset + batchBytes <= st.v8RingBytes)) {
				mapType = D3D11_MAP_WRITE_NO_OVERWRITE;
				startOffset = st.v8RingOffset;
			} else {
				mapType = D3D11_MAP_WRITE_DISCARD;
				startOffset = 0u;
			}

			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(Ctx_Map_Hook::func(a_ctx, st.v8RingCB.get(), 0u, mapType, 0u, &mapped)) || !mapped.pData)
				return false;

			auto* dstBase = static_cast<std::byte*>(mapped.pData) + startOffset;
			std::uint32_t slotIdx = 0u;
			for (char** p = a_apBuffer; *p != nullptr; ++p) {
				const auto* cmd = reinterpret_cast<const RawCmdBufCommand*>(*p);
				if (!CommandHasDrawableIndices(cmd))
					continue;
				auto* dst = dstBase + static_cast<std::size_t>(slotIdx) * slotBytes;
				if (cmd->uiVertexConstantSize > 0u) {
					std::memcpy(dst, cmd->Data + cmd->uiConstantSize, cmd->uiVertexConstantSize);
				}
				++slotIdx;
			}
			Ctx_Unmap_Hook::func(a_ctx, st.v8RingCB.get(), 0u);
			st.v8RingOffset = startOffset + batchBytes;

			t_v8.ringActive = true;
			t_v8.ringTargetBuf = a_pvconstants;
			t_v8.ringBaseConst = startOffset / 16u;
			t_v8.ringStrideConst = strideConst;
			t_v8.ringSlotBytes = slotBytes;
			t_v8.ringCount = validDraws;
			t_v8.ringCursor = 0u;
			st.v8RingBatches.fetch_add(1u, std::memory_order_relaxed);
			st.v8RingDrawsPacked.fetch_add(validDraws, std::memory_order_relaxed);
			return true;
		}

		void STDMETHODCALLTYPE Ctx_VSSetConstantBuffers_Hook::thunk(
			ID3D11DeviceContext* a_ctx,
			UINT a_startSlot,
			UINT a_numBuffers,
			ID3D11Buffer* const* a_ppBuffers)
		{
			if (t_v8.inCmdBuf && t_v8.cmdBufPendingInit && a_ctx == t_v8.ctx &&
				a_startSlot == 2u && a_numBuffers == 1u) {
				t_v8.cmdBufPendingInit = false;
				t_v8.shadowActive = true;
				ID3D11Buffer* pvconstants = a_ppBuffers ? a_ppBuffers[0] : nullptr;
				if (pvconstants && TryPrepareCmdBufRing(a_ctx, pvconstants, t_v8.cmdBufApBuffer)) {
					return;
				}
			}
			func(a_ctx, a_startSlot, a_numBuffers, a_ppBuffers);
		}

		HRESULT STDMETHODCALLTYPE Ctx_Map_Hook::thunk(
			ID3D11DeviceContext* a_ctx,
			ID3D11Resource* a_pResource,
			UINT a_subresource,
			D3D11_MAP a_mapType,
			UINT a_mapFlags,
			D3D11_MAPPED_SUBRESOURCE* a_pMapped)
		{
			if (t_v8.active && a_ctx == t_v8.ctx && a_subresource == 0u &&
				a_mapType == D3D11_MAP_WRITE_DISCARD && a_mapFlags == 0u && a_pMapped) {
				if (t_v8.ringActive && a_pResource == t_v8.ringTargetBuf && t_v8.ringCursor < t_v8.ringCount) {
					a_pMapped->pData = t_v8.dummySink.data();
					a_pMapped->RowPitch = t_v8.ringSlotBytes;
					a_pMapped->DepthPitch = t_v8.ringSlotBytes;
					return S_OK;
				}
				if (t_v8.inZPrePass && t_v8.psSmallTarget && a_pResource == t_v8.psSmallTarget) {
					std::memset(t_v8.psSmallStaging, 0, sizeof(t_v8.psSmallStaging));
					t_v8.psSmallMapped = true;
					a_pMapped->pData = t_v8.psSmallStaging;
					a_pMapped->RowPitch = 16u;
					a_pMapped->DepthPitch = 16u;
					return S_OK;
				}
			}
			return func(a_ctx, a_pResource, a_subresource, a_mapType, a_mapFlags, a_pMapped);
		}

		void STDMETHODCALLTYPE Ctx_Unmap_Hook::thunk(
			ID3D11DeviceContext* a_ctx,
			ID3D11Resource* a_pResource,
			UINT a_subresource)
		{
			if (t_v8.active && a_ctx == t_v8.ctx && a_subresource == 0u) {
				if (t_v8.ringActive && a_pResource == t_v8.ringTargetBuf && t_v8.ringCursor < t_v8.ringCount) {
					const UINT firstConst = t_v8.ringBaseConst + t_v8.ringCursor * t_v8.ringStrideConst;
					++t_v8.ringCursor;
					ID3D11Buffer* ringBuf = GetState().v8RingCB.get();
					GetState().v8Ctx1->VSSetConstantBuffers1(2u, 1u, &ringBuf, &firstConst, &t_v8.ringStrideConst);
					return;
				}
				if (t_v8.inZPrePass && t_v8.psSmallMapped && a_pResource == t_v8.psSmallTarget) {
					t_v8.psSmallMapped = false;
					if (t_v8.psSmallValid && std::memcmp(t_v8.psSmallStaging, t_v8.psSmallLast, sizeof(t_v8.psSmallLast)) == 0) {
						++t_v8.localPsCbSkips;
						return;
					}
					D3D11_MAPPED_SUBRESOURCE mapped{};
					if (SUCCEEDED(Ctx_Map_Hook::func(a_ctx, a_pResource, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)) && mapped.pData) {
						std::memcpy(mapped.pData, t_v8.psSmallStaging, sizeof(t_v8.psSmallStaging));
						func(a_ctx, a_pResource, 0u);
						std::memcpy(t_v8.psSmallLast, t_v8.psSmallStaging, sizeof(t_v8.psSmallLast));
						t_v8.psSmallValid = true;
					}
					return;
				}
			}
			func(a_ctx, a_pResource, a_subresource);
		}

		void EnsureV8ContextHooksInstalled(ID3D11DeviceContext* a_ctx) noexcept
		{
			auto& st = GetState();
			if (!a_ctx)
				return;
			std::call_once(st.v8ContextOnce, [&] {
				try {
					stl::detour_vfunc<7, Ctx_VSSetConstantBuffers_Hook>(a_ctx);
					stl::detour_vfunc<8, Ctx_PSSetShaderResources_Hook>(a_ctx);
					stl::detour_vfunc<14, Ctx_Map_Hook>(a_ctx);
					stl::detour_vfunc<15, Ctx_Unmap_Hook>(a_ctx);
					stl::detour_vfunc<16, Ctx_PSSetConstantBuffers_Hook>(a_ctx);
					stl::detour_vfunc<18, Ctx_IASetVertexBuffers_Hook>(a_ctx);
					stl::detour_vfunc<19, Ctx_IASetIndexBuffer_Hook>(a_ctx);
					stl::detour_vfunc<25, Ctx_VSSetShaderResources_Hook>(a_ctx);

					const bool allOk =
						Ctx_VSSetConstantBuffers_Hook::func &&
						Ctx_PSSetShaderResources_Hook::func &&
						Ctx_Map_Hook::func &&
						Ctx_Unmap_Hook::func &&
						Ctx_PSSetConstantBuffers_Hook::func &&
						Ctx_IASetVertexBuffers_Hook::func &&
						Ctx_IASetIndexBuffer_Hook::func &&
						Ctx_VSSetShaderResources_Hook::func;
					if (allOk) {
						st.v8HookedCtx = a_ctx;
						EnsureV8RingBuffer(a_ctx);
						st.v8ContextHooked.store(true, std::memory_order_release);
						L->info("VanillaEnginePerfHooks: V-8 ID3D11DeviceContext submission hooks active (8 vfuncs).");
					} else {
						L->warn("VanillaEnginePerfHooks: V-8 partial ID3D11DeviceContext hook install; staying passive.");
					}
				} catch (const std::exception& e) {
					L->warn("VanillaEnginePerfHooks: V-8 context hook install failed ({})", e.what());
				} catch (...) {
					L->warn("VanillaEnginePerfHooks: V-8 context hook install failed (unknown error)");
				}
			});
		}

		struct ProcessCommandBuffer_Hook
		{
			static void thunk(RE::BSGraphics::Renderer* a_this, char** a_records)
			{
				auto& st = GetState();
				auto* ctx = engine::GetImmediateContext();
				if (!st.enabled.load(std::memory_order_relaxed) || !ctx || !a_records || !*a_records || t_v8.active) {
					func(a_this, a_records);
					return;
				}
				EnsureV8ContextHooksInstalled(ctx);
				if (!st.v8ContextHooked.load(std::memory_order_acquire) || ctx != st.v8HookedCtx) {
					func(a_this, a_records);
					return;
				}
				EnsureV8RingBuffer(ctx);

				t_v8.ctx = ctx;
				t_v8.active = true;
				t_v8.shadowActive = false;  // Enabled right after SetDirtyStates via VSSetConstantBuffers(2, 1, ...)
				t_v8.inCmdBuf = true;
				t_v8.inZPrePass = false;
				t_v8.cmdBufPendingInit = true;
				t_v8.cmdBufApBuffer = a_records;
				t_v8.ringActive = false;
				t_v8.ringTargetBuf = nullptr;
				t_v8.ringCount = 0u;
				t_v8.ringCursor = 0u;
				t_v8.localCacheHits = 0u;
				t_v8.ResetShadowCache();

				const REX::TScopeExit exitScope([&] {
					if (t_v8.ringActive && t_v8.ringTargetBuf && Ctx_VSSetConstantBuffers_Hook::func) {
						// Restore vanilla pvconstants on VS b2 so RendererShadowState stays 100% synced with D3D11.
						Ctx_VSSetConstantBuffers_Hook::func(ctx, 2u, 1u, &t_v8.ringTargetBuf);
					}
					if (t_v8.localCacheHits > 0u) {
						st.v8ShadowCacheHits.fetch_add(t_v8.localCacheHits, std::memory_order_relaxed);
					}
					t_v8.active = false;
					t_v8.shadowActive = false;
					t_v8.inCmdBuf = false;
					t_v8.cmdBufPendingInit = false;
					t_v8.cmdBufApBuffer = nullptr;
					t_v8.ringActive = false;
					t_v8.ringTargetBuf = nullptr;
					t_v8.ctx = nullptr;
				});

				func(a_this, a_records);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct DoZPrePass_V8_Hook
		{
			static void thunk(
				RE::BSGraphics::Renderer* a_this,
				RE::NiCamera* a_world,
				RE::NiCamera* a_firstPerson,
				float a_1,
				float a_2,
				float a_3,
				float a_4)
			{
				auto& st = GetState();
				auto* ctx = engine::GetImmediateContext();
				if (!st.enabled.load(std::memory_order_relaxed) || !ctx || t_v8.active) {
					func(a_this, a_world, a_firstPerson, a_1, a_2, a_3, a_4);
					return;
				}
				EnsureV8ContextHooksInstalled(ctx);
				if (!st.v8ContextHooked.load(std::memory_order_acquire) || ctx != st.v8HookedCtx) {
					func(a_this, a_world, a_firstPerson, a_1, a_2, a_3, a_4);
					return;
				}

				t_v8.ctx = ctx;
				t_v8.active = true;
				t_v8.shadowActive = true;
				t_v8.inCmdBuf = false;
				t_v8.inZPrePass = true;
				t_v8.psSmallTarget = nullptr;
				t_v8.psSmallValid = false;
				t_v8.psSmallMapped = false;
				t_v8.localCacheHits = 0u;
				t_v8.localPsCbSkips = 0u;
				t_v8.ResetShadowCache();

				const REX::TScopeExit exitScope([&] {
					if (t_v8.localCacheHits > 0u) {
						st.v8ShadowCacheHits.fetch_add(t_v8.localCacheHits, std::memory_order_relaxed);
					}
					if (t_v8.localPsCbSkips > 0u) {
						st.v8ZPrepassPsCbSkips.fetch_add(t_v8.localPsCbSkips, std::memory_order_relaxed);
					}
					t_v8.active = false;
					t_v8.shadowActive = false;
					t_v8.inZPrePass = false;
					t_v8.psSmallTarget = nullptr;
					t_v8.psSmallValid = false;
					t_v8.psSmallMapped = false;
					t_v8.ctx = nullptr;
				});

				func(a_this, a_world, a_firstPerson, a_1, a_2, a_3, a_4);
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
		if (const auto cullOwner = cs::util::ForeignOwner(kIdCullingGroupAdd.address())) {
			L->info("VanillaEnginePerfHooks: V-6 skipped because BSCullingGroup::Add is already owned by {} (safe coexistence).", *cullOwner);
		} else {
			(void)tryDetour(AccumulateShadowMap_Hook{}, kIdAccumulateShadowMap, "V-6 BSShadowLight::AccumulateShadowMap");
		}

		// V-10a: Yield cleanly when another engine-fix plugin (e.g. Addictol) already hooks BSPreCulledObjects,
		// and only install Get3DForID fast-reject when UpdateIDto3DMap tracking installed cleanly.
		const auto updateOwner = cs::util::ForeignOwner(kIdUpdateIDto3DMap.address());
		const auto getOwner = cs::util::ForeignOwner(kIdGet3DForID.address());
		if (updateOwner || getOwner) {
			L->info("VanillaEnginePerfHooks: V-10a skipped because BSPreCulledObjects is already owned by {} (safe coexistence).",
				updateOwner ? *updateOwner : *getOwner);
		} else if (tryDetour(UpdateIDto3DMap_Hook{}, kIdUpdateIDto3DMap, "V-10a BSPreCulledObjects::UpdateIDto3DMap")) {
			st.updateIdHooked.store(true, std::memory_order_release);
			(void)tryDetour(Get3DForID_Hook{}, kIdGet3DForID, "V-10a BSPreCulledObjects::Get3DForID");
		}

		// V-10b: Install all 3 DeferredDecals hooks atomically so collection and sort stay paired.
		if (tryDetour(DrawWorld_DeferredDecals_Hook{}, kIdDeferredDecals, "V-10b DrawWorld::DeferredDecals")) {
			const bool cOk = tryDetour(DecalVisibilityClosure_Hook{}, kIdDecalVisibilityClosure, "V-10b DecalVisibilityClosure");
			const bool rOk = tryDetour(RenderDeferredDecals_Hook{}, kIdRenderDeferredDecals, "V-10b DrawWorld::RenderDeferredDecals");
			if (cOk && rOk) {
				st.decalFastSortReady.store(true, std::memory_order_release);
			} else {
				L->warn("VanillaEnginePerfHooks: V-10b incomplete hook pair; fast decal sort inactive.");
			}
		}

		// V-8: ProcessCommandBuffer & DoZPrePass D3D11.1 ring CB + redundant-bind shadow cache.
		(void)tryDetour(ProcessCommandBuffer_Hook{}, RE::ID::BSGraphics::Renderer::ProcessCommandBuffer, "V-8 BSGraphics::Renderer::ProcessCommandBuffer");
		(void)tryDetour(DoZPrePass_V8_Hook{}, RE::ID::BSGraphics::Renderer::DoZPrePass, "V-8 BSGraphics::Renderer::DoZPrePass");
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
			.v10DecalFastSorts = st.v10DecalFastSorts.load(std::memory_order_relaxed),
			.v8ShadowCacheHits = st.v8ShadowCacheHits.load(std::memory_order_relaxed),
			.v8RingBatches = st.v8RingBatches.load(std::memory_order_relaxed),
			.v8RingDrawsPacked = st.v8RingDrawsPacked.load(std::memory_order_relaxed),
			.v8ZPrepassPsCbSkips = st.v8ZPrepassPsCbSkips.load(std::memory_order_relaxed)
		};
	}
}
