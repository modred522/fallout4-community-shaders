// SPDX-License-Identifier: GPL-3.0-only
// Phase F3: Next-Gen 4-Layer Hierarchical Physical Foliage Wind (Vertex-Stage Consumer).
// - Driven by WeatherCore's single physical wind model via 256x256 (128 m x 128 m) toroidal 2D gust field
//   (FoliageWindCurr / FoliageWindPrev at t126..t127, reusing hardware WRAP bilinear sampler s12).
// - Four physically decoupled layers (CryEngine 3 / Ghost of Tsushima / UE 5.7 Interactive Foliage paradigm):
//     L3: 2D world-space traveling gust wave fronts & eddies (smooth analytical fallback beyond 64 m radius).
//     L0: Whole-tree Euler-Bernoulli cantilever trunk bend + arc-length preservation (bit-identical on bark & leaves).
//     L1: Spatially coherent per-branch independent-phase sway & cross-wind vortex oscillation.
//     L2: Wind-speed-scaled vortex-induced leaf-edge flutter (strictly gated to outer margins; replaces stock normal puff).
//     L-Grass: 2D traveling grass waves + gust flattening + clump bounce + arc-length preservation.
// - All harmonic oscillators use constant structural eigenfrequencies (independent of instantaneous wind speed) while
//   higher-harmonic amplitudes scale with wind load, guaranteeing C-infinity smooth motion even after 10,000+ seconds.

#ifndef FO4_FOLIAGE_WIND_HLSLI
#define FO4_FOLIAGE_WIND_HLSLI

#if defined(BSDFPREPASS_VS_SOURCE) || defined(BSUTILITY_TREE_VS_SOURCE)

namespace FO4Foliage
{
	Texture2D<float4> FoliageWindCurr : register(t126);
	Texture2D<float4> FoliageWindPrev : register(t127);

	float WindStrength()
	{
		return max(FO4SharedData::FoliageWindParams0.x, 0.0);
	}

	float TrunkBendStrength()
	{
		return max(FO4SharedData::FoliageWindParams0.y, 0.0);
	}

	float BranchSwayStrength()
	{
		return max(FO4SharedData::FoliageWindParams0.z, 0.0);
	}

	float LeafFlutterStrength()
	{
		return max(FO4SharedData::FoliageWindParams0.w, 0.0);
	}

	float GrassWindStrength()
	{
		return max(FO4SharedData::FoliageWindParams1.x, 0.0);
	}

	float WindClockCurr()
	{
		return FO4SharedData::FoliageWindParams1.y;
	}

	float WindClockPrev()
	{
		return FO4SharedData::FoliageWindParams1.z;
	}

	float WindHash21(float2 a_p)
	{
		a_p = frac(a_p * float2(0.1031, 0.1030));
		a_p += dot(a_p, a_p.yx + 33.33);
		return frac((a_p.x + a_p.y) * a_p.x);
	}

	float WindHash31(float3 a_p)
	{
		a_p = frac(a_p * 0.1031);
		a_p += dot(a_p, a_p.yzx + 33.33);
		return frac((a_p.x + a_p.y) * a_p.z);
	}

	// Unit-slope physical stiffness soft-clamp: exact 1:1 slope at small deflections, smoothly saturates at a_maxM.
	float2 WindSoftClamp2D(float2 a_dispM, float a_maxM)
	{
		const float lenSq = dot(a_dispM, a_dispM);
		if (lenSq <= 1e-10)
			return 0.0.xx;
		return a_dispM * (a_maxM * rsqrt(lenSq + a_maxM * a_maxM));
	}

	// Exact arc-length preserving bend: curves horizontal displacement along a circular arc instead of stretching geometry.
	float3 WindBendArcUnits(float2 a_dispXYMeters, float a_armMeters)
	{
		const float d2 = dot(a_dispXYMeters, a_dispXYMeters);
		if (d2 <= 1e-8)
			return 0.0.xxx;
		const float arm = max(a_armMeters, 0.35);
		const float dzMeters = -(arm - sqrt(max(arm * arm - d2, 0.20 * arm * arm)));
		return float3(a_dispXYMeters.x, a_dispXYMeters.y, dzMeters) * 70.0;
	}

