#include "DynamicVisibilityThrottle.h"

#include "Render/Engine.h"
#include "Render/Occlusion/OccluderClassify.h"

#include <RE/A/Actor.h>
#include <RE/B/BSGeometry.h>
#include <RE/B/BSShaderAccumulator.h>
#include <RE/B/BSShadowDirectionalLight.h>
#include <RE/B/bhkWorld.h>
#include <RE/P/PlayerCharacter.h>
#include <RE/P/ProcessLists.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <unordered_set>
#include <vector>

namespace cs::features::scene_engine
{
	namespace
	{
		// Physical meters * 70 FO4 units/m.
		constexpr float kLivingBehindMinDistUnits = 35.0f * 70.0f;  // 35 m behind camera (far cascades C1/C2 only)
		constexpr float kDeadSleepDistUnits = 35.0f * 70.0f;        // 35 m
		constexpr float kDeadBehindSleepDistUnits = 20.0f * 70.0f;  // 20 m behind camera
		constexpr float kDeadWakeDistUnits = 25.0f * 70.0f;         // 25 m hysteresis wake
		constexpr std::uint32_t kRagdollTickInterval = 10u;

		struct ThrottledSnapshot
		{
			std::vector<RE::TESFormID> sortedIds;

			[[nodiscard]] bool Contains(RE::TESFormID a_id) const noexcept
			{
				return std::ranges::binary_search(sortedIds, a_id);
			}
		};

		struct ThrottleState
		{
			std::atomic<bool> enabled{ false };
			std::atomic<const ThrottledSnapshot*> published{ nullptr };
			std::unique_ptr<ThrottledSnapshot> currentSnap;
			std::unique_ptr<ThrottledSnapshot> prevSnap;

			std::uint32_t frameCounter = 0u;
			std::unordered_set<RE::TESFormID> sleptRagdollIds;

			std::atomic<std::uint32_t> highActorsEvaluated{ 0 };
			std::atomic<std::uint32_t> actorsThrottled{ 0 };
			std::atomic<std::uint32_t> deadRagdollsSlept{ 0 };
			std::atomic<std::uint64_t> shadowPassesSkipped{ 0 };
			std::atomic<std::uint64_t> lastShadowPassesSkipped{ 0 };
		};

		ThrottleState& GetState() noexcept
		{
			static auto* st = new ThrottleState;
			return *st;
		}
	}

	DynamicVisibilityThrottle* DynamicVisibilityThrottle::GetSingleton() noexcept
	{
		static DynamicVisibilityThrottle instance;
		return &instance;
	}

	void DynamicVisibilityThrottle::SetEnabled(bool a_enabled) noexcept
	{
		auto& st = GetState();
		const bool wasEnabled = st.enabled.exchange(a_enabled, std::memory_order_acq_rel);
		if (wasEnabled && !a_enabled) {
			st.published.store(nullptr, std::memory_order_release);
			st.actorsThrottled.store(0u, std::memory_order_relaxed);
			WakeAllRagdolls();
		}
	}

	bool DynamicVisibilityThrottle::IsEnabled() const noexcept
	{
		return GetState().enabled.load(std::memory_order_acquire);
	}

	void DynamicVisibilityThrottle::WakeAllRagdolls()
	{
		auto& st = GetState();
		if (st.sleptRagdollIds.empty())
			return;
		for (const auto id : st.sleptRagdollIds) {
			if (auto* ref = RE::TESForm::GetFormByID<RE::TESObjectREFR>(id)) {
				if (auto* root = ref->Get3D()) {
					RE::bhkWorld::Activate(root, /*a_activate=*/true, /*a_recurse=*/true, /*a_force=*/false);
				}
			}
		}
		st.sleptRagdollIds.clear();
		st.deadRagdollsSlept.store(0u, std::memory_order_relaxed);
	}

