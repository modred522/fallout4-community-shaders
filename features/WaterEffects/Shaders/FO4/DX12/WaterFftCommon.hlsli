// SPDX-License-Identifier: GPL-3.0-only
// Phase D3-B: Shared SM6.6 Bindless structures & Tessendorf/JONSWAP/TMA ocean spectrum math
// for D3D12 AsyncComputeQueue 512x512x2 FFT Water Waves.
// 1:1 physics parity with features/WaterEffects/Shaders/FO4/WaterEffects/WaterWaveCS.hlsl.

#ifndef FO4_DX12_WATER_FFT_COMMON_HLSLI
#define FO4_DX12_WATER_FFT_COMMON_HLSLI

static const uint kWaveN = 512u;
static const uint kWaveLog2N = 9u;
static const uint kWaveCascades = 2u;
static const float kPi = 3.14159265;
static const float kTwoPi = 6.28318530;
static const float kGravity = 9.81;
static const float kWavePeriodSec = 2000.0;
static const float kWaveBaseFreq = kTwoPi / kWavePeriodSec;

cbuffer RootConsts : register(b0)
{
	uint Mode;
	uint Param0;
	uint Param1;
	uint Param2;
};

cbuffer WaterFftFrameCB : register(b1)
{
	float4 WindAndTime;
	float4 DomainLengthsAndChop;
	float4 CascadeKMinAndDepth;
	float4 CascadeKMaxAndNormalStrength;
	float4 FoamParams;
	uint4 SrvIndices;    // x=H0, y=Spec, z=Ping, w=DispSlice0Srv
	uint4 UavIndices;    // x=H0, y=Spec, z=Ping, w=DispSlice0Uav
	uint4 ExtraIndices;  // x=DispSlice1Uav, y=DerivSlice0Uav, z=DerivSlice1Uav, w=Flags (bit0=clearFoam)
	uint4 FoamIndices;   // x=PrevFoam0Srv, y=OutFoam0Uav, z=0, w=0
};

float2 ComplexMul(float2 a, float2 b)
{
	return float2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x);
}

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

float InterpSeaState4(float sea, float v0, float v1, float v2, float v3)
{
	const float s = saturate(sea);
	if (s <= 0.35)
		return lerp(v0, v1, s / 0.35);
	if (s <= 0.66)
		return lerp(v1, v2, (s - 0.35) / 0.31);
	return lerp(v2, v3, (s - 0.66) / 0.34);
}

float DirectionalSpread(float2 kDir, float2 windDir, float seaState, uint slice)
{
	const float spreadExp = (slice == 0u) ? InterpSeaState4(seaState, 6.5, 3.4, 2.8, 2.5) : 2.6;
	const float directionality = (slice == 0u) ? InterpSeaState4(seaState, 0.92, 0.96, 0.94, 0.98) : 0.88;

	const float kDotW = dot(kDir, windDir);
	const float mainLobe = pow(max(kDotW, 0.0), spreadExp);
	const float mainSpread = lerp(1.0, mainLobe, directionality);

	const float2 crossDir = float2(windDir.x * 0.9397 - windDir.y * 0.3420, windDir.x * 0.3420 + windDir.y * 0.9397);
	const float crossLobe = lerp(1.0, pow(max(dot(kDir, crossDir), 0.0), max(spreadExp * 0.85, 1.5)), directionality * 0.85);
	const float raw = (slice == 0u) ? lerp(mainSpread, crossLobe, 0.08) : mainSpread;

	const float lobeIntegral = sqrt(kTwoPi / (spreadExp + 0.75));
	const float totalIntegral = kTwoPi * (1.0 - directionality) + directionality * lobeIntegral;
	return raw / max(totalIntegral, 1e-4);
}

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

	const float fetchM = (slice == 0u) ? InterpSeaState4(seaState, 3200.0, 17500.0, 24000.0, 32000.0) : lerp(1800.0, 5000.0, seaState);
	const float gamma = (slice == 0u) ? InterpSeaState4(seaState, 3.3, 2.2, 1.55, 1.08) : 2.8;
	const float cascadeBoost = (slice == 0u) ? InterpSeaState4(seaState, 1.18, 1.32, 1.18, 1.12) : lerp(0.68, 1.12, seaState);
	const float dampLen = (slice == 0u) ? InterpSeaState4(seaState, 0.23, 0.17, 0.145, 0.13) : 0.018;

	float dOmegaDk;
	const float omega = DispersionOmega(k, depth, dOmegaDk);

	const float S = JonswapTmaSpectrum(omega, windSpeed, fetchM, gamma, depth);
	const float D = DirectionalSpread(kVec / k, windDir, seaState, slice);

	const float spectrum2D = S * D * (dOmegaDk / max(k, 1e-5)) * (dk * dk) * (cascadeBoost * cascadeBoost);
	const float smallWaveDamp = exp(-0.5 * k * k * (dampLen * dampLen));
	const float amp = sqrt(max(0.5 * spectrum2D * band * smallWaveDamp, 0.0));

	const float2 xi = BoxMullerFromFreq(m, slice);
	return xi * amp;
}

#endif
