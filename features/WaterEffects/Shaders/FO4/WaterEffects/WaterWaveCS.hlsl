// SPDX-License-Identifier: GPL-3.0-only
// Stage W2.1: 3-Cascade GPU Compute FFT Ocean Wave Generator
// References:
//   - Tessendorf (2001), "Simulating Ocean Water", SIGGRAPH Course Notes
//   - Hasselmann et al. (1973), JONSWAP spectrum; Bouws et al. (1985), TMA shallow-water factor
//   - Horvath (2015), "Empirical Directional Wave Spectra for Computer Graphics", SIGGRAPH Course
//   - Sea of Thieves (GDC) / Horizon Forbidden West (SIGGRAPH 2022) coprime multi-cascade domain sizing

static const uint kWaveN = 128u;
static const uint kWaveLog2N = 7u;
static const float kPi = 3.14159265;
static const float kTwoPi = 6.28318530;
static const float kGravity = 9.81;

cbuffer WaterWaveCB : register(b0)
{
	// x: windSpeed (m/s), y: windDirX, z: windDirY, w: simTimeSec
	float4 WindAndTime;
	// xyz: domain lengths L0, L1, L2 (meters) — mutually coprime (173.0, 37.0, 7.3) for >46 km non-repetition
	// w: choppiness lambda (horizontal Gerstner-like wave sharpening)
	float4 DomainLengthsAndChop;
	// xyz: low wavenumber cutoffs kMin (rad/m) per cascade; w: water depth h (m) for TMA dispersion
	float4 CascadeKMinAndDepth;
	// xyz: high wavenumber cutoffs kMax (rad/m) per cascade; w: swell spread / cross-wave mix
	float4 CascadeKMaxAndSwell;
};

// Pass bindings:
// CS_InitSpectrum:    u0 = OutH0 (RGBA16F: xy = h0(k), zw = h0*(-k))
// CS_UpdateSpectrum:  t0 = InH0, u0 = OutSpecA, u1 = OutSpecB
// CS_IFFT_Horizontal: t0 = InSpecA, t1 = InSpecB, u0 = OutPingA, u1 = OutPingB
// CS_IFFT_Vertical:   t0 = InPingA, t1 = InPingB, u0 = OutSpatialA, u1 = OutSpatialB
// CS_Assemble:        t0 = InSpatialA, t1 = InSpatialB, u0 = OutDisplacement, u1 = OutDerivatives

Texture2DArray<float4> InTex0 : register(t0);
Texture2DArray<float4> InTex1 : register(t1);

RWTexture2DArray<float4> OutTex0 : register(u0);
RWTexture2DArray<float4> OutTex1 : register(u1);

float2 ComplexMul(float2 a, float2 b)
{
	return float2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x);
}

// Deterministic PCG hash for reproducible Box-Muller Gaussian random spectrum seeds.
uint PcgHash(uint v)
{
	uint state = v * 747796405u + 2891336453u;
	uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}

float2 BoxMullerGaussian(uint3 id, uint salt)
{
	uint seed = id.x + id.y * 197u + id.z * 31337u + salt * 1013904223u;
	float u1 = max((float(PcgHash(seed)) + 0.5) / 4294967296.0, 1e-6);
	float u2 = (float(PcgHash(seed ^ 0x9E3779B9u)) + 0.5) / 4294967296.0;
	float r = sqrt(-2.0 * log(u1));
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
	return (slice == 0u) ? CascadeKMaxAndSwell.x : ((slice == 1u) ? CascadeKMaxAndSwell.y : CascadeKMaxAndSwell.z);
}

// Finite-depth capillary-gravity dispersion relation (Tessendorf 2001 / Horvath 2015).
float DispersionOmega(float k, float depth, out float dOmegaDk)
{
	const float kh = min(k * depth, 20.0);
	const float th = tanh(kh);
	const float ch = cosh(kh);
	// Capillary surface tension term (sigma/rho = 0.074e-3 m^3/s^2) keeps tiny ripples physically fast.
	const float cap = 1.0 + 7.4e-5 * k * k;
	const float omega = sqrt(max(kGravity * k * th * cap, 1e-8));
	const float dTh = depth / max(ch * ch, 1.0);
	dOmegaDk = 0.5 * kGravity * (th * cap + k * dTh * cap + k * th * (1.48e-4 * k)) / max(omega, 1e-5);
	return omega;
}

