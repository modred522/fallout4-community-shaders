#pragma once

#include "RE/T/TESWorldSpace.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace cs::features::water_effects
{
	struct HydroCellRecord
	{
		std::uint8_t openSeaFetch = 0u;  // 0..255 -> [0..1] physical 16-ray open-sea wind fetch exposure
		std::uint8_t waterClass = 0u;    // 0 = dry, 1 = openOcean WATR, 2 = inland river/lake/creek WATR
		std::int8_t downstreamX = 0;     // -127..127 -> macro world-space downstream unit vector X (diagnostics)
		std::int8_t downstreamY = 0;     // -127..127 -> macro world-space downstream unit vector Y (diagnostics)
		float geoPotential = -1.0f;      // >= 0: smooth global upstream geodesic potential (0 at ocean/outlet); < 0: stagnant pond/dry
	};
	static_assert(sizeof(HydroCellRecord) == 8);

	struct HydroWorldGrid
	{
		std::int32_t minX = 0;
		std::int32_t maxX = -1;
		std::int32_t minY = 0;
		std::int32_t maxY = -1;
		std::int32_t width = 0;
		std::int32_t height = 0;
		std::vector<HydroCellRecord> cells;

		[[nodiscard]] bool Lookup(std::int32_t a_x, std::int32_t a_y, HydroCellRecord& a_out) const noexcept
		{
			if (a_x < minX || a_x > maxX || a_y < minY || a_y > maxY || width <= 0 || height <= 0)
				return false;
			const auto idx = static_cast<std::size_t>(a_y - minY) * static_cast<std::size_t>(width) +
			                 static_cast<std::size_t>(a_x - minX);
			if (idx >= cells.size())
				return false;
			a_out = cells[idx];
			return true;
		}
	};

	// Stage W3B: World-space physical wind-fetch & global river-downstream cache,
	// persisted per-worldspace in Data/F4SE/Plugins/FO4CommunityShaders/WaterEffects/
	// and automatically invalidated when load order changes.
	class WaterHydroCache
	{
	public:
		void InitializeAtDataLoaded();
		[[nodiscard]] bool IsReady() const noexcept { return _ready.load(std::memory_order_acquire); }
		[[nodiscard]] std::shared_ptr<const HydroWorldGrid> GetWorldGrid(const RE::TESWorldSpace* a_world) const;

		static const RE::TESWorldSpace* RootWorld(const RE::TESWorldSpace* a_world) noexcept;

	private:
		using WorldMap = std::unordered_map<std::string, std::shared_ptr<const HydroWorldGrid>>;

		static std::filesystem::path CacheDirectory();
		static std::uint64_t ComputeLoadOrderHash();
		static bool LoadOrderMatches(std::uint64_t a_hash);
		static void WriteLoadOrderHash(std::uint64_t a_hash);
		static bool ReadWorldFile(const std::string& a_editorId, HydroWorldGrid& a_out);
		static bool WriteWorldFile(const std::string& a_editorId, const HydroWorldGrid& a_grid);
		static std::shared_ptr<HydroWorldGrid> BuildWorldGrid(RE::TESWorldSpace* a_world, const std::string& a_editorId);

		std::atomic<std::shared_ptr<const WorldMap>> _worlds{ std::make_shared<WorldMap>() };
		std::atomic_bool _ready{ false };
	};
}
