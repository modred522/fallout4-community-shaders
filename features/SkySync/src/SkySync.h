#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "SkySyncSettings.h"
#include "World/Climate.h"

#include "RE/N/NVGodrays.h"
#include "RE/N/NiPoint3.h"
#include "RE/S/Sky.h"
#include "RE/T/TESObjectCELL.h"
#include "RE/T/TESWorldSpace.h"

#include <DirectXMath.h>
#include <array>

#include <atomic>
#include <cfloat>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

namespace RE
{
	class Setting;
	class TESRegion;
}

namespace cs::features
{
	// Syncs sun and moon lights, shadows and godrays with the sky bodies.
	class SkySync : public Feature
	{
	public:
		using Settings = sky_sync::Settings;

		static SkySync* GetSingleton();

		std::string_view GetName() const override { return "SkySync"; }
		std::string_view GetDisplayName() const override { return "Sun & Moon Sync"; }
		std::string_view GetHostFeature() const override { return "Atmosphere"; }
		std::string GetCategory() const override { return FeatureCategories::kLighting; }
		std::string GetFeatureSummary() const override
		{
			return "Synchronizes godrays and shadows with the actual sun and moon positions in the sky.";
		}

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void OnDataLoaded() override;
		void DrawSettings() override;
		bool HasDebugUI() const override { return true; }
		void DrawDebug() override;

		// Game-thread hooks. After Sky::Update: steers lights, consumes transitions.
		void OnSkyUpdated(RE::Sky* a_sky);
		// After Sky::UpdateColors: rebuilds night colors, then dims sunlight.
		void OnSkyUpdateColors(RE::Sky* a_sky);
		// After Sky::GetGodraysSettings: scales or rebuilds the godrays.
		void OnGodraySettings(RE::Sky* a_sky, RE::NVGodrays::MediumSettings& a_medium, RE::NVGodrays::PostprocessSettings& a_postprocess);

		// Another feature's scale on the game's godray intensity (Sky & Atmosphere lowers it while its froxel volume draws
		// the light shafts); applied in the godray hook. Any thread.
		void RequestGodrayScale(float a_scale) noexcept { _godrayScale.store(a_scale, std::memory_order_relaxed); }
		// False without the godray hook (Sky Sync not loaded): a requested scale has no effect.
		[[nodiscard]] bool AppliesGodrayScale() const noexcept { return _godrayHook.load(std::memory_order_acquire); }

