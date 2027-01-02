#include "SceneEngine.h"

#include "Clustered/ClusterGrid.h"
#include "Log.h"
#include "Menu/I18n.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "Render/Annotation.h"
#include "Render/D3D12/D3D12Backend.h"
#include "Render/Engine.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameDispatcher.h"
#include "Render/FrameProfiler.h"
#include "Render/LightingRenderPasses.h"
#include "Render/Occlusion/OccluderBatch.h"
#include "Render/Occlusion/OccluderClassify.h"
#include "Render/Occlusion/OccluderScene.h"
#include "Render/Occlusion/PrecipitationOcclusion.h"
#include "Render/RenderExtents.h"
#include "Render/RenderHooks.h"
#include "Render/Scene/ClusterGeometryPool.h"
#include "Render/Scene/FrontEndSceneCuller.h"
#include "Render/Scene/SharedHiZ.h"
#include "Render/Scene/StaticSceneRegistry.h"
#include "Render/ShaderInjection.h"
#include "Render/SharedDataLayout.h"
#include "Render/SubstrateSlots.h"
#include "StaticPhysicsCompound.h"
#include "Telemetry/Telemetry.h"
#include "UI/NativeOverlay.h"
#include "UI/NativeWidgetsBridge.h"
#include "VanillaEnginePerfHooks.h"

#include <RE/B/BSPreCulledObjects.h>

