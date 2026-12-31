#include "Render/Scene/FrontEndSceneCuller.h"

#include "Log.h"
#include "Render/Engine.h"
#include "Render/FrameState.h"
#include "Render/HookRegistry.h"
#include "Render/Occlusion/OccluderClassify.h"
#include "Render/Occlusion/OccluderWalk.h"
#include "Render/Scene/SharedHiZ.h"
#include "Render/Scene/StaticSceneRegistry.h"

#include <RE/B/BSCullingProcess.h>
#include <RE/B/BSFadeNode.h>
#include <RE/B/BSGeometry.h>
#include <RE/B/BSLight.h>
#include <RE/B/BSLightingShaderProperty.h>
#include <RE/B/BSMultiBoundNode.h>
#include <RE/B/BSPreCulledObjects.h>
#include <RE/B/BSShadowFrustumLight.h>
#include <RE/B/BSTArray.h>
#include <RE/B/BSXFlags.h>
#include <RE/D/DrawWorld.h>
#include <RE/IDs.h>
#include <RE/IDs_VTABLE.h>
#include <RE/N/NiAVObject.h>
#include <RE/N/NiCamera.h>
#include <RE/N/NiLight.h>
#include <RE/N/NiNode.h>
#include <RE/S/ShadowSceneNode.h>
#include <RE/T/TESObjectREFR.h>
#include <REX/TScopeExit.h>

#include <DirectXMath.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <memory>
#include <mutex>
#include <vector>

namespace cs::engine
{
	namespace
	{
		auto* L = cs::log::Get("cs.render.scene.frontend");

		constexpr std::size_t kMaxTrackedSpotlights = 16u;
		constexpr std::size_t kMaxSubtreeDepth = 24u;
		constexpr std::size_t kSetAppCulledVtableSlot = 45u;  // NiAVObject::SetAppCulled (+0x168)

		// BSCullingGroup::ProcessNodeCuller(BSCuller& arNodeCuller, CullingJob::SubGroup* apSubGroup)
		// Byte-verified on OG 1.10.163 (f4_decomp 0x1CCDAC0, ID 558046) and AE 1.11.240 (0x17E15D0, ID 2275926):
		//   BSCuller:       pObject (+0x2060), pFlags (+0x3060, 5-byte stride: [0]=bVisible, [1]=bPartiallyVisible), uiSize (+0x3A68)
		//   BSCullingGroup: pCamera (+0x160), bCallFadeNodeOnVisible (+0x169)
		constexpr REL::VariantID kIdProcessNodeCuller{ 558046, 2275926 };

		constexpr std::uint32_t kMaxForwardedUncovered = 16u;

		struct PrunedRootMeta
		{
			RE::NiPoint3 bakedTranslate{};
			float bakedScale = 1.0f;
			std::uint32_t forwardStart = 0;
			std::uint8_t forwardCount = 0;  // 0 = 100% pruned; 1..4 = mixed subtree forwarding uncovered BSGeometry* leaves
			std::uint8_t flags = 0;         // bit 0: isFadeNode, bit 1: isGeometryLeaf
			mutable std::atomic<std::uint8_t> evicted{ 0 };
		};

		enum class RootRejectReason : std::uint8_t
		{
			kNone = 0,
			kNotCovered,
			kAlphaOrEffect,
			kRttiOrType,
			kBsxOrCtrl,
			kZeroGeom,
			kNonLighting
		};

		struct PrunedHashTable
		{
			// Phase P5-C (V-9): 8 KiB (65,536-bit) L1d-resident 2-bit Bloom pre-filter.
			// In Precombine-OFF Boston (~19.7k BSCullingGroup::Add calls/frame, 91% misses),
			// rejects ~99.6% of non-pruned probes in 1-2 L1d cache hits without touching the 512 KB keys array.
			static constexpr std::size_t kBloomWords = 1024u;
			static constexpr std::size_t kBloomBitMask = (kBloomWords * 64u) - 1u;
			std::array<std::uint64_t, kBloomWords> bloom{};

			// Split hot 8-byte keys array from cold metadata so probes stay L2-cache resident.
			std::unique_ptr<const RE::NiAVObject*[]> keys;
			std::unique_ptr<PrunedRootMeta[]> meta;
			std::size_t mask = 0;
			std::uint32_t count = 0;

			[[nodiscard]] static std::size_t HashPtr(const RE::NiAVObject* a_ptr) noexcept
			{
				const auto v = (reinterpret_cast<std::uintptr_t>(a_ptr) >> 4) * 0x9e3779b97f4a7c15ULL;
				return static_cast<std::size_t>(v ^ (v >> 32));
			}

			[[nodiscard]] const PrunedRootMeta* Find(const RE::NiAVObject* a_ptr) const noexcept
			{
				if (!a_ptr || !keys)
					return nullptr;
				const std::size_t h = HashPtr(a_ptr);
				const std::size_t b1 = h & kBloomBitMask;
				if ((bloom[b1 >> 6u] & (1ULL << (b1 & 63u))) == 0ULL)
					return nullptr;
				const std::size_t b2 = (h >> 16u) & kBloomBitMask;
				if ((bloom[b2 >> 6u] & (1ULL << (b2 & 63u))) == 0ULL)
					return nullptr;
				std::size_t idx = h & mask;
				const auto* kArr = keys.get();
				for (;;) {
					const auto* k = kArr[idx];
					if (k == a_ptr)
						return &meta[idx];
					if (!k)
						return nullptr;
					idx = (idx + 1u) & mask;
				}
			}
		};

		struct PrunedRootSnapshot
		{
			// Separate compact root table (512 KB, L2-resident for BypassPrevis/PreVis-OFF) from geom leaf table (PreVis-ON).
			PrunedHashTable roots;
			PrunedHashTable geoms;
			std::vector<RE::NiAVObject*> forwardedChildren;
			std::uint32_t rootCount = 0;
			std::uint32_t mixedRootCount = 0;
			std::uint32_t geomCount = 0;
			std::uint32_t scannedCount = 0;
			std::uint32_t rejNotCovered = 0;
			std::uint32_t rejAlphaOrEffect = 0;
			std::uint32_t rejRttiOrType = 0;
			std::uint32_t rejBsxOrCtrl = 0;
			std::uint32_t rejZeroGeom = 0;
			std::uint32_t rejNonLighting = 0;
		};

		struct SpotlightSphere
		{
			RE::NiPoint3 center{};
			float radius = 0.0f;
		};

		struct PhaseMetric
		{
			std::atomic<double> emaMs{ 0.0 };
			std::atomic<double> lastMs{ 0.0 };
			std::atomic<bool> hasSample{ false };

			void RecordMs(double a_ms) noexcept
			{
				lastMs.store(a_ms, std::memory_order_relaxed);
				if (!hasSample.exchange(true, std::memory_order_relaxed)) {
					emaMs.store(a_ms, std::memory_order_relaxed);
					return;
				}
				const double prev = emaMs.load(std::memory_order_relaxed);
				emaMs.store(prev * 0.90 + a_ms * 0.10, std::memory_order_relaxed);
			}
		};

		struct CullerState
		{
			std::atomic<bool> hooksInstalled{ false };
			std::atomic<bool> pruningEnabled{ false };
			std::atomic<FrontEndSceneCuller::RefUnhideCallback> refUnhideCallback{ nullptr };

			// Lock-free published snapshot (double-retired so concurrent cull thread reads stay safe).
			std::atomic<const PrunedRootSnapshot*> published{ nullptr };
			std::unique_ptr<PrunedRootSnapshot> currentSnapshot;
			std::unique_ptr<PrunedRootSnapshot> previousSnapshot;

			// QPC frequency & per-phase CPU timings.
			std::atomic<std::int64_t> qpcFreq{ 0 };
			std::atomic<std::int64_t> lastSwapEndQpc{ 0 };
			std::array<PhaseMetric, static_cast<std::size_t>(EngineCpuPhase::kCount)> phases{};

