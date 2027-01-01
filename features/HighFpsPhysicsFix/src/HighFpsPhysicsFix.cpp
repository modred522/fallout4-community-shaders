#include "HighFpsPhysicsFix.h"

#include "Log.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "Render/FrameState.h"
#include "Render/HookRegistry.h"
#include "Render/Scene/FrontEndSceneCuller.h"
#include "Telemetry/Telemetry.h"

#include "F4SE/API.h"
#include "RE/B/BSGraphics.h"
#include "RE/B/BSTimer.h"
#include "RE/IDs_VTABLE.h"
#include "RE/S/Setting.h"
#include "REX/FModule.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <intrin.h>
#include <mutex>

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.highfpsphysics");

		// Verified byte-exact across OG 1.10.163, NG 1.10.984, and AE 1.11.240 (f4_decomp + PE disassembly).
		constexpr REL::VariantID kIdBsTimerUpdate{ 462873, 2267969 };
		constexpr REL::VariantID kIdBhkWorldSetDeltaTime{ 12890, 2277709 };
		constexpr REL::VariantID kIdBhkWorldSetGlobalWindActivated{ 639013, 2277758 };
		constexpr REL::VariantID kIdFirstPersonUpdateSittingRotation{ 533372, 2248271 };
		constexpr REL::VariantID kIdWorkshopRotateItem{ 1144472, 2195211 };

		// Contiguous Havok timing globals (+0x00..+0x20 verified identical across OG, NG, and AE).
		constexpr REL::VariantID kIdBhkAdaptiveUpdate{ 286044, 2704754 };
		constexpr REL::VariantID kIdBhkFrameDelta{ 1187008, 2704757 };
		constexpr REL::VariantID kIdBhkStepDelta{ 505537, 2704758 };
		constexpr REL::VariantID kIdBhkBaseStep{ 1406151, 2704759 };
		constexpr REL::VariantID kIdBhkRemainder{ 725279, 2704760 };
		constexpr REL::VariantID kIdBhkClothRemainder{ 262850, 2704763 };
		constexpr REL::VariantID kIdBhkSteps{ 1163732, 2704764 };
		// Global Havok cloth wind action array & count (verified byte-exact across OG 1.10.163, NG 1.10.984, and AE 1.11.240).
		constexpr REL::VariantID kIdBhkGlobalWindCount{ 771727, 2704747 };
		constexpr REL::VariantID kIdBhkGlobalWindArray{ 827774, 2704776 };

		struct BhkWorldTimeState
		{
			bool* adaptiveUpdate = nullptr;   // +0x00
			float* frameDelta = nullptr;      // +0x04
			float* stepDelta = nullptr;       // +0x08
			float* baseStep = nullptr;        // +0x0C
			float* remainder = nullptr;       // +0x10
			float* prevRemainder = nullptr;   // +0x14
			float* totalTime = nullptr;       // +0x18
			float* clothRemainder = nullptr;  // +0x1C
			std::uint32_t* steps = nullptr;   // +0x20

			[[nodiscard]] bool Valid() const noexcept
			{
				return adaptiveUpdate && frameDelta && stepDelta && baseStep &&
				       remainder && prevRemainder && totalTime && clothRemainder && steps;
			}
		};

		struct BhkGlobalWindState
		{
			std::uint32_t* count = nullptr;
			void*** actions = nullptr;

			[[nodiscard]] bool Valid() const noexcept { return count && actions; }
		};

		BhkWorldTimeState g_havokTime{};
		BhkGlobalWindState g_havokWind{};
		float g_lastHavokTimeMult = 1.0f;

		bool ResolveHavokTimeGlobals() noexcept
		{
			const auto adaptiveAddr = REL::Relocation<std::uintptr_t>{ kIdBhkAdaptiveUpdate }.address();
			const auto frameAddr = REL::Relocation<std::uintptr_t>{ kIdBhkFrameDelta }.address();
			const auto stepAddr = REL::Relocation<std::uintptr_t>{ kIdBhkStepDelta }.address();
			const auto baseAddr = REL::Relocation<std::uintptr_t>{ kIdBhkBaseStep }.address();
			const auto remAddr = REL::Relocation<std::uintptr_t>{ kIdBhkRemainder }.address();
			const auto clothRemAddr = REL::Relocation<std::uintptr_t>{ kIdBhkClothRemainder }.address();
			const auto stepsAddr = REL::Relocation<std::uintptr_t>{ kIdBhkSteps }.address();

			if (!adaptiveAddr ||
				frameAddr != adaptiveAddr + 0x04 ||
				stepAddr != adaptiveAddr + 0x08 ||
				baseAddr != adaptiveAddr + 0x0C ||
				remAddr != adaptiveAddr + 0x10 ||
				clothRemAddr != adaptiveAddr + 0x1C ||
				stepsAddr != adaptiveAddr + 0x20) {
				L->warn(
					"Havok timing global layout mismatch (adaptive={:#x}, frame={:+#x}, step={:+#x}, base={:+#x}, rem={:+#x}, clothRem={:+#x}, steps={:+#x}); dynamic Havok step disabled",
					adaptiveAddr,
					static_cast<std::ptrdiff_t>(frameAddr - adaptiveAddr),
					static_cast<std::ptrdiff_t>(stepAddr - adaptiveAddr),
					static_cast<std::ptrdiff_t>(baseAddr - adaptiveAddr),
					static_cast<std::ptrdiff_t>(remAddr - adaptiveAddr),
					static_cast<std::ptrdiff_t>(clothRemAddr - adaptiveAddr),
					static_cast<std::ptrdiff_t>(stepsAddr - adaptiveAddr));
				g_havokTime = {};
				return false;
			}

			g_havokTime.adaptiveUpdate = reinterpret_cast<bool*>(adaptiveAddr);
			g_havokTime.frameDelta = reinterpret_cast<float*>(frameAddr);
			g_havokTime.stepDelta = reinterpret_cast<float*>(stepAddr);
			g_havokTime.baseStep = reinterpret_cast<float*>(baseAddr);
			g_havokTime.remainder = reinterpret_cast<float*>(remAddr);
			g_havokTime.prevRemainder = reinterpret_cast<float*>(adaptiveAddr + 0x14);
			g_havokTime.totalTime = reinterpret_cast<float*>(adaptiveAddr + 0x18);
			g_havokTime.clothRemainder = reinterpret_cast<float*>(clothRemAddr);
			g_havokTime.steps = reinterpret_cast<std::uint32_t*>(stepsAddr);
			return true;
		}

		bool ResolveHavokWindGlobals() noexcept
		{
			const auto countAddr = REL::Relocation<std::uintptr_t>{ kIdBhkGlobalWindCount }.address();
			const auto arrayAddr = REL::Relocation<std::uintptr_t>{ kIdBhkGlobalWindArray }.address();
			if (!countAddr || !arrayAddr) {
				g_havokWind = {};
				return false;
			}
			g_havokWind.count = reinterpret_cast<std::uint32_t*>(countAddr);
			g_havokWind.actions = reinterpret_cast<void***>(arrayAddr);
			return true;
		}

		// High-resolution QPC state shared by BSTimer::Update and the optional frame limiter.
		std::int64_t g_qpcFreq = 0;

		[[nodiscard]] std::int64_t QpcFrequency() noexcept
		{
			if (g_qpcFreq == 0) {
				LARGE_INTEGER f{};
				if (::QueryPerformanceFrequency(&f) && f.QuadPart > 0) {
					g_qpcFreq = f.QuadPart;
				} else {
					g_qpcFreq = 10'000'000;
				}
			}
			return g_qpcFreq;
		}

		[[nodiscard]] std::int64_t QpcNow() noexcept
		{
			LARGE_INTEGER now{};
			::QueryPerformanceCounter(&now);
			return now.QuadPart;
		}

		// Per-BSTimer QPC tracking (FO4 creates 2 BSTimers: main game timer + UI/system timer).
		struct TimerSlot
		{
			RE::BSTimer* timer = nullptr;
			std::int64_t lastQpc = 0;
		};

		std::mutex g_timerSlotsMutex;
		std::array<TimerSlot, 8> g_timerSlots{};

		void ClearTimerSlot(RE::BSTimer* a_timer) noexcept
		{
			std::scoped_lock lock(g_timerSlotsMutex);
			for (auto& slot : g_timerSlots) {
				if (slot.timer == a_timer) {
					slot.lastQpc = 0;
					return;
				}
			}
		}

		void ClearAllTimerSlots() noexcept
		{
			std::scoped_lock lock(g_timerSlotsMutex);
			for (auto& slot : g_timerSlots) {
				slot.lastQpc = 0;
			}
		}

		// Returns previous QPC timestamp (0 on first sample) and stores a_now.
		[[nodiscard]] std::int64_t ExchangeTimerQpc(RE::BSTimer* a_timer, std::int64_t a_now) noexcept
		{
			std::scoped_lock lock(g_timerSlotsMutex);
			for (auto& slot : g_timerSlots) {
				if (slot.timer == a_timer) {
					const auto prev = slot.lastQpc;
					slot.lastQpc = a_now;
					return prev;
				}
			}
			for (auto& slot : g_timerSlots) {
				if (!slot.timer) {
					slot.timer = a_timer;
					slot.lastQpc = a_now;
					return 0;
				}
			}
			return 0;
		}

		// Cached INI Setting pointers captured once after DataLoaded (zero hardcoded global addresses).
		struct CachedIniSettings
		{
			RE::Setting* sittingRotX = nullptr;
			RE::Setting* sittingRotY = nullptr;
			RE::Setting* workshopItemRotSpeed = nullptr;
			RE::Setting* papyrusBudget = nullptr;
			RE::Setting* papyrusExtraBudget = nullptr;
			float origPapyrusBudget = 1.2f;
			float origPapyrusExtraBudget = 1.2f;
			bool captured = false;
			bool papyrusDirty = false;
		};

		CachedIniSettings g_ini{};

		// Telemetry atomics (written on main/present thread, read by DevBench telemetry).
		struct TelemetryState
		{
			std::atomic<float> lastRealDtMs{ 0.0f };
			std::atomic<float> lastPhysicsStepMs{ 0.0f };
			std::atomic<std::uint32_t> lastPhysicsSteps{ 0 };
			std::atomic<std::uint32_t> lastAppliedPresentInterval{ 1 };
			std::atomic<bool> lastLoadingFastMode{ false };
			std::atomic<std::uint64_t> timerUpdates{ 0 };
			std::atomic<std::uint64_t> havokUpdates{ 0 };
			std::atomic<std::uint64_t> presentUnlocks{ 0 };
			std::atomic<std::uint64_t> loadingFastPresents{ 0 };
			std::atomic<std::uint64_t> rotationFixes{ 0 };
			std::atomic<std::uint64_t> clothWindResets{ 0 };
		};

		TelemetryState g_telemetry{};

		// Optional QPC hybrid sleep+spin frame limiter (only used when InGameFpsLimit > 0).
		struct FrameLimiterState
		{
			std::int64_t lastFrameQpc = 0;
			HANDLE highResTimer = nullptr;
			bool timerAttempted = false;

			void Reset() noexcept { lastFrameQpc = 0; }

			void Pace(std::int32_t a_fpsLimit) noexcept
			{
				if (a_fpsLimit <= 0) {
					lastFrameQpc = 0;
					return;
				}
				const auto freq = QpcFrequency();
				const auto targetTicks = static_cast<std::int64_t>(static_cast<double>(freq) / static_cast<double>(a_fpsLimit));
				const auto now = QpcNow();
				if (lastFrameQpc == 0 || now - lastFrameQpc > targetTicks * 4) {
					lastFrameQpc = now;
					return;
				}
				const auto deadline = lastFrameQpc + targetTicks;
				if (now < deadline) {
					if (!timerAttempted) {
						timerAttempted = true;
						// Available on Windows 10 1803+; avoids global timeBeginPeriod(1) side effects.
						highResTimer = ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
					}
					const auto spinMarginTicks = freq / 650;  // ~1.5 ms spin tail for sub-0.05 ms accuracy
					while (true) {
						const auto cur = QpcNow();
						const auto remaining = deadline - cur;
						if (remaining <= 0) {
							break;
						}
						if (remaining > spinMarginTicks) {
							if (highResTimer) {
								const auto waitTicks = remaining - spinMarginTicks;
								const auto wait100ns = std::max<std::int64_t>(1000, (waitTicks * 10'000'000LL) / freq);
								LARGE_INTEGER due{};
								due.QuadPart = -wait100ns;
								if (::SetWaitableTimer(highResTimer, &due, 0, nullptr, nullptr, FALSE)) {
									::WaitForSingleObject(highResTimer, 4);
									continue;
								}
							}
							::Sleep(1);
						} else {
							_mm_pause();
						}
					}
				}
				lastFrameQpc = QpcNow();
			}
		};

		FrameLimiterState g_limiter{};

		void UpdateDynamicPapyrusBudget(float a_realDt, bool a_enable) noexcept
		{
			if (!g_ini.captured) {
				return;
			}
			if (!a_enable) {
				if (g_ini.papyrusDirty) {
					if (g_ini.papyrusBudget)
						g_ini.papyrusBudget->SetFloat(g_ini.origPapyrusBudget);
					if (g_ini.papyrusExtraBudget)
						g_ini.papyrusExtraBudget->SetFloat(g_ini.origPapyrusExtraBudget);
					g_ini.papyrusDirty = false;
				}
				return;
			}
			const float scale = high_fps_physics::ComputePapyrusBudgetScale(a_realDt);
			if (g_ini.papyrusBudget) {
				g_ini.papyrusBudget->SetFloat(std::clamp(g_ini.origPapyrusBudget * scale, 0.25f, 4.0f));
			}
			if (g_ini.papyrusExtraBudget) {
				g_ini.papyrusExtraBudget->SetFloat(std::clamp(g_ini.origPapyrusExtraBudget * scale, 0.25f, 4.0f));
			}
			g_ini.papyrusDirty = true;
		}

		// 1. BSTimer::Update detour — eliminates 8 ms (125 FPS) floor clamp & integer-ms quantization.
		struct BSTimer_Update
		{
			static void thunk(RE::BSTimer* a_this, std::uint32_t a_timeMs)
			{
				auto* feat = HighFpsPhysicsFix::GetSingleton();
				const bool isMainTimer = a_this && a_this == RE::BSTimer::GetSingleton();

				if (!a_this || !feat->IsRuntimeActive() || !feat->GetSettings().UntieSpeedFromFPS) {
					if (a_this) {
						ClearTimerSlot(a_this);
					}
					if (isMainTimer) {
						UpdateDynamicPapyrusBudget(1.0f / 60.0f, false);
						feat->ApplyPowerThrottlingPolicy(feat->IsRuntimeActive() && feat->GetSettings().DisablePowerThrottling);
					}
					func(a_this, a_timeMs);
					return;
				}

				const auto runtime = REX::FModule::GetRuntimeIndex();
				auto& rt = a_this->GetRuntimeData(runtime);
				if (rt.disableCounter != 0 || a_this->clamp != 0.0f) {
					ClearTimerSlot(a_this);
					func(a_this, a_timeMs);
					return;
				}

				const std::int64_t now = QpcNow();
				const std::int64_t prev = ExchangeTimerQpc(a_this, now);
				if (prev == 0 || now <= prev) {
					func(a_this, a_timeMs);
					return;
				}

				const double rawDt = static_cast<double>(now - prev) / static_cast<double>(QpcFrequency());
				// Allow 6 FPS..10,000 FPS (0.1 ms..166 ms) with zero 8 ms floor clamp.
				const float dt = static_cast<float>(std::clamp(rawDt, 0.0001, 0.166));
				const float mult = RE::BSTimer::QGlobalTimeMultiplier();

				const std::uint64_t currentTime = static_cast<std::uint64_t>(a_timeMs) - rt.firstTime;
				if (runtime == REX::FModule::Runtime::kAE) {
					a_this->realDeltaMs = static_cast<std::uint64_t>(a_timeMs) - a_this->lastRawTime;
					a_this->lastTime = currentTime;
					a_this->lastRawTime = static_cast<std::uint64_t>(a_timeMs);
				} else {
					*reinterpret_cast<std::uint64_t*>(reinterpret_cast<std::byte*>(a_this) + 0x18) = currentTime;
				}

				a_this->realTimeDelta = dt;
				a_this->delta = dt * mult;

				if (isMainTimer) {
					g_telemetry.lastRealDtMs.store(dt * 1000.0f, std::memory_order_relaxed);
					g_telemetry.timerUpdates.fetch_add(1, std::memory_order_relaxed);
					UpdateDynamicPapyrusBudget(dt, feat->GetSettings().DynamicPapyrusBudget);
					feat->ApplyPowerThrottlingPolicy(feat->GetSettings().DisablePowerThrottling);
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// 2. bhkWorld::SetDeltaTime detour — eliminates [1/60, 1/30] Havok step floor (fixes >60 FPS judder, cloth/wind & stuck transitions).
		struct BhkWorld_SetDeltaTime
		{
			static void thunk(float a_deltaTime, bool a_quickSimulate, bool a_simulateEveryFrame)
			{
				auto* feat = HighFpsPhysicsFix::GetSingleton();
				if (!feat->IsRuntimeActive() || !feat->GetSettings().DynamicPhysicsStep || !g_havokTime.Valid() ||
					!std::isfinite(a_deltaTime) || a_deltaTime <= 0.0f) {
					func(a_deltaTime, a_quickSimulate, a_simulateEveryFrame);
					return;
				}

				const auto& settings = feat->GetSettings();
				const float prevRemainder = *g_havokTime.remainder;
				const float mult = RE::BSTimer::QGlobalTimeMultiplier();
				const auto step = high_fps_physics::ComputeDynamicHavokStep(
					a_deltaTime,
					prevRemainder,
					mult,
					settings.MinPhysicsFps,
					settings.MaxPhysicsFps);

				*g_havokTime.adaptiveUpdate = false;
				*g_havokTime.frameDelta = a_deltaTime;
				*g_havokTime.stepDelta = step.stepDelta;
				*g_havokTime.baseStep = step.baseStep;
				*g_havokTime.remainder = 0.0f;
				*g_havokTime.prevRemainder = prevRemainder;
				*g_havokTime.totalTime = step.totalTime;
				// Clamp Havok clothRemainder (+0x1C) below the new stepDelta (and zero on VATS/Jet time-mult jumps)
				// so BSTransformSet::notifyEndAccess never extrapolates cloth bones by 3.8x-35x after hitch/VATS frames.
				float clothRem = *g_havokTime.clothRemainder;
				if (!std::isfinite(clothRem) || std::abs(mult - g_lastHavokTimeMult) > 1e-3f) {
					clothRem = 0.0f;
				}
				g_lastHavokTimeMult = mult;
				*g_havokTime.clothRemainder = std::clamp(clothRem, 0.0f, step.stepDelta * 0.95f);
				*g_havokTime.steps = step.steps;

				g_telemetry.lastPhysicsStepMs.store(step.stepDelta * 1000.0f, std::memory_order_relaxed);
				g_telemetry.lastPhysicsSteps.store(step.steps, std::memory_order_relaxed);
				g_telemetry.havokUpdates.fetch_add(1, std::memory_order_relaxed);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// 2b. bhkWorld::SetGlobalWindActivated detour — fixes vanilla FO4 indoor cloth-wind leak.
		// Vanilla's SetGlobalWindActivated(false) short-circuits on `if (value == self->bGlobalWindActivated) return;`
		// even after BSClothExtraData::CreateInstance unconditionally flips global wind action `enabled (+0x58) = 1`
		// for newly loaded interior NPCs (re-applying frozen outdoor storm velocities indoors). Disarming any
		// stray enabled global wind action on every interior BuildClothJobs call stops indoor coat/hair whipping.
		struct BhkWorld_SetGlobalWindActivated
		{
			static void thunk(void* a_self, std::uint8_t a_activated)
			{
				func(a_self, a_activated);
				auto* feat = HighFpsPhysicsFix::GetSingleton();
				if (a_activated != 0u || !feat->IsRuntimeActive() || !g_havokWind.Valid()) {
					return;
				}
				const std::uint32_t count = std::min(*g_havokWind.count, 64u);
				void* const* actions = *g_havokWind.actions;
				if (!actions || count == 0u) {
					return;
				}
				std::uint64_t cleared = 0u;
				for (std::uint32_t i = 0u; i < count; ++i) {
					if (auto* entry = static_cast<std::uint8_t*>(actions[i])) {
						if (entry[0x58] != 0u) {
							entry[0x58] = 0u;
							++cleared;
						}
					}
				}
				if (cleared > 0u) {
					g_telemetry.clothWindResets.fetch_add(cleared, std::memory_order_relaxed);
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// 3. BSGraphics::Renderer::End detour — zero-second-SwapChain-hook VSync unlock & Fast Loading Screens.
		struct Renderer_End
		{
			static void thunk(RE::BSGraphics::Renderer* a_this)
			{
				auto* feat = HighFpsPhysicsFix::GetSingleton();
				auto* rendererData = RE::BSGraphics::GetRendererData();
				if (!feat->IsRuntimeActive() || !rendererData) {
					g_limiter.Reset();
					const engine::ScopedEngineCpuPhase presentTimer{ engine::EngineCpuPhase::kPresent };
					func(a_this);
					return;
				}

				const auto& settings = feat->GetSettings();
				const bool inLoading = cs::render::IsAnyMenuOpen({ cs::render::TrackedMenu::kLoading });
				const bool unlockForLoading = inLoading && settings.FastLoadingScreens;
				const bool unlockForGameplay = !inLoading && settings.UnlockVSync;

				const std::uint32_t savedInterval = rendererData->presentInterval;
				const std::uint32_t effectiveInterval = (unlockForLoading || unlockForGameplay) ? 0u : savedInterval;
				rendererData->presentInterval = effectiveInterval;

				g_telemetry.lastAppliedPresentInterval.store(effectiveInterval, std::memory_order_relaxed);
				g_telemetry.lastLoadingFastMode.store(unlockForLoading, std::memory_order_relaxed);
				if (unlockForLoading) {
					g_telemetry.loadingFastPresents.fetch_add(1, std::memory_order_relaxed);
				} else if (unlockForGameplay) {
					g_telemetry.presentUnlocks.fetch_add(1, std::memory_order_relaxed);
				}

				{
					const engine::ScopedEngineCpuPhase presentTimer{ engine::EngineCpuPhase::kPresent };
					func(a_this);
				}
				rendererData->presentInterval = savedInterval;

				// Pace gameplay presents on the render/present thread; never throttle LoadingMenu.
				// When DynamicPhysicsStep is disabled, cap unlocked gameplay FPS at 60 so vanilla's fixed 1/60 s
				// InitializeClothJobs floor cannot over-step cloth/wind at 2x-4x speed.
				std::int32_t effectiveFpsLimit = settings.InGameFpsLimit;
				if (!inLoading && !settings.DynamicPhysicsStep && settings.UnlockVSync) {
					effectiveFpsLimit = effectiveFpsLimit > 0 ? std::min(effectiveFpsLimit, 60) : 60;
				}
				if (!inLoading && effectiveFpsLimit > 0) {
					g_limiter.Pace(effectiveFpsLimit);
				} else {
					g_limiter.Reset();
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// 4a. LockpickingMenu::OnMouseMoveEvent (VTABLE[1] slot 6): vanilla multiplies raw mouse pixels by realTimeDelta.
		struct LockpickingMenu_OnMouseMove
		{
			static void thunk(void* a_inputView, void* a_mouseEvent)
			{
				auto* feat = HighFpsPhysicsFix::GetSingleton();
				auto* timer = RE::BSTimer::GetSingleton();
				if (!feat->IsRuntimeActive() || !feat->GetSettings().FixRotationSpeed || !timer) {
					func(a_inputView, a_mouseEvent);
					return;
				}
				const float savedDt = timer->realTimeDelta;
				timer->realTimeDelta = 1.0f / 60.0f;
				func(a_inputView, a_mouseEvent);
				timer->realTimeDelta = savedDt;
				g_telemetry.rotationFixes.fetch_add(1, std::memory_order_relaxed);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// 4b. Inventory3DManager::HandleEvent(MouseMoveEvent*) (VTABLE[0] slot 6): vanilla multiplies raw mouse pixels by realTimeDelta.
		struct Inventory3DManager_OnMouseMove
		{
			static void thunk(void* a_self, void* a_mouseEvent)
			{
				auto* feat = HighFpsPhysicsFix::GetSingleton();
				auto* timer = RE::BSTimer::GetSingleton();
				if (!feat->IsRuntimeActive() || !feat->GetSettings().FixRotationSpeed || !timer) {
					func(a_self, a_mouseEvent);
					return;
				}
				const float savedDt = timer->realTimeDelta;
				timer->realTimeDelta = 1.0f / 60.0f;
				func(a_self, a_mouseEvent);
				timer->realTimeDelta = savedDt;
				g_telemetry.rotationFixes.fetch_add(1, std::memory_order_relaxed);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// 4c. FirstPersonState::UpdateSittingRotation: vanilla adds (speed * lookInputVec) without * realTimeDelta.
		struct FirstPersonState_UpdateSittingRotation
		{
			static void thunk(void* a_self)
			{
				auto* feat = HighFpsPhysicsFix::GetSingleton();
				auto* timer = RE::BSTimer::GetSingleton();
				if (!feat->IsRuntimeActive() || !feat->GetSettings().FixRotationSpeed || !timer ||
					(!g_ini.sittingRotX && !g_ini.sittingRotY)) {
					func(a_self);
					return;
				}
				const float scale = high_fps_physics::ComputeSixtyFpsRotationScale(timer->realTimeDelta);
				const float savedX = g_ini.sittingRotX ? g_ini.sittingRotX->GetFloat() : 0.0f;
				const float savedY = g_ini.sittingRotY ? g_ini.sittingRotY->GetFloat() : 0.0f;
				if (g_ini.sittingRotX)
					g_ini.sittingRotX->SetFloat(savedX * scale);
				if (g_ini.sittingRotY)
					g_ini.sittingRotY->SetFloat(savedY * scale);
				func(a_self);
				if (g_ini.sittingRotX)
					g_ini.sittingRotX->SetFloat(savedX);
				if (g_ini.sittingRotY)
					g_ini.sittingRotY->SetFloat(savedY);
				g_telemetry.rotationFixes.fetch_add(1, std::memory_order_relaxed);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// 4d. Workshop::RotateItem: vanilla applies fItemRotationSpeed:Workshop per frame without * realTimeDelta.
		struct Workshop_RotateItem
		{
			static void thunk(bool a_positive, float a_amount, bool a_stepped)
			{
				auto* feat = HighFpsPhysicsFix::GetSingleton();
				auto* timer = RE::BSTimer::GetSingleton();
				if (!feat->IsRuntimeActive() || !feat->GetSettings().FixRotationSpeed || !timer ||
					!g_ini.workshopItemRotSpeed) {
					func(a_positive, a_amount, a_stepped);
					return;
				}
				const float scale = high_fps_physics::ComputeSixtyFpsRotationScale(timer->realTimeDelta);
				const float savedSpeed = g_ini.workshopItemRotSpeed->GetFloat();
				g_ini.workshopItemRotSpeed->SetFloat(savedSpeed * scale);
				func(a_positive, a_amount, a_stepped);
				g_ini.workshopItemRotSpeed->SetFloat(savedSpeed);
				g_telemetry.rotationFixes.fetch_add(1, std::memory_order_relaxed);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		[[nodiscard]] bool DetectExternalHighFpsPhysicsFix() noexcept
		{
			return ::GetModuleHandleW(L"HighFPSPhysicsFix.dll") != nullptr ||
			       F4SE::GetPluginInfo("HighFPSPhysicsFix") != nullptr ||
			       F4SE::GetPluginInfo("High FPS Physics Fix") != nullptr;
		}
	}

	HighFpsPhysicsFix* HighFpsPhysicsFix::GetSingleton()
	{
		static HighFpsPhysicsFix instance;
		return &instance;
	}

	bool HighFpsPhysicsFix::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	void HighFpsPhysicsFix::Load()
	{
		if (DetectExternalHighFpsPhysicsFix()) {
			_externalConflict.store(true, std::memory_order_release);
			L->warn("External HighFPSPhysicsFix.dll detected; yielding built-in High FPS Physics Fix to avoid double-hooking.");
			return;
		}

		// Ensure MenuOpenCloseEvent tracking is armed so LoadingMenu state is always current.
		(void)render::RegisterMenuEvents();

		_timerHooked = engine::EnsureDetourInstalled<BSTimer_Update>(
			_timerHooked, kIdBsTimerUpdate, "BSTimer::Update");

		if (ResolveHavokTimeGlobals()) {
			_havokStepHooked = engine::EnsureDetourInstalled<BhkWorld_SetDeltaTime>(
				_havokStepHooked, kIdBhkWorldSetDeltaTime, "bhkWorld::SetDeltaTime");
		}
		if (ResolveHavokWindGlobals()) {
			_clothWindHooked = engine::EnsureDetourInstalled<BhkWorld_SetGlobalWindActivated>(
				_clothWindHooked, kIdBhkWorldSetGlobalWindActivated, "bhkWorld::SetGlobalWindActivated");
		}

		_rendererEndHooked = engine::EnsureDetourInstalled<Renderer_End>(
			_rendererEndHooked, RE::ID::BSGraphics::Renderer::End, "BSGraphics::Renderer::End");

		try {
			stl::write_vfunc<6, LockpickingMenu_OnMouseMove>(RE::VTABLE::LockpickingMenu[1]);
			_lockpickHooked = true;
		} catch (const std::exception& e) {
			L->warn("LockpickingMenu mouse-fix vfunc install failed: {}", e.what());
		}

		try {
			stl::write_vfunc<6, Inventory3DManager_OnMouseMove>(RE::VTABLE::Inventory3DManager[0]);
			_inventory3DHooked = true;
		} catch (const std::exception& e) {
			L->warn("Inventory3DManager mouse-fix vfunc install failed: {}", e.what());
		}

		_sittingHooked = engine::EnsureDetourInstalled<FirstPersonState_UpdateSittingRotation>(
			_sittingHooked, kIdFirstPersonUpdateSittingRotation, "FirstPersonState::UpdateSittingRotation");
		_workshopHooked = engine::EnsureDetourInstalled<Workshop_RotateItem>(
			_workshopHooked, kIdWorkshopRotateItem, "Workshop::RotateItem");

		L->info(
			"High FPS Physics Fix loaded (timer={}, havok={}, clothWind={}, present={}, lockpick={}, inv3d={}, sitting={}, workshop={})",
			_timerHooked, _havokStepHooked, _clothWindHooked, _rendererEndHooked,
			_lockpickHooked, _inventory3DHooked, _sittingHooked, _workshopHooked);
	}

	void HighFpsPhysicsFix::OnDataLoaded()
	{
		if (DetectExternalHighFpsPhysicsFix()) {
			_externalConflict.store(true, std::memory_order_release);
		}
		(void)render::RegisterMenuEvents();
		CaptureEngineSettings();
	}

	void HighFpsPhysicsFix::CaptureEngineSettings() noexcept
	{
		if (g_ini.captured) {
			return;
		}
		g_ini.sittingRotX = RE::GetINISetting("fFirstPersonSittingRotationSpeedX:Camera");
		g_ini.sittingRotY = RE::GetINISetting("fFirstPersonSittingRotationSpeedY:Camera");
		g_ini.workshopItemRotSpeed = RE::GetINISetting("fItemRotationSpeed:Workshop");
		g_ini.papyrusBudget = RE::GetINISetting("fUpdateBudgetMS:Papyrus");
		g_ini.papyrusExtraBudget = RE::GetINISetting("fExtraTaskletBudgetMS:Papyrus");
		if (g_ini.papyrusBudget) {
			g_ini.origPapyrusBudget = g_ini.papyrusBudget->GetFloat();
		}
		if (g_ini.papyrusExtraBudget) {
			g_ini.origPapyrusExtraBudget = g_ini.papyrusExtraBudget->GetFloat();
		}
		g_ini.captured = true;
		L->info(
			"Captured INI settings (sittingX={}, sittingY={}, workshopRot={}, papyrus={:.2f}/{:.2f} ms)",
			g_ini.sittingRotX != nullptr,
			g_ini.sittingRotY != nullptr,
			g_ini.workshopItemRotSpeed != nullptr,
			g_ini.origPapyrusBudget,
			g_ini.origPapyrusExtraBudget);
	}

	void HighFpsPhysicsFix::ApplyPowerThrottlingPolicy(bool a_disableThrottling) noexcept
	{
		if (_powerThrottlingDisabled.load(std::memory_order_relaxed) == a_disableThrottling) {
			return;
		}
		PROCESS_POWER_THROTTLING_STATE state{};
		state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
		if (a_disableThrottling) {
			// Explicitly opt Fallout4.exe out of Windows 11 EcoQoS / hybrid E-core power throttling
			// (prevents 1.5-2.0x single-thread CPU slowdown on Intel 12th/13th/14th-gen borderless/unfocused windows).
			state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
			state.StateMask = 0;
		} else {
			// Return power-throttling control back to the OS default scheduler.
			state.ControlMask = 0;
			state.StateMask = 0;
		}
		if (::SetProcessInformation(::GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state))) {
			THREAD_POWER_THROTTLING_STATE threadState{};
			threadState.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
			threadState.ControlMask = a_disableThrottling ? THREAD_POWER_THROTTLING_EXECUTION_SPEED : 0u;
			threadState.StateMask = 0u;
			(void)::SetThreadInformation(::GetCurrentThread(), ThreadPowerThrottling, &threadState, sizeof(threadState));
			_powerThrottlingDisabled.store(a_disableThrottling, std::memory_order_release);
			L->info("Win11 EcoQoS power throttling policy updated (disabled={})", a_disableThrottling);
		}
	}

	void HighFpsPhysicsFix::RestoreEngineSettings() noexcept
	{
		ClearAllTimerSlots();
		g_limiter.Reset();
		UpdateDynamicPapyrusBudget(1.0f / 60.0f, false);
		ApplyPowerThrottlingPolicy(false);
		if (g_havokTime.Valid()) {
			*g_havokTime.baseStep = std::clamp(*g_havokTime.baseStep, 1.0f / 60.0f, 1.0f / 30.0f);
			*g_havokTime.clothRemainder = 0.0f;
		}
	}

	void HighFpsPhysicsFix::OnEnabledChanged(bool a_enabled) noexcept
	{
		if (!a_enabled) {
			RestoreEngineSettings();
		} else {
			ClearAllTimerSlots();
			g_limiter.Reset();
			CaptureEngineSettings();
			ApplyPowerThrottlingPolicy(IsRuntimeActive() && _settings.DisablePowerThrottling);
		}
	}

	void HighFpsPhysicsFix::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		constexpr auto clamped = ui::SliderFlags::kAlwaysClamp;

		if (const ui::Section section{ "high-fps-physics-timing", "Timing & Havok Physics" }; section) {
			field(&Settings::UntieSpeedFromFPS);
			field(&Settings::DynamicPhysicsStep);
			if (_live.Draft().DynamicPhysicsStep) {
				field(&Settings::MaxPhysicsFps, { .format = "%d Hz", .flags = clamped });
				field(&Settings::MinPhysicsFps, { .format = "%d Hz", .flags = clamped });
			}
			field(&Settings::DynamicPapyrusBudget);
		}

		if (const ui::Section section{ "high-fps-physics-present", "Framerate Unlock & Fast Loading" }; section) {
			field(&Settings::UnlockVSync);
			field(&Settings::FlipModelBorderless);
			field(&Settings::FastLoadingScreens);
			field(&Settings::InGameFpsLimit, { .format = "%d FPS", .flags = clamped });
		}

		if (const ui::Section section{ "high-fps-physics-fixes", "High-FPS Engine Bug Fixes" }; section) {
			field(&Settings::FixRotationSpeed);
			field(&Settings::DisablePowerThrottling);
		}
	}

	void HighFpsPhysicsFix::CollectTelemetry(telemetry::Sink& a_sink) const
	{
		const float dtMs = g_telemetry.lastRealDtMs.load(std::memory_order_relaxed);
		const float fps = dtMs > 0.01f ? (1000.0f / dtMs) : 0.0f;
		a_sink
			.Field("runtime_active", IsRuntimeActive())
			.Field("external_conflict", _externalConflict.load(std::memory_order_relaxed))
			.Field("timer_hooked", _timerHooked)
			.Field("havok_step_hooked", _havokStepHooked)
			.Field("cloth_wind_hooked", _clothWindHooked)
			.Field("renderer_end_hooked", _rendererEndHooked)
			.Field("lockpick_hooked", _lockpickHooked)
			.Field("inventory3d_hooked", _inventory3DHooked)
			.Field("sitting_hooked", _sittingHooked)
			.Field("workshop_hooked", _workshopHooked)
			.Field("effective_fps", static_cast<double>(fps))
			.Field("raw_dt_ms", static_cast<double>(dtMs))
			.Field("physics_step_ms", static_cast<double>(g_telemetry.lastPhysicsStepMs.load(std::memory_order_relaxed)))
			.Field("physics_steps_per_frame", g_telemetry.lastPhysicsSteps.load(std::memory_order_relaxed))
			.Field("applied_present_interval", g_telemetry.lastAppliedPresentInterval.load(std::memory_order_relaxed))
			.Field("loading_fast_mode", g_telemetry.lastLoadingFastMode.load(std::memory_order_relaxed))
			.Field("timer_updates", g_telemetry.timerUpdates.load(std::memory_order_relaxed))
			.Field("havok_updates", g_telemetry.havokUpdates.load(std::memory_order_relaxed))
			.Field("present_unlocks", g_telemetry.presentUnlocks.load(std::memory_order_relaxed))
			.Field("loading_fast_presents", g_telemetry.loadingFastPresents.load(std::memory_order_relaxed))
			.Field("rotation_fixes", g_telemetry.rotationFixes.load(std::memory_order_relaxed))
			.Field("cloth_wind_resets", g_telemetry.clothWindResets.load(std::memory_order_relaxed))
			.Field("power_throttling_disabled", _powerThrottlingDisabled.load(std::memory_order_relaxed));
	}

	namespace
	{
		struct AutoRegister
		{
			AutoRegister()
			{
				cs::FeatureManager::Get().Register(HighFpsPhysicsFix::GetSingleton());
			}
		};
		static AutoRegister autoRegister;
	}
}
