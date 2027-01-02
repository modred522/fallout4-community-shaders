#include "Render/Occlusion/OccluderScene.h"

#include "Log.h"
#include "Render/FrameProfiler.h"
#include "Render/Occlusion/OccluderBatch.h"
#include "Render/Occlusion/OccluderClassify.h"
#include "Render/Occlusion/OccluderPasses.h"
#include "Render/Occlusion/OccluderRecordTable.h"
#include "Render/Occlusion/OccluderWalk.h"
#include "Render/Scene/FrontEndSceneCuller.h"
#include "Render/Scene/StaticSceneRegistry.h"

#include <RE/B/BSLightingShaderMaterialBase.h>
#include <RE/B/BSLightingShaderMaterialGlowmap.h>
#include <RE/B/BSMergeInstancedTriShape.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace cs::engine
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.skylighting.scene");

		constexpr std::size_t kQueueLimit = 1u << 20;
		constexpr std::size_t kMismatchLog = 8;
		constexpr std::uint32_t kNoSlot = ~0u;
		constexpr std::uint32_t kUnlisted = ~0u;

		struct OccluderSceneStats
		{
			// Queue overflows, each answered by a rebuild.
			std::atomic<std::uint64_t> overflows{ 0 };
			// As of the last sync.
			std::atomic<std::uint32_t> leaves{ 0 };
			std::atomic<std::uint32_t> records{ 0 };
			std::atomic<std::uint32_t> giExtraRecords{ 0 };
			std::atomic<std::uint32_t> coreAlphaGroups{ 0 };
			std::atomic<std::uint32_t> giExtraAlphaGroups{ 0 };
			std::atomic<std::uint32_t> fallback{ 0 };
			std::atomic<std::uint32_t> engineOnly{ 0 };
			std::atomic<std::uint32_t> pending{ 0 };
			std::atomic<std::uint32_t> refs{ 0 };
			std::atomic<std::uint32_t> cells{ 0 };
			// Releases the engine garbage could not take yet; retried each sync.
			std::atomic<std::uint32_t> releaseRetries{ 0 };
			// Last set check; see CheckOccluderScene.
			std::atomic<std::uint32_t> setExtra{ 0 };
			std::atomic<std::uint32_t> setMissing{ 0 };
			std::atomic<std::uint32_t> setExtraTransient{ 0 };
			std::atomic<std::uint32_t> setMissingTransient{ 0 };
			std::atomic<std::uint32_t> setFedMissing{ 0 };
			// Reached geometry outside every held cell: the stock feed's.
			std::atomic<std::uint32_t> setOutside{ 0 };
		};
		OccluderSceneStats g_stats;
		std::atomic<bool> g_hooked{ false };
		std::atomic<bool> g_sinked{ false };
		// Events queue only while the scene runs; a sync turns it on.
		std::atomic<bool> g_enabled{ false };
		std::atomic<std::uint32_t> g_consumers{ 0 };
		std::atomic<std::uint64_t> g_lastSyncedFrame{ 0 };
		// Per-consumer minimum occluder radius (render thread); shared scene always stores the smallest active threshold.
		std::array<float, 3> g_consumerMinRadius{ FLT_MAX, FLT_MAX, FLT_MAX };
		float g_activeSceneMinRadius = FLT_MAX;
		// Starts set: the first sync walks whatever attached before it.
		std::atomic<bool> g_rebuild{ true };
		// Monotonic counter bumped on CellAttachDetachEvent::kPreDetach so Sync detects concurrent cell unloads.
		std::atomic<std::uint64_t> g_cellDetachGen{ 0 };

		[[nodiscard]] std::size_t ConsumerIndex(OccluderSceneConsumer a_consumer) noexcept
		{
			switch (a_consumer) {
			case OccluderSceneConsumer::kGlobalIllumination:
				return 1u;
			case OccluderSceneConsumer::kSceneEngine:
				return 2u;
			default:
				return 0u;
			}
		}

		[[nodiscard]] float EffectiveConsumerMinRadius(float a_fallback) noexcept
		{
			const std::uint32_t mask = g_consumers.load(std::memory_order_acquire);
			float result = FLT_MAX;
			if (mask & static_cast<std::uint32_t>(OccluderSceneConsumer::kSkylighting))
				result = std::min(result, g_consumerMinRadius[0]);
			if (mask & static_cast<std::uint32_t>(OccluderSceneConsumer::kGlobalIllumination))
				result = std::min(result, g_consumerMinRadius[1]);
			if (mask & static_cast<std::uint32_t>(OccluderSceneConsumer::kSceneEngine))
				result = std::min(result, g_consumerMinRadius[2]);
			return result < FLT_MAX ? result : a_fallback;
		}

		enum class Event : std::uint8_t
		{
			// CellAttachDetachEvent: PostAttach walks the cell, PreDetach drops it.
			kCell,
			// A reference 3D was parented, unparented or cleared.
			kRef,
			// SetLocationOnReference or SetAngleOnReference.
			kMove
		};

		struct QueuedEvent
		{
			Event event = Event::kCell;
			bool attach = false;
			RE::TESFormID form = 0;
			std::uint64_t frame = 0;
		};

		std::mutex g_queueMutex;
		std::vector<QueuedEvent> g_queue;
		std::mutex g_externalDirtyMutex;
		std::vector<RE::NiBound> g_externalDirtyBounds;

		// Sinks run on worker and main threads; they only queue.
		void Enqueue(Event a_event, bool a_attach, RE::TESFormID a_form)
		{
			if (!a_form)
				return;
			// Always forward scene events to StaticSceneRegistry's physics sink (4-end atomic sync).
			StaticSceneRegistry::NotifySceneEvent(
				a_event == Event::kCell ? SceneEventKind::kCell : (a_event == Event::kMove ? SceneEventKind::kMove : SceneEventKind::kRef),
				a_attach,
				a_form);
			if (!g_enabled.load(std::memory_order_relaxed))
				return;
			const std::scoped_lock lock{ g_queueMutex };
			if (g_queue.size() >= kQueueLimit) {
				// A rebuild covers every queued change.
				g_queue.clear();
				g_rebuild.store(true, std::memory_order_relaxed);
				g_stats.overflows.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			g_queue.push_back({ a_event, a_attach, a_form, cs::render::profiling::FrameSequence() });
		}

		// The classifier would reject every leaf; skip the walk.
		void EnqueueRef(Event a_event, bool a_attach, const RE::TESObjectREFR* a_ref)
		{
			if (a_ref && !NeverOccludes(*a_ref))
				Enqueue(a_event, a_attach, a_ref->GetFormID());
		}

		class CellSink final : public RE::BSTEventSink<RE::CellAttachDetachEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::CellAttachDetachEvent& a_event, RE::BSTEventSource<RE::CellAttachDetachEvent>*) override
			{
				using Type = RE::CellAttachDetachEvent::EVENT_TYPE;
				const auto form = a_event.cell ? a_event.cell->GetFormID() : 0;
				const auto type = a_event.type.get();
				// Precombined art has no reference events; the cell walk covers it.
				if (type == Type::kPostAttach || type == Type::kPreDetach) {
					if (type == Type::kPreDetach) {
						// Cell 3D subtree is tearing down; immediately drop FrontEndSceneCuller's published
						// pointer (lock-free, no heap free) so BuildSceneLists cannot observe stale cell roots.
						g_cellDetachGen.fetch_add(1u, std::memory_order_release);
						FrontEndSceneCuller::InvalidatePublishedSnapshot();
					}
					Enqueue(Event::kCell, type == Type::kPostAttach, form);
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		// Only a clear matters; a set 3D is not parented yet.
		struct Set3DVerySimple_Hook
		{
			static void thunk(RE::TESObjectREFR* a_ref, RE::NiAVObject* a_3D)
			{
				const auto* prev3d = (!a_3D && a_ref) ? a_ref->Get3D() : nullptr;
				func(a_ref, a_3D);
				if (!a_3D) {
					if (prev3d)
						FrontEndSceneCuller::EvictNodeImmediate(prev3d, /*a_evictGpuSlots=*/false);
					EnqueueRef(Event::kRef, false, a_ref);
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Parents a reference 3D under a cell node, or unparents it for a null node.
		struct PerformCellNodeAttach_Hook
		{
			static std::int64_t thunk(RE::TESObjectCELL* a_cell, RE::TESObjectREFR* a_ref, RE::NiNode* a_parent, bool a_multibound)
			{
				const auto* prev3d = (!a_parent && a_ref) ? a_ref->Get3D() : nullptr;
				const auto result = func(a_cell, a_ref, a_parent, a_multibound);
				if (!a_parent && prev3d)
					FrontEndSceneCuller::EvictNodeImmediate(prev3d, /*a_evictGpuSlots=*/false);
				EnqueueRef(Event::kRef, a_parent != nullptr, a_ref);
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// setpos, workshop and havok moves land here; the 3D follows later.
		template <class Tag>
		struct SetTransform_Hook
		{
			static void thunk(RE::TESObjectREFR* a_ref, const RE::NiPoint3& a_value)
			{
				func(a_ref, a_value);
				// Moves before the 3D exists change nothing the scene holds.
				if (a_ref && a_ref->Get3D()) {
					FrontEndSceneCuller::EvictRefImmediate(a_ref);
					EnqueueRef(Event::kMove, true, a_ref);
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct LocationTag;
		struct AngleTag;

		enum class List : std::uint8_t
		{
			// Leaves the engine draws: everything that is not a resident record.
			kFed,
			// Leaves that may turn batchable once the engine finishes uploading them.
			kPending,
			kCount
		};

		struct Leaf
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			OccluderVerdictKind kind = OccluderVerdictKind::kReject;
			// The resident record carries its pool instance base.
			BatchOutcome outcome;
			RE::NiBound bound{};
			std::uint32_t slot = kNoSlot;
			// The resident record's draw group.
			std::uint32_t group = 0;
			// The instance buffer pinned in the pool for a resident merge record.
			ID3D11Buffer* pinned = nullptr;
			// Static-pose GI extra table for kTreeAnim / non-actor kMoving fallbacks (leaves Skylighting untouched).
			BatchOutcome giExtraOutcome;
			std::uint32_t giExtraSlot = kNoSlot;
			std::uint32_t giExtraGroup = 0;
			ID3D11Buffer* giExtraPinned = nullptr;
			std::array<std::uint32_t, static_cast<std::size_t>(List::kCount)> listed{ kUnlisted, kUnlisted };
			// The owning reference; 0 for cell art such as precombined meshes.
			RE::TESFormID ref = 0;
			RE::TESFormID cell = 0;
			std::uint64_t stamp = 0;
		};

		[[nodiscard]] bool Resident(const Leaf& a_leaf) noexcept
		{
			return a_leaf.slot != kNoSlot;
		}

		[[nodiscard]] bool NeedsPoll(const Leaf& a_leaf) noexcept
		{
			const auto reason = a_leaf.outcome.fallback;
			return a_leaf.kind == OccluderVerdictKind::kFallback &&
			       (reason == BatchFallback::kBufferNotReady || reason == BatchFallback::kStructuredNotReady || reason == BatchFallback::kTextureNotReady);
		}

		[[nodiscard]] OccluderVerdict ClassifyLeaf(RE::BSGeometry& a_geometry, const OccluderPolicy& a_policy)
		{
			return ClassifyOccluder(walk::ShaderOf(a_geometry), a_geometry, a_policy, ClassifyStage::kFull);
		}

		// Alpha records draw per key; each group's bound grows until it empties.
		class AlphaGroups
		{
		public:
			// A group id for the key; none once the cull's group field is full.
			[[nodiscard]] std::optional<std::uint32_t> Acquire(const BatchAlphaKey& a_key, const RE::NiBound& a_bound)
			{
				auto found = _ids.find(a_key);
				if (found == _ids.end()) {
					std::uint32_t id;
					if (!_free.empty()) {
						id = _free.back();
						_free.pop_back();
					} else if (kOpaqueGroupCount + _groups.size() < kMaxBatchGroups) {
						id = kOpaqueGroupCount + static_cast<std::uint32_t>(_groups.size());
						_groups.emplace_back();
					} else {
						return std::nullopt;
					}
					found = _ids.emplace(a_key, id).first;
					_groups[id - kOpaqueGroupCount] = { .key = a_key };
				}
				auto& group = _groups[found->second - kOpaqueGroupCount];
				++group.refs;
				Grow(group, a_bound);
				return found->second;
			}

			void Grow(std::uint32_t a_id, const RE::NiBound& a_bound) { Grow(_groups[a_id - kOpaqueGroupCount], a_bound); }

			void Release(std::uint32_t a_id)
			{
				auto& group = _groups[a_id - kOpaqueGroupCount];
				if (--group.refs)
					return;
				_ids.erase(group.key);
				group = {};
				_free.push_back(a_id);
			}

			// The groups with records, each with the sphere around its box.
			[[nodiscard]] std::span<const BatchAlphaGroup> Active()
			{
				_active.clear();
				for (std::size_t i = 0; i < _groups.size(); ++i) {
					const auto& group = _groups[i];
					if (!group.refs)
						continue;
					const RE::NiPoint3 low{ group.low[0], group.low[1], group.low[2] };
					const RE::NiPoint3 high{ group.high[0], group.high[1], group.high[2] };
					RE::NiBound bound{};
					bound.center = (low + high) * 0.5f;
					bound.fRadius = (high - low).Length() * 0.5f;
					_active.push_back({ .id = kOpaqueGroupCount + static_cast<std::uint32_t>(i), .key = group.key, .bound = bound });
				}
				return _active;
			}

		private:
			struct KeyHash
			{
				[[nodiscard]] std::size_t operator()(const BatchAlphaKey& a_key) const noexcept
				{
					const auto bits = static_cast<std::size_t>(std::to_underlying(a_key.address)) << 2 | static_cast<std::size_t>(a_key.twoSided) << 1 | static_cast<std::size_t>(a_key.merge);
					return std::hash<const void*>{}(a_key.texture) ^ bits;
				}
			};

			struct Group
			{
				BatchAlphaKey key;
				std::uint32_t refs = 0;
				float low[3]{ FLT_MAX, FLT_MAX, FLT_MAX };
				float high[3]{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
			};

			static void Grow(Group& a_group, const RE::NiBound& a_bound) noexcept
			{
				const float center[3]{ a_bound.center.x, a_bound.center.y, a_bound.center.z };
				for (std::size_t axis = 0; axis < 3; ++axis) {
					a_group.low[axis] = std::min(a_group.low[axis], center[axis] - a_bound.fRadius);
					a_group.high[axis] = std::max(a_group.high[axis], center[axis] + a_bound.fRadius);
				}
			}

			std::unordered_map<BatchAlphaKey, std::uint32_t, KeyHash> _ids;
			std::vector<Group> _groups;
			std::vector<std::uint32_t> _free;
			std::vector<BatchAlphaGroup> _active;
		};

		using LeafMap = std::unordered_map<const RE::BSGeometry*, Leaf>;
		using OwnerIndex = std::unordered_map<RE::TESFormID, std::vector<const RE::BSGeometry*>>;

		class Scene
		{
		public:
			void Sync(const OccluderPolicy& a_policy)
			{
				const ScopedCaptureTimer timer{ GetCaptureTimings().sync };
				// The cut below the grid follows the grid, so it is applied at cull.
				_policy = { .minOccluderRadius = a_policy.minOccluderRadius, .belowGridMargin = a_policy.belowGridMargin };
				_frame = cs::render::profiling::FrameSequence();
				const auto detachGenBefore = g_cellDetachGen.load(std::memory_order_acquire);
				RetryReleases();

				std::vector<QueuedEvent> events = std::exchange(_deferred, {});
				{
					const std::scoped_lock lock{ g_queueMutex };
					events.insert(events.end(), g_queue.begin(), g_queue.end());
					g_queue.clear();
				}
				if (g_rebuild.exchange(false, std::memory_order_relaxed)) {
					Rebuild();
					// Moves whose 3D has not followed yet still need their walk.
					std::erase_if(events, [&](const QueuedEvent& a_event) { return a_event.event != Event::kMove || a_event.frame < _frame; });
				}
				if (!events.empty())
					Apply(events);
				PollPending();
				UpdateCoverage();
				const bool registryChanged = StaticSceneRegistry::PublishSnapshot();
				const bool needFrontEndRebuild =
					registryChanged || _frontEndDirty || (detachGenBefore != _lastHandledDetachGen);
				if (needFrontEndRebuild) {
					FrontEndSceneCuller::RebuildPrunedRoots(_cellRoots);
					if (g_cellDetachGen.load(std::memory_order_acquire) == detachGenBefore) {
						_frontEndDirty = false;
						_lastHandledDetachGen = detachGenBefore;
					} else {
						FrontEndSceneCuller::InvalidatePublishedSnapshot();
						_frontEndDirty = true;
					}
				}
				Publish();
			}

			void Clear()
			{
				FrontEndSceneCuller::ClearPrunedRoots();
				for (auto it = _leaves.begin(); it != _leaves.end();)
					it = Drop(it);
				_byRef.clear();
				_byCell.clear();
				_cellRoots.clear();
				_cellAncestors.clear();
				_coverageDirty = false;
				_frontEndDirty = false;
				_lastHandledDetachGen = g_cellDetachGen.load(std::memory_order_acquire);
				_deferred.clear();
				_suspects.clear();
				_giDirtyBounds.clear();
				_giFullRebuild = true;
				StaticSceneRegistry::OnSceneClear();
				RetryReleases();
				Publish();
			}

			[[nodiscard]] OccluderRecordTable& RecordTable() noexcept { return _table; }
			[[nodiscard]] OccluderRecordTable& ExtraTable() noexcept { return _giExtraTable; }
			[[nodiscard]] std::span<const BatchAlphaGroup> ActiveAlphaGroups() { return _alphaGroups.Active(); }

			void ForEachExtraLeaf(const std::function<void(const OccluderExtraLeafInfo&)>& a_fn) const
			{
				if (!a_fn)
					return;
				for (const auto& [geom, leaf] : _leaves) {
					if (leaf.giExtraSlot == kNoSlot || !leaf.geometry)
						continue;
					const bool isMoving = (leaf.outcome.fallback == BatchFallback::kMoving);
					const bool isTree = (leaf.outcome.fallback == BatchFallback::kTreeAnim);
					if (!isMoving && !isTree)
						continue;
					a_fn(OccluderExtraLeafInfo{
						.geometry = leaf.geometry.get(),
						.extraSlot = leaf.giExtraSlot,
						.group = leaf.giExtraGroup,
						.indexCount = leaf.giExtraOutcome.record.indexCount,
						.isMoving = isMoving,
						.isTreeAnim = isTree,
						.isAlphaTest = leaf.giExtraOutcome.alpha.has_value(),
						.isTwoSided = leaf.giExtraOutcome.twoSided,
						.isMergeInstanced = leaf.giExtraOutcome.batchClass == BatchClass::kMergeInstanced ||
					                        (leaf.giExtraOutcome.alpha.has_value() && leaf.giExtraOutcome.alpha->key.merge),
						.bound = leaf.bound });
				}
			}

			void ConsumeDirty(bool& a_fullRebuild, std::vector<RE::NiBound>& a_dirtyBounds)
			{
				a_fullRebuild = std::exchange(_giFullRebuild, false);
				a_dirtyBounds.swap(_giDirtyBounds);
				_giDirtyBounds.clear();
			}

			void Voxelize(
				const VoxelRegionDraw& a_region,
				bool a_includeExtraStatic,
				ID3D11UnorderedAccessView* a_solidBrickUAV,
				ID3D11UnorderedAccessView* a_foliageBrickUAV)
			{
				const auto coreAlpha = _alphaGroups.Active();
				// Rigid static alpha-cutouts (rusted roofs, grates, chain-link fences) write to SolidBricks (u1);
				// wind-animated kTreeAnim vegetation in _giExtraTable writes to FoliageBricks (u2).
				auto coreRegion = a_region;
				coreRegion.includeAlpha = a_region.includeOpaque;
				coreRegion.alphaWritesFoliage = false;
				VoxelizeOccluderBatch(coreRegion, _table, coreAlpha, a_solidBrickUAV, a_foliageBrickUAV);
				if (a_includeExtraStatic && _giExtraTable.Used()) {
					const auto extraAlpha = _giExtraAlphaGroups.Active();
					auto extraRegion = a_region;
					extraRegion.alphaWritesFoliage = true;
					VoxelizeOccluderBatch(extraRegion, _giExtraTable, extraAlpha, a_solidBrickUAV, a_foliageBrickUAV);
				}
			}

			void DrawGiSunShadow(
				ID3D11DepthStencilView* a_target,
				const SunShadowDraw& a_draw,
				bool a_includeExtraStatic)
			{
				const auto coreAlpha = _alphaGroups.Active();
				DrawOccluderSunShadow(a_target, a_draw, _table, coreAlpha);
				if (a_includeExtraStatic && _giExtraTable.Used()) {
					const auto extraAlpha = _giExtraAlphaGroups.Active();
					DrawOccluderSunShadow(a_target, a_draw, _giExtraTable, extraAlpha);
				}
			}

			void RetryReleases()
			{
				std::erase_if(_releases, [](RE::NiPointer<RE::NiRefObject>& a_object) { return Dispose(a_object); });
			}

			[[nodiscard]] OccluderSceneCoverage CoverageOf(const RE::NiAVObject& a_node) const
			{
				if (_cellRoots.contains(&a_node))
					return OccluderSceneCoverage::kCell;
				return _cellAncestors.contains(&a_node) ? OccluderSceneCoverage::kPartial : OccluderSceneCoverage::kNone;
			}

			void Feed(const OrthoFrustum& a_frustum, const OccluderPolicy& a_policy, const std::function<void(RE::BSGeometry&)>& a_feed) const
			{
				// The pass hook would reject leaves below the grid or smaller than this consumer's radius only after the cull.
				for (auto* geometry : _lists[static_cast<std::size_t>(List::kFed)]) {
					const auto& bound = geometry->worldBound;
					if (bound.fRadius > a_policy.minOccluderRadius && !a_policy.BelowGrid(bound) && !BoundOutside(a_frustum, bound))
						a_feed(*geometry);
				}
			}

			void Draw(const OrthoFrustum& a_frustum, const OccluderPolicy& a_policy, ID3D11DepthStencilView* a_target, std::uint32_t a_extent)
			{
				const auto groups = _alphaGroups.Active();
				GetBatchStats().alphaGroups.store(static_cast<std::uint32_t>(groups.size()), std::memory_order_relaxed);
				DrawOccluderBatch(a_target, a_extent, a_frustum, a_policy.GridCut(), a_policy.minOccluderRadius, _table, groups);
			}

			// A mismatch persists over checks whose frustum held it, not consecutive ones.
			void Check(
				std::span<const RE::NiPointer<RE::BSGeometry>> a_reached,
				std::span<const RE::NiPointer<RE::BSGeometry>> a_fed,
				const OrthoFrustum& a_frustum,
				const OccluderPolicy& a_policy)
			{
				std::unordered_set<const RE::BSGeometry*> reached;
				for (const auto& geometry : a_reached)
					reached.insert(geometry.get());
				std::unordered_set<const RE::BSGeometry*> fed;
				for (const auto& geometry : a_fed)
					fed.insert(geometry.get());
				const auto inside = [&](const RE::NiBound& a_bound) {
					// A negative radius keeps only spheres well inside every plane.
					return !SphereOutside(a_frustum, { a_bound.center.x, a_bound.center.y, a_bound.center.z }, -(a_bound.fRadius + 1.0f));
				};
				SuspectMap found;
				const auto note = [&](const RE::BSGeometry* a_geometry, const RE::NiBound& a_bound, bool a_missing) {
					const auto seen = _suspects.find(a_geometry);
					found.emplace(a_geometry, Suspect{ a_bound, seen == _suspects.end() ? 0u : seen->second.checks + 1, a_missing });
				};

				std::uint32_t fedMissing = 0;
				for (const auto& [geometry, leaf] : _leaves) {
					const bool drawn = reached.contains(geometry);
					if (drawn && !Resident(leaf) && !fed.contains(geometry) && fedMissing++ < kMismatchLog)
						L->warn("occluder scene fed missing: '{}' ref={:08X} cell={:08X}", geometry->name.c_str(), leaf.ref, leaf.cell);
					const auto& bound = leaf.bound;
					if (!drawn && !a_policy.BelowGrid(bound) && inside(bound))
						note(geometry, bound, false);
				}
				std::uint32_t outside = 0;
				for (const auto& geometry : a_reached) {
					if (_leaves.contains(geometry.get()))
						continue;
					if (!CellRootAbove(*geometry))
						++outside;
					else
						note(geometry.get(), geometry->worldBound, true);
				}

				std::array<std::uint32_t, 4> counts{};
				std::uint32_t logged = 0;
				for (const auto& [geometry, suspect] : found) {
					const bool persistent = suspect.checks > 0;
					++counts[(suspect.missing ? 2 : 0) + (persistent ? 1 : 0)];
					if (suspect.checks == 1 && logged++ < kMismatchLog)
						LogMismatch(*geometry, suspect);
				}
				// An unseen suspect stays until a check containing its bound clears it.
				for (const auto& [geometry, suspect] : _suspects) {
					const bool resolved = suspect.missing == _leaves.contains(geometry);
					if (!found.contains(geometry) && !resolved && !inside(suspect.bound))
						found.emplace(geometry, suspect);
				}
				_suspects = std::move(found);

				const auto [extraTransient, extra, missingTransient, missing] = counts;
				g_stats.setExtra.store(extra, std::memory_order_relaxed);
				g_stats.setMissing.store(missing, std::memory_order_relaxed);
				g_stats.setExtraTransient.store(extraTransient, std::memory_order_relaxed);
				g_stats.setMissingTransient.store(missingTransient, std::memory_order_relaxed);
				g_stats.setFedMissing.store(fedMissing, std::memory_order_relaxed);
				g_stats.setOutside.store(outside, std::memory_order_relaxed);
				L->log(extra || missing || fedMissing ? spdlog::level::warn : spdlog::level::info,
					"occluder scene set check (depth-writing geometry, every property type): extra={} missing={} transient_extra={} transient_missing={} fed_missing={} outside_cells={} reached={} fed={}",
					extra, missing, extraTransient, missingTransient, fedMissing, outside, a_reached.size(), a_fed.size());
			}

		private:
			// A mismatched geometry, a key only; its bound says when a check can clear it.
			struct Suspect
			{
				RE::NiBound bound;
				std::uint32_t checks = 0;
				bool missing = false;
			};
			using SuspectMap = std::unordered_map<const RE::BSGeometry*, Suspect>;

			struct Owner
			{
				RE::TESFormID ref = 0;
				RE::TESFormID cell = 0;
			};

			[[nodiscard]] const RE::NiAVObject* CellRootAbove(const RE::NiAVObject& a_object) const
			{
				for (const auto* node = a_object.parent; node; node = node->parent) {
					if (_cellRoots.contains(node))
						return node;
				}
				return nullptr;
			}

			void Apply(std::vector<QueuedEvent>& a_events)
			{
				// The last event per subtree decides: walk it again or drop it.
				std::unordered_map<RE::TESFormID, QueuedEvent> refs;
				std::unordered_map<RE::TESFormID, QueuedEvent> cells;
				for (const auto& event : a_events) {
					// A move lands before the 3D follows it; refresh on the next frame.
					if (event.event == Event::kMove && event.frame >= _frame) {
						_deferred.push_back(event);
						continue;
					}
					auto& slot = (event.event == Event::kCell ? cells : refs)[event.form];
					// A move never undoes a drop or a pending parent walk.
					if (event.event == Event::kMove && slot.form)
						continue;
					slot = event;
				}
				for (const auto& [form, event] : cells)
					RefreshCell(form, event.attach);
				for (const auto& [form, event] : refs)
					RefreshRef(form, event.attach);
			}

			// A runtime cell re-attaches per hop without a detach; always re-walk.
			void RefreshCell(RE::TESFormID a_cell, bool a_attach)
			{
				const auto stamp = ++_stamp;
				std::erase_if(_cellRoots, [&](const auto& a_entry) { return a_entry.second == a_cell; });
				_coverageDirty = true;
				_frontEndDirty = true;
				if (a_attach)
					WalkCell(a_cell);
				Sweep(_byCell, a_cell, stamp, &Leaf::cell);
			}

			void RefreshRef(RE::TESFormID a_ref, bool a_attach)
			{
				const auto stamp = ++_stamp;
				_frontEndDirty = true;
				if (a_attach)
					WalkRef(a_ref);
				Sweep(_byRef, a_ref, stamp, &Leaf::ref);
			}

			// Walks every attached cell, then drops whatever that walk did not reach.
			void Rebuild()
			{
				const auto stamp = ++_stamp;
				_cellRoots.clear();
				_coverageDirty = true;
				_frontEndDirty = true;
				const auto* tes = RE::TES::GetSingleton();
				if (const auto* grid = tes ? tes->gridCells : nullptr) {
					for (std::uint32_t x = 0; x < grid->dimension; ++x) {
						for (std::uint32_t y = 0; y < grid->dimension; ++y) {
							if (const auto* cell = grid->GetCell(x, y); cell && cell->IsAttached())
								WalkCell(cell->GetFormID());
						}
					}
				}
				if (const auto* interior = tes ? tes->interiorCell : nullptr; interior && interior->IsAttached())
					WalkCell(interior->GetFormID());
				for (auto it = _leaves.begin(); it != _leaves.end();) {
					if (it->second.stamp == stamp) {
						++it;
						continue;
					}
					it = Drop(it);
				}
				std::erase_if(_byRef, [&](auto& a_entry) { return !Compact(a_entry.second, a_entry.first, &Leaf::ref); });
				std::erase_if(_byCell, [&](auto& a_entry) { return !Compact(a_entry.second, a_entry.first, &Leaf::cell); });
				_giDirtyBounds.clear();
				_giFullRebuild = true;
				std::uint32_t gbufTotal = 0u, gbufElig = 0u;
				std::array<std::uint32_t, 10> gbufRej{};
				for (const auto& [geomPtr, leaf] : _leaves) {
					if (!Resident(leaf) || !geomPtr)
						continue;
					++gbufTotal;
					const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(walk::ShaderOf(*geomPtr));
					if (!lighting) {
						++gbufRej[0];
						continue;
					}
					const auto reason = ClassifyGBufferRejection(*lighting, *geomPtr, leaf.outcome);
					if (reason == 0u)
						++gbufElig;
					else if (reason < gbufRej.size())
						++gbufRej[reason];
				}
				L->info("occluder scene rebuilt: cells={} leaves={} records={} gi_extra={} gbuf_elig={}/{} (rej: prop={} zbuf={} flags={} feat={} alpha={} uv={} tex={} vert={})",
					_cellRoots.size(), _leaves.size(), _table.Used(), _giExtraTable.Used(),
					gbufElig, gbufTotal,
					gbufRej[1], gbufRej[2], gbufRej[3], gbufRej[4], gbufRej[5], gbufRej[6], gbufRej[7], gbufRej[8]);
			}

			// Drops an owner's leaves the last walk did not stamp; compacts its index.
			void Sweep(OwnerIndex& a_index, RE::TESFormID a_owner, std::uint64_t a_stamp, RE::TESFormID Leaf::* a_field)
			{
				const auto found = a_index.find(a_owner);
				if (found == a_index.end())
					return;
				for (const auto* geometry : found->second) {
					const auto leaf = _leaves.find(geometry);
					if (leaf != _leaves.end() && leaf->second.*a_field == a_owner && leaf->second.stamp != a_stamp)
						Drop(leaf);
				}
				if (!Compact(found->second, a_owner, a_field))
					a_index.erase(found);
			}

			// Keeps the entries a_owner still owns, once each; false when none remain.
			[[nodiscard]] bool Compact(std::vector<const RE::BSGeometry*>& a_entries, RE::TESFormID a_owner, RE::TESFormID Leaf::* a_field) const
			{
				std::erase_if(a_entries, [&](const RE::BSGeometry* a_geometry) {
					const auto leaf = _leaves.find(a_geometry);
					return leaf == _leaves.end() || leaf->second.*a_field != a_owner;
				});
				std::ranges::sort(a_entries);
				a_entries.erase(std::ranges::unique(a_entries).begin(), a_entries.end());
				return !a_entries.empty();
			}

			void WalkCell(RE::TESFormID a_form)
			{
				auto* cell = RE::TESForm::GetFormByID<RE::TESObjectCELL>(a_form);
				auto* root = cell ? cell->Get3D() : nullptr;
				if (!root)
					return;
				_cellRoots[root] = a_form;
				const auto visit = [&](RE::BSGeometry& a_geometry, const RE::NiAVObject* a_refRoot) {
					const auto* ref = a_refRoot ? OwnerOf(*a_refRoot) : nullptr;
					Hold(a_geometry, { .ref = ref ? ref->GetFormID() : 0, .cell = a_form });
				};
				for (const auto& child : root->children) {
					if (child)
						walk::ExpandEntry(*child, nullptr, visit);
				}
			}

			void WalkRef(RE::TESFormID a_form)
			{
				auto* ref = RE::TESForm::GetFormByID<RE::TESObjectREFR>(a_form);
				RE::NiPointer<RE::NiAVObject> object{ ref ? ref->Get3D() : nullptr };
				// A reference outside every held cell arrives with its cell's walk.
				const auto* root = object ? CellRootAbove(*object) : nullptr;
				if (!root)
					return;
				const Owner owner{ .ref = a_form, .cell = _cellRoots.at(root) };
				walk::ExpandBelow(*object, root, [&](RE::BSGeometry& a_geometry, const RE::NiAVObject*) { Hold(a_geometry, owner); });
			}

			void Hold(RE::BSGeometry& a_geometry, const Owner& a_owner)
			{
				const auto verdict = ClassifyLeaf(a_geometry, _policy);
				// A rejected leaf goes unstamped, so the sweep drops a held one.
				if (verdict.kind == OccluderVerdictKind::kReject)
					return;
				auto [entry, added] = _leaves.try_emplace(&a_geometry);
				auto& leaf = entry->second;
				if (added)
					leaf.geometry.reset(&a_geometry);
				if (a_owner.ref && (added || leaf.ref != a_owner.ref))
					_byRef[a_owner.ref].push_back(&a_geometry);
				if (added || leaf.cell != a_owner.cell)
					_byCell[a_owner.cell].push_back(&a_geometry);
				leaf.ref = a_owner.ref;
				leaf.cell = a_owner.cell;
				leaf.stamp = _stamp;
				Settle(leaf, verdict);
			}

			void NoteGiDirty(const RE::NiBound& a_bound)
			{
				if (_giFullRebuild || a_bound.fRadius <= 0.0f)
					return;
				if (_giDirtyBounds.size() >= 1024u) {
					_giDirtyBounds.clear();
					_giFullRebuild = true;
					return;
				}
				_giDirtyBounds.push_back(a_bound);
			}

			[[nodiscard]] bool InstallGiExtra(Leaf& a_leaf, const BatchOutcome& a_extra)
			{
				a_leaf.giExtraOutcome = a_extra;
				if (auto* instances = a_leaf.giExtraOutcome.instances) {
					const auto first = AcquireBatchInstances(instances);
					if (!first)
						return false;
					a_leaf.giExtraOutcome.record.instanceBase = *first;
					a_leaf.giExtraPinned = instances;
				}
				if (a_leaf.giExtraOutcome.alpha) {
					const auto group = _giExtraAlphaGroups.Acquire(a_leaf.giExtraOutcome.alpha->key, a_leaf.bound);
					if (!group) {
						if (a_leaf.giExtraPinned)
							ReleaseBatchInstances(std::exchange(a_leaf.giExtraPinned, nullptr));
						return false;
					}
					a_leaf.giExtraGroup = *group;
				} else {
					a_leaf.giExtraGroup = OpaqueGroup(a_leaf.giExtraOutcome.batchClass, a_leaf.giExtraOutcome.twoSided);
				}
				const BatchAlphaRecord* alphaRec = a_leaf.giExtraOutcome.alpha ? &a_leaf.giExtraOutcome.alpha->record : nullptr;
				a_leaf.giExtraSlot = _giExtraTable.Allocate(a_leaf.giExtraOutcome.record, alphaRec, a_leaf.bound, a_leaf.giExtraGroup);
				return true;
			}

			void UninstallGiExtra(Leaf& a_leaf)
			{
				if (a_leaf.giExtraSlot == kNoSlot)
					return;
				_giExtraTable.Release(std::exchange(a_leaf.giExtraSlot, kNoSlot));
				if (a_leaf.giExtraGroup >= kOpaqueGroupCount)
					_giExtraAlphaGroups.Release(a_leaf.giExtraGroup);
				if (a_leaf.giExtraPinned)
					ReleaseBatchInstances(std::exchange(a_leaf.giExtraPinned, nullptr));
				a_leaf.giExtraOutcome = {};
			}

			void SettleGiExtra(Leaf& a_leaf)
			{
				if (Resident(a_leaf) || a_leaf.kind != OccluderVerdictKind::kFallback) {
					UninstallGiExtra(a_leaf);
					return;
				}
				const auto reason = a_leaf.outcome.fallback;
				if (reason != BatchFallback::kTreeAnim && reason != BatchFallback::kMoving) {
					UninstallGiExtra(a_leaf);
					return;
				}
				const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(walk::ShaderOf(*a_leaf.geometry));
				if (!lighting) {
					UninstallGiExtra(a_leaf);
					return;
				}
				const auto extra = ClassifyBatchable(*lighting, *a_leaf.geometry, OcclusionTechnique(*lighting, *a_leaf.geometry), /*a_allowTreeAnim=*/true);
				if (extra.fallback) {
					UninstallGiExtra(a_leaf);
					return;
				}
				const bool keep = a_leaf.giExtraSlot != kNoSlot &&
				                  extra.instances == a_leaf.giExtraOutcome.instances &&
				                  extra.batchClass == a_leaf.giExtraOutcome.batchClass &&
				                  extra.twoSided == a_leaf.giExtraOutcome.twoSided &&
				                  (!extra.alpha == !a_leaf.giExtraOutcome.alpha) &&
				                  (!extra.alpha || extra.alpha->key == a_leaf.giExtraOutcome.alpha->key);
				if (keep) {
					const auto instanceBase = a_leaf.giExtraOutcome.record.instanceBase;
					a_leaf.giExtraOutcome = extra;
					a_leaf.giExtraOutcome.record.instanceBase = instanceBase;
					if (a_leaf.giExtraOutcome.alpha)
						_giExtraAlphaGroups.Grow(a_leaf.giExtraGroup, a_leaf.bound);
					const BatchAlphaRecord* alphaRec = a_leaf.giExtraOutcome.alpha ? &a_leaf.giExtraOutcome.alpha->record : nullptr;
					_giExtraTable.Write(a_leaf.giExtraSlot, a_leaf.giExtraOutcome.record, alphaRec, a_leaf.bound);
				} else {
					UninstallGiExtra(a_leaf);
					(void)InstallGiExtra(a_leaf, extra);
				}
			}

			// Returns 0 if eligible, else rejection bucket index (1..8) for Rebuild telemetry.
			[[nodiscard]] static std::uint32_t ClassifyGBufferRejection(
				const RE::BSLightingShaderProperty& a_lighting,
				const RE::BSGeometry& a_geom,
				const BatchOutcome& a_outcome) noexcept
			{
				using SF = RE::BSShaderProperty::EShaderPropertyFlag;
				// Note: do NOT reject lodFade == 0.0f at build time (untouched default on out-of-frustum statics).
				if (GetLightingStencilRef(a_lighting) != 0u || a_lighting.alpha < 0.999f ||
					a_lighting.effectData != nullptr || a_lighting.controllers != nullptr)
					return 1u;
				if (!a_lighting.flags.all(SF::kZBufferWrite, SF::kZBufferTest))
					return 2u;
				if (a_lighting.flags.any(
						SF::kSkinned, SF::kTempRefraction, SF::kRefraction, SF::kRefractionFalloff,
						SF::kRefractionClamp, SF::kRefractionWritesDepth,
						SF::kGrayscaleToPaletteAlpha, SF::kTint,
						SF::kFace, SF::kFaceGenRGBTint, SF::kHairTint, SF::kEyeReflect,
						SF::kMultiTextureLandscape, SF::kLODLandscape, SF::kLODObjects, SF::kLODLandBlend,
						SF::kDecal, SF::kDynamicDecal, SF::kMultipleTextures,
						SF::kTesselate, SF::kDismemberment, SF::kDismembermentMeatCuff,
						SF::kMenuScreen, SF::kPipboyScreen, SF::kMultiLayerParallax,
						SF::kTreeAnim, SF::kAnisotropicLighting, SF::kSkewSpecularAlpha,
						SF::kScreendoorAlphaFade, SF::kUIMaskRects, SF::kEffectLighting,
						SF::kSoftEffect, SF::kFalloff, SF::kRGBFalloff, SF::kBillboard,
						SF::kFitSlope, SF::kWeaponBlood, SF::kVATSTarget, SF::kVATSTargetDrawAll,
						SF::kModelSpaceNormals, SF::kPremultAlpha)) {
					return 3u;
				}
				if (a_lighting.flags.any(SF::kExternalEmittance) && a_lighting.emitColorScale > 0.001f)
					return 3u;

				auto* mat = static_cast<RE::BSLightingShaderMaterialBase*>(a_lighting.material);
				if (!mat)
					return 4u;
				const auto feat = mat->GetFeature();
				const bool isGlow = (feat == RE::BSShaderMaterial::Feature::kGlowmap);
				if (feat != RE::BSShaderMaterial::Feature::kDefault &&
					feat != RE::BSShaderMaterial::Feature::kNone &&
					feat != RE::BSShaderMaterial::Feature::kEnvmap &&
					!isGlow) {
					return 4u;
				}
				if (a_lighting.flags.any(SF::kGlowMap) && !isGlow)
					return 4u;

				const auto* alphaProp = a_geom.GetAlphaProperty();
				if (alphaProp && alphaProp->GetAlphaBlending())
					return 5u;
				const bool isAlphaTest = a_outcome.alpha.has_value() || a_lighting.flags.any(SF::kAlphaTest) ||
				                         (alphaProp && alphaProp->GetAlphaTesting());
				if (isAlphaTest && !a_outcome.alpha.has_value())
					return 5u;
				// Keep backlit two-sided foliage leaves on the dedicated Foliage DFPrepass path.
				if (isAlphaTest && a_lighting.flags.any(SF::kTwoSided) &&
					(mat->subSurfaceLightRolloff > 0.01f || mat->backLightPower > 0.01f)) {
					return 5u;
				}

				const auto& off = mat->texCoordOffset;
				const auto& scl = mat->texCoordScale;
				if (off[0].x != off[1].x || off[0].y != off[1].y || scl[0].x != scl[1].x || scl[0].y != scl[1].y)
					return 6u;

				const auto* diff = mat->diffuseTexture.get();
				const auto* norm = mat->normalTexture.get();
				if (!diff || !diff->rendererTexture || !diff->rendererTexture->srView ||
					!norm || !norm->rendererTexture || !norm->rendererTexture->srView) {
					return 7u;
				}
				if (isGlow && a_lighting.flags.any(SF::kGlowMap)) {
					const auto* glowMat = static_cast<const RE::BSLightingShaderMaterialGlowmap*>(mat);
					const auto* glow = glowMat->glowTexture.get();
					if (!glow || !glow->rendererTexture || !glow->rendererTexture->srView)
						return 7u;
				}
				if (a_lighting.flags.any(SF::kGrayscaleToPaletteColor)) {
					const auto* grad = mat->lookupTexture.get();
					if (!grad || !grad->rendererTexture || !grad->rendererTexture->srView)
						return 7u;
				}

				const bool isMerge = (a_outcome.batchClass == BatchClass::kMergeInstanced) ||
				                     (a_outcome.alpha.has_value() && a_outcome.alpha->key.merge);
				if (isMerge) {
					const auto* merged = const_cast<RE::BSGeometry&>(a_geom).IsBSMergeInstancedTriShape();
					if (!merged || merged->vertexStride < 16u ||
						merged->vsAttributeOffsets[0] >= merged->vertexStride ||
						merged->vsAttributeOffsets[1] >= merged->vertexStride ||
						merged->vsAttributeOffsets[2] >= merged->vertexStride) {
						return 8u;
					}
					const auto& desc = a_geom.vertexDesc;
					using V = RE::BSGraphics::Vertex;
					if (!desc.HasFlag(V::VF_UV) || !desc.HasFlag(V::VF_NORMAL) || !desc.HasFlag(V::VF_TANGENT))
						return 8u;
				} else {
					const auto* tri = static_cast<const RE::BSGraphics::TriShape*>(a_geom.rendererData);
					if (!tri)
						return 8u;
					const auto& desc = tri->vertexDesc;
					using V = RE::BSGraphics::Vertex;
					if (!desc.HasFlag(V::VF_UV) || !desc.HasFlag(V::VF_NORMAL) || !desc.HasFlag(V::VF_TANGENT))
						return 8u;
				}
				return 0u;
			}

			[[nodiscard]] static bool IsGBufferBatchEligible(
				const RE::BSLightingShaderProperty& a_lighting,
				const RE::BSGeometry& a_geom,
				const BatchOutcome& a_outcome) noexcept
			{
				return ClassifyGBufferRejection(a_lighting, a_geom, a_outcome) == 0u;
			}

			[[nodiscard]] static std::uint8_t ComputeStaticInstanceFlags(const Leaf& a_leaf) noexcept
			{
				std::uint8_t flags = kStaticFlagNone;
				const auto* geom = a_leaf.geometry.get();
				const auto* lighting = geom ? netimmerse_cast<const RE::BSLightingShaderProperty*>(walk::ShaderOf(*geom)) : nullptr;
				if (!lighting)
					return flags;
				using SF = RE::BSShaderProperty::EShaderPropertyFlag;
				const bool excluded = lighting->flags.any(
					SF::kMultiTextureLandscape, SF::kLODLandscape, SF::kLODObjects,
					SF::kDecal, SF::kDynamicDecal, SF::kRefraction, SF::kTempRefraction, SF::kSkinned);
				if (!excluded) {
					if (lighting->flags.any(SF::kCastShadows))
						flags |= kStaticFlagCastShadows;
					// Plain opaque static meshes enter WorldZPrepassDraw_Hook (merge-instanced & alpha-test use separate loops).
					const bool isMerge = (a_leaf.outcome.batchClass == BatchClass::kMergeInstanced) ||
					                     (a_leaf.outcome.alpha.has_value() && a_leaf.outcome.alpha->key.merge);
					const bool isAlpha = a_leaf.outcome.alpha.has_value();
					if (!isMerge && !isAlpha && lighting->flags.any(SF::kZBufferWrite)) {
						const auto* alphaProp = geom->GetAlphaProperty();
						if (!alphaProp || (!alphaProp->GetAlphaBlending() && !alphaProp->GetAlphaTesting()))
							flags |= kStaticFlagZPrepassEligible;
					}
					if (IsGBufferBatchEligible(*lighting, *geom, a_leaf.outcome))
						flags |= kStaticFlagGBufferEligible;
				}
				if (a_leaf.outcome.alpha.has_value())
					flags |= kStaticFlagAlphaTest;
				if (a_leaf.outcome.twoSided)
					flags |= kStaticFlagTwoSided;
				if (a_leaf.outcome.batchClass == BatchClass::kMergeInstanced ||
					(a_leaf.outcome.alpha.has_value() && a_leaf.outcome.alpha->key.merge))
					flags |= kStaticFlagMergeInstanced;
				return flags;
			}

			void NotifyStaticUpsert(const Leaf& a_leaf) const
			{
				if (!Resident(a_leaf) || !a_leaf.geometry)
					return;
				StaticSceneRegistry::OnSlotUpsert({ .geometry = a_leaf.geometry.get(),
					.slot = a_leaf.slot,
					.group = a_leaf.group,
					.indexCount = a_leaf.outcome.record.indexCount,
					.flags = ComputeStaticInstanceFlags(a_leaf),
					.bakedWorld = a_leaf.geometry->world,
					.worldBound = a_leaf.bound });
			}

			// Moves a leaf to its verdict; a record keeps its slot while it can.
			void Settle(Leaf& a_leaf, const OccluderVerdict& a_verdict)
			{
				const bool hadPrev = Resident(a_leaf) || a_leaf.giExtraSlot != kNoSlot;
				const RE::NiBound prevBound = a_leaf.bound;
				a_leaf.bound = a_leaf.geometry->worldBound;
				const auto& outcome = a_verdict.batch;
				const bool keep = Resident(a_leaf) && a_verdict.kind == OccluderVerdictKind::kRecord && outcome.instances == a_leaf.outcome.instances &&
				                  outcome.batchClass == a_leaf.outcome.batchClass && outcome.twoSided == a_leaf.outcome.twoSided &&
				                  (!outcome.alpha || outcome.alpha->key == a_leaf.outcome.alpha->key);
				if (keep) {
					const auto instanceBase = a_leaf.outcome.record.instanceBase;
					a_leaf.outcome = outcome;
					a_leaf.outcome.record.instanceBase = instanceBase;
					if (a_leaf.outcome.alpha)
						_alphaGroups.Grow(a_leaf.group, a_leaf.bound);
					_table.Write(a_leaf.slot, a_leaf.outcome.record, AlphaRecordOf(a_leaf), a_leaf.bound);
					NotifyStaticUpsert(a_leaf);
				} else {
					Uninstall(a_leaf);
					Count(a_leaf, -1);
					a_leaf.kind = a_verdict.kind;
					a_leaf.outcome = outcome;
					if (a_leaf.kind == OccluderVerdictKind::kRecord && !Install(a_leaf)) {
						a_leaf.kind = OccluderVerdictKind::kFallback;
						a_leaf.outcome.fallback = BatchFallback::kPoolFull;
					}
					Count(a_leaf, 1);
					if (Resident(a_leaf))
						NotifyStaticUpsert(a_leaf);
				}
				SettleGiExtra(a_leaf);
				if (hadPrev)
					NoteGiDirty(prevBound);
				if (Resident(a_leaf) || a_leaf.giExtraSlot != kNoSlot)
					NoteGiDirty(a_leaf.bound);
				Link(a_leaf, List::kFed, !Resident(a_leaf));
				Link(a_leaf, List::kPending, NeedsPoll(a_leaf));
			}

			[[nodiscard]] bool Install(Leaf& a_leaf)
			{
				if (auto* instances = a_leaf.outcome.instances) {
					const auto first = AcquireBatchInstances(instances);
					if (!first)
						return false;
					a_leaf.outcome.record.instanceBase = *first;
					a_leaf.pinned = instances;
				}
				if (a_leaf.outcome.alpha) {
					const auto group = _alphaGroups.Acquire(a_leaf.outcome.alpha->key, a_leaf.bound);
					if (!group) {
						if (a_leaf.pinned)
							ReleaseBatchInstances(std::exchange(a_leaf.pinned, nullptr));
						return false;
					}
					a_leaf.group = *group;
				} else {
					a_leaf.group = OpaqueGroup(a_leaf.outcome.batchClass, a_leaf.outcome.twoSided);
				}
				a_leaf.slot = _table.Allocate(a_leaf.outcome.record, AlphaRecordOf(a_leaf), a_leaf.bound, a_leaf.group);
				return true;
			}

			[[nodiscard]] static const BatchAlphaRecord* AlphaRecordOf(const Leaf& a_leaf) noexcept
			{
				return a_leaf.outcome.alpha ? &a_leaf.outcome.alpha->record : nullptr;
			}

			void Uninstall(Leaf& a_leaf)
			{
				if (!Resident(a_leaf))
					return;
				const auto releasedSlot = std::exchange(a_leaf.slot, kNoSlot);
				StaticSceneRegistry::OnSlotRelease(releasedSlot, a_leaf.bound);
				_table.Release(releasedSlot);
				if (a_leaf.group >= kOpaqueGroupCount)
					_alphaGroups.Release(a_leaf.group);
				if (a_leaf.pinned)
					ReleaseBatchInstances(std::exchange(a_leaf.pinned, nullptr));
			}

			// Held leaves by kind and engine-drawn ones by reason; rejects are unheld.
			void Count(const Leaf& a_leaf, int a_delta) noexcept
			{
				if (a_leaf.kind == OccluderVerdictKind::kReject)
					return;
				_kinds[static_cast<std::size_t>(a_leaf.kind)] += a_delta;
				if (a_leaf.kind == OccluderVerdictKind::kFallback)
					_fallbacks[static_cast<std::size_t>(*a_leaf.outcome.fallback)] += a_delta;
			}

			// Swap-removes keep each list dense; every leaf knows its position.
			void Link(Leaf& a_leaf, List a_list, bool a_listed)
			{
				auto& items = _lists[static_cast<std::size_t>(a_list)];
				auto& position = a_leaf.listed[static_cast<std::size_t>(a_list)];
				if (a_listed == (position != kUnlisted))
					return;
				if (a_listed) {
					position = static_cast<std::uint32_t>(items.size());
					items.push_back(a_leaf.geometry.get());
					return;
				}
				if (position != items.size() - 1) {
					items[position] = items.back();
					_leaves.at(items[position]).listed[static_cast<std::size_t>(a_list)] = position;
				}
				items.pop_back();
				position = kUnlisted;
			}

			LeafMap::iterator Drop(LeafMap::iterator a_leaf)
			{
				auto& leaf = a_leaf->second;
				if (Resident(leaf) || leaf.giExtraSlot != kNoSlot)
					NoteGiDirty(leaf.bound);
				Uninstall(leaf);
				UninstallGiExtra(leaf);
				Link(leaf, List::kFed, false);
				Link(leaf, List::kPending, false);
				Count(leaf, -1);
				Release(std::move(leaf.geometry));
				return _leaves.erase(a_leaf);
			}

			// The engine's garbage worker runs the destructor; inline costs ~5 us each.
			void Release(RE::NiPointer<RE::BSGeometry> a_geometry)
			{
				RE::NiPointer<RE::NiRefObject> object{ a_geometry.get() };
				a_geometry.reset();
				if (!Dispose(object))
					_releases.push_back(std::move(object));
			}

			// True once letting go of a_object cannot destroy it on this thread.
			[[nodiscard]] static bool Dispose(RE::NiPointer<RE::NiRefObject>& a_object)
			{
				using Add_t = bool (*)(RE::NiPointer<RE::NiRefObject>&);
				static const REL::Relocation<Add_t> add{ RE::ID::NiObjectGarbage::Add };
				// The garbage refuses while it drains; other holders keep it alive.
				return add(a_object) || a_object->refCount > 2;
			}

			void PollPending()
			{
				if (_lists[static_cast<std::size_t>(List::kPending)].empty())
					return;
				const auto polled = _lists[static_cast<std::size_t>(List::kPending)];
				for (auto* geometry : polled) {
					const auto leaf = _leaves.find(geometry);
					const auto verdict = ClassifyLeaf(*geometry, _policy);
					if (verdict.kind == OccluderVerdictKind::kReject)
						Drop(leaf);
					else
						Settle(leaf->second, verdict);
				}
			}

			// Nodes above held cell roots: containers shared with the stock feed.
			void UpdateCoverage()
			{
				if (!std::exchange(_coverageDirty, false))
					return;
				_cellAncestors.clear();
				for (const auto& [root, cell] : _cellRoots) {
					for (const auto* node = root->parent; node && _cellAncestors.insert(node).second; node = node->parent) {}
				}
			}

			void Publish()
			{
				const auto kind = [&](OccluderVerdictKind a_kind) { return _kinds[static_cast<std::size_t>(a_kind)]; };
				g_stats.leaves.store(static_cast<std::uint32_t>(_leaves.size()), std::memory_order_relaxed);
				g_stats.records.store(_table.Used(), std::memory_order_relaxed);
				g_stats.giExtraRecords.store(_giExtraTable.Used(), std::memory_order_relaxed);
				g_stats.coreAlphaGroups.store(static_cast<std::uint32_t>(_alphaGroups.Active().size()), std::memory_order_relaxed);
				g_stats.giExtraAlphaGroups.store(static_cast<std::uint32_t>(_giExtraAlphaGroups.Active().size()), std::memory_order_relaxed);
				g_stats.fallback.store(kind(OccluderVerdictKind::kFallback), std::memory_order_relaxed);
				g_stats.engineOnly.store(kind(OccluderVerdictKind::kEngineOnly), std::memory_order_relaxed);
				g_stats.pending.store(static_cast<std::uint32_t>(_lists[static_cast<std::size_t>(List::kPending)].size()), std::memory_order_relaxed);
				g_stats.refs.store(static_cast<std::uint32_t>(_byRef.size()), std::memory_order_relaxed);
				g_stats.cells.store(static_cast<std::uint32_t>(_cellRoots.size()), std::memory_order_relaxed);
				g_stats.releaseRetries.store(static_cast<std::uint32_t>(_releases.size()), std::memory_order_relaxed);
				auto& fallback = GetBatchStats().fallback;
				for (std::size_t i = 0; i < fallback.size(); ++i)
					fallback[i].store(_fallbacks[i], std::memory_order_relaxed);
			}

			void LogMismatch(const RE::BSGeometry& a_geometry, const Suspect& a_suspect) const
			{
				auto& geometry = const_cast<RE::BSGeometry&>(a_geometry);
				const auto leaf = _leaves.find(&geometry);
				const auto* ref = OwnerOf(geometry);
				// For a leaf the scene never held: where its own walk would stop now.
				const auto* cellRoot = CellRootAbove(geometry);
				bool reached = false;
				if (cellRoot)
					walk::ExpandBelow(geometry, cellRoot, [&](RE::BSGeometry&, const RE::NiAVObject*) { reached = true; });
				const auto verdict = ClassifyLeaf(geometry, _policy);
				L->warn("occluder scene {}: '{}' ref={:08X} held_ref={:08X} held_cell={:08X} checks={} attached={} in_cell={} walk_reaches={} registrable={} verdict={} reject={} renderer_data={}",
					a_suspect.missing ? "missing" : "extra", geometry.name.c_str(), ref ? ref->GetFormID() : 0,
					leaf != _leaves.end() ? leaf->second.ref : 0, leaf != _leaves.end() ? leaf->second.cell : 0, a_suspect.checks, geometry.parent != nullptr,
					cellRoot != nullptr, reached, walk::gate::Registrable(geometry), std::to_underlying(verdict.kind), std::to_underlying(verdict.reject), geometry.rendererData != nullptr);
			}

			LeafMap _leaves;
			// Indexes for drops; entries are checked against the leaf's owner.
			OwnerIndex _byRef;
			OwnerIndex _byCell;
			// Cell roots; they bound a reference walk.
			std::unordered_map<const RE::NiAVObject*, RE::TESFormID> _cellRoots;
			std::unordered_set<const RE::NiAVObject*> _cellAncestors;
			bool _coverageDirty = true;
			bool _frontEndDirty = false;
			std::uint64_t _lastHandledDetachGen = 0;
			std::array<std::vector<RE::BSGeometry*>, static_cast<std::size_t>(List::kCount)> _lists;
			std::array<std::uint32_t, static_cast<std::size_t>(OccluderVerdictKind::kEngineOnly) + 1> _kinds{};
			std::array<std::uint32_t, static_cast<std::size_t>(BatchFallback::kCount)> _fallbacks{};
			std::vector<RE::NiPointer<RE::NiRefObject>> _releases;
			std::vector<QueuedEvent> _deferred;
			SuspectMap _suspects;
			OccluderRecordTable _table;
			AlphaGroups _alphaGroups;
			OccluderRecordTable _giExtraTable;
			AlphaGroups _giExtraAlphaGroups;
			std::vector<RE::NiBound> _giDirtyBounds;
			bool _giFullRebuild = true;
			OccluderPolicy _policy;
			std::uint64_t _frame = 0;
			std::uint64_t _stamp = 0;
		};

		// Never destroyed: releasing held objects at exit would touch a dead engine.
		Scene& GetScene()
		{
			static auto* scene = new Scene;
			return *scene;
		}
	}

	std::vector<HookInstall> InstallOccluderSceneHooks()
	{
		static std::once_flag once;
		static std::vector<HookInstall> cached;
		std::call_once(once, [] {
			FrontEndSceneCuller::SetRefUnhideCallback([](const RE::TESObjectREFR* a_ref) {
				EnqueueRef(Event::kRef, true, a_ref);
			});
			cached = {
				InstallDetourHook<Set3DVerySimple_Hook>(RE::ID::TESObjectREFR::Set3DVerySimple, "TESObjectREFR::Set3DVerySimple"),
				InstallDetourHook<PerformCellNodeAttach_Hook>(RE::ID::TESObjectCELL::PerformCellNodeAttach, "TESObjectCELL::PerformCellNodeAttach"),
				InstallDetourHook<SetTransform_Hook<LocationTag>>(RE::ID::TESObjectREFR::SetLocationOnReference, "TESObjectREFR::SetLocationOnReference"),
				InstallDetourHook<SetTransform_Hook<AngleTag>>(RE::ID::TESObjectREFR::SetAngleOnReference, "TESObjectREFR::SetAngleOnReference")
			};
			for (auto& install : cached)
				install.required = false;
			g_hooked.store(std::ranges::all_of(cached, &HookInstall::installed), std::memory_order_release);
		});
		return cached;
	}

	void RegisterOccluderSceneSinks()
	{
		static std::once_flag once;
		std::call_once(once, [] {
			static CellSink sink;
			auto& source = RE::CellAttachDetachEventSource::CellAttachDetachEventSourceSingleton::GetSingleton().source;
			source.RegisterSink(&sink);
			g_sinked.store(true, std::memory_order_release);
			L->info("occluder scene sink CellAttachDetachEvent: registered");
		});
	}

	bool OccluderSceneActive() noexcept
	{
		return g_enabled.load(std::memory_order_acquire);
	}

	void SetOccluderSceneConsumer(OccluderSceneConsumer a_consumer, bool a_active) noexcept
	{
		const std::uint32_t bit = static_cast<std::uint32_t>(a_consumer);
		if (a_active) {
			g_consumers.fetch_or(bit, std::memory_order_acq_rel);
		} else {
			g_consumerMinRadius[ConsumerIndex(a_consumer)] = FLT_MAX;
			const std::uint32_t prev = g_consumers.fetch_and(~bit, std::memory_order_acq_rel);
			if ((prev & ~bit) == 0u) {
				g_activeSceneMinRadius = FLT_MAX;
				ClearOccluderScene();
			}
		}
	}

	void SyncOccluderSceneForConsumer(OccluderSceneConsumer a_consumer, const OccluderPolicy& a_policy)
	{
		g_consumers.fetch_or(static_cast<std::uint32_t>(a_consumer), std::memory_order_acq_rel);
		g_consumerMinRadius[ConsumerIndex(a_consumer)] = a_policy.minOccluderRadius;
		const float effectiveMinRadius = EffectiveConsumerMinRadius(a_policy.minOccluderRadius);
		const bool radiusTightened = effectiveMinRadius + 0.5f < g_activeSceneMinRadius;
		if (radiusTightened)
			g_rebuild.store(true, std::memory_order_relaxed);
		const std::uint64_t frame = cs::render::profiling::FrameSequence();
		if (!radiusTightened && g_enabled.load(std::memory_order_acquire) && g_lastSyncedFrame.load(std::memory_order_relaxed) == frame && frame != 0u)
			return;
		OccluderPolicy merged = a_policy;
		merged.minOccluderRadius = effectiveMinRadius;
		g_activeSceneMinRadius = effectiveMinRadius;
		SyncOccluderScene(merged);
		g_lastSyncedFrame.store(frame, std::memory_order_relaxed);
	}

	void SyncOccluderScene(const OccluderPolicy& a_policy)
	{
		if (!g_hooked.load(std::memory_order_acquire) || !g_sinked.load(std::memory_order_acquire) || !OccluderBatchReady())
			return;
		g_enabled.store(true, std::memory_order_release);
		GetScene().Sync(a_policy);
	}

	void ClearOccluderScene()
	{
		if (!g_enabled.exchange(false, std::memory_order_acq_rel)) {
			GetScene().RetryReleases();
			return;
		}
		{
			const std::scoped_lock lock{ g_queueMutex };
			g_queue.clear();
		}
		g_lastSyncedFrame.store(0u, std::memory_order_relaxed);
		g_rebuild.store(true, std::memory_order_relaxed);
		GetScene().Clear();
	}

	void ConsumeOccluderSceneDirty(bool& a_fullRebuild, std::vector<RE::NiBound>& a_dirtyBounds)
	{
		GetScene().ConsumeDirty(a_fullRebuild, a_dirtyBounds);
		std::vector<RE::NiBound> external;
		{
			const std::scoped_lock lock{ g_externalDirtyMutex };
			external.swap(g_externalDirtyBounds);
		}
		if (!a_fullRebuild && !external.empty()) {
			a_dirtyBounds.insert(a_dirtyBounds.end(), external.begin(), external.end());
		}
	}

	void NoteOccluderSceneDirtyBound(const RE::NiBound& a_bound)
	{
		if (!(a_bound.fRadius > 0.0f))
			return;
		const std::scoped_lock lock{ g_externalDirtyMutex };
		if (g_externalDirtyBounds.size() < 1024u) {
			g_externalDirtyBounds.push_back(a_bound);
		}
	}

	void VoxelizeOccluderScene(
		const VoxelRegionDraw& a_region,
		bool a_includeExtraStatic,
		ID3D11UnorderedAccessView* a_solidBrickUAV,
		ID3D11UnorderedAccessView* a_foliageBrickUAV)
	{
		if (!OccluderSceneActive())
			return;
		GetScene().Voxelize(a_region, a_includeExtraStatic, a_solidBrickUAV, a_foliageBrickUAV);
	}

	void DrawOccluderSceneForGiSun(
		ID3D11DepthStencilView* a_target,
		const SunShadowDraw& a_draw,
		bool a_includeExtraStatic)
	{
		if (!OccluderSceneActive())
			return;
		GetScene().DrawGiSunShadow(a_target, a_draw, a_includeExtraStatic);
	}

	OccluderSceneGiStats GetOccluderSceneGiStats() noexcept
	{
		return {
			.cells = g_stats.cells.load(std::memory_order_relaxed),
			.leaves = g_stats.leaves.load(std::memory_order_relaxed),
			.coreRecords = g_stats.records.load(std::memory_order_relaxed),
			.extraRecords = g_stats.giExtraRecords.load(std::memory_order_relaxed),
			.coreAlphaGroups = g_stats.coreAlphaGroups.load(std::memory_order_relaxed),
			.extraAlphaGroups = g_stats.giExtraAlphaGroups.load(std::memory_order_relaxed)
		};
	}

	void RequestOccluderSceneRebuild() noexcept
	{
		g_rebuild.store(true, std::memory_order_relaxed);
	}

	void FeedOccluderScene(const OrthoFrustum& a_frustum, const OccluderPolicy& a_policy, const std::function<void(RE::BSGeometry&)>& a_feed)
	{
		GetScene().Feed(a_frustum, a_policy, a_feed);
	}

	OccluderSceneCoverage OccluderSceneCoverageOf(const RE::NiAVObject& a_node)
	{
		return GetScene().CoverageOf(a_node);
	}

	void DrawOccluderScene(
		const OrthoFrustum& a_frustum,
		const OccluderPolicy& a_policy,
		ID3D11DepthStencilView* a_target,
		std::uint32_t a_extent)
	{
		GetScene().Draw(a_frustum, a_policy, a_target, a_extent);
	}

	void CheckOccluderScene(
		std::span<const RE::NiPointer<RE::BSGeometry>> a_reached,
		std::span<const RE::NiPointer<RE::BSGeometry>> a_fed,
		const OrthoFrustum& a_frustum,
		const OccluderPolicy& a_policy)
	{
		GetScene().Check(a_reached, a_fed, a_frustum, a_policy);
	}

	void CollectOccluderSceneTelemetry(telemetry::Sink& a_sink)
	{
		const auto count = [](const auto& a_value) { return static_cast<std::uint64_t>(a_value.load(std::memory_order_relaxed)); };
		a_sink
			.Field("scene_leaves", count(g_stats.leaves))
			.Field("scene_records", count(g_stats.records))
			.Field("scene_fallback", count(g_stats.fallback))
			.Field("scene_engine_only", count(g_stats.engineOnly))
			.Field("scene_pending", count(g_stats.pending))
			.Field("scene_refs", count(g_stats.refs))
			.Field("scene_cells", count(g_stats.cells))
			.Field("scene_release_retries", count(g_stats.releaseRetries))
			.Field("scene_overflows", count(g_stats.overflows))
			.Field("set_extra", count(g_stats.setExtra))
			.Field("set_missing", count(g_stats.setMissing))
			.Field("set_extra_transient", count(g_stats.setExtraTransient))
			.Field("set_missing_transient", count(g_stats.setMissingTransient))
			.Field("set_fed_missing", count(g_stats.setFedMissing))
			.Field("set_outside_cells", count(g_stats.setOutside));
	}

	OccluderRecordTable* GetOccluderSceneRecordTable() noexcept
	{
		return OccluderSceneActive() ? &GetScene().RecordTable() : nullptr;
	}

	std::span<const BatchAlphaGroup> GetOccluderSceneAlphaGroups() noexcept
	{
		return OccluderSceneActive() ? GetScene().ActiveAlphaGroups() : std::span<const BatchAlphaGroup>{};
	}

	OccluderRecordTable* GetOccluderSceneExtraTable() noexcept
	{
		return OccluderSceneActive() ? &GetScene().ExtraTable() : nullptr;
	}

	void ForEachOccluderSceneExtraLeaf(const std::function<void(const OccluderExtraLeafInfo&)>& a_fn)
	{
		if (OccluderSceneActive()) {
			GetScene().ForEachExtraLeaf(a_fn);
		}
	}
}
