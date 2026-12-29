#pragma once

#include <DirectXMath.h>
#include <array>
#include <cstdint>
#include <limits>

namespace RE
{
	class TESWaterForm;
}

namespace cs::engine
{
	inline constexpr float kNoWaterHeight = -(std::numeric_limits<float>::max)();

	struct WaterDataStatus
	{
		std::uint32_t waterCells;
		float cameraCellHeight;
	};

	// Single C++ source of truth for classifying open-ocean WATR records (empirical FO4 DNAM boundary;
	// shared across SharedData cell masks and WaterHydroCache so DS, HS, PS, and Fog agree 1:1).
	[[nodiscard]] bool IsOpenOceanWaterForm(const RE::TESWaterForm* a_water) noexcept;

	[[nodiscard]] WaterDataStatus GetWaterDataStatus() noexcept;
	void FillWaterData(
		std::array<DirectX::XMFLOAT4, 25>& a_data,
		float& a_systemHeight,
		std::uint32_t& a_oceanMask,
		const DirectX::XMFLOAT3& a_cameraOrigin);
}
