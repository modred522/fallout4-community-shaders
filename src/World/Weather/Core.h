#pragma once

#include "World/Weather/Analyzer.h"
#include "World/Weather/Block.h"
#include "World/Weather/Catalog.h"
#include "World/Weather/DayPhase.h"
#include "World/Weather/Description.h"
#include "World/Weather/Simulation.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace RE
{
	class Sky;
	class TESClimate;
	class TESRegion;
	class TESWeather;
}

// The weather core (plan 四.2, W1): the one place that reads the engine's weather, classifies a weather and resolves it
// through the data packs. Renderers read its results.
namespace cs::weather
{
	// What one weather record is, read once per record and catalog generation.
	struct Traits
	{
		std::string key;          // engine::WeatherKey; empty for runtime-created weathers
		std::string description;  // "EditorID (key)"
		std::uint8_t flags = 0;   // DATA flags (pleasant 0x1, cloudy 0x2, rainy 0x4, snow 0x8)
		float covered = 0.0f;     // classify::Covered
		float tinted = 0.0f;      // classify::Tinted
		// The inferrer's reading of the record (Analyzer.h); the template for a weather no pack lists, shown beside the
		// packs' for the others.
		Inference inference;
		Resolved resolved;  // template chain and the weather's own pack entry
		std::size_t generation = 0;
	};
	using TraitsPtr = std::shared_ptr<const Traits>;

	// This frame's daylight against a clear sky (plan W2 step 2): the engine's time of day for the weather colors, its
	// sunlight, and the clear-sky reference's sunlight at the same time.
	struct Daylight
	{
		DayPhase phase;
		// The luminance of the engine's sunlight color as Sky::UpdateColors blended it (lightning included, before Sky Sync
		// dims it at night); 0 when the colors were not read.
		float sunlight = 0.0f;
		// The clear-sky reference: the packs' [reference] clear, else the climate's clearest weather.
		const RE::TESWeather* clear = nullptr;
		bool clearFromPacks = false;
		// The reference's sunlight luminance at the same time of day; 0 without a phase or a reference.
		float clearSunlight = 0.0f;
		// The colors themselves, as the engine keeps them (gamma: the directional light is their power 2.2): this frame's
		// blend before Sky Sync dims it under the horizon, and the reference's at the same times.
		RE::NiColor sunlightColor{};
		RE::NiColor clearSunlightColor{};
		// The day time's sunlight as the deferred sun pass takes it, from the records (the fixed sun calibration, W2.5 step 2):
		// its color's luminance as light (pow 2.2) times the day imagespace's HDR sunlight scale (1 without one), so the hour, a
		// load or what came before do not matter. This weather's, a transition's last weather weighted out by the engine's
		// progress, and the clear-sky reference's; 0 when unknown.
		float daySunlight = 0.0f;
		float clearDaySunlight = 0.0f;
		// The clear-sky reference's night time sunlight, the same way (the night imagespace's scale): the moon's calibration.
		float clearNightSunlight = 0.0f;

		// The luminance of a sky color as light: pow(color, 2.2), as the deferred sun pass takes the directional light.
		[[nodiscard]] static float LinearLuminance(const RE::NiColor& a_color) noexcept
		{
			const auto linear = [](float a_value) { return std::pow((std::max)(a_value, 0.0f), 2.2f); };
			return 0.2126f * linear(a_color.r) + 0.7152f * linear(a_color.g) + 0.0722f * linear(a_color.b);
		}

		// This weather's sunlight over the clear sky's by day, as light, from the records (0 when either is unknown): the
		// fixed calibration's grey factor, a stand-in for its clouds until the cloud decks (W3).
		[[nodiscard]] float DayRatio() const noexcept { return clearDaySunlight > 0.0f ? daySunlight / clearDaySunlight : 0.0f; }
	};

	// This frame's weather.
	struct Moment
	{
		// As the engine holds it; Sky Sync's color blends follow it.
		const RE::TESWeather* current = nullptr;
		const RE::TESWeather* last = nullptr;
		float pct = 1.0f;
		// The weather the transition comes from, held to its end (TransitionTracker); ReadEngine gives the engine's.
		const RE::TESWeather* previous = nullptr;
		float hour = 0.0f;
		// The climate's sunrise and sunset windows, in hours.
		bool climate = false;
		float sunriseBegin = 0.0f, sunriseEnd = 0.0f, sunsetBegin = 0.0f, sunsetEnd = 0.0f;
		bool fullSky = false;
		// An interior cell, a world without a sky, or a sky not in full mode (engine::IsInterior): the weather's layers do
		// not apply there.
		bool interior = true;
		float flash = 0.0f;
		std::uint64_t flashTime = 0;
		float windTurbulence = 0.0f;
		float windDirRangeDeg = 0.0f;
		float rainIntensity = 0.0f;
		float engineWetness = 0.0f;
		// The saturation of the upper sky color the engine interpolated (classify::Saturation).
		float skySaturation = 0.0f;
		// Current() fills it from the engine's color update; ReadEngine leaves it empty.
		Daylight daylight;
	};

