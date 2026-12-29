#pragma once

#include "Render/Occlusion/OccluderBatch.h"

#include <RE/N/NiBound.h>
#include <RE/N/NiTransform.h>

#include <cstdint>
#include <functional>
#include <span>
#include <vector>

struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;

namespace RE
{
	class BSGeometry;
	class BSLightingShaderProperty;
	class BSShaderAccumulator;
}

namespace cs::engine
{
	// Bitmask stored per resident static scene slot (mirrored to GPU ClusterMeta.GroupAndFlags[12..19]).
	enum StaticInstanceFlags : std::uint8_t
	{
		kStaticFlagNone = 0,
		kStaticFlagCastShadows = 1u << 0,
		kStaticFlagZPrepassEligible = 1u << 1,
		kStaticFlagAlphaTest = 1u << 2,
		kStaticFlagTwoSided = 1u << 3,
		kStaticFlagMergeInstanced = 1u << 4,
		kStaticFlagGBufferEligible = 1u << 5,
	};

	struct StaticSlotNotification
	{
		const RE::BSGeometry* geometry = nullptr;
		std::uint32_t slot = 0;
		std::uint32_t group = 0;
		std::uint32_t indexCount = 0;
		std::uint8_t flags = 0;
		RE::NiTransform bakedWorld{};
		RE::NiBound worldBound{};
	};

	enum class SceneEventKind : std::uint8_t
	{
		kCell = 0,
		kRef = 1,
		kMove = 2,
	};

	struct StaticRegistryStats
	{
		std::uint32_t residentSlots = 0;
		std::uint32_t shadowEligibleSlots = 0;
		std::uint32_t zPrepassEligibleSlots = 0;
		std::uint32_t gBufferEligibleSlots = 0;
		std::uint64_t zPrepassSuppressed = 0;
		std::uint64_t sunShadowSuppressed = 0;
		std::uint64_t gBufferSuppressed = 0;
		std::uint64_t driftEvictions = 0;
	};

	// Full-engine single static scene registry backed by OccluderScene's cell/ref/move hooks.
	// Provides lock-free O(1) residency + transform-drift TrySuppress for Z-Prepass, Sun Shadows, and G-Buffer,
	// maintains the GPU 1-bit InstanceActiveMask, and dispatches dirty bounds to Shadow/GI/ClusterPool.
	class StaticSceneRegistry
	{
	public:
		using SlotUpsertCallback = std::function<void(const StaticSlotNotification&)>;
		using SlotReleaseCallback = std::function<void(std::uint32_t a_slot)>;
		using SceneClearCallback = std::function<void()>;
		// Returns true when the slot's material/bucket was accepted for GPU G-Buffer rendering.
		using GBufferUpsertCallback = std::function<bool(const StaticSlotNotification&)>;

		static void SetCallbacks(
			SlotUpsertCallback a_onUpsert,
			SlotReleaseCallback a_onRelease,
			SceneClearCallback a_onClear);

		static void SetGBufferCallbacks(
			GBufferUpsertCallback a_onUpsert,
			SlotReleaseCallback a_onRelease,
			SceneClearCallback a_onClear);

		// Phase D1: Secondary listener for D3D12 RayTracingScene (zero coupling to ClusterGeometryPool/GBuffer).
		static void SetRayTracingCallbacks(
			SlotUpsertCallback a_onUpsert,
			SlotReleaseCallback a_onRelease,
			SceneClearCallback a_onClear);

		// Render thread: enumerates currently resident static slots (used when enabling DXR scene mid-game).
		static void ForEachResidentSlot(const std::function<void(const StaticSlotNotification&)>& a_fn);

		// Render-thread activation toggles (controlled by SceneEngine; default false -> 0.000 ms).
		static void SetSuppressZPrepass(bool a_enabled) noexcept;
		static void SetSuppressSunShadows(bool a_enabled) noexcept;
		static void SetSuppressGBuffer(bool a_enabled) noexcept;
		[[nodiscard]] static bool IsSuppressZPrepassEnabled() noexcept;
		[[nodiscard]] static bool IsSuppressSunShadowsEnabled() noexcept;
		[[nodiscard]] static bool IsSuppressGBufferEnabled() noexcept;