// JONSWAP (Hasselmann 1973) + TMA shallow-water attenuation (Bouws et al. 1985).
float JonswapTmaSpectrum(float omega, float windSpeed, float fetchM, float depth)
{
	const float U = max(windSpeed, 1.5);
	const float dimFetch = (kGravity * fetchM) / (U * U);
	const float alpha = 0.076 * pow(max(dimFetch, 1.0), -0.22);
	const float omegaP = 22.0 * pow((kGravity * kGravity) / max(U * fetchM, 1.0), 1.0 / 3.0);
	const float gamma = 3.3;

	const float sigma = (omega <= omegaP) ? 0.07 : 0.09;
	const float r = exp(-0.5 * pow((omega - omegaP) / max(sigma * omegaP, 1e-4), 2.0));
	const float pm = (alpha * kGravity * kGravity / max(pow(omega, 5.0), 1e-8)) *
	                 exp(-1.25 * pow(omegaP / max(omega, 1e-4), 4.0));
	const float jonswap = pm * pow(gamma, r);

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

// Smooth directional spreading (Hasselmann 1980 / Horvath 2015) with cross-swell diamond chop.
float DirectionalSpread(float2 kDir, float2 windDir, float omega, float omegaP, float swellMix)
{
	const float cosTheta = dot(kDir, windDir);
	// Main wind-aligned cosine^2s spreading; broader for shorter capillary waves, tighter for long swell.
	const float ratio = omega / max(omegaP, 1e-4);
	const float s = (ratio < 1.0) ? lerp(1.5, 4.5, saturate(ratio)) : lerp(4.5, 1.0, saturate((ratio - 1.0) * 0.35));
	const float forward = pow(max(cosTheta * 0.5 + 0.5, 0.0), s);
	// Suppress strictly opposing waves weakly (keeps realistic windward energy while preserving cross-chop).
	const float windward = lerp(0.18, 1.0, smoothstep(-0.35, 0.25, cosTheta));

	// Secondary cross-swell angled ~25 deg off local wind (prevents parallel "corduroy" stripes; Horvath 2015).
	const float2 swellDir = float2(windDir.x * 0.9063 - windDir.y * 0.4226, windDir.x * 0.4226 + windDir.y * 0.9063);
	const float swellLobe = pow(max(dot(kDir, swellDir) * 0.5 + 0.5, 0.0), 3.0);

	const float raw = lerp(forward * windward, swellLobe, saturate(swellMix));
	// Normalize approximate integral over 2*pi.
	return raw * (0.45 / kPi);
}

// Smooth band-limiting window so the 3 cascades have strictly disjoint wavenumber ranges.
float BandWeight(float k, float kMin, float kMax)
{
	const float loFade = smoothstep(kMin * 0.88, kMin * 1.12, k);
	const float hiFade = 1.0 - smoothstep(kMax * 0.88, kMax * 1.12, k);
	return loFade * hiFade;
}

float2 ComputeH0At(int2 m, uint slice, uint3 hashId)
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
	// Open Atlantic fetch (~85 km) for long swells; shorter effective fetch for finer local chop.
	const float fetchM = (slice == 0u) ? 85000.0 : ((slice == 1u) ? 45000.0 : 18000.0);

	float dOmegaDk;
	const float omega = DispersionOmega(k, depth, dOmegaDk);
	const float omegaP = 22.0 * pow((kGravity * kGravity) / max(max(windSpeed, 1.5) * fetchM, 1.0), 1.0 / 3.0);

	const float S = JonswapTmaSpectrum(omega, windSpeed, fetchM, depth);
	const float D = DirectionalSpread(kVec / k, windDir, omega, omegaP, CascadeKMaxAndSwell.w);

	// Exact Parseval amplitude: E[|h(k,t)|^2] = S(omega) * D(theta) * (dOmega/dk / k) * dk^2.
	const float spectrum2D = S * D * (dOmegaDk / max(k, 1e-5)) * (dk * dk);
	// Tessendorf (2001) small-wave suppression exp(-k^2 * l^2) with l = 0.14 m (l^2 = 0.0196):
	// prevents unresolvable sub-0.45 m high-k waves (whose slope scales as k^2 and frequency > 2 Hz)
	// from generating grazing sunset TAA / temporal specular flicker while preserving 0.5-173 m swells.
	const float smallWaveDamp = exp(-k * k * 0.0196);
	const float amp = sqrt(max(0.5 * spectrum2D * band * smallWaveDamp, 0.0));

	const float2 xi = BoxMullerGaussian(hashId, 17u);
	return xi * amp;
}

