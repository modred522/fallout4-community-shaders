#pragma once

#include <cstdint>
#include <functional>
#include <span>

struct ID3D11PixelShader;
struct ID3D11VertexShader;

namespace cs
{
	class Feature;
}

namespace RE
{
	class BSBatchRenderer;
	class BSGeometry;
	class BSRenderPass;
	class BSShadowLight;
	class BSShadowDirectionalLight;
}

namespace cs::engine
{
	bool EnsureDrawProfilingInstalled();
	using RenderHookCallback = std::function<void()>;

	// Late priority keeps additive lights after darkening.
	enum class HookPriority : int
	{
		Early = -100,
		Default = 0,
		Late = 100,
		// Brackets that enclose, or sit inside, every feature callback.
		OutermostPre = -1000,
		InnermostPost = -1000,
		InnermostPre = 1000,
		OutermostPost = 1000,
		// Encloses even the outermost brackets.
		EnclosingPre = -2000,
		EnclosingPost = 2000,
	};

	// True on the startup thread before the first render hook fires.
	[[nodiscard]] bool RenderHookRegistrationAllowed(const char* a_where);

	// Register only during Load or OnPostPostLoad.
#define CS_DECLARE_HOOK(Callback, name, ...)                                                 \
	bool name(__VA_ARGS__ Callback callback, HookPriority priority = HookPriority::Default); \
	bool name(Feature& a_owner, __VA_ARGS__ Callback callback, HookPriority priority = HookPriority::Default)
#define CS_DECLARE_RENDER_HOOK(name, ...) CS_DECLARE_HOOK(RenderHookCallback, name, __VA_ARGS__)

	CS_DECLARE_RENDER_HOOK(RegisterPostDeferredPrePass);
	CS_DECLARE_RENDER_HOOK(RegisterPreDeferredPrePass);
	CS_DECLARE_RENDER_HOOK(RegisterPreDeferredLightsImpl);
	CS_DECLARE_RENDER_HOOK(RegisterPostDeferredLightsImpl);
	CS_DECLARE_RENDER_HOOK(RegisterPreDeferredComposite);
	CS_DECLARE_RENDER_HOOK(RegisterPostDeferredComposite);
	// After SSLR, before the second composite; only while native SSS is on.
	CS_DECLARE_RENDER_HOOK(RegisterPreSecondDeferredComposite);
	// Right after the main sun's cascades render, before focus shadows reuse them.
	CS_DECLARE_RENDER_HOOK(RegisterPostSunShadowRender);
	// Right after DoZPrePass finishes the main-world camera Z-prepass, before G-Buffer DFPrepass starts.
	CS_DECLARE_RENDER_HOOK(RegisterPostWorldZPrepass);
	// Right after world BSShaderAccumulator::RenderBatches (opaque DFPrepass batch 4) and BEFORE WorldOpaqueDecals.
	CS_DECLARE_RENDER_HOOK(RegisterPostWorldPrepassBatches);
	// Before the stock precipitation occlusion pass.
	CS_DECLARE_RENDER_HOOK(RegisterPrePrecipitationOcclusion);
	// After the stock precipitation occlusion pass; it runs in clear weather too.
	CS_DECLARE_RENDER_HOOK(RegisterPostPrecipitationOcclusion);

	// Start of Render_PreUI, before the world camera or frame targets are set.
	CS_DECLARE_RENDER_HOOK(RegisterPreWaterUpdate);

	// After the update-water callback returns.
	CS_DECLARE_RENDER_HOOK(RegisterPostWaterUpdate);
	// True while the engine's native UpdateWater pass (planar water reflections & displacement) is executing.
	[[nodiscard]] bool IsInWaterUpdate() noexcept;

	// Around each ProcessCommandBuffer replay (one technique bucket).
	CS_DECLARE_RENDER_HOOK(RegisterPreCommandBufferReplay);
	CS_DECLARE_RENDER_HOOK(RegisterPostCommandBufferReplay);

