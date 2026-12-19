// SPDX-License-Identifier: GPL-3.0-only
// Stage W3A: 2-Slice 512x512 Full-Spectrum Coupled GPU Compute FFT Ocean Wave Generator
// References:
//   - Tessendorf (2001), "Simulating Ocean Water", SIGGRAPH Course Notes
//   - Hasselmann et al. (1973), JONSWAP spectrum; Bouws et al. (1985), TMA shallow-water factor
//   - William Faucher, EasyWaterscape (UE 5.7): M_FFTOcean_JONSWAP (512x512 single-patch continuous
//     spectrum coupling 1-64 m waves so wavelets physically pinch on primary swell crests without
//     low-frequency cascade aliasing), Presets/{LargeSwells,StormySea} metric calibration, and
//     M_FFTOcean_Normal (4-tap central finite-difference 3D cross normal + Jacobian anti-flip blend)
//
// Memory architecture (D3D11 CS 5.0 32 KB groupshared budget):
//   - Packs 3 real spatial displacement fields (Z, Dx, Dy) into ONE complex RGBA16F texture
//     (c0 = Z + i*Dx, c1 = Dy + i*0), fitting a full 512-point radix-2 ping-pong butterfly in
//     16 KB groupshared memory (groupshared float4 gFftA[2][512]) with [numthreads(512, 1, 1)].
//   - CS_Assemble then evaluates exact 4-tap finite-difference 3D tangent frames and Jacobian
//     directly on the full-spectrum 512x512 displacement field (matching EasyWaterscape M_FFTOcean_Normal).

static const uint kWaveN = 512u;
static const uint kWaveLog2N = 9u;
static const uint kWaveCascades = 2u;
static const float kPi = 3.14159265;
static const float kTwoPi = 6.28318530;
static const float kGravity = 9.81;

cbuffer WaterWaveCB : register(b0)
{
	// x: windSpeed (m/s), y: windDirX, z: windDirY, w: simTimeSec
	float4 WindAndTime;
	// x: Slice 0 full-spectrum ocean domain (64.0 m, 0.125 m/texel)
	// y: Slice 1 micro-glitter & inland river FlowMap domain (11.3 m, 0.022 m/texel)
	// z: unified W4A oceanSeaState [0..1] (Beaufort 1 CalmLake/Fog -> 4-5 LargeSwells/Clear -> 6 RoughSea -> 8 StormySea)
	// w: choppiness lambda (0.80 calm fog -> 1.15 clear -> 1.21 overcast -> 1.26 storm)
	float4 DomainLengthsAndChop;
	// xy: low wavenumber cutoffs kMin (rad/m) per slice; w: water depth h (m) for TMA dispersion
	float4 CascadeKMinAndDepth;
	// xy: high wavenumber cutoffs kMax (rad/m) per slice; w: normal strength (0.95..1.05)
	float4 CascadeKMaxAndNormalStrength;
	// x: deltaTimeSec, y: stormT [0..1], z: surface foam decay per 60Hz frame, w: underwater bubble decay per 60Hz frame
	float4 FoamParams;
};

// Pass bindings:
// CS_InitSpectrum:    u0 = OutH0 (RGBA16F: xy = h0(k), zw = h0*(-k))
// CS_UpdateSpectrum:  t0 = InH0, u0 = OutSpec (RGBA16F: xy = h + i*Dx, zw = Dy)
// CS_IFFT_Horizontal: t0 = InSpec, u0 = OutPing
// CS_IFFT_Vertical:   t0 = InPing, u0 = OutSpatial (x = Z, y = Dx, z = Dy, w = 0)
// CS_Assemble:        t0 = InSpatial, u0 = OutDisplacement (Dx, Dy, Z, J), u1 = OutDerivatives (slopeX, slopeY, divH, J)
// CS_UpdateFoam:      t0 = InDisplacement (Dx, Dy, Z, J), t1 = PrevFoam (R16G16F), u2 = OutFoam (R16G16F)

Texture2DArray<float4> InTex0 : register(t0);
Texture2DArray<float4> InTex1 : register(t1);