			// Per-frame & cumulative pruning telemetry.
			std::atomic<std::uint64_t> callsInBuild{ 0 };
			std::atomic<std::uint64_t> lastCallsInBuild{ 0 };
			std::atomic<std::uint64_t> prunedInBuild{ 0 };
			std::atomic<std::uint64_t> lastPrunedInBuild{ 0 };
			std::atomic<std::uint64_t> hizCulledInMainAccum{ 0 };
			std::atomic<std::uint64_t> lastHizCulledInMainAccum{ 0 };
			std::atomic<std::uint64_t> spotlightProtected{ 0 };
			std::atomic<std::uint64_t> lastSpotlightProtected{ 0 };
			std::atomic<std::uint64_t> fadeProtected{ 0 };
			std::atomic<std::uint64_t> lastFadeProtected{ 0 };
			std::atomic<std::uint64_t> runtimeDriftEvictions{ 0 };
			std::atomic<std::uint64_t> appCulledEvictions{ 0 };
			std::atomic<std::uint32_t> activeSpotlights{ 0 };

			// Phase G5-3c: Lock-free active MainAccum software Hi-Z occlusion state (safe across CullingJob workers).
			std::atomic<bool> hizActive{ false };
			std::atomic<const RE::NiCamera*> hizCamera{ nullptr };
			std::atomic<const cs::render::CpuHiZSnapshot*> hizSnapRaw{ nullptr };
			std::shared_ptr<const cs::render::CpuHiZSnapshot> hizSnapHeld;
			RE::NiPoint3 hizCurCamPos{};
			float hizCamMovePad = 0.0f;
			bool hasPrevMainCam = false;
			RE::NiPoint3 prevMainCamPos{};
			RE::NiMatrix3 prevMainCamRot{};
		};

		CullerState& GetState()
		{
			static auto* state = new CullerState;
			return *state;
		}

		[[nodiscard]] double QpcTicksToMs(std::int64_t a_ticks) noexcept
		{
			auto& st = GetState();
			auto freq = st.qpcFreq.load(std::memory_order_relaxed);
			if (freq <= 0) {
				LARGE_INTEGER f{};
				freq = (::QueryPerformanceFrequency(&f) && f.QuadPart > 0) ? f.QuadPart : 10'000'000LL;
				st.qpcFreq.store(freq, std::memory_order_relaxed);
			}
			return (static_cast<double>(a_ticks) * 1000.0) / static_cast<double>(freq);
		}

		// Thread-local state active ONLY during DrawWorld::BuildSceneLists on the main/render thread.
		struct BuildListPruneScope
		{
			bool active = false;
			bool previsActive = false;
			const PrunedRootSnapshot* snapshot = nullptr;
			std::array<SpotlightSphere, kMaxTrackedSpotlights> spotlights{};
			std::uint32_t spotlightCount = 0;
			std::uint64_t calls = 0;
			std::uint64_t pruned = 0;
			std::uint64_t spotProt = 0;
			std::uint64_t fadeProt = 0;
		};

		thread_local BuildListPruneScope t_prune{};

		[[nodiscard]] bool BsxHasDisqualifyingFlag(const RE::NiAVObject& a_node) noexcept
		{
			static const RE::BSFixedString bsxKey{ "BSX" };
			const auto* bsx = a_node.GetExtraData<RE::BSXFlags>(bsxKey);
			if (!bsx)
				return false;
			using F = RE::BSXFlags::Flag;
			return bsx->GetFlags().any(
				F::kRagdoll,
				F::kDynamic,
				F::kNeedsTransformUpdate,
				F::kMagicShaderParticles,
				F::kBreakable,
				F::kSearchedBreakable);
		}

		struct PendingLeaf
		{
			const RE::NiAVObject* obj = nullptr;
			RE::NiPoint3 translate{};
			float scale = 1.0f;
			std::uint32_t forwardStart = 0;
			std::uint8_t forwardCount = 0;
			std::uint8_t flags = 0;
		};

		// Recursively inspects a candidate subtree for:
		//   1) Full pruning (0 uncovered geometries, >= 1 covered geometry, 0 unsafe nodes/controllers/BSX);
		//   2) Mixed-subtree forwarding (1..4 safe uncovered BSGeometry* leaves + >= 1 covered geometry, 0 unsafe nodes):
		//      replaces BSCullingGroup::Add(fadeNode) with Add(uncoveredLeaf_i) so covered opaque walls never enter
		//      ProcessNodeCuller, CullingJob, DeferredPrePass, or 3x SunShadowAccum;
		//   3) Covered BSGeometry* leaf collection for PreVis-ON (BSPreCulledObjects::AddToCullingGroup).
		void AnalyzeSubtreeForPruning(
			RE::NiAVObject& a_node,
			std::uint32_t a_depth,
			std::vector<PendingLeaf>& a_coveredLeaves,
			std::vector<RE::NiAVObject*>& a_uncoveredGeoms,
			bool& a_unsafeStructure,
			RootRejectReason& a_firstReject) noexcept
		{
			const auto noteReject = [&](RootRejectReason a_reason) noexcept {
				if (a_firstReject == RootRejectReason::kNone)
					a_firstReject = a_reason;
			};

			if (a_depth > kMaxSubtreeDepth) {
				a_unsafeStructure = true;
				noteReject(RootRejectReason::kRttiOrType);
				return;
			}
			if (a_node.GetAppCulled())
				return;

			// Lights and nested multibound containers (rooms/portals) are never pruned or forwarded as a unit.
			if (a_node.IsLight() || (a_depth > 0u && a_node.IsMultiBoundNode())) {
				a_unsafeStructure = true;
				noteReject(RootRejectReason::kRttiOrType);
				return;
			}

			// Phase P5-B (C-6): When a rigid static root (a_depth == 0) contains a child subtree with controllers,
			// switches, particles, lines, or dynamic BSX (e.g. a static building with a spinning fan/sign/steam),
			// forward that child subtree intact to BSCullingGroup::Add instead of rejecting the entire static root!
			// BSCullingGroup::Add traverses the forwarded child and all its descendants natively while all GPU-covered
			// static wall siblings remain pruned.
			const auto hasChildUnsafeTraits = [&]() noexcept {
				if (a_node.controllers != nullptr ||
					a_node.IsSwitchNode() ||
					a_node.IsParticlesGeom() ||
					a_node.IsParticleSystem() ||
					a_node.IsLinesGeom()) {
					return true;
				}
				if (a_node.userData) {
					const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(a_node.userData);
					if (NeverOccludes(*ref) || BsxHasDisqualifyingFlag(a_node))
						return true;
				}
				return false;
			};

			if (hasChildUnsafeTraits()) {
				const bool isBsxOrCtrl = a_node.controllers != nullptr || a_node.userData != 0;
				noteReject(isBsxOrCtrl ? RootRejectReason::kBsxOrCtrl : RootRejectReason::kRttiOrType);
				if (a_depth > 0u && a_uncoveredGeoms.size() < kMaxForwardedUncovered) {
					a_uncoveredGeoms.push_back(&a_node);
					return;
				}
				a_unsafeStructure = true;
				return;
			}

			if (auto* geom = a_node.IsGeometry()) {
				if (geom->skinInstance != nullptr) {
					noteReject(RootRejectReason::kBsxOrCtrl);
					if (a_depth > 0u && a_uncoveredGeoms.size() < kMaxForwardedUncovered) {
						a_uncoveredGeoms.push_back(geom);
						return;
					}
					a_unsafeStructure = true;
					return;
				}
				const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(walk::ShaderOf(*geom));
				bool covered = false;
				if (!lighting) {
					noteReject(RootRejectReason::kNonLighting);
				} else if (lighting->alpha < 0.999f ||
						   GetLightingStencilRef(*lighting) != 0u ||
						   lighting->effectData != nullptr ||
						   lighting->controllers != nullptr ||
						   (lighting->lodFade > 0.001f && lighting->lodFade < 0.999f)) {
					noteReject(RootRejectReason::kAlphaOrEffect);
				} else {
					const bool wantsShadow = lighting->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kCastShadows);
					if (StaticSceneRegistry::IsGeometryFullyCovered(*geom, wantsShadow)) {
						covered = true;
					} else {
						noteReject(RootRejectReason::kNotCovered);
					}
				}

				if (covered) {
					a_coveredLeaves.push_back({ .obj = geom,
						.translate = geom->world.translate,
						.scale = geom->world.scale,
						.flags = 2u });
				} else {
					a_uncoveredGeoms.push_back(geom);
				}
				return;
			}