	// Samples local 2D traveling wind gust field (1 hardware bilinear tap), smoothly blending into analytical
	// WeatherCore global wind at the 64 m outer boundary so distant horizon trees never pop or freeze.
	float4 SampleWindField(Texture2D<float4> a_windTex, float2 a_absWorldXYUnits)
	{
		const float2 globalVel = FO4SharedData::WeatherWindState.xy;
		const float globalGust = saturate(FO4SharedData::WeatherWindState.z);
		const float4 fallbackWind = float4(globalVel, globalGust * 0.65, 0.0);

		const float invWorldUnits = FO4SharedData::FoliageWindParams1.w;
		if (invWorldUnits <= 1e-8)
			return fallbackWind;

		const float2 winUV = (a_absWorldXYUnits - FO4SharedData::FoliageWindOrigin.xy) * invWorldUnits;
		if (any(winUV <= 0.0) || any(winUV >= 1.0))
			return fallbackWind;

		const float edgeDist = min(min(winUV.x, 1.0 - winUV.x), min(winUV.y, 1.0 - winUV.y));
		const float winWeight = smoothstep(0.0, 0.08, edgeDist);
		const float2 toroidalUV = frac(winUV + FO4SharedData::FoliageWindOrigin.zw);
		const float4 fieldWind = a_windTex.SampleLevel(FoliageBendWrapSampler, toroidalUV, 0.0);
		return lerp(fallbackWind, fieldWind, winWeight);
	}

