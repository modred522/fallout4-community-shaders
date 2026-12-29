#pragma once

#include "Render/Occlusion/OccluderBatch.h"
#include "Render/Occlusion/OrthoFrustum.h"
#include "Render/Occlusion/PrecipitationOcclusion.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

struct ID3D11DepthStencilView;
struct ID3D11UnorderedAccessView;

namespace RE
{
	class BSGeometry;
}

namespace cs::engine
{
	// Attached cells' occluders, kept by engine events; render thread.

	// Load: detours the reference parent, 3D and transform setters.
	[[nodiscard]] std::vector<HookInstall> InstallOccluderSceneHooks();

	// Data loaded: sinks cell attach and detach.
	void RegisterOccluderSceneSinks();

	// Whether the scene runs and follows every change.
	[[nodiscard]] bool OccluderSceneActive() noexcept;

	// Shared render-layer consumers of the attached-cell occluder scene.
	enum class OccluderSceneConsumer : std::uint32_t
	{
		kSkylighting = 1u << 0,
		kGlobalIllumination = 1u << 1,
		kSceneEngine = 1u << 2
	};

	// Marks a consumer active/inactive; clears the scene only once every consumer is inactive.
	void SetOccluderSceneConsumer(OccluderSceneConsumer a_consumer, bool a_active) noexcept;

	// Render thread: marks a_consumer active and syncs the scene at most once per frame sequence.
	void SyncOccluderSceneForConsumer(OccluderSceneConsumer a_consumer, const OccluderPolicy& a_policy);

	// Each frame the batch may capture: applies events; ignores the grid cut.
	void SyncOccluderScene(const OccluderPolicy& a_policy);

	// While the batch cannot capture: drops every leaf; the next sync rebuilds.
	void ClearOccluderScene();

	// GI voxelization: drains dirty bounds accumulated since the last consumption (render thread).
	void ConsumeOccluderSceneDirty(bool& a_fullRebuild, std::vector<RE::NiBound>& a_dirtyBounds);

	// Any thread: queues an external world bound dirty for GI voxelization (e.g. drift/workshop physics eviction).
	void NoteOccluderSceneDirtyBound(const RE::NiBound& a_bound);

	// GI voxelization: rasterizes core records (+ optional static-pose tree/moving records) into brickmap UAVs.
	void VoxelizeOccluderScene(
		const VoxelRegionDraw& a_region,
		bool a_includeExtraStatic,
		ID3D11UnorderedAccessView* a_solidBrickUAV,
		ID3D11UnorderedAccessView* a_foliageBrickUAV);

	// Phase 2 GI: renders core + optional static-pose tree/moving records into the 2048^2 GI sun ortho shadow map.
	void DrawOccluderSceneForGiSun(
		ID3D11DepthStencilView* a_target,
		const SunShadowDraw& a_draw,
		bool a_includeExtraStatic);

	struct OccluderSceneGiStats
	{
		std::uint32_t cells = 0;
		std::uint32_t leaves = 0;
		std::uint32_t coreRecords = 0;
		std::uint32_t extraRecords = 0;
		std::uint32_t coreAlphaGroups = 0;
		std::uint32_t extraAlphaGroups = 0;
	};
	[[nodiscard]] OccluderSceneGiStats GetOccluderSceneGiStats() noexcept;

	// Any thread: the next sync re-walks every attached cell.
	void RequestOccluderSceneRebuild() noexcept;

	// Walk thread, batch capture: feeds engine-drawn leaves that reach a_frustum.
	void FeedOccluderScene(const OrthoFrustum& a_frustum, const OccluderPolicy& a_policy, const std::function<void(RE::BSGeometry&)>& a_feed);

	enum class OccluderSceneCoverage : std::uint8_t
	{
		// The stock feed's: no held cell lies at or below this node.
		kNone,
		// A held cell root: the scene feeds and draws everything below it.
		kCell,
		// Above held cell roots: the scene covers those, the stock feed the rest.
		kPartial
	};

	// Walk thread, in a batch capture: how the scene covers a scene-graph node.
	[[nodiscard]] OccluderSceneCoverage OccluderSceneCoverageOf(const RE::NiAVObject& a_node);

	// After the engine's pass: culls the records on the GPU and draws them.
	void DrawOccluderScene(
		const OrthoFrustum& a_frustum,
		const OccluderPolicy& a_policy,
		ID3D11DepthStencilView* a_target,
		std::uint32_t a_extent);

	// Validation: diffs the scene against the stock and batch sets; logs both.
	void CheckOccluderScene(
		std::span<const RE::NiPointer<RE::BSGeometry>> a_reached,
		std::span<const RE::NiPointer<RE::BSGeometry>> a_fed,
		const OrthoFrustum& a_frustum,
		const OccluderPolicy& a_policy);

	// Scene sizes and the last set check under scene_ and set_ keys.
	void CollectOccluderSceneTelemetry(telemetry::Sink& a_sink);

	// Shared render-thread accessors for ClusterGeometryPool (single record table, zero duplication).
	[[nodiscard]] OccluderRecordTable* GetOccluderSceneRecordTable() noexcept;
	[[nodiscard]] std::span<const BatchAlphaGroup> GetOccluderSceneAlphaGroups() noexcept;

	// Phase D1: Read-only accessors for RayTracingScene (kTreeAnim foliage & kMoving doors/elevators).
	struct OccluderExtraLeafInfo
	{
		const RE::BSGeometry* geometry = nullptr;
		std::uint32_t extraSlot = 0;
		std::uint32_t group = 0;
		std::uint32_t indexCount = 0;
		bool isMoving = false;
		bool isTreeAnim = false;
		bool isAlphaTest = false;
		bool isTwoSided = false;
		bool isMergeInstanced = false;
		RE::NiBound bound{};
	};
	[[nodiscard]] OccluderRecordTable* GetOccluderSceneExtraTable() noexcept;
	void ForEachOccluderSceneExtraLeaf(const std::function<void(const OccluderExtraLeafInfo&)>& a_fn);
}