			const auto* node = a_node.IsNode();
			if (!node) {
				a_unsafeStructure = true;
				noteReject(RootRejectReason::kRttiOrType);
				return;
			}

			// Allow only plain NiNode / BSFadeNode / BSNiNode hierarchy at root; specialized child nodes
			// (BSOrderedNode/NiBillboardNode/BSValueNode/BSLeafAnimNode) under a rigid root are forwarded intact.
			if (const auto* rtti = a_node.GetRTTI(); rtti && rtti->name) {
				const std::string_view name{ rtti->name };
				if (name != "NiNode" && name != "BSFadeNode" && name != "BSNiNode" && name != "BSMultiBoundNode") {
					noteReject(RootRejectReason::kRttiOrType);
					if (a_depth > 0u && a_uncoveredGeoms.size() < kMaxForwardedUncovered) {
						a_uncoveredGeoms.push_back(&a_node);
						return;
					}
					a_unsafeStructure = true;
					return;
				}
			}

			for (const auto& child : node->children) {
				if (child) {
					AnalyzeSubtreeForPruning(*child, a_depth + 1u, a_coveredLeaves, a_uncoveredGeoms, a_unsafeStructure, a_firstReject);
					if (a_unsafeStructure)
						return;
				}
			}
		}

		// Collects active local frustum (spotlight) shadow spheres from ShadowSceneNode::shadowLights.
		// BSShadowParabolicLight ignores BSCullingGroup completely, while BSShadowFrustumLight can fall back to
		// apFullCuller when shadowCasters is empty — protecting any static bound overlapping a spotlight preserves 100%
		// accurate spotlight/Power-Armor-headlamp shadows at near-zero cost (0 lights in daytime Boston).
		std::uint32_t CollectActiveSpotlightSpheres(
			std::array<SpotlightSphere, kMaxTrackedSpotlights>& a_out) noexcept
		{
			const auto* scene = GetWorldShadowSceneNode();
			if (!scene || scene->shadowLights.empty())
				return 0u;

			static const auto frustumVtable =
				REL::Relocation<std::uintptr_t>{ RE::VTABLE::BSShadowFrustumLight[0] }.address();

			std::uint32_t count = 0u;
			for (const auto& lightPtr : scene->shadowLights) {
				const auto* light = lightPtr.get();
				if (!light)
					continue;
				const auto vtbl = *reinterpret_cast<const std::uintptr_t*>(light);
				const bool isFrustum = (vtbl == frustumVtable) || (light->GetShape() == RE::BSLight::Shape::kCone);
				if (!isFrustum)
					continue;
				const auto* niLight = light->light.get();
				if (!niLight || niLight->GetAppCulled())
					continue;
				const float r = (std::max)({ niLight->radius.x, niLight->radius.y, niLight->radius.z, niLight->worldBound.fRadius });
				if (!(r > 1.0f))
					continue;
				if (count < kMaxTrackedSpotlights) {
					a_out[count++] = { niLight->world.translate, r + 64.0f };
				}
			}
			return count;
		}

		[[nodiscard]] bool OverlapsAnySpotlight(
			const RE::NiBound& a_bound,
			const std::array<SpotlightSphere, kMaxTrackedSpotlights>& a_spots,
			std::uint32_t a_count) noexcept
		{
			for (std::uint32_t i = 0u; i < a_count; ++i) {
				const auto& s = a_spots[i];
				const float dx = a_bound.center.x - s.center.x;
				const float dy = a_bound.center.y - s.center.y;
				const float dz = a_bound.center.z - s.center.z;
				const float rSum = a_bound.fRadius + s.radius;
				if ((dx * dx + dy * dy + dz * dz) <= (rSum * rSum))
					return true;
			}
			return false;
		}

		void EvictSubtreeGpuGeometries(const RE::NiAVObject& a_node, std::uint32_t a_depth = 0u) noexcept
		{
			if (a_depth > kMaxSubtreeDepth)
				return;
			auto& mutableNode = const_cast<RE::NiAVObject&>(a_node);
			if (auto* geom = mutableNode.IsGeometry()) {
				StaticSceneRegistry::EvictGeometryImmediate(geom);
				return;
			}
			if (const auto* node = a_node.IsNode()) {
				for (const auto& child : node->children) {
					if (child)
						EvictSubtreeGpuGeometries(*child, a_depth + 1u);
				}
			}
		}

