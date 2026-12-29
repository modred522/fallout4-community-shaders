// SPDX-License-Identifier: GPL-3.0-only
// Phase F2: Unified physical spring-damper 2D vector displacement field for grass, shrubs & low branches.
// - 256x256 toroidal world-space grid (32 m x 32 m, 0.125 m/texel), bitwise-wrapped (& 255u) so negative
//   world coordinates (e.g. x = -80,000) work identically to positive coordinates.
// - Premultiplied (dx_m, dy_m, actorBaseZ_rel_m * active, active) in RGBA16F guarantees exact hardware
//   bilinear interpolation of vertical contact height without empty-texel sentinel poisoning.
// - Damped harmonic oscillator (2 semi-implicit Euler substeps, dt <= 1/30 s) with directional parting
//   and stride wake (Ghost of Tsushima / TLOU2 interactive foliage paradigm).

cbuffer BendFieldCB : register(b0)
{
	int2 OriginCell;
	int2 PrevOriginCell;
	float FieldRefZUnits;
	float DeltaTime;
	float Stiffness;
	float Damping;
	uint CapsuleCount;
	uint ResetField;
	float MaxBendMeters;
	float Pad0;
};

struct BendCapsule
{
	// xyz = absolute world foot/base position (FO4 units), w = capsule body radius (meters)
	float4 PosAndRadius;
	// xy = smoothed horizontal velocity (m/s), z = capsule height (meters), w = push strength multiplier
	float4 VelAndHeight;
};

StructuredBuffer<BendCapsule> Capsules : register(t0);
Texture2D<float4> PrevDispTex : register(t1);

RWTexture2D<float4> CurrDispTex : register(u0);
RWTexture2D<float4> VelTex : register(u1);

static const uint kFieldSize = 256u;
static const uint kFieldMask = 255u;
static const float kCellUnits = 8.75;  // 0.125 m * 70 FO4 units/m
static const float kUnitsToMeters = 1.0 / 70.0;

float2 Hash22(int2 a_p)
{
	float2 p = float2(a_p);
	float h1 = frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453);
	float h2 = frac(sin(dot(p, float2(269.5, 183.3))) * 43758.5453);
	float ang = h1 * 6.2831853 + h2 * 0.5;
	float s, c;
	sincos(ang, s, c);
	return float2(c, s);
}

