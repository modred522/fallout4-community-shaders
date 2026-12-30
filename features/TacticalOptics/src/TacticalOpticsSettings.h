#pragma once

#include "Settings/SettingsSchema.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>

namespace cs::features::tactical_optics
{
	enum class OpticsMode : std::uint32_t
	{
		kOff = 0,
		kNvgGreen = 1,         // Gen 3+ P43 Green Phosphor low-light image intensifier
		kNvgWhite = 2,         // Gen 3+ P45 White Phosphor low-light image intensifier
		kThermalWhiteHot = 3,  // FLIR LWIR White-Hot thermal imaging
		kThermalBlackHot = 4,  // FLIR LWIR Black-Hot thermal imaging
		kThermalIronbow = 5,   // FLIR LWIR Ironbow false-color thermal imaging
		kEnvgFusion = 6,       // L3Harris ENVG-B White Phosphor + thermal contour/core fusion
		kCount = 7
	};

	inline constexpr std::array<settings::Choice<std::uint32_t>, 7> kModeChoices{ {
		{ "Off", static_cast<std::uint32_t>(OpticsMode::kOff) },
		{ "NVG P43 Green", static_cast<std::uint32_t>(OpticsMode::kNvgGreen) },
		{ "NVG P45 White", static_cast<std::uint32_t>(OpticsMode::kNvgWhite) },
		{ "Thermal White-Hot", static_cast<std::uint32_t>(OpticsMode::kThermalWhiteHot) },
		{ "Thermal Black-Hot", static_cast<std::uint32_t>(OpticsMode::kThermalBlackHot) },
		{ "Thermal Ironbow", static_cast<std::uint32_t>(OpticsMode::kThermalIronbow) },
		{ "ENVG-B Fusion", static_cast<std::uint32_t>(OpticsMode::kEnvgFusion) },
	} };

	inline constexpr std::array<settings::Choice<std::uint32_t>, 6> kActiveModeChoices{ {
		{ "NVG P43 Green", static_cast<std::uint32_t>(OpticsMode::kNvgGreen) },
		{ "NVG P45 White", static_cast<std::uint32_t>(OpticsMode::kNvgWhite) },
		{ "Thermal White-Hot", static_cast<std::uint32_t>(OpticsMode::kThermalWhiteHot) },
		{ "Thermal Black-Hot", static_cast<std::uint32_t>(OpticsMode::kThermalBlackHot) },
		{ "Thermal Ironbow", static_cast<std::uint32_t>(OpticsMode::kThermalIronbow) },
		{ "ENVG-B Fusion", static_cast<std::uint32_t>(OpticsMode::kEnvgFusion) },
	} };

	// Vanilla Fallout4.esm night vision ImageSpaceModifier FormIDs.
	inline constexpr std::uint32_t kFormIdScopeNightVision = 0x00094636u;    // zd_ScopeNightVision
	inline constexpr std::uint32_t kFormIdNightPersonImod = 0x001D16EAu;     // NightPersonperkImod
	inline constexpr std::uint32_t kFormIdNightPersonImodOn = 0x001E5DC3u;   // NightPersonperkImodOn
	inline constexpr std::uint32_t kFormIdNightPersonImodOff = 0x001E5DC2u;  // NightPersonperkImodOff

	enum class ImadMatchKind : std::uint8_t
	{
		kNone = 0,
		kScopeNightVision,
		kFullScreenNightVision,
		kTransitionSuppressOnly
	};

	[[nodiscard]] inline char AsciiLower(char a_ch) noexcept
	{
		return (a_ch >= 'A' && a_ch <= 'Z') ? static_cast<char>(a_ch - 'A' + 'a') : a_ch;
	}