[numthreads(8, 8, 1)] void CS_InitSpectrum(uint3 id : SV_DispatchThreadID) {
	if (id.x >= kWaveN || id.y >= kWaveN || id.z >= 3u)
		return;

	const int2 m = int2(
		(id.x < (kWaveN >> 1u)) ? int(id.x) : (int(id.x) - int(kWaveN)),
		(id.y < (kWaveN >> 1u)) ? int(id.y) : (int(id.y) - int(kWaveN)));

	const uint2 negId = uint2((kWaveN - id.x) & (kWaveN - 1u), (kWaveN - id.y) & (kWaveN - 1u));
	const float2 h0Pos = ComputeH0At(m, id.z, id);
	const float2 h0Neg = ComputeH0At(-m, id.z, uint3(negId, id.z));

	// Store h0(k) in .xy and conj(h0(-k)) in .zw for single-fetch time evolution.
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

	// 8 real spatial fields packed into 4 complex spectra (A + i*B -> real(IFFT)=A, imag(IFFT)=B):
	//   SpecA.xy = Z + i * Dx           where Dx <-> -i * (kx/k) * h
	//   SpecA.zw = Dy + i * dZ/dx       where Dy <-> -i * (ky/k) * h,  dZ/dx <-> i * kx * h
	//   SpecB.xy = dZ/dy + i * dDx/dx   where dZ/dy <-> i * ky * h,    dDx/dx <-> (kx*kx/k) * h
	//   SpecB.zw = dDy/dy + i * dDx/dy  where dDy/dy <-> (ky*ky/k)*h,  dDx/dy <-> (kx*ky/k) * h
	const float2 Dx = -ih * (kVec.x * invK);
	const float2 Dy = -ih * (kVec.y * invK);
	const float2 Zx = ih * kVec.x;
	const float2 Zy = ih * kVec.y;
	const float2 Dxx = h * (kVec.x * kVec.x * invK);
	const float2 Dyy = h * (kVec.y * kVec.y * invK);
	const float2 Dxy = h * (kVec.x * kVec.y * invK);

	// Combine real spectra C = A + i*B: (A.x - B.y, A.y + B.x)
	const float2 cA0 = float2(h.x - Dx.y, h.y + Dx.x);
	const float2 cA1 = float2(Dy.x - Zx.y, Dy.y + Zx.x);
	const float2 cB0 = float2(Zy.x - Dxx.y, Zy.y + Dxx.x);
	const float2 cB1 = float2(Dyy.x - Dxy.y, Dyy.y + Dxy.x);

	OutTex0[id] = float4(cA0, cA1);
	OutTex1[id] = float4(cB0, cB1);
}

groupshared float4 gFftA[2][kWaveN];
groupshared float4 gFftB[2][kWaveN];

void Run128PointIfft(uint tid, out float4 outA, out float4 outB)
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

// Dispatch(1, 128, 3): 1 threadgroup per row across all 3 cascades.
[numthreads(kWaveN, 1, 1)] void CS_IFFT_Horizontal(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID) {
	const uint i = gtid.x;
	const uint rev = reversebits(i) >> (32u - kWaveLog2N);
	const uint3 srcCoord = uint3(rev, gid.y, gid.z);

	gFftA[0][i] = InTex0[srcCoord];
	gFftB[0][i] = InTex1[srcCoord];
	GroupMemoryBarrierWithGroupSync();

	float4 outA, outB;
	Run128PointIfft(i, outA, outB);

	const uint3 dstCoord = uint3(i, gid.y, gid.z);
	OutTex0[dstCoord] = outA;
	OutTex1[dstCoord] = outB;
}

	// Dispatch(128, 1, 3): 1 threadgroup per column across all 3 cascades.
	[numthreads(kWaveN, 1, 1)] void CS_IFFT_Vertical(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
	const uint i = gtid.x;
	const uint rev = reversebits(i) >> (32u - kWaveLog2N);
	const uint3 srcCoord = uint3(gid.x, rev, gid.z);

	gFftA[0][i] = InTex0[srcCoord];
	gFftB[0][i] = InTex1[srcCoord];
	GroupMemoryBarrierWithGroupSync();

	float4 outA, outB;
	Run128PointIfft(i, outA, outB);

	const uint3 dstCoord = uint3(gid.x, i, gid.z);
	OutTex0[dstCoord] = outA;
	OutTex1[dstCoord] = outB;
}

// Dispatch(16, 16, 3): unpack 8 real fields into Displacement (Dx, Dy, Dz, J) and Derivatives (slopeX, slopeY, divH, J).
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

	// Choppiness scales slightly softer on fine capillary cascade to prevent sharp micro-fold artifacts.
	const float chop = DomainLengthsAndChop.w * ((id.z == 2u) ? 0.55 : 1.0);
	const float jxx = 1.0 + chop * Dxx;
	const float jyy = 1.0 + chop * Dyy;
	const float jxy = chop * Dxy;
	const float jacobian = jxx * jyy - jxy * jxy;

	// Exact tangent-space cross product normal for horizontally displaced choppy surface:
	//   N = dP/du x dP/dv = (-Zx*jyy + Zy*jxy, -Zy*jxx + Zx*jxy, jacobian)
	const float nz = max(jacobian, 0.25);
	const float slopeX = clamp((Zx * jyy - Zy * jxy) / nz, -2.5, 2.5);
	const float slopeY = clamp((Zy * jxx - Zx * jxy) / nz, -2.5, 2.5);

	OutTex0[id] = float4(Dx * chop, Dy * chop, Z, jacobian);
	OutTex1[id] = float4(slopeX, slopeY, chop * (Dxx + Dyy), jacobian);
}
