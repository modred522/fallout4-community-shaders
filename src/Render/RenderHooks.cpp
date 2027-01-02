#include "Render/RenderHooks.h"

#include "Log.h"
#include "Render/Engine.h"
#include "Render/EngineCallSite.h"
#include "Render/FrameProfiler.h"
#include "Render/HookRegistry.h"
#include "Render/RuntimeCallback.h"
#include "Render/Scene/FrontEndSceneCuller.h"
#include "Render/ShaderInjection.h"
#include "Utils/CSUtil.h"

#include "RE/B/BSGeometry.h"
#include "RE/B/BSShadowFrustumLight.h"
#include "RE/B/BSShadowParabolicLight.h"
#include "RE/I/ImageSpaceManager.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <winrt/base.h>

namespace
{
	auto* L = cs::log::Get("cs.hooks");
}

namespace cs::engine
{
	namespace
	{
		template <class Callback>
		struct BasicPrioritizedCallback
		{
			HookPriority priority;
			Callback cb;
			Feature* owner;
		};

		constexpr std::size_t kShadowLightKindCount = 3;

		bool EnsureDeferredPrePassInstalled();
		bool EnsureDeferredLightsImplInstalled();
		bool EnsureDeferredCompositeInstalled();
		bool EnsureForwardSkyInstalled();
		bool EnsureSecondCompositeInstalled();
		bool EnsurePrecipitationOcclusionInstalled();
		bool EnsureImagespaceInstalled();
		bool EnsureTonemapInstalled();
		bool EnsurePreInterfaceInstalled();
		bool EnsureSunShadowAccumulateInstalled();
		bool EnsureSunShadowRenderInstalled();
		bool EnsureDoZPrePassInstalled();
		bool EnsurePrepassHoldInstalled();
		bool EnsureWaterUpdateInstalled();
		bool EnsureCommandBufferRouteInstalled();
		bool EnsureResetStateInstalled();
		bool EnsureShadowLightRenderInstalled(ShadowLightKind a_kind);

		template <class Callback>
		struct BasicHookPoint
		{
			const char* name;
			std::vector<BasicPrioritizedCallback<Callback>> callbacks;
			bool (*ensureInstalled)();
			// Per-bucket replay points stay inside one pass and keep the cache.
			bool passBoundary = true;
		};
		using HookPoint = BasicHookPoint<RenderHookCallback>;

		HookPoint g_postDeferredPrePass{ "PostDeferredPrePass", {}, EnsureDeferredPrePassInstalled };
		HookPoint g_preDeferredPrePass{ "PreDeferredPrePass", {}, EnsureDeferredPrePassInstalled };
		HookPoint g_preDeferredLightsImpl{ "PreDeferredLightsImpl", {}, EnsureDeferredLightsImplInstalled };
		HookPoint g_postDeferredLightsImpl{ "PostDeferredLightsImpl", {}, EnsureDeferredLightsImplInstalled };
		HookPoint g_preDeferredComposite{ "PreDeferredComposite", {}, EnsureDeferredCompositeInstalled };
		HookPoint g_postDeferredComposite{ "PostDeferredComposite", {}, EnsureDeferredCompositeInstalled };
		HookPoint g_preSecondDeferredComposite{ "PreSecondDeferredComposite", {}, EnsureSecondCompositeInstalled };
		HookPoint g_postForwardSky{ "PostForwardSky", {}, EnsureForwardSkyInstalled };
		HookPoint g_preImagespace{ "PreImagespace", {}, EnsureImagespaceInstalled };
		HookPoint g_preTonemap{ "PreTonemap", {}, EnsureTonemapInstalled };
		HookPoint g_postTonemap{ "PostTonemap", {}, EnsureTonemapInstalled };
		std::int32_t g_activeTonemapSourceTarget = static_cast<std::int32_t>(RE::BSGraphics::RenderTargetID::kMain);
		bool g_insideTonemap = false;
		std::atomic_bool g_suppressVanillaSSLR{ false };
		std::atomic_bool g_suppressVanillaBloom{ false };
		bool g_vanillaSSLRHooksInstalled = false;
		bool g_vanillaBloomHooksInstalled = false;
		HookPoint g_preInterface{ "PreInterface", {}, EnsurePreInterfaceInstalled };
		HookPoint g_sceneFinal{ "SceneFinal", {}, [] { return EnsureImagespaceInstalled() && EnsurePreInterfaceInstalled(); } };
		HookPoint g_postImagespace{ "PostImagespace", {}, EnsureImagespaceInstalled };
		HookPoint g_prePrecipitationOcclusion{ "PrePrecipitationOcclusion", {}, EnsurePrecipitationOcclusionInstalled };
		HookPoint g_postPrecipitationOcclusion{ "PostPrecipitationOcclusion", {}, EnsurePrecipitationOcclusionInstalled };
		HookPoint g_postSunShadowRender{ "PostSunShadowRender", {}, EnsureSunShadowRenderInstalled };
		HookPoint g_postWorldZPrepass{ "PostWorldZPrepass", {}, EnsureDoZPrePassInstalled };
		HookPoint g_postWorldPrepassBatches{ "PostWorldPrepassBatches", {}, EnsurePrepassHoldInstalled };
		BasicHookPoint<DirectionalShadowLightCallback> g_sunShadowStaticPass{
			"SunShadowStaticPass", {}, EnsureSunShadowRenderInstalled, true
		};
		HookPoint g_preWaterUpdate{ "PreWaterUpdate", {}, EnsureWaterUpdateInstalled };
		HookPoint g_postWaterUpdate{ "PostWaterUpdate", {}, EnsureWaterUpdateInstalled };
		HookPoint g_preCommandBufferReplay{ "PreCommandBufferReplay", {}, EnsureCommandBufferRouteInstalled, false };
		HookPoint g_postCommandBufferReplay{ "PostCommandBufferReplay", {}, EnsureCommandBufferRouteInstalled, false };
		const auto makeShadowPoints = [](const char* a_prefix) {
			return std::array<HookPoint, kShadowLightKindCount>{
				HookPoint{ a_prefix, {}, [] { return EnsureShadowLightRenderInstalled(ShadowLightKind::kDirectional); } },
				HookPoint{ a_prefix, {}, [] { return EnsureShadowLightRenderInstalled(ShadowLightKind::kFrustum); } },
				HookPoint{ a_prefix, {}, [] { return EnsureShadowLightRenderInstalled(ShadowLightKind::kParabolic); } }
			};
		};
		auto g_preShadowLightRender = makeShadowPoints("PreShadowLightRender");
		auto g_postShadowLightRender = makeShadowPoints("PostShadowLightRender");
		// The caller's boundary follows right after; no second invalidation.
		BasicHookPoint<LocalShadowLightCallback> g_postLocalShadowLightRender{
			"PostLocalShadowLightRender", {},
			[] { return EnsureShadowLightRenderInstalled(ShadowLightKind::kFrustum) && EnsureShadowLightRenderInstalled(ShadowLightKind::kParabolic); },
			false
		};
		// Focus shadows reuse the sun's array right after; no boundary of its own.
		BasicHookPoint<DirectionalShadowLightCallback> g_postDirectionalShadowLightRender{
			"PostDirectionalShadowLightRender", {}, [] { return EnsureShadowLightRenderInstalled(ShadowLightKind::kDirectional); }, false
		};
		SunShadowAccumulateFilter g_sunShadowAccumulateFilter = nullptr;
		SunShadowMaskFilter g_sunShadowMaskFilter = nullptr;
		SunShadowPostRenderHook g_sunShadowPostRender = nullptr;
		HookPoint g_postResetState{ "PostResetState", {}, EnsureResetStateInstalled };
		struct PrepassHold
		{
			HookPriority priority;
			PrepassBucketPredicate predicate;
			HeldPrepassBucketsCallback replay;
			std::vector<HeldPrepassBucket> held;
			Feature* owner;
		};

		std::vector<PrepassHold> g_prepassHolds;
		struct ZPrepassSuppressEntry
		{
			HookPriority priority;
			ZPrepassSuppressPredicate predicate;
		};
		std::vector<ZPrepassSuppressEntry> g_zPrepassSuppressors;
		struct ZPrepassShaderSelection
		{
			HookPriority priority;
			ZPrepassVertexShaderSelector selector;
		};
		std::vector<ZPrepassShaderSelection> g_zPrepassShaders;
		struct ZPrepassPixelShaderSelection
		{
			HookPriority priority;
			ZPrepassPixelShaderSelector selector;
		};
		std::vector<ZPrepassPixelShaderSelection> g_zPrepassPixelShaders;
		bool g_alphaZPrepassDrawInstalled = false;
		bool g_prePassInstalled = false;
		bool g_insideDeferredPrePass = false;
		bool g_prepassHoldInstalled = false;
		bool g_doZPrePassInstalled = false;
		bool g_insideWorldZPrepass = false;
		bool g_zPrepassDrawInstalled = false;
		bool g_insideWorldPrepassBatch = false;
		bool g_lightsImplInstalled = false;
		bool g_compositeInstalled = false;
		bool g_deferredDrawAnchorInstalled = false;
		bool g_drawProfilingInstalled = false;
		bool g_drawFlushInstalled = false;
		bool g_forwardSkyInstalled = false;
		bool g_secondCompositeInstalled = false;
		bool g_precipitationOcclusionInstalled = false;
		bool g_imagespaceInstalled = false;
		bool g_preInterfaceInstalled = false;
		bool g_sunShadowRenderInstalled = false;
		bool g_sunShadowAccumulateInstalled = false;
		bool g_frustumShadowRenderInstalled = false;
		bool g_parabolicShadowRenderInstalled = false;
		bool g_waterUpdateInstalled = false;
		bool g_resetStateInstalled = false;
		bool g_insideDeferredLightsImpl = false;
		bool g_inWaterUpdate = false;
		bool g_sceneFinalPending = false;