	[[nodiscard]] inline bool ContainsInsensitive(std::string_view a_haystack, std::string_view a_needle) noexcept
	{
		if (a_needle.empty() || a_haystack.size() < a_needle.size())
			return false;
		for (std::size_t i = 0; i + a_needle.size() <= a_haystack.size(); ++i) {
			bool match = true;
			for (std::size_t j = 0; j < a_needle.size(); ++j) {
				if (AsciiLower(a_haystack[i + j]) != AsciiLower(a_needle[j])) {
					match = false;
					break;
				}
			}
			if (match)
				return true;
		}
		return false;
	}

	// Classifies whether a TESImageSpaceModifier belongs to vanilla or modded night vision / thermal optics.
	// Never matches VATS, GetHit, Chems, Rad, Explosion, or Fade IMADs.
	[[nodiscard]] inline ImadMatchKind ClassifyNightVisionImad(
		std::uint32_t a_formId,
		std::string_view a_editorId,
		std::string_view a_extraTokens = {}) noexcept
	{
		if (a_formId == kFormIdScopeNightVision)
			return ImadMatchKind::kScopeNightVision;
		if (a_formId == kFormIdNightPersonImod)
			return ImadMatchKind::kFullScreenNightVision;
		if (a_formId == kFormIdNightPersonImodOn || a_formId == kFormIdNightPersonImodOff)
			return ImadMatchKind::kTransitionSuppressOnly;

		if (!a_editorId.empty()) {
			if (ContainsInsensitive(a_editorId, "nightvision") ||
				ContainsInsensitive(a_editorId, "nightpersonperk") ||
				ContainsInsensitive(a_editorId, "nvg_") ||
				ContainsInsensitive(a_editorId, "_nvg") ||
				ContainsInsensitive(a_editorId, "westtek")) {
				if (ContainsInsensitive(a_editorId, "imodoff") || ContainsInsensitive(a_editorId, "imodon"))
					return ImadMatchKind::kTransitionSuppressOnly;
				return ContainsInsensitive(a_editorId, "scope") ? ImadMatchKind::kScopeNightVision : ImadMatchKind::kFullScreenNightVision;
			}

			// Optional comma-separated user tokens for third-party NVG/thermal mods.
			std::size_t pos = 0;
			while (pos < a_extraTokens.size()) {
				const std::size_t comma = a_extraTokens.find(',', pos);
				std::string_view token = comma == std::string_view::npos ? a_extraTokens.substr(pos) : a_extraTokens.substr(pos, comma - pos);
				while (!token.empty() && std::isspace(static_cast<unsigned char>(token.front())))
					token.remove_prefix(1);
				while (!token.empty() && std::isspace(static_cast<unsigned char>(token.back())))
					token.remove_suffix(1);
				if (token.size() >= 3 && ContainsInsensitive(a_editorId, token))
					return ContainsInsensitive(a_editorId, "scope") ? ImadMatchKind::kScopeNightVision : ImadMatchKind::kFullScreenNightVision;
				if (comma == std::string_view::npos)
					break;
				pos = comma + 1;
			}
		}
		return ImadMatchKind::kNone;
	}

	[[nodiscard]] inline bool ModeNeedsThermal(OpticsMode a_mode) noexcept
	{
		return a_mode == OpticsMode::kThermalWhiteHot ||
		       a_mode == OpticsMode::kThermalBlackHot ||
		       a_mode == OpticsMode::kThermalIronbow ||
		       a_mode == OpticsMode::kEnvgFusion;
	}

	[[nodiscard]] inline bool ModeNeedsNvg(OpticsMode a_mode) noexcept
	{
		return a_mode == OpticsMode::kNvgGreen ||
		       a_mode == OpticsMode::kNvgWhite ||
		       a_mode == OpticsMode::kEnvgFusion;
	}

	struct Settings
	{
		// Manual active optics mode (0 = Off; 1..6 = live NVG / Thermal / Fusion).
		std::uint32_t mode = static_cast<std::uint32_t>(OpticsMode::kOff);

