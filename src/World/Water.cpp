#include "World/Water.h"

#include "Log.h"
#include "RE/E/EXTERIOR_DATA.h"
#include "RE/G/GridCellArray.h"
#include "RE/S/Sky.h"
#include "RE/T/TES.h"
#include "RE/T/TESObjectCELL.h"
#include "RE/T/TESObjectLAND.h"
#include "RE/T/TESWaterForm.h"

#include <algorithm>
#include <atomic>
#include <cmath>

namespace cs::engine
{
	namespace
	{
		int WaterTileIndex(
			std::int32_t a_cellX, std::int32_t a_cellY, float a_cameraX, float a_cameraY) noexcept
		{
			const auto x = a_cellX - static_cast<std::int32_t>(std::floor(a_cameraX / 4096.0f)) + 2;
			const auto y = a_cellY - static_cast<std::int32_t>(std::floor(a_cameraY / 4096.0f)) + 2;
			return x >= 0 && x < 5 && y >= 0 && y < 5 ? x + y * 5 : -1;
		}

		constexpr float WaterColorChannel(
			std::uint32_t a_shallow, std::uint32_t a_deep, unsigned a_shift) noexcept
		{
			return static_cast<float>(((a_shallow >> a_shift) & 255) + ((a_deep >> a_shift) & 255)) / 510.0f;
		}

		float RelativeWaterHeight(float a_height, float a_originZ) noexcept
		{
			return std::isfinite(a_height) && a_height != kNoWaterHeight ?
			           a_height - a_originZ :
			           kNoWaterHeight;
		}

		auto* L = cs::log::Get("cs.world.water");
		constexpr std::size_t kWaterMultiplierColor = 14;
		std::atomic_uint32_t waterCells{ 0 };
		std::atomic<float> cameraCellHeight{ kNoWaterHeight };

		// Estimate the fraction of a cell's terrain lying below its water surface [0..1] by sampling its
		// loaded TESObjectLAND height grid (65 uniform samples out of 1156 -> ~0.1 us/cell, zero external assets).
		// Runtime-verified in FO4 AE 1.11.240: heightExtends=(minWorldZ, maxWorldZ), baseHeight=0.5*(min+max),
		// and heights[i] stores vertex Z relative to baseHeight (worldZ = heights[i] + baseHeight).
		float EstimateCellWaterFraction(const RE::TESObjectCELL& a_cell, float a_waterZ) noexcept
		{
			if (!std::isfinite(a_waterZ) || a_waterZ <= -1.0e6f)
				return 0.0f;
			const auto* land = a_cell.cellLand;
			if (!land)
				return 1.0f;  // Pure deep ocean cells with no LAND record sit at defaultLand (0 < 450) -> 100% open water.
			const auto* landData = land->loadedData;
			if (!landData)
				return 0.0f;  // LAND record exists but is still streaming in; stay conservative dry until attached.

			// Fast-path using cached world-space cell heightExtends (minWorldZ, maxWorldZ).
			if (landData->heightExtends.y < a_waterZ)
				return 1.0f;
			if (landData->heightExtends.x >= a_waterZ)
				return 0.0f;

			const float relWaterZ = a_waterZ - landData->baseHeight;
			std::uint32_t wet = 0u;
			std::uint32_t total = 0u;
			for (std::size_t i = 0; i < 1156; i += 18) {
				if (landData->heights[i] < relWaterZ)
					++wet;
				++total;
			}
			return total > 0u ? static_cast<float>(wet) / static_cast<float>(total) : 0.0f;
		}

