// SPDX-License-Identifier: GPL-3.0-only
// Stage W2.1 + W2.5: 3-Cascade 256x256 GPU Compute FFT Ocean Wave Generator
// References:
//   - Tessendorf (2001), "Simulating Ocean Water", SIGGRAPH Course Notes
//   - Hasselmann et al. (1973), JONSWAP spectrum; Bouws et al. (1985), TMA shallow-water factor
//   - William Faucher, EasyWaterscape (UE 5.7): M_FFTOcean_JONSWAP (resolution-independent frequency hash,
//     directional spread, Gaussian small-wave suppression), Presets/{CalmLake..StormySea} metric calibration,
//     and M_FFTOcean_Normal (Jacobian-blended height/chop normal preventing crest slope explosion & inversion)

static const uint kWaveN = 256u;
static const uint kWaveLog2N = 8u;
static const float kPi = 3.14159265;
static const float kTwoPi = 6.28318530;
static const float kGravity = 9.81;

cbuffer WaterWaveCB : register(b0)
{
	// x: windSpeed (m/s), y: windDirX, z: windDirY, w: simTimeSec
	float4 WindAndTime;
	// xyz: domain lengths L0, L1, L2 (meters) — mutually coprime (131.0, 29.0, 5.3) for >20 km non-repetition
	// w: choppiness lambda (horizontal Gerstner-like wave sharpening, calibrated to EasyWaterscape 1.0..1.85)
	float4 DomainLengthsAndChop;
	// xyz: low wavenumber cutoffs kMin (rad/m) per cascade; w: water depth h (m) for TMA dispersion
	float4 CascadeKMinAndDepth;
	// xyz: high wavenumber cutoffs kMax (rad/m) per cascade; w: normal strength (EasyWaterscape 0.75..1.0)
	float4 CascadeKMaxAndNormalStrength;
	// x: deltaTimeSec, y: stormT [0..1], z: surface foam decay per 60Hz frame, w: underwater bubble decay per 60Hz frame
	float4 FoamParams;
};

// Pass bindings:
// CS_InitSpectrum:    u0 = OutH0 (RGBA16F: xy = h0(k), zw = h0*(-k))
// CS_UpdateSpectrum:  t0 = InH0, u0 = OutSpecA, u1 = OutSpecB
// CS_IFFT_Horizontal: t0 = InSpecA, t1 = InSpecB, u0 = OutPingA, u1 = OutPingB
// CS_IFFT_Vertical:   t0 = InPingA, t1 = InPingB, u0 = OutSpatialA, u1 = OutSpatialB
// CS_Assemble:        t0 = InSpatialA, t1 = InSpatialB, u0 = OutDisplacement, u1 = OutDerivatives
// CS_UpdateFoam:      t0 = InDisplacement (Dx, Dy, Dz, J), t1 = PrevFoam (R16G16F), u2 = OutFoam (R16G16F)

Texture2DArray<float4> InTex0 : register(t0);
Texture2DArray<float4> InTex1 : register(t1);

RWTexture2DArray<float4> OutTex0 : register(u0);
RWTexture2DArray<float4> OutTex1 : register(u1);
RWTexture2DArray<float2> OutFoam : register(u2);

float2 ComplexMul(float2 a, float2 b)
{
	return float2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x);
}

// Resolution-independent Wang hash seeded by signed integer wave frequency n (EasyWaterscape M_FFTOcean_JONSWAP)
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
	return (slice == 0u) ? DomainLengthsAndChop.x : ((slice == 1u) ? DomainLengthsAndChop.y : DomainLengthsAndChop.z);
}

float CascadeKMin(uint slice)
{
	return (slice == 0u) ? CascadeKMinAndDepth.x : ((slice == 1u) ? CascadeKMinAndDepth.y : CascadeKMinAndDepth.z);
}

