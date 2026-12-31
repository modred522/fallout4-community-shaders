#include "HavokBatchOptimizer.h"

#include "Log.h"
#include "Render/HookRegistry.h"

#include <RE/A/Actor.h>
#include <RE/B/bhkWorld.h>
#include <RE/B/bhkWorldM.h>
#include <RE/E/EXTERIOR_DATA.h>
#include <RE/G/GridCellArray.h>
#include <RE/H/hknpWorld.h>
#include <RE/P/PlayerCharacter.h>
#include <RE/P/ProcessLists.h>
#include <RE/T/TES.h>
#include <RE/T/TESObjectCELL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cs::features::scene_engine
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.sceneengine.havok");

		constexpr std::size_t kBhkWorldUpdateVtableSlot = 0x28;
		constexpr std::uint32_t kOuterCellTickInterval = 15u;
		constexpr float kCellSizeUnits = 4096.0f;
		// Cell half-diagonal (~2,896 units) + 30 m (2,100 units) for player & combat NPCs;
		// own-cell clearance (~37 m = 2,600 units) for distant non-combat NPCs.
		constexpr float kPlayerCombatWakeRadiusSq = 5000.0f * 5000.0f;
		constexpr float kNonCombatNpcWakeRadiusSq = 2600.0f * 2600.0f;

		struct OptimizerState
		{
			std::atomic<bool> hooksInstalled{ false };
			std::atomic<bool> batchInsertEnabled{ false };
			std::atomic<bool> outerLazyEnabled{ false };
			std::atomic<std::uint64_t> batchedAddCalls{ 0 };
			std::atomic<std::uint32_t> sleptOuterCells{ 0 };
			std::atomic<std::uint32_t> sleptRagdolls{ 0 };
			std::atomic<float> lastUpdateMs{ 0.0f };
			std::atomic<float> peakUpdateMs{ 0.0f };
			std::atomic<HavokBatchOptimizer::PreWorldUpdateCallback> preStepCallback{ nullptr };

			std::uint32_t frameCounter = 0u;
			std::unordered_set<RE::TESFormID> sleptCellIds;

			// Synchronizes concurrent/recursive bhkWorld::m_additionMode batching across streaming & main threads.
			std::mutex addModeMutex;
			std::unordered_map<RE::bhkWorld*, std::uint32_t> activeBatchDepth;
		};

		OptimizerState& GetState() noexcept
		{
			static OptimizerState state;
			return state;
		}

		void RecordUpdateDurationMs(float a_ms) noexcept
		{
			auto& st = GetState();
			st.lastUpdateMs.store(a_ms, std::memory_order_relaxed);
			float prev = st.peakUpdateMs.load(std::memory_order_relaxed);
			while (a_ms > prev && !st.peakUpdateMs.compare_exchange_weak(prev, a_ms, std::memory_order_relaxed)) {}
		}

		struct BhkWorld_Update_Hook
		{
			static bool thunk(RE::bhkWorld* a_this, std::uint32_t a_updateFlags)
			{
				if (const auto cb = GetState().preStepCallback.load(std::memory_order_acquire))
					cb(a_this);
				const auto t0 = std::chrono::steady_clock::now();
				const bool res = func(a_this, a_updateFlags);
				const auto t1 = std::chrono::steady_clock::now();
				const float ms = std::chrono::duration<float, std::milli>(t1 - t0).count();
				RecordUpdateDurationMs(ms);
				return res;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BhkWorldM_Update_Hook
		{
			static bool thunk(RE::bhkWorld* a_this, std::uint32_t a_updateFlags)
			{
				if (const auto cb = GetState().preStepCallback.load(std::memory_order_acquire))
					cb(a_this);
				const auto t0 = std::chrono::steady_clock::now();
				const bool res = func(a_this, a_updateFlags);
				const auto t1 = std::chrono::steady_clock::now();
				const float ms = std::chrono::duration<float, std::milli>(t1 - t0).count();
				RecordUpdateDurationMs(ms);
				return res;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BhkWorld_AddObjects_Hook
		{
			static bool thunk(
				RE::bhkWorld* a_this,
				RE::NiAVObject* a_object,
				bool a_recurse,
				bool a_notify,
				std::uint32_t a_group,
				bool a_force,
				const RE::bhkIAddToWorld* a_addToWorld)
			{
				auto& st = GetState();
				// Only batch multi-body recursive tree insertions (cell/object attach bursts);
				// keep single-body non-recursive adds immediate (bullets, grabs, traps).
				bool enteredBatch = false;
				if (a_this && a_recurse && st.batchInsertEnabled.load(std::memory_order_acquire)) {
					std::scoped_lock lock(st.addModeMutex);
					auto& depth = st.activeBatchDepth[a_this];
					if (depth > 0u) {
						++depth;
						enteredBatch = true;
					} else if (a_this->m_additionMode == RE::hknpWorld::AdditionMode::kAddBodyNow) {
						a_this->m_additionMode = RE::hknpWorld::AdditionMode::kAddBodyInNextStep;
						depth = 1u;
						enteredBatch = true;
					}
				}
				if (enteredBatch) {
					struct BatchScopeGuard
					{
						OptimizerState& st;
						RE::bhkWorld* world;
						~BatchScopeGuard()
						{
							std::scoped_lock lock(st.addModeMutex);
							if (auto it = st.activeBatchDepth.find(world); it != st.activeBatchDepth.end()) {
								if (it->second <= 1u) {
									world->m_additionMode = RE::hknpWorld::AdditionMode::kAddBodyNow;
									st.activeBatchDepth.erase(it);
								} else {
									--it->second;
								}
							}
						}
					} guard{ st, a_this };
					const bool result = func(a_this, a_object, a_recurse, a_notify, a_group, a_force, a_addToWorld);
					st.batchedAddCalls.fetch_add(1u, std::memory_order_relaxed);
					return result;
				}
				return func(a_this, a_object, a_recurse, a_notify, a_group, a_force, a_addToWorld);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void SetCellDynamicPhysicsActive(RE::TESObjectCELL& a_cell, bool a_active) noexcept
		{
			if (auto* dyn = a_cell.GetChildNode(RE::TESObjectCELL::CELLNODE::kDynamic)) {
				RE::bhkWorld::Activate(dyn, a_active, /*a_recurse=*/true, /*a_force=*/false);
			}
			if (auto* smallObj = a_cell.GetChildNode(RE::TESObjectCELL::CELLNODE::kSmallObjects)) {
				RE::bhkWorld::Activate(smallObj, a_active, /*a_recurse=*/true, /*a_force=*/false);
			}
		}
	}

	HavokBatchOptimizer* HavokBatchOptimizer::GetSingleton() noexcept
	{
		static HavokBatchOptimizer instance;
		return &instance;
	}

	bool HavokBatchOptimizer::InstallHooks()
	{
		auto& st = GetState();
		if (st.hooksInstalled.load(std::memory_order_acquire))
			return true;

		static std::once_flag once;
		std::call_once(once, [&]() {
			stl::write_vfunc<kBhkWorldUpdateVtableSlot, BhkWorld_Update_Hook>(RE::VTABLE::bhkWorld[0]);
			stl::write_vfunc<kBhkWorldUpdateVtableSlot, BhkWorldM_Update_Hook>(RE::VTABLE::bhkWorldM[0]);
			const auto addHook = engine::InstallDetourHook<BhkWorld_AddObjects_Hook>(
				RE::ID::bhkWorld::AddObjects, "bhkWorld::AddObjects");
			const bool ok = (BhkWorld_Update_Hook::func.address() != 0 || BhkWorldM_Update_Hook::func.address() != 0) &&
			                addHook.installed;
			st.hooksInstalled.store(ok, std::memory_order_release);
			if (ok) {
				L->info("HavokBatchOptimizer: installed bhkWorld::Update (vslot 0x28) + bhkWorld::AddObjects batch hooks.");
			} else {
				L->warn("HavokBatchOptimizer: one or more hooks unavailable (addObjects={}); falling back safely.", addHook.installed);
			}
		});
		return st.hooksInstalled.load(std::memory_order_acquire);
	}

	void HavokBatchOptimizer::SetEnabled(bool a_batchInsert, bool a_outerCellLazySleep) noexcept
	{
		auto& st = GetState();
		st.batchInsertEnabled.store(a_batchInsert, std::memory_order_release);
		const bool wasOuter = st.outerLazyEnabled.exchange(a_outerCellLazySleep, std::memory_order_acq_rel);
		if (wasOuter && !a_outerCellLazySleep) {
			WakeAllSleptCells();
		}
	}

	void HavokBatchOptimizer::WakeAllSleptCells()
	{
		auto& st = GetState();
		if (st.sleptCellIds.empty())
			return;
		for (const auto formId : st.sleptCellIds) {
			if (auto* cell = RE::TESForm::GetFormByID<RE::TESObjectCELL>(formId); cell && cell->IsAttached()) {
				SetCellDynamicPhysicsActive(*cell, /*a_active=*/true);
			}
		}
		st.sleptCellIds.clear();
		st.sleptOuterCells.store(0u, std::memory_order_relaxed);
	}

	void HavokBatchOptimizer::OnFrameTick()
	{
		auto& st = GetState();
		if (!st.outerLazyEnabled.load(std::memory_order_acquire)) {
			if (!st.sleptCellIds.empty())
				WakeAllSleptCells();
			return;
		}
		if ((st.frameCounter++ % kOuterCellTickInterval) != 0u)
			return;

		const auto* tes = RE::TES::GetSingleton();
		const auto* grid = tes ? tes->gridCells : nullptr;
		if (!grid || grid->dimension < 5u || tes->interiorCell != nullptr) {
			if (!st.sleptCellIds.empty())
				WakeAllSleptCells();
			return;
		}

		// Collect safety zones around the player, combat NPCs (wide radius), and non-combat High-Process NPCs (own-cell radius).
		struct WakePoint
		{
			RE::NiPoint3 pos;
			float radiusSq;
		};
		std::vector<WakePoint> safetyPoints;
		safetyPoints.reserve(64u);
		if (const auto* player = RE::PlayerCharacter::GetSingleton()) {
			safetyPoints.push_back({ player->GetPosition(), kPlayerCombatWakeRadiusSq });
		}
		if (auto* lists = RE::ProcessLists::GetSingleton()) {
			for (const auto& handle : lists->highActorHandles) {
				if (const auto actor = handle.get(); actor && !actor->IsDead(true)) {
					const float rSq = actor->IsInCombat() ? kPlayerCombatWakeRadiusSq : kNonCombatNpcWakeRadiusSq;
					safetyPoints.push_back({ actor->GetPosition(), rSq });
				}
			}
		}
		if (safetyPoints.empty())
			return;

		const std::uint32_t dim = grid->dimension;
		const std::int32_t centerIdx = static_cast<std::int32_t>(dim / 2u);
		std::unordered_set<RE::TESFormID> nextSlept;

		for (std::uint32_t x = 0u; x < dim; ++x) {
			for (std::uint32_t y = 0u; y < dim; ++y) {
				auto* cell = grid->GetCell(x, y);
				if (!cell || !cell->IsAttached() || cell->IsInterior())
					continue;
				const auto formId = cell->GetFormID();
				const bool isOuterRing =
					std::abs(static_cast<std::int32_t>(x) - centerIdx) >= 2 ||
					std::abs(static_cast<std::int32_t>(y) - centerIdx) >= 2;
				if (!isOuterRing) {
					if (st.sleptCellIds.contains(formId))
						SetCellDynamicPhysicsActive(*cell, /*a_active=*/true);
					continue;
				}

				std::int32_t cellX = 0;
				std::int32_t cellY = 0;
				if (const auto* ext = cell->GetCoordinates()) {
					cellX = ext->cellX;
					cellY = ext->cellY;
				} else {
					cellX = cell->GetDataX();
					cellY = cell->GetDataY();
				}
				const float cx = (static_cast<float>(cellX) + 0.5f) * kCellSizeUnits;
				const float cy = (static_cast<float>(cellY) + 0.5f) * kCellSizeUnits;
				bool nearActiveEntity = false;
				for (const auto& pt : safetyPoints) {
					const float dx = cx - pt.pos.x;
					const float dy = cy - pt.pos.y;
					if (dx * dx + dy * dy <= pt.radiusSq) {
						nearActiveEntity = true;
						break;
					}
				}

				if (nearActiveEntity) {
					if (st.sleptCellIds.contains(formId))
						SetCellDynamicPhysicsActive(*cell, /*a_active=*/true);
				} else {
					if (!st.sleptCellIds.contains(formId))
						SetCellDynamicPhysicsActive(*cell, /*a_active=*/false);
					nextSlept.insert(formId);
				}
			}
		}

		// Cleanly wake any cell that rotated out of the slept set while still attached.
		for (const auto prevId : st.sleptCellIds) {
			if (!nextSlept.contains(prevId)) {
				if (auto* cell = RE::TESForm::GetFormByID<RE::TESObjectCELL>(prevId); cell && cell->IsAttached()) {
					SetCellDynamicPhysicsActive(*cell, /*a_active=*/true);
				}
			}
		}
		st.sleptCellIds = std::move(nextSlept);
		st.sleptOuterCells.store(static_cast<std::uint32_t>(st.sleptCellIds.size()), std::memory_order_relaxed);
	}

	void HavokBatchOptimizer::SetPreWorldUpdateCallback(PreWorldUpdateCallback a_callback) noexcept
	{
		GetState().preStepCallback.store(a_callback, std::memory_order_release);
	}

	void HavokBatchOptimizer::ResetPeakTiming() noexcept
	{
		GetState().peakUpdateMs.store(0.0f, std::memory_order_relaxed);
	}

	HavokOptimizerStats HavokBatchOptimizer::GetStats() const noexcept
	{
		const auto& st = GetState();
		return {
			.hooksInstalled = st.hooksInstalled.load(std::memory_order_relaxed),
			.batchedAddCalls = st.batchedAddCalls.load(std::memory_order_relaxed),
			.sleptOuterCells = st.sleptOuterCells.load(std::memory_order_relaxed),
			.sleptRagdolls = st.sleptRagdolls.load(std::memory_order_relaxed),
			.lastWorldUpdateMs = st.lastUpdateMs.load(std::memory_order_relaxed),
			.peakWorldUpdateMs = st.peakUpdateMs.load(std::memory_order_relaxed)
		};
	}
}
