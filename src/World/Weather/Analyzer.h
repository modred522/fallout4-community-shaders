#pragma once

#include "World/Weather/Catalog.h"
#include "World/Weather/Classify.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>

// The inferrer (plan W2 step 3, recalibrated in W2.5 step 4): a weather's template from its record alone, for the weathers
// no pack lists (other weather mods), in place of the flags' fallback. Each game sets its own scale (the base game's clear
// sky reaches half fog by 37000 units and draws 3.2 alpha of 2D clouds; NAC's reaches it by 70000 and draws none), so the
// record is read against the clear-sky reference of the same load order, never against fixed values from one of them.
// Calibrated in SkinTests/weather_checks/infer_v2.py, which mirrors these rules, against the templates the packs give:
// 22 of the base game's 26 listed weathers and 57 of NAC's 61 agree. The base game's four: CommonwealthMisty and
// CommonwealthFoggy are fogs denser than 2500 units, which hide the sky whatever template they take; the two Nuka-World
// clears draw as few 2D clouds as the clearest skies and read clear where the pack says fair. NAC's four are judgment
// calls the record cannot tell: NAC_DarkOvercast has NAC_LowSkyOvercast's colors (dark_overcast and overcast),
// NAC_CloudyMist is a hazy blue sky the review made very_cloudy, NAC_Fog a fog weather the review made overcast, and
// NAC_RadPolluted a rainy record without precipitation. Pure: the core reads the record into Record.
namespace cs::weather
{
	// What the inferrer reads from a WTHR record, at the record's day time.
	struct Record
	{
		std::uint8_t flags = 0;  // DATA flags
		bool precipitation = false;
		// FNAM: the day's fog near, far and power.
		float fogNear = 0.0f, fogFar = 0.0f, fogPower = 1.0f;
		// NAM0 day colors, packed: the sky's upper, lower and horizon colors, the near fog, the sunlight.
		std::uint32_t skyUpper = 0, skyLower = 0, horizon = 0, fogNearColor = 0, sunlight = 0;
		// The day alphas of the enabled 2D cloud layers (textured, NAM1 bit clear), summed.
		float cloudAlpha = 0.0f;
	};

	struct Inference
	{
		std::string templateName;
		std::string reason;
	};

	// The inferrer's clear-sky reference when no pack names one: the base game's CommonwealthClearestSkies as the load order
	// defines it (kBaseClearSkyKey), else this, its record as Fallout4.esm ships it.
	inline constexpr std::string_view kBaseClearSkyKey = "0x1D670E~Fallout4.esm";
	inline constexpr Record kBaseClearSky{ flags::kPleasant, false, 3000.0f, 250000.0f, 0.35f, 0x5D3D23, 0x9D795C, 0xA29182, 0xB1814E, 0xDBDBDB, 3.2f };

	namespace analyzer
	{
		inline constexpr std::uint8_t kAurora = 0x10;  // FO4's radstorms
		inline constexpr std::uint8_t kAuroraSun = 0x20;
		inline constexpr std::uint8_t kRainOcclusion = 0x40;  // particles under cover: rain, snow, ash
		// A fog that reaches half within this distance (world units: 36 m) hides the sky in any game.
		inline constexpr float kDenseFog = 2500.0f;
		// Visibility (classify::Visibility) below which a weather's fog hides its clouds: 14000 units on NAC, as the fixed
		// distance before, and 7400 on the base game.
		inline constexpr float kFogVisibility = 0.2f;

		[[nodiscard]] inline float PackedLuminance(std::uint32_t a_rgba)
		{
			return (0.2126f * (a_rgba & 0xFF) + 0.7152f * ((a_rgba >> 8) & 0xFF) + 0.0722f * ((a_rgba >> 16) & 0xFF)) / 255.0f;
		}

		[[nodiscard]] inline float PackedSaturation(std::uint32_t a_rgba)
		{
			return classify::Saturation((a_rgba & 0xFF) / 255.0f, ((a_rgba >> 8) & 0xFF) / 255.0f, ((a_rgba >> 16) & 0xFF) / 255.0f);
		}

		[[nodiscard]] inline float FogHalf(const Record& a_record)
		{
			return classify::FogHalfDistance(a_record.fogNear, a_record.fogFar, a_record.fogPower);
		}
	}