	void DynamicVisibilityThrottle::UpdateFrame(const engine::WorldCameraRecord& a_camera)
	{
		auto& st = GetState();
		if (!st.enabled.load(std::memory_order_acquire))
			return;

		auto* lists = RE::ProcessLists::GetSingleton();
		if (!lists)
			return;

		const auto camOrigin = engine::CameraWorldOrigin(a_camera);
		const auto basis = engine::GetCameraWorldBasis(a_camera);
		const auto* player = RE::PlayerCharacter::GetSingleton();
		const bool doRagdollPass = (st.frameCounter++ % kRagdollTickInterval) == 0u;

		auto nextSnap = std::make_unique<ThrottledSnapshot>();
		std::unordered_set<RE::TESFormID> activeDeadIds;
		std::uint32_t evaluated = 0u;

		for (const auto& handle : lists->highActorHandles) {
			const auto actor = handle.get();
			if (!actor || actor.get() == player)
				continue;
			++evaluated;

			const auto pos = actor->GetPosition();
			const float dx = pos.x - camOrigin.x;
			const float dy = pos.y - camOrigin.y;
			const float dz = pos.z - camOrigin.z;
			const float distSq = dx * dx + dy * dy + dz * dz;
			// Camera forward dot (positive = in front of camera, negative = strictly behind).
			const float forwardDot = dx * basis.forward.x + dy * basis.forward.y + dz * basis.forward.z;
			const bool strictlyBehind = (forwardDot < -280.0f);  // >= 4 m behind camera plane

			const auto formId = actor->GetFormID();
			if (actor->IsDead(true)) {
				if (doRagdollPass) {
					activeDeadIds.insert(formId);
					const bool farEnough = (distSq > kDeadSleepDistUnits * kDeadSleepDistUnits) ||
					                       (strictlyBehind && distSq > kDeadBehindSleepDistUnits * kDeadBehindSleepDistUnits);
					if (farEnough) {
						if (!st.sleptRagdollIds.contains(formId)) {
							if (auto* root = actor->Get3D()) {
								RE::bhkWorld::Activate(root, /*a_activate=*/false, /*a_recurse=*/true, /*a_force=*/false);
								st.sleptRagdollIds.insert(formId);
							}
						}
					} else if (distSq < kDeadWakeDistUnits * kDeadWakeDistUnits && st.sleptRagdollIds.contains(formId)) {
						if (auto* root = actor->Get3D()) {
							RE::bhkWorld::Activate(root, /*a_activate=*/true, /*a_recurse=*/true, /*a_force=*/false);
						}
						st.sleptRagdollIds.erase(formId);
					}
				}
				continue;
			}

			// Living actor: NEVER throttle combat actors, actors < 60 m away, or actors in front of camera.
			if (actor->IsInCombat())
				continue;
			if (strictlyBehind && distSq > kLivingBehindMinDistUnits * kLivingBehindMinDistUnits) {
				nextSnap->sortedIds.push_back(formId);
			}
		}

		if (doRagdollPass && !st.sleptRagdollIds.empty()) {
			std::erase_if(st.sleptRagdollIds, [&](RE::TESFormID a_id) { return !activeDeadIds.contains(a_id); });
			st.deadRagdollsSlept.store(static_cast<std::uint32_t>(st.sleptRagdollIds.size()), std::memory_order_relaxed);
		}

		std::ranges::sort(nextSnap->sortedIds);
		st.highActorsEvaluated.store(evaluated, std::memory_order_relaxed);
		st.actorsThrottled.store(static_cast<std::uint32_t>(nextSnap->sortedIds.size()), std::memory_order_relaxed);
		st.published.store(nextSnap.get(), std::memory_order_release);
		st.prevSnap = std::move(st.currentSnap);
		st.currentSnap = std::move(nextSnap);
	}

	bool DynamicVisibilityThrottle::ShouldSkipDistantActorPass(
		const RE::BSGeometry& a_geometry,
		const RE::BSShaderAccumulator& a_accumulator) const noexcept
	{
		auto& st = GetState();
		if (!st.enabled.load(std::memory_order_acquire))
			return false;
		const auto* snap = st.published.load(std::memory_order_acquire);
		if (!snap || snap->sortedIds.empty())
			return false;

		// Only skip distant behind-camera actor shadow passes in far sun cascades (C1/C2) — never near C0 or world G-Buffer.
		const auto* scene = engine::GetWorldShadowSceneNode();
		const auto* sunLight = scene ? scene->directionalShadowLight : nullptr;
		if (!sunLight || !sunLight->shadowMapData || sunLight->shadowMapCount <= 1u)
			return false;
		bool isFarCascade = false;
		for (std::uint32_t c = 1u; c < sunLight->shadowMapCount; ++c) {
			if (sunLight->shadowMapData[c].accumulator == &a_accumulator) {
				isFarCascade = true;
				break;
			}
		}
		if (!isFarCascade)
			return false;

		const auto* owner = engine::OwnerOf(a_geometry);
		if (!owner || owner->GetFormType() != RE::ENUM_FORM_ID::kACHR)
			return false;
		if (!snap->Contains(owner->GetFormID()))
			return false;

		st.shadowPassesSkipped.fetch_add(1u, std::memory_order_relaxed);
		return true;
	}

	void DynamicVisibilityThrottle::ResetFrameCounters() noexcept
	{
		auto& st = GetState();
		st.lastShadowPassesSkipped.store(st.shadowPassesSkipped.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
	}

	DynamicThrottleStats DynamicVisibilityThrottle::GetStats() const noexcept
	{
		const auto& st = GetState();
		return {
			.highActorsEvaluated = st.highActorsEvaluated.load(std::memory_order_relaxed),
			.actorsThrottledBehindCamera = st.actorsThrottled.load(std::memory_order_relaxed),
			.deadRagdollsSlept = st.deadRagdollsSlept.load(std::memory_order_relaxed),
			.shadowPassesSkipped = (std::max)(st.shadowPassesSkipped.load(std::memory_order_relaxed), st.lastShadowPassesSkipped.load(std::memory_order_relaxed))
		};
	}
}
