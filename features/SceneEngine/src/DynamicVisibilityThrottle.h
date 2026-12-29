#pragma once

#include "Render/FrameBuffer.h"

#include <cstdint>

namespace RE
{
	class BSGeometry;
	class BSShaderAccumulator;
}

namespace cs::features::scene_engine
{
	struct DynamicThrottleStats
	{
		std::uint32_t highActorsEvaluated = 0;
		std::uint32_t actorsThrottledBehindCamera = 0;
		std::uint32_t deadRagdollsSlept = 0;
		std::uint64_t shadowPassesSkipped = 0;
	};

	// Phase G2a Collaborative Feature #6: Camera-Frustum & Distance Dynamic NPC/Ragdoll Throttle.
	//   1. Puts distant settled dead actor ragdolls (> 35 m away or > 20 m behind camera) cleanly to sleep
	//      via bhkWorld::Activate(..., false) and wakes them immediately when approached or disabled.
	//   2. Marks distant (> 60 m) non-combat living NPCs strictly behind the camera so far shadow passes
	//      skip redundant CPU bone-skinning work without ever affecting visible or combat NPCs.
	class DynamicVisibilityThrottle
	{
	public:
		static DynamicVisibilityThrottle* GetSingleton() noexcept;

		void SetEnabled(bool a_enabled) noexcept;
		[[nodiscard]] bool IsEnabled() const noexcept;

		// Called once per frame on main thread (PreDeferredPrePass) using captured WorldCameraRecord.
		void UpdateFrame(const engine::WorldCameraRecord& a_camera);

		// Lock-free O(1) check for shadow-cull threads (never touches visible, < 60 m, or combat actors).
		[[nodiscard]] bool ShouldSkipDistantActorPass(
			const RE::BSGeometry& a_geometry,
			const RE::BSShaderAccumulator& a_accumulator) const noexcept;

		void WakeAllRagdolls();
		void ResetFrameCounters() noexcept;
		[[nodiscard]] DynamicThrottleStats GetStats() const noexcept;

	private:
		DynamicVisibilityThrottle() = default;
	};
}