		// Hook 0a/0b/0c: G5-0b fine-grained DrawWorld_And_UI / Render_PreUI / Forward CPU phase timers.
		struct Main_DrawWorldAndUI_Hook
		{
			static void thunk(void* a_main, bool a_background)
			{
				if (!a_background) {
					const ScopedEngineCpuPhase timer{ EngineCpuPhase::kDrawWorldAndUI };
					func(a_main, a_background);
					return;
				}
				func(a_main, a_background);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct DrawWorld_RenderPreUI_Hook
		{
			static void thunk()
			{
				const ScopedEngineCpuPhase timer{ EngineCpuPhase::kRenderPreUI };
				func();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct DrawWorld_Forward_Hook
		{
			static void thunk()
			{
				const ScopedEngineCpuPhase timer{ EngineCpuPhase::kForward };
				func();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Conservative previous-frame software Hi-Z sphere occlusion test (Standard-Z: 0 = near, 1 = far).
		// Mirrors ClusterCullCS.hlsl IsSphereOccludedByHiZ with extra temporal motion & 1-tile guard band.
		[[nodiscard]] bool IsSphereOccludedByCpuHiZ(
			const cs::render::CpuHiZSnapshot& a_snap,
			const RE::NiBound& a_bound,
			const RE::NiPoint3& a_curCamPos,
			float a_camMovePad) noexcept
		{
			const float r = a_bound.fRadius;
			if (!(r > 0.0f) || r > 3072.0f)
				return false;

			const float rSafe = r * 1.15f + 24.0f + a_camMovePad;
			const float nearGuard = rSafe + 320.0f;
			const float nearGuardSq = nearGuard * nearGuard;

			// Never occlude anything close to either the current camera or the Hi-Z frame's camera.
			{
				const float dx = a_bound.center.x - a_curCamPos.x;
				const float dy = a_bound.center.y - a_curCamPos.y;
				const float dz = a_bound.center.z - a_curCamPos.z;
				if ((dx * dx + dy * dy + dz * dz) <= nearGuardSq)
					return false;
			}
			{
				const float dx = a_bound.center.x - a_snap.camOrigin.x;
				const float dy = a_bound.center.y - a_snap.camOrigin.y;
				const float dz = a_bound.center.z - a_snap.camOrigin.z;
				if ((dx * dx + dy * dy + dz * dz) <= nearGuardSq)
					return false;
			}

			const float rx = a_bound.center.x - a_snap.posAdjust.x;
			const float ry = a_bound.center.y - a_snap.posAdjust.y;
			const float rz = a_bound.center.z - a_snap.posAdjust.z;

			const float bx[2]{ rx - rSafe, rx + rSafe };
			const float by[2]{ ry - rSafe, ry + rSafe };
			const float bz[2]{ rz - rSafe, rz + rSafe };

			const DirectX::XMMATRIX vp = DirectX::XMLoadFloat4x4(&a_snap.viewProj);
			float uvMinX = 1.0f, uvMinY = 1.0f;
			float uvMaxX = 0.0f, uvMaxY = 0.0f;
			float minClipZ = 1.0f;

			for (std::uint32_t c = 0u; c < 8u; ++c) {
				const DirectX::XMVECTOR corner = DirectX::XMVectorSet(
					bx[c & 1u], by[(c >> 1u) & 1u], bz[(c >> 2u) & 1u], 1.0f);
				const DirectX::XMVECTOR clip = DirectX::XMVector4Transform(corner, vp);
				const float cw = DirectX::XMVectorGetW(clip);
				if (cw <= 1e-4f)
					return false;
				const float invW = 1.0f / cw;
				const float ndcX = DirectX::XMVectorGetX(clip) * invW;
				const float ndcY = DirectX::XMVectorGetY(clip) * invW;
				const float clipZ = DirectX::XMVectorGetZ(clip) * invW;
				const float u = ndcX * 0.5f + 0.5f;
				const float v = 0.5f - ndcY * 0.5f;
				if (u < uvMinX)
					uvMinX = u;
				if (v < uvMinY)
					uvMinY = v;
				if (u > uvMaxX)
					uvMaxX = u;
				if (v > uvMaxY)
					uvMaxY = v;
				if (clipZ < minClipZ)
					minClipZ = clipZ;
			}

			if (uvMaxX < 0.0f || uvMaxY < 0.0f || uvMinX > 1.0f || uvMinY > 1.0f || minClipZ <= 0.0f)
				return false;

			uvMinX = std::clamp(uvMinX, 0.0f, 1.0f);
			uvMinY = std::clamp(uvMinY, 0.0f, 1.0f);
			uvMaxX = std::clamp(uvMaxX, 0.0f, 1.0f);
			uvMaxY = std::clamp(uvMaxY, 0.0f, 1.0f);

			const int maxHalfX = (std::max)(static_cast<int>(std::ceil(a_snap.activeHalfW)) - 1, 0);
			const int maxHalfY = (std::max)(static_cast<int>(std::ceil(a_snap.activeHalfH)) - 1, 0);
			const int pMinX = std::clamp(static_cast<int>(std::floor(uvMinX * a_snap.activeHalfW)), 0, maxHalfX);
			const int pMinY = std::clamp(static_cast<int>(std::floor(uvMinY * a_snap.activeHalfH)), 0, maxHalfY);
			const int pMaxX = std::clamp(static_cast<int>(std::floor(uvMaxX * a_snap.activeHalfW)), 0, maxHalfX);
			const int pMaxY = std::clamp(static_cast<int>(std::floor(uvMaxY * a_snap.activeHalfH)), 0, maxHalfY);

			// Level 0 coordinates + 1-texel conservative guard band in all directions.
			const int w0 = static_cast<int>(a_snap.width);
			const int h0 = static_cast<int>(a_snap.height);
			int tMinX = std::clamp((pMinX >> a_snap.mipShift) - 1, 0, w0 - 1);
			int tMinY = std::clamp((pMinY >> a_snap.mipShift) - 1, 0, h0 - 1);
			int tMaxX = std::clamp((pMaxX >> a_snap.mipShift) + 1, 0, w0 - 1);
			int tMaxY = std::clamp((pMaxY >> a_snap.mipShift) + 1, 0, h0 - 1);

			const float* data = a_snap.level0.data();
			int stride = w0;
			if ((tMaxX - tMinX) > 3 || (tMaxY - tMinY) > 3) {
				tMinX >>= 1;
				tMinY >>= 1;
				tMaxX = (std::min)(tMaxX >> 1, static_cast<int>(a_snap.w1) - 1);
				tMaxY = (std::min)(tMaxY >> 1, static_cast<int>(a_snap.h1) - 1);
				data = a_snap.level1.data();
				stride = static_cast<int>(a_snap.w1);
				if ((tMaxX - tMinX) > 3 || (tMaxY - tMinY) > 3) {
					tMinX >>= 1;
					tMinY >>= 1;
					tMaxX = (std::min)(tMaxX >> 1, static_cast<int>(a_snap.w2) - 1);
					tMaxY = (std::min)(tMaxY >> 1, static_cast<int>(a_snap.h2) - 1);
					data = a_snap.level2.data();
					stride = static_cast<int>(a_snap.w2);
					if ((tMaxX - tMinX) > 3 || (tMaxY - tMinY) > 3)
						return false;
				}
			}

			float maxOccZ = 0.0f;
			for (int ty = tMinY; ty <= tMaxY; ++ty) {
				const float* row = data + static_cast<std::size_t>(ty) * stride;
				for (int tx = tMinX; tx <= tMaxX; ++tx) {
					if (row[tx] > maxOccZ)
						maxOccZ = row[tx];
				}
			}

			if (maxOccZ >= 0.99999f)
				return false;

			return minClipZ > (maxOccZ + 0.0005f);
		}

		// Hook 1: DrawWorld::MainAccum — measures full world culling & accumulation CPU time and brackets MainAccum Hi-Z scope.
		struct DrawWorld_MainAccum_Hook
		{
			static void thunk()
			{
				const ScopedEngineCpuPhase timer{ EngineCpuPhase::kMainAccum };
				auto& st = GetState();
				const REX::TScopeExit clearHiz{ [&] {
					st.hizActive.store(false, std::memory_order_release);
					st.hizCamera.store(nullptr, std::memory_order_release);
					st.hizSnapRaw.store(nullptr, std::memory_order_release);
				} };
				func();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Hook 1b: BSCullingGroup::ProcessNodeCuller — camera-only conservative previous-frame software Hi-Z occlusion
		// on frustum-visible objects inside MainAccum CullingJob workers.
		//   - Runs ONLY when st.hizActive && group->pCamera == mainWorldCamera && group->bCallFadeNodeOnVisible != 0.
		//   - 100% skips SunShadowAccum (re-runs ProcessVectorFrustum(false) later), spotlights, reflections, Workshop, and fast turns.
		struct BSCullingGroup_ProcessNodeCuller_Hook
		{
			static void thunk(void* a_group, void* a_nodeCuller, void* a_subGroup)
			{
				auto& st = GetState();
				if (st.hizActive.load(std::memory_order_acquire) && a_group && a_nodeCuller) {
					const auto* groupBytes = static_cast<const std::uint8_t*>(a_group);
					const auto* groupCam = *reinterpret_cast<const RE::NiCamera* const*>(groupBytes + 0x160);
					const bool callFadeOnVis = groupBytes[0x169] != 0u;
					if (callFadeOnVis && groupCam == st.hizCamera.load(std::memory_order_relaxed)) {
						if (const auto* snap = st.hizSnapRaw.load(std::memory_order_relaxed)) {
							auto* cullerBytes = static_cast<std::uint8_t*>(a_nodeCuller);
							const std::uint32_t count = (std::min)(*reinterpret_cast<const std::uint32_t*>(cullerBytes + 0x3A68),
								512u);
							auto* const* objects = reinterpret_cast<RE::NiAVObject* const*>(cullerBytes + 0x2060);
							auto* flagsBase = cullerBytes + 0x3060;
							const RE::NiPoint3 curCamPos = st.hizCurCamPos;
							const float camMovePad = st.hizCamMovePad;

							std::uint64_t culled = 0u;
							for (std::uint32_t i = 0u; i < count; ++i) {
								auto* f = flagsBase + static_cast<std::size_t>(i) * 5u;
								if ((f[0] | f[1]) == 0u)
									continue;
								auto* obj = objects[i];
								if (!obj)
									continue;
								if ((obj->IsFadeNode() == nullptr && obj->IsGeometry() == nullptr) ||
									obj->HasFlag(RE::NiAVObject::Flag::kAlwaysDraw) ||
									obj->IsLight() ||
									obj->IsParticleSystem() ||
									obj->IsParticlesGeom()) {
									continue;
								}
								if (IsSphereOccludedByCpuHiZ(*snap, obj->worldBound, curCamPos, camMovePad)) {
									f[0] = 0u;
									f[1] = 0u;
									++culled;
								}
							}
							if (culled > 0u) {
								st.hizCulledInMainAccum.fetch_add(culled, std::memory_order_relaxed);
							}
						}
					}
				}
				func(a_group, a_nodeCuller, a_subGroup);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Hook 2: DrawWorld::BuildSceneLists — measures single-threaded scene list building & arms G5-1 pruning.
		struct DrawWorld_BuildSceneLists_Hook
		{
			static void thunk(
				RE::BSCullingProcess* a_process,
				RE::BSCullingGroup& a_cullingGroup,
				RE::BSCullingGroup& a_nonShadowCullingGroup,
				RE::BSCullingGroup& a_umbraCullingGroup,
				RE::BSTArray<RE::BSCullingGroup, RE::BSTAlignedHeapArrayAllocator<0x10>::Allocator>& a_roomAndPortalGroups,
				bool a_excludeRoomsAndPortals)
			{
				const ScopedEngineCpuPhase timer{ EngineCpuPhase::kBuildSceneLists };
				auto& st = GetState();
				const auto* snap = st.pruningEnabled.load(std::memory_order_acquire) ?
				                       st.published.load(std::memory_order_acquire) :
				                       nullptr;

				// Automatically pause front-end pruning while Settlement Workshop is open so vanilla green/red
				// outline highlight shaders (BSLightingShaderProperty::effectData) and live drags work 100% natively.
				const bool workshopOpen = cs::render::IsAnyMenuOpen({ cs::render::TrackedMenu::kWorkshop });

				// Phase G5-3c: Arm MainAccum camera-only software Hi-Z occlusion if snapshot is temporally stable.
				if (st.pruningEnabled.load(std::memory_order_acquire) && !workshopOpen &&
					a_process && a_process->camera && !a_process->camera->viewFrustum.ortho) {
					const auto* cam = a_process->camera;
					const auto& curPos = cam->world.translate;
					const auto& curRot = cam->world.rotate;
					bool camStable = false;
					float camMove = 0.0f;
					if (st.hasPrevMainCam && !cs::render::GetFrameState().HasReset()) {
						const float dx = curPos.x - st.prevMainCamPos.x;
						const float dy = curPos.y - st.prevMainCamPos.y;
						const float dz = curPos.z - st.prevMainCamPos.z;
						camMove = std::sqrt(dx * dx + dy * dy + dz * dz);
						const auto colDot = [&](std::size_t c) noexcept {
							return curRot.entry[c].x * st.prevMainCamRot.entry[c].x +
							       curRot.entry[c].y * st.prevMainCamRot.entry[c].y +
							       curRot.entry[c].z * st.prevMainCamRot.entry[c].z;
						};
						const float minDot = (std::min)({ colDot(0), colDot(1), colDot(2) });
						camStable = (camMove < 192.0f) && (minDot >= 0.996f);
					}
					st.prevMainCamPos = curPos;
					st.prevMainCamRot = curRot;
					st.hasPrevMainCam = true;

					if (camStable) {
						auto hizSnap = cs::render::SharedHiZ::GetCpuHiZSnapshot();
						const std::uint32_t curFrame = GetFrameCount();
						// Phase O4-1: Allow up to 5-frame readback age (matches 4-slot async ring under DXGI Flip & DLSS-G;
						// still strictly guarded by snapMove < 256 & conservative sphere dilation camMovePad).
						if (hizSnap && hizSnap->valid &&
							curFrame >= hizSnap->frameCount && (curFrame - hizSnap->frameCount) <= 5u) {
							const float sdx = curPos.x - hizSnap->camOrigin.x;
							const float sdy = curPos.y - hizSnap->camOrigin.y;
							const float sdz = curPos.z - hizSnap->camOrigin.z;
							const float snapMove = std::sqrt(sdx * sdx + sdy * sdy + sdz * sdz);
							if (snapMove < 256.0f) {
								st.hizSnapHeld = std::move(hizSnap);
								st.hizCurCamPos = curPos;
								st.hizCamMovePad = (std::max)(camMove, snapMove);
								st.hizCamera.store(cam, std::memory_order_relaxed);
								st.hizSnapRaw.store(st.hizSnapHeld.get(), std::memory_order_relaxed);
								st.hizActive.store(true, std::memory_order_release);
							}
						}
					}
				} else {
					st.hasPrevMainCam = false;
				}

				const bool active = snap != nullptr &&
				                    (snap->rootCount > 0u || snap->geomCount > 0u) &&
				                    StaticSceneRegistry::IsSuppressGBufferEnabled() &&
				                    StaticSceneRegistry::IsSuppressSunShadowsEnabled() &&
				                    StaticSceneRegistry::IsSuppressZPrepassEnabled() &&
				                    !workshopOpen;

				if (!active) {
					func(a_process, a_cullingGroup, a_nonShadowCullingGroup, a_umbraCullingGroup, a_roomAndPortalGroups, a_excludeRoomsAndPortals);
					return;
				}

				t_prune.active = true;
				t_prune.previsActive = RE::BSPreCulledObjects::QEnabled();
				t_prune.snapshot = snap;
				t_prune.spotlightCount = CollectActiveSpotlightSpheres(t_prune.spotlights);
				t_prune.calls = 0u;
				t_prune.pruned = 0u;
				t_prune.spotProt = 0u;
				t_prune.fadeProt = 0u;

				func(a_process, a_cullingGroup, a_nonShadowCullingGroup, a_umbraCullingGroup, a_roomAndPortalGroups, a_excludeRoomsAndPortals);

				t_prune.active = false;
				t_prune.previsActive = false;
				t_prune.snapshot = nullptr;
				st.activeSpotlights.store(t_prune.spotlightCount, std::memory_order_relaxed);
				st.callsInBuild.fetch_add(t_prune.calls, std::memory_order_relaxed);
				st.prunedInBuild.fetch_add(t_prune.pruned, std::memory_order_relaxed);
				st.spotlightProtected.fetch_add(t_prune.spotProt, std::memory_order_relaxed);
				st.fadeProtected.fetch_add(t_prune.fadeProt, std::memory_order_relaxed);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Hook 3: BSCullingGroup::Add — O(1) L2-cache-hot front-end skip & mixed-subtree forwarding.
		struct BSCullingGroup_Add_Hook
		{
			static void thunk(
				RE::BSCullingGroup* a_this,
				RE::NiAVObject* a_object,
				const RE::NiBound& a_bound,
				std::uint32_t a_flags)
			{
				if (t_prune.active && a_object) {
					++t_prune.calls;
					const auto* snap = t_prune.snapshot;
					// Probe compact 512 KB root table first; only probe geom leaf table when PreVis is active.
					const PrunedRootMeta* entry = snap->roots.Find(a_object);
					if (!entry && t_prune.previsActive) {
						entry = snap->geoms.Find(a_object);
					}
					if (entry && entry->evicted.load(std::memory_order_relaxed) == 0u) {
						const bool drifted =
							std::fabs(a_object->world.translate.x - entry->bakedTranslate.x) > 1e-2f ||
							std::fabs(a_object->world.translate.y - entry->bakedTranslate.y) > 1e-2f ||
							std::fabs(a_object->world.translate.z - entry->bakedTranslate.z) > 1e-2f ||
							std::fabs(a_object->world.scale - entry->bakedScale) > 1e-3f;
						if (drifted) {
							if (entry->evicted.exchange(1u, std::memory_order_acq_rel) == 0u) {
								GetState().runtimeDriftEvictions.fetch_add(1u, std::memory_order_relaxed);
								EvictSubtreeGpuGeometries(*a_object);
							}
						} else {
							const bool isFadeNode = (entry->flags & 1u) != 0u;
							const float curFade = isFadeNode ? static_cast<const RE::BSFadeNode*>(a_object)->currentFade : 1.0f;
							// Full prune: allow fade=0 (already invisible) and fade=1 (fully visible), protect only mid-fade (0, 1).
							// Mixed forward: require curFade >= 0.999 so faded-out buildings don't draw uncovered windows.
							const bool fadeUnsafe = isFadeNode &&
							                        (entry->forwardCount > 0u ?
															(curFade < 0.999f) :
															(curFade > 0.001f && curFade < 0.999f));
							if (fadeUnsafe) {
								++t_prune.fadeProt;
							} else if (t_prune.spotlightCount > 0u &&
									   OverlapsAnySpotlight(a_bound, t_prune.spotlights, t_prune.spotlightCount)) {
								++t_prune.spotProt;
							} else if (entry->forwardCount == 0u) {
								++t_prune.pruned;
								return;
							} else {
								// Mixed static building: forward ONLY the 1..4 uncovered BSGeometry* children (e.g. glass/decal)
								// directly into BSCullingGroup, bypassing all GPU-covered walls & ProcessNodeCuller!
								++t_prune.pruned;
								const auto* fwd = snap->forwardedChildren.data() + entry->forwardStart;
								for (std::uint8_t i = 0u; i < entry->forwardCount; ++i) {
									if (auto* child = fwd[i]; child && !child->GetAppCulled()) {
										func(a_this, child, child->worldBound, a_flags);
									}
								}
								return;
							}
						}
					}
				}
				func(a_this, a_object, a_bound, a_flags);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Hook 4: BSFadeNode::SetAppCulled (vtable slot 45) — guarantees instant same-frame GPU eviction
		// when scripts/quests/EnableParents call Disable()/Enable() on a pruned static reference.
		struct BSFadeNode_SetAppCulled_Hook
		{
			static void thunk(RE::NiAVObject* a_this, bool a_appCulled)
			{
				const bool wasCulled = a_this ? a_this->GetAppCulled() : false;
				func(a_this, a_appCulled);
				if (!a_this || wasCulled == a_appCulled)
					return;

				if (a_appCulled) {
					FrontEndSceneCuller::EvictNodeImmediate(a_this, /*a_evictGpuSlots=*/true);
				} else if (a_this->userData) {
					if (const auto cb = GetState().refUnhideCallback.load(std::memory_order_acquire)) {
						cb(reinterpret_cast<const RE::TESObjectREFR*>(a_this->userData));
					}
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	bool FrontEndSceneCuller::InstallHooks()
	{
		static std::once_flag once;
		std::call_once(once, [] {
			auto& st = GetState();
			bool drawWorldUiOk = false;
			bool renderPreUiOk = false;
			bool forwardOk = false;
			bool mainAccumOk = false;
			bool buildListsOk = false;
			bool cullAddOk = false;
			bool cullProcessOk = false;
			bool setCulledOk = false;

			drawWorldUiOk = EnsureDetourInstalled<Main_DrawWorldAndUI_Hook>(
				drawWorldUiOk, RE::ID::Main::DrawWorld_And_UI, "Main::DrawWorld_And_UI");
			renderPreUiOk = EnsureDetourInstalled<DrawWorld_RenderPreUI_Hook>(
				renderPreUiOk, RE::ID::DrawWorld::Render_PreUI, "DrawWorld::Render_PreUI");
			forwardOk = EnsureDetourInstalled<DrawWorld_Forward_Hook>(
				forwardOk, RE::ID::DrawWorld::Forward, "DrawWorld::Forward");
			mainAccumOk = EnsureDetourInstalled<DrawWorld_MainAccum_Hook>(
				mainAccumOk, RE::ID::DrawWorld::MainAccum, "DrawWorld::MainAccum");
			buildListsOk = EnsureDetourInstalled<DrawWorld_BuildSceneLists_Hook>(
				buildListsOk, RE::ID::DrawWorld::BuildSceneLists, "DrawWorld::BuildSceneLists");
			cullAddOk = EnsureDetourInstalled<BSCullingGroup_Add_Hook>(
				cullAddOk, RE::ID::BSCullingGroup::Add, "BSCullingGroup::Add");
			cullProcessOk = EnsureDetourInstalled<BSCullingGroup_ProcessNodeCuller_Hook>(
				cullProcessOk, kIdProcessNodeCuller, "BSCullingGroup::ProcessNodeCuller");

			try {
				stl::write_vfunc<kSetAppCulledVtableSlot, BSFadeNode_SetAppCulled_Hook>(RE::VTABLE::BSFadeNode[0]);
				setCulledOk = BSFadeNode_SetAppCulled_Hook::func.address() != 0;
			} catch (const std::exception& e) {
				L->warn("BSFadeNode::SetAppCulled vfunc install failed: {}", e.what());
			}

			const bool allOk = mainAccumOk && buildListsOk && cullAddOk && setCulledOk;
			st.hooksInstalled.store(allOk, std::memory_order_release);
			L->info("FrontEndSceneCuller hooks installed (DrawWorldUI={}, RenderPreUI={}, Forward={}, MainAccum={}, BuildSceneLists={}, BSCullingGroup::Add={}, ProcessNodeCuller={}, BSFadeNode::SetAppCulled={})",
				drawWorldUiOk, renderPreUiOk, forwardOk, mainAccumOk, buildListsOk, cullAddOk, cullProcessOk, setCulledOk);
		});
		return GetState().hooksInstalled.load(std::memory_order_acquire);
	}

	void FrontEndSceneCuller::SetPruningEnabled(bool a_enabled) noexcept
	{
		GetState().pruningEnabled.store(a_enabled, std::memory_order_release);
	}

	bool FrontEndSceneCuller::IsPruningEnabled() noexcept
	{
		return GetState().pruningEnabled.load(std::memory_order_acquire);
	}

	void FrontEndSceneCuller::SetRefUnhideCallback(RefUnhideCallback a_callback) noexcept
	{
		GetState().refUnhideCallback.store(a_callback, std::memory_order_release);
	}

	void FrontEndSceneCuller::RebuildPrunedRoots(const std::unordered_map<const RE::NiAVObject*, RE::TESFormID>& a_cellRoots)
	{
		auto& st = GetState();
		if (a_cellRoots.empty()) {
			ClearPrunedRoots();
			return;
		}

		std::vector<PendingLeaf> acceptedRoots;
		acceptedRoots.reserve(32768u);
		std::vector<PendingLeaf> acceptedGeoms;
		acceptedGeoms.reserve(65536u);
		std::vector<RE::NiAVObject*> forwardedPool;
		forwardedPool.reserve(16384u);

		std::vector<PendingLeaf> tempLeaves;
		tempLeaves.reserve(32u);
		std::vector<RE::NiAVObject*> tempUncovered;
		tempUncovered.reserve(16u);

		std::uint32_t scanned = 0u;
		std::uint32_t mixedRoots = 0u;
		std::uint32_t rejNotCovered = 0u;
		std::uint32_t rejAlphaOrEffect = 0u;
		std::uint32_t rejRttiOrType = 0u;
		std::uint32_t rejBsxOrCtrl = 0u;
		std::uint32_t rejZeroGeom = 0u;
		std::uint32_t rejNonLighting = 0u;

		const auto evaluateCandidate = [&](RE::NiAVObject* a_candidate) {
			if (!a_candidate || a_candidate->GetAppCulled())
				return;
			++scanned;
			tempLeaves.clear();
			tempUncovered.clear();
			bool unsafeStructure = false;
			RootRejectReason reject = RootRejectReason::kNone;
			AnalyzeSubtreeForPruning(*a_candidate, 0u, tempLeaves, tempUncovered, unsafeStructure, reject);

			if (!unsafeStructure && !tempLeaves.empty()) {
				// Register all covered BSGeometry* leaves into geomTable for PreVis-ON O(1) leaf pruning.
				for (const auto& leaf : tempLeaves) {
					acceptedGeoms.push_back(leaf);
				}

				const std::uint8_t rootFlags = (a_candidate->IsFadeNode() != nullptr ? 1u : 0u) |
				                               (a_candidate->IsGeometry() != nullptr ? 2u : 0u);
				if (tempUncovered.empty()) {
					// 100% GPU-covered root: full front-end prune.
					acceptedRoots.push_back({ .obj = a_candidate,
						.translate = a_candidate->world.translate,
						.scale = a_candidate->world.scale,
						.forwardStart = 0u,
						.forwardCount = 0u,
						.flags = rootFlags });
					return;
				}
				if (tempUncovered.size() <= kMaxForwardedUncovered && a_candidate->IsNode() != nullptr) {
					// Mixed static building (e.g. opaque walls + 1..4 glass/decal leaves): forward ONLY uncovered leaves!
					const auto startIdx = static_cast<std::uint32_t>(forwardedPool.size());
					for (auto* ug : tempUncovered)
						forwardedPool.push_back(ug);
					acceptedRoots.push_back({ .obj = a_candidate,
						.translate = a_candidate->world.translate,
						.scale = a_candidate->world.scale,
						.forwardStart = startIdx,
						.forwardCount = static_cast<std::uint8_t>(tempUncovered.size()),
						.flags = rootFlags });
					++mixedRoots;
					return;
				}
			}

			if (!unsafeStructure && tempLeaves.empty() && tempUncovered.empty() && a_candidate->IsNode() != nullptr) {
				// Provably empty rigid static container (0 geometries, 0 lights, 0 particles, 0 controllers, 0 BSX): safe to skip.
				const std::uint8_t rootFlags = (a_candidate->IsFadeNode() != nullptr ? 1u : 0u);
				acceptedRoots.push_back({ .obj = a_candidate,
					.translate = a_candidate->world.translate,
					.scale = a_candidate->world.scale,
					.forwardStart = 0u,
					.forwardCount = 0u,
					.flags = rootFlags });
				return;
			}

			if (tempLeaves.empty() && tempUncovered.empty() && reject == RootRejectReason::kNone)
				reject = RootRejectReason::kZeroGeom;
			switch (reject) {
			case RootRejectReason::kNotCovered:
				++rejNotCovered;
				break;
			case RootRejectReason::kAlphaOrEffect:
				++rejAlphaOrEffect;
				break;
			case RootRejectReason::kRttiOrType:
				++rejRttiOrType;
				break;
			case RootRejectReason::kBsxOrCtrl:
				++rejBsxOrCtrl;
				break;
			case RootRejectReason::kNonLighting:
				++rejNonLighting;
				break;
			default:
				++rejZeroGeom;
				break;
			}
		};

		// Mirrors DrawWorld::BuildSceneLists (0x284df50) exact cell-root traversal (exterior j=2/3/9 & interior j=2/3/7/9).
		for (const auto& [rootObj, cellFormId] : a_cellRoots) {
			(void)cellFormId;
			if (!rootObj || rootObj->GetAppCulled())
				continue;
			const auto* cellNode = rootObj->IsNode();
			if (!cellNode)
				continue;
			const auto childCount = cellNode->children.size();
			for (std::uint16_t j = 0u; j < childCount; ++j) {
				if (j == 0u || j == 1u || j == 4u)
					continue;
				auto* subObj = cellNode->children[j].get();
				if (!subObj || subObj->GetAppCulled())
					continue;
				auto* subNode = subObj->IsNode();
				if (!subNode) {
					evaluateCandidate(subObj);
					continue;
				}
				if (j != 2u && j != 3u && j != 7u && j != 9u)
					continue;
				for (const auto& entryPtr : subNode->children) {
					auto* obj = entryPtr.get();
					if (!obj || obj->GetAppCulled())
						continue;
					if (auto* mb = obj->IsMultiBoundNode()) {
						// Exterior BSMultiBoundNode (j==3) or interior BSMultiBoundRoom (j==7):
						// BuildSceneLists iterates direct children of the multibound/room container.
						for (const auto& leafPtr : mb->children) {
							evaluateCandidate(leafPtr.get());
						}
					} else {
						evaluateCandidate(obj);
					}
				}
			}
		}

		if (acceptedRoots.empty() && acceptedGeoms.empty()) {
			st.published.store(nullptr, std::memory_order_release);
			st.previousSnapshot = std::move(st.currentSnapshot);
			return;
		}

		const auto populateTable = [](PrunedHashTable& a_dst, const std::vector<PendingLeaf>& a_items) {
			if (a_items.empty())
				return;
			const std::size_t capacity = std::max<std::size_t>(1024u, std::bit_ceil(a_items.size() * 2u));
			a_dst.bloom.fill(0ULL);
			a_dst.keys = std::make_unique<const RE::NiAVObject*[]>(capacity);
			a_dst.meta = std::make_unique<PrunedRootMeta[]>(capacity);
			a_dst.mask = capacity - 1u;
			for (const auto& item : a_items) {
				const std::size_t h = PrunedHashTable::HashPtr(item.obj);
				std::size_t idx = h & a_dst.mask;
				bool dup = false;
				while (a_dst.keys[idx]) {
					if (a_dst.keys[idx] == item.obj) {
						dup = true;
						break;
					}
					idx = (idx + 1u) & a_dst.mask;
				}
				if (dup)
					continue;
				const std::size_t b1 = h & PrunedHashTable::kBloomBitMask;
				const std::size_t b2 = (h >> 16u) & PrunedHashTable::kBloomBitMask;
				a_dst.bloom[b1 >> 6u] |= (1ULL << (b1 & 63u));
				a_dst.bloom[b2 >> 6u] |= (1ULL << (b2 & 63u));
				a_dst.keys[idx] = item.obj;
				auto& m = a_dst.meta[idx];
				m.bakedTranslate = item.translate;
				m.bakedScale = item.scale;
				m.forwardStart = item.forwardStart;
				m.forwardCount = item.forwardCount;
				m.flags = item.flags;
				m.evicted.store(0u, std::memory_order_relaxed);
				++a_dst.count;
			}
		};

		auto next = std::make_unique<PrunedRootSnapshot>();
		populateTable(next->roots, acceptedRoots);
		populateTable(next->geoms, acceptedGeoms);
		next->forwardedChildren = std::move(forwardedPool);
		next->rootCount = next->roots.count;
		next->mixedRootCount = mixedRoots;
		next->geomCount = next->geoms.count;
		next->scannedCount = scanned;
		next->rejNotCovered = rejNotCovered;
		next->rejAlphaOrEffect = rejAlphaOrEffect;
		next->rejRttiOrType = rejRttiOrType;
		next->rejBsxOrCtrl = rejBsxOrCtrl;
		next->rejZeroGeom = rejZeroGeom;
		next->rejNonLighting = rejNonLighting;

		st.published.store(next.get(), std::memory_order_release);
		st.previousSnapshot = std::move(st.currentSnapshot);
		st.currentSnapshot = std::move(next);
	}

	void FrontEndSceneCuller::ClearPrunedRoots() noexcept
	{
		auto& st = GetState();
		st.published.store(nullptr, std::memory_order_release);
		st.previousSnapshot = std::move(st.currentSnapshot);
	}

	namespace
	{
		void MarkSubtreeEvicted(const PrunedRootSnapshot& a_snap, const RE::NiAVObject& a_node, bool a_evictGpuSlots, std::uint32_t a_depth, bool& a_anyEvicted) noexcept
		{
			if (a_depth > kMaxSubtreeDepth)
				return;
			if (const auto* entry = a_snap.roots.Find(&a_node)) {
				if (entry->evicted.exchange(1u, std::memory_order_acq_rel) == 0u) {
					a_anyEvicted = true;
				}
			}
			if (const auto* gEntry = a_snap.geoms.Find(&a_node)) {
				if (gEntry->evicted.exchange(1u, std::memory_order_acq_rel) == 0u) {
					a_anyEvicted = true;
				}
			}
			if (const auto* node = a_node.IsNode()) {
				for (const auto& child : node->children) {
					if (child)
						MarkSubtreeEvicted(a_snap, *child, a_evictGpuSlots, a_depth + 1u, a_anyEvicted);
				}
			}
		}
	}

	void FrontEndSceneCuller::EvictNodeImmediate(const RE::NiAVObject* a_node, bool a_evictGpuSlots) noexcept
	{
		if (!a_node)
			return;
		auto& st = GetState();
		if (const auto* snap = st.published.load(std::memory_order_acquire)) {
			bool anyEvicted = false;
			MarkSubtreeEvicted(*snap, *a_node, a_evictGpuSlots, 0u, anyEvicted);
			if (anyEvicted && a_evictGpuSlots) {
				st.appCulledEvictions.fetch_add(1u, std::memory_order_relaxed);
				EvictSubtreeGpuGeometries(*a_node);
			}
		}
	}

	void FrontEndSceneCuller::EvictRefImmediate(const RE::TESObjectREFR* a_ref) noexcept
	{
		if (!a_ref)
			return;
		if (const auto* root3d = a_ref->Get3D()) {
			EvictNodeImmediate(root3d, /*a_evictGpuSlots=*/false);
		}
	}

	std::int64_t FrontEndSceneCuller::QpcNow() noexcept
	{
		LARGE_INTEGER now{};
		::QueryPerformanceCounter(&now);
		return now.QuadPart;
	}

	void FrontEndSceneCuller::RecordPhaseTicks(EngineCpuPhase a_phase, std::int64_t a_elapsedTicks) noexcept
	{
		if (a_elapsedTicks <= 0)
			return;
		const auto idx = static_cast<std::size_t>(a_phase);
		if (idx >= static_cast<std::size_t>(EngineCpuPhase::kCount))
			return;
		GetState().phases[idx].RecordMs(QpcTicksToMs(a_elapsedTicks));
	}

	void FrontEndSceneCuller::MarkFrameBoundarySwap(std::int64_t a_swapElapsedTicks) noexcept
	{
		auto& st = GetState();
		const auto now = QpcNow();
		const auto prev = st.lastSwapEndQpc.exchange(now, std::memory_order_relaxed);
		if (prev > 0 && now > prev) {
			const double wallMs = QpcTicksToMs(now - prev);
			if (wallMs > 0.05 && wallMs < 500.0) {
				st.phases[static_cast<std::size_t>(EngineCpuPhase::kFrameWall)].RecordMs(wallMs);
			}
		}
		if (a_swapElapsedTicks > 0) {
			st.phases[static_cast<std::size_t>(EngineCpuPhase::kSwap)].RecordMs(QpcTicksToMs(a_swapElapsedTicks));
		}
	}

	void FrontEndSceneCuller::ResetFrameCounters() noexcept
	{
		auto& st = GetState();
		st.lastCallsInBuild.store(st.callsInBuild.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
		st.lastPrunedInBuild.store(st.prunedInBuild.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
		st.lastHizCulledInMainAccum.store(st.hizCulledInMainAccum.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
		st.lastSpotlightProtected.store(st.spotlightProtected.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
		st.lastFadeProtected.store(st.fadeProtected.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
	}

	EngineCpuTimings FrontEndSceneCuller::GetCpuTimings() noexcept
	{
		const auto& p = GetState().phases;
		const auto ema = [&](EngineCpuPhase a_phase) noexcept {
			return p[static_cast<std::size_t>(a_phase)].emaMs.load(std::memory_order_relaxed);
		};
		EngineCpuTimings out{};
		out.frameWallMs = ema(EngineCpuPhase::kFrameWall);
		out.swapMs = ema(EngineCpuPhase::kSwap);
		out.drawWorldAndUiMs = ema(EngineCpuPhase::kDrawWorldAndUI);
		out.renderPreUiMs = ema(EngineCpuPhase::kRenderPreUI);
		out.mainAccumMs = ema(EngineCpuPhase::kMainAccum);
		out.buildSceneListsMs = ema(EngineCpuPhase::kBuildSceneLists);
		out.deferredPrePassMs = ema(EngineCpuPhase::kDeferredPrePass);
		out.doZPrePassMs = ema(EngineCpuPhase::kDoZPrePass);
		out.deferredLightsMs = ema(EngineCpuPhase::kDeferredLights);
		out.sunShadowAccumMs = ema(EngineCpuPhase::kSunShadowAccum);
		out.sunShadowRenderMs = ema(EngineCpuPhase::kSunShadowRender);
		out.deferredCompositeMs = ema(EngineCpuPhase::kDeferredComposite);
		out.forwardMs = ema(EngineCpuPhase::kForward);
		out.renderUiMs = ema(EngineCpuPhase::kRenderUI);
		out.presentMs = ema(EngineCpuPhase::kPresent);
		const double preRenderSub = out.drawWorldAndUiMs + out.presentMs;
		out.preRenderMs = (out.swapMs > preRenderSub) ? (out.swapMs - preRenderSub) : 0.0;
		out.waitAndMenusMs = (out.drawWorldAndUiMs > out.renderPreUiMs) ? (out.drawWorldAndUiMs - out.renderPreUiMs) : 0.0;
		const double preUiAccounted =
			out.mainAccumMs + out.deferredPrePassMs + out.deferredLightsMs +
			out.deferredCompositeMs + out.forwardMs;
		out.preUiOtherMs = (out.renderPreUiMs > preUiAccounted) ? (out.renderPreUiMs - preUiAccounted) : 0.0;
		out.otherCpuMs = (out.frameWallMs > out.swapMs) ? (out.frameWallMs - out.swapMs) : 0.0;
		return out;
	}

	FrontEndCullStats FrontEndSceneCuller::GetStats() noexcept
	{
		const auto& st = GetState();
		const auto* snap = st.published.load(std::memory_order_acquire);
		return {
			.hooksInstalled = st.hooksInstalled.load(std::memory_order_acquire),
			.pruningEnabled = st.pruningEnabled.load(std::memory_order_acquire),
			.prunableRoots = snap ? snap->rootCount : 0u,
			.prunableGeometries = snap ? snap->geomCount : 0u,
			.candidateRootsScanned = snap ? snap->scannedCount : 0u,
			.rejNotCovered = snap ? snap->rejNotCovered : 0u,
			.rejAlphaOrEffect = snap ? snap->rejAlphaOrEffect : 0u,
			.rejRttiOrType = snap ? snap->rejRttiOrType : 0u,
			.rejBsxOrCtrl = snap ? snap->rejBsxOrCtrl : 0u,
			.rejZeroGeom = snap ? snap->rejZeroGeom : 0u,
			.rejNonLighting = snap ? snap->rejNonLighting : 0u,
			.callsInBuildSceneLists = (std::max)(st.callsInBuild.load(std::memory_order_relaxed), st.lastCallsInBuild.load(std::memory_order_relaxed)),
			.prunedInBuildSceneLists = (std::max)(st.prunedInBuild.load(std::memory_order_relaxed), st.lastPrunedInBuild.load(std::memory_order_relaxed)),
			.hizCulledInMainAccum = (std::max)(st.hizCulledInMainAccum.load(std::memory_order_relaxed), st.lastHizCulledInMainAccum.load(std::memory_order_relaxed)),
			.spotlightProtected = (std::max)(st.spotlightProtected.load(std::memory_order_relaxed), st.lastSpotlightProtected.load(std::memory_order_relaxed)),
			.fadeProtected = (std::max)(st.fadeProtected.load(std::memory_order_relaxed), st.lastFadeProtected.load(std::memory_order_relaxed)),
			.runtimeDriftEvictions = st.runtimeDriftEvictions.load(std::memory_order_relaxed),
			.appCulledEvictions = st.appCulledEvictions.load(std::memory_order_relaxed),
			.activeSpotlights = st.activeSpotlights.load(std::memory_order_relaxed)
		};
	}
}
