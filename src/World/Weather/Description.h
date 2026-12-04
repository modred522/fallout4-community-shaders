#pragma once

#include "Settings/SettingsSchema.h"

#include <array>
#include <cstdint>
#include <string_view>

// The weather core's description of a weather (plan 四.3, W2): what the sky holds, not how a renderer draws it. Three cloud
// slots by height, each a genus and its amount, and how much of the weather's own authored sky it keeps. The data packs
// give it per template and weather ([templates.<name>.description], [weathers.<key>.description]); your edits are kept in
// [weather.description].
//
// W2's renderers: the volumetric clouds draw the low slot by its form, the photo layers the middle slot's altocumulus and
// the high slot's cirrus. The other genera are descriptions the cloud stack draws from W3 on. A genus switches halfway
// through a transition while the amounts blend, so W2's templates keep altocumulus and cirrus in their slots, at coverage
// 0 where a weather has none, and the photo layers fade as they did.
namespace cs::weather
{
	enum class LowGenus : std::uint8_t
	{
		kNone,
		kCumulus,
		kStratocumulus,
		kStratus,
		kNimbostratus,
		kCumulonimbus
	};

	enum class MiddleGenus : std::uint8_t
	{
		kNone,
		kAltocumulus,
		kAltostratus
	};

	enum class HighGenus : std::uint8_t
	{
		kNone,
		kCirrus,
		kCirrostratus,
		kCirrocumulus
	};

	inline constexpr std::array kLowGenera{
		settings::Choice<LowGenus>{ "none", LowGenus::kNone },
		settings::Choice<LowGenus>{ "cumulus", LowGenus::kCumulus },
		settings::Choice<LowGenus>{ "stratocumulus", LowGenus::kStratocumulus },
		settings::Choice<LowGenus>{ "stratus", LowGenus::kStratus },
		settings::Choice<LowGenus>{ "nimbostratus", LowGenus::kNimbostratus },
		settings::Choice<LowGenus>{ "cumulonimbus", LowGenus::kCumulonimbus }
	};

	inline constexpr std::array kMiddleGenera{
		settings::Choice<MiddleGenus>{ "none", MiddleGenus::kNone },
		settings::Choice<MiddleGenus>{ "altocumulus", MiddleGenus::kAltocumulus },
		settings::Choice<MiddleGenus>{ "altostratus", MiddleGenus::kAltostratus }
	};

	inline constexpr std::array kHighGenera{
		settings::Choice<HighGenus>{ "none", HighGenus::kNone },
		settings::Choice<HighGenus>{ "cirrus", HighGenus::kCirrus },
		settings::Choice<HighGenus>{ "cirrostratus", HighGenus::kCirrostratus },
		settings::Choice<HighGenus>{ "cirrocumulus", HighGenus::kCirrocumulus }
	};

	// The defaults are the fair template's, what a weather shows where no level sets a field.
	struct Description
	{
		LowGenus lowGenus = LowGenus::kCumulus;
		float lowCoverage = 0.22f;
		float lowForm = 0.9f;
		float lowBase = 1.5f;
		float lowThickness = 2.2f;
		float lowDensity = 200.0f;
		MiddleGenus middleGenus = MiddleGenus::kAltocumulus;
		float middleCoverage = 0.25f;
		HighGenus highGenus = HighGenus::kCirrus;
		float highCoverage = 0.4f;
		float authoredSky = 0.0f;
	};

	inline constexpr settings::Schema kDescriptionSchema{
		std::tuple{
			settings::ChoiceField{ "LowGenus", "Low clouds", &Description::lowGenus, kLowGenera }.Help("The low clouds' genus (bases below about 2 km). W2's volumetric clouds draw them by their form; the genus picks the renderer from W3 on."),
			settings::Field{ "LowCoverage", "Low clouds: coverage", &Description::lowCoverage, {}, settings::Range{ 0.0f, 1.0f } }.Help("The share of the sky the low clouds cover, before the global coverage scale."),
			settings::Field{ "LowForm", "Low clouds: form", &Description::lowForm, {}, settings::Range{ 0.0f, 1.0f } }.Help("0 stratiform sheets, 0.5 stratocumulus, 1 cumuliform heaps; the weather map varies it by about 0.3 around this."),
			settings::Field{ "LowBase", "Low clouds: base", &Description::lowBase, {}, settings::Range{ 0.3f, 6.0f } }.Help("Kilometres above the ground to the low clouds' base."),
			settings::Field{ "LowThickness", "Low clouds: thickness", &Description::lowThickness, {}, settings::Range{ 0.3f, 8.0f } }.Help("Kilometres from the low clouds' base to their top."),
			settings::Field{ "LowDensity", "Low clouds: density", &Description::lowDensity, {}, settings::Range{ 1.0f, 600.0f } }.Help("Extinction per km at full density."),
			settings::ChoiceField{ "MiddleGenus", "Middle clouds", &Description::middleGenus, kMiddleGenera }.Help("The middle clouds' genus (2 to 6 km). W2 draws altocumulus with its photo layer (4.3 km); altostratus is drawn from W3 on."),
			settings::Field{ "MiddleCoverage", "Middle clouds: coverage", &Description::middleCoverage, {}, settings::Range{ 0.0f, 1.0f } }.Help("The middle clouds' share of the sky."),
			settings::ChoiceField{ "HighGenus", "High clouds", &Description::highGenus, kHighGenera }.Help("The high clouds' genus (6 to 12 km). W2 draws cirrus with its photo layer (8.5 km); cirrostratus and cirrocumulus are drawn from W3 on."),
			settings::Field{ "HighCoverage", "High clouds: coverage", &Description::highCoverage, {}, settings::Range{ 0.0f, 1.0f } }.Help("The high clouds' share of the sky."),
			settings::Field{ "AuthoredSky", "Authored sky", &Description::authoredSky, {}, settings::Range{ 0.0f, 1.0f } }.Help("1 keeps the weather's own 2D layers and authored sky: the volumetric clouds are suppressed (radiation storms, dust and other tinted skies).") }
	};

	inline constexpr std::array<std::string_view, 11> kDescriptionVariables{
		"LowGenus", "LowCoverage", "LowForm", "LowBase", "LowThickness", "LowDensity", "MiddleGenus", "MiddleCoverage", "HighGenus", "HighCoverage", "AuthoredSky"
	};

	// The volumetric clouds' and photo layers' amounts W2 draws (see above).
	[[nodiscard]] inline float AltocumulusShare(const Description& a_description)
	{
		return a_description.middleGenus == MiddleGenus::kAltocumulus ? a_description.middleCoverage : 0.0f;
	}

	[[nodiscard]] inline float CirrusShare(const Description& a_description)
	{
		return a_description.highGenus == HighGenus::kCirrus ? a_description.highCoverage : 0.0f;
	}

	// A genus's name as the packs write it.
	template <class Genus, std::size_t N>
	[[nodiscard]] constexpr std::string_view GenusName(const std::array<settings::Choice<Genus>, N>& a_choices, Genus a_genus)
	{
		for (const auto& choice : a_choices) {
			if (choice.value == a_genus)
				return choice.text;
		}
		return "unknown";
	}
}