float CascadeKMax(uint slice)
{
	return (slice == 0u) ? CascadeKMaxAndNormalStrength.x : ((slice == 1u) ? CascadeKMaxAndNormalStrength.y : CascadeKMaxAndNormalStrength.z);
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
// with peak-enhancement gamma calibrated to EasyWaterscape Presets (3.3 calm/rough -> 1.25 stormy swells).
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

// Directional spreading calibrated to EasyWaterscape M_FFTOcean_JONSWAP:
//   lerp(1.0, pow(max(dot(kNorm, wDir), 0.0), spreadExp), directionality)
// Strong primary swell coherence (Directionality=0.94, Spread=3.0) produces long, continuous
// ocean wave trains like EasyWaterscape StormySea/LargeSwells rather than choppy grid noise.
float DirectionalSpread(float2 kDir, float2 windDir, float windSpeed, uint slice)
{
	const float windT = saturate((windSpeed - 7.5) / 8.5);
	// EasyWaterscape Presets: LargeSwells/StormySea Spread=3, Directionality=0.95..1.00; keep all 3 cascades
	// strongly wind-coherent so secondary wavelets & glitter ridges align gracefully with the primary swells.
	const float spreadExp = (slice == 0u) ? lerp(3.8, 3.0, windT) : ((slice == 1u) ? lerp(3.4, 2.6, windT) : 2.8);
	const float directionality = (slice == 2u) ? 0.90 : lerp(0.96, 0.98, windT);

	const float kDotW = dot(kDir, windDir);
	const float mainLobe = pow(max(kDotW, 0.0), spreadExp);
	const float mainSpread = lerp(1.0, mainLobe, directionality);

	// Subtle 20-deg secondary swell (8% mix on C0/C1) keeps crests natural without breaking wave trains.
	const float2 crossDir = float2(windDir.x * 0.9397 - windDir.y * 0.3420, windDir.x * 0.3420 + windDir.y * 0.9397);
	const float crossLobe = lerp(1.0, pow(max(dot(kDir, crossDir), 0.0), max(spreadExp * 0.85, 1.5)), directionality * 0.85);
	const float raw = lerp(mainSpread, crossLobe, 0.08);

	// Exact Parseval normalization over [0, 2*pi] for lerp(1, cos^p(theta)_+, d):
	const float lobeIntegral = sqrt(kTwoPi / (spreadExp + 0.75));
	const float totalIntegral = kTwoPi * (1.0 - directionality) + directionality * lobeIntegral;
	return raw / max(totalIntegral, 1e-4);
}

// Smooth band-limiting window so the 3 cascades have strictly disjoint wavenumber ranges.
float BandWeight(float k, float kMin, float kMax)
{
	const float loFade = smoothstep(kMin * 0.88, kMin * 1.12, k);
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

	// Single unified open-ocean JONSWAP curve split cleanly across 3 cascades, matching EasyWaterscape
	// LargeSwells / StormySea wave-height, steepness, & peak-wavelength scale (Clear Hs ~1.1 m -> Storm Hs ~2.2 m):
	//   Clear marine breeze (7.5 m/s): Fetch = 18 km, Gamma = 2.6 (long graceful swells, lambda_p ~16 m)
	//   Stormy Atlantic (14-17 m/s):   Fetch = 32 km, Gamma = 1.15 (powerful ribbed wave trains, lambda_p ~37 m)
	const float stormT = saturate((windSpeed - 7.5) / 8.5);
	const float fetchM = lerp(18000.0, 32000.0, stormT);
	const float gamma = lerp(2.6, 1.15, pow(stormT, 1.2));

	float dOmegaDk;
	const float omega = DispersionOmega(k, depth, dOmegaDk);

	const float S = JonswapTmaSpectrum(omega, windSpeed, fetchM, gamma, depth);
	const float D = DirectionalSpread(kVec / k, windDir, windSpeed, slice);

	// Exact Parseval amplitude calibrated via Python spectral audit to match UE 5.7 EasyWaterscape LargeSwells & StormySea:
	//   C0 (67 m) & C1 (19 m) form sculpted cycloidal swells (eff_slope 0.21..0.32, J_min > 0.1 zero foldback);
	//   C2 (4.7 m) adds crisp wind-aligned capillary facets (smallWaveDamp=0.038 m) for broken sparkling sun glitter.
	const float cascadeBoost = (slice == 0u) ? (1.38 * lerp(1.28, 1.00, stormT)) :
	                                           ((slice == 1u) ? (1.22 * lerp(1.15, 1.10, stormT)) : (0.62 * lerp(0.88, 1.18, stormT)));
	const float spectrum2D = S * D * (dOmegaDk / max(k, 1e-5)) * (dk * dk) * (cascadeBoost * cascadeBoost);
	// Suppress sub-20 cm aliasing micro-noise (l = 0.038 m) while preserving crisp directional 0.5-4 m glitter wavelets.
	const float smallWaveDamp = exp(-0.5 * k * k * (0.038 * 0.038));
	const float amp = sqrt(max(0.5 * spectrum2D * band * smallWaveDamp, 0.0));

	const float2 xi = BoxMullerFromFreq(m, slice);
	return xi * amp;
}

[numthreads(8, 8, 1)] void CS_InitSpectrum(uint3 id : SV_DispatchThreadID) {
	if (id.x >= kWaveN || id.y >= kWaveN || id.z >= 3u)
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
	if (id.x >= kWaveN || id.y >= kWaveN || id.z >= 3u)
		return;

	const int2 m = int2(
		(id.x < (kWaveN >> 1u)) ? int(id.x) : (int(id.x) - int(kWaveN)),
		(id.y < (kWaveN >> 1u)) ? int(id.y) : (int(id.y) - int(kWaveN)));

	if (m.x == 0 && m.y == 0) {
		OutTex0[id] = 0.0;
		OutTex1[id] = 0.0;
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

	// 8 real spatial fields packed into 4 complex spectra (A + i*B -> real(IFFT)=A, imag(IFFT)=B).
	// CRITICAL SIGN CONVENTION (verified mathematically for e^{+ikx} IFFT):
	//   For a crest Z(x) = cos(kx) at x=0, Gerstner/Trochoid particles must pinch INWARD toward the crest:
	//   Dx(x) = -sin(kx)  <=>  Dx_hat(k) = +i * (kx/k) * h(k)  (matches EasyWaterscape ChopSpec * (1 - Chop)!)
	//   dDx/dx = -k*cos(kx) <=> Dxx_hat(k) = -(kx^2/k) * h(k) -> J_crest < 1 (sharp ridge), J_trough > 1 (wide basin).
	const float2 Dx = ih * (kVec.x * invK);
	const float2 Dy = ih * (kVec.y * invK);
	const float2 Zx = ih * kVec.x;
	const float2 Zy = ih * kVec.y;
	const float2 Dxx = -h * (kVec.x * kVec.x * invK);
	const float2 Dyy = -h * (kVec.y * kVec.y * invK);
	const float2 Dxy = -h * (kVec.x * kVec.y * invK);

	const float2 cA0 = float2(h.x - Dx.y, h.y + Dx.x);
	const float2 cA1 = float2(Dy.x - Zx.y, Dy.y + Zx.x);
	const float2 cB0 = float2(Zy.x - Dxx.y, Zy.y + Dxx.x);
	const float2 cB1 = float2(Dyy.x - Dxy.y, Dyy.y + Dxy.x);

	OutTex0[id] = float4(cA0, cA1);
	OutTex1[id] = float4(cB0, cB1);
}

groupshared float4 gFftA[2][kWaveN];
groupshared float4 gFftB[2][kWaveN];

void Run256PointIfft(uint tid, out float4 outA, out float4 outB)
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

		const float4 b0 = gFftB[src][evenIdx];
		const float4 b1 = gFftB[src][oddIdx];
		gFftB[1u - src][tid] = float4(b0.xy + ComplexMul(w, b1.xy), b0.zw + ComplexMul(w, b1.zw));

		src = 1u - src;
		GroupMemoryBarrierWithGroupSync();
	}
	outA = gFftA[src][tid];
	outB = gFftB[src][tid];
}