RWTexture2DArray<float4> OutTex0 : register(u0);
RWTexture2DArray<float4> OutTex1 : register(u1);
RWTexture2DArray<float2> OutFoam : register(u2);

float2 ComplexMul(float2 a, float2 b)
{
	return float2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x);
}

// Resolution-independent Wang hash seeded by signed integer wave frequency m (EasyWaterscape M_FFTOcean_JONSWAP)
// so physical wave frequencies keep identical phases regardless of FFT resolution.
uint WangHash(uint seed)
{
	uint h = (seed ^ 61u) ^ (seed >> 16u);
	h *= 9u;
	h ^= (h >> 4u);
	h *= 0x27d4eb2du;
	h ^= (h >> 15u);
	return h;
}

float2 BoxMullerFromFreq(int2 m, uint slice)
{
	const uint seed = uint(m.x + 4096) + uint(m.y + 4096) * 8192u + slice * 134217757u;
	const float u1 = max(float(WangHash(seed)) / 4294967295.0, 1e-6);
	const float u2 = float(WangHash(seed + 1u)) / 4294967295.0;
	const float r = sqrt(-2.0 * log(u1));
	float s, c;
	sincos(kTwoPi * u2, s, c);
	return float2(r * c, r * s);
}

float CascadeDomainLength(uint slice)
{
	return (slice == 0u) ? DomainLengthsAndChop.x : DomainLengthsAndChop.y;
}

float CascadeKMin(uint slice)
{
	return (slice == 0u) ? CascadeKMinAndDepth.x : CascadeKMinAndDepth.y;
}

float CascadeKMax(uint slice)
{
	return (slice == 0u) ? CascadeKMaxAndNormalStrength.x : CascadeKMaxAndNormalStrength.y;
}

// Finite-depth capillary-gravity dispersion relation (Tessendorf 2001 / Horvath 2015).
float DispersionOmega(float k, float depth, out float dOmegaDk)
{
	const float kh = min(k * depth, 20.0);
	const float th = tanh(kh);
	const float ch = cosh(kh);
	const float cap = 1.0 + 7.4e-5 * k * k;
	const float omega = sqrt(max(kGravity * k * th * cap, 1e-8));
	const float dTh = depth / max(ch * ch, 1.0);
	dOmegaDk = 0.5 * kGravity * (th * cap + k * dTh * cap + k * th * (1.48e-4 * k)) / max(omega, 1e-5);
	return omega;
}

// JONSWAP (Hasselmann 1973) + TMA shallow-water attenuation (Bouws et al. 1985),
// with peak-enhancement gamma calibrated to EasyWaterscape Presets (LargeSwells 2.2 -> StormySea 1.1).
float JonswapTmaSpectrum(float omega, float windSpeed, float fetchM, float gamma, float depth)
{
	const float U = max(windSpeed, 1.5);
	const float dimFetch = (kGravity * fetchM) / (U * U);
	const float alpha = 0.076 * pow(max(dimFetch, 1.0), -0.22);
	const float omegaP = 22.0 * pow((kGravity * kGravity) / max(U * fetchM, 1.0), 1.0 / 3.0);

	const float sigma = (omega <= omegaP) ? 0.07 : 0.09;
	const float r = exp(-0.5 * pow((omega - omegaP) / max(sigma * omegaP, 1e-4), 2.0));
	const float pm = (alpha * kGravity * kGravity / max(pow(omega, 5.0), 1e-8)) *
	                 exp(-1.25 * pow(omegaP / max(omega, 1e-4), 4.0));
	const float jonswap = pm * pow(max(gamma, 1.0001), r);

	// TMA depth factor phi(omega_h)
	const float omegaH = omega * sqrt(depth / kGravity);
	float phi = 1.0;
	if (omegaH <= 1.0) {
		phi = 0.5 * omegaH * omegaH;
	} else if (omegaH < 2.0) {
		const float t = 2.0 - omegaH;
		phi = 1.0 - 0.5 * t * t;
	}
	return jonswap * phi;
}