		// Registration closes when the first render hook runs.
		const DWORD g_registrationThreadId = ::GetCurrentThreadId();
		std::atomic_bool g_registrationClosed{ false };

		void MarkRegistrationClosed() noexcept
		{
			g_registrationClosed.store(true, std::memory_order_relaxed);
		}

		bool RegistrationAllowed(const char* a_where)
		{
			const bool onStartupThread = (::GetCurrentThreadId() == g_registrationThreadId);
			const bool stillOpen = !g_registrationClosed.load(std::memory_order_relaxed);
			assert(onStartupThread && "RenderHooks registration must run on the startup thread");
			assert(stillOpen && "RenderHooks registration must finish before render hooks fire");
			if (!onStartupThread || !stillOpen) {
				L->error("Rejected RenderHooks registration for {} (late or off-thread)", a_where);
				return false;
			}
			return true;
		}

		template <class Callback>
		bool Register(BasicHookPoint<Callback>& a_point, Callback a_callback, HookPriority a_priority, Feature* a_owner)
		{
			if (!RegistrationAllowed(a_point.name) || !a_point.ensureInstalled())
				return false;
			InsertByPriority(a_point.callbacks, BasicPrioritizedCallback<Callback>{ a_priority, std::move(a_callback), a_owner });
			return true;
		}

		// Engine pass boundaries and plugin GPU work may replace cached bindings.
		class ScopedPassBoundary
		{
		public:
			explicit ScopedPassBoundary(bool a_active = true) noexcept :
				_active(a_active)
			{}
			~ScopedPassBoundary()
			{
				if (_active)
					InvalidateShaderInjectionBindings();
			}
			ScopedPassBoundary(const ScopedPassBoundary&) = delete;
			ScopedPassBoundary& operator=(const ScopedPassBoundary&) = delete;

		private:
			bool _active;
		};

		// Callbacks run inside engine frames, so failures are logged, not unwound.
		template <class Callback, class... Args>
		void Dispatch(const BasicHookPoint<Callback>& a_point, const char* a_label, Args&... a_args) noexcept
		{
			const ScopedPassBoundary boundary{ a_point.passBoundary };
			for (const auto& entry : a_point.callbacks)
				render::RunRenderCallback(entry.owner, a_label, [&] { entry.cb(a_args...); });
		}

		class PostDispatchScope
		{
		public:
			explicit PostDispatchScope(
				const HookPoint& a_callbacks, const char* a_label) noexcept :
				_callbacks(a_callbacks),
				_label(a_label)
			{}
			~PostDispatchScope() noexcept
			{
				Dispatch(_callbacks, _label);
			}

			PostDispatchScope(const PostDispatchScope&) = delete;
			PostDispatchScope& operator=(const PostDispatchScope&) = delete;

		private:
			const HookPoint& _callbacks;
			const char* _label;
		};