// Dispatch(1, 256, 3): 1 threadgroup per row across all 3 cascades.
[numthreads(kWaveN, 1, 1)] void CS_IFFT_Horizontal(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID) {
	const uint i = gtid.x;
	const uint rev = reversebits(i) >> (32u - kWaveLog2N);
	const uint3 srcCoord = uint3(rev, gid.y, gid.z);

	gFftA[0][i] = InTex0[srcCoord];
	gFftB[0][i] = InTex1[srcCoord];
	GroupMemoryBarrierWithGroupSync();

	float4 outA, outB;
	Run256PointIfft(i, outA, outB);

	const uint3 dstCoord = uint3(i, gid.y, gid.z);
	OutTex0[dstCoord] = outA;
	OutTex1[dstCoord] = outB;
}

	// Dispatch(256, 1, 3): 1 threadgroup per column across all 3 cascades.
	[numthreads(kWaveN, 1, 1)] void CS_IFFT_Vertical(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
	const uint i = gtid.x;
	const uint rev = reversebits(i) >> (32u - kWaveLog2N);
	const uint3 srcCoord = uint3(gid.x, rev, gid.z);

	gFftA[0][i] = InTex0[srcCoord];
	gFftB[0][i] = InTex1[srcCoord];
	GroupMemoryBarrierWithGroupSync();

	float4 outA, outB;
	Run256PointIfft(i, outA, outB);

	const uint3 dstCoord = uint3(gid.x, i, gid.z);
	OutTex0[dstCoord] = outA;
	OutTex1[dstCoord] = outB;
}