		// Another feature's sun light given outright (Sky & Atmosphere's ground sun, weather framework W3.4), applied to the
		// sun's share of the directional light at the next color update; not the moon's light under the horizon, nor the
		// lightning's. Any thread.
		struct SunlightAdjust
		{
			// Linear, as the deferred sun pass takes it (pow 2.2 times the light's dimmer and the HDR sunlight scale). The
			// horizon dim does not apply (the light's own transmittance dims it); the shadow fader's caster change and fade do.
			bool absolute = false;
			RE::NiColor light{ 0.0f, 0.0f, 0.0f };
			// The share of the light given outright, as linear light; the rest stays the game's (weather framework W3.7:
			// a weather that keeps its authored sky, keep_layers, keeps the light its author gave the ground under it).
			float share = 1.0f;
			// Optional additive linear thunderstorm lightning flash (used by Phase 3 interior skylight sync so flashes
			// illuminate broken-roof halls even when exterior moon billboards are culled indoors).
			RE::NiColor lightning{ 0.0f, 0.0f, 0.0f };
		};
		void SetSunlightAdjust(const SunlightAdjust& a_adjust);
		// By night, the moonlight given outright (Sky & Atmosphere's ground moon, weather framework W3.5), as the
		// sun's (the moonlight's fade and horizon dim do not apply). Any thread.
		void SetMoonlightAdjust(const SunlightAdjust& a_adjust);
		// Exterior-to-Interior daylight XEMI emittance sync (Phase 3): linear window/sky radiance anchored to clear noon
		// = 1.0 luminance, written to classified daylight TESRegion::emittanceColor and interior emittanceLightRefMap
		// NiLight::diff on the game thread (Layer 4); clearing active restores vanilla region emittance cleanly. Any thread.
		struct InteriorEmittanceAdjust
		{
			bool active = false;
			RE::NiColor dayColor{ 0.0f, 0.0f, 0.0f };        // linear sun + sky + cloud-deck + keep-layers daylight
			RE::NiColor nightColor{ 0.0f, 0.0f, 0.0f };      // linear physical moonlight + nocturnal skyglow
			RE::NiColor lightningColor{ 0.0f, 0.0f, 0.0f };  // linear thunderstorm plasma flash
		};
		void SetInteriorEmittanceAdjust(const InteriorEmittanceAdjust& a_adjust);
		// Immediately applies (or restores) daylight XEMI emittance before deferred rendering (immune to late engine overwrites).
		void ApplyInteriorEmittanceNow();
		// Sky-local sun direction at any hour for a given climate timing (same trajectory as Update; read-only).
		[[nodiscard]] RE::NiPoint3 GetSunDirectionForClimate(const engine::climate::Timing& a_timing, float a_hour) const;
		// Whether a moon lights the ground (the sun below the horizon on the path the sky draws), as of the last color
		// update. Any thread.
		[[nodiscard]] bool LightsFromMoon() const noexcept { return _lightsFromMoon.load(std::memory_order_relaxed); }
		// Another feature's directional ambient given outright (Sky & Atmosphere's ground ambient, weather framework
		// W3.5): linear, the game's ambient colour a surface facing each axis gets (+x, -x, +y, -y, +z, -z), written over
		// the weather's at the next color update. Any thread.
		struct AmbientAdjust
		{
			bool absolute = false;
			std::array<RE::NiColor, 6> axes{};
			// The share of the ambient given outright, as linear light; the rest stays the weather's (as the sun's).
			float share = 1.0f;
		};
		void SetAmbientAdjust(const AmbientAdjust& a_adjust);
		// The sun's height (its direction's z) at the middle of the climate's day on the path the sky draws (the vanilla arc
		// or the alternate one): the day's highest sun. Depends only on the climate and the settings.
		[[nodiscard]] float GetNoonSunHeight(const engine::climate::Timing& a_timing) const;

		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(telemetry::Sink& a_sink) const override;

	private:
		SkySync() = default;

		std::atomic<float> _godrayScale{ 1.0f };
		std::atomic_bool _godrayHook{ false };
		std::mutex _adjustMutex;
		SunlightAdjust _sunlightAdjust;             // SetSunlightAdjust; read by the color update
		SunlightAdjust _moonlightAdjust;            // SetMoonlightAdjust; read by the color update
		std::atomic_bool _lightsFromMoon{ false };  // LightsFromMoon; written by the sun's update
		AmbientAdjust _ambientAdjust;               // SetAmbientAdjust; read by the color update
		InteriorEmittanceAdjust _interiorEmittanceAdjust;
		std::mutex _emittanceMutex;
		std::unordered_map<RE::TESRegion*, RE::NiColor> _savedRegionEmittance;
		RE::TESObjectCELL* _loggedEmittanceCell = nullptr;
		void ApplyInteriorEmittance(bool a_fromColorUpdate);
		void RestoreInteriorEmittance();

		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }

		enum class Caster : std::uint8_t
		{
			kSun,
			kMasser,
			kSecunda,
			kZenith  // no moon up: pseudo skylight, no direct light or godrays
		};

		// Caster-independent inputs the fader reads from its owner.
		struct FadeContext
		{
			bool sunBelowHorizon = false;
			bool directionalFlashActive = false;
			float minShadowElevation = 0.0f;
		};

		struct ShadowFader
		{
			RE::NiPoint3 currentDir = { 0.0f, 0.0f, 1.0f };
			RE::NiPoint3 startDir = { 0.0f, 0.0f, 1.0f };
			RE::NiPoint3 dimDir = { 0.0f, 0.0f, 1.0f };  // drives the horizon dim
			Caster target = Caster::kSun;
			Caster source = Caster::kSun;  // target before the current transition
			float fadeTimer = 0.0f;
			float immediateTransitionRemaining = 0.0f;
			bool transitioning = false;
			float intensityFactor = 1.0f;  // scales light and godrays mid-change
			float startIntensityFactor = 1.0f;
			float casterFade = 1.0f;  // fades light and godrays towards the zenith
			float startCasterFade = 1.0f;

