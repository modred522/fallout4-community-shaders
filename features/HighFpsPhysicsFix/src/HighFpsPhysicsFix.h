#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "HighFpsPhysicsFixSettings.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

namespace cs::features
{
	class HighFpsPhysicsFix : public Feature
	{
	public:
		static HighFpsPhysicsFix* GetSingleton();

		std::string_view GetName() const override { return "HighFpsPhysicsFix"; }
		std::string_view GetDisplayName() const override { return "High FPS Physics Fix"; }
		std::string GetCategory() const override { return FeatureCategories::kDisplay; }
		std::string GetFeatureSummary() const override
		{
			return "Decouples game speed, Havok physics, cloth/wind, rotation speeds and loading-screen FPS from the 60 Hz cap on AE and OG.";
		}

		// Signed off through Phase G4 + G5-4 (AE + OG 1.10.163); auto-yields to standalone HighFPSPhysicsFix.dll.
		bool DefaultEnabled() const override { return true; }
		// Pure CPU engine timing/physics hooks: stay active even if CS shader ownership is toggled off.
		bool FollowsShaderOwnership() const override { return false; }
		bool ParticipatesInPresets() const noexcept override { return false; }

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void OnDataLoaded() override;
		void OnEnabledChanged(bool a_enabled) noexcept override;
		void DrawSettings() override;

		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink& a_sink) const override;

		using Settings = high_fps_physics::Settings;

		[[nodiscard]] bool IsRuntimeActive() const noexcept
		{
			return IsEnabled() && IsHealthy() && !_externalConflict.load(std::memory_order_acquire);
		}
		ExternalOverrideInfo GetExternalOverride() const noexcept override
		{
			if (!_externalConflict.load(std::memory_order_acquire))
				return {};
			return {
				.scope = ExternalOverrideScope::kFull,
				.ownerFeature = {},
				.shortTag = "MOD",
				.badgeEn = "External Mod",
				.badgeZh = "由外部 Mod 接管",
				.reasonEn = "Standalone HighFPSPhysicsFix.dll is installed, so this built-in module yields automatically to avoid double-hooking.",
				.reasonZh = "检测到已安装独立版 HighFPSPhysicsFix.dll，本内置模块已自动避让以防止重复 Hook。",
			};
		}
		[[nodiscard]] const Settings& GetSettings() const noexcept { return _settings; }
		void ApplyPowerThrottlingPolicy(bool a_disableThrottling) noexcept;

	private:
		HighFpsPhysicsFix() = default;

		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }

		void CaptureEngineSettings() noexcept;
		void RestoreEngineSettings() noexcept;

		settings::LiveSettings<high_fps_physics::kSchema> _live;
		const Settings& _settings = _live.Get();

		std::atomic_bool _externalConflict{ false };
		std::atomic_bool _powerThrottlingDisabled{ false };
		bool _timerHooked = false;
		bool _havokStepHooked = false;
		bool _clothWindHooked = false;
		bool _rendererEndHooked = false;
		bool _lockpickHooked = false;
		bool _inventory3DHooked = false;
		bool _sittingHooked = false;
		bool _workshopHooked = false;
	};
}
