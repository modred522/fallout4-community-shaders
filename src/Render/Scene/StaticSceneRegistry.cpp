#include "Render/Scene/StaticSceneRegistry.h"

#include "Log.h"
#include "Render/Annotation.h"
#include "Render/Engine.h"
#include "Render/Occlusion/OccluderClassify.h"
#include "Render/Occlusion/OccluderScene.h"
#include "Utils/CSBuffer.h"

#include <RE/B/BSFadeNode.h>
#include <RE/B/BSGeometry.h>
#include <RE/B/BSLightingShaderProperty.h>
#include <RE/B/BSShaderAccumulator.h>
#include <RE/B/BSShadowDirectionalLight.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace cs::engine
{
	namespace
	{
		auto* L = cs::log::Get("cs.render.scene.registry");

		constexpr std::uint32_t kMinMaskWords = 2048u;  // 65,536 slots = 8 KiB
		constexpr std::size_t kMaxDirtyBounds = 1024u;

		struct SnapshotEntry
		{
			const RE::BSGeometry* key = nullptr;
			std::uint32_t slot = 0;
			std::uint8_t flags = 0;
			mutable std::atomic<std::uint8_t> evicted{ 0 };
			RE::NiTransform bakedWorld{};
			RE::NiBound worldBound{};
		};

		struct ResidencySnapshot
		{
			std::unique_ptr<SnapshotEntry[]> table;
			std::size_t mask = 0;
			std::uint32_t residentCount = 0;
			std::uint32_t shadowEligibleCount = 0;
			std::uint32_t zPrepassEligibleCount = 0;
			std::uint32_t gBufferEligibleCount = 0;

			[[nodiscard]] static std::size_t HashPtr(const RE::BSGeometry* a_ptr) noexcept
			{
				auto v = reinterpret_cast<std::uintptr_t>(a_ptr);
				v ^= v >> 33;
				v *= 0xff51afd7ed558ccdULL;
				v ^= v >> 33;
				v *= 0xc4ceb9fe1a85ec53ULL;
				v ^= v >> 33;
				return static_cast<std::size_t>(v);
			}

			[[nodiscard]] const SnapshotEntry* Find(const RE::BSGeometry* a_ptr) const noexcept
			{
				if (!a_ptr || !table)
					return nullptr;
				std::size_t idx = HashPtr(a_ptr) & mask;
				for (;;) {
					const auto& entry = table[idx];
					if (entry.key == a_ptr)
						return &entry;
					if (!entry.key)
						return nullptr;
					idx = (idx + 1u) & mask;
				}
			}
		};

		struct SlotRecord
		{
			const RE::BSGeometry* geometry = nullptr;
			std::uint32_t slot = 0;
			std::uint32_t group = 0;
			std::uint32_t indexCount = 0;
			std::uint8_t flags = 0;
			RE::NiTransform bakedWorld{};
			RE::NiBound worldBound{};
		};

		struct RegistryState
		{
			std::atomic<bool> suppressZPrepass{ false };
			std::atomic<bool> suppressSunShadows{ false };
			std::atomic<bool> suppressGBuffer{ false };
			std::atomic<StaticSceneRegistry::ActorFarShadowSuppressPredicate> actorFarShadowSuppressor{ nullptr };
			std::atomic<StaticSceneRegistry::PhysicsSceneEventSink> physicsSceneEventSink{ nullptr };

			StaticSceneRegistry::SlotUpsertCallback onUpsert;
			StaticSceneRegistry::SlotReleaseCallback onRelease;
			StaticSceneRegistry::SceneClearCallback onClear;
			StaticSceneRegistry::GBufferUpsertCallback onGBufferUpsert;
			StaticSceneRegistry::SlotReleaseCallback onGBufferRelease;
			StaticSceneRegistry::SceneClearCallback onGBufferClear;
			StaticSceneRegistry::SlotUpsertCallback onRayTracingUpsert;
			StaticSceneRegistry::SlotReleaseCallback onRayTracingRelease;
			StaticSceneRegistry::SceneClearCallback onRayTracingClear;

			// Render-thread owned canonical slot table.
			std::vector<SlotRecord> slots;
			bool snapshotDirty = false;

			// Lock-free published snapshot (kept alive in retired pool for 2 syncs to avoid UAF on concurrent readers).
			std::atomic<const ResidencySnapshot*> published{ nullptr };
			std::unique_ptr<ResidencySnapshot> currentSnapshot;
			std::unique_ptr<ResidencySnapshot> previousSnapshot;

			// GPU 1-bit active mask (word[slot >> 5] & (1u << (slot & 31))).
			std::vector<std::uint32_t> maskWords;
			std::unique_ptr<buffer::StructuredBuffer> maskBuffer;
			std::uint32_t maskCapacityWords = 0;
			bool maskDirty = false;

			// Evictions detected on render/cull threads during TrySuppress, drained on render thread.
			std::mutex evictionMutex;
			std::vector<std::uint32_t> pendingEvictions;
			std::vector<RE::NiBound> shadowDirtyBounds;
			bool shadowFullRebuild = true;

			std::atomic<std::uint64_t> zPrepassSuppressed{ 0 };
			std::atomic<std::uint64_t> sunShadowSuppressed{ 0 };
			std::atomic<std::uint64_t> gBufferSuppressed{ 0 };
			std::atomic<std::uint64_t> lastZPrepassSuppressed{ 0 };
			std::atomic<std::uint64_t> lastSunShadowSuppressed{ 0 };
			std::atomic<std::uint64_t> lastGBufferSuppressed{ 0 };
			std::atomic<std::uint64_t> driftEvictions{ 0 };
		};

		RegistryState& GetState()
		{
			static auto* state = new RegistryState;
			return *state;
		}

		[[nodiscard]] bool TransformDrifted(const RE::NiTransform& a_baked, const RE::NiTransform& a_live) noexcept
		{
			constexpr float kPosEps = 1e-2f;
			constexpr float kScaleEps = 1e-3f;
			constexpr float kRotEps = 1e-3f;
			if (std::fabs(a_baked.translate.x - a_live.translate.x) > kPosEps ||
				std::fabs(a_baked.translate.y - a_live.translate.y) > kPosEps ||
				std::fabs(a_baked.translate.z - a_live.translate.z) > kPosEps ||
				std::fabs(a_baked.scale - a_live.scale) > kScaleEps) {
				return true;
			}
			for (int r = 0; r < 3; ++r) {
				if (std::fabs(a_baked.rotate.entry[r].x - a_live.rotate.entry[r].x) > kRotEps ||
					std::fabs(a_baked.rotate.entry[r].y - a_live.rotate.entry[r].y) > kRotEps ||
					std::fabs(a_baked.rotate.entry[r].z - a_live.rotate.entry[r].z) > kRotEps) {
					return true;
				}
			}
			return false;
		}

		void NoteShadowDirtyLocked(RegistryState& a_state, const RE::NiBound& a_bound)
		{
			if (a_state.shadowFullRebuild || !(a_bound.fRadius > 0.0f))
				return;
			if (a_state.shadowDirtyBounds.size() >= kMaxDirtyBounds) {
				a_state.shadowDirtyBounds.clear();
				a_state.shadowFullRebuild = true;
				return;
			}
			a_state.shadowDirtyBounds.push_back(a_bound);
		}

		void SetMaskBit(RegistryState& a_state, std::uint32_t a_slot, bool a_active)
		{
			const std::uint32_t wordIdx = a_slot >> 5u;
			if (wordIdx >= a_state.maskWords.size()) {
				a_state.maskWords.resize(std::max<std::size_t>(kMinMaskWords, std::bit_ceil(static_cast<std::size_t>(wordIdx) + 1u)), 0u);
			}
			const std::uint32_t bit = 1u << (a_slot & 31u);
			const std::uint32_t prev = a_state.maskWords[wordIdx];
			const std::uint32_t next = a_active ? (prev | bit) : (prev & ~bit);
			if (next != prev) {
				a_state.maskWords[wordIdx] = next;
				a_state.maskDirty = true;
			}
		}

		void RecordEviction(RegistryState& a_state, const SnapshotEntry& a_entry) noexcept
		{
			if (a_entry.evicted.exchange(1u, std::memory_order_acq_rel) == 0u) {
				a_state.driftEvictions.fetch_add(1u, std::memory_order_relaxed);
				{
					std::scoped_lock lock(a_state.evictionMutex);
					a_state.pendingEvictions.push_back(a_entry.slot);
					NoteShadowDirtyLocked(a_state, a_entry.worldBound);
				}
				// 4-end sync: also invalidate GI voxel bricks on runtime transform drift.
				NoteOccluderSceneDirtyBound(a_entry.worldBound);
			}
		}

		[[nodiscard]] bool IsMainSunCascadeAccumulator(const RE::BSShaderAccumulator& a_accumulator) noexcept
		{
			const auto* scene = GetWorldShadowSceneNode();
			const auto* sunLight = scene ? scene->directionalShadowLight : nullptr;
			if (!sunLight || !sunLight->shadowMapData || sunLight->shadowMapCount == 0u) {
				return false;
			}
			for (std::uint32_t c = 0u; c < sunLight->shadowMapCount; ++c) {
				if (sunLight->shadowMapData[c].accumulator == &a_accumulator)
					return true;
			}
			return false;
		}
	}

	void StaticSceneRegistry::SetCallbacks(
		SlotUpsertCallback a_onUpsert,
		SlotReleaseCallback a_onRelease,
		SceneClearCallback a_onClear)
	{
		auto& st = GetState();
		st.onUpsert = std::move(a_onUpsert);
		st.onRelease = std::move(a_onRelease);
		st.onClear = std::move(a_onClear);
	}

	void StaticSceneRegistry::SetGBufferCallbacks(
		GBufferUpsertCallback a_onUpsert,
		SlotReleaseCallback a_onRelease,
		SceneClearCallback a_onClear)
	{
		auto& st = GetState();
		st.onGBufferUpsert = std::move(a_onUpsert);
		st.onGBufferRelease = std::move(a_onRelease);
		st.onGBufferClear = std::move(a_onClear);
	}

	void StaticSceneRegistry::SetRayTracingCallbacks(
		SlotUpsertCallback a_onUpsert,
		SlotReleaseCallback a_onRelease,
		SceneClearCallback a_onClear)
	{
		auto& st = GetState();
		st.onRayTracingUpsert = std::move(a_onUpsert);
		st.onRayTracingRelease = std::move(a_onRelease);
		st.onRayTracingClear = std::move(a_onClear);
	}

	void StaticSceneRegistry::ForEachResidentSlot(const std::function<void(const StaticSlotNotification&)>& a_fn)
	{
		if (!a_fn)
			return;
		const auto& st = GetState();
		for (const auto& rec : st.slots) {
			if (!rec.geometry)
				continue;
			a_fn(StaticSlotNotification{
				.geometry = rec.geometry,
				.slot = rec.slot,
				.group = rec.group,
				.indexCount = rec.indexCount,
				.flags = rec.flags,
				.bakedWorld = rec.bakedWorld,
				.worldBound = rec.worldBound });
		}
	}

	void StaticSceneRegistry::SetSuppressZPrepass(bool a_enabled) noexcept
	{
		GetState().suppressZPrepass.store(a_enabled, std::memory_order_release);
	}

	void StaticSceneRegistry::SetSuppressSunShadows(bool a_enabled) noexcept
	{
		GetState().suppressSunShadows.store(a_enabled, std::memory_order_release);
	}

	void StaticSceneRegistry::SetSuppressGBuffer(bool a_enabled) noexcept
	{
		GetState().suppressGBuffer.store(a_enabled, std::memory_order_release);
	}

	bool StaticSceneRegistry::IsSuppressZPrepassEnabled() noexcept
	{
		return GetState().suppressZPrepass.load(std::memory_order_acquire);
	}

	bool StaticSceneRegistry::IsSuppressSunShadowsEnabled() noexcept
	{
		return GetState().suppressSunShadows.load(std::memory_order_acquire);
	}

	bool StaticSceneRegistry::IsSuppressGBufferEnabled() noexcept
	{
		return GetState().suppressGBuffer.load(std::memory_order_acquire);
	}

	void StaticSceneRegistry::OnSlotUpsert(const StaticSlotNotification& a_info)
	{
		auto& st = GetState();
		if (a_info.slot >= st.slots.size())
			st.slots.resize(static_cast<std::size_t>(a_info.slot) + 1u);

		StaticSlotNotification resolved = a_info;
		if ((resolved.flags & kStaticFlagGBufferEligible) != 0u) {
			if (st.onGBufferUpsert) {
				if (!st.onGBufferUpsert(resolved))
					resolved.flags &= static_cast<std::uint8_t>(~kStaticFlagGBufferEligible);
			} else {
				resolved.flags &= static_cast<std::uint8_t>(~kStaticFlagGBufferEligible);
			}
		} else if (st.onGBufferRelease) {
			st.onGBufferRelease(resolved.slot);
		}

		auto& rec = st.slots[resolved.slot];
		const bool hadPrev = rec.geometry != nullptr;
		const RE::NiBound prevBound = rec.worldBound;
		rec.geometry = resolved.geometry;
		rec.slot = resolved.slot;
		rec.group = resolved.group;
		rec.indexCount = resolved.indexCount;
		rec.flags = resolved.flags;
		rec.bakedWorld = resolved.bakedWorld;
		rec.worldBound = resolved.worldBound;
		SetMaskBit(st, resolved.slot, resolved.geometry != nullptr);
		st.snapshotDirty = true;
		{
			std::scoped_lock lock(st.evictionMutex);
			if (hadPrev)
				NoteShadowDirtyLocked(st, prevBound);
			NoteShadowDirtyLocked(st, resolved.worldBound);
		}
		if (st.onUpsert)
			st.onUpsert(resolved);
		if (st.onRayTracingUpsert)
			st.onRayTracingUpsert(resolved);
	}

	void StaticSceneRegistry::OnSlotRelease(std::uint32_t a_slot, const RE::NiBound& a_prevBound)
	{
		auto& st = GetState();
		if (a_slot < st.slots.size()) {
			st.slots[a_slot] = {};
		}
		SetMaskBit(st, a_slot, false);
		st.snapshotDirty = true;
		{
			std::scoped_lock lock(st.evictionMutex);
			NoteShadowDirtyLocked(st, a_prevBound);
		}
		if (st.onGBufferRelease)
			st.onGBufferRelease(a_slot);
		if (st.onRelease)
			st.onRelease(a_slot);
		if (st.onRayTracingRelease)
			st.onRayTracingRelease(a_slot);
	}

	void StaticSceneRegistry::OnSceneClear()
	{
		auto& st = GetState();
		st.slots.clear();
		std::ranges::fill(st.maskWords, 0u);
		st.maskDirty = true;
		st.snapshotDirty = true;
		{
			std::scoped_lock lock(st.evictionMutex);
			st.pendingEvictions.clear();
			st.shadowDirtyBounds.clear();
			st.shadowFullRebuild = true;
		}
		st.published.store(nullptr, std::memory_order_release);
		st.previousSnapshot = std::move(st.currentSnapshot);
		if (st.onGBufferClear)
			st.onGBufferClear();
		if (st.onClear)
			st.onClear();
		if (st.onRayTracingClear)
			st.onRayTracingClear();
	}

	bool StaticSceneRegistry::PublishSnapshot()
	{
		auto& st = GetState();

		// Drain any drift evictions triggered since last sync.
		std::vector<std::uint32_t> evicted;
		{
			std::scoped_lock lock(st.evictionMutex);
			evicted.swap(st.pendingEvictions);
		}
		for (const auto slot : evicted) {
			if (slot < st.slots.size() && st.slots[slot].geometry) {
				SetMaskBit(st, slot, false);
				st.slots[slot] = {};
				st.snapshotDirty = true;
				if (st.onGBufferRelease)
					st.onGBufferRelease(slot);
				if (st.onRelease)
					st.onRelease(slot);
				if (st.onRayTracingRelease)
					st.onRayTracingRelease(slot);
			}
		}

		if (!st.snapshotDirty)
			return false;
		st.snapshotDirty = false;

		std::uint32_t activeCount = 0;
		for (const auto& rec : st.slots) {
			if (rec.geometry)
				++activeCount;
		}
		if (activeCount == 0u) {
			st.published.store(nullptr, std::memory_order_release);
			st.previousSnapshot = std::move(st.currentSnapshot);
			return true;
		}

		const std::size_t capacity = std::max<std::size_t>(1024u, std::bit_ceil(static_cast<std::size_t>(activeCount) * 2u));
		auto next = std::make_unique<ResidencySnapshot>();
		next->table = std::make_unique<SnapshotEntry[]>(capacity);
		next->mask = capacity - 1u;

		for (const auto& rec : st.slots) {
			if (!rec.geometry)
				continue;
			std::size_t idx = ResidencySnapshot::HashPtr(rec.geometry) & next->mask;
			while (next->table[idx].key)
				idx = (idx + 1u) & next->mask;
			auto& dst = next->table[idx];
			dst.key = rec.geometry;
			dst.slot = rec.slot;
			dst.flags = rec.flags;
			dst.evicted.store(0u, std::memory_order_relaxed);
			dst.bakedWorld = rec.bakedWorld;
			dst.worldBound = rec.worldBound;
			++next->residentCount;
			if (rec.flags & kStaticFlagCastShadows)
				++next->shadowEligibleCount;
			if (rec.flags & kStaticFlagZPrepassEligible)
				++next->zPrepassEligibleCount;
			if (rec.flags & kStaticFlagGBufferEligible)
				++next->gBufferEligibleCount;
		}

		st.published.store(next.get(), std::memory_order_release);
		st.previousSnapshot = std::move(st.currentSnapshot);
		st.currentSnapshot = std::move(next);
		return true;
	}

	bool StaticSceneRegistry::TrySuppressForZPrepass(const RE::BSGeometry& a_geometry) noexcept
	{
		auto& st = GetState();
		if (!st.suppressZPrepass.load(std::memory_order_acquire))
			return false;
		const auto* snap = st.published.load(std::memory_order_acquire);
		if (!snap)
			return false;
		const auto* entry = snap->Find(&a_geometry);
		if (!entry || !(entry->flags & kStaticFlagZPrepassEligible))
			return false;
		if (entry->evicted.load(std::memory_order_acquire) != 0u)
			return false;
		if (a_geometry.GetAppCulled() || TransformDrifted(entry->bakedWorld, a_geometry.world)) {
			RecordEviction(st, *entry);
			return false;
		}
		if (st.zPrepassSuppressed.fetch_add(1u, std::memory_order_relaxed) == 0u) {
			static bool s_logged = false;
			if (!s_logged) {
				s_logged = true;
				L->info("StaticSceneRegistry: World Z-Prepass suppression active (first suppressed '{}').", a_geometry.name.c_str());
			}
		}
		return true;
	}

	bool StaticSceneRegistry::TrySuppressForSunShadow(
		const RE::BSLightingShaderProperty& a_property,
		const RE::BSGeometry& a_geometry,
		const RE::BSShaderAccumulator& a_accumulator) noexcept
	{
		auto& st = GetState();
		if (!st.suppressSunShadows.load(std::memory_order_acquire))
			return false;
		if (!IsMainSunCascadeAccumulator(a_accumulator))
			return false;
		if (a_property.flags.none(RE::BSShaderProperty::EShaderPropertyFlag::kCastShadows))
			return false;
		const auto* snap = st.published.load(std::memory_order_acquire);
		if (!snap)
			return false;
		const auto* entry = snap->Find(&a_geometry);
		if (!entry || !(entry->flags & kStaticFlagCastShadows))
			return false;
		if (entry->evicted.load(std::memory_order_acquire) != 0u)
			return false;
		if (a_geometry.GetAppCulled() || TransformDrifted(entry->bakedWorld, a_geometry.world)) {
			RecordEviction(st, *entry);
			return false;
		}
		if (st.sunShadowSuppressed.fetch_add(1u, std::memory_order_relaxed) == 0u) {
			static bool s_logged = false;
			if (!s_logged) {
				s_logged = true;
				L->info("StaticSceneRegistry: Sun Shadow suppression active (first suppressed '{}', renderMode={}).",
					a_geometry.name.c_str(), static_cast<std::uint32_t>(a_accumulator.renderMode));
			}
		}
		return true;
	}

	bool StaticSceneRegistry::TrySuppressForGBuffer(
		const RE::BSLightingShaderProperty& a_property,
		const RE::BSGeometry& a_geometry,
		const RE::BSShaderAccumulator& a_accumulator) noexcept
	{
		auto& st = GetState();
		if (!st.suppressGBuffer.load(std::memory_order_acquire))
			return false;
		if (a_accumulator.firstPerson || !IsWorldAccumulator(&a_accumulator))
			return false;
		const auto* snap = st.published.load(std::memory_order_acquire);
		if (!snap)
			return false;
		const auto* entry = snap->Find(&a_geometry);
		if (!entry || !(entry->flags & kStaticFlagGBufferEligible))
			return false;
		if (entry->evicted.load(std::memory_order_acquire) != 0u)
			return false;
		// Runtime safety checks: evict immediately if culled, moved/grabbed, actively fading, or effect-overlaid.
		// Note: lodFade == 0.0f is the untouched default on non-fading statics; only (0, 1) is an active fade!
		const bool activeLodFade = (a_property.lodFade > 0.001f && a_property.lodFade < 0.999f) ||
		                           (a_property.fadeNode != nullptr && a_property.fadeNode->currentFade > 0.001f && a_property.fadeNode->currentFade < 0.999f);
		if (a_geometry.GetAppCulled() ||
			a_property.alpha < 0.999f ||
			activeLodFade ||
			GetLightingStencilRef(a_property) != 0u ||
			a_property.effectData != nullptr ||
			TransformDrifted(entry->bakedWorld, a_geometry.world)) {
			RecordEviction(st, *entry);
			return false;
		}
		if (st.gBufferSuppressed.fetch_add(1u, std::memory_order_relaxed) == 0u) {
			static bool s_logged = false;
			if (!s_logged) {
				s_logged = true;
				L->info("StaticSceneRegistry: G-Buffer suppression active (first suppressed '{}').", a_geometry.name.c_str());
			}
		}
		return true;
	}

	bool StaticSceneRegistry::IsGeometryFullyCovered(const RE::BSGeometry& a_geometry, bool a_needsShadow) noexcept
	{
		const auto* snap = GetState().published.load(std::memory_order_acquire);
		if (!snap)
			return false;
		const auto* entry = snap->Find(&a_geometry);
		if (!entry || entry->evicted.load(std::memory_order_acquire) != 0u)
			return false;
		if ((entry->flags & kStaticFlagGBufferEligible) == 0u)
			return false;
		if (a_needsShadow && (entry->flags & kStaticFlagCastShadows) == 0u)
			return false;
		return true;
	}

	void StaticSceneRegistry::EvictGeometryImmediate(const RE::BSGeometry* a_geometry) noexcept
	{
		if (!a_geometry)
			return;
		auto& st = GetState();
		const auto* snap = st.published.load(std::memory_order_acquire);
		if (!snap)
			return;
		if (const auto* entry = snap->Find(a_geometry)) {
			RecordEviction(st, *entry);
		}
	}

	void StaticSceneRegistry::SetActorFarShadowSuppressor(ActorFarShadowSuppressPredicate a_predicate) noexcept
	{
		GetState().actorFarShadowSuppressor.store(a_predicate, std::memory_order_release);
	}

	bool StaticSceneRegistry::TrySuppressActorFarShadow(
		const RE::BSGeometry& a_geometry,
		const RE::BSShaderAccumulator& a_accumulator) noexcept
	{
		if (const auto fn = GetState().actorFarShadowSuppressor.load(std::memory_order_acquire))
			return fn(a_geometry, a_accumulator);
		return false;
	}

	void StaticSceneRegistry::FlushActiveMask(ID3D11DeviceContext* a_context)
	{
		auto& st = GetState();
		if (!a_context)
			return;
		// Drain pending evictions immediately so GPU ClusterCull sees cleared bits this very frame!
		{
			std::vector<std::uint32_t> evicted;
			{
				std::scoped_lock lock(st.evictionMutex);
				evicted.swap(st.pendingEvictions);
			}
			for (const auto slot : evicted) {
				SetMaskBit(st, slot, false);
				if (slot < st.slots.size())
					st.slots[slot] = {};
				st.snapshotDirty = true;
				if (st.onGBufferRelease)
					st.onGBufferRelease(slot);
				if (st.onRelease)
					st.onRelease(slot);
				if (st.onRayTracingRelease)
					st.onRayTracingRelease(slot);
			}
		}

		if (st.maskWords.empty())
			st.maskWords.resize(kMinMaskWords, 0u);
		const auto neededWords = static_cast<std::uint32_t>(st.maskWords.size());
		if (!st.maskBuffer || neededWords > st.maskCapacityWords) {
			st.maskCapacityWords = std::max(kMinMaskWords, std::bit_ceil(neededWords));
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = st.maskCapacityWords * sizeof(std::uint32_t);
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = sizeof(std::uint32_t);
			st.maskBuffer = std::make_unique<buffer::StructuredBuffer>(desc, st.maskCapacityWords);
			st.maskBuffer->CreateSRV();
			st.maskBuffer->SetName("SceneEngine/InstanceActiveMask");
			st.maskDirty = true;
		}
		if (st.maskDirty) {
			const D3D11_BOX box{ 0u, 0u, 0u, neededWords * static_cast<UINT>(sizeof(std::uint32_t)), 1u, 1u };
			a_context->UpdateSubresource(st.maskBuffer->Resource(), 0u, &box, st.maskWords.data(), 0u, 0u);
			st.maskDirty = false;
		}
	}

	ID3D11ShaderResourceView* StaticSceneRegistry::ActiveMaskSRV() noexcept
	{
		const auto& st = GetState();
		return st.maskBuffer ? st.maskBuffer->SRV() : nullptr;
	}

	void StaticSceneRegistry::ConsumeShadowDirty(bool& a_fullRebuild, std::vector<RE::NiBound>& a_dirtyBounds)
	{
		auto& st = GetState();
		std::scoped_lock lock(st.evictionMutex);
		a_fullRebuild = std::exchange(st.shadowFullRebuild, false);
		a_dirtyBounds.swap(st.shadowDirtyBounds);
		st.shadowDirtyBounds.clear();
	}

	void StaticSceneRegistry::NoteExternalShadowDirty(const RE::NiBound& a_bound)
	{
		auto& st = GetState();
		std::scoped_lock lock(st.evictionMutex);
		NoteShadowDirtyLocked(st, a_bound);
	}

	void StaticSceneRegistry::SetPhysicsSceneEventSink(PhysicsSceneEventSink a_sink) noexcept
	{
		GetState().physicsSceneEventSink.store(a_sink, std::memory_order_release);
	}

	void StaticSceneRegistry::NotifySceneEvent(SceneEventKind a_kind, bool a_attach, std::uint32_t a_formId) noexcept
	{
		if (const auto sink = GetState().physicsSceneEventSink.load(std::memory_order_acquire))
			sink(a_kind, a_attach, a_formId);
	}

	void StaticSceneRegistry::ResetFrameCounters() noexcept
	{
		auto& st = GetState();
		st.lastZPrepassSuppressed.store(st.zPrepassSuppressed.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
		st.lastSunShadowSuppressed.store(st.sunShadowSuppressed.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
		st.lastGBufferSuppressed.store(st.gBufferSuppressed.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
	}

	StaticRegistryStats StaticSceneRegistry::GetStats() noexcept
	{
		const auto& st = GetState();
		const auto* snap = st.published.load(std::memory_order_acquire);
		return {
			.residentSlots = snap ? snap->residentCount : 0u,
			.shadowEligibleSlots = snap ? snap->shadowEligibleCount : 0u,
			.zPrepassEligibleSlots = snap ? snap->zPrepassEligibleCount : 0u,
			.gBufferEligibleSlots = snap ? snap->gBufferEligibleCount : 0u,
			.zPrepassSuppressed = (std::max)(st.zPrepassSuppressed.load(std::memory_order_relaxed), st.lastZPrepassSuppressed.load(std::memory_order_relaxed)),
			.sunShadowSuppressed = (std::max)(st.sunShadowSuppressed.load(std::memory_order_relaxed), st.lastSunShadowSuppressed.load(std::memory_order_relaxed)),
			.gBufferSuppressed = (std::max)(st.gBufferSuppressed.load(std::memory_order_relaxed), st.lastGBufferSuppressed.load(std::memory_order_relaxed)),
			.driftEvictions = st.driftEvictions.load(std::memory_order_relaxed)
		};
	}
}