		struct DeferredPrePass_Hook
		{
			static void thunk()
			{
				MarkRegistrationClosed();
				const ScopedEngineCpuPhase cpuPhase{ EngineCpuPhase::kDeferredPrePass };
				Dispatch(g_preDeferredPrePass, "Deferred prepass pre");
				{
					const util::ScopedValue insidePrePass{ g_insideDeferredPrePass, true };
					func();
				}
				Dispatch(g_postDeferredPrePass, "Deferred prepass post");
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct DeferredLightsImpl_Hook
		{
			static void thunk()
			{
				MarkRegistrationClosed();
				const ScopedEngineCpuPhase cpuPhase{ EngineCpuPhase::kDeferredLights };
				const PostDispatchScope post(g_postDeferredLightsImpl, "Deferred-lights post");
				Dispatch(g_preDeferredLightsImpl, "Deferred-lights pre");
				{
					const ScopedEngineCpuPhase vanillaPhase{ EngineCpuPhase::kVanillaDeferredLights };
					const util::ScopedValue phase{ g_insideDeferredLightsImpl, true };
					func();
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Routes flush once, then draw; command-buffer records bind their own state.
		enum class DrawRoute : std::uint8_t
		{
			kNone,
			kTriShape,
			kTriShapeIndexed,
			kTriShapeLargeIndices,
			kInstancedTriShape,
			kDynamicTriShape,
			kParticleShaderTriShape,
			kCommandBuffer,
			kCommandBufferRecord
		};

		thread_local DrawRoute t_drawRoute = DrawRoute::kNone;

		// Injection binds made inside the scope are restored when its draw returns.
		class DrawRouteScope
		{
		public:
			explicit DrawRouteScope(DrawRoute a_route) noexcept :
				_previous(std::exchange(t_drawRoute, a_route))
			{
				if (const auto* state = GetGraphicsState())
					BeginShaderInjectionFrame(state->frameCount);
			}
			~DrawRouteScope() { t_drawRoute = _previous; }

			DrawRouteScope(const DrawRouteScope&) = delete;
			DrawRouteScope& operator=(const DrawRouteScope&) = delete;

		private:
			DrawRoute _previous;
			ScopedPixelShaderInjectionBindings _bindings;
		};

		template <DrawRoute Route, auto Draw, class = decltype(Draw)>
		struct DrawRouteScope_Hook;

		template <DrawRoute Route, auto Draw, class... Args>
		struct DrawRouteScope_Hook<Route, Draw, void (RE::BSGraphics::Renderer::*)(Args...)>
		{
			static void thunk(RE::BSGraphics::Renderer* a_this, Args... a_args)
			{
				if constexpr (Route == DrawRoute::kCommandBuffer)
					Dispatch(g_preCommandBufferReplay, "Command buffer replay pre");
				{
					const DrawRouteScope scope(Route);
					func(a_this, a_args...);
					if constexpr (Route == DrawRoute::kTriShape || Route == DrawRoute::kTriShapeIndexed || Route == DrawRoute::kTriShapeLargeIndices) {
						const auto inst = GetActiveInjectionTessellationInstancing();
						const auto second = GetActiveInjectionSecondPass();
						if ((inst.instanceCount > 1u && inst.restHull && inst.context) || second.context) {
							auto* replayContext = second.context ? second.context : inst.context;
							const auto argsTuple = std::forward_as_tuple(a_args...);
							const auto* shape = std::get<0>(argsTuple);
							RE::BSGraphics::IndexBuffer* ib = shape ? shape->indexBuffer : nullptr;
							if constexpr (Route == DrawRoute::kTriShapeIndexed) {
								if (auto* overrideIb = std::get<3>(argsTuple))
									ib = overrideIb;
							}
							UINT startIndex = static_cast<UINT>(std::get<1>(argsTuple));
							const auto numTriangles = static_cast<UINT>(std::get<2>(argsTuple));
							ID3D11Buffer* boundIb = nullptr;
							DXGI_FORMAT ibFormat = DXGI_FORMAT_UNKNOWN;
							UINT boundIbOffset = 0u;
							replayContext->IAGetIndexBuffer(&boundIb, &ibFormat, &boundIbOffset);
							if (boundIb)
								boundIb->Release();
							if (ib && ib->dataOffset > boundIbOffset) {
								const UINT indexSize = (ibFormat == DXGI_FORMAT_R32_UINT) ? 4u : 2u;
								startIndex += (ib->dataOffset - boundIbOffset) / indexSize;
							}
							INT baseVertex = 0;
							if (shape && shape->vertexBuffer) {
								ID3D11Buffer* boundVb = nullptr;
								UINT vbStride = 0u;
								UINT boundVbOffset = 0u;
								replayContext->IAGetVertexBuffers(0u, 1u, &boundVb, &vbStride, &boundVbOffset);
								if (boundVb)
									boundVb->Release();
								if (vbStride > 0u && shape->vertexBuffer->dataOffset > boundVbOffset) {
									baseVertex = static_cast<INT>((shape->vertexBuffer->dataOffset - boundVbOffset) / vbStride);
								}
							}
							if (boundIb && numTriangles > 0u) {
								if (inst.instanceCount > 1u && inst.restHull && inst.context) {
									static bool s_loggedTriShapeInst = false;
									if (!s_loggedTriShapeInst) {
										s_loggedTriShapeInst = true;
										L->info("WaterEffects/Tess: immediate sub-patch instancing active (route={}, instances={}, tris={}, startIdx={}, baseVtx={}, ibDataOff={}, boundIbOff={}).",
											static_cast<unsigned>(Route), inst.instanceCount, numTriangles, startIndex, baseVertex, ib ? ib->dataOffset : 0u, boundIbOffset);
									}
									inst.context->HSSetShader(inst.restHull, nullptr, 0);
									inst.context->DrawIndexedInstanced(numTriangles * 3u, inst.instanceCount - 1u, startIndex, baseVertex, 0u);
								}
								if (second.context) {
									ApplyInjectionSecondPass(second);
									second.context->DrawIndexed(numTriangles * 3u, startIndex, baseVertex);
								}
							}
						}
					} else if constexpr (Route == DrawRoute::kInstancedTriShape) {
						if (const auto second = GetActiveInjectionSecondPass(); second.context) {
							const auto argsTuple = std::forward_as_tuple(a_args...);
							const auto* shape = std::get<0>(argsTuple);
							const auto* ib = shape ? shape->indexBuffer : nullptr;
							UINT startIndex = static_cast<UINT>(std::get<1>(argsTuple));
							const auto numTriangles = static_cast<UINT>(std::get<2>(argsTuple));
							const auto instanceCount = static_cast<UINT>(std::get<3>(argsTuple));
							ID3D11Buffer* boundIb = nullptr;
							DXGI_FORMAT ibFormat = DXGI_FORMAT_UNKNOWN;
							UINT boundIbOffset = 0u;
							second.context->IAGetIndexBuffer(&boundIb, &ibFormat, &boundIbOffset);
							if (boundIb)
								boundIb->Release();
							if (ib && ib->dataOffset > boundIbOffset) {
								const UINT indexSize = (ibFormat == DXGI_FORMAT_R32_UINT) ? 4u : 2u;
								startIndex += (ib->dataOffset - boundIbOffset) / indexSize;
							}
							INT baseVertex = 0;
							if (shape && shape->vertexBuffer) {
								ID3D11Buffer* boundVb = nullptr;
								UINT vbStride = 0u;
								UINT boundVbOffset = 0u;
								second.context->IAGetVertexBuffers(0u, 1u, &boundVb, &vbStride, &boundVbOffset);
								if (boundVb)
									boundVb->Release();
								if (vbStride > 0u && shape->vertexBuffer->dataOffset > boundVbOffset) {
									baseVertex = static_cast<INT>((shape->vertexBuffer->dataOffset - boundVbOffset) / vbStride);
								}
							}
							if (boundIb && numTriangles > 0u && instanceCount > 0u) {
								ApplyInjectionSecondPass(second);
								second.context->DrawIndexedInstanced(numTriangles * 3u, instanceCount, startIndex, baseVertex, 0u);
							}
						}
					} else if constexpr (Route == DrawRoute::kDynamicTriShape) {
						if (const auto second = GetActiveInjectionSecondPass(); second.context) {
							const auto argsTuple = std::forward_as_tuple(a_args...);
							const auto& drawData = std::get<1>(argsTuple);
							UINT startIndex = static_cast<UINT>(std::get<2>(argsTuple));
							const auto numTriangles = static_cast<UINT>(std::get<3>(argsTuple));
							const auto* ib = std::get<4>(argsTuple);
							ID3D11Buffer* boundIb = nullptr;
							DXGI_FORMAT ibFormat = DXGI_FORMAT_UNKNOWN;
							UINT boundIbOffset = 0u;
							second.context->IAGetIndexBuffer(&boundIb, &ibFormat, &boundIbOffset);
							if (boundIb)
								boundIb->Release();
							if (ib && ib->dataOffset > boundIbOffset) {
								const UINT indexSize = (ibFormat == DXGI_FORMAT_R32_UINT) ? 4u : 2u;
								startIndex += (ib->dataOffset - boundIbOffset) / indexSize;
							}
							INT baseVertex = 0;
							ID3D11Buffer* boundVb = nullptr;
							UINT vbStride = 0u;
							UINT boundVbOffset = 0u;
							second.context->IAGetVertexBuffers(0u, 1u, &boundVb, &vbStride, &boundVbOffset);
							if (boundVb)
								boundVb->Release();
							if (vbStride > 0u && drawData.offset > boundVbOffset) {
								baseVertex = static_cast<INT>((drawData.offset - boundVbOffset) / vbStride);
							}
							if (boundIb && numTriangles > 0u) {
								ApplyInjectionSecondPass(second);
								second.context->DrawIndexed(numTriangles * 3u, startIndex, baseVertex);
							}
						}
					}
				}
				if constexpr (Route == DrawRoute::kCommandBuffer)
					Dispatch(g_postCommandBufferReplay, "Command buffer replay post");
			}
			static inline REL::Relocation<void(RE::BSGraphics::Renderer*, Args...)> func;
			static inline bool installed = false;
		};

		// Replaces a record's context draw; its bindings are final at this point.
		template <auto Draw, class... Args>
		void STDMETHODCALLTYPE CommandBufferRecordDraw(ID3D11DeviceContext* a_context, Args... a_args)
		{
			const DrawRouteScope scope(DrawRoute::kCommandBufferRecord);
			if (g_deferredDrawAnchorInstalled)
				DispatchInjectionsForBoundPixelShader(a_context);
			if constexpr (std::is_same_v<decltype(Draw), decltype(&ID3D11DeviceContext::DrawIndexed)>) {
				if (const auto inst = GetActiveInjectionTessellationInstancing(); inst.instanceCount > 1u) {
					const auto argsTuple = std::forward_as_tuple(a_args...);
					static bool s_loggedCmdBufInst = false;
					if (!s_loggedCmdBufInst) {
						s_loggedCmdBufInst = true;
						L->info("WaterEffects/Tess: command-buffer sub-patch instancing active (instances={}, idxCount={}, startIdx={}, baseVtx={}).",
							inst.instanceCount, std::get<0>(argsTuple), std::get<1>(argsTuple), std::get<2>(argsTuple));
					}
					a_context->DrawIndexedInstanced(
						std::get<0>(argsTuple), inst.instanceCount, std::get<1>(argsTuple), std::get<2>(argsTuple), 0u);
					return;
				}
			}
			(a_context->*Draw)(a_args...);
			if (const auto second = GetActiveInjectionSecondPass(); second.context == a_context) {
				ApplyInjectionSecondPass(second);
				(a_context->*Draw)(a_args...);
			}
		}

		struct SetDirtyStates_Hook
		{
			static void thunk(bool a_outputStateOnly, bool a_compute)
			{
				const bool dispatches = g_deferredDrawAnchorInstalled && t_drawRoute != DrawRoute::kNone && t_drawRoute != DrawRoute::kCommandBuffer;
				const ScopedEngineDrawFlush flush(a_outputStateOnly, a_compute, dispatches);
				func(a_outputStateOnly, a_compute);
				if (g_drawProfilingInstalled && !a_outputStateOnly && !a_compute)
					render::profiling::RecordDraw();
				if (dispatches) {
					auto* rendererData = RE::BSGraphics::GetRendererData();
					auto* context = rendererData ? reinterpret_cast<ID3D11DeviceContext*>(rendererData->context) : nullptr;
					DispatchInjectionsForBoundPixelShader(context);
				}
			}
			static inline REL::Relocation<decltype(&RE::BSGraphics::SetDirtyStates)> func;
		};

		struct ResetState_Hook
		{
			static void thunk(RE::BSGraphics::Renderer* a_this)
			{
				func(a_this);
				Dispatch(g_postResetState, "Post reset state");
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		constexpr std::size_t kImageSpaceRenderVtableSlot = 1;

		std::atomic<std::uint64_t> g_sslrSkippedCount{ 0 };
		std::atomic<std::uint64_t> g_bloomSkippedCount{ 0 };

		template <std::size_t Slot>
		struct SkipVanillaSSLR_Hook
		{
			static void thunk(RE::ImageSpaceEffect* a_this, RE::BSTriShape* a_geometry, RE::ImageSpaceEffectParam* a_param)
			{
				if (g_suppressVanillaSSLR.load(std::memory_order_acquire)) {
					const auto n = g_sslrSkippedCount.fetch_add(1, std::memory_order_relaxed) + 1;
					if (n == 4 || (n % 2400) == 0) {
						L->info("Phase P5-A (V-1): skipped vanilla ISSSLR Render calls total={}.", n);
					}
					return;
				}
				func(a_this, a_geometry, a_param);
			}
			static inline std::uintptr_t vtable = 0;
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <std::size_t Slot>
		struct SkipVanillaBloom_Hook
		{
			static void thunk(RE::ImageSpaceEffect* a_this, RE::BSTriShape* a_geometry, RE::ImageSpaceEffectParam* a_param)
			{
				if (g_insideTonemap && g_suppressVanillaBloom.load(std::memory_order_acquire)) {
					const auto n = g_bloomSkippedCount.fetch_add(1, std::memory_order_relaxed) + 1;
					if (n == 1 || (n % 600) == 0) {
						L->info("Phase P5-A (V-2): skipped vanilla ISHDR bloom Render calls total={}.", n);
					}
					return;
				}
				func(a_this, a_geometry, a_param);
			}
			static inline std::uintptr_t vtable = 0;
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct TonemapCS_Hook
		{
			static void thunk(RE::ImageSpaceEffect* a_this, RE::BSTriShape* a_geometry, RE::ImageSpaceEffectParam* a_param)
			{
				std::int32_t sourceTarget = static_cast<std::int32_t>(RE::BSGraphics::RenderTargetID::kMain);
				if (const auto* manager = RE::ImageSpaceManager::GetSingleton(); manager && manager->mainTarget >= 0) {
					sourceTarget = manager->mainTarget;
				}
				const util::ScopedValue scopedSource{ g_activeTonemapSourceTarget, sourceTarget };
				Dispatch(g_preTonemap, "TonemapCS pre");
				{
					const util::ScopedValue scopedInside{ g_insideTonemap, true };
					func(a_this, a_geometry, a_param);
				}
				Dispatch(g_postTonemap, "TonemapCS post");
			}
			static inline std::uintptr_t vtable = 0;
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <template <std::size_t> class HookTemplate, std::size_t... Is>
		bool InstallUniqueRenderSkipSlot(std::uintptr_t a_vtable, std::index_sequence<Is...>)
		{
			bool installed = false;
			(void)(([&]() {
				if (installed)
					return;
				using H = HookTemplate<Is>;
				if (H::vtable == a_vtable) {
					installed = true;
					return;
				}
				if (H::vtable == 0) {
					H::vtable = a_vtable;
					REL::Relocation<std::uintptr_t> vtbl{ a_vtable };
					H::func = vtbl.write_vfunc(kImageSpaceRenderVtableSlot, H::thunk);
					installed = true;
				}
			}()),
				...);
			return installed;
		}

		void EnsureVanillaSSLRSkipHooksInstalled()
		{
			if (g_vanillaSSLRHooksInstalled)
				return;
			auto* manager = RE::ImageSpaceManager::GetSingleton();
			if (!manager || manager->effectList.empty())
				return;
			using E = RE::ImageSpaceManager::ImageSpaceEffectEnum;
			constexpr std::array kEffects{
				E::EFFECT_SHADER_SSR_PREPASS,
				E::EFFECT_SHADER_SSR_RAYTRACING,
				E::EFFECT_SHADER_SSR_BLURH,
				E::EFFECT_SHADER_SSR_BLURV
			};
			std::size_t hooked = 0;
			for (const auto id : kEffects) {
				auto* effect = manager->GetEffect(id);
				if (!effect)
					continue;
				const auto vtable = *reinterpret_cast<const std::uintptr_t*>(effect);
				if (vtable && InstallUniqueRenderSkipSlot<SkipVanillaSSLR_Hook>(vtable, std::make_index_sequence<4>{}))
					++hooked;
			}
			if (hooked > 0) {
				g_vanillaSSLRHooksInstalled = true;
				L->info("Phase P5-A (V-1): installed vanilla ISSSLR skip hooks ({} effect vtables; preserves group 11 water SSR).", hooked);
			}
		}

		void EnsureVanillaBloomSkipHooksInstalled()
		{
			if (g_vanillaBloomHooksInstalled)
				return;
			auto* manager = RE::ImageSpaceManager::GetSingleton();
			if (!manager || manager->effectList.empty())
				return;
			using E = RE::ImageSpaceManager::ImageSpaceEffectEnum;
			// Ensure ImageSpaceEffectHDRCS (if active on this config) also brackets g_insideTonemap.
			if (auto* hdrCs = manager->GetEffect(E::EFFECT_HDR_CS)) {
				const auto hdrVtable = RE::VTABLE::ImageSpaceEffectHDR[0].address();
				const auto hdrCsVtable = *reinterpret_cast<const std::uintptr_t*>(hdrCs);
				if (hdrCsVtable && hdrCsVtable != hdrVtable && TonemapCS_Hook::vtable == 0) {
					TonemapCS_Hook::vtable = hdrCsVtable;
					REL::Relocation<std::uintptr_t> vtbl{ hdrCsVtable };
					TonemapCS_Hook::func = vtbl.write_vfunc(kImageSpaceRenderVtableSlot, TonemapCS_Hook::thunk);
					L->info("Phase P5-A (V-2): installed ImageSpaceEffectHDRCS::Render tonemap bracket.");
				}
			}
			constexpr std::array kBloomEffects{
				E::EFFECT_BRIGHTPASS_BLUR15,
				E::EFFECT_BRIGHTPASS_BLUR15_480x270CS,
				E::EFFECT_BRIGHTPASS_HDR_BLUR15_320x180CS,
				E::EFFECT_BRIGHTPASS_HDR_BLUR15_480x270CS,
				E::EFFECT_BRIGHTPASS_HDR_BLUR15_1024x1024CS
			};
			std::size_t hooked = 0;
			for (const auto id : kBloomEffects) {
				auto* effect = manager->GetEffect(id);
				if (!effect)
					continue;
				const auto vtable = *reinterpret_cast<const std::uintptr_t*>(effect);
				if (vtable && InstallUniqueRenderSkipSlot<SkipVanillaBloom_Hook>(vtable, std::make_index_sequence<6>{}))
					++hooked;
			}
			if (hooked > 0) {
				g_vanillaBloomHooksInstalled = true;
				L->info("Phase P5-A (V-2): installed vanilla ISHDR bloom skip hooks ({} blur vtables, gated strictly to g_insideTonemap).", hooked);
			}
		}

		struct DeferredComposite_Hook
		{
			static void thunk()
			{
				MarkRegistrationClosed();
				EnsureVanillaSSLRSkipHooksInstalled();
				const ScopedEngineCpuPhase cpuPhase{ EngineCpuPhase::kDeferredComposite };
				Dispatch(g_preDeferredComposite, "Deferred composite pre");
				func();
				Dispatch(g_postDeferredComposite, "Deferred composite post");
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// DeferredComposite's only t15 (logical 40) bind; precedes the second pass.
		struct SecondCompositeBind_Hook
		{
			static void thunk(
				RE::BSGraphics::RenderTargetManager* a_this,
				std::uint32_t a_slot,
				std::int32_t a_logicalID,
				RE::BSGraphics::TextureAddressMode a_mode,
				bool a_useDepth)
			{
				Dispatch(g_preSecondDeferredComposite, "Second deferred composite pre");
				func(a_this, a_slot, a_logicalID, a_mode, a_useDepth);
			}
			static inline REL::Relocation<void(
				RE::BSGraphics::RenderTargetManager*, std::uint32_t, std::int32_t,
				RE::BSGraphics::TextureAddressMode, bool)>
				func;
		};

		void DispatchSceneFinal() noexcept
		{
			if (std::exchange(g_sceneFinalPending, false))
				Dispatch(g_sceneFinal, "Scene final");
		}

		struct Imagespace_Hook
		{
			static void thunk()
			{
				MarkRegistrationClosed();
				EnsureVanillaBloomSkipHooksInstalled();
				const ScopedEngineCpuPhase cpuPhase{ EngineCpuPhase::kRenderUI };
				Dispatch(g_preImagespace, "Imagespace pre");
				g_sceneFinalPending = true;
				func();
				// Pause frames skip the pre-interface point.
				DispatchSceneFinal();
				Dispatch(g_postImagespace, "Imagespace post");
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Tonemap_Hook
		{
			static void thunk(RE::ImageSpaceEffect* a_this, RE::BSTriShape* a_geometry, RE::ImageSpaceEffectParam* a_param)
			{
				std::int32_t sourceTarget = static_cast<std::int32_t>(RE::BSGraphics::RenderTargetID::kMain);
				if (const auto* manager = RE::ImageSpaceManager::GetSingleton(); manager && manager->mainTarget >= 0) {
					sourceTarget = manager->mainTarget;
				}
				const util::ScopedValue scopedSource{ g_activeTonemapSourceTarget, sourceTarget };
				Dispatch(g_preTonemap, "Tonemap pre");
				{
					const util::ScopedValue scopedInside{ g_insideTonemap, true };
					func(a_this, a_geometry, a_param);
				}
				Dispatch(g_postTonemap, "Tonemap post");
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Render_UI marks the scene final here, before the post-AA interface draws.
		struct PreInterface_Hook
		{
			static void thunk(RE::BSGraphics::RenderTargetManager* a_this, bool a_enabled)
			{
				func(a_this, a_enabled);
				Dispatch(g_preInterface, "Pre interface");
				DispatchSceneFinal();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct PrecipitationOcclusion_Hook
		{
			static void thunk()
			{
				MarkRegistrationClosed();
				Dispatch(g_prePrecipitationOcclusion, "Precipitation occlusion pre");
				func();
				Dispatch(g_postPrecipitationOcclusion, "Precipitation occlusion post");
				// Occlusion capture runs BSUtilityShader / custom render passes before DeferredPrePass;
				// invalidate frame-binding shadow state so PreDeferredPrePass & DFPrepass always rebind VS/PS slots cleanly.
				InvalidateShaderInjectionBindings();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		[[nodiscard]] const RE::BSShadowDirectionalLight* GetSunShadowLight() noexcept
		{
			const auto* scene = GetWorldShadowSceneNode();
			return scene ? scene->directionalShadowLight : nullptr;
		}

		// Binary-verified across OG 1.10.163 (0x28ca7d0), NG 1.10.984 (0x20f32f0), AE 1.11.240 (0x2250400).
		// Culls & accumulates shadowMapData[0..shadowMapCount-1] into each cascade's BSShaderAccumulator.
		constexpr REL::VariantID kSunShadowAccumulateGeometry{ 1390075, 2319338 };

		struct SunShadowAccumulate_Hook
		{
			static void thunk(RE::BSShadowDirectionalLight* a_this, RE::BSCullingProcess* a_cullingProcess)
			{
				const bool isMainSun = a_this && a_this == GetSunShadowLight();
				const auto startTicks = isMainSun ? FrontEndSceneCuller::QpcNow() : 0LL;
				if (isMainSun && g_sunShadowAccumulateFilter) {
					const std::uint32_t originalCount = a_this->shadowMapCount;
					const std::uint32_t effectiveCount = g_sunShadowAccumulateFilter(*a_this);
					if (effectiveCount == 0u) {
						// Phase O3-4: DXR ortho sun cascades own forward/froxel/skylighting/SSS -> skip 100% vanilla sun CPU culling!
						FrontEndSceneCuller::RecordPhaseTicks(EngineCpuPhase::kSunShadowAccum, FrontEndSceneCuller::QpcNow() - startTicks);
						return;
					}
					if (effectiveCount < originalCount) {
						const util::ScopedValue scopedCount{ a_this->shadowMapCount, effectiveCount };
						func(a_this, a_cullingProcess);
						FrontEndSceneCuller::RecordPhaseTicks(EngineCpuPhase::kSunShadowAccum, FrontEndSceneCuller::QpcNow() - startTicks);
						return;
					}
				}
				func(a_this, a_cullingProcess);
				if (isMainSun) {
					FrontEndSceneCuller::RecordPhaseTicks(EngineCpuPhase::kSunShadowAccum, FrontEndSceneCuller::QpcNow() - startTicks);
				}
			}
			static inline REL::Relocation<void(RE::BSShadowDirectionalLight*, RE::BSCullingProcess*)> func;
		};

		// The sun's Render(7) is the only directional render in DeferredLightsImpl.
		struct SunShadowRender_Hook
		{
			static void thunk(RE::BSShadowDirectionalLight* a_this, std::uint32_t a_mask)
			{
				Dispatch(g_preShadowLightRender[static_cast<std::size_t>(ShadowLightKind::kDirectional)], "Directional shadow light pre");
				constexpr std::uint32_t kMainSunMask = 7;
				const bool isMainSun = (a_mask == kMainSunMask && g_insideDeferredLightsImpl && a_this && a_this == GetSunShadowLight());
				const auto startTicks = isMainSun ? FrontEndSceneCuller::QpcNow() : 0LL;
				std::uint32_t effectiveMask = a_mask;
				if (isMainSun && g_sunShadowMaskFilter)
					effectiveMask = g_sunShadowMaskFilter(*a_this, a_mask);
				if (!isMainSun || effectiveMask != 0u) {
					func(a_this, effectiveMask);
				}
				if (isMainSun) {
					if (effectiveMask != 0u && !g_sunShadowStaticPass.callbacks.empty()) {
						RE::BSShadowDirectionalLight& light = *a_this;
						auto mask = effectiveMask;
						Dispatch(g_sunShadowStaticPass, "Sun shadow static pass", light, mask);
					}
					if (g_sunShadowPostRender)
						g_sunShadowPostRender(*a_this, effectiveMask);
					Dispatch(g_postSunShadowRender, "Post sun shadow render");
					FrontEndSceneCuller::RecordPhaseTicks(EngineCpuPhase::kSunShadowRender, FrontEndSceneCuller::QpcNow() - startTicks);
				}
				if (a_this) {
					RE::BSShadowDirectionalLight& light = *a_this;
					auto mask = a_mask;
					Dispatch(g_postDirectionalShadowLightRender, "Directional shadow light post (light)", light, mask);
				}
				Dispatch(g_postShadowLightRender[static_cast<std::size_t>(ShadowLightKind::kDirectional)], "Directional shadow light post");
			}
			static inline REL::Relocation<void(RE::BSShadowDirectionalLight*, std::uint32_t)> func;
		};

		// Local lights have no stock-caller boundary to preserve.
		template <ShadowLightKind Kind, class Light>
		struct LocalShadowRender_Hook
		{
			static void thunk(Light* a_this, std::uint32_t a_mask)
			{
				const ScopedEngineCpuPhase localShadowPhase{ EngineCpuPhase::kLocalShadowRender };
				Dispatch(g_preShadowLightRender[static_cast<std::size_t>(Kind)], "Local shadow light pre");
				func(a_this, a_mask);
				RE::BSShadowLight& light = *a_this;
				auto kind = Kind;
				Dispatch(g_postLocalShadowLightRender, "Local shadow light post (light)", light, kind);
				Dispatch(g_postShadowLightRender[static_cast<std::size_t>(Kind)], "Local shadow light post");
			}
			static inline REL::Relocation<void(Light*, std::uint32_t)> func;
		};

		// DrawWorld::Forward renders sky batch 7, then cloud group 14; water and alpha follow.
		struct ForwardSkyGroup_Hook
		{
			static void thunk(
				RE::BSShaderAccumulator* a_accumulator,
				std::uint32_t a_group,
				bool a_alpha)
			{
				func(a_accumulator, a_group, a_alpha);
				Dispatch(g_postForwardSky, "Forward sky post");
			}
			static inline REL::Relocation<void(RE::BSShaderAccumulator*, std::uint32_t, bool)> func;
		};

		// Render_PreUI calls the water callback before world setup.
		struct UpdateWaterFunc_Hook
		{
			using Callback = RE::DrawWorld::UpdateWaterFunc;

			static void Invoke(RE::BSGeometryListCullingProcess* a_cullingProcess)
			{
				MarkRegistrationClosed();
				Dispatch(g_preWaterUpdate, "Pre water update");
				{
					const util::ScopedValue inWater{ g_inWaterUpdate, true };
					original.load(std::memory_order_acquire)(a_cullingProcess);
				}
				Dispatch(g_postWaterUpdate, "Post water update");
			}

			static void thunk(Callback a_callback)
			{
				original.store(a_callback, std::memory_order_release);
				func(a_callback ? &Invoke : nullptr);
			}

			static inline REL::Relocation<decltype(thunk)> func;
			static inline std::atomic<Callback> original{ nullptr };
		};

		// World accumulator batch 4; the first-person call is left alone.
		struct WorldPrepassBatches_Hook
		{
			static void thunk(RE::BSShaderAccumulator* a_accumulator, std::int32_t a_shaderType, bool a_alpha, std::int32_t a_group)
			{
				for (auto& hold : g_prepassHolds)
					hold.held.clear();
				{
					const util::ScopedValue phase{ g_insideWorldPrepassBatch, true };
					func(a_accumulator, a_shaderType, a_alpha, a_group);
				}
				if (!a_alpha && a_shaderType == 4 && a_accumulator && !a_accumulator->firstPerson) {
					Dispatch(g_postWorldPrepassBatches, "Post world prepass batches");
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Sole RenderPassImpl caller: every command-buffer-less bucket.
		struct PrepassBucket_Hook
		{
			static bool thunk(RE::BSBatchRenderer* a_renderer, RE::BSRenderPass* a_head, std::uint32_t a_technique, bool a_alpha)
			{
				if (g_insideWorldPrepassBatch) {
					for (auto& hold : g_prepassHolds) {
						if (hold.owner && !hold.owner->IsHealthy())
							continue;
						if (hold.predicate(a_technique)) {
							hold.held.push_back({ a_renderer, a_head, a_technique, a_alpha });
							return false;
						}
					}
				}
				return func(a_renderer, a_head, a_technique, a_alpha);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct WorldOpaqueDecals_Hook
		{
			static void thunk(RE::BSShaderAccumulator* a_accumulator)
			{
				// Decal-group G-buffer must exist first; its Z-prepass depth is already set.
				func(a_accumulator);
				for (auto& hold : g_prepassHolds) {
					if (hold.held.empty())
						continue;
					const ScopedPassBoundary boundary;
					if (!render::RunRenderCallback(hold.owner, "Prepass hold replay", [&] {
							hold.replay(hold.held);
						})) {
						render::RunRenderCallback(nullptr, "Stock prepass replay", [&] {
							for (const auto& bucket : hold.held)
								ReplayHeldPrepassBucket(bucket);
						});
					}
					hold.held.clear();
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Main-world DoZPrePass bracket so suppressors & GPU-driven Z-prepass ignore cubemap/secondary cameras.
		struct DoZPrePass_Hook
		{
			static void thunk(
				RE::BSGraphics::Renderer* a_this,
				RE::NiCamera* a_world,
				RE::NiCamera* a_firstPerson,
				float a_1,
				float a_2,
				float a_3,
				float a_4)
			{
				const bool isMainWorld = g_insideDeferredPrePass;
				const auto startTicks = isMainWorld ? FrontEndSceneCuller::QpcNow() : 0LL;
				{
					const util::ScopedValue inside{ g_insideWorldZPrepass, isMainWorld };
					func(a_this, a_world, a_firstPerson, a_1, a_2, a_3, a_4);
				}
				if (isMainWorld) {
					Dispatch(g_postWorldZPrepass, "World Z-prepass post");
					FrontEndSceneCuller::RecordPhaseTicks(EngineCpuPhase::kDoZPrePass, FrontEndSceneCuller::QpcNow() - startTicks);
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// DoZPrePass world-camera opaque loop; first-person entries are left alone.
		struct WorldZPrepassDraw_Hook
		{
			static void thunk(
				RE::BSGraphics::RendererShadowState& a_state,
				RE::BSGraphics::ZPrePassDrawData& a_data,
				std::uint64_t& a_vertexDesc,
				std::uint16_t& a_cullMode,
				std::uint16_t& a_depthBiasMode)
			{
				// RegisterObject_Standard, the sole producer, queues &geometry->world.
				const auto* object = reinterpret_cast<const RE::NiAVObject*>(
					reinterpret_cast<std::uintptr_t>(a_data.world) - offsetof(RE::NiAVObject, world));
				const auto& geometry = static_cast<const RE::BSGeometry&>(*object);
				if (g_insideWorldZPrepass) {
					for (const auto& entry : g_zPrepassSuppressors) {
						if (entry.predicate(geometry))
							return;
					}
				}
				ID3D11VertexShader* shader = nullptr;
				for (const auto& entry : g_zPrepassShaders) {
					if ((shader = entry.selector(geometry)))
						break;
				}
				auto* context = shader ? GetImmediateContext() : nullptr;
				if (!context)
					return func(a_state, a_data, a_vertexDesc, a_cullMode, a_depthBiasMode);
				winrt::com_ptr<ID3D11VertexShader> engineShader;
				context->VSGetShader(engineShader.put(), nullptr, nullptr);
				context->VSSetShader(shader, nullptr, 0);
				func(a_state, a_data, a_vertexDesc, a_cullMode, a_depthBiasMode);
				context->VSSetShader(engineShader.get(), nullptr, 0);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		bool EnsureWaterUpdateInstalled()
		{
			return EnsureDetourInstalled<UpdateWaterFunc_Hook>(
				g_waterUpdateInstalled, RE::ID::DrawWorld::SetUpdateWaterFunc, "DrawWorld::SetUpdateWaterFunc");
		}

		bool EnsureResetStateInstalled()
		{
			return EnsureDetourInstalled<ResetState_Hook>(
				g_resetStateInstalled, RE::ID::BSGraphics::Renderer::ResetState, "BSGraphics::Renderer::ResetState");
		}

		bool EnsureForwardSkyInstalled()
		{
			return EnsureCallSitesInstalled<ForwardSkyGroup_Hook>(g_forwardSkyInstalled,
				std::array{ CallSiteAnchor{ "DrawWorld::Forward cloud group", RE::ID::DrawWorld::Forward,
					{ 0x2C9, 0x2D5, 0x2D5 }, RE::ID::BSShaderAccumulator::RenderGeometryGroup } },
				"DrawWorld::Forward cloud group call (post-sky boundary)");
		}

		bool EnsureSecondCompositeInstalled()
		{
			return EnsureCallSitesInstalled<SecondCompositeBind_Hook>(g_secondCompositeInstalled,
				std::array{ CallSiteAnchor{ "DrawWorld::DeferredComposite t15 bind before second composite",
					RE::ID::DrawWorld::DeferredComposite, { 0x7E4, 0x812, 0x812 },
					RE::ID::BSGraphics::RenderTargetManager::SetTextureRenderTarget } },
				"DrawWorld::DeferredComposite t15 bind (pre-second-composite boundary)");
		}

		// Call-site wraps keep Render_UI's entry free for other mods' detours.
		bool EnsureImagespaceInstalled()
		{
			constexpr auto kCallee = RE::ID::DrawWorld::Render_UICallee;
			return EnsureCallSitesInstalled<Imagespace_Hook>(g_imagespaceInstalled,
				std::array{
					CallSiteAnchor{ "Main::DrawWorld_And_UI -> Render_UI", RE::ID::Main::DrawWorld_And_UI, { 0x163, 0x182, 0x182 }, kCallee },
					CallSiteAnchor{ "Main::DrawGamePause -> Render_UI", RE::ID::Main::DrawGamePause, { 0x103, 0xEA, 0xEA }, kCallee },
					CallSiteAnchor{ "Main::DrawGamePause -> Render_UI (second)", RE::ID::Main::DrawGamePause, { 0x1A7, 0x18E, 0x18E }, kCallee } },
				"Render_UI call sites (imagespace boundary)");
		}

		bool EnsureTonemapInstalled()
		{
			constexpr std::size_t kRenderVtableSlot = 1;
			static bool installed = false;
			if (!std::exchange(installed, true)) {
				stl::write_vfunc<kRenderVtableSlot, Tonemap_Hook>(RE::VTABLE::ImageSpaceEffectHDR[0]);
				L->info("Hook installed on ImageSpaceEffectHDR::Render (vtable slot {})", kRenderVtableSlot);
			}
			return true;
		}

		bool EnsurePreInterfaceInstalled()
		{
			return EnsureCallSitesInstalled<PreInterface_Hook>(g_preInterfaceInstalled,
				std::array{ CallSiteAnchor{ "DrawWorld::Render_UI -> SetUseDynamicResolutionViewportAsDefaultViewport",
					RE::ID::DrawWorld::Render_UI, { 0xE1, 0xC5, 0xC5 },
					RE::ID::BSGraphics::RenderTargetManager::SetUseDynamicResolutionViewportAsDefaultViewport } },
				"DrawWorld::Render_UI resolve call (pre-interface boundary)");
		}

		bool EnsurePrecipitationOcclusionInstalled()
		{
			return EnsureDetourInstalled<PrecipitationOcclusion_Hook>(
				g_precipitationOcclusionInstalled, RE::ID::Precipitation::RenderOcclusionMap, "Precipitation::RenderOcclusionMap");
		}

		bool EnsureDeferredLightsImplInstalled()
		{
			return EnsureDetourInstalled<DeferredLightsImpl_Hook>(
				g_lightsImplInstalled, RE::ID::DrawWorld::DeferredLightsImpl, "DrawWorld::DeferredLightsImpl");
		}

		constexpr std::size_t kShadowRenderVtableSlot = 10;

		// Render is slot 10 on every shadow light; refuse a layout that disagrees.
		template <class Hook>
		bool EnsureShadowRenderInstalled(
			bool& a_installed,
			const auto& a_vtable,
			REL::VariantID a_render,
			const char* a_name)
		{
			if (a_installed) {
				return true;
			}
			REL::Relocation<std::uintptr_t> vtable{ a_vtable[0] };
			const auto slot = vtable.address() + kShadowRenderVtableSlot * sizeof(std::uintptr_t);
			const auto expected = a_render.address();
			if (*reinterpret_cast<const std::uintptr_t*>(slot) != expected) {
				L->error("{} vtable slot {} is not Render ({:#x}); shadow render hook unavailable", a_name, kShadowRenderVtableSlot, expected);
				return false;
			}
			stl::write_vfunc<kShadowRenderVtableSlot, Hook>(a_vtable[0]);
			a_installed = Hook::func.address() != 0;
			if (!a_installed) {
				L->error("Hook failed on {}::Render", a_name);
				return false;
			}
			L->info("Hook installed on {}::Render (vtable slot {})", a_name, kShadowRenderVtableSlot);
			return true;
		}

		bool EnsureSunShadowAccumulateInstalled()
		{
			return EnsureDetourInstalled<SunShadowAccumulate_Hook>(
				g_sunShadowAccumulateInstalled, kSunShadowAccumulateGeometry, "BSShadowDirectionalLight::AccumulateGeometry");
		}

		bool EnsureSunShadowRenderInstalled()
		{
			return EnsureDeferredLightsImplInstalled() &&
			       EnsureShadowRenderInstalled<SunShadowRender_Hook>(
					   g_sunShadowRenderInstalled,
					   RE::VTABLE::BSShadowDirectionalLight,
					   RE::ID::BSShadowDirectionalLight::Render,
					   "BSShadowDirectionalLight");
		}

		bool EnsureShadowLightRenderInstalled(ShadowLightKind a_kind)
		{
			switch (a_kind) {
			case ShadowLightKind::kDirectional:
				return EnsureSunShadowRenderInstalled();
			case ShadowLightKind::kFrustum:
				return EnsureShadowRenderInstalled<LocalShadowRender_Hook<ShadowLightKind::kFrustum, RE::BSShadowFrustumLight>>(
					g_frustumShadowRenderInstalled,
					RE::VTABLE::BSShadowFrustumLight,
					RE::ID::BSShadowFrustumLight::Render,
					"BSShadowFrustumLight");
			case ShadowLightKind::kParabolic:
				return EnsureShadowRenderInstalled<LocalShadowRender_Hook<ShadowLightKind::kParabolic, RE::BSShadowParabolicLight>>(
					g_parabolicShadowRenderInstalled,
					RE::VTABLE::BSShadowParabolicLight,
					RE::ID::BSShadowParabolicLight::Render,
					"BSShadowParabolicLight");
			}
			return false;
		}

		bool EnsureDeferredPrePassInstalled()
		{
			return EnsureDetourInstalled<DeferredPrePass_Hook>(
				g_prePassInstalled, RE::ID::DrawWorld::DeferredPrePass, "DrawWorld::DeferredPrePass");
		}

		bool EnsureDeferredCompositeInstalled()
		{
			return EnsureDetourInstalled<DeferredComposite_Hook>(
				g_compositeInstalled, RE::ID::DrawWorld::DeferredComposite, "DrawWorld::DeferredComposite");
		}

		bool EnsurePrepassHoldInstalled()
		{
			constexpr std::array kAnchors{
				CallSiteAnchor{
					.name = "DeferredPrePass -> world BSShaderAccumulator::RenderBatches",
					.function = RE::ID::DrawWorld::DeferredPrePass,
					.offset = { 0x36A, 0x371, 0x371 },
					.target = RE::ID::BSShaderAccumulator::RenderBatches },
				CallSiteAnchor{
					.name = "DeferredPrePass -> world BSShaderAccumulator::RenderOpaqueDecals",
					.function = RE::ID::DrawWorld::DeferredPrePass,
					.offset = { 0x384, 0x38B, 0x38B },
					.target = RE::ID::BSShaderAccumulator::RenderOpaqueDecals },
				CallSiteAnchor{
					.name = "BSBatchRenderer::RenderBatches -> RenderPassImpl",
					.function = RE::ID::BSBatchRenderer::RenderBatches,
					.offset = { 0xD0, 0x257, 0x257 },
					.target = RE::ID::BSBatchRenderer::RenderPassImpl }
			};
			return EnsureDeferredPrePassInstalled() &&
			       EnsureInstalled(g_prepassHoldInstalled, "world batch-4 render, bucket render and opaque decals (prepass hold)", [&] {
					   return InstallCallSiteHooks<WorldPrepassBatches_Hook, WorldOpaqueDecals_Hook, PrepassBucket_Hook>(kAnchors);
				   });
		}

		// Binds the selected alpha-test PS for one draw and restores the engine's.
		class ScopedAlphaTestPixelShader
		{
		public:
			ScopedAlphaTestPixelShader()
			{
				ID3D11PixelShader* shader = nullptr;
				for (const auto& entry : g_zPrepassPixelShaders) {
					if ((shader = entry.selector()))
						break;
				}
				_context = shader ? GetImmediateContext() : nullptr;
				if (!_context)
					return;
				_context->PSGetShader(_engineShader.put(), nullptr, nullptr);
				_context->PSSetShader(shader, nullptr, 0);
			}
			~ScopedAlphaTestPixelShader()
			{
				if (_context)
					_context->PSSetShader(_engineShader.get(), nullptr, 0);
			}

			ScopedAlphaTestPixelShader(const ScopedAlphaTestPixelShader&) = delete;
			ScopedAlphaTestPixelShader& operator=(const ScopedAlphaTestPixelShader&) = delete;

		private:
			ID3D11DeviceContext* _context = nullptr;
			winrt::com_ptr<ID3D11PixelShader> _engineShader;
		};

		// DoZPrePass alpha-test loops; the PS is bound once per loop.
		struct AlphaTestZPrepassDraw_Hook
		{
			static void thunk(
				RE::BSGraphics::RendererShadowState& a_state,
				void* a_data,
				std::uint64_t& a_vertexDesc,
				std::uint16_t& a_cullMode,
				std::uint16_t& a_depthBiasMode,
				void* a_samplers)
			{
				const ScopedAlphaTestPixelShader scope;
				func(a_state, a_data, a_vertexDesc, a_cullMode, a_depthBiasMode, a_samplers);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Inline merge-instanced alpha-test loop; ends in a context Draw.
		void STDMETHODCALLTYPE InstancedAlphaTestZPrepassDraw(ID3D11DeviceContext* a_context, UINT a_vertexCount, UINT a_start)
		{
			const ScopedAlphaTestPixelShader scope;
			a_context->Draw(a_vertexCount, a_start);
		}

		bool EnsureAlphaTestZPrepassDrawInstalled()
		{
			if (g_alphaZPrepassDrawInstalled)
				return true;
			constexpr CallSiteAnchor kFirstPersonDraw{
				.name = "DoZPrePass -> first-person alpha-test Z-prepass draw",
				.function = RE::ID::BSGraphics::Renderer::DoZPrePass,
				.offset = { 0x315, 0x314, 0x314 },
				.target = RE::ID::BSGraphics::RenderAlphaTestZPrePass
			};
			constexpr CallSiteAnchor kWorldDraw{
				.name = "DoZPrePass -> world alpha-test Z-prepass draw",
				.function = RE::ID::BSGraphics::Renderer::DoZPrePass,
				.offset = { 0x553, 0x553, 0x553 },
				.target = RE::ID::BSGraphics::RenderAlphaTestZPrePass
			};
			constexpr ContextCallSiteAnchor kInstancedDraw{
				.name = "DoZPrePass -> merge-instanced alpha-test ID3D11DeviceContext::Draw",
				.function = RE::ID::BSGraphics::Renderer::DoZPrePass,
				.offset = { 0xF61, 0x101A, 0x101A },
				.target = { 0x68 }
			};
			// Prove every site before patching any.
			const auto draws = ResolveSharedCallSites(std::array{ kFirstPersonDraw, kWorldDraw });
			if (!draws) {
				L->error("Alpha-test Z-prepass draw hook unavailable: {}", draws.error());
				return false;
			}
			const auto instanced = ResolveCallSite(kInstancedDraw);
			if (!instanced) {
				L->error("Alpha-test Z-prepass draw hook unavailable: {}", instanced.error());
				return false;
			}
			if (const auto redirected = RedirectContextCall(*instanced, reinterpret_cast<std::uintptr_t>(&InstancedAlphaTestZPrepassDraw)); !redirected) {
				L->error("Alpha-test Z-prepass draw hook unavailable: {}", redirected.error());
				return false;
			}
			for (const auto site : *draws)
				stl::write_thunk_call<AlphaTestZPrepassDraw_Hook>(site);
			g_alphaZPrepassDrawInstalled = true;
			L->info("Hooks installed on {}, {} and {}", kFirstPersonDraw.name, kWorldDraw.name, kInstancedDraw.name);
			return true;
		}

		bool EnsureDoZPrePassInstalled()
		{
			return EnsureDeferredPrePassInstalled() &&
			       EnsureDetourInstalled<DoZPrePass_Hook>(
					   g_doZPrePassInstalled, RE::ID::BSGraphics::Renderer::DoZPrePass, "BSGraphics::Renderer::DoZPrePass");
		}

		bool EnsureWorldZPrepassDrawInstalled()
		{
			return EnsureCallSitesInstalled<WorldZPrepassDraw_Hook>(g_zPrepassDrawInstalled,
				std::array{ CallSiteAnchor{
					.name = "DoZPrePass -> world BSGraphics::RenderZPrePass",
					.function = RE::ID::BSGraphics::Renderer::DoZPrePass,
					.offset = { 0x429, 0x42A, 0x42A },
					.target = RE::ID::BSGraphics::RenderZPrePass } },
				"DoZPrePass world Z-prepass draw");
		}

		// FO4: SetDirtyStates is the native draw submission boundary on OG/NG/AE.
		bool EnsureDrawFlushInstalled()
		{
			return EnsureDetourInstalled<SetDirtyStates_Hook>(
				g_drawFlushInstalled, RE::ID::BSGraphics::SetDirtyStates, "BSGraphics::SetDirtyStates");
		}

		bool InstallCommandBufferRecordDraws()
		{
			static bool installed = false;
			using Context = ID3D11DeviceContext;
			const std::array redirects{
				ContextCallRedirect{
					.anchor = { .name = "ProcessCommandBuffer -> ID3D11DeviceContext::DrawIndexed",
						.function = RE::ID::BSGraphics::Renderer::ProcessCommandBuffer,
						.offset = { 0x919, 0x8F3, 0x8F3 },
						.target = { 0x60 } },
					.thunk = reinterpret_cast<std::uintptr_t>(&CommandBufferRecordDraw<&Context::DrawIndexed, UINT, UINT, INT>) },
				ContextCallRedirect{
					.anchor = { .name = "ProcessCommandBuffer -> ID3D11DeviceContext::Draw",
						.function = RE::ID::BSGraphics::Renderer::ProcessCommandBuffer,
						.offset = { 0x96F, 0x943, 0x943 },
						.target = { 0x68 } },
					.thunk = reinterpret_cast<std::uintptr_t>(&CommandBufferRecordDraw<&Context::Draw, UINT, UINT>) }
			};
			return EnsureInstalled(installed, "command-buffer record draws", [&] { return RedirectContextCalls(redirects); });
		}

		template <DrawRoute Route, auto Draw>
		bool InstallDrawRoute(REL::VariantID a_id, const char* a_name)
		{
			using Hook = DrawRouteScope_Hook<Route, Draw>;
			return EnsureDetourInstalled<Hook>(Hook::installed, a_id, a_name);
		}

		bool EnsureCommandBufferRouteInstalled()
		{
			return InstallDrawRoute<DrawRoute::kCommandBuffer, &RE::BSGraphics::Renderer::ProcessCommandBuffer>(
				RE::ID::BSGraphics::Renderer::ProcessCommandBuffer, "ProcessCommandBuffer");
		}

		bool InstallDrawRoutes()
		{
			using Renderer = RE::BSGraphics::Renderer;
			namespace ID = RE::ID::BSGraphics::Renderer;
			return InstallDrawRoute<DrawRoute::kTriShape, &Renderer::DrawTriShape>(
					   ID::DrawTriShape, "DrawTriShape") &&
			       InstallDrawRoute<DrawRoute::kTriShapeIndexed, &Renderer::DrawTriShapeIndexed>(
					   ID::DrawTriShapeIndexed, "DrawTriShapeIndexed") &&
			       InstallDrawRoute<DrawRoute::kTriShapeLargeIndices, &Renderer::DrawTriShapeLargeIndices>(
					   ID::DrawTriShapeLargeIndices, "DrawTriShapeLargeIndices") &&
			       InstallDrawRoute<DrawRoute::kInstancedTriShape, &Renderer::DrawInstancedTriShape>(
					   ID::DrawInstancedTriShape, "DrawInstancedTriShape") &&
			       InstallDrawRoute<DrawRoute::kDynamicTriShape, &Renderer::DrawDynamicTriShape>(
					   ID::DrawDynamicTriShape, "DrawDynamicTriShape") &&
			       InstallDrawRoute<DrawRoute::kParticleShaderTriShape, &Renderer::DrawParticleShaderTriShape>(
					   ID::DrawParticleShaderTriShape, "DrawParticleShaderTriShape") &&
			       EnsureCommandBufferRouteInstalled() &&
			       InstallCommandBufferRecordDraws();
		}

		void InstallDeferredDrawAnchor()
		{
			if (g_deferredDrawAnchorInstalled) {
				return;
			}
			if (!InstallDrawRoutes() || !EnsureDrawFlushInstalled()) {
				L->error("Deferred draw anchor unavailable");
				return;
			}
			g_deferredDrawAnchorInstalled = true;
			L->info("Hooks installed on engine draw routes and SetDirtyStates (deferred draw anchor)");
		}
	}

	bool EnsureDeferredDrawAnchorInstalled()
	{
		if (!RegistrationAllowed("DeferredDrawAnchor"))
			return false;
		InstallDeferredDrawAnchor();
		return g_deferredDrawAnchorInstalled;
	}

	bool EnsureEngineCpuPhaseHooksInstalled()
	{
		if (!RegistrationAllowed("EngineCpuPhaseHooks"))
			return false;
		const bool preOk = EnsureDeferredPrePassInstalled();
		const bool zOk = EnsureDoZPrePassInstalled();
		const bool lightsOk = EnsureDeferredLightsImplInstalled();
		const bool sunAccOk = EnsureSunShadowAccumulateInstalled();
		const bool sunRenOk = EnsureSunShadowRenderInstalled();
		const bool compOk = EnsureDeferredCompositeInstalled();
		const bool imgOk = EnsureImagespaceInstalled();
		return preOk && zOk && lightsOk && sunAccOk && sunRenOk && compOk && imgOk;
	}

	bool EnsureDrawProfilingInstalled()
	{
		if (g_drawProfilingInstalled)
			return true;
		if (!RegistrationAllowed("DrawProfiling") || !EnsureDrawFlushInstalled())
			return false;
		g_drawProfilingInstalled = true;
		return true;
	}

	bool RenderHookRegistrationAllowed(const char* a_where)
	{
		return RegistrationAllowed(a_where);
	}

#define CS_DEFINE_HOOK(Callback, name, point, ...)                                    \
	bool name(__VA_ARGS__ Callback callback, HookPriority priority)                   \
	{                                                                                 \
		return Register(point, std::move(callback), priority, nullptr);               \
	}                                                                                 \
	bool name(Feature& a_owner, __VA_ARGS__ Callback callback, HookPriority priority) \
	{                                                                                 \
		return Register(point, std::move(callback), priority, &a_owner);              \
	}
#define CS_DEFINE_RENDER_HOOK(name, point, ...) CS_DEFINE_HOOK(RenderHookCallback, name, point, __VA_ARGS__)

	CS_DEFINE_RENDER_HOOK(RegisterPostDeferredPrePass, g_postDeferredPrePass)
	CS_DEFINE_RENDER_HOOK(RegisterPreDeferredPrePass, g_preDeferredPrePass)
	CS_DEFINE_RENDER_HOOK(RegisterPreDeferredLightsImpl, g_preDeferredLightsImpl)
	CS_DEFINE_RENDER_HOOK(RegisterPostDeferredLightsImpl, g_postDeferredLightsImpl)
	CS_DEFINE_RENDER_HOOK(RegisterPreDeferredComposite, g_preDeferredComposite)
	CS_DEFINE_RENDER_HOOK(RegisterPostDeferredComposite, g_postDeferredComposite)
	CS_DEFINE_RENDER_HOOK(RegisterPreSecondDeferredComposite, g_preSecondDeferredComposite)
	CS_DEFINE_RENDER_HOOK(RegisterPreWaterUpdate, g_preWaterUpdate)
	CS_DEFINE_RENDER_HOOK(RegisterPostWaterUpdate, g_postWaterUpdate)

	bool IsInWaterUpdate() noexcept
	{
		return g_inWaterUpdate;
	}
	CS_DEFINE_RENDER_HOOK(RegisterPreCommandBufferReplay, g_preCommandBufferReplay)
	CS_DEFINE_RENDER_HOOK(RegisterPostCommandBufferReplay, g_postCommandBufferReplay)
	CS_DEFINE_RENDER_HOOK(RegisterPreShadowLightRender, g_preShadowLightRender[static_cast<std::size_t>(a_kind)], ShadowLightKind a_kind, )
	CS_DEFINE_RENDER_HOOK(RegisterPostShadowLightRender, g_postShadowLightRender[static_cast<std::size_t>(a_kind)], ShadowLightKind a_kind, )
	CS_DEFINE_RENDER_HOOK(RegisterPostResetState, g_postResetState)
	CS_DEFINE_RENDER_HOOK(RegisterPostForwardSky, g_postForwardSky)
	CS_DEFINE_RENDER_HOOK(RegisterPreImagespace, g_preImagespace)
	CS_DEFINE_RENDER_HOOK(RegisterPreTonemap, g_preTonemap)
	CS_DEFINE_RENDER_HOOK(RegisterPostTonemap, g_postTonemap)

	std::int32_t GetActiveTonemapSourceTarget() noexcept
	{
		return g_activeTonemapSourceTarget;
	}

	bool IsInsideTonemap() noexcept
	{
		return g_insideTonemap;
	}

	void SetVanillaDeferredSSLRSuppressed(bool a_suppressed) noexcept
	{
		g_suppressVanillaSSLR.store(a_suppressed, std::memory_order_release);
	}

	bool IsVanillaDeferredSSLRSuppressed() noexcept
	{
		return g_suppressVanillaSSLR.load(std::memory_order_acquire);
	}

	void SetVanillaBloomSuppressed(bool a_suppressed) noexcept
	{
		g_suppressVanillaBloom.store(a_suppressed, std::memory_order_release);
	}

	bool IsVanillaBloomSuppressed() noexcept
	{
		return g_suppressVanillaBloom.load(std::memory_order_acquire);
	}
	CS_DEFINE_RENDER_HOOK(RegisterPreInterface, g_preInterface)
	CS_DEFINE_RENDER_HOOK(RegisterSceneFinal, g_sceneFinal)
	CS_DEFINE_RENDER_HOOK(RegisterPostImagespace, g_postImagespace)
	CS_DEFINE_RENDER_HOOK(RegisterPostSunShadowRender, g_postSunShadowRender)
	CS_DEFINE_RENDER_HOOK(RegisterPostWorldZPrepass, g_postWorldZPrepass)
	CS_DEFINE_RENDER_HOOK(RegisterPostWorldPrepassBatches, g_postWorldPrepassBatches)
	CS_DEFINE_RENDER_HOOK(RegisterPrePrecipitationOcclusion, g_prePrecipitationOcclusion)
	CS_DEFINE_RENDER_HOOK(RegisterPostPrecipitationOcclusion, g_postPrecipitationOcclusion)

	CS_DEFINE_HOOK(LocalShadowLightCallback, RegisterPostLocalShadowLightRender, g_postLocalShadowLightRender)
	CS_DEFINE_HOOK(DirectionalShadowLightCallback, RegisterSunShadowStaticPass, g_sunShadowStaticPass)
	CS_DEFINE_HOOK(DirectionalShadowLightCallback, RegisterPostDirectionalShadowLightRender, g_postDirectionalShadowLightRender)

	bool SetSunShadowCascadeHooks(
		SunShadowAccumulateFilter a_preAccumulate,
		SunShadowMaskFilter a_preFilter,
		SunShadowPostRenderHook a_postRender) noexcept
	{
		if (!EnsureSunShadowRenderInstalled())
			return false;
		if (a_preAccumulate && !EnsureSunShadowAccumulateInstalled())
			return false;
		g_sunShadowAccumulateFilter = a_preAccumulate;
		g_sunShadowMaskFilter = a_preFilter;
		g_sunShadowPostRender = a_postRender;
		return true;
	}

#undef CS_DEFINE_RENDER_HOOK
#undef CS_DEFINE_HOOK

	static bool RegisterPrepassHold(
		PrepassBucketPredicate a_predicate,
		HeldPrepassBucketsCallback a_replay,
		HookPriority a_priority,
		Feature* a_owner)
	{
		if (!RegistrationAllowed("WorldPrepassHold") || !EnsurePrepassHoldInstalled())
			return false;
		InsertByPriority(g_prepassHolds, PrepassHold{ a_priority, a_predicate, std::move(a_replay), {}, a_owner });
		return true;
	}

	bool RegisterWorldPrepassHold(
		PrepassBucketPredicate a_predicate,
		HeldPrepassBucketsCallback a_replay,
		HookPriority a_priority)
	{
		return RegisterPrepassHold(a_predicate, std::move(a_replay), a_priority, nullptr);
	}

	bool RegisterWorldPrepassHold(
		Feature& a_owner,
		PrepassBucketPredicate a_predicate,
		HeldPrepassBucketsCallback a_replay,
		HookPriority a_priority)
	{
		return RegisterPrepassHold(a_predicate, std::move(a_replay), a_priority, &a_owner);
	}

	void ReplayHeldPrepassBucket(const HeldPrepassBucket& a_bucket)
	{
		PrepassBucket_Hook::func(a_bucket.renderer, a_bucket.head, a_bucket.technique, a_bucket.alpha);
	}

	bool RegisterAlphaTestZPrepassPixelShader(ZPrepassPixelShaderSelector a_selector, HookPriority a_priority)
	{
		if (!RegistrationAllowed("AlphaTestZPrepassPixelShader") || !EnsureAlphaTestZPrepassDrawInstalled())
			return false;
		InsertByPriority(g_zPrepassPixelShaders, ZPrepassPixelShaderSelection{ a_priority, a_selector });
		return true;
	}

	bool RegisterWorldZPrepassSuppress(ZPrepassSuppressPredicate a_predicate, HookPriority a_priority)
	{
		if (!RegistrationAllowed("WorldZPrepassSuppress") || !EnsureDoZPrePassInstalled() || !EnsureWorldZPrepassDrawInstalled())
			return false;
		InsertByPriority(g_zPrepassSuppressors, ZPrepassSuppressEntry{ a_priority, a_predicate });
		return true;
	}

	bool RegisterWorldZPrepassVertexShader(ZPrepassVertexShaderSelector a_selector, HookPriority a_priority)
	{
		if (!RegistrationAllowed("WorldZPrepassVertexShader") || !EnsureWorldZPrepassDrawInstalled())
			return false;
		InsertByPriority(g_zPrepassShaders, ZPrepassShaderSelection{ a_priority, a_selector });
		return true;
	}

}