	enum class ShadowLightKind : std::uint8_t
	{
		kDirectional,
		kFrustum,   // spot
		kParabolic  // omnidirectional
	};
	// Bracket every Render of that light kind, whatever its mask.
	CS_DECLARE_RENDER_HOOK(RegisterPreShadowLightRender, ShadowLightKind a_kind, );
	CS_DECLARE_RENDER_HOOK(RegisterPostShadowLightRender, ShadowLightKind a_kind, );

	using LocalShadowLightCallback = std::function<void(RE::BSShadowLight&, ShadowLightKind)>;
	// After a spot or parabolic Render; that light's map is still bound.
	CS_DECLARE_HOOK(LocalShadowLightCallback, RegisterPostLocalShadowLightRender);

	using DirectionalShadowLightCallback = std::function<void(RE::BSShadowDirectionalLight&, std::uint32_t)>;
	// Runs right after the main sun's native Render(effectiveMask) and BEFORE PhysicalShadows::PostSunShadowRender
	// and SunShadowLights::Publish, so GPU-driven static cascades compose seamlessly into cached & published slices.
	CS_DECLARE_HOOK(DirectionalShadowLightCallback, RegisterSunShadowStaticPass);
	// After every directional Render (the main sun and focus shadows) with its mask; that light's map is still bound.
	CS_DECLARE_HOOK(DirectionalShadowLightCallback, RegisterPostDirectionalShadowLightRender);

	// Optional main-sun cascade caching hooks:
	// - a_preAccumulate runs at entry to main sun BSShadowDirectionalLight::AccumulateGeometry
	//   (after UpdateCamerasI). Returning a reduced cascade count (e.g. 2) temporarily narrows
	//   shadowMapCount only during AccumulateGeometry so skipped cascades incur zero CPU culling
	//   and leave zero undrained BSRenderPasses in shadowMapData[i].accumulator.
	// - a_preFilter / a_postRender wrap main sun BSShadowDirectionalLight::Render(7) before PostSunShadowRender.
	using SunShadowAccumulateFilter = std::uint32_t (*)(RE::BSShadowDirectionalLight&) noexcept;
	using SunShadowMaskFilter = std::uint32_t (*)(RE::BSShadowDirectionalLight&, std::uint32_t) noexcept;
	using SunShadowPostRenderHook = void (*)(RE::BSShadowDirectionalLight&, std::uint32_t) noexcept;
	bool SetSunShadowCascadeHooks(
		SunShadowAccumulateFilter a_preAccumulate,
		SunShadowMaskFilter a_preFilter,
		SunShadowPostRenderHook a_postRender) noexcept;

	// Start of Render_UI, before the ImageSpace chain.
	CS_DECLARE_RENDER_HOOK(RegisterPreImagespace);

	// Right before the engine's tone mapping (ImageSpaceEffectHDR::Render), after upscaling and in linear HDR space.
	CS_DECLARE_RENDER_HOOK(RegisterPreTonemap);
	// Logical RenderTargetID feeding ImageSpaceEffectHDR::Render during PreTonemap (kMain if unavailable).
	[[nodiscard]] std::int32_t GetActiveTonemapSourceTarget() noexcept;
	// True while executing inside ImageSpaceEffectHDR(CS)::Render on the render thread.
	[[nodiscard]] bool IsInsideTonemap() noexcept;

	// Phase P5-A (V-1 / V-2): When CS SSR/RT Reflections owns deferred reflections, skip the 4 vanilla
	// ISSSLR passes (Prepass/Raytracing/BlurH/BlurV) while preserving group 11 (BSWATER_SSLR_RAY) & Split Composite.
	void SetVanillaDeferredSSLRSuppressed(bool a_suppressed) noexcept;
	[[nodiscard]] bool IsVanillaDeferredSSLRSuppressed() noexcept;
	// When CS PostProcessing owns HDR exposure & bloom, skip the vanilla ImageSpaceEffectHDR(CS) bloom blur chain.
	void SetVanillaBloomSuppressed(bool a_suppressed) noexcept;
	[[nodiscard]] bool IsVanillaBloomSuppressed() noexcept;