	// The template a record describes, with the reason, read against the clear-sky reference's record (the packs'
	// reference, else CommonwealthClearestSkies, see kBaseClearSky). The sunlight is its color's luminance against the
	// reference's: the imagespaces' HDR sunlight scales are an exposure choice that differs by climate and author (the
	// base game's clear 4.5, Far Harbor's 1.6, NAC's 1.8), so as light the same base-game record reads twice as sunny
	// under NAC's reference.
	[[nodiscard]] inline Inference Infer(const Record& a_record, const Record& a_reference)
	{
		using namespace analyzer;
		const auto flagsSet = [&](std::uint8_t a_flags) { return (a_record.flags & a_flags) != 0; };
		const float ratio = PackedLuminance(a_record.sunlight) / (std::max)(PackedLuminance(a_reference.sunlight), 1e-3f);
		const float fog = FogHalf(a_record);
		const float visibility = classify::Visibility(fog, FogHalf(a_reference));
		const bool foggy = visibility < kFogVisibility;
		// The sky's own colors and the near fog; not the sunlight (a storm's dim warm sun) or the far fog (Nuka-World's
		// clear desert haze). A colored horizon counts under fog, where it is the fog's color; over a clear sky it is a glow
		// the physical sky draws its own way (CommonwealthSanctuaryClear).
		const float tint = (std::max)({ classify::Tint(a_record.skyUpper), classify::Tint(a_record.skyLower), classify::Tint(a_record.fogNearColor), foggy ? classify::Tint(a_record.horizon) : 0.0f });
		// Skies the clear-sky model would repaint keep their own layers: tinted, radiation storms, ash, dust, dense fog.
		if (tint >= 0.5f)
			return { "keep_layers", std::format("a day sky or fog color tinted away from blue ({:.2f})", tint) };
		if (flagsSet(flags::kRainy) && a_record.precipitation)
			return { "rain", "rainy, with precipitation" };
		if (flagsSet(flags::kSnow) && a_record.precipitation)
			return { "snow", "snowy, with precipitation" };
		if (flagsSet(kAurora | kAuroraSun) && ratio < 0.95f)
			return { "keep_layers", std::format("radstorm flags, the sun dimmed (sunlight {:.2f} of the clear sky's)", ratio) };
		if (flagsSet(kRainOcclusion) && !flagsSet(flags::kRainy))
			return { "keep_layers", "particles that are not rain or snow (ash, fallout)" };
		if (flagsSet(flags::kSnow))
			return { "keep_layers", "the snow flag without precipitation (haze, dust)" };
		if (fog < kDenseFog && !a_record.precipitation && !flagsSet(flags::kPleasant))
			return { "keep_layers", std::format("fog that hides the sky (half within {:.0f} units)", fog) };
		if (flagsSet(flags::kRainy))
			return { "rain", "rainy" };
		if (foggy) {
			if (ratio < 0.35f)
				return { "dark_overcast", std::format("fog (visibility {:.2f} of the clear sky's) under a dark sun ({:.2f})", visibility, ratio) };
			return { "fair", std::format("fog (visibility {:.2f} of the clear sky's): it hides the clouds", visibility) };
		}
		const float saturation = PackedSaturation(a_record.skyUpper);
		if (saturation >= 0.45f) {
			// Blue sky between the clouds, unless the sun says otherwise.
			if (ratio >= 0.95f) {
				const float clouds = a_record.cloudAlpha - a_reference.cloudAlpha;
				if (clouds < 1.0f)
					return { "clear", std::format("a blue sky, full sun, no more 2D clouds than the clear sky ({:+.1f} alpha)", clouds) };
				if (clouds < 6.0f)
					return { "fair", std::format("a blue sky, full sun, some 2D clouds ({:+.1f} alpha)", clouds) };
				return { "cloudy", std::format("a blue sky, full sun, many 2D clouds ({:+.1f} alpha)", clouds) };
			}
			if (ratio >= 0.82f)
				return { "cloudy", std::format("a blue sky, the sun dimmed a little ({:.2f})", ratio) };
			if (ratio >= 0.5f)
				return { "very_cloudy", std::format("a blue sky, the sun dimmed ({:.2f})", ratio) };
			// The light outweighs the painted color (the base game's CommonwealthOvercast draws its deck as 2D layers over a
			// blue sky).
			return { "overcast", std::format("the sun below half the clear sky's ({:.2f}) under a sky painted blue", ratio) };
		}
		// A grey sky.
		const float sky = PackedLuminance(a_record.skyUpper);
		if (sky < 0.32f)
			return { "dark_overcast", std::format("a dark grey sky (luminance {:.2f}, saturation {:.2f})", sky, saturation) };
		if (ratio >= 0.7f)
			return { "bright_overcast", std::format("a grey sky, a bright sun ({:.2f})", ratio) };
		if (ratio >= 0.5f)
			return { "very_cloudy", std::format("a grey sky, the sun at half ({:.2f})", ratio) };
		return { "overcast", std::format("a grey sky, a dim sun ({:.2f})", ratio) };
	}

