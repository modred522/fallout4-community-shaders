#pragma once

#include "Render/Scene/StaticSceneRegistry.h"

#include <cstdint>

namespace RE
{
	class bhkWorld;
}

namespace cs::features::scene_engine
{
	struct StaticPhysicsCompoundStats
	{
		bool supported = false;
		bool hooksInstalled = false;
		bool active = false;
		std::uint32_t compoundedCells = 0;
		std::uint32_t compoundBodies = 0;
		std::uint32_t compoundedInstances = 0;
		std::uint32_t broadPhaseBodiesLive = 0;
		std::uint32_t totalAllocatedBodies = 0;
		std::uint64_t keyMaskEvictions = 0;
		std::uint64_t restoredBodies = 0;
		std::uint64_t pickResolutions = 0;
		float lastBuildMs = 0.0f;
	};

	// Phase G2b: Runtime hknpStaticCompoundShape + hknpMaskedShape (KeyMask) Static Physics Compounding
	// and 4-End Atomic Workshop Sync (Render / Physics / Shadow / GI).
	// Targets Precombine OFF by collapsing hundreds/thousands of uncombined static cell bodies in
	// hknpHybridBroadPhase into ~1-4 cell compound bodies per (CFilter, Material, Quality, Flags) group,
	// while resolving bhkPickData::GetNiAVObject back to the exact individual TESObjectREFR via ObjectRefHandle
	// and instantaneously removing/restoring collision via 1-bit KeyMask on scrap/disable/move.
	class StaticPhysicsCompound
	{
	public:
		static StaticPhysicsCompound* GetSingleton() noexcept;

		// Load time: installs bhkPickData::GetNiAVObject, bhkNPCollisionObject::RemoveFromWorld/SetTransform,
		// and subscribes to StaticSceneRegistry's single OccluderScene event stream.
		bool InstallHooks();

		// Master toggle (controlled by SceneEngine; default false -> 0.000 ms, 0 bodies touched).
		void SetEnabled(bool a_enabled) noexcept;

		// Invoked on the exact Havok physics main thread immediately before bhkWorld::Update steps the world.
		void OnPreWorldUpdate(RE::bhkWorld* a_world);

		// Receives cell/ref/move notifications from StaticSceneRegistry (any thread).
		void OnSceneEvent(engine::SceneEventKind a_kind, bool a_attach, std::uint32_t a_formId);

		// Tears down all compound bodies and restores original individual bodies (if world still live).
		void TeardownAll(bool a_restoreOriginalBodies);

		[[nodiscard]] StaticPhysicsCompoundStats GetStats() const noexcept;

	private:
		StaticPhysicsCompound() = default;
	};
}
