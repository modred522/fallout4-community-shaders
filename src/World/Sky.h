#pragma once

#include <DirectXMath.h>

#include <cstdint>

namespace RE
{
	class BSGeometry;
	class BSSkyShaderProperty;
	class TESObjectCELL;
}

namespace cs::engine
{
	// Normalized light propagation direction, away from the sun.
	bool TryGetSunDirectionWS(float& outX, float& outY, float& outZ) noexcept;

	// Unit direction from the camera to the drawn sun disc.
	bool TryGetSunDiscDirectionWS(float& outX, float& outY, float& outZ) noexcept;

	// Linear sun radiance as the deferred sun pass receives it.
	bool TryGetSunLightColor(DirectX::XMFLOAT3& a_color) noexcept;

	// The sun's directional light as set this frame: its diffuse (gamma, after Sky Sync), its dimmer and the HDR sunlight
	// scale; TryGetSunLightColor is pow(diffuse, 2.2) * dimmer * hdrScale.
	struct SunLightRaw
	{
		DirectX::XMFLOAT3 diffuse{};
		float dimmer = 0.0f;
		float hdrScale = 1.0f;
	};
	bool TryGetSunLightRaw(SunLightRaw& a_raw) noexcept;

	// Composite fog glare: lerp(fog, color, pow(dot(view, sun), 8) * intensity).
	struct SunGlare
	{
		DirectX::XMFLOAT3 color{};
		// The sun disc fade; zero outside Sky::Mode::kFull.
		float intensity = 0.0f;
	};
	[[nodiscard]] SunGlare GetSunGlare() noexcept;

	// The geometry's sky shader property; null for any other.
	RE::BSSkyShaderProperty* GetSkyShaderProperty(RE::BSGeometry* a_geometry);
	const RE::BSSkyShaderProperty* GetSkyShaderProperty(const RE::BSGeometry* a_geometry);

	// The sun's and moons' own sky draws, told apart by geometry (the sky shader's TEX technique draws the sun's disc and
	// the moons alike). Everything else the sky draws (dome, stars, cloud layers) is kOther.
	enum class SkyObject : std::uint8_t
	{
		kOther,
		kSun,        // Sun::sunBase, the disc billboard
		kSunQuery,   // Sun::sunQuery, the occlusion query quad
		kSunGlare,   // Sun::sunGlare, the glare billboard
		kMoon,       // Moon::moonMesh (FO4 shows its moon in the secunda slot)
		kMoonShadow  // Moon::shadowMesh, the depth-only mask over the stars behind the moon
	};
	[[nodiscard]] SkyObject ClassifySkyGeometry(const RE::BSGeometry* a_geometry) noexcept;

	// Sky::Flags::kHideSky: the sky is not rendered this frame.
	bool IsSkyHidden() noexcept;

	// Sky::flash: the weather's lightning flash on the sky's colors (0 without one, or without a sky).
	float GetLightningFlash() noexcept;

	// Sky::Mode::kFull: the exterior sky lights the scene.
	bool IsFullSky() noexcept;

	// Interior cell, no-sky worldspace, or Sky::mode != kFull.
	bool IsInterior() noexcept;

	// Interior cell with both sun-shadow bits: the engine renders sun cascades.
	bool InteriorRendersSunShadows(const RE::TESObjectCELL& a_cell) noexcept;

	// The engine's main sun-shadow eligibility for the current cell.
	bool HasSunShadows() noexcept;
}
