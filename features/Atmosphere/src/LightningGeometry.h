#pragma once

#include "World/Weather/Simulation.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

// Pure C++23 procedural 3D branching lightning bolt generator (zero D3D/engine dependencies for offline unit testing).
// Uses a Dielectric-Breakdown-inspired correlated stepped random walk + dense micro-crinkle subdivision (instead of
// uniform midpoint displacement along a straight chord) to reproduce real photographic lightning morphology:
//   - Rakov & Uman 2003 ("Lightning: Physics and Effects", ch. 4 & 9): irregular stepped-leader macro wandering with
//     opportunistic sharp lateral breakdown jogs, outward-sweeping dendritic forks, and extreme visual contrast between
//     the high-current return-stroke main channel and low-current aborted stepped-leader branches.
//   - Kim & Lin 2004 (Pacific Graphics, "Physically Based Animation and Rendering of Lightning"): dielectric breakdown
//     tortuosity (D ~ 1.30-1.35) and steep hierarchical width/intensity falloff across branch generations.
//   - NVIDIA DX10 SDK "Subdivision Lightning": watertight shared vertex tangents for zero-seam camera-facing ribbons.
namespace cs::features::atmosphere
{
	// GPU segment record matching FO4/Atmosphere/LightningBolt.hlsl (80 bytes, 16-byte aligned).
	struct alignas(16) LightningBoltSegment
	{
		float p0[3]{};       // camera-relative km (+X east, +Y north, +Z up)
		float width0 = 0.0f; // core half-width in km
		float p1[3]{};       // camera-relative km
		float width1 = 0.0f; // core half-width in km
		float t0[3]{};       // unit smooth miter tangent at p0
		float intensity0 = 0.0f;
		float t1[3]{};       // unit smooth miter tangent at p1
		float intensity1 = 0.0f;
		// x: generation (0 trunk, 1 primary, 2 secondary, 3 wisp), y: progress0 [0..1], z: progress1 [0..1], w: 1 if ground leg
		float meta[4]{};
	};
	static_assert(sizeof(LightningBoltSegment) == 80);

	struct LightningBoltSpec
	{
		cs::weather::lightning::BoltKind kind = cs::weather::lightning::BoltKind::kCloudToGround;
		std::uint32_t seed = 1;
		float anchorRelKm[3]{ 0.0f, 3.5f, 1.8f };  // bolt cloud-cavity anchor (WeatherLightningPos.xyz)
		float cloudBaseRelKm = 1.4f;               // cloud base altitude minus camera Z (km)
		float groundZRelKm = -0.25f;               // ground termination Z relative to camera (km)
	};

	inline constexpr std::size_t kMaxLightningBoltSegments = 2048;

	namespace detail
	{
		struct Vec3
		{
			float x = 0.0f, y = 0.0f, z = 0.0f;
		};

