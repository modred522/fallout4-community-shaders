#pragma once

#include "World/Weather/Catalog.h"
#include "World/Weather/Classify.h"

#include <algorithm>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>

// The inferrer (plan W2 step 3): a weather's template from its record alone, for the weathers no pack lists (other weather
// mods), in place of the flags' fallback. Calibrated in SkinTests/weather_checks/infer_calibrate.py against the 61 weathers
// the packs list: 57 agree. The four that differ are judgment calls the colors cannot tell: NAC_DarkOvercast has
// NAC_LowSkyOvercast's colors (dark_overcast and overcast), NAC_CloudyMist is a hazy blue sky the review made very_cloudy,
// NAC_Fog a fog weather the review made overcast, and NAC_RadPolluted a rainy record without precipitation.
// Pure: the core reads the record into Record.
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

	// The clear-sky reference's day sunlight luminance when no reference is loaded: NAC_ClearSky's.
	inline constexpr float kNominalClearSunlight = 0.934f;

	namespace analyzer
	{
		inline constexpr std::uint8_t kAurora = 0x10;  // FO4's radstorms
		inline constexpr std::uint8_t kAuroraSun = 0x20;
		inline constexpr std::uint8_t kRainOcclusion = 0x40;  // particles under cover: rain, snow, ash

		[[nodiscard]] inline float PackedLuminance(std::uint32_t a_rgba)
		{
			return (0.2126f * (a_rgba & 0xFF) + 0.7152f * ((a_rgba >> 8) & 0xFF) + 0.0722f * ((a_rgba >> 16) & 0xFF)) / 255.0f;
		}

		[[nodiscard]] inline float PackedSaturation(std::uint32_t a_rgba)
		{
			return classify::Saturation((a_rgba & 0xFF) / 255.0f, ((a_rgba >> 8) & 0xFF) / 255.0f, ((a_rgba >> 16) & 0xFF) / 255.0f);
		}
	}

	// The template a record describes, with the reason. a_clearSunlight: the clear-sky reference's day sunlight luminance.
	[[nodiscard]] inline Inference Infer(const Record& a_record, float a_clearSunlight)
	{
		using namespace analyzer;
		const auto flagsSet = [&](std::uint8_t a_flags) { return (a_record.flags & a_flags) != 0; };
		const float ratio = PackedLuminance(a_record.sunlight) / (std::max)(a_clearSunlight, 1e-3f);
		// The sky's own colors and the near fog; not the sunlight (a storm's dim warm sun) or the far fog (Nuka-World's
		// clear desert haze).
		const float tint = (std::max)({ classify::Tint(a_record.skyUpper), classify::Tint(a_record.skyLower), classify::Tint(a_record.horizon), classify::Tint(a_record.fogNearColor) });
		const float fog = classify::FogHalfDistance(a_record.fogNear, a_record.fogFar, a_record.fogPower);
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
		if (fog < 2500.0f && !a_record.precipitation && !flagsSet(flags::kPleasant))
			return { "keep_layers", std::format("fog that hides the sky (half within {:.0f} units)", fog) };
		if (flagsSet(flags::kRainy))
			return { "rain", "rainy" };
		if (fog < 14000.0f) {
			if (ratio < 0.35f)
				return { "dark_overcast", std::format("fog (half within {:.0f} units) under a dark sun ({:.2f})", fog, ratio) };
			return { "fair", std::format("fog (half within {:.0f} units): it hides the clouds", fog) };
		}
		const float saturation = PackedSaturation(a_record.skyUpper);
		if (saturation >= 0.45f) {
			// Blue sky between the clouds.
			if (ratio >= 0.95f) {
				if (a_record.cloudAlpha < 1.0f)
					return { "clear", std::format("a blue sky, full sun, no 2D clouds (alpha {:.1f})", a_record.cloudAlpha) };
				if (a_record.cloudAlpha < 6.0f)
					return { "fair", std::format("a blue sky, full sun, some 2D clouds (alpha {:.1f})", a_record.cloudAlpha) };
				return { "cloudy", std::format("a blue sky, full sun, many 2D clouds (alpha {:.1f})", a_record.cloudAlpha) };
			}
			if (ratio >= 0.82f)
				return { "cloudy", std::format("a blue sky, the sun dimmed a little ({:.2f})", ratio) };
			return { "very_cloudy", std::format("a blue sky, the sun dimmed ({:.2f})", ratio) };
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
}
