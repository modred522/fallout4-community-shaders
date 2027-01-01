// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Settings/SettingsSchema.h"

#include <cstdint>
#include <tuple>

namespace cs::features::ray_tracing
{
	struct Settings
	{
		// Sub-feature toggles (all gated by the parent RayTracing feature, which is DefaultEnabled() == false).
		bool EnableRtSunShadows = true;
		bool EnableRtLocalShadows = true;
		bool EnableRtGi = true;
		bool EnableRestirGi = true;
		bool EnableRtReflections = true;

		// Resolution controls (half-res uses depth-aware 2x2 bilateral upsampling in existing FO4 consumers).
		bool HalfResSunShadows = false;
		bool HalfResLocalShadows = true;
		bool HalfResGi = true;
		bool HalfResReflections = true;

		// D2a Physical Sun & Local Shadows
		// Multiplier on astronomical 0.2665 deg (0.00465 rad) sun/moon angular radius.
		float SunPenumbraScale = 1.0f;
		// Long-range trace distance covering 2 km .snan skyline BLAS.
		float SunShadowMaxDistM = 2000.0f;
		float LocalShadowStrength = 1.0f;
		// Physical bulb/fixture radius in centimeters for soft area-light penumbras (estimate: 12 cm).
		float LocalLightRadiusCm = 12.0f;

		// D2b Hardware RTGI & Surface-Anchored World-Space Spatial Hash Radiance Cache
		float GiIntensity = 1.0f;
		float GiMaxDistM = 60.0f;
		std::uint32_t CacheMaxRaysPerFrame = 49152u;

		// D2c Hardware RT Reflections
		float ReflectionMaxRoughness = 0.55f;
		float ReflectionMaxDistM = 400.0f;

		// Pure GPL-3.0 SM6.6 Real-Time Denoiser (SVGF / ReBLUR / SIGMA methodology)
		float TemporalStability = 0.90f;
		std::uint32_t DenoiserPasses = 3u;

		// D2d Reserved optional raw-signal handoff when closed-source UpscalingRuntimes sl.dlss_d is installed.
		// Gracefully falls back to built-in GPL-3.0 RtDenoiser when absent.
		bool UseDlssRayReconstruction = false;

		// Fullscreen debug view: 0 Off, 1 SunShadow, 2 LocalShadow, 3 RTGI, 4 Reflections, 5 RadianceCache.
		std::uint32_t DebugView = 0u;
	};

	inline constexpr settings::Schema kSchema{
		std::tuple{
			settings::Field{ "EnableRtSunShadows", "DXR 1.1 physical sun/moon soft shadows covering 2 km .snan skyline (replaces D3D11 PCSS).", &Settings::EnableRtSunShadows },
			settings::Field{ "EnableRtLocalShadows", "DXR 1.1 per-light local soft shadows breaking the 16-slot shadow cap via integer light-ID tag maps.", &Settings::EnableRtLocalShadows },
			settings::Field{ "EnableRtGi", "DXR 2.0 multi-bounce hardware RTGI with SHaRC world radiance cache and screen-space primary bounce shading (replaces D3D11 DDGI).", &Settings::EnableRtGi },
			settings::Field{ "EnableRestirGi", "Pure GPL-3.0 ReSTIR GI spatiotemporal reservoir resampling with visibility verification for cleaner diffuse GI (auto-sleeps under VRAM Guard L2+).", &Settings::EnableRestirGi },
			settings::Field{ "EnableRtReflections", "DXR 2.0 reversed hybrid screen-space + GGX VNDF hardware specular reflections with seamless DynamicCubemaps fallback (replaces deferred SSR).", &Settings::EnableRtReflections },
			settings::Field{ "HalfResSunShadows", "Trace and denoise sun shadows at half resolution (saves VRAM & GPU time at 4K).", &Settings::HalfResSunShadows },
			settings::Field{ "HalfResLocalShadows", "Trace local per-light shadows at half resolution with tag-matched edge-preserving filter.", &Settings::HalfResLocalShadows },
			settings::Field{ "HalfResGi", "Trace hardware RTGI at half resolution with depth-aware 2x2 bilateral upsampling.", &Settings::HalfResGi },
			settings::Field{ "HalfResReflections", "Trace hardware RT reflections at half resolution with depth-aware 2x2 bilateral upsampling.", &Settings::HalfResReflections },
			settings::Field{ "SunPenumbraScale", "Physical multiplier on astronomical sun/moon angular half-angle (0.2665 deg).", &Settings::SunPenumbraScale, settings::Range{ 0.25f, 3.0f } },
			settings::Field{ "SunShadowMaxDistM", "Maximum sun shadow trace distance in meters (up to 2.5 km distant skyline).", &Settings::SunShadowMaxDistM, settings::Range{ 150.0f, 2500.0f } },
			settings::Field{ "LocalShadowStrength", "Strength of DXR 1.1 per-light local soft shadows.", &Settings::LocalShadowStrength, settings::Range{ 0.0f, 1.0f } },
			settings::Field{ "LocalLightRadiusCm", "Physical area-light bulb radius in centimeters for soft local shadow penumbras.", &Settings::LocalLightRadiusCm, settings::Range{ 2.0f, 40.0f } },
			settings::Field{ "GiIntensity", "Intensity multiplier on hardware RTGI indirect bounce irradiance.", &Settings::GiIntensity, settings::Range{ 0.0f, 2.5f } },
			settings::Field{ "GiMaxDistM", "Maximum primary RTGI bounce trace distance in meters.", &Settings::GiMaxDistM, settings::Range{ 15.0f, 200.0f } },
			settings::Field{ "CacheMaxRaysPerFrame", "Ray budget per frame for updating the surface-anchored spatial hash radiance cache.", &Settings::CacheMaxRaysPerFrame, settings::Range{ 8192u, 131072u } },
			settings::Field{ "ReflectionMaxRoughness", "Upper roughness threshold for tracing RT reflections before fading to DynamicCubemaps.", &Settings::ReflectionMaxRoughness, settings::Range{ 0.15f, 0.85f } },
			settings::Field{ "ReflectionMaxDistM", "Maximum RT reflection trace distance in meters.", &Settings::ReflectionMaxDistM, settings::Range{ 50.0f, 1500.0f } },
			settings::Field{ "TemporalStability", "Temporal accumulation stability for RTGI and RT Reflections denoiser.", &Settings::TemporalStability, settings::Range{ 0.0f, 0.96f } },
			settings::Field{ "DenoiserPasses", "Number of variance-guided A-Trous bilateral spatial passes (0-4).", &Settings::DenoiserPasses, settings::Range{ 0u, 4u } },
			settings::Field{ "UseDlssRayReconstruction", "Optional raw-signal handoff when closed-source UpscalingRuntimes sl.dlss_d is installed (falls back to built-in GPL denoiser).", &Settings::UseDlssRayReconstruction },
			settings::Field{ "DebugView", "Fullscreen RT debug view: 0 Off, 1 SunShadow, 2 LocalShadow, 3 RTGI, 4 Reflections, 5 RadianceCache.", &Settings::DebugView, settings::Range{ 0u, 5u } } }
	};
}  // namespace cs::features::ray_tracing