	// Evaluates L0 (whole-tree cantilever trunk sway) + L1 (independent per-branch sway) + L2 (vortex leaf-edge flutter)
	// in world units (FO4 units, 70 units/m). Returns displacement to add to world-space vertex position.
	// Note: L0 uses ONLY treeOriginAbs + localPos.z + windAtRoot so trunk (bark) and leaves share bit-identical L0 bend.
	float3 EvaluateTreeWindUnits(
		float3 a_treeOriginAbsUnits,
		float3 a_absWorldPosUnits,
		float3 a_localPosUnits,
		float3 a_localNormal,
		float a_vcAlpha,
		Texture2D<float4> a_windTex,
		float a_clockSec)
	{
		const float globalScale = WindStrength();
		if (globalScale <= 1e-4)
			return 0.0.xxx;

		// Sample wind at trunk base for coherent L0 whole-tree sway.
		const float4 rootWind = SampleWindField(a_windTex, a_treeOriginAbsUnits.xy);
		const float rootSpeed = length(rootWind.xy);
		if (rootSpeed <= 0.04)
			return 0.0.xxx;

		const float2 rootDir = rootWind.xy / rootSpeed;
		const float2 rootCross = float2(-rootDir.y, rootDir.x);

		// Deterministic per-tree phase seed from world root position (resolution-independent, negative-coord safe).
		const float treeSeed = WindHash21(floor(a_treeOriginAbsUnits.xy * (1.0 / 70.0) + 0.5)) * 6.2831853;

		// ---- L0: Whole-Tree Euler-Bernoulli Cantilever Trunk Sway (bit-identical on bark & leaf shapes!) ----
		// - MERGE_INSTANCED (precombined multi-tree canopy batches): localPos.z is in merged cell space rather than
		//   height above an individual tree root, and static trunks live in separate non-TREE_ANIM batches -> disable
		//   L0 cantilever so neither split-mesh canopies detach nor high-elevation merged shrubs get tall-tree bend.
		// - Articulated rigs with opaque TREE_ANIM bark trunks (IsWholeTreeCantileverActive() == true): full L0 bends
		//   bark (vc.a == 0) and leaves bit-identically.
		// - Vanilla / leaf-only rigs without opaque TREE_ANIM bark (IsWholeTreeCantileverActive() == false): gate L0
		//   smoothly by vc.a so trunk-junction roots (vc.a == 0) stay 100% pinned to stationary trunks.
#	ifdef MERGE_INSTANCED
		const float l0AttachGate = 0.0;
#	else
		const float l0AttachGate = IsWholeTreeCantileverActive() ? 1.0 : smoothstep(0.04, 0.45, saturate(a_vcAlpha));
#	endif
		const float hMeters = max(a_localPosUnits.z, 0.0) * (1.0 / 70.0);
		float3 totalDispUnits = 0.0.xxx;
		const float trunkScale = TrunkBendStrength() * globalScale * l0AttachGate;
		if (hMeters > 0.05 && trunkScale > 1e-4) {
			// Normalized cantilever deflection: 0 at root skirt (z <= 0), gentle curve mid-bole, full sway at 18-24 m crown.
			const float hNorm = saturate(hMeters / 18.0);
			const float cantilever = pow(hNorm, 1.75) * min(hMeters / 12.0, 2.0);

			// Physical wind pressure scales nonlinearly with speed (calm ~2.5 m/s -> 0.09 m; breeze ~5 m/s -> 0.25 m; gale ~10.5 m/s -> 0.70 m).
			const float windLoad = saturate(rootSpeed / 10.5);
			const float pressure = windLoad * (0.28 + 0.72 * windLoad) * (0.65 + 0.55 * rootWind.z);

			// Constant structural eigenfrequency per tree (period ~4.3-7.0 s); storm load excites the 2nd harmonic amplitude.
			const float trunkOmega = 1.18 + 0.28 * sin(treeSeed);
			const float primarySwing = sin(a_clockSec * trunkOmega + treeSeed);
			const float secondarySwing = sin(a_clockSec * (trunkOmega * 1.87) + treeSeed * 2.13);
			const float swayOsc = 0.54 + 0.34 * primarySwing + 0.14 * windLoad * secondarySwing;
			const float crossOsc = 0.20 * sin(a_clockSec * (trunkOmega * 0.71) + treeSeed * 1.7) + 0.22 * rootWind.w;

			float2 trunkDispM = (rootDir * swayOsc + rootCross * crossOsc) * (pressure * cantilever * 0.75 * trunkScale);
			// Unit-slope stiffness soft-cap (0.82 m max at crown top) preserves serene breeze while capping gale bend.
			trunkDispM = WindSoftClamp2D(trunkDispM, 0.82);
			totalDispUnits += WindBendArcUnits(trunkDispM, max(hMeters, 2.0));
		}

		// ---- L1 & L2: Branch Independent Sway + Vortex Leaf-Edge Flutter (strictly 0 on rigid trunks vc.a == 0!) ----
		const float vc = saturate(a_vcAlpha);
		if (vc <= 0.04)
			return totalDispUnits;

		// Sample local 2D gust field at the vertex's world position so traveling gusts sweep across wide crowns!
		const float4 localWind = SampleWindField(a_windTex, a_absWorldPosUnits.xy);
		const float localSpeed = length(localWind.xy);
		const float2 localDir = (localSpeed > 0.04) ? (localWind.xy / localSpeed) : rootDir;
		const float2 localCross = float2(-localDir.y, localDir.x);
		const float localLoad = saturate(localSpeed / 10.5);

		// Spatially coherent branch-cluster phase (~1.6 m wavelength in local space so each limb oscillates out of phase
		// while vertices inside the same leaf card stay 100% coherent and never tear apart).
		const float3 localM = a_localPosUnits * (1.0 / 70.0);
		const float branchPhase =
			treeSeed +
			dot(localM, float3(1.15, 0.93, 0.68)) +
			sin(localM.x * 0.85 - localM.y * 0.95) * 1.45;

		// ---- L1: Independent Per-Branch Sway (smoothstep(0.06, 0.68, vc.a)) ----
		const float branchScale = BranchSwayStrength() * globalScale;
		const float branchFlex = smoothstep(0.06, 0.68, vc);
		if (branchFlex > 1e-4 && branchScale > 1e-4) {
			// Constant branch eigenfrequency (period ~2.6-3.8 s); storm load mixes in faster 2nd harmonic amplitude.
			const float branchOmega = 2.05 + 0.40 * sin(treeSeed * 1.43);
			const float waveMain = sin(a_clockSec * branchOmega + branchPhase);
			const float waveSub = sin(a_clockSec * (branchOmega * 1.71) + branchPhase * 1.37 + 1.1);
			const float subMix = 0.22 + 0.24 * localLoad;
			const float alongSwing = 0.36 + 0.64 * (waveMain * (1.0 - subMix) + waveSub * subMix);
			const float crossSwing = cos(a_clockSec * (branchOmega * 0.83) + branchPhase * 1.19) * 0.55 + localWind.w * 0.38;

			const float branchAmpM = localLoad * (0.24 + 0.76 * localLoad) * (0.58 + 0.62 * localWind.z) * 0.42 * branchFlex * branchScale;
			float2 branchDispM = WindSoftClamp2D((localDir * alongSwing + localCross * crossSwing) * branchAmpM, 0.42);
			// Gentle vertical branch bobbing coupled with arc-length preservation.
			float3 branchUnits = WindBendArcUnits(branchDispM, 1.50);
			branchUnits.z += (waveSub * 0.22 * branchAmpM) * 70.0;
			totalDispUnits += branchUnits;
		}

		// ---- L2: Vortex-Induced Leaf-Edge High-Frequency Flutter (strictly outer margins vc.a > 0.42!) ----
		const float flutterScale = LeafFlutterStrength() * globalScale;
		const float flutterFlex = smoothstep(0.42, 0.96, vc);
		const float flutterWindGate = saturate((localSpeed - 0.85) / 8.5);
		if (flutterFlex > 1e-4 && flutterScale > 1e-4 && flutterWindGate > 1e-4) {
			// High-frequency spatial-temporal phase varying across leaf blades (~0.25 m scale).
			const float leafPhase = branchPhase * 2.3 + dot(localM, float3(8.5, 11.3, 6.7));
			// Constant vortex shedding eigenfrequency (~1.4-2.2 Hz primary + 2.1-3.3 Hz harmonic) for clean 60fps readability.
			const float flutterOmega = 11.5 + 2.5 * sin(treeSeed * 2.17);
			const float f1 = sin(a_clockSec * flutterOmega + leafPhase);
			const float f2 = cos(a_clockSec * (flutterOmega * 1.47) + leafPhase * 0.73 + 2.1);

			// Directional tangential/cross-blade flutter (NOT isotropic normal ballooning!).
			const float3 nUnit = normalize(a_localNormal + float3(0.0, 0.0, 1e-4));
			const float3 windVec3 = float3(localDir.x, localDir.y, 0.0);
			const float3 edgeRoll = normalize(cross(nUnit, windVec3) + float3(localCross.x, localCross.y, 0.25) * 0.25);
			const float3 edgeTip = normalize(cross(edgeRoll, nUnit) + float3(0.0, 0.0, 0.25));

			// Quiet in calm breeze (~0.7-1.3 cm), erupts briskly when a traveling gust surge hits (up to ~4.5 cm).
			const float gustBurst = 0.35 + 1.00 * localWind.z;
			const float flutterAmpM = min(flutterWindGate * gustBurst * flutterFlex * 0.032 * flutterScale, 0.052);
			totalDispUnits += (edgeRoll * f1 + edgeTip * (f2 * 0.65)) * (flutterAmpM * 70.0);
		}

		return totalDispUnits;
	}