		// Automatically intercepts vanilla Night Vision scopes & Night Person perk IMADs (suppressing vanilla green tint/blur).
		bool replaceVanillaNightVision = true;
		std::uint32_t vanillaNightVisionMode = static_cast<std::uint32_t>(OpticsMode::kNvgWhite);
		std::uint32_t scopeNightVisionMode = static_cast<std::uint32_t>(OpticsMode::kNvgWhite);
		// Optional comma-separated EditorID tokens to also intercept third-party NVG mod IMADs.
		std::string customImadTokens;

		// Optional hotkeys (disabled by default so only the panel hotkey is occupied).
		std::string toggleHotkey;
		std::string cycleModeHotkey;

		// NV1: Gen 3+ Low-Light Image Intensifier parameters.
		// Gain in EV stops applied to unclipped linear HDR scene luminance (default +5.2 EV = ~37x).
		float nvgGainEV = 5.2f;
		// Automatic Brightness Control (Auto-Gating) strength in [0..1] preventing bright lights from blinding the tube.
		float nvgAutoGate = 0.85f;
		// Quantum photon shot noise & MCP scintillation intensity (scales physically with 1 / sqrt(luminance)).
		float nvgNoise = 0.35f;
		// High-intensity photocathode blooming halo around lamps, fires, and muzzle flashes.
		float nvgBloom = 0.85f;
		// Optical tube vignette strength (0 = fullscreen unvignetted, 1 = pronounced circular tube).
		float nvgVignette = 0.45f;
		// Subtle optical barrel lens distortion (0 = flat).
		float nvgDistortion = 0.06f;
		// Coaxial short-range IR illuminator bounce (only visible through NVG, 0 = off).
		float nvgIrIlluminator = 0.35f;

		// NV2: FLIR LWIR Thermal Imaging parameters.
		// Overall thermal contrast gain & target prominence.
		float thermalSensitivity = 1.0f;
		// Contrast curve shaping separating warm living targets from cool ambient terrain.
		float thermalContrast = 1.15f;
		// Microbolometer sensor noise floor.
		float thermalNoise = 0.16f;
		// Subtle FLIR horizontal scanline modulation (0 = off).
		float thermalScanlines = 0.12f;
		// ENVG-B Fusion / Thermal edge highlight intensity (Sobel hot-target contour).
		float thermalEdgeStrength = 0.80f;
		// Maximum world distance (meters) for live actor/creature/robot thermal capsule tracking.
		float thermalMaxRangeMeters = 120.0f;
	};