	// The engine's state alone, with nothing held across frames (engine-coupled code such as Sky Sync's color blends).
	Moment ReadEngine(const RE::Sky& a_sky);
	// The engine's state with the previous weather held to the transition's end; updated once per graphics frame, so
	// every reader in a frame sees the same weather. An empty moment while the sky is unavailable.
	Moment Current();

	// Null for a null weather.
	TraitsPtr TraitsOf(const RE::TESWeather* a_weather);
	// The loaded weather a key ("0x<id>~<plugin>", any case) names; null when no loaded plugin defines it.
	RE::TESWeather* FindWeather(std::string_view a_key);
	// A review stop as the Weather page and the remote tool show it: the weather at once and held, time paused, the hour.
	void ShowForReview(RE::TESWeather* a_weather, float a_hour);

	// Reads the engine's weather color blends (the Sky::SetColor calls of Sky::UpdateColors) for Moment::daylight; at plugin
	// load. Without it the daylight stays empty.
	void InstallSkyColorCapture();
	// The engine's latest blend of one color type (a Sky::skyColor index), as the capture saw it; for the remote tool.
	std::optional<ColorBlendCall> LastColorBlend(std::size_t a_type);
	// The clear-sky reference for a climate (see Daylight::clear); null when the climate has no weather to pick.
	const RE::TESWeather* ClearReference(const RE::TESClimate* a_climate, bool* a_fromPacks = nullptr);
	// The luminance of a weather's packed sunlight color at its day time (TESWeather::colorData).
	float DaySunlight(const RE::TESWeather& a_weather);
	// The air of a climate's clear-sky reference (ClearReference), the world haze's calibration (weather framework W3.3):
	// its fog curve's extinction by day and by night (per km, FogFit.h), against which the description's visibility is read
	// (Analyzer.h ReadAirParameters). Zero without a reference.
	struct ClearAir
	{
		float day = 0.0f;
		float night = 0.0f;
	};
	ClearAir ClearAirOf(const RE::TESClimate* a_climate);
	// What the inferrer reads from a weather record.
	Record ReadRecord(const RE::TESWeather& a_weather);

	// Reads Data/F4SE/Plugins/CommonwealthShaders/Weather/*.toml (Templates.toml first, then by name) and logs what it
	// skipped; at game data load and on request.
	void LoadPacks();
	std::shared_ptr<const Catalog> GetCatalog();
	// All warnings from the last LoadPacks(): catalog parse/pack warnings, unknown/miscased block names, and every
	// attached block's field/type/range warnings.
	[[nodiscard]] std::vector<std::string> PackWarnings();
	// Registers a weather block's validator so LoadPacks() validates block names and eagerly parses every pack level.
	void RegisterPackValidator(std::string_view a_blockName, std::function<std::vector<std::string>(const Catalog&)> a_validator);
	// A weather key or "@template" resolved through the packs, with the catalog's generation; nullopt for a weather key
	// no loaded plugin defines.
	std::optional<std::pair<Resolved, std::size_t>> ResolveIdentity(std::string_view a_identity);

	// A block's values for this frame's weather and transition. Indoors the weather does not apply: the feature's own
	// values (the data packs and your overrides describe the weather outside).
	template <class Schema>
	typename Schema::SettingsType Evaluate(Block<Schema>& a_block, const typename Schema::SettingsType& a_base)
	{
		const auto moment = Current();
		if (moment.interior)
			return a_base;
		const auto current = TraitsOf(moment.current);
		const auto previous = moment.previous ? TraitsOf(moment.previous) : TraitsPtr{};
		const std::size_t generation = current ? current->generation : previous ? previous->generation :
		                                                                          0;
		return a_block.Evaluate(a_base,
			previous ? &previous->resolved : nullptr, previous ? std::string_view(previous->key) : std::string_view{},
			current ? &current->resolved : nullptr, current ? std::string_view(current->key) : std::string_view{},
			moment.pct, generation);
	}

	// Wires a block's editor base values to the core: the feature's base settings, then the packs, and registers its
	// eager pack validator for LoadPacks().
	template <class Schema>
	void Attach(Block<Schema>& a_block, std::function<typename Schema::SettingsType()> a_base)
	{
		a_block.SetContext({ .base = std::move(a_base), .resolve = [](std::string_view a_identity) { return ResolveIdentity(a_identity); } });
		RegisterPackValidator(a_block.Name(), [&a_block](const Catalog& a_catalog) { return a_block.ValidatePacks(a_catalog); });
	}