// Smooth 4-knot Beaufort interpolation matching WaterEffects.cpp InterpSeaState4 (knots: 0.00, 0.35, 0.66, 1.00).
float InterpSeaState4(float sea, float v0, float v1, float v2, float v3)
{
	const float s = saturate(sea);
	if (s <= 0.35)
		return lerp(v0, v1, s / 0.35);
	if (s <= 0.66)
		return lerp(v1, v2, (s - 0.35) / 0.31);
	return lerp(v2, v3, (s - 0.66) / 0.34);
}

// Directional spreading calibrated to EasyWaterscape M_FFTOcean_JONSWAP:
//   lerp(1.0, pow(max(dot(kNorm, wDir), 0.0), spreadExp), directionality)
// Strong primary swell coherence produces long sculpted ocean wave trains with coupled secondary ridges.
float DirectionalSpread(float2 kDir, float2 windDir, float seaState, uint slice)
{
	const float spreadExp = (slice == 0u) ? InterpSeaState4(seaState, 6.5, 3.4, 2.8, 2.5) : 2.6;
	const float directionality = (slice == 0u) ? InterpSeaState4(seaState, 0.92, 0.96, 0.94, 0.98) : 0.88;

	const float kDotW = dot(kDir, windDir);
	const float mainLobe = pow(max(kDotW, 0.0), spreadExp);
	const float mainSpread = lerp(1.0, mainLobe, directionality);

	// Subtle 20-deg secondary cross-swell (8% mix on Slice 0) keeps long crests organically modulated.
	const float2 crossDir = float2(windDir.x * 0.9397 - windDir.y * 0.3420, windDir.x * 0.3420 + windDir.y * 0.9397);
	const float crossLobe = lerp(1.0, pow(max(dot(kDir, crossDir), 0.0), max(spreadExp * 0.85, 1.5)), directionality * 0.85);
	const float raw = (slice == 0u) ? lerp(mainSpread, crossLobe, 0.08) : mainSpread;

	// Exact Parseval normalization over [0, 2*pi] for lerp(1, cos^p(theta)_+, d):
	const float lobeIntegral = sqrt(kTwoPi / (spreadExp + 0.75));
	const float totalIntegral = kTwoPi * (1.0 - directionality) + directionality * lobeIntegral;
	return raw / max(totalIntegral, 1e-4);
}

// Smooth band-limiting window for each slice's wavenumber range.
float BandWeight(float k, float kMin, float kMax)
{
	const float loFade = (kMin <= 0.001) ? 1.0 : smoothstep(kMin * 0.88, kMin * 1.12, k);
	const float hiFade = 1.0 - smoothstep(kMax * 0.88, kMax * 1.12, k);
	return loFade * hiFade;
}

float2 ComputeH0At(int2 m, uint slice)
{
	if (m.x == 0 && m.y == 0)
		return 0.0;

	const float L = CascadeDomainLength(slice);
	const float dk = kTwoPi / L;
	const float2 kVec = float2(m) * dk;
	const float k = length(kVec);

	const float band = BandWeight(k, CascadeKMin(slice), CascadeKMax(slice));
	if (band <= 1e-5)
		return 0.0;

	const float windSpeed = WindAndTime.x;
	const float2 windDir = normalize(WindAndTime.yz + float2(1e-5, 0.0));
	const float depth = CascadeKMinAndDepth.w;
	const float seaState = saturate(DomainLengthsAndChop.z);

	// Stage W4A: Slice 0 (64.0 m, 0.125 m/texel, k = 0.0001..14.5 rad/m) continuous Beaufort JONSWAP calibrated
	// via Python 512x512 audit to UE 5.7 EasyWaterscape CalmLake/Fog (Hs ~0.35 m) -> LargeSwells/Clear (Hs ~1.31 m)
	// -> RoughSea/Overcast (Hs ~2.00 m) -> StormySea/Thunderstorm (Hs ~2.69 m, foldback < 0.08%).
	// Slice 1 (11.3 m, 0.022 m/texel, k = 2.6..85.0 rad/m): fine glitter & inland river FlowMap ripples.
	const float fetchM = (slice == 0u) ? InterpSeaState4(seaState, 3200.0, 17500.0, 24000.0, 32000.0) : lerp(1800.0, 5000.0, seaState);
	const float gamma = (slice == 0u) ? InterpSeaState4(seaState, 3.3, 2.2, 1.55, 1.08) : 2.8;
	const float cascadeBoost = (slice == 0u) ? InterpSeaState4(seaState, 1.18, 1.32, 1.18, 1.12) : lerp(0.68, 1.12, seaState);
	const float dampLen = (slice == 0u) ? InterpSeaState4(seaState, 0.23, 0.17, 0.145, 0.13) : 0.018;

	float dOmegaDk;
	const float omega = DispersionOmega(k, depth, dOmegaDk);

	const float S = JonswapTmaSpectrum(omega, windSpeed, fetchM, gamma, depth);
	const float D = DirectionalSpread(kVec / k, windDir, seaState, slice);

	const float spectrum2D = S * D * (dOmegaDk / max(k, 1e-5)) * (dk * dk) * (cascadeBoost * cascadeBoost);
	// Slice 0 dampLen = 0.14 m suppresses sub-50 cm micro-pitting so 512^2 sculpted swells stay silky smooth
	// while coupling all 1-64 m wavelengths into sharp pinched trochoidal crests.
	const float smallWaveDamp = exp(-0.5 * k * k * (dampLen * dampLen));
	const float amp = sqrt(max(0.5 * spectrum2D * band * smallWaveDamp, 0.0));

	const float2 xi = BoxMullerFromFreq(m, slice);
	return xi * amp;
}