#include <format>

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.sceneengine");

		// SceneEngine batches static architecture and mid/small props down to ~11 cm radius (8 game units).
		constexpr float kSceneEngineMinRadius = 8.0f;

		constexpr std::array kDxrDebugViews{
			FeatureDebugView{ "dxr-normal", "DXR 1.1: World Hit Normal", FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ "dxr-albedo", "DXR 1.1: Material Summary Albedo", FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ "dxr-kind", "DXR 1.1: 5-Layer TLAS Classification", FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ "dxr-depth-diff", "DXR 1.1: 1:1 Depth Alignment vs CanonicalDepth", FeatureDebugViewKind::kFullscreen }
		};

		[[nodiscard]] bool SuppressGBufferRenderPass(const engine::LightingRenderPassesCall& a_call) noexcept
		{
			if (!a_call.property || !a_call.geometry || !a_call.accumulator)
				return false;
			if (a_call.renderMode != static_cast<std::uint32_t>(RE::BSShaderManager::etRenderMode::kDeferredGBuffer))
				return false;
			return engine::StaticSceneRegistry::TrySuppressForGBuffer(
				*a_call.property, *a_call.geometry, *a_call.accumulator);
		}

		[[nodiscard]] bool SuppressDistantActorFarShadow(
			const RE::BSGeometry& a_geometry,
			const RE::BSShaderAccumulator& a_accumulator) noexcept
		{
			return scene_engine::DynamicVisibilityThrottle::GetSingleton()->ShouldSkipDistantActorPass(
				a_geometry, a_accumulator);
		}

		struct AutoRegister
		{
			AutoRegister() { FeatureManager::Get().Register(SceneEngine::GetSingleton()); }
		};
		static AutoRegister _autoRegister;
	}

	SceneEngine* SceneEngine::GetSingleton()
	{
		// Immortal NoDestructor singleton so CRT exit under LdrpLoaderLock never invokes D3D12/D3D11 COM Release/Unmap.
		static auto* instance = new SceneEngine();
		return instance;
	}

	bool SceneEngine::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	void SceneEngine::Load()
	{
		const auto hooks = engine::InstallOcclusionCaptureHooks();
		for (const auto& hook : hooks) {
			if (!hook.installed && hook.required) {
				FailLoad("Required occlusion scene hooks unavailable: " + hook.name);
				return;
			}
		}

		const bool preOk = engine::RegisterPreDeferredPrePass(
			*this,
			[this] { OnPreDeferredPrePass(); },
			engine::HookPriority::Default);
		const bool suppressOk = engine::RegisterWorldZPrepassSuppress(
			&engine::StaticSceneRegistry::TrySuppressForZPrepass,
			engine::HookPriority::Default);
		const bool postZOk = engine::RegisterPostWorldZPrepass(
			*this,
			[this] { OnPostWorldZPrepass(); },
			engine::HookPriority::Default);
		const bool shadowOk = engine::RegisterSunShadowStaticPass(
			*this,
			[this](RE::BSShadowDirectionalLight& a_light, std::uint32_t a_mask) { OnSunShadowStaticPass(a_light, a_mask); },
			engine::HookPriority::Default);

		// Phase G2-Render hooks (vslot 43 G-Buffer suppression + PostWorldPrepassBatches draw).
		const bool gbufSuppressOk = engine::RegisterSuppressLightingRenderPasses(
			&SuppressGBufferRenderPass,
			engine::HookPriority::Default);
		const bool gbufDrawOk = engine::RegisterPostWorldPrepassBatches(
			*this,
			[this] { OnPostWorldPrepassBatches(); },
			engine::HookPriority::Default);
		const bool postPrepassOk = engine::RegisterPostDeferredPrePass(
			*this,
			[this] { OnPostDeferredPrePass(); },
			engine::HookPriority::Late);
		const bool postTonemapOk = engine::RegisterPostTonemap(
			*this,
			[this] { OnPostTonemap(); },
			engine::HookPriority::Late);

		// Phase G5-0 & G5-1 hooks (native engine CPU phase profiler + BuildSceneLists/BSCullingGroup front-end pruning; non-fatal).
		(void)engine::EnsureEngineCpuPhaseHooksInstalled();
		(void)engine::FrontEndSceneCuller::InstallHooks();
		// Phase P5-B: Zero-visual-loss vanilla engine CPU hooks (V-4/V-5/V-6/V-10; non-fatal).
		scene_engine::VanillaEnginePerfHooks::InstallHooks();

		// Phase G2a/G2b hooks (Havok deferred batch insertion, runtime static physics compounding & timing; non-fatal if unavailable).
		auto* havokOpt = scene_engine::HavokBatchOptimizer::GetSingleton();
		(void)havokOpt->InstallHooks();
		if (scene_engine::StaticPhysicsCompound::GetSingleton()->InstallHooks()) {
			havokOpt->SetPreWorldUpdateCallback([](RE::bhkWorld* a_world) {
				scene_engine::StaticPhysicsCompound::GetSingleton()->OnPreWorldUpdate(a_world);
			});
		}
		engine::StaticSceneRegistry::SetActorFarShadowSuppressor(&SuppressDistantActorFarShadow);

		if (!preOk || !suppressOk || !postZOk || !shadowOk || !gbufSuppressOk || !gbufDrawOk || !postPrepassOk || !postTonemapOk) {
			FailLoad("SceneEngine render hook registration failed.");
			return;
		}

		_registrationsReady.store(true, std::memory_order_release);
		L->info("SceneEngine Phase G1-G7 hooks registered.");
	}

	void SceneEngine::OnDataLoaded()
	{
		engine::RegisterOccluderSceneSinks();
	}

	void SceneEngine::OnD3D11Ready(IDXGIAdapter* a_adapter, ID3D11Device* a_device)
	{
		engine::ClusterGeometryPool::Initialize(a_device);
		_shadowPass.Initialize(a_adapter, a_device);
		_materialBuckets.Initialize(a_adapter, a_device);
		_gbufferPass.Initialize(a_device);
		_distantNanitePass.Initialize(a_adapter, a_device);
		_distantGrassPass.Initialize(a_adapter, a_device);
		_vramGovernor.Initialize(a_adapter);
		engine::StaticSceneRegistry::SetGBufferCallbacks(
			[this](const engine::StaticSlotNotification& a_info) {
				return IsEnabled() && IsHealthy() && _settings.GpuGBuffer && _materialBuckets.OnSlotUpsert(a_info);
			},
			[this](std::uint32_t a_slot) { _materialBuckets.OnSlotRelease(a_slot); },
			[this]() { _materialBuckets.OnSceneClear(); });
		engine::StaticSceneRegistry::SetRayTracingCallbacks(
			[this](const engine::StaticSlotNotification& a_info) {
				if (_rtScene.IsReady()) {
					_rtScene.OnStaticSlotUpsert(a_info);
				}
			},
			[this](std::uint32_t a_slot) {
				if (_rtScene.IsReady()) {
					_rtScene.OnStaticSlotRelease(a_slot);
				}
			},
			[this]() {
				if (_rtScene.IsReady()) {
					_rtScene.OnSceneClear();
				}
			});
	}

	void SceneEngine::WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4)
	{
		float bounds[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
		if (IsEnabled() && IsHealthy() && _settings.DistantNanite && _distantGrassPass.TryGetTerrainMacroBounds(bounds)) {
			a_fo4.DistantTerrainMacroBounds = { bounds[0], bounds[1], bounds[2], bounds[3] };
		} else {
			a_fo4.DistantTerrainMacroBounds = { 0.0f, 0.0f, 0.0f, 0.0f };
		}
	}

	void SceneEngine::ApplyPrevisBypass(bool a_enable) noexcept
	{
		if (a_enable) {
			if (!_previsBypassApplied) {
				_savedPrevisTempDisabled = RE::BSPreCulledObjects::QTempDisabled();
				_previsBypassApplied = true;
				L->info("SceneEngine: BypassVanillaPrecombine enabled (Previs temp-disabled; saved={}).", _savedPrevisTempDisabled);
			}
			// Engine cell/world transitions can clear QTempDisabled(); re-enforce with a 1-byte check so Umbra never silently wakes up.
			if (!RE::BSPreCulledObjects::QTempDisabled()) {
				RE::BSPreCulledObjects::SetTempDisabled(true, /*a_notify=*/true);
			}
		} else if (_previsBypassApplied) {
			if (!_savedPrevisTempDisabled) {
				RE::BSPreCulledObjects::SetTempDisabled(false, /*a_notify=*/true);
			}
			_previsBypassApplied = false;
			L->info("SceneEngine: BypassVanillaPrecombine disabled (Previs restored).");
		}
	}

	void SceneEngine::DisableAllSubsystems(bool a_releaseGpu) noexcept
	{
		engine::StaticSceneRegistry::SetSuppressZPrepass(false);
		engine::StaticSceneRegistry::SetSuppressSunShadows(false);
		engine::StaticSceneRegistry::SetSuppressGBuffer(false);
		engine::ClusterGeometryPool::SetAcceptingUpdates(false);
		engine::FrontEndSceneCuller::SetPruningEnabled(false);
		render::SharedHiZ::SetCpuReadbackEnabled(false);
		render::SharedHiZ::SetEnabled(false);
		light_limit_fix::ClusterGrid::SetHiZOcclusionEnabled(false);
		scene_engine::HavokBatchOptimizer::GetSingleton()->SetEnabled(false, false);
		scene_engine::StaticPhysicsCompound::GetSingleton()->SetEnabled(false);
		scene_engine::DynamicVisibilityThrottle::GetSingleton()->SetEnabled(false);
		scene_engine::VanillaEnginePerfHooks::SetEnabled(false);
		engine::SetVanillaRainBatchEnabled(false);
		_vramGovernor.Restore();
		_distantNanitePass.RestoreVanillaLod();
		ApplyPrevisBypass(false);
		if (auto* ctx = engine::GetImmediateContext()) {
			ID3D11ShaderResourceView* nullSrv = nullptr;
			engine::BindFrameShaderResources(ctx, engine::ShaderStage::kPixel, render::kDistantTerrainAlbedoSlot, 1u, &nullSrv);
		}

		if (std::exchange(_lastStaticPromotion, false)) {
			engine::SetSceneEngineStaticPromotion(false);
			engine::RequestOccluderSceneRebuild();
		}
		if (a_releaseGpu) {
			engine::SetOccluderSceneConsumer(engine::OccluderSceneConsumer::kSceneEngine, false);
			engine::ClusterGeometryPool::ReleaseGpuResources();
			_shadowPass.ReleaseGpuResources();
			_gbufferPass.ReleaseGpuResources();
			_materialBuckets.ReleaseGpuResources();
			_distantNanitePass.ReleaseGpuResources();
			_distantGrassPass.ReleaseGpuResources();
			_rtScene.Shutdown(false);
			_lastDxrSceneActive = false;
			_wasActive = false;
			_lastGBufferActive = false;
			_lastDistantNaniteActive = false;
			_lastDistantShadowsActive = false;
			_lastDistantGrassActive = false;
		}
	}

	void SceneEngine::OnEnabledChanged(bool a_enabled) noexcept
	{
		if (!a_enabled) {
			// Immediately turn off lock-free suppression/culling toggles; GPU teardown completes on next render frame.
			DisableAllSubsystems(/*a_releaseGpu=*/false);
		}
	}

	void SceneEngine::OnRuntimeQuarantined(std::string_view, std::string_view) noexcept
	{
		DisableAllSubsystems(/*a_releaseGpu=*/true);
	}

	void SceneEngine::OnPreDeferredPrePass()
	{
		if (!_registrationsReady.load(std::memory_order_acquire))
			return;

		const bool active = IsEnabled() && IsHealthy();
		if (!active) {
			if (_wasActive) {
				DisableAllSubsystems(/*a_releaseGpu=*/true);
			}
			return;
		}

		// Lazily initialize shared OccluderBatch 8-heap resources if neither Skylighting nor GI already created them.
		_vramGovernor.Update(_settings.DynamicVramGovernor);

		if (!engine::OccluderBatchReady()) {
			engine::CreateOccluderBatchResources();
		}
		const bool batchReady = engine::OccluderBatchReady();

		bool needRebuild = false;
		engine::ClusterGeometryPool::SetAcceptingUpdates(true);
		if (!_wasActive && engine::StaticSceneRegistry::GetStats().residentSlots > 0u &&
			engine::ClusterGeometryPool::GetClusterHighWater() == 0u) {
			needRebuild = true;
		}
		const bool promoteStatics = _settings.FixStaticClassification;
		if (promoteStatics != _lastStaticPromotion) {
			_lastStaticPromotion = promoteStatics;
			engine::SetSceneEngineStaticPromotion(promoteStatics);
			needRebuild = true;
		}

		const bool gbufActive = _settings.GpuGBuffer;
		if (gbufActive != _lastGBufferActive) {
			_lastGBufferActive = gbufActive;
			if (!gbufActive) {
				_gbufferPass.ReleaseGpuResources();
				_materialBuckets.ReleaseGpuResources();
			} else {
				needRebuild = true;
			}
		}

		const bool texArrayOn = _settings.TextureArrayHotPool;
		const std::int32_t texArrayBudget = std::clamp(_settings.TextureArrayBudgetMiB, 0, 512);
		if (texArrayOn != _lastTexArrayEnabled || texArrayBudget != _lastTexArrayBudget) {
			_lastTexArrayEnabled = texArrayOn;
			_lastTexArrayBudget = texArrayBudget;
			_materialBuckets.ReleaseGpuResources();
			_materialBuckets.SetTextureArrayConfig(texArrayOn, static_cast<std::uint32_t>(texArrayBudget));
			needRebuild = true;
		} else {
			_materialBuckets.SetTextureArrayConfig(texArrayOn, static_cast<std::uint32_t>(texArrayBudget));
		}

		if (needRebuild) {
			engine::RequestOccluderSceneRebuild();
		}

		// Phase G5-3a: Interior cells have lightweight Room/Portal/PreVis occlusion (~0.4 ms) that saves ~2.5 ms;
		// only engage BypassVanillaPrecombine in exterior worldspaces where Precombine-OFF Umbra burns 6-14 ms.
		const auto* tesForPrevis = RE::TES::GetSingleton();
		const bool inInteriorCell = tesForPrevis && tesForPrevis->interiorCell != nullptr;
		ApplyPrevisBypass(_settings.BypassVanillaPrecombine && !inInteriorCell);

		render::SharedHiZ::SetEnabled(_settings.SharedHiZ);
		light_limit_fix::ClusterGrid::SetHiZOcclusionEnabled(_settings.SharedHiZ && _settings.LlfHiZLightCull);

		// Phase G2a/G2b: Havok batching + runtime static physics compounding + outer-ring lazy sleep + distant NPC/ragdoll throttle.
		auto* havok = scene_engine::HavokBatchOptimizer::GetSingleton();
		havok->SetEnabled(_settings.HavokBatchOptimize, _settings.OuterCellLazyPhysics);
		havok->OnFrameTick();
		scene_engine::StaticPhysicsCompound::GetSingleton()->SetEnabled(_settings.StaticPhysicsCompound);

		auto* throttle = scene_engine::DynamicVisibilityThrottle::GetSingleton();
		throttle->SetEnabled(_settings.DynamicVisibilityThrottle);
		throttle->ResetFrameCounters();
		if (_settings.DynamicVisibilityThrottle) {
			if (const auto camera = engine::GetCapturedWorldCameraRecord(engine::GetFrameCount())) {
				throttle->UpdateFrame(*camera);
			}
		}

		engine::StaticSceneRegistry::ResetFrameCounters();
		engine::FrontEndSceneCuller::ResetFrameCounters();
		engine::ClusterGeometryPool::ResetFrameCounters();
		_gbufferPass.ResetFrameCounters();

		if (batchReady) {
			const engine::OccluderPolicy policy{
				.minOccluderRadius = kSceneEngineMinRadius,
				.belowGridMargin = 0.0f
			};
			engine::SyncOccluderSceneForConsumer(engine::OccluderSceneConsumer::kSceneEngine, policy);
		}

		const auto regStats = engine::StaticSceneRegistry::GetStats();
		const bool hasResident = batchReady && regStats.residentSlots > 0u;
		engine::StaticSceneRegistry::SetSuppressZPrepass(hasResident && _settings.GpuZPrepass);
		engine::StaticSceneRegistry::SetSuppressSunShadows(hasResident && _settings.GpuSunShadows);
		engine::StaticSceneRegistry::SetSuppressGBuffer(hasResident && _settings.GpuGBuffer && regStats.gBufferEligibleSlots > 0u);
		const bool frontEndPruneActive =
			hasResident && _settings.FrontEndScenePruning && _settings.GpuZPrepass && _settings.GpuSunShadows &&
			_settings.GpuGBuffer && regStats.gBufferEligibleSlots > 0u;
		engine::FrontEndSceneCuller::SetPruningEnabled(frontEndPruneActive);
		render::SharedHiZ::SetCpuReadbackEnabled(frontEndPruneActive && _settings.SharedHiZ);
		scene_engine::VanillaEnginePerfHooks::SetEnabled(true);
		engine::SetVanillaRainBatchEnabled(hasResident);

		// Phase G3a: Distant Nanite Cluster DAG (.snan) per-frame cell mask, parent skyline offset & surgical .bto/.btt suppression.
		const bool naniteOn = _settings.DistantNanite;
		const bool naniteShadOn = naniteOn && _settings.DistantNaniteShadows;
		if (naniteOn != _lastDistantNaniteActive || naniteShadOn != _lastDistantShadowsActive) {
			_lastDistantNaniteActive = naniteOn;
			_lastDistantShadowsActive = naniteShadOn;
			if (!naniteOn) {
				_distantNanitePass.ReleaseGpuResources();
			}
			_shadowPass.InvalidateStaticCache();
		}
		if (auto* ctx = engine::GetImmediateContext()) {
			_distantNanitePass.PrepareFrame(
				ctx,
				naniteOn,
				static_cast<std::uint32_t>(std::clamp(_settings.DistantNaniteVramBudgetMiB, 64, 512)),
				_settings.DistantNaniteAutoBake);
			if (_distantNanitePass.ConsumeBackgroundBakeFinished()) {
				_distantGrassPass.InvalidateAttempt();
				ui::NativeOverlay::Get().AddToast(
					i18n::Tr("Distant cache bake finished; hot-swapped new .snan / .sgrs", "远景缓存烘焙完成，已自动热切换为当前 Mod 列表远景"),
					4.5,
					ui::NativeOverlay::ToastTone::kSuccess);
			}

			// Phase G3b: Unified World Landscape + Infinite GPU Grass (.sgrs v2: terrain macro PBR + grass species + live 5x5 LAND).
			const bool grassOn = _settings.DistantGrass;
			const bool needLandscapeCache = grassOn || naniteOn;
			if (needLandscapeCache != _lastDistantGrassActive) {
				_lastDistantGrassActive = needLandscapeCache;
				if (!needLandscapeCache) {
					_distantGrassPass.ReleaseGpuResources();
				}
			}
			_distantGrassPass.PrepareFrame(ctx, needLandscapeCache, grassOn, /*a_allowGenericFallback=*/true);
			ID3D11ShaderResourceView* macroSrv = naniteOn ? _distantGrassPass.GetTerrainMacroAlbedoSRV() : nullptr;
			engine::BindFrameShaderResources(ctx, engine::ShaderStage::kPixel, render::kDistantTerrainAlbedoSlot, 1u, &macroSrv);
		}
		_wasActive = true;
	}

	void SceneEngine::OnPostWorldZPrepass()
	{
		if (!IsEnabled() || !IsHealthy())
			return;

		auto* context = engine::GetImmediateContext();
		const auto frame = engine::GetFrameCount();
		const auto camera = engine::GetCapturedWorldCameraRecord(frame);
		auto* sceneDSV = engine::GetDepthStencilDSV(RE::BSGraphics::DepthStencilTargetID::kMain);
		auto* rawDepthSRV = engine::GetSceneDepthSRV();
		const auto res = render::GetRenderResolution();
		if (!context || !camera || !sceneDSV || !res.render.IsValid())
			return;

		if (_settings.GpuZPrepass && engine::OccluderBatchReady()) {
			engine::ClusterGeometryPool::DrawZPrepassTwoPhase(
				context,
				*camera,
				sceneDSV,
				rawDepthSRV,
				res.render.width,
				res.render.height,
				_settings.SharedHiZ && _settings.TwoPhaseHiZ);
		}

		// v1.1 Async overlap: submit D3D12 DistantNanite VisBuffer right after World Z-Prepass so it runs in
		// parallel with vanilla 1stPerson + World->RenderBatches, eliminating the 1.5-1.7 ms cross-API sync bubble!
		if (_settings.DistantNanite && _settings.DistantNaniteD3D12) {
			_distantNanitePass.KickD3D12VisAsync(
				context,
				*camera,
				res.render.width,
				res.render.height,
				_settings.DistantNanitePixelError,
				_settings.SharedHiZ,
				true);
		}
	}

	void SceneEngine::OnPostWorldPrepassBatches()
	{
		// Always await any async D3D12 DistantNanite VisBuffer BEFORE _gbufferPass reads SharedHiZMax on D3D11!
		_distantNanitePass.WaitD3D12VisAsync();

		if (!IsEnabled() || !IsHealthy())
			return;

		auto* context = engine::GetImmediateContext();
		const auto frame = engine::GetFrameCount();
		const auto camera = engine::GetCapturedWorldCameraRecord(frame);
		const auto res = render::GetRenderResolution();
		if (!context || !camera || !res.render.IsValid())
			return;

		if (_settings.GpuGBuffer && engine::OccluderBatchReady()) {
			_gbufferPass.Render(
				context,
				*camera,
				_materialBuckets,
				res.render.width,
				res.render.height,
				_settings.SharedHiZ);
		}

		if (_settings.DistantNanite) {
			_distantNanitePass.RenderGBuffer(
				context,
				*camera,
				res.render.width,
				res.render.height,
				_settings.DistantNanitePixelError,
				_settings.SharedHiZ,
				_settings.DistantNaniteD3D12);
		}

		if (_settings.DistantGrass) {
			_distantGrassPass.RenderGBuffer(
				context,
				*camera,
				res.render.width,
				res.render.height,
				_settings.DistantGrassMaxDistanceM,
				_settings.DistantGrassDensity,
				_settings.SharedHiZ);
		}
	}

	void SceneEngine::SetExternalDxrDemand(bool a_needScene, bool a_driveSingleBatch, bool a_suppressStaticShadowCache) noexcept
	{
		_externalDxrNeedScene.store(a_needScene, std::memory_order_release);
		_externalDxrSingleBatch.store(a_driveSingleBatch, std::memory_order_release);
		_externalSuppressShadowCache.store(a_suppressStaticShadowCache, std::memory_order_release);
	}

	bool SceneEngine::TryGetSnanSceneDescriptor(render::d3d12::SnanSceneDescriptor& a_out) const noexcept
	{
		if (!_settings.DistantNanite) {
			return false;
		}
		scene_engine::SnanRayTracingInfo naniteInfo{};
		if (!_distantNanitePass.TryGetLoadedSnanInfo(naniteInfo)) {
			return false;
		}
		a_out.filePath = naniteInfo.snanFilePath;
		a_out.worldFormId = naniteInfo.worldFormId;
		a_out.activeThisFrame = naniteInfo.activeThisFrame;
		a_out.worldOffset = naniteInfo.worldOffset;
		// Keep a thread-local copy of loadedCellMask alive for the duration of the frame call.
		static thread_local std::array<std::uint32_t, 2048u> s_maskCopy{};
		s_maskCopy = naniteInfo.loadedCellMask;
		a_out.loadedCellMask = &s_maskCopy;
		return true;
	}

	void SceneEngine::OnPostDeferredPrePass()
	{
		// Drain any unawaited async D3D12 VisBuffer if an abnormal frame skipped OnPostWorldPrepassBatches.
		_distantNanitePass.DrainPendingAsync();

		if (!IsEnabled() || !IsHealthy()) {
			return;
		}
		if (_externalSuppressShadowCache.load(std::memory_order_acquire)) {
			// Phase O3-4: Free StaticSunShadowCache (up to 64 MiB) when DXR RT Sun Shadows owns shadows!
			_shadowPass.ReleaseStaticCache();
		}
		const auto debugMode = static_cast<render::d3d12::RtDebugViewMode>(_dxrDebugMode.load(std::memory_order_relaxed));
		const bool extNeed = _externalDxrNeedScene.load(std::memory_order_acquire);
		const bool extSingleBatch = _externalDxrSingleBatch.load(std::memory_order_acquire);
		const bool wantDxr = _settings.DxrSceneSync || extNeed || (debugMode != render::d3d12::RtDebugViewMode::kOff);
		if (!wantDxr) {
			if (_lastDxrSceneActive || _rtScene.IsReady()) {
				_rtScene.Shutdown(false);
				_lastDxrSceneActive = false;
			}
			return;
		}

		auto& backend = render::D3D12Backend::Get();
		if (!backend.IsReady() || !backend.Capabilities().HasDxr11()) {
			return;
		}
		if (!_rtScene.IsReady()) {
			if (!_rtScene.Initialize(backend)) {
				return;
			}
			_rtScene.BootstrapFromResidentScene();
		}
		_lastDxrSceneActive = true;

		// When RayTracing drives the merged single-batch D3D12 submission in PreDeferredLights, defer update there!
		if (extSingleBatch) {
			return;
		}

		auto* context = engine::GetImmediateContext();
		const auto frame = engine::GetFrameCount();
		const auto camera = engine::GetCapturedWorldCameraRecord(frame);
		const auto res = render::GetRenderResolution();
		if (!context || !camera || !res.render.IsValid()) {
			return;
		}

		scene_engine::SnanRayTracingInfo naniteInfo{};
		render::d3d12::SnanSceneDescriptor snanDesc{};
		const render::d3d12::SnanSceneDescriptor* snanPtr = nullptr;
		if (_settings.DistantNanite && _distantNanitePass.TryGetLoadedSnanInfo(naniteInfo)) {
			snanDesc.filePath = naniteInfo.snanFilePath;
			snanDesc.worldFormId = naniteInfo.worldFormId;
			snanDesc.activeThisFrame = naniteInfo.activeThisFrame;
			snanDesc.worldOffset = naniteInfo.worldOffset;
			snanDesc.loadedCellMask = &naniteInfo.loadedCellMask;
			snanPtr = &snanDesc;
		}

		render::annotation::ScopedEvent eventScope("SceneEngine::DxrSceneSync");
		_rtScene.UpdateAndTraceDebug(
			context, *camera, res.render.width, res.render.height, snanPtr, debugMode);
	}

	void SceneEngine::OnPostTonemap()
	{
		const auto debugMode = static_cast<render::d3d12::RtDebugViewMode>(_dxrDebugMode.load(std::memory_order_relaxed));
		if (debugMode == render::d3d12::RtDebugViewMode::kOff || !_rtScene.IsReady()) {
			return;
		}
		auto* context = engine::GetImmediateContext();
		if (!context) {
			return;
		}
		winrt::com_ptr<ID3D11RenderTargetView> activeRtv;
		context->OMGetRenderTargets(1, activeRtv.put(), nullptr);
		if (activeRtv) {
			_rtScene.BlitDebugOverlayToCurrentTarget(context, activeRtv.get(), debugMode);
		}
	}

	std::span<const FeatureDebugView> SceneEngine::GetDebugViews() const noexcept
	{
		return kDxrDebugViews;
	}

	void SceneEngine::SetDebugView(std::string_view a_view) noexcept
	{
		const std::uint32_t mode =
			a_view == "dxr-normal"     ? 1u :
			a_view == "dxr-albedo"     ? 2u :
			a_view == "dxr-kind"       ? 3u :
			a_view == "dxr-depth-diff" ? 4u :
										 0u;
		_dxrDebugMode.store(mode, std::memory_order_relaxed);
	}

	void SceneEngine::InjectDistantGiRegion(
		ID3D11DeviceContext* a_context,
		const scene_engine::GiRegionInjectionDesc& a_desc,
		ID3D11UnorderedAccessView* a_solidBricksUAV,
		ID3D11UnorderedAccessView* a_foliageBricksUAV,
		ID3D11UnorderedAccessView* a_surfaceAlbedoUAV) noexcept
	{
		if (!IsEnabled() || !IsHealthy() || !_settings.DistantNanite || !_settings.DistantGiFeedback)
			return;
		_distantNanitePass.InjectIntoGiBrickmap(a_context, a_desc, a_solidBricksUAV, a_foliageBricksUAV, a_surfaceAlbedoUAV);
	}

	void SceneEngine::DrawDistantGiSunShadow(
		ID3D11DeviceContext* a_context,
		ID3D11DepthStencilView* a_dsv,
		std::uint32_t a_resolution,
		const std::array<float, 3>& a_sunOrigin,
		const std::array<float, 3>& a_sunRight,
		const std::array<float, 3>& a_sunUp,
		const std::array<float, 3>& a_sunDepth,
		float a_halfExtent,
		float a_halfDepth) noexcept
	{
		if (!IsEnabled() || !IsHealthy() || !_settings.DistantNanite || !_settings.DistantGiFeedback)
			return;
		_distantNanitePass.RenderGiSunShadow(
			a_context, a_dsv, a_resolution, a_sunOrigin, a_sunRight, a_sunUp, a_sunDepth, a_halfExtent, a_halfDepth);
	}

	void SceneEngine::RenderDistantCubemapProxy(
		ID3D11DeviceContext* a_context,
		const engine::WorldCameraRecord& a_camera,
		std::uint32_t a_cubemapSize,
		bool a_forceRefresh,
		ID3D11UnorderedAccessView* a_capturePosUAV,
		ID3D11UnorderedAccessView* a_captureColUAV) noexcept
	{
		if (!IsEnabled() || !IsHealthy() || !_settings.DistantNanite || !_settings.DistantCubemapProxy)
			return;
		_distantNanitePass.RenderCubemapProxy(a_context, a_camera, a_cubemapSize, a_forceRefresh, a_capturePosUAV, a_captureColUAV);
	}

	void SceneEngine::OnSunShadowStaticPass(RE::BSShadowDirectionalLight& a_light, std::uint32_t a_effectiveMask)
	{
		if (!IsEnabled() || !IsHealthy() || !_settings.GpuSunShadows || !engine::OccluderBatchReady())
			return;

		if (auto* context = engine::GetImmediateContext()) {
			const bool rtOwnsSunShadows = _externalSuppressShadowCache.load(std::memory_order_acquire);
			// Phase V1-4: Never allocate the 32 MiB StaticSunShadowCache while DXR RT Sun Shadows owns shadows
			// (matches OnPostDeferredPrePass release so we never thrash alloc/free or waste 32 MiB VRAM).
			const bool allowStaticCache = _settings.StaticSunShadowCache && !rtOwnsSunShadows;
			auto* distantPass = (!rtOwnsSunShadows && _settings.DistantNanite && _settings.DistantNaniteShadows) ? &_distantNanitePass : nullptr;
			_shadowPass.Render(
				context,
				a_light,
				a_effectiveMask,
				_settings.SubTexelShadowThreshold,
				allowStaticCache,
				distantPass,
				rtOwnsSunShadows);
		}
	}

	bool SceneEngine::ReloadShaders(std::string& a_error)
	{
		std::string err;
		if (!render::SharedHiZ::ReloadShaders(&err)) {
			a_error = err.empty() ? "SharedHiZ shader reload failed" : err;
			return false;
		}
		if (!engine::ClusterGeometryPool::ReloadShaders(&err)) {
			a_error = err.empty() ? "ClusterGeometryPool shader reload failed" : err;
			return false;
		}
		if (!_shadowPass.ReloadShaders(&err)) {
			a_error = err.empty() ? "ShadowBatchPass shader reload failed" : err;
			return false;
		}
		if (!_gbufferPass.ReloadShaders(&err)) {
			a_error = err.empty() ? "GBufferBatchPass shader reload failed" : err;
			return false;
		}
		if (_settings.DistantNanite && !_distantNanitePass.ReloadShaders(&err)) {
			a_error = err.empty() ? "DistantNanitePass shader reload failed" : err;
			return false;
		}
		if (_settings.DistantGrass && !_distantGrassPass.ReloadShaders(&err)) {
			a_error = err.empty() ? "DistantGrassPass shader reload failed" : err;
			return false;
		}
		if (_rtScene.IsReady() && !_rtScene.ReloadShaders(&err)) {
			a_error = err.empty() ? "RayTracingScene shader reload failed" : err;
			return false;
		}
		return true;
	}

	void SceneEngine::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);

		if (const ui::Section section{ "scene-engine-gpu", i18n::Tr("GPU-Driven Scene Passes", "GPU 驱动场景管线") }; section) {
			field(&Settings::FixStaticClassification);
			field(&Settings::GpuZPrepass);
			if (_live.Draft().GpuZPrepass) {
				field(&Settings::TwoPhaseHiZ);
			}
			field(&Settings::GpuSunShadows);
			if (_live.Draft().GpuSunShadows) {
				field(&Settings::StaticSunShadowCache);
				if (_externalSuppressShadowCache.load(std::memory_order_acquire)) {
					ui::native::DrawNote(
						i18n::Tr("Sun shadow cascades and static cache are currently handled by Ray Tracing (0 CPU/GPU cost here); no need to turn them off manually.",
							"太阳阴影级联与静态缓存当前已由硬件光追接管（此处零开销），无需手动关闭。"),
						false);
				}
				field(&Settings::SubTexelShadowThreshold, { .format = "%.2f px" });
			}
		}

		if (const ui::Section section{ "scene-engine-gbuffer", i18n::Tr("GPU-Driven PBR G-Buffer", "GPU 驱动统一 PBR G-Buffer") }; section) {
			field(&Settings::GpuGBuffer);
			if (_live.Draft().GpuGBuffer) {
				field(&Settings::TextureArrayHotPool);
				if (_live.Draft().TextureArrayHotPool) {
					field(&Settings::TextureArrayBudgetMiB, { .format = "%d MiB" });
				}
			}
			field(&Settings::BypassVanillaPrecombine);
			field(&Settings::FrontEndScenePruning);
			field(&Settings::DynamicVramGovernor);
			if (_live.Draft().DynamicVramGovernor) {
				const auto vram = _vramGovernor.GetStats();
				if (vram.supported && vram.active) {
					ui::native::DrawNote(
						std::format(
							"{}: {:.0f}/{:.0f} MiB ({} {:.0f}/{:.0f} MiB)",
							i18n::Tr("Vanilla texture budget", "原版流式贴图预算"),
							vram.vanillaTexUsedMiB,
							vram.vanillaTexCapMiB,
							i18n::Tr("DXGI", "总显存"),
							vram.dxgiUsageMiB,
							vram.dxgiBudgetMiB),
						false);
				}
			}
		}

		if (const ui::Section section{ "scene-engine-hiz", i18n::Tr("Shared Hi-Z & Light Culling", "共享 Hi-Z 与光源遮挡剔除") }; section) {
			field(&Settings::SharedHiZ);
			if (_live.Draft().SharedHiZ) {
				field(&Settings::LlfHiZLightCull);
			}
		}

		if (const ui::Section section{ "scene-engine-havok", i18n::Tr("Havok Physics & Dynamic Throttle", "Havok 物理合批与动态节流") }; section) {
			field(&Settings::HavokBatchOptimize);
			field(&Settings::StaticPhysicsCompound);
			field(&Settings::OuterCellLazyPhysics);
			field(&Settings::DynamicVisibilityThrottle);
		}

		if (const ui::Section section{ "scene-engine-distant", i18n::Tr("Distant Nanite Cluster DAG (.snan)", "远景 Nanite 几何 DAG（.snan）") }; section) {
			field(&Settings::DistantNanite);
			if (_live.Draft().DistantNanite) {
				const auto nStats = _distantNanitePass.GetStats();
				if (nStats.autoBakeRunning) {
					ui::native::DrawNote(
						i18n::Tr("Baking distant .snan / .sgrs cache for the current load order in the background; it will hot-swap automatically when finished.",
							"正在后台为当前 Mod 列表烘焙远景 .snan / .sgrs 缓存，完成后将自动热切换生效。"),
						false);
				} else if (nStats.loaded && nStats.usedGenericFallback) {
					ui::native::DrawNote(
						std::format(
							"{} ({})",
							i18n::Tr("Using generic vanilla fallback cache; foliage/world mods in your load order are not baked into it yet.",
								"当前正回退使用原版通用远景缓存，未包含当前 Mod 列表中的植被/地形改动；建议点击下方重新烘焙。"),
							nStats.loadedFileName),
						true);
				} else if (nStats.loaded) {
					ui::native::DrawNote(
						std::format(
							"{}: {} ({} meshes, {:.0f} MiB)",
							i18n::Tr("Active distant cache", "当前生效远景缓存"),
							nStats.loadedFileName,
							nStats.meshCount,
							nStats.gpuVramMiB),
						false);
				}
				if (nStats.bakerPresent && !nStats.autoBakeRunning) {
					if (ui::native::DrawActionButton(
							"##nanite_rebake",
							i18n::Tr("Rebake distant cache", "重新烘焙远景缓存"),
							i18n::Tr("Rebake distant .snan / .sgrs cache for the current load order in the background.",
								"在后台为当前 Mod 列表重新烘焙远景 .snan / .sgrs 缓存。"))) {
						render::PostToFrame([this] {
							if (_distantNanitePass.TriggerBackgroundBake(/*a_force=*/true)) {
								ui::NativeOverlay::Get().AddToast(
									i18n::Tr("Started background distant cache bake (.snan + .sgrs)", "已启动后台远景缓存烘焙（.snan + .sgrs）"),
									4.0,
									ui::NativeOverlay::ToastTone::kInfo);
							} else {
								ui::NativeOverlay::Get().AddToast(
									i18n::Tr("Background distant cache bake is already running or could not start (check log)",
										"后台远景缓存烘焙已在运行或启动失败（请查看日志）"),
									4.0,
									ui::NativeOverlay::ToastTone::kWarning);
							}
						});
					}
				}
				field(&Settings::DistantNaniteD3D12);
				field(&Settings::DistantNaniteShadows);
				field(&Settings::DistantNaniteAutoBake);
				field(&Settings::DistantNanitePixelError, { .format = "%.2f px" });
				field(&Settings::DistantNaniteVramBudgetMiB, { .format = "%d MiB" });
				field(&Settings::DistantGiFeedback);
				field(&Settings::DistantCubemapProxy);
			}
			field(&Settings::DistantGrass);
			if (_live.Draft().DistantGrass) {
				field(&Settings::DistantGrassMaxDistanceM, { .format = "%.0f m" });
				field(&Settings::DistantGrassDensity, { .format = "%.2fx" });
			}
		}

		if (const ui::Section section{ "scene-engine-dxr", i18n::Tr("D3D12 DXR 1.1 Ray-Tracing Scene", "D3D12 DXR 1.1 光追场景底座") }; section) {
			field(&Settings::DxrSceneSync);
			if (!_live.Draft().DxrSceneSync && _externalDxrNeedScene.load(std::memory_order_acquire)) {
				ui::native::DrawNote(
					i18n::Tr("Hardware Ray Tracing is already driving the DXR scene automatically; leave this off unless debugging BLAS/TLAS with Ray Tracing disabled.",
						"硬件光线追踪已自动启用光追场景底座，无需手动开启此项；仅用于关闭光追时单独调试加速结构。"),
					false);
			}
		}
	}

	std::uint64_t SceneEngine::EstimateVramBytes() const noexcept
	{
		const auto hiz = render::SharedHiZ::GetInfo();
		const auto buckets = _materialBuckets.GetStats();
		const auto shCache = _shadowPass.GetStats();
		const auto nanite = _distantNanitePass.GetStats();
		const auto grass = _distantGrassPass.GetStats();
		const auto dxr = _rtScene.GetStats();
		constexpr double kBytesPerMiB = 1024.0 * 1024.0;
		std::uint64_t total = buckets.l2BytesUsed + shCache.cacheBytesUsed;
		total += static_cast<std::uint64_t>((std::max)(0.0, nanite.gpuVramMiB + nanite.d3d12ExtraVramMiB + grass.gpuVramMiB + dxr.totalVramMiB) * kBytesPerMiB);
		if (hiz.activeWidth > 0u && hiz.activeHeight > 0u) {
			// Min + Max + PrevMax R32F mip chains (~3 pyramids x 4 B/px x 4/3).
			const std::uint64_t pyramids = hiz.hasPrevMax ? 3ull : 2ull;
			total += pyramids * static_cast<std::uint64_t>(hiz.activeWidth) * hiz.activeHeight * 4ull * 4ull / 3ull;
		}
		return total;
	}

	void SceneEngine::CollectTelemetry(telemetry::Sink& a_sink) const
	{
		const auto reg = engine::StaticSceneRegistry::GetStats();
		const auto pool = engine::ClusterGeometryPool::GetStats();
		const auto hiz = render::SharedHiZ::GetInfo();
		const auto buckets = _materialBuckets.GetStats();
		const auto gbuf = _gbufferPass.GetStats();
		const auto shCache = _shadowPass.GetStats();
		const auto havok = scene_engine::HavokBatchOptimizer::GetSingleton()->GetStats();
		const auto physCompound = scene_engine::StaticPhysicsCompound::GetSingleton()->GetStats();
		const auto throttle = scene_engine::DynamicVisibilityThrottle::GetSingleton()->GetStats();
		const auto nanite = _distantNanitePass.GetStats();
		const auto grass = _distantGrassPass.GetStats();
		const auto cpuTimings = engine::FrontEndSceneCuller::GetCpuTimings();
		const auto frontEnd = engine::FrontEndSceneCuller::GetStats();
		const auto dxr = _rtScene.GetStats();
		const auto vramGov = _vramGovernor.GetStats();
		const auto vPerf = scene_engine::VanillaEnginePerfHooks::GetStats();

		a_sink
			.Field("enabled", IsEnabled())
			.Field("resident_slots", reg.residentSlots)
			.Field("shadow_eligible_slots", reg.shadowEligibleSlots)
			.Field("zprepass_eligible_slots", reg.zPrepassEligibleSlots)
			.Field("gbuffer_eligible_slots", reg.gBufferEligibleSlots)
			.Field("zprepass_suppressed", reg.zPrepassSuppressed)
			.Field("sun_shadow_suppressed", reg.sunShadowSuppressed)
			.Field("gbuffer_suppressed", reg.gBufferSuppressed)
			.Field("drift_evictions", reg.driftEvictions)
			.Field("clusters_allocated", pool.allocatedClusters)
			.Field("clusters_capacity", pool.capacityClusters)
			.Field("clusters_bounds_built", pool.boundsBuiltTotal)
			.Field("zprepass_gpu_draws", pool.zPrepassDraws)
			.Field("sun_shadow_gpu_draws", pool.sunShadowDraws)
			.Field("sun_shadow_cache_active", shCache.cacheActive)
			.Field("sun_shadow_cache_slices", shCache.cachedSlicesAllocated)
			.Field("sun_shadow_cache_mib", static_cast<double>(shCache.cacheBytesUsed) / (1024.0 * 1024.0))
			.Field("sun_shadow_c1_hits", shCache.c1Hits)
			.Field("sun_shadow_c1_misses", shCache.c1Misses)
			.Field("sun_shadow_c2_hits", shCache.c2Hits)
			.Field("sun_shadow_c2_misses", shCache.c2Misses)
			.Field("sun_shadow_cache_dirty_invalidations", shCache.dirtyInvalidations)
			.Field("gbuffer_gpu_draws", gbuf.gpuDraws)
			.Field("gbuffer_l2_draws", gbuf.l2Draws)
			.Field("gbuffer_l1_draws", gbuf.l1Draws)
			.Field("gbuffer_frustum_skipped_buckets", gbuf.frustumSkippedBuckets)
			.Field("gbuffer_l1_buckets", buckets.l1BucketCount)
			.Field("gbuffer_l2_buckets", buckets.l2ArrayBucketCount)
			.Field("gbuffer_l2_promoted_slots", buckets.l2PromotedSlots)
			.Field("gbuffer_l2_mib", static_cast<double>(buckets.l2BytesUsed) / (1024.0 * 1024.0))
			.Field("dxgi_vram_budget_mib", buckets.vramBudgetMiB)
			.Field("dxgi_vram_usage_mib", buckets.vramUsageMiB)
			.Field("gbuffer_l2_auto_disabled_vram", buckets.l2AutoDisabledForVram)
			.Field("previs_bypass_active", _previsBypassApplied)
			.Field("shared_hiz_active", render::SharedHiZ::IsEnabled())
			.Field("shared_hiz_width", hiz.activeWidth)
			.Field("shared_hiz_height", hiz.activeHeight)
			.Field("shared_hiz_has_prev", hiz.hasPrevMax)
			.Field("havok_hooks_installed", havok.hooksInstalled)
			.Field("havok_batched_add_calls", havok.batchedAddCalls)
			.Field("havok_slept_outer_cells", havok.sleptOuterCells)
			.Field("havok_update_ms", havok.lastWorldUpdateMs)
			.Field("havok_peak_update_ms", havok.peakWorldUpdateMs)
			.Field("physics_compound_supported", physCompound.supported)
			.Field("physics_compound_active", physCompound.active)
			.Field("physics_compound_cells", physCompound.compoundedCells)
			.Field("physics_compound_bodies", physCompound.compoundBodies)
			.Field("physics_compounded_instances", physCompound.compoundedInstances)
			.Field("physics_broadphase_bodies_live", physCompound.broadPhaseBodiesLive)
			.Field("physics_total_allocated_bodies", physCompound.totalAllocatedBodies)
			.Field("physics_keymask_evictions", physCompound.keyMaskEvictions)
			.Field("physics_restored_bodies", physCompound.restoredBodies)
			.Field("physics_pick_resolutions", physCompound.pickResolutions)
			.Field("physics_compound_build_ms", physCompound.lastBuildMs)
			.Field("throttle_high_actors", throttle.highActorsEvaluated)
			.Field("throttle_behind_camera", throttle.actorsThrottledBehindCamera)
			.Field("throttle_dead_ragdolls_slept", throttle.deadRagdollsSlept)
			.Field("throttle_shadow_passes_skipped", throttle.shadowPassesSkipped)
			.Field("distant_nanite_loaded", nanite.loaded)
			.Field("distant_nanite_active", nanite.activeThisFrame)
			.Field("distant_nanite_child_skyline", nanite.childSkylineActive)
			.Field("distant_nanite_vanilla_lod_suppressed", nanite.vanillaLodSuppressed)
			.Field("distant_nanite_autobake_running", nanite.autoBakeRunning)
			.Field("distant_nanite_world_form_id", nanite.worldFormId)
			.Field("distant_nanite_meshes", nanite.meshCount)
			.Field("distant_nanite_clusters", nanite.clusterCount)
			.Field("distant_nanite_instances", nanite.instanceCount)
			.Field("distant_nanite_masked_cells", nanite.loadedCellsMasked)
			.Field("distant_nanite_shadow_draws", nanite.shadowDraws)
			.Field("distant_nanite_total_shadow_draws", nanite.totalShadowDraws)
			.Field("distant_nanite_gi_injections", nanite.giInjectionsTotal)
			.Field("distant_nanite_cubemap_proxy_renders", nanite.cubemapProxyRendersTotal)
			.Field("distant_nanite_vram_mib", nanite.gpuVramMiB)
			.Field("distant_nanite_d3d12_active", nanite.d3d12Active)
			.Field("distant_nanite_d3d12_vram_mib", nanite.d3d12ExtraVramMiB)
			.Field("distant_grass_loaded", grass.loaded)
			.Field("distant_grass_active", grass.activeThisFrame)
			.Field("distant_terrain_macro_active", grass.terrainMacroActive)
			.Field("distant_terrain_macro_w", grass.terrainWidth)
			.Field("distant_terrain_macro_h", grass.terrainHeight)
			.Field("distant_grass_live_land", grass.liveLandReady)
			.Field("distant_grass_species", grass.speciesCount)
			.Field("distant_grass_grid_w", grass.gridWidth)
			.Field("distant_grass_grid_h", grass.gridHeight)
			.Field("distant_grass_max_dist_u", grass.maxDistUnits)
			.Field("distant_grass_vram_mib", grass.gpuVramMiB)
			.Field("engine_frame_wall_ms", cpuTimings.frameWallMs)
			.Field("engine_swap_ms", cpuTimings.swapMs)
			.Field("engine_drawworld_ui_ms", cpuTimings.drawWorldAndUiMs)
			.Field("engine_render_preui_ms", cpuTimings.renderPreUiMs)
			.Field("engine_main_accum_ms", cpuTimings.mainAccumMs)
			.Field("engine_build_scene_lists_ms", cpuTimings.buildSceneListsMs)
			.Field("engine_deferred_prepass_ms", cpuTimings.deferredPrePassMs)
			.Field("engine_do_zprepass_ms", cpuTimings.doZPrePassMs)
			.Field("engine_deferred_lights_ms", cpuTimings.deferredLightsMs)
			.Field("engine_vanilla_deferred_lights_ms", cpuTimings.vanillaDeferredLightsMs)
			.Field("engine_local_shadow_render_ms", cpuTimings.localShadowRenderMs)
			.Field("engine_rt_prep_cpu_ms", cpuTimings.rtPrepCpuMs)
			.Field("engine_rt_fence_wait_cpu_ms", cpuTimings.rtFenceWaitCpuMs)
			.Field("engine_rt_record_cpu_ms", cpuTimings.rtRecordCpuMs)
			.Field("engine_sun_shadow_accum_ms", cpuTimings.sunShadowAccumMs)
			.Field("engine_sun_shadow_render_ms", cpuTimings.sunShadowRenderMs)
			.Field("engine_deferred_composite_ms", cpuTimings.deferredCompositeMs)
			.Field("engine_forward_ms", cpuTimings.forwardMs)
			.Field("engine_render_ui_ms", cpuTimings.renderUiMs)
			.Field("engine_present_ms", cpuTimings.presentMs)
			.Field("engine_prerender_ms", cpuTimings.preRenderMs)
			.Field("engine_wait_menus_ms", cpuTimings.waitAndMenusMs)
			.Field("engine_preui_other_ms", cpuTimings.preUiOtherMs)
			.Field("engine_other_cpu_ms", cpuTimings.otherCpuMs)
			.Field("frontend_hooks_installed", frontEnd.hooksInstalled)
			.Field("frontend_pruning_active", frontEnd.pruningEnabled)
			.Field("frontend_prunable_roots", frontEnd.prunableRoots)
			.Field("frontend_prunable_geoms", frontEnd.prunableGeometries)
			.Field("frontend_candidate_roots_scanned", frontEnd.candidateRootsScanned)
			.Field("frontend_rej_not_covered", frontEnd.rejNotCovered)
			.Field("frontend_rej_alpha_effect", frontEnd.rejAlphaOrEffect)
			.Field("frontend_rej_rtti_type", frontEnd.rejRttiOrType)
			.Field("frontend_rej_bsx_ctrl", frontEnd.rejBsxOrCtrl)
			.Field("frontend_rej_zero_geom", frontEnd.rejZeroGeom)
			.Field("frontend_rej_non_lighting", frontEnd.rejNonLighting)
			.Field("frontend_cull_add_calls", frontEnd.callsInBuildSceneLists)
			.Field("frontend_cull_add_pruned", frontEnd.prunedInBuildSceneLists)
			.Field("frontend_hiz_culled", frontEnd.hizCulledInMainAccum)
			.Field("frontend_spotlight_protected", frontEnd.spotlightProtected)
			.Field("frontend_fade_protected", frontEnd.fadeProtected)
			.Field("frontend_drift_evictions", frontEnd.runtimeDriftEvictions)
			.Field("frontend_appculled_evictions", frontEnd.appCulledEvictions)
			.Field("frontend_active_spotlights", frontEnd.activeSpotlights)
			.Field("dxr_ready", dxr.ready)
			.Field("dxr_active", dxr.active)
			.Field("dxr_static_blas", dxr.staticBlasCount)
			.Field("dxr_alpha_blas", dxr.alphaBlasCount)
			.Field("dxr_moving_blas", dxr.movingBlasCount)
			.Field("dxr_actor_blas", dxr.actorBlasCount)
			.Field("dxr_snan_blas", dxr.snanBlasCount)
			.Field("dxr_compacted_blas", dxr.compactedBlasCount)
			.Field("dxr_tlas_instances", dxr.tlasInstanceCount)
			.Field("dxr_materials", dxr.materialCount)
			.Field("dxr_alpha_slices", dxr.alphaSliceCount)
			.Field("dxr_ring_bytes_frame", dxr.ringBytesLastFrame)
			.Field("dxr_blas_uncompacted_mib", dxr.blasUncompactedMiB)
			.Field("dxr_blas_compacted_mib", dxr.blasCompactedMiB)
			.Field("dxr_geometry_pool_mib", dxr.geometryPoolMiB)
			.Field("dxr_total_vram_mib", dxr.totalVramMiB)
			.Field("dxr_tlas_ms", dxr.lastTlasGpuMs)
			.Field("dxr_skin_refit_ms", dxr.lastSkinRefitGpuMs)
			.Field("dxr_debug_trace_ms", dxr.lastDebugTraceGpuMs)
			.Field("vram_gov_supported", vramGov.supported)
			.Field("vram_gov_active", vramGov.active)
			.Field("vram_gov_far_tightened", vramGov.farDegradeTightened)
			.Field("vram_gov_vanilla_used_mib", vramGov.vanillaTexUsedMiB)
			.Field("vram_gov_vanilla_cap_mib", vramGov.vanillaTexCapMiB)
			.Field("vram_gov_vanilla_ceiling_mib", vramGov.vanillaTexCeilingMiB)
			.Field("vram_gov_other_mib", vramGov.otherProcessMiB)
			.Field("vram_gov_adjustments", vramGov.capAdjustments)
			.Field("p5b_v4_focus_shadow_skips", vPerf.v4FocusShadowSkips)
			.Field("p5b_v5_deferred_fade_light_skips", vPerf.v5DeferredFadeLightSkips)
			.Field("p5b_v6_shadow_accum_fast_paths", vPerf.v6ShadowAccumFastPaths)
			.Field("p5b_v6_duplicate_casters_skipped", vPerf.v6DuplicateCastersSkipped)
			.Field("p5b_v7_vanilla_rain_batched_frames", engine::GetVanillaRainBatchedFrames())
			.Field("p5b_v10_precull_empty_plugin_skips", vPerf.v10PreCullEmptyPluginSkips)
			.Field("p5b_v10_decal_fast_sorts", vPerf.v10DecalFastSorts)
			.Field("p5c_v8_shadow_cache_hits", vPerf.v8ShadowCacheHits)
			.Field("p5c_v8_ring_batches", vPerf.v8RingBatches)
			.Field("p5c_v8_ring_draws_packed", vPerf.v8RingDrawsPacked)
			.Field("p5c_v8_zprepass_pscb_skips", vPerf.v8ZPrepassPsCbSkips);

		// Phase P6-P2: Full per-feature CS VRAM ledger (explains vram_gov_other_mib live without guessing).
		constexpr double kInvMiB = 1.0 / (1024.0 * 1024.0);
		std::uint64_t totalCsVramBytes = 0ull;
		double vramRt = 0.0, vramSe = 0.0, vramTs = 0.0, vramSky = 0.0, vramGi = 0.0;
		double vramWet = 0.0, vramWater = 0.0, vramAtmo = 0.0, vramCube = 0.0;
		double vramSsgi = 0.0, vramSsr = 0.0, vramPs = 0.0, vramPost = 0.0;
		for (const auto* feat : FeatureManager::Get().GetRegisteredFeatures()) {
			if (!feat)
				continue;
			const std::uint64_t bytes = feat->EstimateVramBytes();
			totalCsVramBytes += bytes;
			const double mib = static_cast<double>(bytes) * kInvMiB;
			const auto name = feat->GetName();
			if (name == "RayTracing")
				vramRt = mib;
			else if (name == "SceneEngine")
				vramSe = mib;
			else if (name == "TerrainShadows")
				vramTs = mib;
			else if (name == "Skylighting")
				vramSky = mib;
			else if (name == "GlobalIllumination")
				vramGi = mib;
			else if (name == "WetnessEffects")
				vramWet = mib;
			else if (name == "WaterEffects")
				vramWater = mib;
			else if (name == "Atmosphere")
				vramAtmo = mib;
			else if (name == "DynamicCubemaps")
				vramCube = mib;
			else if (name == "ScreenSpaceGI")
				vramSsgi = mib;
			else if (name == "ScreenSpaceReflections")
				vramSsr = mib;
			else if (name == "PhysicalShadows")
				vramPs = mib;
			else if (name == "PostProcessing")
				vramPost = mib;
		}
		const double totalCsVramMiB = static_cast<double>(totalCsVramBytes) * kInvMiB;
		const double unaccountedVramMiB = (std::max)(0.0, buckets.vramUsageMiB - vramGov.vanillaTexUsedMiB - totalCsVramMiB);
		a_sink
			.Field("vram_ledger_cs_mib", totalCsVramMiB)
			.Field("vram_ledger_unaccounted_mib", unaccountedVramMiB)
			.Field("vram_ledger_raytracing_mib", vramRt)
			.Field("vram_ledger_scene_engine_mib", vramSe)
			.Field("vram_ledger_terrain_shadows_mib", vramTs)
			.Field("vram_ledger_skylighting_mib", vramSky)
			.Field("vram_ledger_gi_mib", vramGi)
			.Field("vram_ledger_wetness_mib", vramWet)
			.Field("vram_ledger_water_mib", vramWater)
			.Field("vram_ledger_atmosphere_mib", vramAtmo)
			.Field("vram_ledger_cubemaps_mib", vramCube)
			.Field("vram_ledger_ssgi_mib", vramSsgi)
			.Field("vram_ledger_ssr_mib", vramSsr)
			.Field("vram_ledger_physical_shadows_mib", vramPs)
			.Field("vram_ledger_post_mib", vramPost);
		render::profiling::CollectPassTimings(a_sink, *this);
	}
}