			// Fraction of the current transition completed, 0 to 1.
			float Progress(float a_fadeDuration) const { return a_fadeDuration > 0.0f ? fadeTimer / a_fadeDuration : 1.0f; }

			void Update(const RE::Sky& a_sky, const FadeContext& a_context, RE::NiPoint3 a_dirs[], float a_intensities[], float a_fadeDuration, float a_fadeAdvance, bool a_immediateTransition);
			static void SetLighting(const RE::Sky& a_sky, const FadeContext& a_context, RE::NiPoint3 a_dir);
			static void SetDirection(RE::NiPoint3& a_dir, float a_headingRadians, float a_elevRadians);
			static void SetElevation(RE::NiPoint3& a_dir, float a_elevRadians);
			static void ClampDirection(RE::NiPoint3& a_dir, float a_minElevationDegrees);
			static float ComputeAlignmentFactor(const RE::NiPoint3& a_current, const RE::NiPoint3& a_target);
			void Reset();
		};

		static constexpr size_t kBodyCount = static_cast<size_t>(Caster::kZenith);  // sun and both moons

		// FO4: sun-arc constants are GMSTs; these are the image defaults.
		static constexpr float kDefaultSunExtremeX = 400.0f;
		static constexpr float kDefaultSunExtremeY = 25.0f;
		static constexpr float kDefaultSunAlphaTransTime = 2.0f;

		settings::LiveSettings<sky_sync::kSchema> _live{ { .finalize = [this](const Settings&) { RefreshWorldspaceDisabled(); }, .swapGuard = &_worldspaceMutex } };
		const Settings& _settings = _live.Get();

		const RE::Setting* _sunExtremeX = nullptr;
		const RE::Setting* _sunExtremeY = nullptr;
		const RE::Setting* _sunAlphaTransTime = nullptr;
		const RE::Setting* _weatherFlashDirectional = nullptr;

		RE::TESObjectCELL* _currentCell = nullptr;
		bool _currentCellInterior = false;
		std::atomic<const RE::TESWorldSpace*> _currentWorldspace{ nullptr };
		std::atomic_bool _worldspaceDisabled{ false };  // read by the game thread; the list is not
		bool _active = false;                           // the last Update steered the light
		static constexpr float kNoSkyRotation = FLT_MAX;
		float _currentSkyRotation = kNoSkyRotation;
		bool _skyRotationApplied = false;  // survives the game-load cache reset until the root is restored
		float _lastGameHour = -1.0f;
		bool _immediateTransitionReady = false;

		DirectX::XMFLOAT4 _colors[kBodyCount] = {};
		float _currentDim = 1.0f;
		float _moonlightFade = 0.0f;
		float _twilightCap = 0.0f;
		bool _directionalFlashActive = false;  // Sky::Update advances the flash timer after applying this frame's colors.
		bool _sunBelowHorizon = false;
		ShadowFader _shadowFader;

		// Game-thread snapshot for telemetry.
		struct TelemetryState
		{
			std::atomic_bool active{ false };
			std::atomic<Caster> caster{ Caster::kSun };
			std::atomic_bool transitioning{ false };
			std::atomic<float> elevationDegrees{ 0.0f };
			std::atomic<float> headingDegrees{ 0.0f };
			std::atomic<float> dim{ 1.0f };
			std::atomic<float> skyRotationDegrees{ 0.0f };
			std::atomic_uint64_t updates{ 0 };
			std::atomic_uint64_t completedTransitions{ 0 };
		};
		TelemetryState _telemetry;

		mutable std::mutex _worldspaceMutex;

		void PreparePendingTransitions();
		bool Update(RE::Sky* a_sky);

		// Whether night colors replace the time-blended ones.
		bool CanRebuildNightColors(const RE::Sky& a_sky) const;
		void ApplyMoonlightColors(RE::Sky& a_sky);