		// Compute physical open-sea wind fetch exposure [0..1] strictly over the engine's actually loaded
		// gridCells centered on (tes->currentGridX, tes->currentGridY) — never shifted by freecam or camera
		// offset, and never counting unloaded slots as dry land (prevents freecam/beach-edge ocean false-zeroes).
		float ComputeOpenSeaFetch(
			const std::array<float, 25>& a_waterFrac,
			const std::array<bool, 25>& a_loaded,
			float& a_outAvgWater,
			std::array<float, 4>& a_outEdges) noexcept
		{
			float avgSum = 0.0f;
			std::uint32_t avgCount = 0u;
			for (std::size_t i = 0; i < 25; ++i) {
				if (a_loaded[i]) {
					avgSum += a_waterFrac[i];
					++avgCount;
				}
			}
			const float avgWater = avgCount > 0u ? (avgSum / static_cast<float>(avgCount)) : 0.0f;

			auto edgeAvg = [&](std::size_t a_start, std::size_t a_step) {
				float s = 0.0f;
				std::uint32_t c = 0u;
				for (std::size_t i = 0; i < 5; ++i) {
					const std::size_t idx = a_start + i * a_step;
					if (a_loaded[idx]) {
						s += a_waterFrac[idx];
						++c;
					}
				}
				return c > 0u ? (s / static_cast<float>(c)) : 0.0f;
			};
			std::array<float, 4> edges{
				edgeAvg(0, 1),   // south
				edgeAvg(20, 1),  // north
				edgeAvg(0, 5),   // west
				edgeAvg(4, 5)    // east
			};
			std::sort(edges.begin(), edges.end(), std::greater<float>{});

			a_outAvgWater = avgWater;
			a_outEdges = edges;

			const float edgeScore = std::clamp((edges[0] - 0.82f) / 0.14f, 0.0f, 1.0f);
			const float secondScore = std::clamp((edges[1] - 0.44f) / 0.16f, 0.0f, 1.0f);
			const float areaScore = std::clamp((avgWater - 0.46f) / 0.12f, 0.0f, 1.0f);
			return edgeScore * secondScore * areaScore;
		}

		bool IsOpenOceanWater(const RE::TESObjectCELL& a_cell) noexcept
		{
			if (a_cell.IsInterior())
				return false;
			const auto* water = a_cell.GetWaterType();
			// Verified against Fallout4.esm WATR DNAM: ExtOceanWater has maxDepth=3007u (42.96 m) & silt=0.663;
			// every river, creek, lake, marsh, and interior pool has maxDepth <= 1739u or silt >= 0.80.
			return water && water->data.maxDepth > 1800.0f && water->data.siltAmount < 0.80f;
		}

		DirectX::XMFLOAT4 CellWaterData(
			const RE::TESObjectCELL& a_cell, const RE::Sky* a_sky, float a_originZ)
		{
			DirectX::XMFLOAT4 data{ 1, 1, 1, kNoWaterHeight };
			if (const auto* water = a_cell.GetWaterType()) {
				const auto shallow = water->data.shallowWaterColor;
				const auto deep = water->data.deepWaterColor;
				data.x = WaterColorChannel(shallow, deep, 0);
				data.y = WaterColorChannel(shallow, deep, 8);
				data.z = WaterColorChannel(shallow, deep, 16);
			}
			if (a_sky) {
				const auto& multiplier = a_sky->skyColor[kWaterMultiplierColor];
				data.x *= multiplier.r;
				data.y *= multiplier.g;
				data.z *= multiplier.b;
			}
			data.w = RelativeWaterHeight(a_cell.GetExteriorWaterHeight(), a_originZ);
			return data;
		}
	}

	WaterDataStatus GetWaterDataStatus() noexcept
	{
		return { waterCells.load(std::memory_order_relaxed), cameraCellHeight.load(std::memory_order_relaxed) };
	}