		[[nodiscard]] inline Vec3 operator+(Vec3 a, Vec3 b) noexcept { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
		[[nodiscard]] inline Vec3 operator-(Vec3 a, Vec3 b) noexcept { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
		[[nodiscard]] inline Vec3 operator*(Vec3 a, float s) noexcept { return { a.x * s, a.y * s, a.z * s }; }

		[[nodiscard]] inline float Dot(Vec3 a, Vec3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
		[[nodiscard]] inline Vec3 Cross(Vec3 a, Vec3 b) noexcept
		{
			return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
		}
		[[nodiscard]] inline float Length(Vec3 a) noexcept { return std::sqrt(Dot(a, a)); }
		[[nodiscard]] inline Vec3 Normalize(Vec3 a, Vec3 a_fallback = { 0.0f, 0.0f, -1.0f }) noexcept
		{
			const float len = Length(a);
			return len > 1e-6f ? a * (1.0f / len) : a_fallback;
		}

		[[nodiscard]] inline std::uint32_t SplitMix32(std::uint32_t& a_state) noexcept
		{
			a_state += 0x9E3779B9u;
			std::uint32_t z = a_state;
			z = (z ^ (z >> 16)) * 0x85EBCA6Bu;
			z = (z ^ (z >> 13)) * 0xC2B2AE35u;
			return z ^ (z >> 16);
		}

		[[nodiscard]] inline float Rand01(std::uint32_t& a_state) noexcept
		{
			return static_cast<float>(SplitMix32(a_state) >> 8) * (1.0f / 16777216.0f);
		}

		[[nodiscard]] inline float RandBell(std::uint32_t& a_state) noexcept
		{
			return (Rand01(a_state) + Rand01(a_state) + Rand01(a_state) - 1.5f) * 0.90f;
		}

		inline void OrthonormalBasis(Vec3 a_dir, Vec3 a_hintRight, Vec3& a_u, Vec3& a_v) noexcept
		{
			Vec3 u = a_hintRight - a_dir * Dot(a_hintRight, a_dir);
			if (Length(u) < 1e-3f) {
				const Vec3 alt = std::abs(a_dir.z) < 0.9f ? Vec3{ 0.0f, 0.0f, 1.0f } : Vec3{ 1.0f, 0.0f, 0.0f };
				u = Cross(a_dir, alt);
			}
			a_u = Normalize(u, { 1.0f, 0.0f, 0.0f });
			a_v = Normalize(Cross(a_dir, a_u), { 0.0f, 1.0f, 0.0f });
		}

		// Dense high-frequency electric micro-crinkle subdivision on top of a macro dielectric walk so no long straight
		// vector rods remain anywhere on the trunk or branches (fractal tortuosity D ~ 1.32, ref_cg_goldendale.jpg).
		inline void MicroCrinklePolyline(std::vector<Vec3>& a_points, int a_levels, float a_roughness, Vec3 a_screenRight,
			std::uint32_t& a_rng)
		{
			std::vector<Vec3> next;
			for (int lvl = 0; lvl < a_levels; ++lvl) {
				const float r = a_roughness * (1.0f + 0.16f * static_cast<float>(lvl));
				next.clear();
				next.reserve(a_points.size() * 2u);
				for (std::size_t i = 0; i + 1 < a_points.size(); ++i) {
					const Vec3 p0 = a_points[i];
					const Vec3 p1 = a_points[i + 1];
					const Vec3 delta = p1 - p0;
					const float segLen = Length(delta);
					const Vec3 dir = Normalize(delta);
					Vec3 u{}, v{};
					OrthonormalBasis(dir, a_screenRight, u, v);
					// Asymmetric off-center split (0.38..0.62) breaks uniform midpoint-displacement periodicity!
					const float split = 0.38f + 0.24f * Rand01(a_rng);
					const float amp = segLen * r;
					const float sharpJog = Rand01(a_rng) < 0.18f ? 1.55f : 1.0f;
					const Vec3 mid = p0 + delta * split + u * (RandBell(a_rng) * amp * sharpJog) + v * (RandBell(a_rng) * amp * 0.65f);
					next.push_back(p0);
					next.push_back(mid);
				}
				next.push_back(a_points.back());
				a_points.swap(next);
			}
		}

		// Dielectric-breakdown correlated stepped walk from a_start toward a_target: exhibits organic macro wandering,
		// sudden opportunistic sideways breakdown jogs (35-75 deg), and gentle electric-field convergence to ground.
		inline void GenerateDielectricWalk(Vec3 a_start, Vec3 a_target, int a_macroSteps, float a_wander, float a_jogChance,
			Vec3 a_screenRight, std::uint32_t& a_rng, std::vector<Vec3>& a_points, int a_microLevels = 3, float a_microRough = 0.23f)
		{
			a_points.clear();
			a_points.reserve(static_cast<std::size_t>(a_macroSteps + 1) << a_microLevels);
			a_points.push_back(a_start);

			Vec3 cur = a_start;
			Vec3 dir = Normalize(a_target - a_start);
			for (int s = 1; s < a_macroSteps; ++s) {
				const float frac = static_cast<float>(s) / static_cast<float>(a_macroSteps);
				const Vec3 toTarget = a_target - cur;
				const float remLen = Length(toTarget);
				const int remSteps = a_macroSteps - s + 1;
				const float stepLen = (remLen / static_cast<float>(remSteps)) * (0.72f + 0.56f * Rand01(a_rng));
				const Vec3 targetDir = Normalize(toTarget);

				Vec3 u{}, v{};
				OrthonormalBasis(targetDir, a_screenRight, u, v);
				// Stronger electric-field pull near ground attachment; freer meandering in the mid/upper storm air.
				const float pull = std::lerp(0.32f, 0.82f, frac * frac);
				const float lateralWander = a_wander * (1.0f - 0.55f * frac);
				const bool jog = frac > 0.08f && frac < 0.85f && Rand01(a_rng) < a_jogChance;
				const float jogMult = jog ? (1.8f + 0.9f * Rand01(a_rng)) : 1.0f;
				const float lateralKick = RandBell(a_rng) * lateralWander * jogMult;
				const float depthKick = RandBell(a_rng) * lateralWander * 0.55f;

				dir = Normalize(dir * (1.0f - pull) + targetDir * pull + u * lateralKick + v * depthKick);
				cur = cur + dir * stepLen;
				a_points.push_back(cur);
			}
			a_points.push_back(a_target);

			if (a_microLevels > 0)
				MicroCrinklePolyline(a_points, a_microLevels, a_microRough, a_screenRight, a_rng);
		}

		// Free outward-growing dielectric breakdown walk for dead-end branches: shoots outward away from parent trunk
		// with organic gravity/field droop and micro-crinkles, never folding back across the main trunk.
		inline void GenerateBranchWalk(Vec3 a_start, Vec3 a_initDir, Vec3 a_outwardBias, float a_totalLen, int a_macroSteps,
			float a_droop, float a_minZ, Vec3 a_screenRight, std::uint32_t& a_rng, std::vector<Vec3>& a_points, int a_microLevels = 3)
		{
			a_points.clear();
			a_points.reserve(static_cast<std::size_t>(a_macroSteps + 1) << a_microLevels);
			a_points.push_back(a_start);

			Vec3 cur = a_start;
			Vec3 dir = Normalize(a_initDir);
			const float baseStep = a_totalLen / static_cast<float>(std::max(a_macroSteps, 1));
			for (int s = 0; s < a_macroSteps; ++s) {
				const float frac = static_cast<float>(s) / static_cast<float>(std::max(a_macroSteps, 1));
				Vec3 u{}, v{};
				OrthonormalBasis(dir, a_screenRight, u, v);
				const float stepLen = baseStep * (0.68f + 0.64f * Rand01(a_rng));
				const bool jog = Rand01(a_rng) < 0.22f;
				const float spread = (jog ? 0.68f : 0.34f);
				// Keep branches drifting outward (away from trunk) and gradually drooping downward like real Lichtenberg trees.
				dir = Normalize(dir * 0.72f + a_outwardBias * (0.24f * (1.0f - 0.5f * frac)) + Vec3{ 0.0f, 0.0f, -a_droop * (0.35f + 0.65f * frac) } +
				                u * (RandBell(a_rng) * spread) + v * (RandBell(a_rng) * spread * 0.55f));
				cur = cur + dir * stepLen;
				if (cur.z < a_minZ)
					cur.z = a_minZ;
				a_points.push_back(cur);
			}

			if (a_microLevels > 0)
				MicroCrinklePolyline(a_points, a_microLevels, 0.25f, a_screenRight, a_rng);
		}

		// Emits watertight smooth-mitered ribbon segments from a polyline with subtle organic along-channel diameter
		// swelling/pinching (+/-20%) and dielectric bend hot-spots so channels read as real incandescent plasma.
		inline void EmitPolylineSegments(const std::vector<Vec3>& a_points, float a_widthStart, float a_widthEnd,
			float a_widthExp, float a_intensityStart, float a_intensityEnd, float a_taperExp, bool a_fadeStartTip, float a_generation,
			float a_progressStart, float a_progressEnd, bool a_groundLeg, std::uint32_t a_seed, std::vector<LightningBoltSegment>& a_out)
		{
			if (a_points.size() < 2)
				return;
			const std::size_t n = a_points.size();
			std::vector<Vec3> tangents(n);
			std::vector<float> bendBoost(n, 1.0f);
			for (std::size_t i = 0; i < n; ++i) {
				if (i == 0) {
					tangents[i] = Normalize(a_points[1] - a_points[0]);
				} else if (i + 1 == n) {
					tangents[i] = Normalize(a_points[n - 1] - a_points[n - 2]);
				} else {
					const Vec3 d0 = Normalize(a_points[i] - a_points[i - 1]);
					const Vec3 d1 = Normalize(a_points[i + 1] - a_points[i]);
					Vec3 sum = d0 + d1;
					tangents[i] = Length(sum) > 1e-4f ? Normalize(sum) : d0;
					const float turn = std::clamp(1.0f - Dot(d0, d1), 0.0f, 1.0f);
					bendBoost[i] = 1.0f + 0.24f * turn;
				}
			}

			const float phase = static_cast<float>(a_seed & 1023u) * 0.031f;
			const float invSegs = 1.0f / static_cast<float>(n - 1);
			auto evalWidth = [&](float u, float a_bend) {
				const float base = std::lerp(a_widthStart, a_widthEnd, std::pow(u, a_widthExp));
				// Organic multi-scale plasma swelling & pinching (+/-20%) matching real channel photographs.
				const float swell = 1.0f + 0.11f * std::sin(u * 13.0f + phase) + 0.06f * std::sin(u * 37.0f - phase * 1.9f) +
				                    0.04f * std::sin(u * 83.0f + phase * 3.1f);
				return (std::max)(base * swell * (0.95f + 0.12f * (a_bend - 1.0f)), 0.00006f);
			};
			for (std::size_t i = 0; i + 1 < n; ++i) {
				if (a_out.size() >= kMaxLightningBoltSegments)
					return;
				const float u0 = static_cast<float>(i) * invSegs;
				const float u1 = static_cast<float>(i + 1) * invSegs;
				auto evalIntensity = [&](float u, float a_bend) {
					const float base = std::lerp(a_intensityStart, a_intensityEnd, std::pow(u, a_taperExp)) * a_bend;
					if (a_fadeStartTip && u < 0.11f) {
						const float s = u / 0.11f;
						return base * (s * s * (3.0f - 2.0f * s));
					}
					return base;
				};
				LightningBoltSegment seg{};
				seg.p0[0] = a_points[i].x;
				seg.p0[1] = a_points[i].y;
				seg.p0[2] = a_points[i].z;
				seg.width0 = evalWidth(u0, bendBoost[i]);
				seg.p1[0] = a_points[i + 1].x;
				seg.p1[1] = a_points[i + 1].y;
				seg.p1[2] = a_points[i + 1].z;
				seg.width1 = evalWidth(u1, bendBoost[i + 1]);
				seg.t0[0] = tangents[i].x;
				seg.t0[1] = tangents[i].y;
				seg.t0[2] = tangents[i].z;
				seg.intensity0 = evalIntensity(u0, bendBoost[i]);
				seg.t1[0] = tangents[i + 1].x;
				seg.t1[1] = tangents[i + 1].y;
				seg.t1[2] = tangents[i + 1].z;
				seg.intensity1 = evalIntensity(u1, bendBoost[i + 1]);
				seg.meta[0] = a_generation;
				seg.meta[1] = std::lerp(a_progressStart, a_progressEnd, u0);
				seg.meta[2] = std::lerp(a_progressStart, a_progressEnd, u1);
				seg.meta[3] = a_groundLeg ? 1.0f : 0.0f;
				a_out.push_back(seg);
			}
		}
	}

	// Builds the complete 3D branching lightning polyline set for a strike (deterministic for a given seed).
	inline void GenerateLightningBolt(const LightningBoltSpec& a_spec, std::vector<LightningBoltSegment>& a_out)
	{
		using namespace detail;
		a_out.clear();
		if (a_spec.kind == cs::weather::lightning::BoltKind::kSheet)
			return;

		std::uint32_t rng = a_spec.seed != 0u ? a_spec.seed : 0x517CC1B7u;
		const Vec3 anchor{ a_spec.anchorRelKm[0], a_spec.anchorRelKm[1], a_spec.anchorRelKm[2] };
		const float horizDist = std::max(std::sqrt(anchor.x * anchor.x + anchor.y * anchor.y), 0.25f);
		const Vec3 viewDirXY{ anchor.x / horizDist, anchor.y / horizDist, 0.0f };
		const Vec3 screenRight{ viewDirXY.y, -viewDirXY.x, 0.0f };

		// Balanced sharp realistic return-stroke optical core radius (~1.35-1.65 m at 3.5 km; estimate calibrated
		// against ref_cg_goldendale.jpg & ref_cg_ocean.jpg so the main arc is commanding and electric without bloating
		// into an over-wide glowing tube).
		const float trunkWidth = (0.00135f + 0.00030f * Rand01(rng)) * std::clamp(horizDist / 3.5f, 0.72f, 1.50f);

		std::vector<Vec3> trunk;
		std::vector<Vec3> branchPts;
		std::vector<Vec3> twigPts;
		std::vector<Vec3> wispPts;

		if (a_spec.kind == cs::weather::lightning::BoltKind::kCloudToGround) {
			// Anchor deep enough into the illuminated cloud cavity so the top root dissolves softly into the cloud
			// without ever terminating as a blunt stick in clear air.
			const float topZ = std::max(anchor.z + 0.12f, a_spec.cloudBaseRelKm + 0.30f);
			const float botZ = std::min(a_spec.groundZRelKm, a_spec.cloudBaseRelKm - 0.60f);
			const float dropKm = std::max(topZ - botZ, 0.60f);

			const float slantRight = (Rand01(rng) * 2.0f - 1.0f) * dropKm * 0.26f;
			const float slantDepth = (Rand01(rng) * 2.0f - 1.0f) * dropKm * 0.14f;
			const Vec3 pTop{ anchor.x, anchor.y, topZ };
			const Vec3 pBot = Vec3{ anchor.x, anchor.y, botZ } + screenRight * slantRight + viewDirXY * slantDepth;

			// 16 macro dielectric walk steps x 2^3 micro-crinkles = 128 densely crinkled segments.
			// Continuous Kirchhoff current-division taper: trunk enters strong from cloud cavity (1.14x) and tapers
			// organically as major branches divide off down toward ground (0.82x), matching ref_cg_goldendale.jpg.
			GenerateDielectricWalk(pTop, pBot, 16, 0.66f, 0.22f, screenRight, rng, trunk, 3, 0.23f);
			EmitPolylineSegments(trunk, trunkWidth * 1.14f, trunkWidth * 0.82f, 0.92f, 1.0f, 0.94f, 1.0f, true, 0.0f, 0.0f, 1.0f, true,
				SplitMix32(rng), a_out);

			// Occasional asymmetric secondary ground fork (~25% of CG strikes, matching ref_cg_ocean.jpg right side:
			// smooth Kirchhoff branch-off from local trunk width).
			const bool hasTwinLeg = Rand01(rng) < 0.25f;
			if (hasTwinLeg) {
				const float spawnU = 0.26f + 0.28f * Rand01(rng);
				const std::size_t idx = std::clamp<std::size_t>(static_cast<std::size_t>(spawnU * static_cast<float>(trunk.size() - 1)), 4, trunk.size() - 5);
				const Vec3 start = trunk[idx];
				const float localTrunkW = std::lerp(trunkWidth * 1.14f, trunkWidth * 0.82f, std::pow(spawnU, 0.92f));
				const float side = Rand01(rng) < 0.5f ? -1.0f : 1.0f;
				const float sep = (0.20f + 0.22f * Rand01(rng)) * dropKm;
				const Vec3 twinEnd = Vec3{ start.x, start.y, botZ } + screenRight * (side * sep) + viewDirXY * ((Rand01(rng) - 0.5f) * sep * 0.6f);
				GenerateDielectricWalk(start, twinEnd, 10, 0.70f, 0.24f, screenRight, rng, branchPts, 3, 0.24f);
				EmitPolylineSegments(branchPts, localTrunkW * 0.60f, localTrunkW * 0.42f, 0.85f, 0.74f, 0.60f, 1.0f, false, 0.0f, spawnU, 1.0f, true,
					SplitMix32(rng), a_out);
			}

			// 5-6 outward-sweeping primary branches (gen 1) following continuous Kirchhoff/Murray current division:
			// attach smoothly at 0.48-0.60x local trunk width & 0.58-0.72x intensity, then taper progressively into
			// delicate dendritic tips — zero abrupt cliff between trunk and branches (ref_cg_goldendale.jpg & ref_cg_noaa.jpg).
			const int branchCount = 5 + static_cast<int>(SplitMix32(rng) % 2u);
			for (int b = 0; b < branchCount; ++b) {
				const float slotMin = 0.14f + 0.64f * (static_cast<float>(b) / static_cast<float>(branchCount));
				const float slotMax = 0.14f + 0.64f * (static_cast<float>(b + 1) / static_cast<float>(branchCount));
				const float spawnU = std::lerp(slotMin, slotMax, 0.18f + 0.64f * Rand01(rng));
				const std::size_t idx = std::clamp<std::size_t>(static_cast<std::size_t>(spawnU * static_cast<float>(trunk.size() - 1)), 4, trunk.size() - 5);
				const Vec3 start = trunk[idx];
				const Vec3 parentDir = Normalize(trunk[idx + 2] - trunk[idx - 2]);
				const float localTrunkW = std::lerp(trunkWidth * 1.14f, trunkWidth * 0.82f, std::pow(spawnU, 0.92f));

				// Alternate sides with wide outward sweep (36-74 deg) so branches carve dramatic dendritic silhouettes.
				const float side = ((b & 1) == 0 ? 1.0f : -1.0f) * (Rand01(rng) < 0.84f ? 1.0f : -1.0f);
				const float spreadRad = (36.0f + 38.0f * Rand01(rng)) * (3.14159265f / 180.0f);
				const float depthMix = (Rand01(rng) * 2.0f - 1.0f) * 0.42f;
				const Vec3 outward = Normalize(screenRight * side + viewDirXY * depthMix, screenRight);
				const Vec3 initDir = Normalize(parentDir * std::cos(spreadRad) + outward * std::sin(spreadRad));

				const float remaining = std::max(start.z - botZ, 0.30f);
				const float branchLen = (b <= 1 ? 0.55f : 0.38f) * remaining * (0.75f + 0.55f * Rand01(rng));
				GenerateBranchWalk(start, initDir, outward, branchLen, 7, 0.42f, botZ + 0.08f, screenRight, rng, branchPts, 3);

				const float progSpan = 0.26f + 0.22f * Rand01(rng);
				const float progEnd = std::min(0.99f, spawnU + progSpan);
				// Smooth Kirchhoff fork root (0.48-0.60x local trunk width, 0.58-0.72x intensity) tapering cleanly to tip.
				const float bWidth0 = localTrunkW * (0.48f + 0.12f * Rand01(rng));
				const float bWidthEnd = trunkWidth * 0.06f;
				const float bInt0 = 0.58f + 0.14f * Rand01(rng);
				EmitPolylineSegments(branchPts, bWidth0, bWidthEnd, 0.72f, bInt0, 0.0f, 1.08f, false, 1.0f, spawnU, progEnd, false,
					SplitMix32(rng), a_out);

				// 2-3 secondary branches (gen 2) smoothly cascading off local primary width & intensity.
				const int twigCount = 2 + static_cast<int>(Rand01(rng) < 0.50f);
				for (int tw = 0; tw < twigCount; ++tw) {
					const float twU = 0.18f + 0.56f * (static_cast<float>(tw) + 0.4f * Rand01(rng)) / static_cast<float>(twigCount);
					const std::size_t tIdx = std::clamp<std::size_t>(static_cast<std::size_t>(twU * static_cast<float>(branchPts.size() - 1)), 2, branchPts.size() - 3);
					const Vec3 tStart = branchPts[tIdx];
					const Vec3 bLocalDir = Normalize(branchPts[tIdx + 2] - branchPts[tIdx - 2]);
					const float localParentW = std::lerp(bWidth0, bWidthEnd, std::pow(twU, 0.72f));
					const float localParentI = std::lerp(bInt0, 0.0f, std::pow(twU, 1.08f));
					const float tSide = (tw & 1) == 0 ? side : -side * 0.45f;
					const float tSpread = (32.0f + 36.0f * Rand01(rng)) * (3.14159265f / 180.0f);
					const Vec3 tOut = Normalize(screenRight * tSide + viewDirXY * ((Rand01(rng) - 0.5f) * 0.5f), screenRight);
					const Vec3 tInitDir = Normalize(bLocalDir * std::cos(tSpread) + tOut * std::sin(tSpread));
					const float tLen = branchLen * (0.34f + 0.28f * Rand01(rng));
					GenerateBranchWalk(tStart, tInitDir, tOut, tLen, 5, 0.50f, botZ + 0.08f, screenRight, rng, twigPts, 2);

					const float tProg0 = std::lerp(spawnU, progEnd, twU);
					const float tProg1 = std::min(1.0f, tProg0 + 0.18f);
					const float twWidth0 = localParentW * (0.58f + 0.08f * Rand01(rng));
					const float twWidthEnd = trunkWidth * 0.032f;
					const float twInt0 = std::max(localParentI * (0.68f + 0.08f * Rand01(rng)), 0.20f);
					EmitPolylineSegments(twigPts, twWidth0, twWidthEnd, 0.72f, twInt0, 0.0f, 1.15f, false, 2.0f, tProg0, tProg1, false,
						SplitMix32(rng), a_out);

					// Delicate tertiary spider wisp (gen 3) off upper/middle secondary branches.
					if (tw == 0 && b < 4 && Rand01(rng) < 0.70f && twigPts.size() >= 6) {
						const float wU = 0.28f + 0.36f * Rand01(rng);
						const std::size_t wIdx = std::clamp<std::size_t>(static_cast<std::size_t>(wU * static_cast<float>(twigPts.size() - 1)), 1, twigPts.size() - 2);
						const Vec3 wStart = twigPts[wIdx];
						const float localTwW = std::lerp(twWidth0, twWidthEnd, std::pow(wU, 0.72f));
						const float localTwI = std::lerp(twInt0, 0.0f, std::pow(wU, 1.15f));
						const Vec3 wDir = Normalize(Normalize(twigPts[wIdx + 1] - twigPts[wIdx - 1]) * 0.65f + tOut * 0.55f + Vec3{ 0.0f, 0.0f, -0.35f });
						GenerateBranchWalk(wStart, wDir, tOut, tLen * 0.45f, 3, 0.55f, botZ + 0.08f, screenRight, rng, wispPts, 2);
						const float wProg0 = std::lerp(tProg0, tProg1, wU);
						EmitPolylineSegments(wispPts, localTwW * 0.62f, trunkWidth * 0.020f, 0.75f, std::max(localTwI * 0.68f, 0.12f), 0.0f, 1.20f, false, 3.0f,
							wProg0, std::min(1.0f, wProg0 + 0.12f), false, SplitMix32(rng), a_out);
					}
				}
			}
		} else if (a_spec.kind == cs::weather::lightning::BoltKind::kCloudCrawler) {
			// Dendritic horizontal/diagonal cloud-underside spider crawler (Mazur 1989; Rakov & Uman 2003 ch. 9):
			// dielectric walk with smooth Kirchhoff cascade from illuminated artery into spider tendrils.
			const float crawlSign = Rand01(rng) < 0.5f ? -1.0f : 1.0f;
			const float spanKm = 2.2f + 1.3f * Rand01(rng);
			const float baseZ = std::lerp(a_spec.cloudBaseRelKm + 0.06f, std::max(anchor.z, a_spec.cloudBaseRelKm + 0.12f), 0.40f) +
			                    (Rand01(rng) - 0.5f) * 0.10f;
			const Vec3 pStart{ anchor.x - screenRight.x * (crawlSign * spanKm * 0.28f), anchor.y - screenRight.y * (crawlSign * spanKm * 0.28f), baseZ + 0.06f };
			const Vec3 pEnd = pStart + screenRight * (crawlSign * spanKm) + viewDirXY * ((Rand01(rng) - 0.5f) * spanKm * 0.30f) +
			                  Vec3{ 0.0f, 0.0f, (Rand01(rng) - 0.50f) * 0.26f };

			const float icWidth = trunkWidth * 0.78f;
			GenerateDielectricWalk(pStart, pEnd, 16, 0.62f, 0.24f, Vec3{ 0.0f, 0.0f, 1.0f }, rng, trunk, 3, 0.23f);
			EmitPolylineSegments(trunk, icWidth * 1.06f, icWidth * 0.16f, 0.74f, 0.94f, 0.0f, 1.08f, true, 0.0f, 0.0f, 1.0f, false,
				SplitMix32(rng), a_out);

			const int branchCount = 4 + static_cast<int>(SplitMix32(rng) % 3u);
			for (int b = 0; b < branchCount; ++b) {
				const float spawnU = 0.10f + 0.64f * (static_cast<float>(b) + 0.45f * Rand01(rng)) / static_cast<float>(branchCount);
				const std::size_t idx = std::clamp<std::size_t>(static_cast<std::size_t>(spawnU * static_cast<float>(trunk.size() - 1)), 4, trunk.size() - 5);
				const Vec3 start = trunk[idx];
				const Vec3 parentDir = Normalize(trunk[idx + 2] - trunk[idx - 2]);
				const float localIcW = std::lerp(icWidth * 1.06f, icWidth * 0.16f, std::pow(spawnU, 0.74f));
				const float localIcI = std::lerp(0.94f, 0.0f, std::pow(spawnU, 1.08f));
				const float zSign = (b & 1) == 0 ? -0.85f : 0.70f;
				const float spread = (34.0f + 36.0f * Rand01(rng)) * (3.14159265f / 180.0f);
				const Vec3 outAxis = Normalize(Vec3{ 0.0f, 0.0f, zSign } + viewDirXY * ((Rand01(rng) - 0.5f) * 0.5f));
				const Vec3 bInitDir = Normalize(parentDir * std::cos(spread) + outAxis * std::sin(spread));
				const float bLen = spanKm * (0.24f + 0.26f * Rand01(rng));
				GenerateBranchWalk(start, bInitDir, outAxis, bLen, 6, 0.14f, a_spec.cloudBaseRelKm - 0.45f, Vec3{ 0.0f, 0.0f, 1.0f }, rng, branchPts, 3);

				const float progEnd = std::min(1.0f, spawnU + 0.34f);
				const float bWidth0 = localIcW * (0.52f + 0.10f * Rand01(rng));
				const float bWidthEnd = icWidth * 0.05f;
				const float bInt0 = std::max(localIcI * (0.64f + 0.10f * Rand01(rng)), 0.28f);
				EmitPolylineSegments(branchPts, bWidth0, bWidthEnd, 0.70f, bInt0, 0.0f, 1.12f, false, 1.0f, spawnU, progEnd, false,
					SplitMix32(rng), a_out);

				if (branchPts.size() >= 6) {
					const float twU = 0.28f + 0.38f * Rand01(rng);
					const std::size_t tIdx = std::clamp<std::size_t>(static_cast<std::size_t>(twU * static_cast<float>(branchPts.size() - 1)), 2, branchPts.size() - 3);
					const Vec3 tStart = branchPts[tIdx];
					const Vec3 bLocalDir = Normalize(branchPts[tIdx + 2] - branchPts[tIdx - 2]);
					const float localBW = std::lerp(bWidth0, bWidthEnd, std::pow(twU, 0.70f));
					const float localBI = std::lerp(bInt0, 0.0f, std::pow(twU, 1.12f));
					const Vec3 tOut = Normalize(Vec3{ 0.0f, 0.0f, -zSign } + screenRight * (crawlSign * 0.45f));
					const Vec3 tDir = Normalize(bLocalDir * 0.68f + tOut * 0.73f);
					GenerateBranchWalk(tStart, tDir, tOut, bLen * 0.44f, 4, 0.18f, a_spec.cloudBaseRelKm - 0.45f, Vec3{ 0.0f, 0.0f, 1.0f }, rng, twigPts, 2);
					const float tProg0 = std::lerp(spawnU, progEnd, twU);
					EmitPolylineSegments(twigPts, localBW * 0.58f, icWidth * 0.03f, 0.72f, std::max(localBI * 0.66f, 0.16f), 0.0f, 1.20f, false, 2.0f, tProg0,
						std::min(1.0f, tProg0 + 0.18f), false, SplitMix32(rng), a_out);
				}
			}
		}
	}
}
