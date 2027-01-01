#pragma once

#include "Settings/SettingsSchema.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace cs::features::high_fps_physics
{
	struct Settings
	{
		// Replaces vanilla BSTimer::Update integer-ms [8, 166] ms clamp (125 FPS floor) with QPC floating-point delta.
		bool UntieSpeedFromFPS = true;
		// Dynamically adapts Havok bhkWorld::SetDeltaTime step to frame delta (fixes >60 FPS judder, cloth/wind & stuck transitions).
		bool DynamicPhysicsStep = true;
		// Maximum Havok physics step rate in Hz (default 350 Hz -> min step 1/350 s; prevents solver instability at extreme FPS).
		std::int32_t MaxPhysicsFps = 350;
		// Minimum Havok physics step rate in Hz (default 30 Hz -> max step 1/30 s; preserves low-FPS substepping).
		std::int32_t MinPhysicsFps = 30;
		// Temporarily overrides presentInterval = 0 during LoadingMenu for 2-4x faster cell/asset streaming (zero second SwapChain hook).
		bool FastLoadingScreens = true;
		// Overrides presentInterval = 0 during gameplay to break the 60 Hz / VSync lock (auto-enables tearing on CS flip presenters).
		bool UnlockVSync = true;
		// Optional QPC hybrid frame rate cap during gameplay (0 = uncapped; automatically bypassed during LoadingMenu when FastLoadingScreens is on).
		std::int32_t InGameFpsLimit = 0;
		// Normalizes framerate-dependent mouse/rotation bugs (lockpick mouse, inventory 3D inspect, 1st-person sitting look, workshop object spin).
		bool FixRotationSpeed = true;
		// Scales Papyrus fUpdateBudgetMS / fExtraTaskletBudgetMS proportionally to frame delta so script throughput stays 60-FPS-equivalent.
		bool DynamicPapyrusBudget = true;
		// Phase G5-0: Opts Fallout4.exe out of Windows 11 EcoQoS / hybrid E-core power throttling (prevents 1.5-2x borderless/unfocused CPU downclock).
		bool DisablePowerThrottling = true;
		// Phase G5-4: Upgrades vanilla borderless DXGI_SWAP_EFFECT_SEQUENTIAL to FLIP_DISCARD + ALLOW_TEARING via CS's D3D11FlipPresenter (restart required; auto-yields to standalone Upscaling).
		bool FlipModelBorderless = true;
	};

	struct HavokStepResult
	{
		float baseStep = 1.0f / 60.0f;
		float stepDelta = 1.0f / 60.0f;
		float totalTime = 0.0f;
		std::uint32_t steps = 0;
	};

	[[nodiscard]] inline HavokStepResult ComputeDynamicHavokStep(
		float a_deltaTime,
		float a_prevRemainder,
		float a_globalTimeMult,
		std::int32_t a_minPhysicsFps,
		std::int32_t a_maxPhysicsFps) noexcept
	{
		HavokStepResult out{};
		if (!std::isfinite(a_deltaTime) || a_deltaTime <= 0.0f) {
			return out;
		}
		const float safeRemainder = (std::isfinite(a_prevRemainder) && a_prevRemainder >= 0.0f) ? a_prevRemainder : 0.0f;
		const float mult = (std::isfinite(a_globalTimeMult) && a_globalTimeMult > 1e-4f) ? a_globalTimeMult : 1.0f;

		const std::int32_t clampedMinFps = std::clamp(a_minPhysicsFps, 15, 60);
		const std::int32_t clampedMaxFps = std::clamp(a_maxPhysicsFps, std::max(clampedMinFps, 60), 350);
		const float minBase = 1.0f / static_cast<float>(clampedMaxFps);
		const float maxBase = 1.0f / static_cast<float>(clampedMinFps);

		const float realDt = a_deltaTime / mult;
		const float baseStep = std::clamp(realDt, minBase, maxBase);
		// Preserve exact a_deltaTime when inside [minBase, maxBase] so IEEE-754 rounding never drops 1-step frames to 0.
		float stepDelta = (realDt >= minBase && realDt <= maxBase) ? a_deltaTime : (baseStep * mult);
		if (stepDelta <= 1e-7f) {
			stepDelta = minBase * mult;
		}

		const float totalTime = safeRemainder + a_deltaTime;
		std::uint32_t steps = static_cast<std::uint32_t>(totalTime / stepDelta);
		if (steps == 0u && totalTime >= stepDelta * 0.9995f) {
			steps = 1u;
			stepDelta = totalTime;
		}
		steps = std::min(steps, 6u);

		out.baseStep = baseStep;
		out.stepDelta = stepDelta;
		out.totalTime = totalTime;
		out.steps = steps;
		return out;
	}

	// Scale factor for per-frame rotation constants authored for 60 FPS (at 120 FPS -> 0.5x, at 240 FPS -> 0.25x).
	[[nodiscard]] inline float ComputeSixtyFpsRotationScale(float a_realTimeDelta) noexcept
	{
		if (!std::isfinite(a_realTimeDelta) || a_realTimeDelta <= 0.0f) {
			return 1.0f;
		}
		return std::clamp(a_realTimeDelta * 60.0f, 0.05f, 4.0f);
	}

	// Scale factor for Papyrus per-frame ms budgets authored for 60 FPS so total ms/sec remains stable.
	[[nodiscard]] inline float ComputePapyrusBudgetScale(float a_realTimeDelta) noexcept
	{
		if (!std::isfinite(a_realTimeDelta) || a_realTimeDelta <= 0.0f) {
			return 1.0f;
		}
		return std::clamp(a_realTimeDelta * 60.0f, 0.20f, 2.0f);
	}

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "UntieSpeedFromFPS", "Untie game speed from FPS", &Settings::UntieSpeedFromFPS }
				.Help("Replaces vanilla BSTimer integer-millisecond clamping (8 ms / 125 FPS floor) with sub-millisecond QPC delta time so game speed, dialogue sync and animations stay 1:1 at any frame rate."),
			settings::Field{ "DynamicPhysicsStep", "Dynamic Havok physics step", &Settings::DynamicPhysicsStep }
				.Help("Matches Havok hknp physics step duration to each frame so rigid bodies, character movement, cloth and wind simulate smoothly above 60 FPS without judder or stuck furniture/terminal transitions."),
			settings::Field{ "MaxPhysicsFps", "Max Havok physics rate", &Settings::MaxPhysicsFps, settings::Range{ 60, 350 }, settings::Range{ 60, 350 } }
				.Help("Upper Hz cap for per-frame Havok physics step subdivision (default 350 Hz; keeps solver stability at extreme frame rates)."),
			settings::Field{ "MinPhysicsFps", "Min Havok physics rate", &Settings::MinPhysicsFps, settings::Range{ 15, 60 }, settings::Range{ 15, 60 } }
				.Help("Lower Hz floor before Havok performs multi-substep integration on heavy frames (default 30 Hz, matching vanilla safety)."),
			settings::Field{ "FastLoadingScreens", "Fast loading screens (unlock load FPS)", &Settings::FastLoadingScreens }
				.Help("Temporarily lifts VSync/present interval during LoadingMenu through CS's unified presenter to accelerate cell and asset streaming by 2-4x."),
			settings::Field{ "UnlockVSync", "Unlock gameplay VSync (present interval 0)", &Settings::UnlockVSync }
				.Help("Overrides vanilla iPresentInterval to 0 during gameplay (with automatic tearing on CS flip presenters) to remove the 60 Hz lock; works seamlessly with HDR, Upscaling and Frame Generation."),
			settings::Field{ "InGameFpsLimit", "Gameplay FPS cap (0 = uncapped)", &Settings::InGameFpsLimit, settings::Range{ 0, 360 }, settings::Range{ 0, 360 } }
				.Help("Optional high-precision QPC gameplay frame rate cap (0 disables capping; automatically bypassed during loading screens when Fast loading screens is enabled)."),
			settings::Field{ "FixRotationSpeed", "Fix high-FPS rotation & mouse speeds", &Settings::FixRotationSpeed }
				.Help("Normalizes framerate-dependent mouse/rotation bugs in Lockpicking, Inventory 3D inspect, 1st-person sitting look, and Settlement Workshop rotation."),
			settings::Field{ "DynamicPapyrusBudget", "Dynamic Papyrus script budget", &Settings::DynamicPapyrusBudget }
				.Help("Scales Papyrus fUpdateBudgetMS and fExtraTaskletBudgetMS by frame delta so script throughput per second stays consistent at 120-240+ FPS without frame spikes."),
			settings::Field{ "DisablePowerThrottling", "Disable Win11 EcoQoS power throttling", &Settings::DisablePowerThrottling }
				.Help("Calls SetProcessInformation(ProcessPowerThrottling) to stop Windows 11 from demoting Fallout 4 onto hybrid E-cores or power-throttled clocks in borderless/windowed mode."),
			settings::Field{ "FlipModelBorderless", "Flip-model borderless tearing (restart required)", &Settings::FlipModelBorderless, {}, settings::ApplyTiming::kNextLaunch }
				.Help("Upgrades vanilla borderless DXGI_SWAP_EFFECT_SEQUENTIAL to modern FLIP_DISCARD + ALLOW_TEARING through CS's built-in D3D11 flip presenter for higher FPS and lower latency (auto-yields if standalone Upscaling is installed).") }
	};
}