	// What a record says about the air (W3.1, the description's record level): its fog's half distances by day and by night
	// (classify::FogHalfDistance on FNAM), its wind (DATA: the speed 0-255, the direction 0-255 for a full turn), and its fog
	// as the description's air (W3.3): the curve's extinction (per km) and near veil (FogFit.h), where it starts (its near
	// distance, world units), its greatest opacity and the height range's top (world units: its base plus its range).
	struct Air
	{
		float fogDay = 0.0f;
		float fogNight = 0.0f;
		std::uint8_t windSpeed = 0;
		std::uint8_t windDirection = 0;
		float extinctionDay = 0.0f;
		float extinctionNight = 0.0f;
		float mistDay = 0.0f;
		float mistNight = 0.0f;
		float maxOpacityDay = 1.0f;
		float maxOpacityNight = 1.0f;
		float mistStartDay = 0.0f;
		float mistStartNight = 0.0f;
		float topDay = 0.0f;
		float topNight = 0.0f;
		float reachDay = 0.0f;
		float reachNight = 0.0f;
	};

	// The air as the description's physical parameters (Description.h).
	struct AirParameters
	{
		float visibility = 1.0f;
		float visibilityNight = 1.0f;
		float windSpeed = 0.0f;      // m/s at 10 m
		float windDirection = 0.0f;  // degrees the wind blows to, clockwise from north
		float mist = 0.0f;           // the near veil's optical depth (W3.3)
		float mistNight = 0.0f;
		float maxOpacity = 1.0f;  // the haze's greatest opacity (W3.3)
		float maxOpacityNight = 1.0f;
		float mistStart = 0.0f;  // m (W3.3)
		float mistStartNight = 0.0f;
		float hazeTop = 0.0f;  // km, world height (W3.3)
		float hazeTopNight = 0.0f;
		float reach = 0.0f;  // km (W3.3)
		float reachNight = 0.0f;
	};

	// The visibility is the fog's half distance over the clear-sky reference's at the same time of day (classify::Visibility):
	// the extinction goes as one over the visibility (Koschmieder), so the haze is the reference's over it. Each game sets its
	// own scale (the base game's clear sky reaches half by 37000 units, NAC's by 70000: 3 and 5.6 km of visibility, where a
	// real clear day sees 20 to 50), so only the ratio carries over. Within 0.125 to 1.33: from 8 times the clear sky's haze to
	// three quarters of it, the range before W3.1; 1 without a reference.
	// a_fromExtinction (W3.3; the record level always reads it so since W3's switch-over): the clear sky's fog extinction over the weather's instead, so
	// the visibility is the air's alone: a low power's immediate veil (rain, fog) puts the half distance inside the veil
	// (NAC's fog weather: 20 m, eight times the clear sky's haze) while the air beyond it is 1.5 times the clear sky's.
	// Within 0.05 (the description's floor) to 1.33.
	// The record's wind speed moved the clouds at 4 to 20 m/s: that is the wind at their 1.5 km base, 2.05 times the 10 m
	// wind on Description.h's power law (WindAt).
	inline AirParameters ReadAirParameters(const Air& a_weather, const Air* a_reference, bool a_fromExtinction = false)
	{
		AirParameters air;
		const auto ratio = [](float a_half, float a_clear) {
			return a_half > 0.0f && a_clear > 0.0f ? std::clamp(a_half / a_clear, 0.125f, 4.0f / 3.0f) : 1.0f;
		};
		const auto extinctionRatio = [](float a_extinction, float a_clear) {
			return a_extinction > 0.0f && a_clear > 0.0f ? std::clamp(a_clear / a_extinction, 0.05f, 4.0f / 3.0f) : 1.0f;
		};
		if (a_reference && a_fromExtinction) {
			air.visibility = extinctionRatio(a_weather.extinctionDay, a_reference->extinctionDay);
			air.visibilityNight = extinctionRatio(a_weather.extinctionNight, a_reference->extinctionNight);
		} else if (a_reference) {
			air.visibility = ratio(a_weather.fogDay, a_reference->fogDay);
			air.visibilityNight = ratio(a_weather.fogNight, a_reference->fogNight);
		}
		constexpr float kCloudBase = 1.5f;  // km
		const float cloudWind = 4.0f + 16.0f * (static_cast<float>(a_weather.windSpeed) / 255.0f);
		air.windSpeed = cloudWind / std::pow(kCloudBase / 0.01f, 1.0f / 7.0f);
		air.windDirection = static_cast<float>(a_weather.windDirection) / 256.0f * 360.0f;
		air.mist = a_weather.mistDay;
		air.mistNight = a_weather.mistNight;
		air.maxOpacity = a_weather.maxOpacityDay;
		air.maxOpacityNight = a_weather.maxOpacityNight;
		// Bethesda's 70 units per metre.
		air.mistStart = a_weather.mistStartDay / 70.0f;
		air.mistStartNight = a_weather.mistStartNight / 70.0f;
		air.hazeTop = a_weather.topDay / 70000.0f;
		air.hazeTopNight = a_weather.topNight / 70000.0f;
		air.reach = a_weather.reachDay / 70000.0f;
		air.reachNight = a_weather.reachNight / 70000.0f;
		return air;
	}
}