	// The weather description (plan 四.3, W2; Description.h): the packs' description tables under your edits, which
	// [weather.description] keeps. The core owns it, so it is there whichever features run.
	using DescriptionBlock = Block<std::remove_cv_t<decltype(kDescriptionSchema)>>;
	DescriptionBlock& GetDescriptionBlock();
	// Reads your edits from the settings root and logs what it skipped; at plugin load.
	void ConfigureDescription(const toml::table& a_root);
	// Writes your edits to [weather.description].
	feature_config::WriteResult SaveDescription();
	// This frame's description: the current weather's, blended through the transition from the previous one, evaluated once
	// per graphics frame. Indoors the defaults (the weather's layers do not apply there).
	Description CurrentDescription();
	// A weather's own description: its levels and your edits, without the transition.
	Description DescriptionOf(const Traits& a_traits);

	// Dynamic weather state (W6.1: thunderstorm lightning, boundary-layer wind gusts, rain wetness/puddles), advanced
	// once per graphics frame inside the weather core.
	DynamicState CurrentDynamicState();
	void TriggerTestLightning(float a_azimuthDeg, float a_distanceKm, float a_heightFrac = 0.45f, float a_holdPulse = 0.0f, float a_radiusKm = 0.0f,
		bool a_relativeToCamera = true, lightning::BoltKind a_boltKind = lightning::BoltKind::kCloudToGround, std::uint32_t a_seed = 0);
	void ClearTestLightning();
	void SetWetnessOverride(float a_wetness, float a_puddleWetness, float a_rainRippleRate);
	void ClearWetnessOverride();

	// Exterior-to-Interior weather bridge (Phase 3): caches the last active exterior climate, weather, description and
	// storm traits while outdoors, holds the exterior weather type on interior entry (falling back cleanly to the
	// loaded exterior climate's clear reference if a save loads directly indoors), and tracks live Sky::currentGameHour
	// so daylight XEMI windows and skylight halls follow both real exterior weather and indoor wait/sleep time shifts.
	struct ExteriorBridgeState
	{
		bool valid = false;
		bool fromExterior = false;
		const RE::TESClimate* climate = nullptr;
		const RE::TESWeather* current = nullptr;
		const RE::TESWeather* previous = nullptr;
		float pct = 1.0f;
		float hour = 12.0f;
		float sunriseBegin = 5.0f, sunriseEnd = 7.0f, sunsetBegin = 18.0f, sunsetEnd = 20.0f;
		Daylight daylight{};
		Description description{};
		ClearAir clearAir{};
		// For keep_layers weathers (e.g., radstorms, dust storms), the weather's own linear sunlight & sky/effect colors
		// evaluated at the live game hour strictly inside Layer 1 (WeatherCore).
		float keepLayersShare = 0.0f;
		RE::NiColor keptSunRgb{ 1.0f, 1.0f, 1.0f };
		RE::NiColor keptEffectRgb{ 1.0f, 1.0f, 1.0f };
		float thunderFreq = 0.0f;
		float rainIntensity = 0.0f;
	};
	ExteriorBridgeState ExteriorBridge();
	void SetIndoorLightningSync(bool a_enabled) noexcept;
	// Test-only override (RemoteControl): injects an exterior weather into ExteriorBridge() without requiring a
	// worldspace round-trip; ClearExteriorBridgeOverride() restores normal pre-entry exterior caching.
	void SetExteriorBridgeOverride(const RE::TESWeather* a_weather);
	void ClearExteriorBridgeOverride();

	// Data-driven classification of a TESRegion's XEMI emittance weather (Layer 1): distinguishes daylight window/bounce
	// regions (FXLightRegionSunlight*, FXConcordSky) from inverted night lamps, underground Institute fake sky, and audio
	// regions without hardcoding FormIDs or EditorIDs.
	struct DaylightRegionInfo
	{
		bool isDaylight = false;
		float dayLuma = 0.0f;                    // gamma luminance of kEffectLighting at day (e.g., 0.77..0.90)
		float nightRatio = 0.0f;                 // nightLuma / dayLuma (0.0 for OffAtNightBlack, 0.09 Glass, 0.17..0.34 Bounce/White)
		float dayChroma[3]{ 1.0f, 1.0f, 1.0f };  // luma-normalized authored sRGB chromaticity at day (preserves cool/warm XEMI tint)
	};
	[[nodiscard]] DaylightRegionInfo ClassifyEmittanceRegion(const RE::TESRegion* a_region) noexcept;

	// Meteorological continuity engine runtime toggle & active-region candidate pool (CW-0).
	// Has zero effect unless a loaded weather pack declares a [continuity] section.
	[[nodiscard]] bool IsContinuityEnabled() noexcept;
	void SetContinuityEnabled(bool a_enabled) noexcept;

	struct RegionalWeatherCandidate
	{
		RE::TESWeather* weather = nullptr;
		float chance = 0.0f;
	};
	[[nodiscard]] std::vector<RegionalWeatherCandidate> ActiveRegionWeatherCandidates(const RE::Sky& a_sky);
}