// Dispatch(32, 32, 3): unpack 8 real fields into Displacement (Dx, Dy, Dz, J) and Derivatives (slopeX, slopeY, divH, J).
// Uses EasyWaterscape M_FFTOcean_Normal Jacobian-blended anti-flip normal (NEVER divides by J, eliminating
// the 72-degree cliff spikes and inverted wave-back normals that caused liquid-oil contour artifacts).
[numthreads(8, 8, 1)] void CS_Assemble(uint3 id : SV_DispatchThreadID) {
	if (id.x >= kWaveN || id.y >= kWaveN || id.z >= 3u)
		return;

	const float4 sA = InTex0[id];
	const float4 sB = InTex1[id];

	const float Z = sA.x;
	const float Dx = sA.y;
	const float Dy = sA.z;
	const float Zx = sA.w;
	const float Zy = sB.x;
	const float Dxx = sB.y;
	const float Dyy = sB.z;
	const float Dxy = sB.w;

	// Scale horizontal chop per cascade (0.80 / 0.44 / 0.45) so worst-case constructive C0 + C1 alignment
	// preserves strictly positive combined Jacobian (eig_min > +0.10 even in full storm -> zero folded mesh ribbons)
	// while keeping crisp cycloidal wave ridges and 100% full vertical wave elevation Z.
	const float chop = DomainLengthsAndChop.w * ((id.z == 2u) ? 0.45 : ((id.z == 1u) ? 0.44 : 0.80));
	const float jxx = 1.0 + chop * Dxx;
	const float jyy = 1.0 + chop * Dyy;
	const float jxy = chop * Dxy;
	const float jacobian = jxx * jyy - jxy * jxy;

	// EasyWaterscape M_FFTOcean_Normal (lines 32-37):
	// 1. Clean un-chopped pure height normal (immune to horizontal wave foldback).
	const float normalStr = clamp(CascadeKMaxAndNormalStrength.w, 0.3, 1.2);
	const float3 nHeight = normalize(float3(-Zx * normalStr, -Zy * normalStr, 1.0));

	// 2. Full 3D choppy displaced tangent-frame cross normal, scaled by NormalStrength & Z-derived.
	const float3 tx = float3(jxx, jxy, Zx);
	const float3 ty = float3(jxy, jyy, Zy);
	float3 nChopRaw = cross(tx, ty);
	const float nChopLen = length(nChopRaw);
	nChopRaw = (nChopLen > 1e-5) ? (nChopRaw / nChopLen) : float3(0.0, 0.0, 1.0);
	float2 nChopXY = nChopRaw.xy * normalStr;
	// Physical crest-slope ceiling (~58 deg, |xy|^2 <= 0.72) keeps sharp cycloidal ridges without inverting at grazing views.
	const float xyLen2 = dot(nChopXY, nChopXY);
	if (xyLen2 > 0.72) {
		nChopXY *= rsqrt(xyLen2) * sqrt(0.72);
	}
	const float3 nChop = float3(nChopXY, sqrt(max(1.0 - dot(nChopXY, nChopXY), 0.05)));

	// 3. Smooth Jacobian foldback blend (M_FFTOcean_Normal: saturate(J * 2.0 + 0.5)):
	//    keeps crisp trochoidal crests where J > 0 and smoothly falls back to nHeight where crests fold (J <= 0).
	const float jBlend = saturate(jacobian * 2.0 + 0.5);
	const float3 nFinal = normalize(lerp(nHeight, nChop, jBlend));

	// Store linear surface slope (-nx/nz, -ny/nz) so hardware mipmaps filter normals linearly without renormalization bias.
	const float invNz = rcp(max(nFinal.z, 0.38));
	const float slopeX = clamp(-nFinal.x * invNz, -1.55, 1.55);
	const float slopeY = clamp(-nFinal.y * invNz, -1.55, 1.55);

	OutTex0[id] = float4(Dx * chop, Dy * chop, Z, jacobian);
	OutTex1[id] = float4(slopeX, slopeY, chop * (Dxx + Dyy), jacobian);
}

	// Dispatch(32, 32, 3): Stage W3.1 persistent 3-cascade whitecap & subsurface-bubble foam simulation.
	// Based on EasyWaterscape M_FFTOcean_Foam (time-step independent exponential decay pow(FoamDecay, dt / 0.01667))
	// calibrated against our exact v9 3-cascade Jacobian quantile distribution (C0/C1/C2 clear -> storm).
	//   .r = crisp surface whitecap foam (faster decay, sharp crest line + trailing lace ribbon)
	//   .g = aerated underwater bubble trail (slower decay + gentle spatial dispersion behind passing swells)
	[numthreads(8, 8, 1)] void CS_UpdateFoam(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= kWaveN || id.y >= kWaveN || id.z >= 3u)
		return;

	const uint mask = kWaveN - 1u;
	const uint xL = (id.x + mask) & mask;
	const uint xR = (id.x + 1u) & mask;
	const uint yD = (id.y + mask) & mask;
	const uint yU = (id.y + 1u) & mask;

	const float2 prevC = InTex1[id].xy;
	const float2 prevN = 0.25 * (InTex1[uint3(xL, id.y, id.z)].xy + InTex1[uint3(xR, id.y, id.z)].xy +
									InTex1[uint3(id.x, yD, id.z)].xy + InTex1[uint3(id.x, yU, id.z)].xy);

	const float dt = max(FoamParams.x, 0.0);
	const float stormT = saturate(FoamParams.y);
	// Preserve foam intact when paused / dt == 0; otherwise apply EasyWaterscape frame-rate-independent decay.
	// Keep underwater bubble decay closely coupled to crest whitecaps so calm swells never leave detached cyan blobs.
	const float dtFrames = dt / 0.01667;
	const float crestDecay = (dt > 1e-5) ? pow(clamp(FoamParams.z, 0.85, 0.995), dtFrames) : 1.0;
	const float bubbleDecayBase = lerp(0.958, 0.978, stormT);
	const float bubbleDecay = (dt > 1e-5) ? pow(bubbleDecayBase, dtFrames) : 1.0;

	// Light 5-tap smoothing keeps wakes crisp & ribbon-like without turning into blurry circular spots.
	const float prevCrest = lerp(prevC.x, prevN.x, (dt > 1e-5) ? saturate(dt * 6.0) * 0.12 : 0.0);
	const float prevBubble = lerp(prevC.y, prevN.y, (dt > 1e-5) ? saturate(dt * 6.0) * 0.18 : 0.0);

	const float4 disp = InTex0[id];
	const float waveZ = disp.z;
	const float jacobian = disp.w;

	// Per-cascade thresholds calibrated to exact v9 FFT Jacobian quantiles:
	//   Clear 7.5 m/s: C0 q1%=0.690, C1 q1%=0.715 -> crisp 1-2% whitecap tips only (matches UE5.7 04_foam)
	//   Storm 16.5 m/s: C0 q10%=0.727, C1 q10%=0.769 -> rich rolling whitecap ridges (matches UE5.7 StormySea)
	float jThresh;
	float jSpan;
	float crestZMask;
	if (id.z == 0u) {
		jThresh = lerp(0.698, 0.758, stormT);
		jSpan = lerp(0.11, 0.22, stormT);
		crestZMask = smoothstep(0.08, 0.30, waveZ);
	} else if (id.z == 1u) {
		jThresh = lerp(0.706, 0.768, stormT);
		jSpan = lerp(0.10, 0.16, stormT);
		crestZMask = smoothstep(0.03, 0.15, waveZ);
	} else {
		jThresh = lerp(0.750, 0.810, stormT);
		jSpan = 0.13;
		crestZMask = smoothstep(0.015, 0.04, waveZ);
	}

	const float rawBreak = saturate((jThresh - jacobian) / max(jSpan, 1e-3)) * crestZMask;
	const float spawnCrest = pow(rawBreak, lerp(1.25, 0.82, stormT));
	// Bubbles stay tight around actual breaking crests instead of bloating across unbroken wave troughs.
	const float spawnBubble = saturate(pow(rawBreak, lerp(1.15, 0.92, stormT)));

	const float nextCrest = max(spawnCrest, prevCrest * crestDecay);
	const float nextBubble = max(spawnBubble, prevBubble * bubbleDecay);
	OutFoam[id] = float2(nextCrest, nextBubble);
}