[numthreads(8, 8, 1)] void main(uint3 a_tid : SV_DispatchThreadID) {
	if (any(a_tid.xy >= kFieldSize))
		return;

	// Exact unsigned bitwise toroidal coordinate mapping (immune to negative world coordinates).
	const uint2 wrapOrigin = uint2(OriginCell) & kFieldMask;
	const uint2 localCell = (a_tid.xy - wrapOrigin) & kFieldMask;
	const int2 worldCell = OriginCell + int2(localCell);

	const bool wasValid = (ResetField == 0u) &&
	                      (worldCell.x >= PrevOriginCell.x) && (worldCell.x < PrevOriginCell.x + int(kFieldSize)) &&
	                      (worldCell.y >= PrevOriginCell.y) && (worldCell.y < PrevOriginCell.y + int(kFieldSize));

	float2 disp = 0.0.xx;
	float2 vel = 0.0.xx;
	float baseZRelM = 0.0;
	float active = 0.0;

	if (wasValid) {
		const float4 prevDisp = PrevDispTex.Load(int3(a_tid.xy, 0));
		const float4 prevVel = VelTex[a_tid.xy];
		disp = prevDisp.xy;
		active = saturate(prevDisp.w);
		baseZRelM = (active > 1e-3) ? (prevDisp.z / active) : 0.0;
		vel = prevVel.xy;
	}

	// Center of this world texel in absolute FO4 world units.
	const float2 texelWorldXY = (float2(worldCell) + 0.5) * kCellUnits;

	float2 pushTarget = 0.0.xx;
	float weightSum = 0.0;
	float baseZAccum = 0.0;
	bool hit = false;

	[loop] for (uint i = 0u; i < CapsuleCount; ++i)
	{
		const BendCapsule cap = Capsules[i];
		const float2 deltaM = (texelWorldXY - cap.PosAndRadius.xy) * kUnitsToMeters;
		const float radiusM = max(cap.PosAndRadius.w, 0.20);
		// Outer soft cushion extends 1.90x capsule radius (~0.80 m for human) for graceful parting before body contact.
		const float reachM = radiusM * 1.90;
		const float distSq = dot(deltaM, deltaM);
		if (distSq >= reachM * reachM)
			continue;

		const float dist = sqrt(max(distSq, 1e-8));
		// Smooth physical clearance plateau inside body core so blades clear legs/boots instead of clipping through.
		const float coreT = saturate(1.0 - (dist - radiusM * 0.25) / max(reachM - radiusM * 0.25, 0.15));
		const float falloff = coreT * coreT * (3.0 - 2.0 * coreT);

		const float2 capVel = cap.VelAndHeight.xy;
		const float speed = length(capVel);
		float2 radialDir = (dist > 0.03) ? (deltaM / dist) : Hash22(worldCell);

		// Near actor centerline while moving: blend perpendicular parting so grass/shrubs split cleanly
		// left and right along the stride instead of smashing straight down into the soil.
		float2 pushDir = radialDir;
		float2 wake = 0.0.xx;
		if (speed > 0.15) {
			const float2 velDir = capVel / speed;
			const float2 sideDir = float2(-velDir.y, velDir.x);
			const float sideSign = (dot(deltaM, sideDir) >= 0.0) ? 1.0 : -1.0;
			const float centerBias = saturate(1.0 - dist / max(radiusM * 0.75, 0.15));
			pushDir = normalize(lerp(radialDir, sideDir * sideSign, centerBias * 0.75) + 1e-5);
			wake = velDir * min(speed, 6.0) * 0.18;
		}

		// Physical capsule clearance displacement: pushes vertices near/inside body radius smoothly outside leg volume.
		const float clearanceM = max(radiusM * 1.38 - dist * 0.42, 0.26 * (radiusM / 0.42));
		const float capStrength = max(cap.VelAndHeight.w, 0.0);
		pushTarget += (pushDir * clearanceM + wake) * (falloff * capStrength);

		const float capBaseZRelM = (cap.PosAndRadius.z - FieldRefZUnits) * kUnitsToMeters;
		baseZAccum += capBaseZRelM * falloff;
		weightSum += falloff;
		hit = true;
	}

	const float dt = clamp(DeltaTime, 0.0, 1.0 / 30.0);
	const float maxB = max(MaxBendMeters, 0.78);
	if (hit && weightSum > 1e-4) {
		const float targetLen = length(pushTarget);
		if (targetLen > 1e-5) {
			// Smooth asymptotic soft clamp: preserves full single-actor clearance while capping multi-actor overlap.
			const float clampedLen = maxB * (targetLen / (targetLen + maxB * 0.22));
			pushTarget *= (clampedLen / targetLen);
		}
		baseZRelM = baseZAccum / weightSum;
		active = 1.0;

		if (dt > 1e-5) {
			// Crisp critically-damped contact tracking (2 substeps) so parting tracks sprint strides without lag.
			const float h = dt * 0.5;
			const float kContact = 160.0;
			const float cContact = 24.0;
			[unroll] for (uint s = 0u; s < 2u; ++s)
			{
				const float2 acc = (pushTarget - disp) * kContact - vel * cContact;
				vel += acc * h;
				disp += vel * h;
			}
		} else {
			disp = pushTarget;
			vel = 0.0.xx;
		}
	} else if (active > 1e-3) {
		if (dt > 1e-5) {
			// True damped harmonic oscillator recovery: a = -w^2 * x - 2*zeta*w * v (2 semi-implicit Euler substeps).
			const float w = clamp(Stiffness, 1.0, 12.0);
			const float zeta = clamp(Damping, 0.25, 1.50);
			const float kSpring = w * w;
			const float cDamp = 2.0 * zeta * w;
			const float h = dt * 0.5;
			[unroll] for (uint s = 0u; s < 2u; ++s)
			{
				const float2 acc = -kSpring * disp - cDamp * vel;
				vel += acc * h;
				disp += vel * h;
			}
		}

		// Cleanly deactivate settled texels so dormant cells carry zero stale Z band.
		const float energy = dot(disp, disp) + dot(vel, vel) * 0.04;
		if (energy < 1e-6) {
			disp = 0.0.xx;
			vel = 0.0.xx;
			baseZRelM = 0.0;
			active = 0.0;
		}
	}

	const float dispLen = length(disp);
	const float hardCap = maxB * 1.15;
	if (dispLen > hardCap) {
		disp *= (hardCap / dispLen);
	}

	CurrDispTex[a_tid.xy] = float4(disp, baseZRelM * active, active);
	VelTex[a_tid.xy] = float4(vel, hit ? 1.0 : 0.0, 0.0);
}