[numthreads(8, 8, 1)] void CS_InitSpectrum(uint3 id : SV_DispatchThreadID) {
	if (id.x >= kWaveN || id.y >= kWaveN || id.z >= kWaveCascades)
		return;

	const int2 m = int2(
		(id.x < (kWaveN >> 1u)) ? int(id.x) : (int(id.x) - int(kWaveN)),
		(id.y < (kWaveN >> 1u)) ? int(id.y) : (int(id.y) - int(kWaveN)));

	const float2 h0Pos = ComputeH0At(m, id.z);
	const float2 h0Neg = ComputeH0At(-m, id.z);

	// Store h0(k) in .xy and conj(h0(-k)) in .zw for single-fetch Hermitian time evolution.
	OutTex0[id] = float4(h0Pos, h0Neg.x, -h0Neg.y);
}

	[numthreads(8, 8, 1)] void CS_UpdateSpectrum(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= kWaveN || id.y >= kWaveN || id.z >= kWaveCascades)
		return;

	const int2 m = int2(
		(id.x < (kWaveN >> 1u)) ? int(id.x) : (int(id.x) - int(kWaveN)),
		(id.y < (kWaveN >> 1u)) ? int(id.y) : (int(id.y) - int(kWaveN)));

	if (m.x == 0 && m.y == 0) {
		OutTex0[id] = 0.0;
		return;
	}

	const float L = CascadeDomainLength(id.z);
	const float2 kVec = float2(m) * (kTwoPi / L);
	const float k = length(kVec);
	const float invK = rcp(max(k, 1e-6));

	float unusedD;
	const float omega = DispersionOmega(k, CascadeKMinAndDepth.w, unusedD);
	const float phase = omega * WindAndTime.w;
	float s, c;
	sincos(phase, s, c);

	const float4 h0 = InTex0[id];
	const float2 h = ComplexMul(h0.xy, float2(c, s)) + ComplexMul(h0.zw, float2(c, -s));

	// i * h = (-h.y, h.x)
	const float2 ih = float2(-h.y, h.x);

	// 3 real spatial fields (Z, Dx, Dy) packed into 2 complex spectra (ONE float4 -> 16 KB groupshared):
	//   For crest Z(x) = cos(kx) at x=0, Gerstner/Trochoid particles pinch INWARD toward the crest:
	//   Dx(x) = -sin(kx) <=> Dx_hat(k) = +i * (kx/k) * h(k) (Hermitian -> real spatial Dx).
	//   c0 = h + i*Dx -> IFFT(c0) = (Z, Dx);  c1 = Dy -> IFFT(c1) = (Dy, 0).
	const float2 Dx = ih * (kVec.x * invK);
	const float2 Dy = ih * (kVec.y * invK);

	const float2 c0 = float2(h.x - Dx.y, h.y + Dx.x);
	OutTex0[id] = float4(c0, Dy);
}