		// Radians of a sky-local direction above the effective horizon.
		float GetHeightAboveHorizon(const RE::NiPoint3& a_dir) const;
		// 0 at the effective horizon, 1 at the fade elevation above it.
		float GetHorizonDim(float a_heightAboveHorizon) const;
		// Fraction of the moonlight fade the hours cover; 1 for zero duration.
		float GetMoonlightFadeProgress(float a_hours) const { return _settings.HorizonFadeHours > 0.0f ? a_hours / _settings.HorizonFadeHours : 1.0f; }
		// Ramps moonlight in while the sun is down, never above the cap.
		void UpdateMoonlightFade(float a_advanceHours, bool a_immediate);
		// Moonlight cap: 0 at handover, rising after sunset, falling to sunrise.
		float GetTwilightCap(const engine::climate::Timing& a_timing, float a_hour, float a_sunHeight) const;
		// Hour the sun crosses an elevation, rising or setting; may leave 0-24.
		float GetSunCrossingHour(const engine::climate::Timing& a_timing, float a_elevation, bool a_rising) const;
		// Below the minimum elevation, holds the direction at the crossing.
		void HoldLowSunDirection(const engine::climate::Timing& a_timing, float a_hour, const RE::NiPoint3& a_sunDir, RE::NiPoint3& a_shadowDir) const;
		// Sky-local sun direction at any hour; the night arc is below the horizon.
		RE::NiPoint3 GetSunDirectionAtHour(const engine::climate::Timing& a_timing, float a_hour) const;
		float GetSunAngle() const;
		void SetSkyRotation(const RE::Sky& a_sky, RE::TESObjectCELL* a_cell);
		void ResetSkyRotation(const RE::Sky* a_sky);
		static void WriteSkyRotation(const RE::Sky& a_sky, float a_rotation);
		// Whether the editor ID is in the disabled list.
		static bool IsListed(const std::vector<std::string>& a_list, std::string_view a_editorID);
		bool IsWorldspaceListed(const RE::TESWorldSpace* a_worldspace) const;
		// Recomputes the cached flag; the Locked form needs _worldspaceMutex held.
		void RefreshWorldspaceDisabledLocked();
		void RefreshWorldspaceDisabled();
		// Hours the active path crosses the horizon, as { sunrise, sunset }.
		std::pair<float, float> GetSunHorizonHours(const engine::climate::Timing& a_timing) const;
		// The flash Sky::UpdateColors adds to the light; 0 mid-transition.
		float GetDirectionalFlash(const RE::Sky& a_sky) const;
		// Scale on the directional light and godrays from the caster swap, the zenith fade and, when dimmed, the horizon dim.
		float GetLightFactor(bool a_dimmed) const { return _shadowFader.intensityFactor * _shadowFader.casterFade * (a_dimmed ? _currentDim : 1.0f); }

		void ProcessSun(const RE::Sky& a_sky, const RE::NiPoint3& a_sunDir, float a_sunHeight, RE::NiPoint3 a_dirs[]);
		// Fades the disc and glare in from the effective horizon.
		void FadeSunAtHorizon(const RE::Sky& a_sky, float a_sunHeight) const;
		void ProcessMoon(const RE::Sky& a_sky, Caster a_type, RE::NiPoint3 a_dirs[], float a_intensities[]);

		// Sky-local disc distance; the alternate path is nearer at the horizon.
		float GetSunDistance(const RE::Sky& a_sky) const;
		float GetSunExtremeX() const;
		float GetSunExtremeY() const;
		// Sun::Update's arc, with the night half below the horizon, not mirrored.
		RE::NiPoint3 CalculateVanillaSunDirection(float a_hour, float a_sunrise, float a_sunset) const;
		// Angle on the alternate circle: 0 at sunrise, pi at sunset, 2 pi at the next sunrise.
		static float GetAlternateSunPhase(float a_hour, float a_sunrise, float a_sunset);
		// Unit direction on the alternate arc, tilted by the sun angle.
		static RE::NiPoint3 CalculateAlternateSunDirection(float a_hour, float a_sunrise, float a_sunset, float a_sunAngle);

		void PublishTelemetry(bool a_completedTransition);

		std::optional<bool> _savedForceDisableGodrays;
	};
}