		// Called by OccluderScene on render thread whenever a resident slot changes.
		static void OnSlotUpsert(const StaticSlotNotification& a_info);
		static void OnSlotRelease(std::uint32_t a_slot, const RE::NiBound& a_prevBound);
		static void OnSceneClear();
		// Publishes the immutable lock-free flat hash snapshot after OccluderScene::Sync().
		// Returns true when the published snapshot changed (used to trigger 0.00 ms steady-state FrontEndSceneCuller rebuilds).
		static bool PublishSnapshot();

		// Lock-free O(1) suppression queries (safe on render and cull threads).
		// Automatically detects runtime transform drift (Workshop grab/move, SetPos/SetAngle, cull flag)
		// and immediately evicts the slot (returning false so the native engine draws it this very frame).
		[[nodiscard]] static bool TrySuppressForZPrepass(const RE::BSGeometry& a_geometry) noexcept;
		[[nodiscard]] static bool TrySuppressForSunShadow(
			const RE::BSLightingShaderProperty& a_property,
			const RE::BSGeometry& a_geometry,
			const RE::BSShaderAccumulator& a_accumulator) noexcept;
		[[nodiscard]] static bool TrySuppressForGBuffer(
			const RE::BSLightingShaderProperty& a_property,
			const RE::BSGeometry& a_geometry,
			const RE::BSShaderAccumulator& a_accumulator) noexcept;

		// Lock-free queries used by FrontEndSceneCuller (Phase G5-1):
		// Returns true when a_geometry is resident, non-evicted, G-Buffer eligible, and shadow-eligible if a_needsShadow.
		[[nodiscard]] static bool IsGeometryFullyCovered(const RE::BSGeometry& a_geometry, bool a_needsShadow) noexcept;
		// Immediately marks a_geometry evicted so GPU ClusterCull clears its InstanceActiveMask bit this very frame.
		static void EvictGeometryImmediate(const RE::BSGeometry* a_geometry) noexcept;

		// Optional far-cascade behind-camera actor shadow suppressor (Phase G2a DynamicVisibilityThrottle).
		using ActorFarShadowSuppressPredicate = bool (*)(const RE::BSGeometry&, const RE::BSShaderAccumulator&) noexcept;
		static void SetActorFarShadowSuppressor(ActorFarShadowSuppressPredicate a_predicate) noexcept;
		[[nodiscard]] static bool TrySuppressActorFarShadow(
			const RE::BSGeometry& a_geometry,
			const RE::BSShaderAccumulator& a_accumulator) noexcept;

		// Render thread: flushes GPU InstanceActiveMask (1 bit per slot, ~8 KiB) before cluster culling.
		static void FlushActiveMask(ID3D11DeviceContext* a_context);
		[[nodiscard]] static ID3D11ShaderResourceView* ActiveMaskSRV() noexcept;

		// Drains dirty world bounds (cell edits, workshop removals, drift evictions) for shadow cache invalidation.
		static void ConsumeShadowDirty(bool& a_fullRebuild, std::vector<RE::NiBound>& a_dirtyBounds);
		// Any thread: queues an external world bound dirty for shadow cache invalidation (4-end workshop sync).
		static void NoteExternalShadowDirty(const RE::NiBound& a_bound);

		// Single scene-event dispatch from OccluderScene to physics compounding (zero duplicate engine hooks).
		using PhysicsSceneEventSink = void (*)(SceneEventKind a_kind, bool a_attach, std::uint32_t a_formId);
		static void SetPhysicsSceneEventSink(PhysicsSceneEventSink a_sink) noexcept;
		static void NotifySceneEvent(SceneEventKind a_kind, bool a_attach, std::uint32_t a_formId) noexcept;

		// Resets per-frame suppression counters (called once per frame by SceneEngine).
		static void ResetFrameCounters() noexcept;
		[[nodiscard]] static StaticRegistryStats GetStats() noexcept;
	};
}
