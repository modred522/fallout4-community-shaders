#pragma once

#include <cstdint>

namespace cs::features::scene_engine
{
	struct VanillaEnginePerfStats
	{
		std::uint64_t v4FocusShadowSkips = 0;
		std::uint64_t v5DeferredFadeLightSkips = 0;
		std::uint64_t v6ShadowAccumFastPaths = 0;
		std::uint64_t v6DuplicateCastersSkipped = 0;
		std::uint64_t v10PreCullEmptyPluginSkips = 0;
		std::uint64_t v10DecalFastSorts = 0;
		std::uint64_t v8ShadowCacheHits = 0;
		std::uint64_t v8RingBatches = 0;
		std::uint64_t v8RingDrawsPacked = 0;
		std::uint64_t v8ZPrepassPsCbSkips = 0;
	};

	// Phase P5-B / P5-C: Zero-visual-loss vanilla Fallout 4 engine CPU optimizations (OG 1.10.163 / NG 1.10.984 / AE 1.11.240).
	//   - V-4: Skip Main::SetupShadowFocus when DXR Sun Shadows owns shadows and Skin SSS needs no focus shadow map
	//          (skips 1-4 focus shadow renders and lets DrawWorld::DeferredLightsImpl keep Tiled Ambient active).
	//   - V-5: Short-circuit ShadowSceneNode::UpdateQueuedObjectLightingStart for pure opaque deferred BSFadeNodes
	//          whose forward lightList is already empty (sets NiAVObject::flags bit 30 & lightListFence = -1).
	//   - V-6: Replace BSShadowLight::AccumulateShadowMap's O(N^2) ContainsBefore loop with an O(N) hash set.
	//   - V-8: ProcessCommandBuffer & DoZPrePass D3D11.1 VSSetConstantBuffers1 ring buffer (1 Map/batch vs N Maps),
	//          DoZPrePass 16-byte alpha-test PS CB identical-upload dedup, and scoped SRV/CB/VB/IB shadow cache.
	//   - V-10a: Track active plugin high-bytes in BSPreCulledObjects::UpdateIDto3DMap to short-circuit empty-plugin
	//            probes in BSPreCulledObjects::Get3DForID (O(1) bit test across AddToCullingGroup / Shadow / Rain).
	//   - V-10b: Replace DrawWorld::DeferredDecals's O(N^2) InsertSorted with O(N log N) zero-alloc sort.
	class VanillaEnginePerfHooks
	{
	public:
		static void InstallHooks() noexcept;
		static void SetEnabled(bool a_enabled) noexcept;
		static void SetDxrSunShadowActive(bool a_active) noexcept;
		[[nodiscard]] static VanillaEnginePerfStats GetStats() noexcept;
	};
}
