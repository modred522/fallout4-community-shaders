#pragma once

#include "Settings/SettingsSchema.h"

#include <algorithm>
#include <cstdint>
#include <tuple>

namespace cs::features::terrain_blending
{
	struct Settings
	{
		// Physical vertical/depth blend range in meters (tighter 0.22 m skirt prevents buried pebble reveal).
		float blendHeightMeters = 0.22f;
		// UE5 MF_HeightLerp contrast: 0 = soft linear blend, 0.80 = crisp clod/gravel crevice interlock, 1 = razor rocky contour.
		float heightContrast = 0.80f;
		// Crevice ambient-occlusion darkening along the terrain-object junction (grounds rocks/walls into soil).
		float contactDarkening = 0.35f;
		// Physical-meter distance fade window (eliminates the legacy 1024-unit = 14.6 m hard pop).
		float fadeStartMeters = 32.0f;
		float fadeEndMeters = 48.0f;
		// Tightens blend depth on steep vertical cliffs/banks so terrain never smears across vertical walls.
		float slopeGating = 0.75f;
	};

	inline void Normalize(Settings& a_s) noexcept
	{
		a_s.blendHeightMeters = std::clamp(a_s.blendHeightMeters, 0.05f, 0.80f);
		a_s.heightContrast = std::clamp(a_s.heightContrast, 0.0f, 1.0f);
		a_s.contactDarkening = std::clamp(a_s.contactDarkening, 0.0f, 0.80f);
		a_s.fadeStartMeters = std::clamp(a_s.fadeStartMeters, 10.0f, 60.0f);
		a_s.fadeEndMeters = std::clamp(a_s.fadeEndMeters, (std::max)(a_s.fadeStartMeters + 4.0f, 15.0f), 75.0f);
		a_s.slopeGating = std::clamp(a_s.slopeGating, 0.0f, 1.0f);
	}

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "BlendHeightMeters", "Blend Depth (m)", &Settings::blendHeightMeters, settings::Range{ 0.05f, 0.80f }, settings::Range{ 0.05f, 0.80f } }.Help("Physical depth in meters over which terrain blends into intersecting rocks, foundations, and debris."),
			settings::Field{ "HeightContrast", "Height-Lerp Contrast", &Settings::heightContrast, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Controls UE5 Height-Lerp sharpness so soil and gravel fill rock crevices crisply (0 = linear, 0.80 = natural crevices)."),
			settings::Field{ "ContactDarkening", "Contact Crevice AO", &Settings::contactDarkening, settings::Range{ 0.0f, 0.80f }, settings::Range{ 0.0f, 0.80f } }.Help("Adds subtle physical crevice ambient occlusion along the object-terrain seam for grounded contact."),
			settings::Field{ "SlopeGating", "Slope Gating", &Settings::slopeGating, settings::Range{ 0.0f, 1.0f }, settings::Range{ 0.0f, 1.0f } }.Help("Tightens blend depth on steep slopes and banks to prevent vertical smearing."),
			settings::Field{ "FadeStartMeters", "Fade Start (m)", &Settings::fadeStartMeters, settings::Range{ 10.0f, 60.0f }, settings::Range{ 10.0f, 60.0f } }.Help("Distance in meters where terrain blending begins fading out smoothly."),
			settings::Field{ "FadeEndMeters", "Fade End (m)", &Settings::fadeEndMeters, settings::Range{ 15.0f, 75.0f }, settings::Range{ 15.0f, 75.0f } }.Help("Distance in meters where terrain blending finishes fading out (eliminates legacy 14 m pop).") }
	};

	// Matches DFPrepass TerrainBlendingDraw (PS register b8, 32 bytes, ABI-checked).
	struct alignas(16) ReplayDrawCB
	{
		std::uint32_t TerrainBlendingPass = 0u;  // 0=stock, 1=colour lerp, 2=data replace, 3=opaque
		float TerrainBlendDepthUnits = 15.4f;
		float TerrainHeightContrast = 0.80f;
		float TerrainContactDarkening = 0.35f;

		float TerrainFadeStartUnits = 2240.0f;
		float TerrainFadeEndUnits = 3360.0f;
		float TerrainSlopeGating = 0.75f;
		float TerrainBlendingPad = 0.0f;
	};
	static_assert(sizeof(ReplayDrawCB) == 32);

	// Matches ZPrePass TerrainBlendingZOffset (VS register b8, 16 bytes).
	struct alignas(16) ZOffsetCB
	{
		float PushUnits = 25.4f;
		float PushFadeStart = 3360.0f;
		float PushFadeEnd = 3920.0f;
		float Pad = 0.0f;
	};
	static_assert(sizeof(ZOffsetCB) == 16);
}