	inline void Normalize(Settings& a_settings) noexcept
	{
		if (a_settings.mode >= static_cast<std::uint32_t>(OpticsMode::kCount))
			a_settings.mode = static_cast<std::uint32_t>(OpticsMode::kOff);
		a_settings.vanillaNightVisionMode = std::clamp(
			a_settings.vanillaNightVisionMode,
			static_cast<std::uint32_t>(OpticsMode::kNvgGreen),
			static_cast<std::uint32_t>(OpticsMode::kEnvgFusion));
		a_settings.scopeNightVisionMode = std::clamp(
			a_settings.scopeNightVisionMode,
			static_cast<std::uint32_t>(OpticsMode::kNvgGreen),
			static_cast<std::uint32_t>(OpticsMode::kEnvgFusion));
	}

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::ChoiceField{ "Mode", "Active optics mode", &Settings::mode, kModeChoices }.Help("Manual active tactical optics mode; Off lets vanilla night vision replacement trigger automatically."),
			settings::Field{ "ReplaceVanillaNightVision", "Replace vanilla night vision", &Settings::replaceVanillaNightVision }.Help("Intercepts vanilla night vision scopes and the Night Person perk, suppressing the stock green tint/blur and rendering physical optics instead."),
			settings::ChoiceField{ "VanillaNightVisionMode", "Perk / NVG replacement mode", &Settings::vanillaNightVisionMode, kActiveModeChoices }.Help("Optics mode activated when Night Person perk or a third-party NVG IMAD triggers."),
			settings::ChoiceField{ "ScopeNightVisionMode", "Scope replacement mode", &Settings::scopeNightVisionMode, kActiveModeChoices }.Help("Optics mode activated when aiming through a night vision weapon scope."),
			settings::Field{ "CustomImadTokens", "Extra IMAD keywords", &Settings::customImadTokens }.Help("Optional comma-separated EditorID substrings to intercept third-party NVG/thermal mod ImageSpaceModifiers."),
			settings::Field{ "ToggleHotkey", "Toggle hotkey", &Settings::toggleHotkey }.Help("Optional hotkey to toggle tactical optics on/off (empty by default; disabled when empty)."),
			settings::Field{ "CycleModeHotkey", "Cycle mode hotkey", &Settings::cycleModeHotkey }.Help("Optional hotkey to cycle through NVG and Thermal modes (empty by default; disabled when empty)."),
			settings::Field{ "NvgGainEV", "NVG gain (EV)", &Settings::nvgGainEV, settings::Range{ 1.0f, 8.0f }, settings::Range{ 1.0f, 8.0f } }.Help("Photocathode amplification in stops applied to linear HDR scene radiance."),
			settings::Field{ "NvgAutoGate", "Auto-gating", &Settings::nvgAutoGate, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Automatic Brightness Control that gates down tube gain in bright daylight or near lamps."),
			settings::Field{ "NvgNoise", "Shot noise", &Settings::nvgNoise, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Luminance-dependent photon shot noise and micro-channel-plate scintillation."),
			settings::Field{ "NvgBloom", "Tube halo bloom", &Settings::nvgBloom, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.0f, 2.0f } }.Help("Photocathode blooming halo around bright lamps, fires, and muzzle flashes."),
			settings::Field{ "NvgVignette", "Optical tube vignette", &Settings::nvgVignette, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Circular optical goggle vignette around the screen periphery."),
			settings::Field{ "NvgDistortion", "Lens distortion", &Settings::nvgDistortion, settings::Range{ 0.0f, 0.25f }, settings::Range{ 0.0f, 0.25f } }.Help("Subtle optical barrel distortion of the objective lens."),
			settings::Field{ "NvgIrIlluminator", "Coaxial IR illuminator", &Settings::nvgIrIlluminator, settings::Range{ 0.0f, 1.5f }, settings::Range{ 0.0f, 1.5f } }.Help("Short-range helmet/weapon coaxial infrared floodlight visible only through NVG."),
			settings::Field{ "ThermalSensitivity", "Thermal sensitivity", &Settings::thermalSensitivity, settings::Range{ 0.4f, 2.0f }, settings::Range{ 0.4f, 2.0f } }.Help("Overall LWIR thermal response gain."),
			settings::Field{ "ThermalContrast", "Thermal contrast", &Settings::thermalContrast, settings::Range{ 0.5f, 2.5f }, settings::Range{ 0.5f, 2.5f } }.Help("Separates warm living/mechanical heat signatures from cool background surfaces."),
			settings::Field{ "ThermalNoise", "Sensor noise", &Settings::thermalNoise, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("LWIR microbolometer fixed-pattern and temporal sensor noise."),
			settings::Field{ "ThermalScanlines", "Scanlines", &Settings::thermalScanlines, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Subtle FLIR horizontal sensor readout lines."),
			settings::Field{ "ThermalEdgeStrength", "Fusion / edge contour", &Settings::thermalEdgeStrength, settings::Range{ 0.0f, 2.0f }, settings::Range{ 0.0f, 2.0f } }.Help("Hot-target thermal contour strength in ENVG-B Fusion and thermal modes."),
			settings::Field{ "ThermalMaxRangeMeters", "Thermal range (m)", &Settings::thermalMaxRangeMeters, settings::Range{ 30.0f, 250.0f }, settings::Range{ 30.0f, 250.0f } }.Help("Maximum tracking distance in meters for live actor, creature, and robot thermal signatures.") }
	};
}
