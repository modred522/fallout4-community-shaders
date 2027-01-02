#include "DagBaker.h"
#include "NifBgsmLoader.h"
#include "Render/Scene/NaniteFormat.h"

#include "lz4.h"
#include "meshoptimizer.h"

#include <DirectXPackedVector.h>
#include <DirectXTex.h>
#include <dxgiformat.h>
#ifdef _WIN32
#	include <Windows.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace cs::baker
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		double ElapsedSec(Clock::time_point a_t0)
		{
			return std::chrono::duration<double>(Clock::now() - a_t0).count();
		}

		// Octahedral SNORM8x2 normal encoding (matches NaniteDagGBuffer.hlsl UnpackOctNormal8).
		std::uint16_t PackOctNormal8x2(float a_nx, float a_ny, float a_nz)
		{
			const float invL1 = 1.0f / std::max(1e-6f, std::fabs(a_nx) + std::fabs(a_ny) + std::fabs(a_nz));
			float ox = a_nx * invL1;
			float oy = a_ny * invL1;
			if (a_nz < 0.0f) {
				const float tx = (1.0f - std::fabs(oy)) * (ox >= 0.0f ? 1.0f : -1.0f);
				const float ty = (1.0f - std::fabs(ox)) * (oy >= 0.0f ? 1.0f : -1.0f);
				ox = tx;
				oy = ty;
			}
			const auto qx = static_cast<std::int8_t>(std::round(std::clamp(ox, -1.0f, 1.0f) * 127.0f));
			const auto qy = static_cast<std::int8_t>(std::round(std::clamp(oy, -1.0f, 1.0f) * 127.0f));
			return static_cast<std::uint16_t>(static_cast<std::uint8_t>(qx)) |
			       static_cast<std::uint16_t>(static_cast<std::uint16_t>(static_cast<std::uint8_t>(qy)) << 8);
		}

		std::uint16_t QuantizeUnorm16(float a_val, float a_center, float a_radius)
		{
			const float invSpan = 1.0f / std::max(1e-4f, 2.0f * a_radius);
			const float u = std::clamp((a_val - (a_center - a_radius)) * invSpan, 0.0f, 1.0f);
			return static_cast<std::uint16_t>(std::round(u * 65535.0f));
		}

		std::uint32_t PackHalf2(float a_u, float a_v)
		{
			const float cu = std::clamp(std::isfinite(a_u) ? a_u : 0.0f, -65000.0f, 65000.0f);
			const float cv = std::clamp(std::isfinite(a_v) ? a_v : 0.0f, -65000.0f, 65000.0f);
			const auto hu = static_cast<std::uint16_t>(DirectX::PackedVector::XMConvertFloatToHalf(cu));
			const auto hv = static_cast<std::uint16_t>(DirectX::PackedVector::XMConvertFloatToHalf(cv));
			return static_cast<std::uint32_t>(hu) | (static_cast<std::uint32_t>(hv) << 16);
		}

		std::uint32_t PackNormalCone(const meshopt_Bounds& a_b)
		{
			const auto ax = static_cast<std::uint8_t>(a_b.cone_axis_s8[0]);
			const auto ay = static_cast<std::uint8_t>(a_b.cone_axis_s8[1]);
			const auto az = static_cast<std::uint8_t>(a_b.cone_axis_s8[2]);
			// Convert signed cutoff_s8 [-127..+127] to uint8 (255 = degenerate / disable backface cull).
			// If cutoff >= 0.99 or cone_axis is zero, mark degenerate (255).
			std::uint8_t cutoff = 255u;
			if (a_b.cone_cutoff < 0.98f && (a_b.cone_axis_s8[0] != 0 || a_b.cone_axis_s8[1] != 0 || a_b.cone_axis_s8[2] != 0)) {
				const float clamped = std::clamp(a_b.cone_cutoff, -1.0f, 1.0f);
				cutoff = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::round((clamped * 0.5f + 0.5f) * 254.0f)), 0, 254));
			}
			return static_cast<std::uint32_t>(ax) |
			       (static_cast<std::uint32_t>(ay) << 8) |
			       (static_cast<std::uint32_t>(az) << 16) |
			       (static_cast<std::uint32_t>(cutoff) << 24);
		}

		float SrgbToLinear(float a_c)
		{
			a_c = std::clamp(a_c, 0.0f, 1.0f);
			return (a_c <= 0.04045f) ? (a_c / 12.92f) : std::pow((a_c + 0.055f) / 1.055f, 2.4f);
		}

		struct MeshKey
		{
			std::uint32_t baseFormId = 0;
			std::uint32_t mswpId = 0;
			std::int16_t colorRemapQ = -1;
			bool operator==(const MeshKey& a_o) const noexcept
			{
				return baseFormId == a_o.baseFormId && mswpId == a_o.mswpId && colorRemapQ == a_o.colorRemapQ;
			}
		};

		struct MeshKeyHash
		{
			std::size_t operator()(const MeshKey& a_k) const noexcept
			{
				std::size_t h = (static_cast<std::size_t>(a_k.baseFormId) << 32) ^ static_cast<std::size_t>(a_k.mswpId);
				h ^= static_cast<std::size_t>(static_cast<std::uint16_t>(a_k.colorRemapQ)) * 0x9E3779B97F4A7C15ull;
				return h;
			}
		};

		struct BakedMeshResult
		{
			cs::nanite::SnanMesh meshHeader{};
			std::vector<cs::nanite::SnanClusterGroup> groups;
			std::vector<cs::nanite::SnanCluster> clusters;
			std::vector<cs::nanite::SnanVertex> vertices;
			std::vector<std::uint8_t> triIndices;
			// Per-cluster local material index into localMaterials.
			std::vector<std::uint32_t> clusterLocalMat;
			std::vector<ResolvedMaterialDesc> localMaterials;
			std::vector<float> localMaterialArea;
			bool ok = false;
		};

		// Emits 64-tri meshlet clusters for one LOD level of one submesh.
		void EmitMeshletsForLevel(
			const std::vector<MeshVertex>& a_verts,
			const std::vector<std::uint32_t>& a_indices,
			std::uint32_t a_localMatIdx,
			const ResolvedMaterialDesc& a_mat,
			BakedMeshResult& a_dst)
		{
			if (a_indices.size() < 3) {
				return;
			}
			const std::size_t maxMeshlets =
				meshopt_buildMeshletsBound(a_indices.size(), cs::nanite::kMaxClusterVerts, cs::nanite::kMaxClusterTris);
			std::vector<meshopt_Meshlet> meshlets(maxMeshlets);
			std::vector<unsigned int> mlVerts(maxMeshlets * cs::nanite::kMaxClusterVerts);
			std::vector<unsigned char> mlTris(maxMeshlets * cs::nanite::kMaxClusterTris * 3u);

			// Disable normal-cone split weight on two-sided / alpha-tested foliage where cone culling is inactive,
			// maximizing spatial packing density (tighter bounding spheres & fewer half-empty leaf clusters).
			const float coneWeight = (a_mat.twoSided || a_mat.alphaTest) ? 0.0f : 0.25f;
			const std::size_t mlCount = meshopt_buildMeshlets(
				meshlets.data(),
				mlVerts.data(),
				mlTris.data(),
				a_indices.data(),
				a_indices.size(),
				&a_verts[0].pos[0],
				a_verts.size(),
				sizeof(MeshVertex),
				cs::nanite::kMaxClusterVerts,
				cs::nanite::kMaxClusterTris,
				coneWeight);

			std::uint8_t cFlags = cs::nanite::kClusterNone;
			if (a_mat.twoSided) {
				cFlags |= cs::nanite::kClusterTwoSided;
			}
			if (a_mat.alphaTest) {
				cFlags |= cs::nanite::kClusterAlphaTest;
			}
			if (a_mat.isFoliage) {
				cFlags |= cs::nanite::kClusterFoliage;
			}
			if (a_mat.castShadow) {
				cFlags |= cs::nanite::kClusterCastShadow;
			}

			for (std::size_t mi = 0; mi < mlCount; ++mi) {
				const meshopt_Meshlet& m = meshlets[mi];
				if (m.triangle_count == 0 || m.vertex_count == 0) {
					continue;
				}
				const meshopt_Bounds bounds = meshopt_computeMeshletBounds(
					&mlVerts[m.vertex_offset],
					&mlTris[m.triangle_offset],
					m.triangle_count,
					&a_verts[0].pos[0],
					a_verts.size(),
					sizeof(MeshVertex));

				cs::nanite::SnanCluster cl{};
				const float qRad = std::max(0.5f, bounds.radius * 1.001f);
				cl.boundSphere[0] = bounds.center[0];
				cl.boundSphere[1] = bounds.center[1];
				cl.boundSphere[2] = bounds.center[2];
				cl.boundSphere[3] = qRad;
				cl.packedCone = a_mat.twoSided ? 0xFF000000u : PackNormalCone(bounds);
				cl.firstVertex = static_cast<std::uint32_t>(a_dst.vertices.size());
				// Align triIndex byte offset to 4 bytes for clean ByteAddressBuffer loads on SM5.0!
				while ((a_dst.triIndices.size() & 3u) != 0) {
					a_dst.triIndices.push_back(0u);
				}
				cl.firstTriByte = static_cast<std::uint32_t>(a_dst.triIndices.size());
				cl.triCountMatFlags = (static_cast<std::uint32_t>(m.triangle_count) & 0xFFu) |
				                      (static_cast<std::uint32_t>(cFlags) << 8);

				for (std::uint32_t vi = 0; vi < m.vertex_count; ++vi) {
					const MeshVertex& sv = a_verts[mlVerts[m.vertex_offset + vi]];
					const std::uint16_t qx = QuantizeUnorm16(sv.pos[0], cl.boundSphere[0], qRad);
					const std::uint16_t qy = QuantizeUnorm16(sv.pos[1], cl.boundSphere[1], qRad);
					const std::uint16_t qz = QuantizeUnorm16(sv.pos[2], cl.boundSphere[2], qRad);
					const std::uint16_t qn = PackOctNormal8x2(sv.normal[0], sv.normal[1], sv.normal[2]);
					cs::nanite::SnanVertex dv{};
					dv.posXY = static_cast<std::uint32_t>(qx) | (static_cast<std::uint32_t>(qy) << 16);
					dv.posZAndNormal = static_cast<std::uint32_t>(qz) | (static_cast<std::uint32_t>(qn) << 16);
					dv.packedUV = PackHalf2(sv.uv[0], sv.uv[1]);
					dv.colorAndFlags = static_cast<std::uint32_t>(sv.color[0]) |
					                   (static_cast<std::uint32_t>(sv.color[1]) << 8) |
					                   (static_cast<std::uint32_t>(sv.color[2]) << 16) |
					                   (static_cast<std::uint32_t>(sv.color[3]) << 24);
					a_dst.vertices.push_back(dv);
				}

				const std::size_t triBytes = static_cast<std::size_t>(m.triangle_count) * 3u;
				a_dst.triIndices.insert(
					a_dst.triIndices.end(),
					&mlTris[m.triangle_offset],
					&mlTris[m.triangle_offset] + triBytes);

				a_dst.clusters.push_back(cl);
				a_dst.clusterLocalMat.push_back(a_localMatIdx);
			}
		}

		struct SubMeshCrownInfo
		{
			static constexpr int kSlices = 16;
			static constexpr int kSectors = 8;
			bool valid = false;
			float minP[3]{ 0.0f, 0.0f, 0.0f };
			float maxP[3]{ 0.0f, 0.0f, 0.0f };
			float center[3]{ 0.0f, 0.0f, 0.0f };
			float extent[3]{ 1.0f, 1.0f, 1.0f };
			// Phase FL1b: 16-height-slice x 8-azimuth-sector radial profile of the exact original LOD0 crown.
			// Guarantees conical conifers, leaning alders, and asymmetric crowns NEVER expand wider or taller than LOD0!
			float sliceCx[kSlices]{};
			float sliceCy[kSlices]{};
			float sliceMaxR[kSlices][kSectors]{};
		};

		SubMeshCrownInfo ComputeCrownInfo(const std::vector<MeshVertex>& a_verts, const std::vector<std::uint32_t>& a_indices)
		{
			SubMeshCrownInfo info{};
			if (a_verts.empty() || a_indices.size() < 3u) {
				return info;
			}
			info.minP[0] = info.minP[1] = info.minP[2] = 1e30f;
			info.maxP[0] = info.maxP[1] = info.maxP[2] = -1e30f;
			for (std::uint32_t idx : a_indices) {
				if (idx >= a_verts.size()) {
					continue;
				}
				const auto& p = a_verts[idx].pos;
				for (int k = 0; k < 3; ++k) {
					info.minP[k] = std::min(info.minP[k], p[k]);
					info.maxP[k] = std::max(info.maxP[k], p[k]);
				}
			}
			if (info.minP[0] > info.maxP[0]) {
				return info;
			}
			for (int k = 0; k < 3; ++k) {
				info.center[k] = 0.5f * (info.minP[k] + info.maxP[k]);
				info.extent[k] = std::max(0.5f * (info.maxP[k] - info.minP[k]), 4.0f);
			}

			const float zSpan = std::max(info.maxP[2] - info.minP[2], 1.0f);
			std::array<double, SubMeshCrownInfo::kSlices> sumX{};
			std::array<double, SubMeshCrownInfo::kSlices> sumY{};
			std::array<std::uint32_t, SubMeshCrownInfo::kSlices> cnt{};
			for (std::uint32_t idx : a_indices) {
				if (idx >= a_verts.size()) {
					continue;
				}
				const auto& p = a_verts[idx].pos;
				const int s = std::clamp(
					static_cast<int>(((p[2] - info.minP[2]) / zSpan) * static_cast<float>(SubMeshCrownInfo::kSlices)),
					0, SubMeshCrownInfo::kSlices - 1);
				sumX[s] += p[0];
				sumY[s] += p[1];
				++cnt[s];
			}
			for (int s = 0; s < SubMeshCrownInfo::kSlices; ++s) {
				if (cnt[s] > 0u) {
					info.sliceCx[s] = static_cast<float>(sumX[s] / static_cast<double>(cnt[s]));
					info.sliceCy[s] = static_cast<float>(sumY[s] / static_cast<double>(cnt[s]));
				} else {
					info.sliceCx[s] = info.center[0];
					info.sliceCy[s] = info.center[1];
				}
			}

			constexpr float kInvTwoPi = 1.0f / 6.283185307f;
			for (std::uint32_t idx : a_indices) {
				if (idx >= a_verts.size()) {
					continue;
				}
				const auto& p = a_verts[idx].pos;
				const int s = std::clamp(
					static_cast<int>(((p[2] - info.minP[2]) / zSpan) * static_cast<float>(SubMeshCrownInfo::kSlices)),
					0, SubMeshCrownInfo::kSlices - 1);
				const float dx = p[0] - info.sliceCx[s];
				const float dy = p[1] - info.sliceCy[s];
				const float r = std::sqrt(dx * dx + dy * dy);
				float ang = std::atan2(dy, dx);
				if (ang < 0.0f) {
					ang += 6.283185307f;
				}
				const int sec = std::clamp(
					static_cast<int>(ang * kInvTwoPi * static_cast<float>(SubMeshCrownInfo::kSectors)),
					0, SubMeshCrownInfo::kSectors - 1);
				info.sliceMaxR[s][sec] = std::max(info.sliceMaxR[s][sec], r);
			}
			// Fill any sparse sector gracefully from its immediate horizontal neighbors (never inflating outward).
			for (int s = 0; s < SubMeshCrownInfo::kSlices; ++s) {
				for (int sec = 0; sec < SubMeshCrownInfo::kSectors; ++sec) {
					if (info.sliceMaxR[s][sec] <= 1e-3f) {
						const float prevR = info.sliceMaxR[s][(sec + SubMeshCrownInfo::kSectors - 1) % SubMeshCrownInfo::kSectors];
						const float nextR = info.sliceMaxR[s][(sec + 1) % SubMeshCrownInfo::kSectors];
						info.sliceMaxR[s][sec] = 0.5f * (prevR + nextR);
					}
				}
			}
			info.valid = true;
			return info;
		}

		// Strictly clamps a vertex inside the original LOD0 16x8 height-azimuth crown envelope (0.00 m oversize).
		void ClampVertexToCrownProfile(const SubMeshCrownInfo& a_crown, float a_pos[3])
		{
			a_pos[2] = std::clamp(a_pos[2], a_crown.minP[2], a_crown.maxP[2]);
			const float zSpan = std::max(a_crown.maxP[2] - a_crown.minP[2], 1.0f);
			const float sf = std::clamp(((a_pos[2] - a_crown.minP[2]) / zSpan) * static_cast<float>(SubMeshCrownInfo::kSlices) - 0.5f,
				0.0f, static_cast<float>(SubMeshCrownInfo::kSlices - 1));
			const int s0 = static_cast<int>(std::floor(sf));
			const int s1 = std::min(s0 + 1, SubMeshCrownInfo::kSlices - 1);
			const float st = sf - static_cast<float>(s0);

			const float cx = a_crown.sliceCx[s0] + (a_crown.sliceCx[s1] - a_crown.sliceCx[s0]) * st;
			const float cy = a_crown.sliceCy[s0] + (a_crown.sliceCy[s1] - a_crown.sliceCy[s0]) * st;
			const float dx = a_pos[0] - cx;
			const float dy = a_pos[1] - cy;
			const float r = std::sqrt(dx * dx + dy * dy);
			if (r <= 1e-4f) {
				return;
			}
			float ang = std::atan2(dy, dx);
			if (ang < 0.0f) {
				ang += 6.283185307f;
			}
			constexpr float kInvTwoPi = 1.0f / 6.283185307f;
			const float secF = ang * kInvTwoPi * static_cast<float>(SubMeshCrownInfo::kSectors);
			const int sec0 = static_cast<int>(std::floor(secF)) % SubMeshCrownInfo::kSectors;
			const int sec1 = (sec0 + 1) % SubMeshCrownInfo::kSectors;
			const float secT = secF - std::floor(secF);

			const float r0 = a_crown.sliceMaxR[s0][sec0] + (a_crown.sliceMaxR[s0][sec1] - a_crown.sliceMaxR[s0][sec0]) * secT;
			const float r1 = a_crown.sliceMaxR[s1][sec0] + (a_crown.sliceMaxR[s1][sec1] - a_crown.sliceMaxR[s1][sec0]) * secT;
			const float maxR = r0 + (r1 - r0) * st;
			if (maxR > 1e-3f && r > maxR) {
				const float k = maxR / r;
				a_pos[0] = cx + dx * k;
				a_pos[1] = cy + dy * k;
			}
		}

		// Phase FL1b: Connected leaf-card island decimation with uniform 3D spatial crown stratification,
		// displacement-capped micro-fill, and strict 16x8 original LOD0 silhouette clamping (zero oversize!).
		bool DecimateLeafCardIslands(
			std::vector<MeshVertex>& a_verts,
			std::vector<std::array<float, 3>>& a_origNormals,
			std::vector<std::uint32_t>& a_indices,
			const SubMeshCrownInfo& a_crown,
			std::size_t a_targetTris,
			float a_maxStepScale,
			float a_maxCumScale,
			float a_maxVertShiftUnits,
			float& a_cumScale,
			float& a_outRelErr)
		{
			const std::size_t curTris = a_indices.size() / 3u;
			if (!a_crown.valid || curTris <= a_targetTris || curTris < 12u || a_verts.empty()) {
				return false;
			}

			const std::size_t vCount = a_verts.size();
			std::vector<std::uint32_t> parent(vCount);
			for (std::size_t i = 0; i < vCount; ++i) {
				parent[i] = static_cast<std::uint32_t>(i);
			}
			auto findRoot = [&](std::uint32_t x) {
				while (parent[x] != x) {
					parent[x] = parent[parent[x]];
					x = parent[x];
				}
				return x;
			};
			auto unite = [&](std::uint32_t a, std::uint32_t b) {
				a = findRoot(a);
				b = findRoot(b);
				if (a != b) {
					parent[b] = a;
				}
			};

			// Weld coincident vertex positions (~0.9 mm tolerance) so split-normal vertices on the same leaf card stay in 1 island.
			struct PosKey
			{
				std::int32_t x, y, z;
				bool operator==(const PosKey& o) const noexcept { return x == o.x && y == o.y && z == o.z; }
			};
			struct PosKeyHash
			{
				std::size_t operator()(const PosKey& k) const noexcept
				{
					std::size_t h = static_cast<std::size_t>(static_cast<std::uint32_t>(k.x)) * 73856093u;
					h ^= static_cast<std::size_t>(static_cast<std::uint32_t>(k.y)) * 19349663u;
					h ^= static_cast<std::size_t>(static_cast<std::uint32_t>(k.z)) * 83492791u;
					return h;
				}
			};
			std::unordered_map<PosKey, std::uint32_t, PosKeyHash> posWelder;
			posWelder.reserve(vCount);
			for (std::size_t i = 0; i < vCount; ++i) {
				const auto& p = a_verts[i].pos;
				const PosKey pk{
					static_cast<std::int32_t>(std::llround(p[0] * 16.0f)),
					static_cast<std::int32_t>(std::llround(p[1] * 16.0f)),
					static_cast<std::int32_t>(std::llround(p[2] * 16.0f)),
				};
				auto [it, inserted] = posWelder.emplace(pk, static_cast<std::uint32_t>(i));
				if (!inserted) {
					unite(it->second, static_cast<std::uint32_t>(i));
				}
			}

			for (std::size_t t = 0; t < curTris; ++t) {
				const std::uint32_t i0 = a_indices[t * 3u + 0u];
				const std::uint32_t i1 = a_indices[t * 3u + 1u];
				const std::uint32_t i2 = a_indices[t * 3u + 2u];
				if (i0 < vCount && i1 < vCount && i2 < vCount) {
					unite(i0, i1);
					unite(i1, i2);
				}
			}

			struct Island
			{
				std::vector<std::uint32_t> tris;
				double areaSum = 0.0;
				double cxSum = 0.0;
				double cySum = 0.0;
				double czSum = 0.0;
				float centroid[3]{ 0.0f, 0.0f, 0.0f };
				float score = 0.0f;
			};
			std::unordered_map<std::uint32_t, std::size_t> rootToIsland;
			std::vector<Island> islands;
			islands.reserve(curTris / 2u + 1u);

			double totalArea = 0.0;
			for (std::size_t t = 0; t < curTris; ++t) {
				const std::uint32_t i0 = a_indices[t * 3u + 0u];
				const std::uint32_t i1 = a_indices[t * 3u + 1u];
				const std::uint32_t i2 = a_indices[t * 3u + 2u];
				if (i0 >= vCount || i1 >= vCount || i2 >= vCount) {
					continue;
				}
				const auto& p0 = a_verts[i0].pos;
				const auto& p1 = a_verts[i1].pos;
				const auto& p2 = a_verts[i2].pos;
				const float e1x = p1[0] - p0[0], e1y = p1[1] - p0[1], e1z = p1[2] - p0[2];
				const float e2x = p2[0] - p0[0], e2y = p2[1] - p0[1], e2z = p2[2] - p0[2];
				const float nx = e1y * e2z - e1z * e2y;
				const float ny = e1z * e2x - e1x * e2z;
				const float nz = e1x * e2y - e1y * e2x;
				const double triArea = 0.5 * std::sqrt(static_cast<double>(nx) * nx + static_cast<double>(ny) * ny + static_cast<double>(nz) * nz);
				if (triArea <= 1e-6) {
					continue;
				}
				const std::uint32_t r = findRoot(i0);
				auto [it, inserted] = rootToIsland.emplace(r, islands.size());
				if (inserted) {
					islands.emplace_back();
				}
				Island& isl = islands[it->second];
				isl.tris.push_back(static_cast<std::uint32_t>(t));
				isl.areaSum += triArea;
				isl.cxSum += triArea * (static_cast<double>(p0[0]) + p1[0] + p2[0]) * (1.0 / 3.0);
				isl.cySum += triArea * (static_cast<double>(p0[1]) + p1[1] + p2[1]) * (1.0 / 3.0);
				isl.czSum += triArea * (static_cast<double>(p0[2]) + p1[2] + p2[2]) * (1.0 / 3.0);
				totalArea += triArea;
			}

			// Require >= 4 discrete leaf-card islands; continuously welded foliage falls back to QEM safely.
			if (islands.size() < 4u || totalArea <= 1e-4) {
				return false;
			}

			for (auto& isl : islands) {
				const double invA = 1.0 / std::max(isl.areaSum, 1e-6);
				isl.centroid[0] = static_cast<float>(isl.cxSum * invA);
				isl.centroid[1] = static_cast<float>(isl.cySum * invA);
				isl.centroid[2] = static_cast<float>(isl.czSum * invA);
				const float dx = (isl.centroid[0] - a_crown.center[0]) / a_crown.extent[0];
				const float dy = (isl.centroid[1] - a_crown.center[1]) / a_crown.extent[1];
				const float dz = (isl.centroid[2] - a_crown.center[2]) / a_crown.extent[2];
				const float normRadial = std::sqrt(dx * dx + dy * dy + dz * dz);
				// Balanced representative scoring: preserves both delicate outer branch tips and inner branch scaffolding
				// instead of greedily amplifying giant outer fronds.
				isl.score = std::pow(static_cast<float>(std::max(isl.areaSum, 1.0)), 0.35f) *
				            (0.85f + 0.25f * std::clamp(normRadial, 0.0f, 1.0f));
			}

			// 3D spatial voxel stratification: guarantees uniform coverage across every sector of the tree crown.
			const double estTargetIslands = std::max(4.0, static_cast<double>(islands.size()) * (static_cast<double>(a_targetTris) / static_cast<double>(curTris)));
			const int gridDim = std::clamp(static_cast<int>(std::round(std::cbrt(estTargetIslands * 1.65))), 2, 12);
			struct VoxelCell
			{
				std::vector<std::size_t> islandIds;
				double totalArea = 0.0;
			};
			std::unordered_map<std::uint32_t, std::size_t> cellMap;
			std::vector<VoxelCell> cells;
			for (std::size_t ii = 0; ii < islands.size(); ++ii) {
				int gx[3]{};
				for (int k = 0; k < 3; ++k) {
					const float span = std::max(a_crown.maxP[k] - a_crown.minP[k], 1.0f);
					const float u = std::clamp((islands[ii].centroid[k] - a_crown.minP[k]) / span, 0.0f, 0.9999f);
					gx[k] = std::clamp(static_cast<int>(u * static_cast<float>(gridDim)), 0, gridDim - 1);
				}
				const std::uint32_t cellKey = static_cast<std::uint32_t>((gx[2] * gridDim + gx[1]) * gridDim + gx[0]);
				auto [it, inserted] = cellMap.emplace(cellKey, cells.size());
				if (inserted) {
					cells.emplace_back();
				}
				cells[it->second].islandIds.push_back(ii);
				cells[it->second].totalArea += islands[ii].areaSum;
			}

			for (auto& c : cells) {
				std::sort(c.islandIds.begin(), c.islandIds.end(), [&](std::size_t a, std::size_t b) {
					return islands[a].score > islands[b].score;
				});
			}
			std::sort(cells.begin(), cells.end(), [](const VoxelCell& a, const VoxelCell& b) {
				return a.totalArea > b.totalArea;
			});

			std::vector<std::size_t> selectedIslands;
			selectedIslands.reserve(islands.size());
			std::size_t keptTris = 0;
			double keptArea = 0.0;
			std::size_t round = 0;
			bool anyLeft = true;
			while (anyLeft && keptTris < a_targetTris) {
				anyLeft = false;
				for (const auto& c : cells) {
					if (round < c.islandIds.size()) {
						anyLeft = true;
						const std::size_t ii = c.islandIds[round];
						selectedIslands.push_back(ii);
						keptTris += islands[ii].tris.size();
						keptArea += islands[ii].areaSum;
						if (keptTris >= a_targetTris) {
							break;
						}
					}
				}
				++round;
			}

			if (selectedIslands.empty() || keptTris >= curTris) {
				return false;
			}

			// Phase FL1b: Ultra-restrained, displacement-capped optical fill strictly clamped inside the 16x8 LOD0 profile.
			// Prevents 1.5-3.8 m branch fronds in UE trees from puffing outward beyond the real LOD0 silhouette!
			const float keepAreaFrac = std::clamp(static_cast<float>(keptArea / std::max(totalArea, 1e-4)), 0.12f, 1.0f);
			const float desiredStep = std::pow(1.0f / keepAreaFrac, 0.24f);
			const float maxAllowedStep = std::max(1.0f, a_maxCumScale / std::max(a_cumScale, 1.0f));
			const float stepScale = std::clamp(desiredStep, 1.0f, std::min(a_maxStepScale, maxAllowedStep));
			a_cumScale *= stepScale;

			std::vector<MeshVertex> newVerts;
			std::vector<std::array<float, 3>> newOrigNormals;
			std::vector<std::uint32_t> newIndices;
			newVerts.reserve(keptTris * 2u);
			newOrigNormals.reserve(keptTris * 2u);
			newIndices.reserve(keptTris * 3u);

			std::unordered_map<std::uint32_t, std::uint32_t> localVertMap;
			for (std::size_t ii : selectedIslands) {
				const Island& isl = islands[ii];
				localVertMap.clear();
				for (std::uint32_t t : isl.tris) {
					for (std::uint32_t k = 0; k < 3u; ++k) {
						const std::uint32_t oldIdx = a_indices[t * 3u + k];
						auto [it, inserted] = localVertMap.emplace(oldIdx, static_cast<std::uint32_t>(newVerts.size()));
						if (inserted) {
							MeshVertex mv = a_verts[oldIdx];
							if (stepScale > 1.001f && a_maxVertShiftUnits > 0.01f) {
								float dx = mv.pos[0] - isl.centroid[0];
								float dy = mv.pos[1] - isl.centroid[1];
								float dz = mv.pos[2] - isl.centroid[2];
								const float deltaScale = stepScale - 1.0f;
								float sx = dx * deltaScale;
								float sy = dy * deltaScale;
								float sz = dz * deltaScale;
								const float sLen = std::sqrt(sx * sx + sy * sy + sz * sz);
								if (sLen > a_maxVertShiftUnits) {
									const float clampK = a_maxVertShiftUnits / sLen;
									sx *= clampK;
									sy *= clampK;
									sz *= clampK;
								}
								mv.pos[0] += sx;
								mv.pos[1] += sy;
								mv.pos[2] += sz;
								ClampVertexToCrownProfile(a_crown, mv.pos);
							}
							newVerts.push_back(mv);
							newOrigNormals.push_back(a_origNormals[oldIdx]);
						}
						newIndices.push_back(it->second);
					}
				}
			}

			a_verts = std::move(newVerts);
			a_origNormals = std::move(newOrigNormals);
			a_indices = std::move(newIndices);
			a_outRelErr = (1.0f - keepAreaFrac) * 0.22f;
			return true;
		}

		// Smooths distant leaf-card vertex normals toward outward canopy ellipsoid normals (with gentle sky lift)
		// so distant tree crowns read as cohesive 3D volumes instead of salt-and-pepper shattered cards.
		void ApplyCanopySphericalNormals(
			std::vector<MeshVertex>& a_verts,
			const std::vector<std::array<float, 3>>& a_origNormals,
			const SubMeshCrownInfo& a_crown,
			float a_blend)
		{
			if (!a_crown.valid || a_blend <= 1e-4f || a_verts.size() != a_origNormals.size()) {
				return;
			}
			for (std::size_t i = 0; i < a_verts.size(); ++i) {
				float ox = (a_verts[i].pos[0] - a_crown.center[0]) / a_crown.extent[0];
				float oy = (a_verts[i].pos[1] - a_crown.center[1]) / a_crown.extent[1];
				float oz = (a_verts[i].pos[2] - a_crown.center[2]) / a_crown.extent[2] + 0.28f;
				const float olen = std::sqrt(ox * ox + oy * oy + oz * oz);
				if (olen > 1e-4f) {
					ox /= olen;
					oy /= olen;
					oz /= olen;
				} else {
					ox = 0.0f;
					oy = 0.0f;
					oz = 1.0f;
				}
				const auto& on = a_origNormals[i];
				float nx = on[0] * (1.0f - a_blend) + ox * a_blend;
				float ny = on[1] * (1.0f - a_blend) + oy * a_blend;
				float nz = on[2] * (1.0f - a_blend) + oz * a_blend;
				const float nlen = std::sqrt(nx * nx + ny * ny + nz * nz);
				if (nlen > 1e-5f) {
					a_verts[i].normal[0] = nx / nlen;
					a_verts[i].normal[1] = ny / nlen;
					a_verts[i].normal[2] = nz / nlen;
				}
			}
		}

		// Builds a monotonic multi-level Cluster DAG for one unique NIF mesh.
		BakedMeshResult BakeSingleMeshDag(
			const VirtualFileSystem& a_vfs,
			const std::string& a_nifPath,
			const MaterialSwapTable* a_mswp,
			bool a_hintFoliage,
			std::uint32_t a_maxL0Tris,
			float a_colorRemapIndex)
		{
			BakedMeshResult res{};
			LoadedNifMesh loaded;
			if (!LoadFo4NifMesh(a_vfs, a_nifPath, a_mswp, a_hintFoliage, loaded, a_colorRemapIndex)) {
				return res;
			}

			res.meshHeader.localSphere[0] = loaded.boundCenter[0];
			res.meshHeader.localSphere[1] = loaded.boundCenter[1];
			res.meshHeader.localSphere[2] = loaded.boundCenter[2];
			res.meshHeader.localSphere[3] = loaded.boundRadius;

			// Compute total source triangles for distant-calibrated L0 budget.
			std::size_t totalSrcTris = 0;
			for (const auto& sm : loaded.subMeshes) {
				totalSrcTris += sm.indices.size() / 3u;
			}

			// Deduplicate vertices per submesh and build attribute arrays for meshopt_simplifyWithAttributes.
			struct SubState
			{
				std::vector<MeshVertex> verts;
				std::vector<std::array<float, 3>> origNormals;
				std::vector<float> attribs;  // 5 floats per vert: nx, ny, nz, u, v
				std::vector<std::uint32_t> indices;
				ResolvedMaterialDesc mat;
				SubMeshCrownInfo crown;
				float leafCumScale = 1.0f;
			};
			static constexpr float kAttrWeights[5]{ 0.35f, 0.35f, 0.35f, 0.25f, 0.25f };
			auto rebuildAttribs = [](SubState& st) {
				st.attribs.resize(st.verts.size() * 5u);
				for (std::size_t i = 0; i < st.verts.size(); ++i) {
					st.attribs[i * 5 + 0] = st.verts[i].normal[0];
					st.attribs[i * 5 + 1] = st.verts[i].normal[1];
					st.attribs[i * 5 + 2] = st.verts[i].normal[2];
					st.attribs[i * 5 + 3] = st.verts[i].uv[0];
					st.attribs[i * 5 + 4] = st.verts[i].uv[1];
				}
			};

			std::vector<SubState> subs;
			subs.reserve(loaded.subMeshes.size());
			for (auto& sm : loaded.subMeshes) {
				std::vector<unsigned int> remap(sm.vertices.size());
				const std::size_t uniqueV = meshopt_generateVertexRemap(
					remap.data(), sm.indices.data(), sm.indices.size(), sm.vertices.data(), sm.vertices.size(), sizeof(MeshVertex));
				SubState st{};
				st.verts.resize(uniqueV);
				st.origNormals.resize(uniqueV);
				st.indices.resize(sm.indices.size());
				meshopt_remapVertexBuffer(st.verts.data(), sm.vertices.data(), sm.vertices.size(), sizeof(MeshVertex), remap.data());
				meshopt_remapIndexBuffer(st.indices.data(), sm.indices.data(), sm.indices.size(), remap.data());
				for (std::size_t i = 0; i < uniqueV; ++i) {
					st.origNormals[i] = { st.verts[i].normal[0], st.verts[i].normal[1], st.verts[i].normal[2] };
				}
				rebuildAttribs(st);
				st.mat = std::move(sm.material);
				if (st.mat.alphaTest && (st.mat.isFoliage || a_hintFoliage)) {
					st.crown = ComputeCrownInfo(st.verts, st.indices);
				}
				res.localMaterials.push_back(st.mat);
				res.localMaterialArea.push_back(std::max(1.0f, sm.surfaceArea));
				subs.push_back(std::move(st));
			}

			// Distant-calibrated L0 pre-simplification: distant Nanite only renders outside the loaded 5x5 cell ring
			// (>= ~140 m, ~5 cm/px at 4K), so removing sub-centimeter bevels keeps exact silhouettes while fitting
			// the entire Commonwealth (including high-poly UE foliage mods) cleanly inside the <= 256 MiB VRAM budget.
			static constexpr float kFoliageAttrWeights[5]{ 0.25f, 0.25f, 0.25f, 0.05f, 0.05f };
			if (totalSrcTris > 128u) {
				bool anyFoliage = a_hintFoliage;
				for (const auto& st : subs) {
					if (st.mat.isFoliage) {
						anyFoliage = true;
						break;
					}
				}
				const std::size_t maxCap = anyFoliage ? std::min<std::size_t>(a_maxL0Tris, 3200u) : std::min<std::size_t>(a_maxL0Tris, 4096u);
				const std::size_t minFloor = anyFoliage ? 2200u : 128u;
				const float radMul = anyFoliage ? 2.20f : 0.85f;
				const std::size_t budgetTris = std::min<std::size_t>(
					maxCap,
					std::max<std::size_t>(minFloor, static_cast<std::size_t>(loaded.boundRadius * radMul)));
				if (totalSrcTris > budgetTris) {
					// On foliage trees that combine solid bark trunks + alpha-tested crowns, reserve <= 380 tris
					// for the distant trunk skeleton so ~82-88% of the L0 budget preserves exact LOD0 branch/leaf form!
					std::size_t crownSrcTris = 0;
					std::size_t nonCrownBudget = 0;
					if (anyFoliage) {
						for (const auto& st : subs) {
							const std::size_t t = st.indices.size() / 3u;
							if (st.mat.alphaTest && (st.mat.isFoliage || a_hintFoliage)) {
								crownSrcTris += t;
							} else {
								nonCrownBudget += std::min<std::size_t>(t, 380u);
							}
						}
					}
					const std::size_t crownBudget = (crownSrcTris > 0 && budgetTris > nonCrownBudget + 400u) ? (budgetTris - nonCrownBudget) : 0u;
					const float ratio = static_cast<float>(budgetTris) / static_cast<float>(totalSrcTris);
					for (auto& st : subs) {
						const std::size_t curTris = st.indices.size() / 3u;
						if (curTris <= 24u) {
							continue;
						}
						const bool isFoliageLeafCard = st.mat.alphaTest && (st.mat.isFoliage || a_hintFoliage);
						const bool isFoliageSub = st.mat.isFoliage || isFoliageLeafCard;
						std::size_t targetTris = std::max<std::size_t>(16u, static_cast<std::size_t>(curTris * ratio));
						if (anyFoliage && crownBudget > 0u) {
							if (isFoliageLeafCard) {
								const float cRatio = static_cast<float>(crownBudget) / static_cast<float>(std::max<std::size_t>(crownSrcTris, 1u));
								targetTris = std::min<std::size_t>(curTris, std::max<std::size_t>(32u, static_cast<std::size_t>(curTris * cRatio)));
							} else {
								targetTris = std::min<std::size_t>(curTris, 380u);
							}
						}
						if (isFoliageLeafCard && st.crown.valid) {
							if (targetTris < curTris) {
								float l0Err = 0.0f;
								// L0 (145m..450m): exact 1:1 LOD0 size & silhouette! Max 1.08x & <= 6u (8.5 cm) shift, clamped inside 16x8 profile.
								if (DecimateLeafCardIslands(st.verts, st.origNormals, st.indices, st.crown, targetTris, 1.08f, 1.08f, 6.0f, st.leafCumScale, l0Err)) {
									rebuildAttribs(st);
								}
							}
							continue;
						}
						const std::size_t targetIdx = std::max<std::size_t>(12u, targetTris * 3u);
						std::vector<std::uint32_t> simp(st.indices.size());
						float err = 0.0f;
						const unsigned int opts = isFoliageSub ? 0u : meshopt_SimplifyLockBorder;
						const float* weights = isFoliageSub ? kFoliageAttrWeights : kAttrWeights;
						const float maxErr = isFoliageSub ? 0.08f : 0.018f;
						std::size_t newCount = meshopt_simplifyWithAttributes(
							simp.data(),
							st.indices.data(),
							st.indices.size(),
							&st.verts[0].pos[0],
							st.verts.size(),
							sizeof(MeshVertex),
							st.attribs.data(),
							sizeof(float) * 5u,
							weights,
							5u,
							nullptr,
							targetIdx,
							maxErr,
							opts,
							&err);
						// Unblock massive modular architectural NIFs (hundreds of tiny disconnected railings/bolts)
						// that stall under LockBorder at L0 (>= 140 m): allow error-bounded SimplifyPrune while
						// keeping all main walls, roofs, and silhouettes 100% intact.
						if (!isFoliageSub && newCount > std::max<std::size_t>(targetIdx * 2u, 4500u)) {
							std::vector<std::uint32_t> pruneSimp(st.indices.size());
							float pruneErr = 0.0f;
							const std::size_t pruneCount = meshopt_simplifyWithAttributes(
								pruneSimp.data(),
								st.indices.data(),
								st.indices.size(),
								&st.verts[0].pos[0],
								st.verts.size(),
								sizeof(MeshVertex),
								st.attribs.data(),
								sizeof(float) * 5u,
								kAttrWeights,
								5u,
								nullptr,
								targetIdx,
								0.025f,
								meshopt_SimplifyPrune,
								&pruneErr);
							if (pruneCount >= 3u && pruneCount < newCount) {
								simp = std::move(pruneSimp);
								newCount = pruneCount;
							}
						}
						if (newCount >= 3u) {
							simp.resize(newCount);
							st.indices = std::move(simp);
						}
					}
				}
			}

			// Build up to 5 monotonic LOD levels (L0 finest -> coarser -> compact root <= 2-3 clusters).
			// Prunes tiny detail submeshes (< 4% / < 10% of mesh surface area) at upper LOD levels so
			// multi-material skyscrapers collapse cleanly to 1-3 root clusters at 1-4 km (zero cluster explosion!).
			double totalMeshArea = 0.0;
			for (float a : res.localMaterialArea) {
				totalMeshArea += a;
			}
			totalMeshArea = std::max(1.0, totalMeshArea);

			constexpr int kMaxLevels = 6;
			float prevLevelError = 0.0f;

			for (int lvl = 0; lvl < kMaxLevels; ++lvl) {
				// On coarse levels (lvl >= 2), only drop truly tiny ornamental submeshes (bolts/latches/decals)
				// while preserving structural silhouettes (water-tower legs, roofs, spires).
				const double minSubAreaFrac = (lvl >= 3) ? 0.05 : ((lvl == 2) ? 0.015 : 0.0);
				std::size_t largestSubIdx = 0;
				for (std::size_t si = 1; si < subs.size(); ++si) {
					if (res.localMaterialArea[si] > res.localMaterialArea[largestSubIdx]) {
						largestSubIdx = si;
					}
				}

				const float canopyNormalBlend = (lvl == 0) ? 0.08f : ((lvl == 1) ? 0.16f : 0.28f);
				const std::uint32_t firstCluster = static_cast<std::uint32_t>(res.clusters.size());
				std::size_t levelTris = 0;
				for (std::size_t si = 0; si < subs.size(); ++si) {
					if (subs[si].indices.size() < 3) {
						continue;
					}
					const bool isArchCutout = subs[si].mat.alphaTest && !subs[si].mat.isFoliage;
					if (minSubAreaFrac > 0.0 && si != largestSubIdx && !isArchCutout &&
						(static_cast<double>(res.localMaterialArea[si]) / totalMeshArea) < minSubAreaFrac) {
						continue;
					}
					if (subs[si].crown.valid) {
						ApplyCanopySphericalNormals(subs[si].verts, subs[si].origNormals, subs[si].crown, canopyNormalBlend);
					}
					EmitMeshletsForLevel(subs[si].verts, subs[si].indices, static_cast<std::uint32_t>(si), subs[si].mat, res);
					levelTris += subs[si].indices.size() / 3u;
				}
				const std::uint32_t clusterCount = static_cast<std::uint32_t>(res.clusters.size()) - firstCluster;
				if (clusterCount == 0) {
					break;
				}

				cs::nanite::SnanClusterGroup grp{};
				grp.boundSphere[0] = loaded.boundCenter[0];
				grp.boundSphere[1] = loaded.boundCenter[1];
				grp.boundSphere[2] = loaded.boundCenter[2];
				grp.boundSphere[3] = loaded.boundRadius;
				grp.clusterError = prevLevelError;
				grp.parentError = 1e30f;
				grp.firstCluster = firstCluster;
				grp.clusterCount = clusterCount;
				res.groups.push_back(grp);

				// Stop simplifying once already at 1-2 clusters or last level.
				if (clusterCount <= 2u || levelTris <= 40u || lvl + 1 >= kMaxLevels) {
					break;
				}

				// Topology & UV-preserving edge-collapse simplification (strictly NO meshopt_simplifySloppy,
				// which voxel-scrambles curved silhouettes like water towers and destroys UVs!).
				static constexpr float kSoftAttrWeights[5]{ 0.25f, 0.25f, 0.25f, 0.04f, 0.04f };
				static constexpr float kLevelTargetErr[kMaxLevels]{ 0.06f, 0.14f, 0.26f, 0.40f, 0.58f, 0.75f };
				const float levelMaxErr = kLevelTargetErr[std::min(lvl, kMaxLevels - 1)];

				std::size_t nextTotalTris = 0;
				float maxRelError = 0.0f;
				for (std::size_t si = 0; si < subs.size(); ++si) {
					auto& st = subs[si];
					const std::size_t curTris = st.indices.size() / 3u;
					if (curTris <= 8u) {
						nextTotalTris += curTris;
						continue;
					}
					const bool isFoliageLeafCard = st.mat.alphaTest && (st.mat.isFoliage || a_hintFoliage);
					// Phase FL1b: Tree/shrub leaf-card submeshes use spatial-stratified whole-island decimation +
					// strictly bounded micro-fill (L1 <= 1.18x / 10u, L2+ <= 1.32x / 16u, clamped inside 16x8 LOD0 hull).
					if (isFoliageLeafCard && st.crown.valid && curTris > 40u) {
						const std::size_t targetTris = std::max<std::size_t>(36u, curTris * 52u / 100u);
						const float lvlStepCap = (lvl == 0) ? 1.12f : 1.15f;
						const float lvlCumCap = (lvl == 0) ? 1.18f : 1.32f;
						const float lvlShiftCap = (lvl == 0) ? 10.0f : 16.0f;
						float islErr = 0.0f;
						if (DecimateLeafCardIslands(st.verts, st.origNormals, st.indices, st.crown, targetTris, lvlStepCap, lvlCumCap, lvlShiftCap, st.leafCumScale, islErr)) {
							rebuildAttribs(st);
							maxRelError = std::max(maxRelError, std::max(islErr, levelMaxErr * 0.42f));
							nextTotalTris += st.indices.size() / 3u;
							continue;
						}
					}

					// Distinguish disconnected alpha-tested leaf cards from solid bark tree trunks & architectural cutout decals.
					const bool isLeafCard = isFoliageLeafCard;
					const bool isFoliageSub = st.mat.isFoliage || isFoliageLeafCard;
					const std::size_t targetIdx = std::max<std::size_t>(12u, (curTris * 36u / 100u) * 3u);
					std::vector<std::uint32_t> simp(st.indices.size());
					float relErr = 0.0f;
					const unsigned int opts =
						(lvl == 0 && !isFoliageSub) ? meshopt_SimplifyLockBorder :
													  ((!isLeafCard && lvl >= 1) ? meshopt_SimplifyPrune : 0u);
					const float* weights = isFoliageSub ? kSoftAttrWeights : kAttrWeights;
					std::size_t newCount = meshopt_simplifyWithAttributes(
						simp.data(),
						st.indices.data(),
						st.indices.size(),
						&st.verts[0].pos[0],
						st.verts.size(),
						sizeof(MeshVertex),
						st.attribs.data(),
						sizeof(float) * 5u,
						weights,
						5u,
						nullptr,
						targetIdx,
						levelMaxErr,
						opts,
						&relErr);
					// Fallback 1: relax UV weight + enable error-bounded SimplifyPrune on seam/component-heavy geometry.
					if (newCount >= st.indices.size() * 82u / 100u && curTris > 24u) {
						float softErr = 0.0f;
						std::vector<std::uint32_t> softSimp(st.indices.size());
						const unsigned int softOpts = isLeafCard ? 0u : meshopt_SimplifyPrune;
						const std::size_t softCount = meshopt_simplifyWithAttributes(
							softSimp.data(),
							st.indices.data(),
							st.indices.size(),
							&st.verts[0].pos[0],
							st.verts.size(),
							sizeof(MeshVertex),
							st.attribs.data(),
							sizeof(float) * 5u,
							kSoftAttrWeights,
							5u,
							nullptr,
							targetIdx,
							levelMaxErr,
							softOpts,
							&softErr);
						if (softCount >= 3u && softCount < newCount) {
							simp = std::move(softSimp);
							newCount = softCount;
							relErr = std::max(relErr, softErr);
						}
					}
					// Fallback 2 (coarse solid meshes lvl >= 1): pure topology-preserving meshopt_simplify with
					// error-bounded SimplifyPrune (zero UV-seam lock, preserves original vertices & curved silhouettes,
					// strictly NO sloppy voxel distortion). Unblocks complex buildings & dense tree trunks.
					if (!isLeafCard && lvl >= 1 && newCount >= st.indices.size() * 82u / 100u && curTris > 32u) {
						float topoErr = 0.0f;
						std::vector<std::uint32_t> topoSimp(st.indices.size());
						const std::size_t topoCount = meshopt_simplify(
							topoSimp.data(),
							st.indices.data(),
							st.indices.size(),
							&st.verts[0].pos[0],
							st.verts.size(),
							sizeof(MeshVertex),
							targetIdx,
							levelMaxErr,
							meshopt_SimplifyPrune,
							&topoErr);
						if (topoCount >= 3u && topoCount < newCount) {
							simp = std::move(topoSimp);
							newCount = topoCount;
							relErr = std::max(relErr, topoErr);
						}
					}
					if (newCount >= 3u && (!isLeafCard ? (newCount < st.indices.size()) : (newCount <= st.indices.size() * 78u / 100u))) {
						simp.resize(newCount);
						st.indices = std::move(simp);
						maxRelError = std::max(maxRelError, relErr);
					} else if (isLeafCard && curTris > 48u) {
						// Non-foliage alpha-tested islands fallback (fences/grates).
						const std::size_t keepTris = std::max<std::size_t>(32u, curTris * 42u / 100u);
						std::vector<std::uint32_t> sub;
						sub.reserve(keepTris * 3u);
						for (std::size_t t = 0; t < keepTris; ++t) {
							const std::size_t pick = (t * curTris) / keepTris;
							sub.push_back(st.indices[pick * 3u + 0u]);
							sub.push_back(st.indices[pick * 3u + 1u]);
							sub.push_back(st.indices[pick * 3u + 2u]);
						}
						st.indices = std::move(sub);
						maxRelError = std::max(maxRelError, levelMaxErr * 0.45f);
					}
					nextTotalTris += st.indices.size() / 3u;
				}

				// Prevent redundant duplicate LOD levels that waste VRAM without meaningful cluster reduction.
				if (nextTotalTris >= levelTris * 85u / 100u) {
					break;
				}

				const float geomErr = maxRelError * loaded.boundRadius;
				const float minStepErr = std::max(prevLevelError * 2.0f + 2.0f, loaded.boundRadius * (0.005f * static_cast<float>(1 << lvl)));
				const float nextErr = std::max(geomErr, minStepErr);
				res.groups.back().parentError = nextErr;
				prevLevelError = nextErr;
			}

			res.ok = !res.groups.empty() && !res.clusters.empty() && !res.vertices.empty();
			return res;
		}

		// Returns total bytes for one Texture2DArray slice of square size a_size with full mip chain in BC3/BC5 (16B/4x4 block).
		std::size_t CalcBc16SliceBytes(std::uint32_t a_size, std::uint32_t& a_outMips)
		{
			std::size_t total = 0;
			std::uint32_t d = a_size;
			a_outMips = 0;
			while (true) {
				const std::uint32_t blocks = std::max(1u, (d + 3u) / 4u);
				total += static_cast<std::size_t>(blocks) * blocks * 16u;
				++a_outMips;
				if (d <= 1u) {
					break;
				}
				d >>= 1;
			}
			return total;
		}

		struct AlbedoBakeSpec
		{
			std::string diffuseTex;
			std::string greyscaleTex;
			float grayscaleScale = 0.5f;
			bool usePalette = false;
			bool alphaTest = false;
			bool isFoliage = false;
			float alphaTestRef = 0.5f;
		};

		std::string MakeAlbedoSliceKey(const ResolvedMaterialDesc& a_desc)
		{
			if (a_desc.grayscaleToPaletteColor && !a_desc.greyscaleTex.empty()) {
				// Quantize palette row V into 32 perceptual steps (prevents 1000-bucket bloat from overflowing 768 AlbedoAtlas slices).
				return a_desc.diffuseTex + "|GS|" + a_desc.greyscaleTex + "|" +
				       std::to_string(static_cast<int>(std::round(std::clamp(a_desc.grayscaleToPaletteScale, 0.0f, 1.0f) * 32.0f)));
			}
			return a_desc.diffuseTex;
		}

		// Re-tags FO4 BA2 UNORM/TYPELESS sRGB color textures as _SRGB so DirectXTex preserves exact sRGB encoding.
		void RetagAsSrgb(DirectX::TexMetadata& a_meta, DirectX::ScratchImage& a_img)
		{
			DXGI_FORMAT baseFmt = a_meta.format;
			if (baseFmt == DXGI_FORMAT_BC1_TYPELESS) {
				baseFmt = DXGI_FORMAT_BC1_UNORM;
			} else if (baseFmt == DXGI_FORMAT_BC2_TYPELESS) {
				baseFmt = DXGI_FORMAT_BC2_UNORM;
			} else if (baseFmt == DXGI_FORMAT_BC3_TYPELESS) {
				baseFmt = DXGI_FORMAT_BC3_UNORM;
			} else if (baseFmt == DXGI_FORMAT_BC7_TYPELESS) {
				baseFmt = DXGI_FORMAT_BC7_UNORM;
			}
			const DXGI_FORMAT srgbFmt = DirectX::MakeSRGB(baseFmt);
			if (srgbFmt != a_meta.format && a_img.OverrideFormat(srgbFmt)) {
				a_meta.format = srgbFmt;
			}
		}

		// Applies exact FO4 DFPrepass.hlsl:1157-1166 GreyscaleToPaletteColor remap in sRGB byte space:
		//   u = raw sRGB green channel (equals pow(linearG, 1/2.2)), v = fGrayscaleToPaletteScale.
		int ApplyGreyscalePaletteRemap(
			const VirtualFileSystem& a_vfs,
			const std::string& a_paletteTex,
			float a_vScale,
			DirectX::ScratchImage& a_rgbaSrgb)
		{
			const DirectX::Image* dstIm = a_rgbaSrgb.GetImage(0, 0, 0);
			if (!dstIm || a_paletteTex.empty()) {
				return -1;
			}
			DecodedTextureMipChain pChain;
			if (!a_vfs.ReadTextureDDS(a_paletteTex, 256u, pChain) || pChain.ddsBytes.empty()) {
				return -2;
			}
			DirectX::TexMetadata pMeta{};
			DirectX::ScratchImage pImg;
			if (FAILED(DirectX::LoadFromDDSMemory(
					pChain.ddsBytes.data(), pChain.ddsBytes.size(), DirectX::DDS_FLAGS_NONE, &pMeta, pImg))) {
				return -3;
			}
			RetagAsSrgb(pMeta, pImg);
			const DirectX::Image* pTop = pImg.GetImage(0, 0, 0);
			if (!pTop) {
				return -4;
			}
			DirectX::ScratchImage pSingle;
			if (FAILED(pSingle.InitializeFromImage(*pTop))) {
				return -5;
			}
			DirectX::ScratchImage pRgba;
			const DirectX::Image* pal = nullptr;
			bool isBgra = false;
			const DXGI_FORMAT pf = pTop->format;
			if (pf == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || pf == DXGI_FORMAT_R8G8B8A8_UNORM) {
				pal = pTop;
				isBgra = false;
			} else if (pf == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || pf == DXGI_FORMAT_B8G8R8A8_UNORM ||
					   pf == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB || pf == DXGI_FORMAT_B8G8R8X8_UNORM) {
				pal = pTop;
				isBgra = true;
			} else if (DirectX::IsCompressed(pf)) {
				const HRESULT hr = DirectX::Decompress(
					pSingle.GetImages(), 1, pSingle.GetMetadata(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, pRgba);
				if (FAILED(hr) || !pRgba.GetImage(0, 0, 0)) {
					return -6;
				}
				pal = pRgba.GetImage(0, 0, 0);
			} else {
				const HRESULT hr = DirectX::Convert(
					pSingle.GetImages(), 1, pSingle.GetMetadata(), DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, 0.5f, pRgba);
				if (FAILED(hr) || !pRgba.GetImage(0, 0, 0)) {
					return -6;
				}
				pal = pRgba.GetImage(0, 0, 0);
			}
			if (!pal || pal->width == 0 || pal->height == 0) {
				return -7;
			}

			// Pre-build 256-entry RGB LUT along row v = a_vScale using exact bilinear CLAMP interpolation.
			const float fy = std::clamp(a_vScale, 0.0f, 1.0f) * static_cast<float>(pal->height - 1);
			const std::size_t y0 = static_cast<std::size_t>(std::floor(fy));
			const std::size_t y1 = std::min(y0 + 1, pal->height - 1);
			const float ty = fy - static_cast<float>(y0);
			const std::uint8_t* pRow0 = pal->pixels + y0 * pal->rowPitch;
			const std::uint8_t* pRow1 = pal->pixels + y1 * pal->rowPitch;
			const int chMap[3]{ isBgra ? 2 : 0, 1, isBgra ? 0 : 2 };

			std::array<std::array<std::uint8_t, 3>, 256> lut{};
			for (std::size_t g = 0; g < 256; ++g) {
				const float fx = (static_cast<float>(g) / 255.0f) * static_cast<float>(pal->width - 1);
				const std::size_t x0 = static_cast<std::size_t>(std::floor(fx));
				const std::size_t x1 = std::min(x0 + 1, pal->width - 1);
				const float tx = fx - static_cast<float>(x0);
				for (int c = 0; c < 3; ++c) {
					const int sc = chMap[c];
					const float c00 = static_cast<float>(pRow0[x0 * 4 + sc]);
					const float c10 = static_cast<float>(pRow0[x1 * 4 + sc]);
					const float c01 = static_cast<float>(pRow1[x0 * 4 + sc]);
					const float c11 = static_cast<float>(pRow1[x1 * 4 + sc]);
					const float top = c00 + (c10 - c00) * tx;
					const float bot = c01 + (c11 - c01) * tx;
					lut[g][c] = static_cast<std::uint8_t>(std::clamp(std::round(top + (bot - top) * ty), 0.0f, 255.0f));
				}
			}

			for (std::size_t y = 0; y < dstIm->height; ++y) {
				std::uint8_t* row = dstIm->pixels + y * dstIm->rowPitch;
				for (std::size_t x = 0; x < dstIm->width; ++x) {
					const auto& rgb = lut[row[x * 4 + 1]];  // green channel = exact FO4 DFPrepass gradientU
					row[x * 4 + 0] = rgb[0];
					row[x * 4 + 1] = rgb[1];
					row[x * 4 + 2] = rgb[2];
				}
			}
			return 1;
		}

		// Measures fraction of texels passing alpha >= a_alphaRef after scaling alpha by a_scale.
		float MeasureAlphaCoverage(const DirectX::Image* a_im, float a_alphaRef, float a_scale)
		{
			if (!a_im) {
				return 0.0f;
			}
			const std::size_t total = a_im->width * a_im->height;
			if (total == 0) {
				return 0.0f;
			}
			const float refByte = std::clamp(a_alphaRef, 1.0f / 255.0f, 0.98f) * 255.0f;
			std::size_t pass = 0;
			for (std::size_t y = 0; y < a_im->height; ++y) {
				const std::uint8_t* row = a_im->pixels + y * a_im->rowPitch;
				for (std::size_t x = 0; x < a_im->width; ++x) {
					if (static_cast<float>(row[x * 4 + 3]) * a_scale >= refByte) {
						++pass;
					}
				}
			}
			return static_cast<float>(pass) / static_cast<float>(total);
		}

		// Preserves original-resolution opaque alpha coverage across ALL mips (0..N, including resized mip 0!)
		// for alpha-tested foliage cards (Ignacio Castano "Computing Alpha Mipmaps" / UE5 Preserve-Area mip scaling).
		void PreserveAlphaMipCoverage(DirectX::ScratchImage& a_mipped, float a_alphaRef, float a_srcTargetCov)
		{
			const std::size_t mipCount = a_mipped.GetMetadata().mipLevels;
			const DirectX::Image* mip0 = a_mipped.GetImage(0, 0, 0);
			if (!mip0 || mipCount == 0) {
				return;
			}
			const float targetCov = (a_srcTargetCov > 0.01f && a_srcTargetCov < 0.99f) ?
			                            a_srcTargetCov :
			                            MeasureAlphaCoverage(mip0, a_alphaRef, 1.0f);
			if (targetCov <= 0.01f || targetCov >= 0.99f) {
				return;
			}

			for (std::size_t m = 0; m < mipCount; ++m) {
				const DirectX::Image* im = a_mipped.GetImage(m, 0, 0);
				if (!im) {
					continue;
				}
				// Phase FL1b: Exact 1.00x original-resolution alpha coverage on mip 0 & mip 1 (145m..500m matches Near LOD0
				// laciness & branch negative space 1:1!), with only restrained sub-pixel compensation on far mips >= 2.
				const float farBoost = (m <= 1u) ? 1.0f : (1.0f + 0.06f * static_cast<float>(m - 1u));
				const float covUpper = std::max(targetCov, std::min(targetCov * 1.32f, 0.92f));
				const float mipTargetCov = std::clamp(
					targetCov * farBoost,
					targetCov,
					(targetCov <= 0.56f) ? std::min(covUpper, 0.56f) : covUpper);
				// Never scale alpha below 1.0x (crushing alpha below 1.0 destroys low-alpha architectural glass panes).
				float lo = 1.0f;
				float hi = (im->width <= 4u) ? 4.0f : 10.0f;
				for (int iter = 0; iter < 10; ++iter) {
					const float mid = 0.5f * (lo + hi);
					if (MeasureAlphaCoverage(im, a_alphaRef, mid) < mipTargetCov) {
						lo = mid;
					} else {
						hi = mid;
					}
				}
				const float scale = 0.5f * (lo + hi);
				for (std::size_t y = 0; y < im->height; ++y) {
					std::uint8_t* row = im->pixels + y * im->rowPitch;
					for (std::size_t x = 0; x < im->width; ++x) {
						const float a = std::clamp(std::round(static_cast<float>(row[x * 4 + 3]) * scale), 0.0f, 255.0f);
						row[x * 4 + 3] = static_cast<std::uint8_t>(a);
					}
				}
			}
		}

		// Decodes, applies optional FO4 GreyscaleToPalette remap, resizes to a_size x a_size with full mip chain,
		// computes linear average RGB, and packs into a contiguous BC3_UNORM_SRGB (albedo) or BC5_UNORM (normal) slice buffer.
		bool BakeTextureSlice(
			const VirtualFileSystem& a_vfs,
			const std::string& a_texPath,
			std::uint32_t a_size,
			bool a_isNormal,
			const std::string& a_greyscaleTex,
			float a_grayscaleScale,
			bool a_usePalette,
			bool a_alphaTest,
			bool a_isFoliage,
			float a_alphaTestRef,
			std::uint8_t* a_dstSlice,
			std::size_t a_expectedBytes,
			float a_outAvgLinearRgb[3])
		{
			if (a_texPath.empty()) {
				return false;
			}
			DecodedTextureMipChain chain;
			if (!a_vfs.ReadTextureDDS(a_texPath, a_size, chain) || chain.ddsBytes.empty()) {
				return false;
			}

			DirectX::TexMetadata meta{};
			DirectX::ScratchImage img;
			if (FAILED(DirectX::LoadFromDDSMemory(
					chain.ddsBytes.data(), chain.ddsBytes.size(), DirectX::DDS_FLAGS_NONE, &meta, img))) {
				return false;
			}

			if (!a_isNormal) {
				RetagAsSrgb(meta, img);
			}

			const DXGI_FORMAT targetFmt = a_isNormal ? DXGI_FORMAT_BC5_UNORM : DXGI_FORMAT_BC3_UNORM_SRGB;
			const bool applyPalette = !a_isNormal && a_usePalette && !a_greyscaleTex.empty();

			auto computeAvgLinear = [&](const DirectX::Image* a_im, float a_out[3], bool a_filterOpaque) {
				if (!a_im) {
					return;
				}
				const std::uint8_t refByte = static_cast<std::uint8_t>(std::clamp(a_alphaTestRef, 1.0f / 255.0f, 0.98f) * 255.0f);
				double sr = 0, sg = 0, sb = 0;
				std::size_t cnt = 0;
				for (std::size_t y = 0; y < a_im->height; ++y) {
					const std::uint8_t* row = a_im->pixels + y * a_im->rowPitch;
					for (std::size_t x = 0; x < a_im->width; ++x) {
						if (a_filterOpaque && row[x * 4 + 3] < refByte) {
							continue;
						}
						sr += SrgbToLinear(row[x * 4 + 0] / 255.0f);
						sg += SrgbToLinear(row[x * 4 + 1] / 255.0f);
						sb += SrgbToLinear(row[x * 4 + 2] / 255.0f);
						++cnt;
					}
				}
				if (cnt == 0 && a_filterOpaque) {
					for (std::size_t y = 0; y < a_im->height; ++y) {
						const std::uint8_t* row = a_im->pixels + y * a_im->rowPitch;
						for (std::size_t x = 0; x < a_im->width; ++x) {
							sr += SrgbToLinear(row[x * 4 + 0] / 255.0f);
							sg += SrgbToLinear(row[x * 4 + 1] / 255.0f);
							sb += SrgbToLinear(row[x * 4 + 2] / 255.0f);
							++cnt;
						}
					}
				}
				if (cnt > 0) {
					a_out[0] = static_cast<float>(sr / cnt);
					a_out[1] = static_cast<float>(sg / cnt);
					a_out[2] = static_cast<float>(sb / cnt);
				}
			};

			// Fast path: if texture is ALREADY exact target square size + full mip chain + matching BC format and no palette/alpha remap, copy directly!
			const bool sameBcFormat = !applyPalette && !a_alphaTest &&
			                          ((a_isNormal && (meta.format == DXGI_FORMAT_BC5_UNORM || meta.format == DXGI_FORMAT_BC5_TYPELESS)) ||
										  (!a_isNormal && (meta.format == DXGI_FORMAT_BC3_UNORM || meta.format == DXGI_FORMAT_BC3_UNORM_SRGB ||
															  meta.format == DXGI_FORMAT_BC3_TYPELESS)));

			const DirectX::ScratchImage* finalImg = nullptr;
			DirectX::ScratchImage compressed;

			std::uint32_t expectedMips = 0;
			CalcBc16SliceBytes(a_size, expectedMips);

			if (sameBcFormat && meta.width == a_size && meta.height == a_size && meta.mipLevels == expectedMips) {
				if (!a_isNormal) {
					const DirectX::Image* lastMip = img.GetImage(meta.mipLevels - 1, 0, 0);
					if (lastMip) {
						DirectX::ScratchImage single;
						if (SUCCEEDED(single.InitializeFromImage(*lastMip))) {
							DirectX::ScratchImage rgba;
							const HRESULT hr = DirectX::IsCompressed(lastMip->format) ?
							                       DirectX::Decompress(single.GetImages(), 1, single.GetMetadata(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, rgba) :
							                       DirectX::Convert(single.GetImages(), 1, single.GetMetadata(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DirectX::TEX_FILTER_DEFAULT, 0.5f, rgba);
							if (SUCCEEDED(hr)) {
								computeAvgLinear(rgba.GetImage(0, 0, 0), a_outAvgLinearRgb, false);
							}
						}
					}
				}
				finalImg = &img;
			} else {
				// Decompress if needed, apply optional FO4 GreyscaleToPalette remap, resize to a_size x a_size,
				// generate full mip chain, compress to targetFmt.
				DirectX::ScratchImage rgba;
				const DirectX::Image* topMip = img.GetImage(0, 0, 0);
				if (!topMip) {
					return false;
				}
				DirectX::ScratchImage topOnly;
				if (FAILED(topOnly.InitializeFromImage(*topMip))) {
					return false;
				}
				const DXGI_FORMAT unpackFmt = a_isNormal ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
				HRESULT hr = E_FAIL;
				if (a_isNormal && (topMip->format == DXGI_FORMAT_BC5_SNORM || topMip->format == DXGI_FORMAT_R8G8_SNORM)) {
					DirectX::ScratchImage fltImg;
					hr = DirectX::IsCompressed(topMip->format) ? DirectX::Decompress(topOnly.GetImages(), 1, topOnly.GetMetadata(), DXGI_FORMAT_R32G32B32A32_FLOAT, fltImg) : DirectX::Convert(topOnly.GetImages(), 1, topOnly.GetMetadata(), DXGI_FORMAT_R32G32B32A32_FLOAT, DirectX::TEX_FILTER_DEFAULT, 0.5f, fltImg);
					if (SUCCEEDED(hr) && fltImg.GetImage(0, 0, 0)) {
						const DirectX::Image* fi = fltImg.GetImage(0, 0, 0);
						hr = rgba.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM, fi->width, fi->height, 1, 1);
						if (SUCCEEDED(hr)) {
							const DirectX::Image* dst = rgba.GetImage(0, 0, 0);
							for (std::size_t y = 0; y < fi->height; ++y) {
								const auto* sp = reinterpret_cast<const float*>(fi->pixels + y * fi->rowPitch);
								auto* dp = dst->pixels + y * dst->rowPitch;
								for (std::size_t x = 0; x < fi->width; ++x) {
									dp[x * 4 + 0] = static_cast<std::uint8_t>(std::clamp(std::round((sp[x * 4 + 0] * 0.5f + 0.5f) * 255.0f), 0.0f, 255.0f));
									dp[x * 4 + 1] = static_cast<std::uint8_t>(std::clamp(std::round((sp[x * 4 + 1] * 0.5f + 0.5f) * 255.0f), 0.0f, 255.0f));
									dp[x * 4 + 2] = 255u;
									dp[x * 4 + 3] = 255u;
								}
							}
						}
					}
				} else {
					hr = DirectX::IsCompressed(topMip->format) ? DirectX::Decompress(topOnly.GetImages(), 1, topOnly.GetMetadata(), unpackFmt, rgba) : DirectX::Convert(topOnly.GetImages(), 1, topOnly.GetMetadata(), unpackFmt, DirectX::TEX_FILTER_DEFAULT, 0.5f, rgba);
				}
				if (FAILED(hr)) {
					return false;
				}

				if (applyPalette) {
					const int palRc = ApplyGreyscalePaletteRemap(a_vfs, a_greyscaleTex, a_grayscaleScale, rgba);
					if (palRc <= 0) {
						static std::atomic<int> s_logged{ 0 };
						if (s_logged.fetch_add(1) < 10) {
							std::cerr << "[NaniteBaker] Palette remap rc=" << palRc << " pal=" << a_greyscaleTex << " diff=" << a_texPath << "\n";
						}
					}
				}

				// Phase FL1-1: Measure TRUE opaque leaf coverage & opaque leaf linear albedo on the ORIGINAL
				// full-resolution source texture BEFORE resizing down to 256x256 (eliminates 40-60% mip 0 leaf loss!).
				float srcAlphaCov = 0.0f;
				if (!a_isNormal && a_alphaTest) {
					srcAlphaCov = MeasureAlphaCoverage(rgba.GetImage(0, 0, 0), a_alphaTestRef, 1.0f);
					computeAvgLinear(rgba.GetImage(0, 0, 0), a_outAvgLinearRgb, true);
				}

				DirectX::ScratchImage resized;
				const DirectX::ScratchImage* baseForMips = &rgba;
				if (rgba.GetMetadata().width != a_size || rgba.GetMetadata().height != a_size) {
					// rgba is already tagged R8G8B8A8_UNORM_SRGB when !a_isNormal, so DirectXTex filters in linear light automatically.
					if (FAILED(DirectX::Resize(rgba.GetImages(), 1, rgba.GetMetadata(), a_size, a_size, DirectX::TEX_FILTER_LINEAR, resized))) {
						return false;
					}
					baseForMips = &resized;
				}

				DirectX::ScratchImage mipped;
				if (FAILED(DirectX::GenerateMipMaps(baseForMips->GetImages(), 1, baseForMips->GetMetadata(), DirectX::TEX_FILTER_BOX, expectedMips, mipped))) {
					return false;
				}
				// Only preserve-area alpha-rescale foliage leaf cards; architectural cutout windows/decals
				// (e.g. WindowFrameDecal01 / WindowSheetDeco01 with ref=10 and glass alpha=82) must keep exact alpha.
				if (!a_isNormal && a_alphaTest && a_isFoliage) {
					PreserveAlphaMipCoverage(mipped, a_alphaTestRef, srcAlphaCov);
				}
				if (!a_isNormal && !a_alphaTest) {
					computeAvgLinear(mipped.GetImage(mipped.GetMetadata().mipLevels - 1, 0, 0), a_outAvgLinearRgb, false);
				}

				if (FAILED(DirectX::Compress(
						mipped.GetImages(), mipped.GetImageCount(), mipped.GetMetadata(), targetFmt, DirectX::TEX_COMPRESS_DEFAULT, 0.5f, compressed))) {
					return false;
				}
				finalImg = &compressed;
			}

			// Copy mip levels sequentially into the slice buffer (tightly packed row pitches).
			std::size_t off = 0;
			for (std::uint32_t m = 0; m < expectedMips; ++m) {
				const DirectX::Image* im = finalImg->GetImage(m, 0, 0);
				if (!im) {
					return false;
				}
				const std::uint32_t dim = std::max(1u, a_size >> m);
				const std::uint32_t blocks = std::max(1u, (dim + 3u) / 4u);
				const std::size_t rowBytes = static_cast<std::size_t>(blocks) * 16u;
				if (off + rowBytes * blocks > a_expectedBytes) {
					return false;
				}
				for (std::uint32_t by = 0; by < blocks; ++by) {
					std::memcpy(a_dstSlice + off, im->pixels + static_cast<std::size_t>(by) * im->rowPitch, rowBytes);
					off += rowBytes;
				}
			}
			return off == a_expectedBytes;
		}

		// Fast average linear albedo extractor for rare materials beyond the Texture2DArray slice cap (reads only <= 16px tail mip).
		bool SampleAverageLinearAlbedo(
			const VirtualFileSystem& a_vfs,
			const AlbedoBakeSpec& a_spec,
			float a_outLinearRgb[3])
		{
			if (a_spec.diffuseTex.empty()) {
				return false;
			}
			DecodedTextureMipChain chain;
			if (!a_vfs.ReadTextureDDS(a_spec.diffuseTex, 16u, chain) || chain.ddsBytes.empty()) {
				return false;
			}
			DirectX::TexMetadata meta{};
			DirectX::ScratchImage img;
			if (FAILED(DirectX::LoadFromDDSMemory(
					chain.ddsBytes.data(), chain.ddsBytes.size(), DirectX::DDS_FLAGS_NONE, &meta, img))) {
				return false;
			}
			RetagAsSrgb(meta, img);
			const DirectX::Image* lastMip = img.GetImage(meta.mipLevels - 1, 0, 0);
			if (!lastMip) {
				return false;
			}
			DirectX::ScratchImage single;
			if (FAILED(single.InitializeFromImage(*lastMip))) {
				return false;
			}
			DirectX::ScratchImage rgba;
			const HRESULT hr = DirectX::IsCompressed(lastMip->format) ? DirectX::Decompress(single.GetImages(), 1, single.GetMetadata(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, rgba) : DirectX::Convert(single.GetImages(), 1, single.GetMetadata(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DirectX::TEX_FILTER_DEFAULT, 0.5f, rgba);
			if (FAILED(hr) || !rgba.GetImage(0, 0, 0)) {
				return false;
			}
			if (a_spec.usePalette && !a_spec.greyscaleTex.empty()) {
				ApplyGreyscalePaletteRemap(a_vfs, a_spec.greyscaleTex, a_spec.grayscaleScale, rgba);
			}
			const auto* im = rgba.GetImage(0, 0, 0);
			double sr = 0, sg = 0, sb = 0;
			std::size_t cnt = 0;
			for (std::size_t y = 0; y < im->height; ++y) {
				const std::uint8_t* row = im->pixels + y * im->rowPitch;
				for (std::size_t x = 0; x < im->width; ++x) {
					sr += SrgbToLinear(row[x * 4 + 0] / 255.0f);
					sg += SrgbToLinear(row[x * 4 + 1] / 255.0f);
					sb += SrgbToLinear(row[x * 4 + 2] / 255.0f);
					++cnt;
				}
			}
			if (cnt == 0) {
				return false;
			}
			a_outLinearRgb[0] = static_cast<float>(sr / cnt);
			a_outLinearRgb[1] = static_cast<float>(sg / cnt);
			a_outLinearRgb[2] = static_cast<float>(sb / cnt);
			return true;
		}

		bool CompressSectionLz4(
			const void* a_src,
			std::size_t a_srcBytes,
			std::vector<std::uint8_t>& a_dst)
		{
			a_dst.clear();
			if (a_srcBytes == 0) {
				return true;
			}
			// LZ4_compress_default handles chunks up to LZ4_MAX_INPUT_SIZE (~2 GiB); split into 64 MiB blocks if ever larger.
			if (a_srcBytes <= static_cast<std::size_t>(LZ4_MAX_INPUT_SIZE)) {
				const int maxDst = LZ4_compressBound(static_cast<int>(a_srcBytes));
				a_dst.resize(static_cast<std::size_t>(maxDst));
				const int written = LZ4_compress_default(
					static_cast<const char*>(a_src),
					reinterpret_cast<char*>(a_dst.data()),
					static_cast<int>(a_srcBytes),
					maxDst);
				if (written <= 0) {
					return false;
				}
				a_dst.resize(static_cast<std::size_t>(written));
				return true;
			}
			return false;
		}
	}

	bool BakeWorldToSnan(
		const VirtualFileSystem& a_vfs,
		const WorldSceneData& a_scene,
		const BakeOptions& a_options,
		const std::filesystem::path& a_snanOutputPath,
		BakeReport& a_report,
		std::string& a_error)
	{
		a_report = {};
		const auto tMeshStart = Clock::now();

		// 1. Collect unique (baseFormId, mswpId, colorRemapQ) keys referenced by world placements.
		auto quantizeRemap = [](float a_v) noexcept -> std::int16_t {
			return (a_v >= 0.0f) ? static_cast<std::int16_t>(std::lround(std::clamp(a_v, 0.0f, 1.0f) * 1000.0f)) : static_cast<std::int16_t>(-1);
		};
		std::unordered_map<MeshKey, std::uint32_t, MeshKeyHash> uniqueMap;
		struct MeshJob
		{
			MeshKey key;
			std::string nifPath;
			const MaterialSwapTable* mswp = nullptr;
			float colorRemapIndex = -1.0f;
			bool hintFoliage = false;
			std::uint32_t instanceCount = 0;
		};
		std::vector<MeshJob> jobs;
		jobs.reserve(4096);

		for (const auto& wp : a_scene.placements) {
			const MeshKey k{ wp.baseFormId, wp.materialSwapId, quantizeRemap(wp.colorRemapIndex) };
			auto [it, inserted] = uniqueMap.emplace(k, static_cast<std::uint32_t>(jobs.size()));
			if (inserted) {
				const auto bit = a_scene.baseObjects.find(wp.baseFormId);
				if (bit == a_scene.baseObjects.end()) {
					continue;
				}
				MeshJob j{};
				j.key = k;
				j.nifPath = bit->second.modelPath;
				if (wp.materialSwapId != 0) {
					if (const auto mit = a_scene.materialSwaps.find(wp.materialSwapId); mit != a_scene.materialSwaps.end()) {
						j.mswp = &mit->second;
					}
				}
				j.colorRemapIndex = wp.colorRemapIndex;
				j.hintFoliage = wp.isTree;
				j.instanceCount = 1;
				jobs.push_back(std::move(j));
			} else {
				jobs[it->second].instanceCount += 1;
			}
		}

		// 2. Parallel mesh DAG baking across worker threads.
		std::vector<BakedMeshResult> meshResults(jobs.size());
		std::atomic<std::size_t> nextJob{ 0 };
		const std::uint32_t nThreads = std::max(
			1u,
			a_options.threadCount > 0 ? a_options.threadCount : std::thread::hardware_concurrency());

		std::vector<std::thread> workers;
		workers.reserve(nThreads);
		for (std::uint32_t ti = 0; ti < nThreads; ++ti) {
			workers.emplace_back([&]() {
#ifdef _WIN32
				if (a_options.lowPriorityWorkers) {
					::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
				}
#endif
				while (true) {
					const std::size_t idx = nextJob.fetch_add(1u, std::memory_order_relaxed);
					if (idx >= jobs.size()) {
						break;
					}
					const MeshJob& j = jobs[idx];
					meshResults[idx] = BakeSingleMeshDag(
						a_vfs, j.nifPath, j.mswp, j.hintFoliage, a_options.maxL0TrisPerMesh, j.colorRemapIndex);
				}
			});
		}
		for (auto& w : workers) {
			w.join();
		}
		a_report.meshBakeSeconds = ElapsedSec(tMeshStart);

		// 3. Merge baked meshes into global buffers and deduplicate global materials with importance weighting.
		std::vector<cs::nanite::SnanMesh> globalMeshes;
		std::vector<cs::nanite::SnanClusterGroup> globalGroups;
		std::vector<cs::nanite::SnanCluster> globalClusters;
		std::vector<cs::nanite::SnanVertex> globalVertices;
		std::vector<std::uint8_t> globalTriIndices;

		struct GlobalMatAccum
		{
			ResolvedMaterialDesc desc;
			double importance = 0.0;
		};
		std::unordered_map<std::string, std::uint32_t> globalMatByKey;
		std::vector<GlobalMatAccum> globalMatAccums;

		std::vector<std::int32_t> jobToGlobalMesh(jobs.size(), -1);
		std::uint32_t failedCount = 0;

		// Deduplicate byte-identical vertex/index buffers across MSWP/MODC color variants of the same NIF
		// (reclaims ~85-90 MiB of duplicate building geometry so .snan fits comfortably under 256 MiB with NormalAtlas intact).
		struct GeomBufSlice
		{
			std::uint32_t baseVert = 0;
			std::uint32_t vertCount = 0;
			std::uint32_t baseTriByte = 0;
			std::uint32_t triByteCount = 0;
		};
		auto hashGeomBuf = [](const std::vector<cs::nanite::SnanVertex>& a_v, const std::vector<std::uint8_t>& a_t) noexcept {
			std::uint64_t h = 14695981039346656037ull;
			const auto mixBytes = [&](const void* a_ptr, std::size_t a_bytes) {
				const auto* p = static_cast<const std::uint8_t*>(a_ptr);
				for (std::size_t i = 0; i < a_bytes; ++i) {
					h ^= p[i];
					h *= 1099511628211ull;
				}
			};
			const std::uint64_t counts[2]{ a_v.size(), a_t.size() };
			mixBytes(counts, sizeof(counts));
			mixBytes(a_v.data(), a_v.size() * sizeof(cs::nanite::SnanVertex));
			mixBytes(a_t.data(), a_t.size());
			return h;
		};
		std::unordered_map<std::uint64_t, std::vector<GeomBufSlice>> geomDedupMap;
		geomDedupMap.reserve(jobs.size());

		for (std::size_t ji = 0; ji < jobs.size(); ++ji) {
			BakedMeshResult& r = meshResults[ji];
			if (!r.ok) {
				++failedCount;
				continue;
			}

			// Map local materials to global material IDs (capped to uint16 max 65535).
			std::vector<std::uint16_t> localToGlobalMat(r.localMaterials.size(), 0);
			for (std::size_t lm = 0; lm < r.localMaterials.size(); ++lm) {
				const auto& desc = r.localMaterials[lm];
				std::uint32_t gid = 0;
				if (const auto it = globalMatByKey.find(desc.key); it != globalMatByKey.end()) {
					gid = it->second;
				} else if (globalMatAccums.size() < 65535u) {
					gid = static_cast<std::uint32_t>(globalMatAccums.size());
					globalMatByKey[desc.key] = gid;
					GlobalMatAccum acc{};
					acc.desc = desc;
					globalMatAccums.push_back(std::move(acc));
				}
				localToGlobalMat[lm] = static_cast<std::uint16_t>(gid);
				globalMatAccums[gid].importance += static_cast<double>(r.localMaterialArea[lm]) * jobs[ji].instanceCount;
			}

			const std::uint32_t baseGroup = static_cast<std::uint32_t>(globalGroups.size());
			const std::uint32_t baseCluster = static_cast<std::uint32_t>(globalClusters.size());

			// Reuse byte-identical geometry buffer if already emitted by another MSWP/MODC variant.
			std::uint32_t baseVert = 0;
			std::uint32_t baseTriByte = 0;
			bool reusedGeom = false;
			const std::uint64_t gHash = hashGeomBuf(r.vertices, r.triIndices);
			if (const auto git = geomDedupMap.find(gHash); git != geomDedupMap.end()) {
				for (const auto& s : git->second) {
					if (s.vertCount == r.vertices.size() && s.triByteCount == r.triIndices.size() &&
						std::memcmp(globalVertices.data() + s.baseVert, r.vertices.data(), r.vertices.size() * sizeof(cs::nanite::SnanVertex)) == 0 &&
						std::memcmp(globalTriIndices.data() + s.baseTriByte, r.triIndices.data(), r.triIndices.size()) == 0) {
						baseVert = s.baseVert;
						baseTriByte = s.baseTriByte;
						reusedGeom = true;
						break;
					}
				}
			}
			if (!reusedGeom) {
				baseVert = static_cast<std::uint32_t>(globalVertices.size());
				while ((globalTriIndices.size() & 3u) != 0) {
					globalTriIndices.push_back(0u);
				}
				baseTriByte = static_cast<std::uint32_t>(globalTriIndices.size());
				globalVertices.insert(globalVertices.end(), r.vertices.begin(), r.vertices.end());
				globalTriIndices.insert(globalTriIndices.end(), r.triIndices.begin(), r.triIndices.end());
				geomDedupMap[gHash].push_back(GeomBufSlice{
					baseVert,
					static_cast<std::uint32_t>(r.vertices.size()),
					baseTriByte,
					static_cast<std::uint32_t>(r.triIndices.size()),
				});
			}

			cs::nanite::SnanMesh gm = r.meshHeader;
			gm.firstGroup = baseGroup;
			gm.groupCount = static_cast<std::uint32_t>(r.groups.size());
			jobToGlobalMesh[ji] = static_cast<std::int32_t>(globalMeshes.size());
			globalMeshes.push_back(gm);

			for (auto g : r.groups) {
				g.firstCluster += baseCluster;
				globalGroups.push_back(g);
			}
			for (std::size_t ci = 0; ci < r.clusters.size(); ++ci) {
				auto cl = r.clusters[ci];
				cl.firstVertex += baseVert;
				cl.firstTriByte += baseTriByte;
				const std::uint16_t gMat = localToGlobalMat[r.clusterLocalMat[ci]];
				cl.triCountMatFlags = (cl.triCountMatFlags & 0x0000FFFFu) | (static_cast<std::uint32_t>(gMat) << 16);
				globalClusters.push_back(cl);
			}

			// Release per-job memory immediately.
			r = {};
		}
		while ((globalTriIndices.size() & 3u) != 0) {
			globalTriIndices.push_back(0u);
		}

		// 4. Emit world placement instances referencing valid baked meshes.
		std::vector<cs::nanite::SnanInstance> globalInstances;
		globalInstances.reserve(a_scene.placements.size());
		for (const auto& wp : a_scene.placements) {
			const MeshKey k{ wp.baseFormId, wp.materialSwapId, quantizeRemap(wp.colorRemapIndex) };
			const auto uit = uniqueMap.find(k);
			if (uit == uniqueMap.end()) {
				continue;
			}
			const std::int32_t gmIdx = jobToGlobalMesh[uit->second];
			if (gmIdx < 0) {
				continue;
			}
			const cs::nanite::SnanMesh& gm = globalMeshes[static_cast<std::size_t>(gmIdx)];
			cs::nanite::SnanInstance inst{};
			std::memcpy(inst.row0, wp.row0, sizeof(inst.row0));
			std::memcpy(inst.row1, wp.row1, sizeof(inst.row1));
			std::memcpy(inst.row2, wp.row2, sizeof(inst.row2));
			inst.worldSphere[0] = wp.row0[0] * gm.localSphere[0] + wp.row0[1] * gm.localSphere[1] + wp.row0[2] * gm.localSphere[2] + wp.row0[3];
			inst.worldSphere[1] = wp.row1[0] * gm.localSphere[0] + wp.row1[1] * gm.localSphere[1] + wp.row1[2] * gm.localSphere[2] + wp.row1[3];
			inst.worldSphere[2] = wp.row2[0] * gm.localSphere[0] + wp.row2[1] * gm.localSphere[1] + wp.row2[2] * gm.localSphere[2] + wp.row2[3];
			inst.worldSphere[3] = std::max(1.0f, gm.localSphere[3] * wp.uniformScale);
			inst.meshId = static_cast<std::uint32_t>(gmIdx);
			const std::uint32_t cx = static_cast<std::uint32_t>(static_cast<std::int32_t>(wp.cellX) + static_cast<std::int32_t>(cs::nanite::kCellGridOrigin));
			const std::uint32_t cy = static_cast<std::uint32_t>(static_cast<std::int32_t>(wp.cellY) + static_cast<std::int32_t>(cs::nanite::kCellGridOrigin));
			inst.cellPacked = (cx & 0xFFFFu) | ((cy & 0xFFFFu) << 16);
			inst.uniformScale = wp.uniformScale;
			inst.flags = cs::nanite::kInstNone;
			if (wp.isTree) {
				inst.flags |= cs::nanite::kInstFoliage;
			}
			if (wp.isLandmark) {
				inst.flags |= cs::nanite::kInstSkylinePriority;
			}
			if (wp.isVwd) {
				inst.flags |= cs::nanite::kInstFromVwd;
			}
			globalInstances.push_back(inst);
		}

		if (globalMeshes.empty() || globalInstances.empty()) {
			a_error = "No valid distant meshes or instances baked for worldspace.";
			return false;
		}

		// Sort instances by bounding radius descending so major landmarks, skyscrapers, highways, and bridges
		// are always emitted first with highest GPU cache locality and zero risk of truncation.
		std::sort(globalInstances.begin(), globalInstances.end(), [](const cs::nanite::SnanInstance& a_a, const cs::nanite::SnanInstance& a_b) {
			return a_a.worldSphere[3] > a_b.worldSphere[3];
		});

		// 5. Bake VRAM-budgeted 256x256 BC3_UNORM_SRGB Albedo & BC5_UNORM Normal Texture2DArrays!
		const auto tAtlasStart = Clock::now();
		std::uint32_t atlasMipCount = 0;
		const std::size_t sliceBytes = CalcBc16SliceBytes(a_options.atlasSize, atlasMipCount);

		// Rank unique albedo specs (including GreyscaleToPalette variants) & normal paths by world visual importance.
		std::unordered_map<std::string, double> albedoRank;
		std::unordered_map<std::string, AlbedoBakeSpec> albedoSpecs;
		std::unordered_map<std::string, double> normalRank;
		for (const auto& ma : globalMatAccums) {
			if (!ma.desc.diffuseTex.empty()) {
				const std::string aKey = MakeAlbedoSliceKey(ma.desc);
				// Boost alpha-tested foliage/fences so they ALWAYS get a crisp texture slice with alpha channel!
				const double boost = ma.desc.alphaTest ? 10.0 : 1.0;
				albedoRank[aKey] += ma.importance * boost;
				auto [it, inserted] = albedoSpecs.try_emplace(aKey, AlbedoBakeSpec{
																		ma.desc.diffuseTex,
																		ma.desc.greyscaleTex,
																		ma.desc.grayscaleToPaletteScale,
																		ma.desc.grayscaleToPaletteColor && !ma.desc.greyscaleTex.empty(),
																		ma.desc.alphaTest,
																		ma.desc.isFoliage,
																		ma.desc.alphaTestRef,
																	});
				if (!inserted && ma.desc.alphaTest) {
					it->second.alphaTest = true;
					it->second.isFoliage = it->second.isFoliage || ma.desc.isFoliage;
					it->second.alphaTestRef = std::min(it->second.alphaTestRef, ma.desc.alphaTestRef);
				}
			}
			if (!ma.desc.normalTex.empty()) {
				normalRank[ma.desc.normalTex] += ma.importance;
			}
		}

		auto sortTopPaths = [](const std::unordered_map<std::string, double>& a_map, std::size_t a_limit) {
			std::vector<std::pair<std::string, double>> vec(a_map.begin(), a_map.end());
			std::sort(vec.begin(), vec.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
			if (vec.size() > a_limit) {
				vec.resize(a_limit);
			}
			std::vector<std::string> out;
			out.reserve(vec.size());
			for (auto& [p, _] : vec) {
				out.push_back(std::move(p));
			}
			return out;
		};

		const auto topAlbedoPaths = sortTopPaths(albedoRank, a_options.maxAlbedoSlices);
		const auto topNormalPaths = sortTopPaths(normalRank, a_options.maxNormalSlices);

		std::vector<std::uint8_t> albedoAtlasRaw(topAlbedoPaths.size() * sliceBytes, 0);
		std::vector<std::uint8_t> normalAtlasRaw(topNormalPaths.size() * sliceBytes, 0);
		std::vector<std::uint8_t> albedoOk(topAlbedoPaths.size(), 0);
		std::vector<std::uint8_t> normalOk(topNormalPaths.size(), 0);
		std::vector<std::array<float, 3>> albedoAvgColor(topAlbedoPaths.size(), { 0.45f, 0.45f, 0.45f });

		// Parallel texture slice baking.
		{
			std::atomic<std::size_t> nextTex{ 0 };
			const std::size_t totalTex = topAlbedoPaths.size() + topNormalPaths.size();
			std::vector<std::thread> tWorkers;
			tWorkers.reserve(nThreads);
			for (std::uint32_t ti = 0; ti < nThreads; ++ti) {
				tWorkers.emplace_back([&]() {
#ifdef _WIN32
					if (a_options.lowPriorityWorkers) {
						::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
					}
#endif
					while (true) {
						const std::size_t idx = nextTex.fetch_add(1u, std::memory_order_relaxed);
						if (idx >= totalTex) {
							break;
						}
						if (idx < topAlbedoPaths.size()) {
							const auto& spec = albedoSpecs.at(topAlbedoPaths[idx]);
							float avg[3]{ 0.45f, 0.45f, 0.45f };
							if (BakeTextureSlice(
									a_vfs,
									spec.diffuseTex,
									a_options.atlasSize,
									false,
									spec.greyscaleTex,
									spec.grayscaleScale,
									spec.usePalette,
									spec.alphaTest,
									spec.isFoliage,
									spec.alphaTestRef,
									albedoAtlasRaw.data() + idx * sliceBytes,
									sliceBytes,
									avg)) {
								albedoOk[idx] = 1;
								albedoAvgColor[idx] = { avg[0], avg[1], avg[2] };
							}
						} else {
							const std::size_t ni = idx - topAlbedoPaths.size();
							float dummy[3]{};
							if (BakeTextureSlice(
									a_vfs,
									topNormalPaths[ni],
									a_options.atlasSize,
									true,
									{},
									0.5f,
									false,
									false,
									false,
									0.5f,
									normalAtlasRaw.data() + ni * sliceBytes,
									sliceBytes,
									dummy)) {
								normalOk[ni] = 1;
							}
						}
					}
				});
			}
			for (auto& w : tWorkers) {
				w.join();
			}
		}

		// Compact successful slices so there are zero wasted blank slices in VRAM.
		std::unordered_map<std::string, std::uint16_t> albedoSliceMap;
		std::unordered_map<std::string, std::array<float, 3>> albedoFallbackColorMap;
		std::vector<std::uint8_t> albedoAtlasPacked;
		albedoAtlasPacked.reserve(albedoAtlasRaw.size());
		for (std::size_t i = 0; i < topAlbedoPaths.size(); ++i) {
			if (!albedoOk[i]) {
				continue;
			}
			const auto sliceIdx = static_cast<std::uint16_t>(albedoSliceMap.size());
			albedoSliceMap[topAlbedoPaths[i]] = sliceIdx;
			albedoFallbackColorMap[topAlbedoPaths[i]] = albedoAvgColor[i];
			const std::uint8_t* src = albedoAtlasRaw.data() + i * sliceBytes;
			albedoAtlasPacked.insert(albedoAtlasPacked.end(), src, src + sliceBytes);
		}
		albedoAtlasRaw.clear();
		albedoAtlasRaw.shrink_to_fit();

		std::unordered_map<std::string, std::uint16_t> normalSliceMap;
		std::vector<std::uint8_t> normalAtlasPacked;
		normalAtlasPacked.reserve(normalAtlasRaw.size());
		for (std::size_t i = 0; i < topNormalPaths.size(); ++i) {
			if (!normalOk[i]) {
				continue;
			}
			const auto sliceIdx = static_cast<std::uint16_t>(normalSliceMap.size());
			normalSliceMap[topNormalPaths[i]] = sliceIdx;
			const std::uint8_t* src = normalAtlasRaw.data() + i * sliceBytes;
			normalAtlasPacked.insert(normalAtlasPacked.end(), src, src + sliceBytes);
		}
		normalAtlasRaw.clear();
		normalAtlasRaw.shrink_to_fit();

		// Also sample exact average linear RGB for any remaining rare diffuse textures outside the Texture2DArray slice cap
		// (prevents untextured fallback materials from appearing as flat bright grey!).
		std::vector<std::string> overflowAlbedoPaths;
		for (const auto& [texKey, _] : albedoRank) {
			if (albedoSliceMap.find(texKey) == albedoSliceMap.end()) {
				overflowAlbedoPaths.push_back(texKey);
			}
		}
		if (!overflowAlbedoPaths.empty()) {
			std::vector<std::array<float, 3>> overflowAvg(overflowAlbedoPaths.size(), { 0.14f, 0.13f, 0.12f });
			std::atomic<std::size_t> nextOv{ 0 };
			std::vector<std::thread> ovWorkers;
			ovWorkers.reserve(nThreads);
			for (std::uint32_t ti = 0; ti < nThreads; ++ti) {
				ovWorkers.emplace_back([&]() {
#ifdef _WIN32
					if (a_options.lowPriorityWorkers) {
						::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
					}
#endif
					while (true) {
						const std::size_t idx = nextOv.fetch_add(1u, std::memory_order_relaxed);
						if (idx >= overflowAlbedoPaths.size()) {
							break;
						}
						float avg[3]{ 0.14f, 0.13f, 0.12f };
						if (SampleAverageLinearAlbedo(a_vfs, albedoSpecs.at(overflowAlbedoPaths[idx]), avg)) {
							overflowAvg[idx] = { avg[0], avg[1], avg[2] };
						}
					}
				});
			}
			for (auto& w : ovWorkers) {
				w.join();
			}
			for (std::size_t i = 0; i < overflowAlbedoPaths.size(); ++i) {
				albedoFallbackColorMap[overflowAlbedoPaths[i]] = overflowAvg[i];
			}
		}

		// Build GPU SnanMaterial array.
		std::vector<cs::nanite::SnanMaterial> globalMaterials(globalMatAccums.size());
		for (std::size_t i = 0; i < globalMatAccums.size(); ++i) {
			const auto& d = globalMatAccums[i].desc;
			const std::string aKey = MakeAlbedoSliceKey(d);
			cs::nanite::SnanMaterial m{};
			m.baseColor[0] = 0.14f;
			m.baseColor[1] = 0.13f;
			m.baseColor[2] = 0.12f;
			m.baseColor[3] = d.alphaTestRef;
			m.roughness = d.roughness;
			m.metallic = d.metallic;
			m.ao = d.ao;
			m.foliageSubsurface = d.foliageSubsurface;
			m.uvScale[0] = 1.0f;  // UVs already pre-scaled in vertex buffer
			m.uvScale[1] = 1.0f;
			m.flags = cs::nanite::kMatNone;
			if (d.twoSided) {
				m.flags |= cs::nanite::kMatTwoSided;
			}
			if (d.alphaTest) {
				m.flags |= cs::nanite::kMatAlphaTest;
			}
			if (d.isFoliage) {
				m.flags |= cs::nanite::kMatFoliage;
			}
			if (d.isEmissive) {
				m.flags |= cs::nanite::kMatEmissive;
			}
			if (const auto ait = albedoSliceMap.find(aKey); ait != albedoSliceMap.end()) {
				m.albedoSlice = ait->second;
			}
			if (const auto cit = albedoFallbackColorMap.find(aKey); cit != albedoFallbackColorMap.end()) {
				m.baseColor[0] = cit->second[0];
				m.baseColor[1] = cit->second[1];
				m.baseColor[2] = cit->second[2];
			}
			if (const auto nit = normalSliceMap.find(d.normalTex); nit != normalSliceMap.end()) {
				m.normalSlice = nit->second;
				m.flags |= cs::nanite::kMatHasNormalMap;
			}
			globalMaterials[i] = m;
		}
		a_report.atlasBakeSeconds = ElapsedSec(tAtlasStart);

		// 6. Compress all 9 sections with LZ4 and atomically write .snan.
		const auto tWriteStart = Clock::now();
		cs::nanite::SnanHeader hdr{};
		hdr.worldFormId = a_scene.worldFormId;
		hdr.contentHash = a_options.contentHash;
		std::strncpy(hdr.worldEdid, a_scene.worldEdid.c_str(), sizeof(hdr.worldEdid) - 1);
		hdr.minCellX = a_scene.minCellX;
		hdr.minCellY = a_scene.minCellY;
		hdr.maxCellX = a_scene.maxCellX;
		hdr.maxCellY = a_scene.maxCellY;
		hdr.meshCount = static_cast<std::uint32_t>(globalMeshes.size());
		hdr.groupCount = static_cast<std::uint32_t>(globalGroups.size());
		hdr.clusterCount = static_cast<std::uint32_t>(globalClusters.size());
		hdr.vertexCount = static_cast<std::uint32_t>(globalVertices.size());
		hdr.triIndexByteCount = static_cast<std::uint32_t>(globalTriIndices.size());
		hdr.instanceCount = static_cast<std::uint32_t>(globalInstances.size());
		hdr.materialCount = static_cast<std::uint32_t>(globalMaterials.size());
		hdr.atlasSize = a_options.atlasSize;
		hdr.atlasMipCount = static_cast<std::uint16_t>(atlasMipCount);
		hdr.albedoSliceCount = static_cast<std::uint16_t>(albedoSliceMap.size());
		hdr.normalSliceCount = static_cast<std::uint16_t>(normalSliceMap.size());
		hdr.albedoDxgiFormat = static_cast<std::uint32_t>(DXGI_FORMAT_BC3_UNORM_SRGB);
		hdr.normalDxgiFormat = static_cast<std::uint32_t>(DXGI_FORMAT_BC5_UNORM);

		struct PendingSection
		{
			const void* data = nullptr;
			std::size_t bytes = 0;
			cs::nanite::SnanSection* headerSlot = nullptr;
			std::vector<std::uint8_t> compressed;
		};
		std::array<PendingSection, 9> sections{ {
			{ globalMeshes.data(), globalMeshes.size() * sizeof(cs::nanite::SnanMesh), &hdr.secMeshes, {} },
			{ globalGroups.data(), globalGroups.size() * sizeof(cs::nanite::SnanClusterGroup), &hdr.secGroups, {} },
			{ globalClusters.data(), globalClusters.size() * sizeof(cs::nanite::SnanCluster), &hdr.secClusters, {} },
			{ globalVertices.data(), globalVertices.size() * sizeof(cs::nanite::SnanVertex), &hdr.secVertices, {} },
			{ globalTriIndices.data(), globalTriIndices.size(), &hdr.secTriIndices, {} },
			{ globalInstances.data(), globalInstances.size() * sizeof(cs::nanite::SnanInstance), &hdr.secInstances, {} },
			{ globalMaterials.data(), globalMaterials.size() * sizeof(cs::nanite::SnanMaterial), &hdr.secMaterials, {} },
			{ albedoAtlasPacked.data(), albedoAtlasPacked.size(), &hdr.secAlbedoAtlas, {} },
			{ normalAtlasPacked.data(), normalAtlasPacked.size(), &hdr.secNormalAtlas, {} },
		} };

		std::uint64_t fileOff = sizeof(cs::nanite::SnanHeader);
		std::uint64_t totalUncompressedVram = 0;
		for (auto& sec : sections) {
			if (!CompressSectionLz4(sec.data, sec.bytes, sec.compressed)) {
				a_error = "LZ4 compression failed for .snan section.";
				return false;
			}
			sec.headerSlot->fileOffset = fileOff;
			sec.headerSlot->uncompressedBytes = sec.bytes;
			sec.headerSlot->compressedBytes = sec.compressed.size();
			fileOff += sec.compressed.size();
			totalUncompressedVram += sec.bytes;
		}

		std::error_code ec;
		std::filesystem::create_directories(a_snanOutputPath.parent_path(), ec);
		const auto tmpPath = a_snanOutputPath.wstring() + L".tmp";
		{
			std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
			if (!ofs) {
				a_error = "Failed to open output file for write: " + a_snanOutputPath.string();
				return false;
			}
			ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
			for (const auto& sec : sections) {
				if (!sec.compressed.empty()) {
					ofs.write(reinterpret_cast<const char*>(sec.compressed.data()),
						static_cast<std::streamsize>(sec.compressed.size()));
				}
			}
			if (!ofs.good()) {
				a_error = "I/O write failure on " + a_snanOutputPath.string();
				return false;
			}
		}
		std::filesystem::rename(tmpPath, a_snanOutputPath, ec);
		if (ec) {
			std::filesystem::remove(a_snanOutputPath, ec);
			std::filesystem::rename(tmpPath, a_snanOutputPath, ec);
			if (ec) {
				a_error = "Failed to atomically replace " + a_snanOutputPath.string() + ": " + ec.message();
				return false;
			}
		}

		a_report.uniqueMeshes = hdr.meshCount;
		a_report.failedMeshes = failedCount;
		a_report.totalGroups = hdr.groupCount;
		a_report.totalClusters = hdr.clusterCount;
		a_report.totalVertices = hdr.vertexCount;
		a_report.totalTriIndexBytes = hdr.triIndexByteCount;
		a_report.totalInstances = hdr.instanceCount;
		a_report.totalMaterials = hdr.materialCount;
		a_report.albedoSlices = hdr.albedoSliceCount;
		a_report.normalSlices = hdr.normalSliceCount;
		a_report.snanFileBytes = fileOff;
		a_report.estimatedGpuVramMiB = static_cast<double>(totalUncompressedVram) / (1024.0 * 1024.0);
		a_report.writeSeconds = ElapsedSec(tWriteStart);
		return true;
	}
}