	// Evaluates traveling 2D grass waves + gust flattening + per-clump bounce + blade-tip flutter + arc-length bend.
	// Returns displacement in FO4 world/grass-local units (70 units/m) and a subtle normal tilt vector.
	float3 EvaluateGrassWindUnits(
		float2 a_absGrassRootXYUnits,
		float3 a_localPlacedUnits,
		float a_vcAlpha,
		Texture2D<float4> a_windTex,
		float a_clockSec,
		out float3 a_normalTilt)
	{
		a_normalTilt = 0.0.xxx;
		const float grassScale = GrassWindStrength() * WindStrength();
		const float flex = pow(saturate(a_vcAlpha), 1.35);
		if (grassScale <= 1e-4 || flex <= 1e-4)
			return 0.0.xxx;

		const float4 localWind = SampleWindField(a_windTex, a_absGrassRootXYUnits);
		const float speed = length(localWind.xy);
		if (speed <= 0.04)
			return 0.0.xxx;

		const float2 windDir = localWind.xy / speed;
		const float2 crossDir = float2(-windDir.y, windDir.x);
		const float load = saturate(speed / 9.5);

		// Per-clump & per-blade spatial phase so neighboring stalks dance organically inside each traveling wave crest.
		const float2 rootM = a_absGrassRootXYUnits * (1.0 / 70.0);
		const float clumpSeed = WindHash21(floor(rootM * 1.6)) * 6.2831853;
		const float clumpPhase = clumpSeed + dot(a_localPlacedUnits.xy * (1.0 / 70.0), float2(2.7, 3.1));

		// 1) Traveling gust wave lean & flattening (visible sweeping "grass waves" aligned with WeatherCore wind).
		const float leanMagM = load * (0.26 + 0.74 * load) * (0.38 + 1.12 * localWind.z) * 0.58 * grassScale;

		// 2) Constant clump stalk eigenfrequency (~1.85-2.7 s period) + load-weighted gust ripple.
		const float swayOmega = 2.85 + 0.55 * sin(clumpSeed);
		const float swayWave = sin(a_clockSec * swayOmega + clumpPhase);
		const float gustRipple = sin(a_clockSec * (swayOmega * 1.93) + clumpPhase * 1.41);
		const float stalkOsc = swayWave * (0.76 - 0.18 * load) + gustRipple * (0.24 + 0.18 * load);
		const float crossWave = cos(a_clockSec * (swayOmega * 0.79) + clumpPhase * 1.29);

		// 3) Crisp blade-tip micro-flutter during gusts (constant eigenfrequency, gust-gated amplitude).
		const float tipFlutter = sin(a_clockSec * 12.2 + clumpPhase * 2.1) *
		                         saturate((speed - 1.0) / 8.0) * (0.35 + 0.85 * localWind.z) *
		                         0.022 * (flex * flex) * grassScale;

		float2 dispXYM =
			windDir * (leanMagM * (0.62 + 0.38 * stalkOsc) + tipFlutter) +
			crossDir * (leanMagM * (0.24 * crossWave + 0.24 * localWind.w));
		dispXYM *= flex;

		// Unit-slope soft-clamp to physical blade arm (0.44 m) so breeze stays gentle while gales never stretch ribbons.
		dispXYM = WindSoftClamp2D(dispXYM, 0.44);

		// Subtle lighting normal tilt proportional to bend lean (matches real light shimmer rolling down grass waves!).
		a_normalTilt = float3(dispXYM.x, dispXYM.y, 0.0) * 1.15;
		return WindBendArcUnits(dispXYM, 0.50);
	}
}

#endif
#endif