	// Right after the engine's tone mapping, on pause frames too. Its target is still bound and holds the scene alone;
	// a separate upscaler may keep the interface in a layer of its own from here on, and then RT0 never has the scene.
	CS_DECLARE_RENDER_HOOK(RegisterPostTonemap);

	// Scene is final, before the post-AA interface draws; not on pause frames.
	CS_DECLARE_RENDER_HOOK(RegisterPreInterface);

	// Once per Render_UI: after pre-interface, else before post-imagespace on pause.
	CS_DECLARE_RENDER_HOOK(RegisterSceneFinal);

	// After Render_UI returns, which includes the post-AA interface draws.
	CS_DECLARE_RENDER_HOOK(RegisterPostImagespace);

	// After all sky and cloud draws in the main color target, before water and alpha.
	CS_DECLARE_RENDER_HOOK(RegisterPostForwardSky);

	// After every engine ResetState, including loading-screen and UI callers.
	CS_DECLARE_RENDER_HOOK(RegisterPostResetState);

#undef CS_DECLARE_RENDER_HOOK
#undef CS_DECLARE_HOOK

	// One world batch-4 bucket: every pass in it shares the technique.
	struct HeldPrepassBucket
	{
		RE::BSBatchRenderer* renderer;
		RE::BSRenderPass* head;
		std::uint32_t technique;
		bool alpha;
	};
	using PrepassBucketPredicate = bool (*)(std::uint32_t a_technique) noexcept;
	using HeldPrepassBucketsCallback = std::function<void(std::span<const HeldPrepassBucket>)>;

	// Holds matching world batch-4 buckets; replays them after opaque decals.
	bool RegisterWorldPrepassHold(
		PrepassBucketPredicate a_predicate,
		HeldPrepassBucketsCallback a_replay,
		HookPriority a_priority = HookPriority::Default);
	bool RegisterWorldPrepassHold(
		Feature& a_owner,
		PrepassBucketPredicate a_predicate,
		HeldPrepassBucketsCallback a_replay,
		HookPriority a_priority = HookPriority::Default);
	// Draws a held bucket via the engine; valid only inside the replay callback.
	void ReplayHeldPrepassBucket(const HeldPrepassBucket& a_bucket);

	// Returns true to suppress one opaque world Z-prepass draw (replaced by GPU-driven Z-prepass).
	using ZPrepassSuppressPredicate = bool (*)(const RE::BSGeometry& a_geometry) noexcept;
	bool RegisterWorldZPrepassSuppress(
		ZPrepassSuppressPredicate a_predicate,
		HookPriority a_priority = HookPriority::Default);

	// Vertex shader for one opaque world Z-prepass draw; null keeps the engine's.
	using ZPrepassVertexShaderSelector = ID3D11VertexShader* (*)(const RE::BSGeometry& a_geometry) noexcept;
	// The first non-null selection binds for that draw only.
	bool RegisterWorldZPrepassVertexShader(
		ZPrepassVertexShaderSelector a_selector,
		HookPriority a_priority = HookPriority::Default);

	// PS for alpha-tested Z-prepass draws; null keeps the engine's.
	using ZPrepassPixelShaderSelector = ID3D11PixelShader* (*)() noexcept;
	// The first non-null selection binds for that draw only.
	bool RegisterAlphaTestZPrepassPixelShader(
		ZPrepassPixelShaderSelector a_selector,
		HookPriority a_priority = HookPriority::Default);

	// Install the post-dirty-state deferred draw anchor.
	bool EnsureDeferredDrawAnchorInstalled();

	// Installs lightweight native engine CPU phase timing brackets (SunShadowAccumulate, PrePass, Lights, Composite, Render_UI).
	bool EnsureEngineCpuPhaseHooksInstalled();
}