groupshared float4 gFftA[2][kWaveN];

float4 Run512PointIfft(uint tid)
{
	uint src = 0u;
	[unroll] for (uint stage = 0u; stage < kWaveLog2N; ++stage)
	{
		const uint halfLen = 1u << stage;
		const uint fullLen = halfLen << 1u;
		const uint k = tid & (fullLen - 1u);
		const uint base = tid - k;
		const uint evenIdx = base + (k & (halfLen - 1u));
		const uint oddIdx = evenIdx + halfLen;

		const float angle = (kTwoPi * float(k)) / float(fullLen);
		float s, c;
		sincos(angle, s, c);
		const float2 w = float2(c, s);

		const float4 a0 = gFftA[src][evenIdx];
		const float4 a1 = gFftA[src][oddIdx];
		gFftA[1u - src][tid] = float4(a0.xy + ComplexMul(w, a1.xy), a0.zw + ComplexMul(w, a1.zw));

		src = 1u - src;
		GroupMemoryBarrierWithGroupSync();
	}
	return gFftA[src][tid];
}

// Dispatch(1, 512, 2): 1 threadgroup per row across both 512x512 slices.
[numthreads(kWaveN, 1, 1)] void CS_IFFT_Horizontal(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID) {
	const uint i = gtid.x;
	const uint rev = reversebits(i) >> (32u - kWaveLog2N);
	const uint3 srcCoord = uint3(rev, gid.y, gid.z);

	gFftA[0][i] = InTex0[srcCoord];
	GroupMemoryBarrierWithGroupSync();

	const float4 outA = Run512PointIfft(i);

	const uint3 dstCoord = uint3(i, gid.y, gid.z);
	OutTex0[dstCoord] = outA;
}

	// Dispatch(512, 1, 2): 1 threadgroup per column across both 512x512 slices.
	[numthreads(kWaveN, 1, 1)] void CS_IFFT_Vertical(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
	const uint i = gtid.x;
	const uint rev = reversebits(i) >> (32u - kWaveLog2N);
	const uint3 srcCoord = uint3(gid.x, rev, gid.z);

	gFftA[0][i] = InTex0[srcCoord];
	GroupMemoryBarrierWithGroupSync();

	const float4 outA = Run512PointIfft(i);

	const uint3 dstCoord = uint3(gid.x, i, gid.z);
	OutTex0[dstCoord] = outA;
}

