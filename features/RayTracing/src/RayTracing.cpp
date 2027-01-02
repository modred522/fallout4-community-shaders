// SPDX-License-Identifier: GPL-3.0-only
#include "RayTracing.h"

#include "Atmosphere.h"
#include "GlobalIllumination.h"
#include "LightLimitFix.h"
#include "Log.h"
#include "LogThrottle.h"
#include "Menu/I18n.h"
#include "Menu/Menu.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "PhysicalShadows.h"
#include "Render/D3D12/D3D12Backend.h"
#include "Render/Engine.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameState.h"
#include "Render/RenderExtents.h"
#include "Render/RenderHooks.h"
#include "Render/RendererContext.h"
#include "Render/Scene/FrontEndSceneCuller.h"
#include "Render/SharedData.h"
#include "Render/SubstrateSlots.h"
#include "Render/SunShadowLights.h"
#include "SceneEngine.h"
#include "ScreenSpaceReflections.h"
#include "ScreenSpaceShadows.h"
#include "Telemetry/Telemetry.h"
#include "VanillaEnginePerfHooks.h"

#include <RE/T/TES.h>
#include <RE/T/TESObjectCELL.h>
#include <RE/T/TESWorldSpace.h>

#include <algorithm>
#include <array>
#include <bit>
#include <dxgi1_4.h>
#include <format>

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.raytracing");

		struct AutoRegister
		{
			AutoRegister() { cs::FeatureManager::Get().Register(RayTracing::GetSingleton()); }
		} autoRegister;

		// DXGI VRAM usage / budget / dedicated capacity query for the 12 GB VRAM guard (Rule 6 / D2 Plan).
		void QueryLocalVramMiB(
			IDXGIAdapter* a_adapter,
			double& a_usageMiB,
			double& a_budgetMiB,
			double& a_dedicatedMiB) noexcept
		{
			a_usageMiB = 0.0;
			a_budgetMiB = 0.0;
			a_dedicatedMiB = 0.0;
			if (!a_adapter)
				return;
			constexpr double kInvMiB = 1.0 / (1024.0 * 1024.0);
			winrt::com_ptr<IDXGIAdapter1> adapter1;
			if (SUCCEEDED(a_adapter->QueryInterface(IID_PPV_ARGS(adapter1.put()))) && adapter1) {
				DXGI_ADAPTER_DESC1 desc{};
				if (SUCCEEDED(adapter1->GetDesc1(&desc))) {
					a_dedicatedMiB = static_cast<double>(desc.DedicatedVideoMemory) * kInvMiB;
				}
			}
			winrt::com_ptr<IDXGIAdapter3> adapter3;
			if (FAILED(a_adapter->QueryInterface(IID_PPV_ARGS(adapter3.put()))) || !adapter3)
				return;
			DXGI_QUERY_VIDEO_MEMORY_INFO info{};
			if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
				a_usageMiB = static_cast<double>(info.CurrentUsage) * kInvMiB;
				a_budgetMiB = static_cast<double>(info.Budget) * kInvMiB;
			}
		}
	}  // namespace

	RayTracing* RayTracing::GetSingleton()
	{
		// Immortal NoDestructor singleton so CRT exit under LdrpLoaderLock never invokes D3D12 COM Release/Unmap.
		static auto* instance = new RayTracing();
		return instance;
	}

	bool RayTracing::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	void RayTracing::Load()
	{
		if (!cs::engine::RegisterFeatureShaderBindings(*this, [this](cs::engine::ShaderReplacementRegistration& a_reg) {
				using Target = cs::engine::ShaderInjectionTarget;
				if (a_reg.targetId == Target::kBsWater || a_reg.targetId == Target::kEffect) {
					a_reg.bind = [this](ID3D11DeviceContext* a_ctx) { BindForwardConsumer(a_ctx); };
				}
			})) {
			FailLoad("Failed to register RayTracing shader bindings.");
			return;
		}

		if (!cs::engine::AcquireSunShadowLights<3>() || !cs::engine::AcquireSunCascadeMirror()) {
			L->warn("RayTracing: sun shadow light substrate unavailable; O3-4 ortho cascade bypass inactive.");
		}

		// Late priority runs AFTER PhysicalShadows::OnPreDeferredLights (Default) and BEFORE DFLight / DFTiledLighting!
		if (!cs::engine::RegisterPreDeferredLightsImpl(
				*this, [this] { OnPreDeferredLights(); }, cs::engine::HookPriority::Late) ||
			!cs::engine::RegisterPreDeferredComposite(
				*this, [this] { OnPreDeferredComposite(); }, cs::engine::HookPriority::Late) ||
			!cs::engine::RegisterPreImagespace(
				*this, [this] { OnPreImagespace(); }, cs::engine::HookPriority::Late) ||
			!cs::engine::RegisterPostTonemap(
				*this, [this] { OnPostTonemap(); }, cs::engine::HookPriority::Late)) {
			FailLoad("Failed to register RayTracing render hooks.");
			return;
		}

		_registrationsReady.store(true, std::memory_order_release);
		L->info("Registered RayTracing (DXR 1.1) hooks (default enabled={}).", IsEnabled());
	}

	void RayTracing::OnD3D11Ready(IDXGIAdapter*, ID3D11Device*)
	{
		auto& backend = render::D3D12Backend::Get();
		_dxrSupported = backend.IsReady() && backend.Capabilities().HasDxr11();
		L->info("RayTracing D3D11Ready: D3D12Backend ready={}, DXR1.1 supported={}.",
			backend.IsReady(), _dxrSupported);
	}

	void RayTracing::OnEnabledChanged(bool a_enabled) noexcept
	{
		// Never mutate GPU resources on the UI/REST thread; OnPreDeferredLights handles render-thread teardown/resume.
		if (a_enabled) {
			_initFailed = false;
			_lastCellSwitchTime = std::chrono::steady_clock::now();
			_l2PressureSec = 0.0f;
			_reflGuardWeight = 1.0f;
			_denoiser.ResetHistory();
		}
	}

	void RayTracing::OnRuntimeQuarantined(std::string_view, std::string_view) noexcept
	{
		DisableAndReleaseGpu();
	}

	void RayTracing::SyncMutualExclusion(bool a_sun, bool a_local, bool a_gi, bool a_refl, bool a_needScene) noexcept
	{
		(void)a_local;
		if (a_sun != _lastSunOverride) {
			_lastSunOverride = a_sun;
			if (auto* ps = PhysicalShadows::GetSingleton()) {
				ps->SetExternalSunShadowOverride(a_sun);
			}
			if (auto* sss = ScreenSpaceShadows::GetSingleton()) {
				sss->SetExternalSunShadowOverride(a_sun);
			}
		}
		if (a_gi != _lastGiOverride) {
			_lastGiOverride = a_gi;
			if (auto* gi = GlobalIllumination::GetSingleton()) {
				gi->SetExternalRtGiOverride(a_gi);
			}
		}
		if (a_refl != _lastReflOverride) {
			_lastReflOverride = a_refl;
			if (auto* ssr = ScreenSpaceReflections::GetSingleton()) {
				ssr->SetExternalRtReflectionsOverride(a_refl);
			}
		}
		const bool suppressShadowCache = a_sun;
		if (a_needScene != _lastSceneDemand || suppressShadowCache != _overridesApplied) {
			_lastSceneDemand = a_needScene;
			_overridesApplied = suppressShadowCache;
			if (auto* se = SceneEngine::GetSingleton()) {
				se->SetExternalDxrDemand(a_needScene, a_needScene, suppressShadowCache);
			}
		}
	}

	void RayTracing::DisableAndReleaseGpu() noexcept
	{
		SyncMutualExclusion(false, false, false, false, false);
		if (auto* ps = PhysicalShadows::GetSingleton()) {
			ps->SetExternalSunCascadeBypass(false);
		}
		scene_engine::VanillaEnginePerfHooks::SetDxrSunShadowActive(false);
		cs::engine::ClearExternalSunCascades();
		_denoiser.Shutdown(false);
		_pendingCompositeFence12To11 = 0;
		_lastOutputs = {};
		_lastRtParams0 = { 0.0f, 0.0f, 0.0f, 0.0f };
		_lastNeedPrevSceneColor = false;
		_activeLastFrame.store(false, std::memory_order_relaxed);
		if (!_l3Suspended) {
			_vramGuardLevel.store(0u, std::memory_order_relaxed);
			_sustainedBudgetPressureFrames = 0u;
			_l3EmergencyFrames = 0u;
			_l3RecoverySec = 0.0f;
			_hasVramTickTime = false;
		}
		_l2PressureSec = 0.0f;
		_reflGuardWeight = 1.0f;
		if (auto* ctx = cs::engine::GetImmediateContext()) {
			ID3D11ShaderResourceView* null1 = nullptr;
			ID3D11ShaderResourceView* null2[2]{ nullptr, nullptr };
			cs::engine::BindFrameShaderResources(ctx, cs::engine::ShaderStage::kPixel, cs::render::kPhysicalShadowsMaskSlot.first, 1, &null1);
			cs::engine::BindFrameShaderResources(ctx, cs::engine::ShaderStage::kPixel, cs::render::kGlobalIlluminationSlot.first + 3u, 1, &null1);
			cs::engine::BindFrameShaderResources(ctx, cs::engine::ShaderStage::kPixel, cs::render::kScreenSpaceReflectionsDeferredSlot.first, 1, &null1);
			cs::engine::BindFrameShaderResources(ctx, cs::engine::ShaderStage::kPixel, cs::render::kRtLocalShadowsSlot.first, 2, null2);
			cs::engine::BindFrameShaderResources(ctx, cs::engine::ShaderStage::kCompute, cs::render::kRtLocalShadowsSlot.first, 2, null2);
			cs::render::SetRayTracingSharedState(ctx, _lastRtParams0, false, 0u, false, 0u);
		}
	}

	void RayTracing::EvaluateVramGuard(Settings& a_eff) noexcept
	{
		const auto now = std::chrono::steady_clock::now();
		float dtSec = 0.016f;
		if (_hasVramTickTime) {
			dtSec = std::clamp(std::chrono::duration<float>(now - _lastVramTickTime).count(), 0.001f, 0.25f);
		} else {
			_hasVramTickTime = true;
			if (_lastCellSwitchTime.time_since_epoch().count() == 0) {
				_lastCellSwitchTime = now;
			}
		}
		_lastVramTickTime = now;

		auto& backend = render::D3D12Backend::Get();
		double dedicatedMiB = 0.0;
		QueryLocalVramMiB(backend.Adapter(), _lastVramUsageMiB, _lastVramBudgetMiB, dedicatedMiB);
		if (_lastVramBudgetMiB <= 100.0 && dedicatedMiB <= 100.0) {
			_vramGuardLevel.store(0u, std::memory_order_relaxed);
			_l2PressureSec = 0.0f;
			_reflGuardWeight = (std::min)(1.0f, _reflGuardWeight + dtSec * 2.0f);
			return;
		}
		// Guard against transient 1-frame WDDM budget dips (e.g., Alt-Tab / overlay focus blips), while
		// strictly honoring sustained real DXGI budget pressure (when external apps genuinely occupy VRAM
		// and drive CurrentUsage > 94% of real Budget for >= 45 consecutive frames) to prevent PCIe thrashing.
		const double realBudget = (_lastVramBudgetMiB > 100.0) ? _lastVramBudgetMiB : dedicatedMiB;
		const double realFreeMiB = (std::max)(0.0, realBudget - _lastVramUsageMiB);
		const bool criticalSpill = (realBudget > 100.0) &&
		                           ((_lastVramUsageMiB >= realBudget * 0.99) || (realFreeMiB < 256.0));
		if (criticalSpill) {
			if (_l3EmergencyFrames < 60u) {
				++_l3EmergencyFrames;
			}
		} else if (realBudget <= 100.0 || _lastVramUsageMiB < realBudget * 0.93) {
			_l3EmergencyFrames = 0u;
		}

		// VRAM Guard L3 emergency suspend (bypasses 5.0 s cell-switch grace!):
		// Prevents 4 FPS PCIe spill & Frame Generation auto-disable during extreme 4K streaming / CharGen spikes.
		if (_l3Suspended) {
			const bool recovered = (realBudget <= 100.0) || (_lastVramUsageMiB < realBudget * 0.82 && realFreeMiB > 1280.0);
			if (recovered) {
				_l3RecoverySec += dtSec;
			} else {
				_l3RecoverySec = 0.0f;
			}
			if (_l3RecoverySec >= 10.0f) {
				_l3Suspended = false;
				_l3RecoverySec = 0.0f;
				_l3EmergencyFrames = 0u;
				_l2PressureSec = 3.0f;
				_reflGuardWeight = 0.0f;
				_vramGuardLevel.store(2u, std::memory_order_relaxed);
				L->info(
					"RayTracing VRAM Guard L3 recovered ({:.0f}/{:.0f} MiB, free={:.0f} MiB): ramping back via L2 cleanly.",
					_lastVramUsageMiB, realBudget, realFreeMiB);
			} else {
				_vramGuardLevel.store(3u, std::memory_order_relaxed);
				a_eff.EnableRtSunShadows = false;
				a_eff.EnableRtLocalShadows = false;
				a_eff.EnableRtGi = false;
				a_eff.EnableRestirGi = false;
				a_eff.EnableRtReflections = false;
				return;
			}
		} else if (_l3EmergencyFrames >= 20u) {
			_l3Suspended = true;
			_l3RecoverySec = 0.0f;
			_vramGuardLevel.store(3u, std::memory_order_relaxed);
			a_eff.EnableRtSunShadows = false;
			a_eff.EnableRtLocalShadows = false;
			a_eff.EnableRtGi = false;
			a_eff.EnableRestirGi = false;
			a_eff.EnableRtReflections = false;
			L->warn(
				"RayTracing VRAM Guard L3 EMERGENCY SUSPEND ({:.0f}/{:.0f} MiB, free={:.0f} MiB): releasing DXR scene & denoiser to prevent PCIe spill / FG drop.",
				_lastVramUsageMiB, realBudget, realFreeMiB);
			return;
		}

		if (_lastVramBudgetMiB > 100.0 && _lastVramUsageMiB > _lastVramBudgetMiB * 0.94) {
			if (_sustainedBudgetPressureFrames < 120u) {
				++_sustainedBudgetPressureFrames;
			}
		} else if (_lastVramBudgetMiB <= 100.0 || _lastVramUsageMiB < _lastVramBudgetMiB * 0.86) {
			if (_sustainedBudgetPressureFrames > 0u) {
				--_sustainedBudgetPressureFrames;
			}
		}
		const bool sustainedBudgetTight = (_sustainedBudgetPressureFrames >= 45u) && (_lastVramBudgetMiB > 100.0);
		double effectiveCapMiB = _lastVramBudgetMiB;
		if (dedicatedMiB > 100.0) {
			effectiveCapMiB = sustainedBudgetTight ? (std::min)(dedicatedMiB - 384.0, _lastVramBudgetMiB) : (std::min)(dedicatedMiB - 384.0, (std::max)(_lastVramBudgetMiB, dedicatedMiB * 0.90));
		}
		const double ratio = _lastVramUsageMiB / (std::max)(effectiveCapMiB, 100.0);
		const std::uint32_t prevLevel = _vramGuardLevel.load(std::memory_order_relaxed);
		std::uint32_t level = prevLevel;

		// 5.0 s post-load / cell-transition grace window + 3.0 s sustained-pressure debounce before tripping L2:
		// prevents transient 4K cell streaming spikes on 12 GB GPUs from snapping RT Reflections off mid-shot!
		const float sinceCellSwitchSec = std::chrono::duration<float>(now - _lastCellSwitchTime).count();
		const bool inGraceWindow = (sinceCellSwitchSec < 5.0f);
		if (ratio > 0.96 && !inGraceWindow) {
			_l2PressureSec = (std::min)(_l2PressureSec + dtSec, 10.0f);
		} else if (ratio < 0.93) {
			_l2PressureSec = (std::max)(0.0f, _l2PressureSec - dtSec * 2.0f);
		}

		// Hysteresis prevents rapid oscillation near 12 GB VRAM budget boundaries.
		if (ratio > 0.96 && _l2PressureSec >= 3.0f) {
			level = 2u;
		} else if (ratio > 0.91) {
			level = (std::max)(level, 1u);
		} else if (ratio < 0.84) {
			level = 0u;
		} else if (ratio < 0.89 && level == 2u) {
			level = 1u;
		}
		_vramGuardLevel.store(level, std::memory_order_relaxed);

		if (level >= 1u) {
			a_eff.HalfResSunShadows = true;
			a_eff.HalfResLocalShadows = true;
			a_eff.HalfResGi = true;
			a_eff.HalfResReflections = true;
		}
		// Smooth 0.5 s ramp when entering/exiting L2 so RT Reflections dissolves gently into cubemaps instead of 1-frame snapping;
		// also sleep ReSTIR GI reservoir buffers under L2+ to immediately free ~56-126 MiB VRAM.
		if (level >= 2u) {
			a_eff.EnableRestirGi = false;
			_reflGuardWeight = (std::max)(0.0f, _reflGuardWeight - dtSec * 2.0f);
			if (_reflGuardWeight <= 0.01f) {
				a_eff.EnableRtReflections = false;
			}
			if (prevLevel < 2u) {
				L->warn(
					"RayTracing VRAM Guard L2 entered ({:.0f}/{:.0f} MiB, {:.0f}%): enforcing half-res & fading out RT Reflections to prevent PCIe spill.",
					_lastVramUsageMiB, _lastVramBudgetMiB, ratio * 100.0);
			} else {
				CS_LOG_EVERY_MS(L, 60000, spdlog::level::info,
					"RayTracing VRAM Guard L2 sustained ({:.0f}/{:.0f} MiB, {:.0f}%, blend={:.2f}).",
					_lastVramUsageMiB, _lastVramBudgetMiB, ratio * 100.0, _reflGuardWeight);
			}
		} else {
			if (prevLevel >= 2u) {
				L->info(
					"RayTracing VRAM Guard recovered to L{} ({:.0f}/{:.0f} MiB, {:.0f}%): restoring RT Reflections.",
					level, _lastVramUsageMiB, _lastVramBudgetMiB, ratio * 100.0);
			}
			_reflGuardWeight = (std::min)(1.0f, _reflGuardWeight + dtSec * 2.0f);
		}
	}

	void RayTracing::WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4)
	{
		if (!IsEnabled() || !IsHealthy() || !_activeLastFrame.load(std::memory_order_relaxed)) {
			a_fo4.RTParams0 = { 0.0f, 0.0f, 0.0f, 0.0f };
			return;
		}
		a_fo4.RTParams0 = _lastRtParams0;
	}

	void RayTracing::BindForwardConsumer(ID3D11DeviceContext* a_context) const noexcept
	{
		if (!a_context || !_activeLastFrame.load(std::memory_order_relaxed))
			return;
		if (_lastOutputs.sunProduced && _lastOutputs.sunShadowSrv) {
			cs::engine::BindInjectionShaderResources(
				a_context, cs::render::kPhysicalShadowsMaskSlot.first, 1, &_lastOutputs.sunShadowSrv);
		}
		if (_lastOutputs.sunCascadeProduced) {
			if (auto* mirror = cs::engine::GetSunCascadeMirrorSRV()) {
				if (auto* lights = cs::engine::GetSunShadowLightsSRV<2>()) {
					cs::engine::BindInjectionShaderResources(a_context, cs::render::kSunCascadeMirrorSlot, 1, &mirror);
					cs::engine::BindInjectionShaderResources(a_context, cs::render::kSunShadowLightsSlot, 1, &lights);
				}
			}
		}
	}

	void RayTracing::BindDeferredOutputs(ID3D11DeviceContext* a_context, bool a_forComposite) const noexcept
	{
		if (!a_context)
			return;

		if (!a_forComposite) {
			if (_lastOutputs.sunProduced && _lastOutputs.sunShadowSrv) {
				cs::engine::BindFrameShaderResources(
					a_context, cs::engine::ShaderStage::kPixel,
					cs::render::kPhysicalShadowsMaskSlot.first, 1, &_lastOutputs.sunShadowSrv);
			}
			if (_lastOutputs.localProduced && _lastOutputs.localTagsSrv && _lastOutputs.localVisSrv) {
				ID3D11ShaderResourceView* srvs[2]{ _lastOutputs.localTagsSrv, _lastOutputs.localVisSrv };
				cs::engine::BindFrameShaderResources(
					a_context, cs::engine::ShaderStage::kPixel,
					cs::render::kRtLocalShadowsSlot.first, 2, srvs);
				cs::engine::BindFrameShaderResources(
					a_context, cs::engine::ShaderStage::kCompute,
					cs::render::kRtLocalShadowsSlot.first, 2, srvs);
			}
			// Phase P6-P1: When Stage 2 (GI/Reflections) is overlapping DeferredLightsImpl, defer t123/t46 binding
			// to OnPreDeferredComposite (after fenceComposite) so D3D11 never holds SRVs while D3D12 writes UAVs!
			if (_pendingCompositeFence12To11 != 0ull) {
				return;
			}
		}

		if (_lastOutputs.giProduced && _lastOutputs.giSrv) {
			// t123 = kGlobalIlluminationSlot.first + 3 (GINearField)
			cs::engine::BindFrameShaderResources(
				a_context, cs::engine::ShaderStage::kPixel,
				cs::render::kGlobalIlluminationSlot.first + 3u, 1, &_lastOutputs.giSrv);
		}
		if (_lastOutputs.reflectionsProduced && _lastOutputs.reflectionsSrv) {
			cs::engine::BindFrameShaderResources(
				a_context, cs::engine::ShaderStage::kPixel,
				cs::render::kScreenSpaceReflectionsDeferredSlot.first, 1, &_lastOutputs.reflectionsSrv);
		}
	}

	void RayTracing::OnPreDeferredLights()
	{
		if (!_registrationsReady.load(std::memory_order_acquire))
			return;

		auto& backend = render::D3D12Backend::Get();
		auto* sceneEngine = SceneEngine::GetSingleton();
		const bool sceneEngineReady = sceneEngine && sceneEngine->IsEnabled() && sceneEngine->IsHealthy();
		const bool wantActive =
			!_initFailed &&
			IsEnabled() && IsHealthy() &&
			sceneEngineReady &&
			backend.IsReady() && backend.Capabilities().HasDxr11() &&
			render::IsSharedDataReady();

		if (!wantActive) {
			_l3Suspended = false;
			_l3EmergencyFrames = 0u;
			_l3RecoverySec = 0.0f;
			if (_denoiser.IsReady() || _lastSceneDemand || _lastSunOverride || _lastGiOverride || _lastReflOverride) {
				DisableAndReleaseGpu();
			}
			return;
		}

		const auto frameState = render::GetFrameState();
		if (frameState.mainOrLoading) {
			_activeLastFrame.store(false, std::memory_order_relaxed);
			return;
		}
		if (frameState.HasReset(render::kWorldAnchoredResets)) {
			_denoiser.ResetHistory();
		}

		// Detect interior/exterior cell switches BEFORE evaluating VRAM Guard so post-load grace engages immediately.
		if (const auto* tes = RE::TES::GetSingleton()) {
			const bool inInt = tes->interiorCell != nullptr;
			const std::uint32_t id = inInt ? tes->interiorCell->GetFormID() : (tes->worldSpace ? tes->worldSpace->GetFormID() : 0u);
			if (inInt != _lastInInterior || id != _lastCellOrWorldId) {
				_lastInInterior = inInt;
				_lastCellOrWorldId = id;
				_lastCellSwitchTime = std::chrono::steady_clock::now();
				_l2PressureSec = 0.0f;
				_denoiser.ResetHistory();
			}
		}

		Settings eff = _settings;
		EvaluateVramGuard(eff);

		const bool anyRtSub = eff.EnableRtSunShadows || eff.EnableRtLocalShadows || eff.EnableRtGi || eff.EnableRtReflections;
		if (!anyRtSub) {
			if (_l3Suspended) {
				if (sceneEngine && sceneEngine->GetRayTracingScene().IsReady()) {
					sceneEngine->GetRayTracingScene().Shutdown(false);
				}
			}
			DisableAndReleaseGpu();
			return;
		}

		auto* ctx = cs::engine::GetImmediateContext();
		const auto camera = cs::engine::GetCapturedWorldCameraRecord();
		if (!ctx || !camera) {
			return;
		}

		// Initialize DXR scene & denoiser BEFORE engaging mutual exclusion so init failure never locks out
		// vanilla/D3D11 PhysicalShadows, GlobalIllumination, or ScreenSpaceReflections!
		auto& rtScene = sceneEngine->GetRayTracingScene();
		if (!rtScene.IsReady()) {
			if (!rtScene.Initialize(backend)) {
				_initFailed = true;
				L->error("RayTracing: RayTracingScene initialization failed; restoring D3D11 lighting/shadows/SSR.");
				DisableAndReleaseGpu();
				return;
			}
			rtScene.BootstrapFromResidentScene();
		}
		if (!_denoiser.IsReady()) {
			if (!_denoiser.Initialize(backend)) {
				_initFailed = true;
				L->error("RayTracing: RtDenoiser initialization failed; shutting down RT scene and restoring D3D11 lighting/shadows/SSR.");
				rtScene.Shutdown(false);
				DisableAndReleaseGpu();
				return;
			}
		}

		SyncMutualExclusion(
			eff.EnableRtSunShadows,
			eff.EnableRtLocalShadows,
			eff.EnableRtGi,
			eff.EnableRtReflections,
			true);

		// Refresh all 5 zero-copy G-Buffer MRTs (Albedo, Normal, Environment, MotionVectors, AmbientMaterial).
		(void)backend.RefreshAdoptedGBufferTargets();

		const auto res = render::GetRenderResolution();
		const std::uint32_t allocW = res.output.width;
		const std::uint32_t allocH = res.output.height;
		const std::uint32_t renderW = res.render.width;
		const std::uint32_t renderH = res.render.height;
		if (allocW == 0u || allocH == 0u || renderW == 0u || renderH == 0u) {
			return;
		}

		render::d3d12::SnanSceneDescriptor snanDesc{};
		const bool hasSnan = sceneEngine->TryGetSnanSceneDescriptor(snanDesc);
		const render::d3d12::SnanSceneDescriptor* snanPtr = hasSnan ? &snanDesc : nullptr;

		// Snapshot world lights & current SharedData before D3D11 prep so CloudOcclusionCube readback uses the live sun direction.
		std::span<const light_limit_fix::LightData> worldLights;
		std::span<const light_limit_fix::ConeData> worldCones;
		if (auto* llf = LightLimitFix::GetSingleton()) {
			(void)llf->GetWorldLightsCpu(worldLights, worldCones);
		}
		render::FrameDataCB frameData{};
		render::SharedDataCB sharedData{};
		render::FO4SharedDataCB fo4Data{};
		render::GetLatestSharedDataSnapshot(frameData, sharedData, fo4Data);

		DirectX::XMFLOAT3 sunDirForCloud{ fo4Data.SunDiscDirection.x, fo4Data.SunDiscDirection.y, fo4Data.SunDiscDirection.z };
		if (sunDirForCloud.x * sunDirForCloud.x + sunDirForCloud.y * sunDirForCloud.y + sunDirForCloud.z * sunDirForCloud.z < 1e-4f) {
			sunDirForCloud = { sharedData.DirLightDirection.x, sharedData.DirLightDirection.y, sharedData.DirLightDirection.z };
		}

		// 1. D3D11 prep (geometry packing + material thumbs + 32-byte SkyIBL copy + 5x5 CloudOcclusionCube readback) BEFORE the single JoinD3D11 fence!
		_pendingCompositeFence12To11 = 0;
		{
			const cs::engine::ScopedEngineCpuPhase prepPhase{ cs::engine::EngineCpuPhase::kRtPrepCpu };
			rtScene.PrepareD3D11Sync(ctx, *camera, snanPtr);
			_denoiser.PrepareD3D11Inputs(ctx, eff.EnableRtGi || eff.EnableRtReflections, sharedData.InInterior != 0u, &sunDirForCloud);
		}
		_lastNeedPrevSceneColor = eff.EnableRtGi || eff.EnableRtReflections;

		// 2. TWO-PHASE FENCE-PIPELINED D3D12 SUBMISSION (single JoinD3D11 Flush, zero extra allocator):
		//    Stage 1 (list1): BLAS/SkinRefit/TLAS + SunCascadeDepth + SunShadows + LocalShadows -> Signal12To11(fenceShadows)
		//                     so D3D11 DeferredLightsImpl starts immediately!
		//    Stage 2 (list2): RadianceCache + RTGI + ReSTIR GI + Reflections + CopyPrevCanonDepth -> Signal12To11(fenceComposite)
		//                     overlapped with D3D11 DeferredLightsImpl and awaited in OnPreDeferredComposite()!
		render::d3d12::FrameCommandContext* frame = nullptr;
		std::vector<render::d3d12::GpuTimingSample> completedSamples;
		{
			const cs::engine::ScopedEngineCpuPhase waitPhase{ cs::engine::EngineCpuPhase::kRtFenceWaitCpu };
			if (FAILED(backend.Queues().BeginFrameSlot(frame, render::d3d12::kDefaultGpuWaitTimeoutMs, &completedSamples)) ||
				!frame || !frame->directList4) {
				return;
			}
			if (!completedSamples.empty()) {
				rtScene.HarvestTimings(completedSamples);
				_denoiser.HarvestTimings(completedSamples);
			}
			backend.Descriptors().BeginFrameSlot(frame->slot);

			if (FAILED(backend.JoinD3D11(render::d3d12::QueueType::kDirect)) ||
				FAILED(frame->directAllocator->Reset()) ||
				FAILED(frame->directList->Reset(frame->directAllocator.get(), nullptr))) {
				return;
			}
		}

		auto* list4 = frame->directList4.get();
		auto& timer = backend.GetGpuTimer();
		const auto d1Debug = sceneEngine->GetDxrDebugMode();
		const bool canSplitStage2 = (frame->directList4Stage2 != nullptr);

		ray_tracing::RtPassOutputs outputs{};
		ray_tracing::RtStageContext stageCtx{};
		{
			const cs::engine::ScopedEngineCpuPhase recPhase{ cs::engine::EngineCpuPhase::kRtRecordCpu };

			timer.Begin(frame->directTiming, true);
			timer.BeginScope(list4, frame->directTiming, "D3D12::RT/Frame");

			{
				render::d3d12::InteropBatchScope batch1(list4);
				rtScene.RecordD3D12SceneUpdate(list4, frame->slot, *camera, snanPtr, batch1, timer, frame->directTiming);
				outputs = _denoiser.RecordShadowStage(
					list4,
					frame->slot,
					rtScene,
					*camera,
					frameData,
					sharedData,
					fo4Data,
					allocW,
					allocH,
					renderW,
					renderH,
					worldLights,
					worldCones,
					eff,
					batch1,
					timer,
					frame->directTiming,
					_reflGuardWeight,
					canSplitStage2,
					stageCtx);
				if (!stageCtx.hasPendingStage2 && d1Debug != render::d3d12::RtDebugViewMode::kOff) {
					rtScene.RecordD3D12DebugTrace(
						list4, frame->slot, *camera, renderW, renderH, d1Debug, batch1, timer, frame->directTiming);
				}
				batch1.End();
			}

			if (stageCtx.hasPendingStage2) {
				// Submit Stage 1 and unblock D3D11 DeferredLightsImpl as soon as Shadows finish!
				if (FAILED(list4->Close())) {
					return;
				}
				ID3D12CommandList* lists1[]{ list4 };
				backend.GetCommandQueue()->ExecuteCommandLists(1, lists1);

				std::uint64_t fenceShadows12To11 = 0;
				if (SUCCEEDED(backend.Queues().Signal12To11(render::d3d12::QueueType::kDirect, fenceShadows12To11))) {
					(void)backend.D3D11WaitsForQueue(fenceShadows12To11);
				}

				// Record & submit Stage 2 (RadianceCache + RTGI + ReSTIR GI + Reflections) on the SAME directAllocator.
				auto* list4Stage2 = frame->directList4Stage2.get();
				if (FAILED(frame->directListStage2->Reset(frame->directAllocator.get(), nullptr))) {
					// Stage 1 was already submitted; retire allocator safely on Stage 1 completion!
					std::uint64_t internalFence = 0;
					if (SUCCEEDED(backend.Queues().SignalInternal(render::d3d12::QueueType::kDirect, internalFence))) {
						frame->completionInternalFence = internalFence;
					}
					return;
				}
				{
					render::d3d12::InteropBatchScope batch2(list4Stage2);
					_denoiser.RecordRadianceStage(
						list4Stage2,
						stageCtx,
						outputs,
						batch2,
						timer,
						frame->directTiming,
						/*a_rebindRootAndSharedInputs=*/true);
					if (d1Debug != render::d3d12::RtDebugViewMode::kOff) {
						rtScene.RecordD3D12DebugTrace(
							list4Stage2, frame->slot, *camera, renderW, renderH, d1Debug, batch2, timer, frame->directTiming);
					}
					batch2.End();
				}
				timer.EndScope(list4Stage2, frame->directTiming, "D3D12::RT/Frame");
				timer.Resolve(list4Stage2, frame->directTiming);

				if (FAILED(list4Stage2->Close())) {
					std::uint64_t internalFence = 0;
					if (SUCCEEDED(backend.Queues().SignalInternal(render::d3d12::QueueType::kDirect, internalFence))) {
						frame->completionInternalFence = internalFence;
					}
					return;
				}
				ID3D12CommandList* lists2[]{ list4Stage2 };
				backend.GetCommandQueue()->ExecuteCommandLists(1, lists2);

				std::uint64_t internalFence = 0;
				std::uint64_t fenceComposite12To11 = 0;
				if (FAILED(backend.TrySignalQueue12To11(fenceComposite12To11, &internalFence))) {
					if (SUCCEEDED(backend.Queues().SignalInternal(render::d3d12::QueueType::kDirect, internalFence))) {
						frame->completionInternalFence = internalFence;
					}
					return;
				}
				frame->completionInternalFence = internalFence;
				timer.Commit(frame->directTiming);
				// Defer D3D11 wait for GI/Reflections until OnPreDeferredComposite so DeferredLightsImpl overlaps Stage 2!
				_pendingCompositeFence12To11 = fenceComposite12To11;
			} else {
				timer.EndScope(list4, frame->directTiming, "D3D12::RT/Frame");
				timer.Resolve(list4, frame->directTiming);

				if (FAILED(list4->Close())) {
					return;
				}
				ID3D12CommandList* lists[]{ list4 };
				backend.GetCommandQueue()->ExecuteCommandLists(1, lists);

				std::uint64_t internalFence = 0;
				std::uint64_t fence12To11 = 0;
				if (FAILED(backend.TrySignalQueue12To11(fence12To11, &internalFence))) {
					// Guard against premature allocator reset 3 frames later if ExecuteCommandLists already submitted.
					if (SUCCEEDED(backend.Queues().SignalInternal(render::d3d12::QueueType::kDirect, internalFence))) {
						frame->completionInternalFence = internalFence;
					}
					return;
				}
				frame->completionInternalFence = internalFence;
				timer.Commit(frame->directTiming);

				(void)backend.D3D11WaitsForQueue(fence12To11);
			}
		}

		_lastOutputs = outputs;

		// Phase O3-4: Publish DXR 1.1 orthographic sun cascades (512x512x3 R16_UNORM) directly into
		// DirectionalShadowLights<2/3>, SunCascadeMirror (t18), and SunCascadeArray (Skylighting/SSS),
		// bypassing 100% of vanilla BSShadowDirectionalLight CPU/GPU rendering whenever Atmosphere owns godrays.
		const auto* atmo = Atmosphere::GetSingleton();
		const bool allowFullCascadeBypass =
			outputs.sunCascadeProduced && outputs.sunCascadeSrv &&
			atmo && atmo->IsEnabled() && atmo->IsHealthy();
		bool publishedExternalCascades = false;
		if (allowFullCascadeBypass) {
			publishedExternalCascades = cs::engine::PublishExternalSunCascades(
				ctx, outputs.sunCascadeSnapshot, outputs.sunCascadeSrv);
		} else {
			cs::engine::ClearExternalSunCascades();
		}
		if (auto* ps = PhysicalShadows::GetSingleton()) {
			ps->SetExternalSunCascadeBypass(publishedExternalCascades);
		}
		scene_engine::VanillaEnginePerfHooks::SetDxrSunShadowActive(publishedExternalCascades || outputs.sunProduced);

		// Publish RTParams0 + PhysicalShadows / SSR shared flags in b7 in place!
		std::uint32_t rtFlags = 0u;
		if (outputs.sunProduced)
			rtFlags |= (1u << 0);
		if (outputs.localProduced)
			rtFlags |= (1u << 1);
		if (outputs.giProduced)
			rtFlags |= (1u << 2);
		if (outputs.reflectionsProduced)
			rtFlags |= (1u << 3);
		if (outputs.giHalfRes)
			rtFlags |= (1u << 4);
		if (outputs.localHalfRes)
			rtFlags |= (1u << 5);

		_lastRtParams0 = {
			outputs.sunProduced ? 1.0f : 0.0f,
			outputs.localProduced ? std::clamp(eff.LocalShadowStrength, 0.0f, 1.0f) : 0.0f,
			outputs.giProduced ? std::clamp(eff.GiIntensity, 0.0f, 2.5f) : 0.0f,
			std::bit_cast<float>(rtFlags)
		};

		// Preserve PhysicalShadows bit 1 (LocalAndFocusShadows) & contact blend;
		// set bit 0 (active) + bit 2 (4u = 2 km RT sun shadow) + bit 3 (8u = half-res bilateral upsample).
		std::uint32_t sunFlags = fo4Data.EnabledPhysicalShadows;
		if (outputs.sunProduced) {
			sunFlags = (sunFlags & 0xFFFFFFF2u) | 1u | 4u | (outputs.sunHalfRes ? 8u : 0u) | (166u << 8u);
		}
		_lastSunShadowFlags = sunFlags;

		// Preserve WaterSSR bit 1 when ScreenSpaceReflections WaterSSR is active; set bit 0 (deferred active) + optional bit 3 (half-res).
		std::uint32_t ssrFlags = fo4Data.EnabledScreenSpaceReflections;
		if (outputs.reflectionsProduced) {
			ssrFlags = (ssrFlags & ~(1u | 8u | 16u)) | 1u | (outputs.reflectionsHalfRes ? 8u : 0u);
		}
		_lastSsrFlags = ssrFlags;

		_activeLastFrame.store(rtFlags != 0u, std::memory_order_relaxed);
		BindDeferredOutputs(ctx, /*a_forComposite=*/false);
		render::SetRayTracingSharedState(
			ctx,
			_lastRtParams0,
			outputs.sunProduced,
			_lastSunShadowFlags,
			outputs.reflectionsProduced,
			_lastSsrFlags);
	}

	void RayTracing::OnPreDeferredComposite()
	{
		if (!_activeLastFrame.load(std::memory_order_relaxed))
			return;
		if (_pendingCompositeFence12To11 != 0ull) {
			const std::uint64_t fence = std::exchange(_pendingCompositeFence12To11, 0ull);
			(void)render::D3D12Backend::Get().D3D11WaitsForQueue(fence);
		}
		if (auto* ctx = cs::engine::GetImmediateContext()) {
			BindDeferredOutputs(ctx, /*a_forComposite=*/true);
			render::SetRayTracingSharedState(
				ctx,
				_lastRtParams0,
				_lastOutputs.sunProduced,
				_lastSunShadowFlags,
				_lastOutputs.reflectionsProduced,
				_lastSsrFlags);
		}
	}

	void RayTracing::OnPreImagespace()
	{
		if (!_activeLastFrame.load(std::memory_order_relaxed) || !_lastNeedPrevSceneColor || !_denoiser.IsReady())
			return;
		if (render::GetFrameState().mainOrLoading)
			return;
		// Keep PrevSceneColor frozen while a debug view overwrites kMain so debug overlays never feed back!
		const std::uint32_t uiMode = _uiDebugView.load(std::memory_order_acquire);
		if (uiMode != 0u || _settings.DebugView != 0u)
			return;
		auto* ctx = cs::engine::GetImmediateContext();
		auto* mainSrv = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kMain);
		const auto res = render::GetRenderResolution();
		if (!ctx || !mainSrv || res.output.width == 0u || res.output.height == 0u ||
			res.render.width == 0u || res.render.height == 0u) {
			return;
		}
		_denoiser.CapturePrevSceneColorD3D11(
			ctx, mainSrv,
			res.output.width, res.output.height,
			res.render.width, res.render.height);
	}

	void RayTracing::OnPostTonemap()
	{
		if (!_activeLastFrame.load(std::memory_order_relaxed))
			return;
		const std::uint32_t uiMode = _uiDebugView.load(std::memory_order_acquire);
		const std::uint32_t mode = uiMode != 0u ? uiMode : _settings.DebugView;
		if (mode == 0u)
			return;
		auto* ctx = cs::engine::GetImmediateContext();
		if (!ctx)
			return;
		ID3D11RenderTargetView* rtv = nullptr;
		ctx->OMGetRenderTargets(1, &rtv, nullptr);
		if (!rtv)
			return;
		_denoiser.BlitDebugOverlayD3D11(
			ctx,
			rtv,
			static_cast<ray_tracing::RtOutputDebugMode>(mode),
			_lastOutputs);
		rtv->Release();
	}

	bool RayTracing::ReloadShaders(std::string& a_error)
	{
		_initFailed = false;
		if (!_denoiser.IsReady()) {
			return true;
		}
		if (!_denoiser.ReloadShaders(&a_error)) {
			L->error("RayTracing ReloadShaders failed: {}", a_error);
			return false;
		}
		return true;
	}

	std::span<const FeatureDebugView> RayTracing::GetDebugViews() const noexcept
	{
		static constexpr std::array views{
			FeatureDebugView{ .id = "rt-sun-shadow", .label = "DXR Sun Shadow & Penumbra", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "rt-local-shadow", .label = "DXR Per-Light Local Shadows", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "rt-gi", .label = "DXR Multi-Bounce RTGI Irradiance", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "rt-reflections", .label = "DXR GGX Specular Reflections", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "rt-radiance-cache", .label = "DXR Radiance Cache Feed", .kind = FeatureDebugViewKind::kFullscreen }
		};
		return views;
	}

	void RayTracing::SetDebugView(std::string_view a_view) noexcept
	{
		std::uint32_t mode = 0u;
		if (a_view == "rt-sun-shadow")
			mode = 1u;
		else if (a_view == "rt-local-shadow")
			mode = 2u;
		else if (a_view == "rt-gi")
			mode = 3u;
		else if (a_view == "rt-reflections")
			mode = 4u;
		else if (a_view == "rt-radiance-cache")
			mode = 5u;
		_uiDebugView.store(mode, std::memory_order_release);
	}

	void RayTracing::CollectTelemetry(cs::telemetry::Sink& a_sink) const
	{
		const auto ds = _denoiser.GetStats();
		a_sink
			.Field("dxr_supported", _dxrSupported)
			.Field("active", _activeLastFrame.load(std::memory_order_relaxed))
			.Field("sun_produced", _lastOutputs.sunProduced)
			.Field("local_produced", _lastOutputs.localProduced)
			.Field("gi_produced", _lastOutputs.giProduced)
			.Field("reflections_produced", _lastOutputs.reflectionsProduced)
			.Field("vram_guard_level", static_cast<std::int64_t>(_vramGuardLevel.load(std::memory_order_relaxed)))
			.Field("vram_usage_mib", _lastVramUsageMiB)
			.Field("vram_budget_mib", _lastVramBudgetMiB)
			.Field("rt_denoiser_vram_mib", ds.denoiserVramMiB)
			.Field("rt_cache_vram_mib", ds.cacheVramMiB)
			.Field("rt_shared_out_vram_mib", ds.sharedOutVramMiB)
			.Field("rt_total_vram_mib", ds.totalVramMiB)
			.Field("rt_sun_ms", ds.lastSunGpuMs)
			.Field("rt_sun_cascade_ms", ds.lastSunCascadeGpuMs)
			.Field("rt_local_ms", ds.lastLocalGpuMs)
			.Field("rt_cache_ms", ds.lastCacheGpuMs)
			.Field("rt_gi_ms", ds.lastGiGpuMs)
			.Field("rt_restir_gi_ms", ds.lastRestirGiGpuMs)
			.Field("rt_reflections_ms", ds.lastReflGpuMs)
			.Field("rt_world_lights", static_cast<std::int64_t>(ds.activeWorldLights));
	}

	void RayTracing::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		const bool dis = !IsSwitchedOn();

		if (!_dxrSupported) {
			ui::native::DrawNote(i18n::Tr(
				"Hardware DXR 1.1 is unavailable on this GPU/driver; Ray Tracing stays dormant (0 ms / 0 MiB).",
				"当前 GPU/驱动不支持硬件 DXR 1.1，光线追踪模块保持休眠（0 ms / 0 MiB）。"));
		}

		if (const ui::Section section{ "rt-modules", i18n::Tr("Ray Tracing Modules (DXR 1.1)", "硬件光线追踪模块 (DXR 1.1)") }; section) {
			const ui::native::DisabledScope guard(dis || !_dxrSupported);
			field(&Settings::EnableRtSunShadows, { .label = i18n::Tr("RT Sun/Moon soft shadows (2 km)", "RT 太阳/月亮物理软阴影 (2 km)") });
			field(&Settings::EnableRtLocalShadows, { .label = i18n::Tr("RT Per-light local shadows", "RT 逐灯局部光源软阴影") });
			field(&Settings::EnableRtGi, { .label = i18n::Tr("RT Multi-bounce Global Illumination", "RT 多重反弹全局光照 (RTGI)") });
			field(&Settings::EnableRestirGi, { .label = i18n::Tr("ReSTIR GI spatiotemporal resampling", "ReSTIR GI 时空蓄水池重采样") });
			field(&Settings::EnableRtReflections, { .label = i18n::Tr("RT Specular reflections (GGX)", "RT 镜面硬件反射 (GGX)") });
			if (!dis && _dxrSupported) {
				const auto& draft = _live.Draft();
				const auto guardLvl = _vramGuardLevel.load(std::memory_order_relaxed);
				const bool reflShedByGuard = draft.EnableRtReflections && guardLvl >= 2u;
				const bool zh = i18n::IsChinese();
				std::string handled;
				const auto append = [&](std::string_view a_item) {
					if (!handled.empty())
						handled += zh ? "、" : ", ";
					handled += a_item;
				};
				if (draft.EnableRtSunShadows) {
					append(zh ? "物理阴影（太阳）" : "Physical Shadows (sun)");
					append(zh ? "接触阴影" : "Contact Shadows");
					append(zh ? "太阳静态阴影缓存" : "Static Sun Shadow Cache");
				}
				if (draft.EnableRtGi)
					append(zh ? "全局光照（DDGI）" : "Global Illumination (DDGI)");
				if (draft.EnableRtReflections && !reflShedByGuard)
					append(zh ? "屏幕延迟反射（SSR）" : "Deferred Screen Reflections (SSR)");
				if (!handled.empty()) {
					ui::native::DrawNote(zh ?
											 std::format("自动接管（无需手动关闭，关闭对应光追项即自动恢复）：{}。", handled) :
											 std::format("Auto-handles (no manual toggle needed; disabling an RT option restores them): {}.", handled),
						false);
				}
				if (reflShedByGuard) {
					ui::native::DrawNote(
						i18n::Tr("VRAM Guard (L2): RT reflections temporarily yielded back to Screen Reflections (SSR) to avoid VRAM paging, and will resume automatically once VRAM clears.",
							"显存保护生效（L2）：RT 镜面反射已暂时自动回退至屏幕反射（SSR）以避免爆显存掉帧，显存回落后自动恢复。"),
						false);
				}
			}
		}

		if (const ui::Section section{ "rt-resolution", i18n::Tr("Resolution & VRAM Guard", "分辨率与显存保护") }; section) {
			const ui::native::DisabledScope guard(dis || !_dxrSupported);
			field(&Settings::HalfResSunShadows, { .label = i18n::Tr("Half-res sun shadows", "半分辨率太阳阴影") });
			field(&Settings::HalfResLocalShadows, { .label = i18n::Tr("Half-res local shadows", "半分辨率局部阴影") });
			field(&Settings::HalfResGi, { .label = i18n::Tr("Half-res RTGI (bilateral upsample)", "半分辨率 RTGI (双边升采)") });
			field(&Settings::HalfResReflections, { .label = i18n::Tr("Half-res reflections (bilateral upsample)", "半分辨率反射 (双边升采)") });
		}

		if (const ui::Section section{ "rt-tuning", i18n::Tr("Lighting, Cache & Denoiser", "光照、辐射缓存与降噪") }; section) {
			const ui::native::DisabledScope guard(dis || !_dxrSupported);
			field(&Settings::SunPenumbraScale, { .label = i18n::Tr("Sun penumbra scale", "太阳半影倍率"), .format = "%.2f" });
			field(&Settings::SunShadowMaxDistM, { .label = i18n::Tr("Sun shadow distance (m)", "太阳阴影距离 (m)"), .format = "%.0f m" });
			field(&Settings::LocalShadowStrength, { .label = i18n::Tr("Local shadow strength", "局部阴影强度"), .format = "%.2f" });
			field(&Settings::LocalLightRadiusCm, { .label = i18n::Tr("Local lamp bulb radius (cm)", "局部光源灯泡半径 (cm)"), .format = "%.0f cm" });
			field(&Settings::GiIntensity, { .label = i18n::Tr("RTGI bounce intensity", "RTGI 间接反弹强度"), .format = "%.2f" });
			field(&Settings::GiMaxDistM, { .label = i18n::Tr("RTGI max trace distance (m)", "RTGI 最大追踪距离 (m)"), .format = "%.0f m" });
			field(&Settings::CacheMaxRaysPerFrame, { .label = i18n::Tr("Radiance cache rays / frame", "辐射缓存每帧光线预算") });
			field(&Settings::ReflectionMaxRoughness, { .label = i18n::Tr("Reflection max roughness", "反射最大粗糙度"), .format = "%.2f" });
			field(&Settings::ReflectionMaxDistM, { .label = i18n::Tr("Reflection max distance (m)", "反射最大距离 (m)"), .format = "%.0f m" });
			field(&Settings::TemporalStability, { .label = i18n::Tr("Denoiser temporal stability", "降噪时域稳定度"), .format = "%.2f" });
			field(&Settings::DenoiserPasses, { .label = i18n::Tr("A-Trous spatial passes", "A-Trous 空域降噪遍数") });
			field(&Settings::UseDlssRayReconstruction, { .label = i18n::Tr("Prefer DLSS Ray Reconstruction (optional)", "优先使用 DLSS 光线重建 (可选)") });
			if (cs::Menu::Get().IsDeveloperMode()) {
				field(&Settings::DebugView, { .label = i18n::Tr("RT Debug view (0-5)", "RT 调试视图 (0–5)") });
			}
		}

		if (const ui::Section section{ "rt-status", i18n::Tr("Live DXR Telemetry", "实时 DXR 遥测") }; section) {
			const auto ds = _denoiser.GetStats();
			const auto guardLvl = _vramGuardLevel.load(std::memory_order_relaxed);
			ui::native::DrawNote(std::format(
				"RT VRAM: {:.1f} MiB (Denoiser {:.1f} + Cache {:.1f} + Shared {:.1f}) | Adapter {:.0f}/{:.0f} MiB (Guard L{})",
				ds.totalVramMiB, ds.denoiserVramMiB, ds.cacheVramMiB, ds.sharedOutVramMiB,
				_lastVramUsageMiB, _lastVramBudgetMiB, guardLvl));
			ui::native::DrawNote(std::format(
				"GPU ms: Sun {:.2f} (Casc {:.2f}) | Local {:.2f} ({} lights) | Cache {:.2f} | GI {:.2f} (ReSTIR {:.2f}) | Refl {:.2f}",
				ds.lastSunGpuMs, ds.lastSunCascadeGpuMs, ds.lastLocalGpuMs, ds.activeWorldLights,
				ds.lastCacheGpuMs, ds.lastGiGpuMs, ds.lastRestirGiGpuMs, ds.lastReflGpuMs));
		}
	}
}  // namespace cs::features
