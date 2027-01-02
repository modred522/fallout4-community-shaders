#pragma once

#include <RE/N/NiBound.h>

#include <cstdint>
#include <unordered_map>

namespace RE
{
	class NiAVObject;
	class TESObjectREFR;
}

namespace cs::engine
{
	enum class EngineCpuPhase : std::uint8_t
	{
		kFrameWall = 0,
		kSwap,
		kDrawWorldAndUI,
		kRenderPreUI,
		kMainAccum,
		kBuildSceneLists,
		kDeferredPrePass,
		kDoZPrePass,
		kDeferredLights,
		kVanillaDeferredLights,
		kLocalShadowRender,
		kRtPrepCpu,
		kRtFenceWaitCpu,
		kRtRecordCpu,
		kSunShadowAccum,
		kSunShadowRender,
		kDeferredComposite,
		kForward,
		kRenderUI,
		kPresent,
		kCount
	};

	struct EngineCpuTimings
	{
		double frameWallMs = 0.0;
		double swapMs = 0.0;
		double drawWorldAndUiMs = 0.0;
		double renderPreUiMs = 0.0;
		double mainAccumMs = 0.0;
		double buildSceneListsMs = 0.0;
		double deferredPrePassMs = 0.0;
		double doZPrePassMs = 0.0;
		double deferredLightsMs = 0.0;
		double vanillaDeferredLightsMs = 0.0;
		double localShadowRenderMs = 0.0;
		double rtPrepCpuMs = 0.0;
		double rtFenceWaitCpuMs = 0.0;
		double rtRecordCpuMs = 0.0;
		double sunShadowAccumMs = 0.0;
		double sunShadowRenderMs = 0.0;
		double deferredCompositeMs = 0.0;
		double forwardMs = 0.0;
		double renderUiMs = 0.0;
		double presentMs = 0.0;
		double preRenderMs = 0.0;
		double waitAndMenusMs = 0.0;
		double preUiOtherMs = 0.0;
		double otherCpuMs = 0.0;
	};

	struct FrontEndCullStats
	{
		bool hooksInstalled = false;
		bool pruningEnabled = false;
		std::uint32_t prunableRoots = 0;
		std::uint32_t prunableGeometries = 0;
		std::uint32_t candidateRootsScanned = 0;
		std::uint32_t rejNotCovered = 0;
		std::uint32_t rejAlphaOrEffect = 0;
		std::uint32_t rejRttiOrType = 0;
		std::uint32_t rejBsxOrCtrl = 0;
		std::uint32_t rejZeroGeom = 0;
		std::uint32_t rejNonLighting = 0;
		std::uint64_t callsInBuildSceneLists = 0;
		std::uint64_t prunedInBuildSceneLists = 0;
		std::uint64_t hizCulledInMainAccum = 0;
		std::uint64_t spotlightProtected = 0;
		std::uint64_t fadeProtected = 0;
		std::uint64_t runtimeDriftEvictions = 0;
		std::uint64_t appCulledEvictions = 0;
		std::uint32_t activeSpotlights = 0;
	};

	// Phase G5-0 & G5-1:
	// - Lightweight native engine CPU phase profiler (QPC EMA timings across Main/DrawWorld stages).
	// - Lock-free O(1) front-end static subtree pruning inside DrawWorld::BuildSceneLists -> BSCullingGroup::Add,
	//   bypassing Bethesda's single-threaded scene-graph queueing, CullingJob, and 3x sun-shadow traversal for
	//   100% GPU-covered rigid static nodes without mutating kAppCulled or breaking local spotlight shadows/Workshop.
	class FrontEndSceneCuller
	{
	public:
		// Installs AE+OG cross-version detours (BuildSceneLists, MainAccum, BSCullingGroup::Add, BSFadeNode::SetAppCulled).
		static bool InstallHooks();

		// Render-thread toggle controlled by SceneEngine (default false -> zero pruning overhead).
		static void SetPruningEnabled(bool a_enabled) noexcept;
		[[nodiscard]] static bool IsPruningEnabled() noexcept;

		// Rebuilds the lock-free PrunedRootSnapshot from attached cell roots (called only when OccluderScene snapshot changes).
		static void RebuildPrunedRoots(const std::unordered_map<const RE::NiAVObject*, RE::TESFormID>& a_cellRoots);
		static void ClearPrunedRoots() noexcept;

		// Lock-free instant invalidation safe from any thread (e.g. CellAttachDetachEvent::kPreDetach).
		// Drops only the published atomic pointer; snapshot memory is retired safely on the render thread.
		static void InvalidatePublishedSnapshot() noexcept;

		// Immediate same-frame eviction callbacks invoked from OccluderScene hooks (Set3D / CellAttach / SetTransform).
		static void EvictRefImmediate(const RE::TESObjectREFR* a_ref) noexcept;
		static void EvictNodeImmediate(const RE::NiAVObject* a_node, bool a_evictGpuSlots) noexcept;

		// Optional callback for BSFadeNode::SetAppCulled(false) un-hiding a static ref -> queues lightweight single-ref refresh.
		using RefUnhideCallback = void (*)(const RE::TESObjectREFR* a_ref);
		static void SetRefUnhideCallback(RefUnhideCallback a_callback) noexcept;

		// Lightweight QPC timing helpers for G5-0 native engine CPU phase breakdown (~20 ns per call).
		[[nodiscard]] static std::int64_t QpcNow() noexcept;
		static void RecordPhaseTicks(EngineCpuPhase a_phase, std::int64_t a_elapsedTicks) noexcept;
		static void MarkFrameBoundarySwap(std::int64_t a_swapElapsedTicks) noexcept;

		static void ResetFrameCounters() noexcept;
		[[nodiscard]] static EngineCpuTimings GetCpuTimings() noexcept;
		[[nodiscard]] static FrontEndCullStats GetStats() noexcept;
	};

	class ScopedEngineCpuPhase
	{
	public:
		explicit ScopedEngineCpuPhase(EngineCpuPhase a_phase) noexcept :
			_phase(a_phase),
			_start(FrontEndSceneCuller::QpcNow())
		{}

		~ScopedEngineCpuPhase() noexcept
		{
			const auto elapsed = FrontEndSceneCuller::QpcNow() - _start;
			if (elapsed > 0) {
				FrontEndSceneCuller::RecordPhaseTicks(_phase, elapsed);
			}
		}

		ScopedEngineCpuPhase(const ScopedEngineCpuPhase&) = delete;
		ScopedEngineCpuPhase& operator=(const ScopedEngineCpuPhase&) = delete;

	private:
		EngineCpuPhase _phase;
		std::int64_t _start;
	};
}