	void FillWaterData(
		std::array<DirectX::XMFLOAT4, 25>& a_data,
		float& a_systemHeight,
		std::uint32_t& a_oceanMask,
		float& a_openSeaFetch,
		const DirectX::XMFLOAT3& a_cameraOrigin)
	{
		a_data.fill({ 1, 1, 1, kNoWaterHeight });
		a_systemHeight = kNoWaterHeight;
		a_oceanMask = 0u;
		a_openSeaFetch = 0.0f;
		waterCells.store(0, std::memory_order_relaxed);
		cameraCellHeight.store(kNoWaterHeight, std::memory_order_relaxed);
		const auto* tes = RE::TES::GetSingleton();
		if (!tes)
			return;
		if (tes->interiorCell) {
			a_data.fill(CellWaterData(*tes->interiorCell, tes->sky, a_cameraOrigin.z));
			return;
		}
		const auto* grid = tes->gridCells;
		if (!grid)
			return;

		std::array<float, 25> gridWaterFrac{};
		std::array<bool, 25> gridLoaded{};
		gridWaterFrac.fill(0.0f);
		gridLoaded.fill(false);
		const std::int32_t gridCenterX = tes->currentGridX;
		const std::int32_t gridCenterY = tes->currentGridY;
		bool gridHasOcean = false;
		std::uint32_t count = 0;
		// FO4: loaded-cell coordinates reproduce upstream's eye-centred 4096-unit queries.
		for (std::uint32_t x = 0; x < grid->dimension; ++x) {
			for (std::uint32_t y = 0; y < grid->dimension; ++y) {
				const auto* cell = grid->GetCell(x, y);
				const auto* coordinates = cell ? cell->GetCoordinates() : nullptr;
				if (!coordinates)
					continue;

				const bool oceanType = IsOpenOceanWater(*cell);
				const float cellWaterZ = cell->GetExteriorWaterHeight();
				const bool hasWaterPlane = std::isfinite(cellWaterZ) && cellWaterZ != kNoWaterHeight;

				// Populate player-grid-centered 5x5 table for regional open-sea fetch (immune to freecam offset).
				const std::int32_t gx = coordinates->cellX - gridCenterX + 2;
				const std::int32_t gy = coordinates->cellY - gridCenterY + 2;
				if (gx >= 0 && gx < 5 && gy >= 0 && gy < 5) {
					const auto gidx = static_cast<std::size_t>(gx + gy * 5);
					gridLoaded[gidx] = true;
					if (hasWaterPlane && oceanType) {
						gridHasOcean = true;
						gridWaterFrac[gidx] = EstimateCellWaterFraction(*cell, cellWaterZ);
					}
				}

				const auto tile = WaterTileIndex(
					coordinates->cellX, coordinates->cellY, a_cameraOrigin.x, a_cameraOrigin.y);
				if (tile < 0)
					continue;
				auto& data = a_data[static_cast<std::size_t>(tile)];
				data = CellWaterData(*cell, tes->sky, a_cameraOrigin.z);
				if (data.w != kNoWaterHeight) {
					++count;
					if (oceanType) {
						a_oceanMask |= (1u << static_cast<std::uint32_t>(tile));
					}
					if (tile == 12) {
						// FO4: publish the camera cell plane without inventing mesh intersections.
						a_systemHeight = data.w;
						cameraCellHeight.store(data.w + a_cameraOrigin.z, std::memory_order_relaxed);
					}
				}
			}
		}

		float avgWater = 0.0f;
		std::array<float, 4> edges{};
		const float targetFetch = gridHasOcean ? ComputeOpenSeaFetch(gridWaterFrac, gridLoaded, avgWater, edges) : 0.0f;
		static float smoothedFetch = -1.0f;
		static std::int32_t lastGridX = INT32_MIN;
		static std::int32_t lastGridY = INT32_MIN;
		const bool gridJumped = (smoothedFetch < 0.0f) || (std::abs(gridCenterX - lastGridX) > 1) || (std::abs(gridCenterY - lastGridY) > 1);
		smoothedFetch = gridJumped ? targetFetch : (smoothedFetch + (targetFetch - smoothedFetch) * 0.08f);
		a_openSeaFetch = (gridHasOcean || a_oceanMask != 0u) ? smoothedFetch : 0.0f;

		if (gridHasOcean && (gridCenterX != lastGridX || gridCenterY != lastGridY)) {
			const auto camCellX = static_cast<std::int32_t>(std::floor(a_cameraOrigin.x / 4096.0f));
			const auto camCellY = static_cast<std::int32_t>(std::floor(a_cameraOrigin.y / 4096.0f));
			L->info(
				"WaterFetch grid=({},{}) cam=({},{}) oceanMask=0x{:07x} avg={:.2f} edges=({:.2f},{:.2f},{:.2f},{:.2f}) target={:.3f} smooth={:.3f}",
				gridCenterX, gridCenterY, camCellX, camCellY, a_oceanMask, avgWater, edges[0], edges[1], edges[2], edges[3], targetFetch, a_openSeaFetch);
		}
		lastGridX = gridCenterX;
		lastGridY = gridCenterY;
		waterCells.store(count, std::memory_order_relaxed);
	}
}
