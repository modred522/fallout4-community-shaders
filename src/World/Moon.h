#pragma once

#include "World/Sky.h"

#include "RE/B/BSSkyShaderProperty.h"
#include "RE/B/BSTriShape.h"
#include "RE/C/Calendar.h"
#include "RE/M/Moon.h"
#include "RE/N/NiColor.h"
#include "RE/N/NiPoint3.h"
#include "RE/S/Sky.h"
#include "RE/T/TESClimate.h"

#include <DirectXMath.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace cs::engine::moon
{
	struct LightColor
	{
		RE::NiColor color{};
		RE::NiColor tint{ 1.0f, 1.0f, 1.0f };
		float intensity = 1.0f;
		float alpha = 0.0f;

		DirectX::XMFLOAT4 GetColor() const
		{
			const float scale = intensity;
			return { color.r * tint.r * scale, color.g * tint.g * scale, color.b * tint.b * scale, alpha };
		}
	};

	// Base color of Masser (the larger, reddish moon).
	inline constexpr LightColor kMasserBaseColor{ .color = { 142.0f / 255.0f, 96.0f / 255.0f, 90.0f / 255.0f }, .intensity = 0.5f };
	// Base color of Secunda (the smaller, greyish moon).
	inline constexpr LightColor kSecundaBaseColor{ .color = { 117.0f / 255.0f, 115.0f / 255.0f, 109.0f / 255.0f }, .intensity = 0.25f };

	// FO4: Moon::UpdatePhase derives one phase from the day count.
	inline RE::Moon::Phase GetPhase(const RE::Sky& a_sky)
	{
		const auto* calendar = RE::Calendar::GetSingleton();
		const auto length = a_sky.currentClimate ? static_cast<std::uint32_t>(a_sky.currentClimate->phaseLength) : 0u;
		if (!calendar || !calendar->gameDaysPassed || length == 0)
			return RE::Moon::Phase::kFull;
		const auto days = static_cast<std::uint32_t>(static_cast<std::int32_t>(calendar->gameDaysPassed->value));
		return static_cast<RE::Moon::Phase>(days % (8 * length) / length);
	}

	// FO4: Moon::Update places the moon by root translate, not rotation.
	inline RE::NiPoint3 GetDirection(const RE::Moon& a_moon)
	{
		auto dir = a_moon.root->local.translate;
		dir.Unitize();
		return dir;
	}

	// The billboard's fade, which Moon::Update keeps in the moon mesh's blend alpha (GetLightColor's alpha).
	inline float GetFade(const RE::Moon& a_moon)
	{
		const auto* prop = a_moon.moonMesh ? GetSkyShaderProperty(a_moon.moonMesh.get()) : nullptr;
		return prop ? prop->kBlendColor.a : 0.0f;
	}

	// The share of their width that the vanilla phase textures' disc spans (Textures\Sky\Secunda_*.dds).
	inline constexpr float kDiscShareOfTexture = 0.161f;

	// The angular radius (radians) of the moon's disc seen from a_camera (world): its billboard is a square quad facing
	// the camera, half its bound's diagonal across. Zero without the mesh or its bound.
	inline float GetDiscRadius(const RE::Moon& a_moon, const RE::NiPoint3& a_camera)
	{
		if (!a_moon.moonMesh)
			return 0.0f;
		const auto& bound = a_moon.moonMesh->worldBound;
		const float distance = (bound.center - a_camera).Length();
		if (!(distance > 0.0f) || !(bound.fRadius > 0.0f))
			return 0.0f;
		return std::atan(kDiscShareOfTexture * bound.fRadius * 0.70710678f / distance);
	}

	inline LightColor GetLightColor(const RE::Moon* a_moon, const LightColor& a_base)
	{
		if (!a_moon || !a_moon->moonMesh)
			return {};

		const auto* prop = GetSkyShaderProperty(a_moon->moonMesh.get());
		if (!prop)
			return {};

		auto result = a_base;
		result.tint = { prop->kBlendColor.r, prop->kBlendColor.g, prop->kBlendColor.b };
		result.alpha = prop->kBlendColor.a;
		result.intensity *= result.alpha;
		return result;
	}
}
