#pragma once

#include <atomic>
#include <cstdint>

namespace RE
{
	class bhkWorld;
}

namespace cs::features::scene_engine
{
	struct HavokOptimizerStats
	{
		bool hooksInstalled = false;
		std::uint64_t batchedAddCalls = 0;
		std::uint32_t sleptOuterCells = 0;
		std::uint32_t sleptRagdolls = 0;
		float lastWorldUpdateMs = 0.0f;
		float peakWorldUpdateMs = 0.0f;
	};

	// Phase G2a Zero-Risk Havok hknp Optimizer:
	//   1. Deferred batch insertion via bhkWorld::m_additionMode (kAddBodyInNextStep) during recursive
	//      cell/3D attachment spikes, resolving broadphase insertions once per step instead of per-object.
	//   2. Outer-ring 16-cell lazy dynamic/clutter physics sleep (strictly gated by player + High-Process NPC
	//      safety zones; never disables static world ground/wall collision).
	//   3. Accurate bhkWorld::Update CPU timing telemetry (vtable slot 0x28, AE+OG cross-version).
	class HavokBatchOptimizer
	{
	public:
		static HavokBatchOptimizer* GetSingleton() noexcept;

		// Startup/Load only: installs vtable + CommonLibF4 ID hooks (no-op overhead when disabled).
		bool InstallHooks();

		// Master toggles (controlled by SceneEngine on main/render thread; default false -> 0.000 ms).
		void SetEnabled(bool a_batchInsert, bool a_outerCellLazySleep) noexcept;

		// Called once per frame on main thread (PreDeferredPrePass) to update outer-ring cell sleep zones.
		void OnFrameTick();

		// Phase G2b: registers a pre-step callback executed on the Havok physics thread right before bhkWorld::Update.
		using PreWorldUpdateCallback = void (*)(RE::bhkWorld*);
		void SetPreWorldUpdateCallback(PreWorldUpdateCallback a_callback) noexcept;

		// Immediately wakes every previously slept outer-ring cell node (called on disable/quarantine).
		void WakeAllSleptCells();

		void ResetPeakTiming() noexcept;
		[[nodiscard]] HavokOptimizerStats GetStats() const noexcept;

	private:
		HavokBatchOptimizer() = default;
	};
}