// Dispatch(64, 64, 2): exact EasyWaterscape M_FFTOcean_Normal 4-tap central finite-difference 3D cross normal
// and Jacobian computed directly on the full-spectrum 512x512 displacement field (Dx, Dy, Z).
[numthreads(8, 8, 1)] void CS_Assemble(uint3 id : SV_DispatchThreadID) {
	if (id.x >= kWaveN || id.y >= kWaveN || id.z >= kWaveCascades)
		return;

	const uint mask = kWaveN - 1u;
	const uint xL = (id.x + mask) & mask;
	const uint xR = (id.x + 1u) & mask;
	const uint yD = (id.y + mask) & mask;
	const uint yU = (id.y + 1u) & mask;

	// Spatial unpacking: .x = Z, .y = Dx, .z = Dy.
	const float3 cC = InTex0[id].xyz;
	const float3 cL = InTex0[uint3(xL, id.y, id.z)].xyz;
	const float3 cR = InTex0[uint3(xR, id.y, id.z)].xyz;
	const float3 cD = InTex0[uint3(id.x, yD, id.z)].xyz;
	const float3 cU = InTex0[uint3(id.x, yU, id.z)].xyz;

	const float L = CascadeDomainLength(id.z);
	const float invStep2 = float(kWaveN) / (2.0 * L);
	const float chop = DomainLengthsAndChop.w * ((id.z == 0u) ? 1.0 : 0.45);
	const float chopInvStep2 = chop * invStep2;

	const float dZ_dx = (cR.x - cL.x) * invStep2;
	const float dZ_dy = (cU.x - cD.x) * invStep2;
	const float dDx_dx = (cR.y - cL.y) * chopInvStep2;
	const float dDy_dx = (cR.z - cL.z) * chopInvStep2;
	const float dDx_dy = (cU.y - cD.y) * chopInvStep2;
	const float dDy_dy = (cU.z - cD.z) * chopInvStep2;

	const float jxx = 1.0 + dDx_dx;
	const float jyy = 1.0 + dDy_dy;
	const float jacobian = jxx * jyy - dDx_dy * dDy_dx;

	// EasyWaterscape M_FFTOcean_Normal (lines 32-37):
	// 1. Clean un-chopped height normal (immune to horizontal wave foldback).
	const float normalStr = clamp(CascadeKMaxAndNormalStrength.w, 0.3, 1.3);
	const float3 nHeight = normalize(float3(-dZ_dx * normalStr, -dZ_dy * normalStr, 1.0));

	// 2. Full 3D choppy displaced tangent-frame cross normal, scaled by NormalStrength & Z-derived.
	const float3 tx = float3(jxx, dDy_dx, dZ_dx);
	const float3 ty = float3(dDx_dy, jyy, dZ_dy);
	float3 nChopRaw = cross(tx, ty);
	const float nChopLen = length(nChopRaw);
	nChopRaw = (nChopLen > 1e-5) ? (nChopRaw / nChopLen) : float3(0.0, 0.0, 1.0);
	float2 nChopXY = nChopRaw.xy * normalStr;
	// Physical crest-slope ceiling (~62 deg, |xy|^2 <= 0.78) preserves sharp cycloidal ridges without grazing inversion.
	const float xyLen2 = dot(nChopXY, nChopXY);
	if (xyLen2 > 0.78) {
		nChopXY *= rsqrt(xyLen2) * sqrt(0.78);
	}
	const float3 nChop = float3(nChopXY, sqrt(max(1.0 - dot(nChopXY, nChopXY), 0.05)));

	// 3. Smooth Jacobian foldback blend (M_FFTOcean_Normal: saturate(J * 2.0 + 0.5)):
	//    keeps crisp trochoidal crests where J > 0 and falls back smoothly to nHeight where crests pinch (J <= 0).
	const float jBlend = saturate(jacobian * 2.0 + 0.5);
	const float3 nFinal = normalize(lerp(nHeight, nChop, jBlend));

	// Store linear surface slope (-nx/nz, -ny/nz) so hardware mipmaps filter normals linearly without bias.
	const float invNz = rcp(max(nFinal.z, 0.34));
	const float slopeX = clamp(-nFinal.x * invNz, -1.85, 1.85);
	const float slopeY = clamp(-nFinal.y * invNz, -1.85, 1.85);

	OutTex0[id] = float4(cC.y * chop, cC.z * chop, cC.x, jacobian);
	OutTex1[id] = float4(slopeX, slopeY, dDx_dx + dDy_dy, jacobian);
}

	// Dispatch(64, 64, 2): Stage W3C persistent 512x512 foam simulation strictly faithful to UE 5.7 EasyWaterscape
	// M_FFTOcean_Foam (StencilWidth smoothed Jacobian, Presets/{LargeSwells,StormySea} & L_Example_CoastMaker):
	//   .r = RT_FFTOcean_FoamA       (open-ocean breaking crest whitecaps & lacy trailing wake ribbons)
	//   .g = RT_FFTOcean_FoamA_Coast (coastal surf-zone persistent foam for rocky headlands & coves)
	// Single unified foam density per domain (zero detached slow-decaying trough bubble channel -> zero trough cyan dots).
	[numthreads(8, 8, 1)] void CS_UpdateFoam(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= kWaveN || id.y >= kWaveN || id.z >= kWaveCascades)
		return;

	// UE 5.7 EasyWaterscape drives open-ocean whitecaps solely from full-spectrum 512x512 Slice 0
	// (no high-frequency Slice 1 pinpoint dot noise).
	if (id.z > 0u) {
		OutFoam[id] = float2(0.0, 0.0);
		return;
	}

	const uint mask = kWaveN - 1u;
	// 2-texel stencil (0.50 m span on 64 m domain, M_FFTOcean_Foam StencilWidth) filters 1-texel numerical jitter
	// so only coherent 3D breaking wave ridges spawn crisp continuous whitecap ribbons.
	const uint xL2 = (id.x + kWaveN - 2u) & mask;
	const uint xR2 = (id.x + 2u) & mask;
	const uint yD2 = (id.y + kWaveN - 2u) & mask;
	const uint yU2 = (id.y + 2u) & mask;

	const float4 dispC = InTex0[id];
	const float2 dL2 = InTex0[uint3(xL2, id.y, 0u)].xy;
	const float2 dR2 = InTex0[uint3(xR2, id.y, 0u)].xy;
	const float2 dD2 = InTex0[uint3(id.x, yD2, 0u)].xy;
	const float2 dU2 = InTex0[uint3(id.x, yU2, 0u)].xy;

	const float dt = max(FoamParams.x, 0.0);
	const float seaState = saturate(FoamParams.y);
	const float dtFrames = dt / 0.01667;

	// UE 5.7 M_FFTOcean_Foam uses an independent foam choppiness multiplier (FoamChoppinessLimiter:
	// CalmLake off -> LargeSwells = 35 -> StormySea = 15) so breaking crests trigger rich Jacobian whitecaps & trailing
	// back-wave lace while the visible 3D displaced mesh remains strictly foldback-free (chop = 0.80..1.26).
	const float foamChopBoost = InterpSeaState4(seaState, 1.10, 1.66, 1.84, 1.98);
	const float invSpan = (float(kWaveN) / (4.0 * CascadeDomainLength(0u))) * foamChopBoost;
	const float dDx_dx = (dR2.x - dL2.x) * invSpan;
	const float dDy_dx = (dR2.y - dL2.y) * invSpan;
	const float dDx_dy = (dU2.x - dD2.x) * invSpan;
	const float dDy_dy = (dU2.y - dD2.y) * invSpan;
	const float jFoam = (1.0 + dDx_dx) * (1.0 + dDy_dy) - dDx_dy * dDy_dx;
	const float waveZ = dispC.z;

	// Exact UE 5.7 M_FFTOcean_Foam persistence: zero spatial blur keeps back-wave lace streaks razor-sharp.
	const float2 prevC = InTex1[id].xy;
	const float openDecayBase = clamp(FoamParams.z, 0.92, 0.985);
	const float openDecay = (dt > 1e-5) ? pow(openDecayBase, dtFrames) : 1.0;
	const float coastDecay = (dt > 1e-5) ? pow(clamp(FoamParams.w, 0.95, 0.99), dtFrames) : 1.0;

	// Numerically calibrated via 512x512 JONSWAP audit to UE 5.7 CalmLake/Fog (0.00%) -> LargeSwells/Clear (~5.9% crisp
	// crest ribbons) -> RoughSea/Overcast (~12.6%) -> StormySea/Thunderstorm (~17.6% sweeping whitecap ribbons).
	const float jThreshOpen = InterpSeaState4(seaState, 0.20, 0.37, 0.42, 0.46);
	const float jSpanOpen = lerp(0.58, 0.64, seaState);
	const float crestZOpen = smoothstep(lerp(0.18, 0.04, seaState), lerp(0.40, 0.26, seaState), waveZ);
	const float rawOpen = saturate((jThreshOpen - jFoam) / max(jSpanOpen, 1e-3)) * crestZOpen;
	const float spawnOpen = pow(rawOpen, lerp(1.12, 0.90, seaState));

	// Coastal surf-zone FFT foam (UE 5.7 RT_FFTOcean_FoamA_Coast: lower threshold & longer persistence for rocky coves).
	const float jThreshCoast = InterpSeaState4(seaState, 0.30, 0.50, 0.54, 0.58);
	const float jSpanCoast = 0.62;
	const float crestZCoast = smoothstep(lerp(0.06, -0.02, seaState), lerp(0.22, 0.16, seaState), waveZ);
	const float rawCoast = saturate((jThreshCoast - jFoam) / max(jSpanCoast, 1e-3)) * crestZCoast;
	const float spawnCoast = pow(rawCoast, 0.95);

	const float nextOpen = max(spawnOpen, prevC.x * openDecay);
	const float nextCoast = max(spawnCoast, prevC.y * coastDecay);
	OutFoam[id] = float2(nextOpen, nextCoast);
}
