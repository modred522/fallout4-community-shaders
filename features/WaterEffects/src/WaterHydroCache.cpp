#include "WaterHydroCache.h"

#include "Log.h"
#include "Plugin.h"
#include "RE/T/TESDataHandler.h"
#include "RE/T/TESForm.h"
#include "RE/T/TESWaterForm.h"
#include "Render/TerrainWater.h"
#include "Utils/WinApi.h"
#include "World/Water.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <numbers>
#include <queue>
#include <winrt/base.h>

namespace cs::features::water_effects
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.watereffects.hydro");

		constexpr float kMaxValidHeight = 50000.0f;
		constexpr std::uint32_t kCacheMagic = 0x31434857u;  // "WHC1"
		constexpr std::uint32_t kCacheVersion = 1u;

		struct HydroFileHeader
		{
			std::uint32_t magic = kCacheMagic;
			std::uint32_t version = kCacheVersion;
			std::int32_t minX = 0;
			std::int32_t maxX = -1;
			std::int32_t minY = 0;
			std::int32_t maxY = -1;
			std::int32_t width = 0;
			std::int32_t height = 0;
		};
		static_assert(sizeof(HydroFileHeader) == 32);

		bool IsValidHeight(float a_z) noexcept
		{
			return std::isfinite(a_z) && std::fabs(a_z) < kMaxValidHeight;
		}

		float Smoothstep(float a_edge0, float a_edge1, float a_x) noexcept
		{
			const float t = std::clamp((a_x - a_edge0) / (a_edge1 - a_edge0), 0.0f, 1.0f);
			return t * t * (3.0f - 2.0f * t);
		}

		bool AccessHashFile(const std::filesystem::path& a_path, std::uint64_t& a_hash, bool a_write)
		{
			constexpr int kRetries = 3;
			for (int attempt = 0; attempt < kRetries; ++attempt) {
				winrt::file_handle handle{ CreateFileW(a_path.c_str(), a_write ? GENERIC_WRITE : GENERIC_READ,
					FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
					a_write ? CREATE_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr) };
				if (handle) {
					DWORD bytes = 0;
					return (a_write ? WriteFile(handle.get(), &a_hash, sizeof(a_hash), &bytes, nullptr) :
									  ReadFile(handle.get(), &a_hash, sizeof(a_hash), &bytes, nullptr)) &&
					       bytes == sizeof(a_hash);
				}
				const auto err = GetLastError();
				if (!a_write && (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND))
					return false;
				if ((err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION) && attempt + 1 < kRetries) {
					Sleep(50);
					continue;
				}
				return false;
			}
			return false;
		}

		std::vector<RE::TESWorldSpace*> CollectValidWorldSpaces()
		{
			std::vector<RE::TESWorldSpace*> worlds;
			auto* handler = RE::TESDataHandler::GetSingleton();
			if (!handler)
				return worlds;
			for (auto* world : handler->GetFormArray<RE::TESWorldSpace>()) {
				auto* root = const_cast<RE::TESWorldSpace*>(WaterHydroCache::RootWorld(world));
				if (root && root->worldWater && std::ranges::find(worlds, root) == worlds.end())
					worlds.push_back(root);
			}
			return worlds;
		}

		struct RawCellSample
		{
			bool present = false;
			bool oceanForm = false;
			float waterZ = 0.0f;
			float meanLandZ = 0.0f;
			float wetFrac = 0.0f;
		};
	}

	const RE::TESWorldSpace* WaterHydroCache::RootWorld(const RE::TESWorldSpace* a_world) noexcept
	{
		while (a_world && a_world->parentWorld &&
			   a_world->parentUseFlags.all(RE::TESWorldSpace::PARENT_USE_FLAG::kWater)) {
			a_world = a_world->parentWorld;
		}
		return a_world;
	}

	std::filesystem::path WaterHydroCache::CacheDirectory()
	{
		return std::filesystem::path("Data/F4SE/Plugins/FO4CommunityShaders/WaterEffects");
	}

	std::uint64_t WaterHydroCache::ComputeLoadOrderHash()
	{
		std::uint64_t hash = 14695981039346656037ull;
		const auto addBytes = [&](const void* a_data, std::size_t a_len) {
			const auto* bytes = static_cast<const unsigned char*>(a_data);
			for (std::size_t i = 0; i < a_len; ++i) {
				hash ^= bytes[i];
				hash *= 1099511628211ull;
			}
		};
		const auto add = [&](std::string_view a_text) {
			addBytes(a_text.data(), a_text.size());
		};
		// Hash plugin filename + file size + last_write_time under Data/ so in-place plugin edits invalidate cache (P2-15).
		const auto addPlugin = [&](const RE::TESFile* a_file) {
			if (!a_file)
				return;
			const auto name = a_file->GetFilename();
			add(name);
			std::error_code ec;
			const auto fullPath = std::filesystem::path("Data") / name;
			const auto size = std::filesystem::file_size(fullPath, ec);
			if (!ec) {
				addBytes(&size, sizeof(size));
			}
			const auto mtime = std::filesystem::last_write_time(fullPath, ec);
			if (!ec) {
				const auto ticks = mtime.time_since_epoch().count();
				addBytes(&ticks, sizeof(ticks));
			}
		};
		auto* handler = RE::TESDataHandler::GetSingleton();
		if (handler) {
			for (const auto* file : handler->compiledFileCollection.files)
				addPlugin(file);
			for (const auto* file : handler->compiledFileCollection.smallFiles)
				addPlugin(file);
		}
		add(Plugin::VERSION.string());
		add("WHC1");
		return hash;
	}

	bool WaterHydroCache::LoadOrderMatches(std::uint64_t a_hash)
	{
		const auto hashPath = CacheDirectory() / "HydroLoadOrder.hash";
		std::uint64_t prev = 0;
		return AccessHashFile(hashPath, prev, false) && prev == a_hash;
	}

	void WaterHydroCache::WriteLoadOrderHash(std::uint64_t a_hash)
	{
		std::error_code ec;
		std::filesystem::create_directories(CacheDirectory(), ec);
		const auto hashPath = CacheDirectory() / "HydroLoadOrder.hash";
		(void)AccessHashFile(hashPath, a_hash, true);
	}

	bool WaterHydroCache::ReadWorldFile(const std::string& a_editorId, HydroWorldGrid& a_out)
	{
		const auto path = CacheDirectory() / (a_editorId + "_hydro.whc");
		std::ifstream in(path, std::ios::binary);
		if (!in)
			return false;
		HydroFileHeader hdr{};
		if (!in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr)))
			return false;
		if (hdr.magic != kCacheMagic || hdr.version != kCacheVersion ||
			hdr.width <= 0 || hdr.height <= 0 || hdr.width > 512 || hdr.height > 512 ||
			hdr.maxX - hdr.minX + 1 != hdr.width || hdr.maxY - hdr.minY + 1 != hdr.height) {
			return false;
		}
		const auto count = static_cast<std::size_t>(hdr.width) * static_cast<std::size_t>(hdr.height);
		std::error_code ec;
		const auto fileBytes = std::filesystem::file_size(path, ec);
		if (ec || fileBytes != sizeof(HydroFileHeader) + count * sizeof(HydroCellRecord))
			return false;
		a_out.minX = hdr.minX;
		a_out.maxX = hdr.maxX;
		a_out.minY = hdr.minY;
		a_out.maxY = hdr.maxY;
		a_out.width = hdr.width;
		a_out.height = hdr.height;
		a_out.cells.resize(count);
		return static_cast<bool>(in.read(reinterpret_cast<char*>(a_out.cells.data()), count * sizeof(HydroCellRecord)));
	}

	bool WaterHydroCache::WriteWorldFile(const std::string& a_editorId, const HydroWorldGrid& a_grid)
	{
		std::error_code ec;
		std::filesystem::create_directories(CacheDirectory(), ec);
		HydroFileHeader hdr{};
		hdr.minX = a_grid.minX;
		hdr.maxX = a_grid.maxX;
		hdr.minY = a_grid.minY;
		hdr.maxY = a_grid.maxY;
		hdr.width = a_grid.width;
		hdr.height = a_grid.height;
		std::ofstream out(CacheDirectory() / (a_editorId + "_hydro.whc"), std::ios::binary | std::ios::trunc);
		if (!out)
			return false;
		out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
		out.write(reinterpret_cast<const char*>(a_grid.cells.data()), a_grid.cells.size() * sizeof(HydroCellRecord));
		return out.good();
	}

	std::shared_ptr<HydroWorldGrid> WaterHydroCache::BuildWorldGrid(RE::TESWorldSpace* a_world, const std::string& a_editorId)
	{
		const auto minC = a_world->minimumCoords;
		const auto maxC = a_world->maximumCoords;
		if (!std::isfinite(minC.x) || !std::isfinite(minC.y) || !std::isfinite(maxC.x) || !std::isfinite(maxC.y) ||
			std::fabs(minC.x) > 2097152.0f || std::fabs(minC.y) > 2097152.0f ||
			std::fabs(maxC.x) > 2097152.0f || std::fabs(maxC.y) > 2097152.0f) {
			return nullptr;
		}
		const std::int32_t minX = static_cast<std::int32_t>(std::floor(minC.x / 4096.0f));
		const std::int32_t minY = static_cast<std::int32_t>(std::floor(minC.y / 4096.0f));
		const std::int32_t maxX = static_cast<std::int32_t>(std::floor(maxC.x / 4096.0f)) - 1;
		const std::int32_t maxY = static_cast<std::int32_t>(std::floor(maxC.y / 4096.0f)) - 1;
		const std::int32_t width = maxX - minX + 1;
		const std::int32_t height = maxY - minY + 1;
		if (width <= 0 || height <= 0 || width > 512 || height > 512)
			return nullptr;

		const auto t0 = std::chrono::steady_clock::now();
		const auto count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
		std::vector<RawCellSample> raw(count);

		const float defaultWaterZ = IsValidHeight(a_world->defaultWaterHeight) ? a_world->defaultWaterHeight : 0.0f;
		const float defaultLandZ = IsValidHeight(a_world->defaultLandHeight) ? a_world->defaultLandHeight : -1000.0f;
		const bool defaultWorldOcean = engine::IsOpenOceanWaterForm(a_world->worldWater);

		std::unordered_map<RE::TESFormID, bool> oceanFormCache;
		auto isOceanFormId = [&](RE::TESFormID a_id) -> bool {
			if (a_id == 0u)
				return defaultWorldOcean;
			auto [it, inserted] = oceanFormCache.emplace(a_id, false);
			if (inserted) {
				const auto* wf = RE::TESForm::GetFormByID<RE::TESWaterForm>(a_id);
				it->second = wf ? engine::IsOpenOceanWaterForm(wf) : defaultWorldOcean;
			}
			return it->second;
		};

		engine::water::CellReader reader;
		std::uint32_t presentCells = 0u;
		std::uint32_t wetCells = 0u;
		for (std::int32_t y = minY; y <= maxY; ++y) {
			for (std::int32_t x = minX; x <= maxX; ++x) {
				RE::TESFormID formId = 0u;
				float waterZ = 0.0f;
				float minLand = 0.0f;
				float meanLand = 0.0f;
				float wetFrac = 0.0f;
				if (!reader.ReadWaterHydro(a_world, x, y, formId, waterZ, minLand, meanLand, wetFrac))
					continue;
				auto& cell = raw[static_cast<std::size_t>(y - minY) * static_cast<std::size_t>(width) +
								 static_cast<std::size_t>(x - minX)];
				cell.present = true;
				cell.waterZ = IsValidHeight(waterZ) ? waterZ : defaultWaterZ;
				cell.meanLandZ = IsValidHeight(meanLand) ? meanLand : defaultLandZ;
				cell.wetFrac = (IsValidHeight(waterZ) && IsValidHeight(minLand) && waterZ > minLand) ?
				                   std::clamp(wetFrac, 0.0f, 1.0f) :
				                   0.0f;
				cell.oceanForm = (cell.wetFrac > 0.01f) && isOceanFormId(formId);
				++presentCells;
				if (cell.wetFrac > 0.01f)
					++wetCells;
			}
		}

		auto idxOf = [&](std::int32_t a_lx, std::int32_t a_ly) -> std::size_t {
			return static_cast<std::size_t>(a_ly) * static_cast<std::size_t>(width) + static_cast<std::size_t>(a_lx);
		};

		// 1. 16-ray open-sea fetch exposure heuristic (top-4 widest rays -> 90 deg sector; empirical estimate).
		constexpr int kNumRays = 16;
		constexpr float kMaxRayCells = 48.0f;  // ~2.81 km open water
		std::array<float, kNumRays> rayDx{};
		std::array<float, kNumRays> rayDy{};
		for (int k = 0; k < kNumRays; ++k) {
			const float ang = static_cast<float>(k) * (2.0f * std::numbers::pi_v<float> / static_cast<float>(kNumRays));
			rayDx[k] = std::cos(ang);
			rayDy[k] = std::sin(ang);
		}

		std::vector<float> fetchF(count, 0.0f);
		for (std::int32_t ly = 0; ly < height; ++ly) {
			for (std::int32_t lx = 0; lx < width; ++lx) {
				const auto& c = raw[idxOf(lx, ly)];
				if (!c.present || !c.oceanForm || c.wetFrac <= 0.01f)
					continue;

				std::array<float, kNumRays> rayDist{};
				for (int k = 0; k < kNumRays; ++k) {
					float dist = 0.0f;
					bool prevDeepSea = (c.wetFrac >= 0.70f);
					for (int step = 1; step <= static_cast<int>(kMaxRayCells * 2.0f); ++step) {
						const float d = static_cast<float>(step) * 0.5f;
						const auto sx = static_cast<std::int32_t>(std::floor(static_cast<float>(lx) + 0.5f + rayDx[k] * d));
						const auto sy = static_cast<std::int32_t>(std::floor(static_cast<float>(ly) + 0.5f + rayDy[k] * d));
						if (sx < 0 || sx >= width || sy < 0 || sy >= height) {
							// Stepping off the authored map boundary from open ocean continues to the horizon.
							if (prevDeepSea)
								dist = kMaxRayCells;
							break;
						}
						const auto& sc = raw[idxOf(sx, sy)];
						if (!sc.present) {
							if (prevDeepSea)
								dist = kMaxRayCells;
							break;
						}
						// Navigable open-ocean water cell: ocean WATR with >= 35% submerged terrain.
						// Allow first 1.0 cell from a coastal beach cell (wetFrac 0.01..0.35) to step seaward.
						const bool navigable = sc.oceanForm && sc.wetFrac >= 0.35f;
						if (!navigable) {
							if (step <= 2 && sc.oceanForm && sc.wetFrac > 0.01f) {
								dist = d;
								continue;
							}
							break;
						}
						dist = d;
						prevDeepSea = (sc.wetFrac >= 0.70f);
					}
					rayDist[k] = dist;
				}

				std::sort(rayDist.begin(), rayDist.end(), std::greater<float>{});
				// Top 4 widest rays = 90-degree open-sea fetch sector; r[3] rejects narrow river corridors.
				const float broadFetch = 0.25f * (rayDist[0] + rayDist[1] + rayDist[2] + rayDist[3]);
				const float sectorWidth = rayDist[3];
				fetchF[idxOf(lx, ly)] = Smoothstep(4.5f, 11.5f, broadFetch) * Smoothstep(3.0f, 8.5f, sectorWidth);
			}
		}

		// 1-ring coastal propagation so shallow beach-edge cells directly facing open ocean inherit full coastal fetch
		// without bleeding upstream into narrow land-enclosed rivers.
		std::vector<float> fetchSmooth = fetchF;
		for (std::int32_t ly = 0; ly < height; ++ly) {
			for (std::int32_t lx = 0; lx < width; ++lx) {
				const auto idx = idxOf(lx, ly);
				const auto& c = raw[idx];
				if (!c.present || !c.oceanForm || c.wetFrac <= 0.01f)
					continue;
				float bestNb = 0.0f;
				for (int dy = -1; dy <= 1; ++dy) {
					for (int dx = -1; dx <= 1; ++dx) {
						if (dx == 0 && dy == 0)
							continue;
						const std::int32_t nx = lx + dx;
						const std::int32_t ny = ly + dy;
						if (nx >= 0 && nx < width && ny >= 0 && ny < height) {
							const float nf = fetchF[idxOf(nx, ny)];
							if (nf >= 0.50f)
								bestNb = std::max(bestNb, nf);
						}
					}
				}
				fetchSmooth[idx] = std::max(fetchF[idx], bestNb * 0.92f);
			}
		}

		// 2. Global geodesic Dijkstra distance-to-sea through connected wet cells (solves flat tidal rivers
		//    like the Charles River so -grad(seaDist) points strictly downstream toward Boston Harbor).
		constexpr float kInfDist = 1.0e9f;
		std::vector<float> seaDist(count, kInfDist);
		struct HeapNode
		{
			float d;
			std::int32_t lx;
			std::int32_t ly;
			bool operator>(const HeapNode& a_rhs) const noexcept { return d > a_rhs.d; }
		};
		std::priority_queue<HeapNode, std::vector<HeapNode>, std::greater<HeapNode>> pq;
		for (std::int32_t ly = 0; ly < height; ++ly) {
			for (std::int32_t lx = 0; lx < width; ++lx) {
				const auto idx = idxOf(lx, ly);
				if (fetchSmooth[idx] >= 0.70f && raw[idx].wetFrac >= 0.25f) {
					seaDist[idx] = 0.0f;
					pq.push({ 0.0f, lx, ly });
				}
			}
		}
		constexpr int kNbDx[8]{ -1, 0, 1, -1, 1, -1, 0, 1 };
		constexpr int kNbDy[8]{ -1, -1, -1, 0, 0, 1, 1, 1 };
		constexpr float kNbLen[8]{ 1.41421356f, 1.0f, 1.41421356f, 1.0f, 1.0f, 1.41421356f, 1.0f, 1.41421356f };
		while (!pq.empty()) {
			const auto cur = pq.top();
			pq.pop();
			const auto cIdx = idxOf(cur.lx, cur.ly);
			if (cur.d > seaDist[cIdx] + 1e-4f)
				continue;
			for (int k = 0; k < 8; ++k) {
				const std::int32_t nx = cur.lx + kNbDx[k];
				const std::int32_t ny = cur.ly + kNbDy[k];
				if (nx < 0 || nx >= width || ny < 0 || ny >= height)
					continue;
				const auto nIdx = idxOf(nx, ny);
				const auto& nc = raw[nIdx];
				if (!nc.present || nc.wetFrac <= 0.01f)
					continue;
				// Prefer channel center (higher wetFrac) slightly so shortest paths trace river thalwegs.
				const float stepCost = kNbLen[k] * (1.0f + 0.35f * (1.0f - nc.wetFrac));
				const float nd = cur.d + stepCost;
				if (nd < seaDist[nIdx]) {
					seaDist[nIdx] = nd;
					pq.push({ nd, nx, ny });
				}
			}
		}

		// 3. Smoothed macro valley elevation field (solves upland creeks/streams disconnected from the sea).
		std::vector<float> elevA(count, defaultLandZ);
		std::vector<float> elevB(count, defaultLandZ);
		for (std::size_t i = 0; i < count; ++i) {
			if (raw[i].present) {
				elevA[i] = (raw[i].wetFrac > 0.01f) ? raw[i].waterZ : raw[i].meanLandZ;
			}
		}
		constexpr float kGauss5[5]{ 1.0f / 16.0f, 4.0f / 16.0f, 6.0f / 16.0f, 4.0f / 16.0f, 1.0f / 16.0f };
		for (int iter = 0; iter < 4; ++iter) {
			for (std::int32_t ly = 0; ly < height; ++ly) {
				for (std::int32_t lx = 0; lx < width; ++lx) {
					float sum = 0.0f;
					for (int k = -2; k <= 2; ++k) {
						const auto sx = std::clamp(lx + k, 0, width - 1);
						sum += elevA[idxOf(sx, ly)] * kGauss5[k + 2];
					}
					elevB[idxOf(lx, ly)] = sum;
				}
			}
			for (std::int32_t ly = 0; ly < height; ++ly) {
				for (std::int32_t lx = 0; lx < width; ++lx) {
					float sum = 0.0f;
					for (int k = -2; k <= 2; ++k) {
						const auto sy = std::clamp(ly + k, 0, height - 1);
						sum += elevB[idxOf(lx, sy)] * kGauss5[k + 2];
					}
					elevA[idxOf(lx, ly)] = sum;
				}
			}
		}

		// 4. Unified downstream unit direction field (geodesic-to-sea + upland valley slope).
		std::vector<float> dirX(count, 0.0f);
		std::vector<float> dirY(count, 0.0f);
		for (std::int32_t ly = 0; ly < height; ++ly) {
			for (std::int32_t lx = 0; lx < width; ++lx) {
				const auto idx = idxOf(lx, ly);
				const auto& c = raw[idx];
				if (!c.present)
					continue;

				// Valley downhill gradient (-grad elevA)
				const auto xm = std::max(lx - 1, 0);
				const auto xp = std::min(lx + 1, width - 1);
				const auto ym = std::max(ly - 1, 0);
				const auto yp = std::min(ly + 1, height - 1);
				float vx = -(elevA[idxOf(xp, ly)] - elevA[idxOf(xm, ly)]);
				float vy = -(elevA[idxOf(lx, yp)] - elevA[idxOf(lx, ym)]);
				const float vLen = std::hypot(vx, vy);
				if (vLen > 1e-4f) {
					vx /= vLen;
					vy /= vLen;
				} else {
					vx = 0.0f;
					vy = 0.0f;
				}

				float fx = vx;
				float fy = vy;
				if (seaDist[idx] < kInfDist * 0.5f && seaDist[idx] > 0.25f) {
					// Weighted neighbor gradient of geodesic seaDist across reached wet neighbors.
					float gx = 0.0f;
					float gy = 0.0f;
					for (int k = 0; k < 8; ++k) {
						const std::int32_t nx = lx + kNbDx[k];
						const std::int32_t ny = ly + kNbDy[k];
						if (nx < 0 || nx >= width || ny < 0 || ny >= height)
							continue;
						const float nd = seaDist[idxOf(nx, ny)];
						if (nd >= kInfDist * 0.5f)
							continue;
						const float diff = seaDist[idx] - nd;  // positive toward sea
						const float invL = 1.0f / kNbLen[k];
						gx += static_cast<float>(kNbDx[k]) * invL * diff;
						gy += static_cast<float>(kNbDy[k]) * invL * diff;
					}
					const float gLen = std::hypot(gx, gy);
					if (gLen > 1e-4f) {
						gx /= gLen;
						gy /= gLen;
						const float uplandW = Smoothstep(25.0f, 140.0f, c.waterZ - defaultWaterZ) * 0.35f;
						fx = gx * (1.0f - uplandW) + vx * uplandW;
						fy = gy * (1.0f - uplandW) + vy * uplandW;
					}
				}
				const float fLen = std::hypot(fx, fy);
				if (fLen > 1e-4f) {
					dirX[idx] = fx / fLen;
					dirY[idx] = fy / fLen;
				}
			}
		}

		// 2-pass wet-weighted directional smoothing so river bends transition cleanly across cells.
		std::vector<float> tmpX = dirX;
		std::vector<float> tmpY = dirY;
		for (int iter = 0; iter < 2; ++iter) {
			for (std::int32_t ly = 0; ly < height; ++ly) {
				for (std::int32_t lx = 0; lx < width; ++lx) {
					const auto idx = idxOf(lx, ly);
					if (raw[idx].wetFrac <= 0.01f)
						continue;
					float sx = dirX[idx] * 2.0f;
					float sy = dirY[idx] * 2.0f;
					for (int dy = -1; dy <= 1; ++dy) {
						for (int dx = -1; dx <= 1; ++dx) {
							if (dx == 0 && dy == 0)
								continue;
							const std::int32_t nx = lx + dx;
							const std::int32_t ny = ly + dy;
							if (nx < 0 || nx >= width || ny < 0 || ny >= height)
								continue;
							const auto nIdx = idxOf(nx, ny);
							if (raw[nIdx].wetFrac > 0.01f) {
								const float w = 0.4f + 0.6f * raw[nIdx].wetFrac;
								sx += dirX[nIdx] * w;
								sy += dirY[nIdx] * w;
							}
						}
					}
					const float len = std::hypot(sx, sy);
					if (len > 1e-4f) {
						tmpX[idx] = sx / len;
						tmpY[idx] = sy / len;
					}
				}
			}
			dirX.swap(tmpX);
			dirY.swap(tmpY);
		}

		// Pack final compact 4-byte records.
		auto grid = std::make_shared<HydroWorldGrid>();
		grid->minX = minX;
		grid->maxX = maxX;
		grid->minY = minY;
		grid->maxY = maxY;
		grid->width = width;
		grid->height = height;
		grid->cells.resize(count);
		std::uint32_t openSeaCells = 0u;
		for (std::size_t i = 0; i < count; ++i) {
			auto& rec = grid->cells[i];
			const float f = std::clamp(fetchSmooth[i], 0.0f, 1.0f);
			rec.openSeaFetch = static_cast<std::uint8_t>(std::lround(f * 255.0f));
			if (raw[i].wetFrac > 0.01f) {
				rec.waterClass = raw[i].oceanForm ? 1u : 2u;
				if (f >= 0.50f)
					++openSeaCells;
			} else {
				rec.waterClass = 0u;
			}
			rec.downstreamX = static_cast<std::int8_t>(std::clamp(static_cast<int>(std::lround(dirX[i] * 127.0f)), -127, 127));
			rec.downstreamY = static_cast<std::int8_t>(std::clamp(static_cast<int>(std::lround(dirY[i] * 127.0f)), -127, 127));
		}

		const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
		L->info("WaterHydroCache: built '{}' [{}..{}, {}..{}] ({}x{}, present={}, wet={}, openSea={}) in {:.1f} ms.",
			a_editorId, minX, maxX, minY, maxY, width, height, presentCells, wetCells, openSeaCells, ms);

		return grid;
	}

	void WaterHydroCache::InitializeAtDataLoaded()
	{
		const std::uint64_t currentHash = ComputeLoadOrderHash();
		const bool rebuild = !LoadOrderMatches(currentHash);
		auto worlds = std::make_shared<WorldMap>();
		std::uint32_t loadedCount = 0u;
		std::uint32_t builtCount = 0u;
		bool allWritesOk = true;

		for (auto* world : CollectValidWorldSpaces()) {
			const char* idPtr = world->editorID.c_str();
			if (!idPtr || !*idPtr)
				continue;
			const std::string editorId(idPtr);
			if (!rebuild) {
				auto cached = std::make_shared<HydroWorldGrid>();
				if (ReadWorldFile(editorId, *cached)) {
					worlds->emplace(editorId, std::move(cached));
					++loadedCount;
					continue;
				}
			}
			if (auto built = BuildWorldGrid(world, editorId)) {
				if (!WriteWorldFile(editorId, *built)) {
					allWritesOk = false;
				}
				worlds->emplace(editorId, std::move(built));
				++builtCount;
			}
		}

		// Commit the load-order hash ONLY after all worldspaces have finished rebuilding and writing cleanly (P2-15).
		if (rebuild && allWritesOk) {
			WriteLoadOrderHash(currentHash);
		}

		_worlds.store(std::move(worlds), std::memory_order_release);
		_ready.store(true, std::memory_order_release);
		L->info("WaterHydroCache ready: {} loaded from disk, {} built fresh.", loadedCount, builtCount);
	}

	std::shared_ptr<const HydroWorldGrid> WaterHydroCache::GetWorldGrid(const RE::TESWorldSpace* a_world) const
	{
		const auto* root = RootWorld(a_world);
		if (!root || !root->editorID.c_str() || !*root->editorID.c_str())
			return nullptr;
		const auto map = _worlds.load(std::memory_order_acquire);
		if (!map)
			return nullptr;
		const auto it = map->find(root->editorID.c_str());
		return it != map->end() ? it->second : nullptr;
	}
}
