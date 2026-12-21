// SPDX-License-Identifier: GPL-3.0-only
// Stage W3B + R2 + R5A: World-space 2D Hydrology & Multigrid Potential-Flow River Map (512x512 over 5x5 cells, 0.57 m/texel).
// Runs ONCE on cell transition / land stream-in (0.00 ms/frame steady state):
//   1. CS_HydroSeed               : Seeds Jump Flooding Algorithm (JFA) on dry shoreline texels
//   2. CS_HydroJFA                : 9-pass Euclidean 2D JFA nearest-shoreline solver (Rong & Tan 2006)
//   3. CS_HydroDistAndFetch       : Computes world shoreDistM + smooth wet-weighted openSeaFetch
//   4. CS_HydroNormalAndPack      : Computes Gaussian-smoothed 2D offshore unit normal & packs WaterHydroMap (t113)
//   5. CS_HydroMg* (6-lvl V-Cycle): Solves Screened-Darcy Potential Flow -div(c(h)*grad(phi)) + (c(h)/L^2)*(phi - phi_macro) = 0
//                                   with exact Neumann no-penetration walls (dphi/dn = 0) on dry banks, islands & sandbars
//   6. CS_HydroFlowInit           : Extracts one-sided wet -grad(phi) Venturi velocity + Manning bed-slope turbulence/riffles
//   7. CS_HydroFlowSmooth         : Wet-only gentle smoothing + 1-texel shoreline apron extrapolation
//   8. CS_HydroFoamAdvect         : FluidFlux MF_FluxFoam + MF_FluxAdvectFoam streamline foam advection -> WaterFlowMap (t114)

cbuffer HydroParams : register(b0)
{
	uint gGridSize;      // 512 (or coarse multigrid level 256..16)
	uint gJfaStep;       // JFA step in CS_HYDRO_JFA, or Red-Black parity (0/1) in CS_HYDRO_MG_SMOOTH
	float gTexelMeters;  // Physical meters per texel at current level (0.571429 m at 512x512)
	float gPad0;         // Relaxation factor omega in CS_HYDRO_MG_SMOOTH
};

static const float kWaterlineThresholdM = 0.05;
static const float kMaxShoreDistM = 250.0;
static const float kFlowScreenLengthM = 42.0;        // Physical screening length L_screen (m): pure mass-conserving potential flow on all channels/bends/islands < 42 m
static const float kCellSizeMeters = 4096.0 / 70.0;  // 58.514286 m per FO4 exterior cell (unit normalization for |grad(geoPotential)|)

// -----------------------------------------------------------------------------
// Pass 1: Seed JFA on dry shoreline texels (signedWaterDepthM <= 0.05 m)
// -----------------------------------------------------------------------------
#ifdef CS_HYDRO_SEED
Texture2D<float4> gHydroInput : register(t0);  // R=signedDepthM, G=cellOpenSeaFetch, BA=macroDownstreamXY
RWTexture2D<float2> gJfaOut : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= gGridSize || id.y >= gGridSize)
		return;
	const float depthM = gHydroInput.Load(int3(id.xy, 0)).r;
	gJfaOut[id.xy] = (depthM <= kWaterlineThresholdM) ? float2(id.xy) : float2(-1.0, -1.0);
}
#endif

// -----------------------------------------------------------------------------
// Pass 2: 3x3 Jump Flooding step (step = 128 -> 64 -> 32 -> 16 -> 8 -> 4 -> 2 -> 1)
// -----------------------------------------------------------------------------
#ifdef CS_HYDRO_JFA
Texture2D<float2> gJfaIn : register(t0);
RWTexture2D<float2> gJfaOut : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= gGridSize || id.y >= gGridSize)
		return;

	const int2 coord = int2(id.xy);
	const int maxC = int(gGridSize) - 1;
	const int step = int(gJfaStep);
	const float2 p = float2(coord);

	float2 bestSeed = float2(-1.0, -1.0);
	float bestDistSq = 1.0e20;

	[unroll] for (int dy = -1; dy <= 1; ++dy)
	{
		[unroll] for (int dx = -1; dx <= 1; ++dx)
		{
			const int2 sCoord = clamp(coord + int2(dx, dy) * step, int2(0, 0), int2(maxC, maxC));
			const float2 seed = gJfaIn.Load(int3(sCoord, 0));
			if (seed.x >= 0.0) {
				const float2 diff = p - seed;
				const float d2 = dot(diff, diff);
				if (d2 < bestDistSq) {
					bestDistSq = d2;
					bestSeed = seed;
				}
			}
		}
	}

	gJfaOut[id.xy] = bestSeed;
}
#endif

// -----------------------------------------------------------------------------
// Pass 3a: Assemble un-clamped Euclidean shoreDistM + Gaussian-smoothed openSeaFetch
// -----------------------------------------------------------------------------
#ifdef CS_HYDRO_DIST_FETCH
Texture2D<float4> gHydroInput : register(t0);
Texture2D<float2> gJfaIn : register(t1);
RWTexture2D<float4> gHydroTempOut : register(u0);  // R=shoreDistM, G=signedDepthM, B=wetMask, A=smoothFetch

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= gGridSize || id.y >= gGridSize)
		return;

	const int2 coord = int2(id.xy);
	const int maxC = int(gGridSize) - 1;
	const float4 inp = gHydroInput.Load(int3(coord, 0));
	const float2 seed = gJfaIn.Load(int3(coord, 0));
	const bool isWet = inp.r > kWaterlineThresholdM;

	float shoreDistM = 0.0;
	if (isWet) {
		shoreDistM = (seed.x >= 0.0) ? (length(float2(coord) - seed) * gTexelMeters) : kMaxShoreDistM;
	}

	// Smooth cell-level openSeaFetch across a 5x5 wet-weighted kernel (~+/-9.1 m physical radius matching W4)
	// so estuaries transition smoothly and shoreline texels never dip to 0 from adjacent dry land cells.
	static const float kW[5] = { 1.0, 4.0, 6.0, 4.0, 1.0 };
	const int fetchStride = max(int(round(4.57 / max(gTexelMeters, 0.1))), 1);
	float fetchSum = 0.0;
	float wSum = 0.0;
	[unroll] for (int dy = -2; dy <= 2; ++dy)
	{
		[unroll] for (int dx = -2; dx <= 2; ++dx)
		{
			const int2 nc = clamp(coord + int2(dx, dy) * fetchStride, int2(0, 0), int2(maxC, maxC));
			const float4 nInp = gHydroInput.Load(int3(nc, 0));
			const float kw = kW[dx + 2] * kW[dy + 2];
			const float wetW = (nInp.r > -0.25) ? 1.0 : 0.05;
			fetchSum += nInp.g * kw * wetW;
			wSum += kw * wetW;
		}
	}
	const float smoothFetch = (wSum > 1e-4) ? saturate(fetchSum / wSum) : saturate(inp.g);

	gHydroTempOut[id.xy] = float4(shoreDistM, inp.r, isWet ? 1.0 : 0.0, smoothFetch);
}
#endif

// -----------------------------------------------------------------------------
// Pass 3b: Gaussian-smoothed 2D offshore normal + final WaterHydroMap (t113)
// -----------------------------------------------------------------------------
#ifdef CS_HYDRO_NORMAL_PACK
Texture2D<float4> gHydroTemp : register(t0);
Texture2D<float2> gJfaIn : register(t1);
RWTexture2D<float4> gHydroOut : register(u0);  // R=shoreDistM, GB=offshoreNormalXY, A=openSeaFetch

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= gGridSize || id.y >= gGridSize)
		return;

	const int2 coord = int2(id.xy);
	const int maxC = int(gGridSize) - 1;
	const float4 center = gHydroTemp.Load(int3(coord, 0));

	// 5x5 derivative-of-Gaussian gradient of shoreDistM over a resolution-independent +/-4.56 m physical window
	// (stride = 4 at 512x512, matching W4 256x256 stride = 2) eliminates 1.83 m LAND vertex stair-stepping along rocky coasts.
	static const float kG[5] = { 1.0, 4.0, 6.0, 4.0, 1.0 };
	static const float kD[5] = { -2.0, -1.0, 0.0, 1.0, 2.0 };
	const int normStride = max(int(round(2.28 / max(gTexelMeters, 0.1))), 1);
	float gx = 0.0;
	float gy = 0.0;
	float distSmooth = 0.0;
	float wSmooth = 0.0;

	[unroll] for (int dy = -2; dy <= 2; ++dy)
	{
		[unroll] for (int dx = -2; dx <= 2; ++dx)
		{
			const int2 nc = clamp(coord + int2(dx, dy) * normStride, int2(0, 0), int2(maxC, maxC));
			const float d = gHydroTemp.Load(int3(nc, 0)).r;
			gx += d * kD[dx + 2] * kG[dy + 2];
			gy += d * kG[dx + 2] * kD[dy + 2];
			const float gw = kG[dx + 2] * kG[dy + 2];
			distSmooth += d * gw;
			wSmooth += gw;
		}
	}

	float2 offshoreN = float2(gx, gy);
	float nLen = length(offshoreN);
	if (nLen > 1e-4) {
		offshoreN /= nLen;
	} else {
		// Far offshore or exact land interior: fall back to direct JFA vector if a seed exists.
		const float2 seed = gJfaIn.Load(int3(coord, 0));
		const float2 jfaV = float2(coord) - seed;
		const float jLen = (seed.x >= 0.0) ? length(jfaV) : 0.0;
		offshoreN = (jLen > 1e-3) ? (jfaV / jLen) : float2(0.0, 1.0);
	}

	// Preserve exact 0 at shoreline while gently smoothing quantized texel distance offshore.
	const float outDistM = (center.b > 0.5) ? clamp(lerp(center.r, distSmooth / max(wSmooth, 1.0), 0.35), 0.0, kMaxShoreDistM) : 0.0;
	gHydroOut[id.xy] = float4(outDistM, offshoreN.x, offshoreN.y, center.a);
}
#endif

// -----------------------------------------------------------------------------
// Shared helper for Stage R5A Multigrid Screened-Darcy Potential Flow operator:
//   (A * phi)_i = (sum_{j in E,W,N,S} c_{ij} + lam_i) * phi_i - sum_{j} c_{ij} * phi_j
//   c_{ij} = 0.5 * (c_i + c_j) if both i,j wet (c > 0), else 0 (exact Neumann zero-flux wall dphi/dn = 0).
// -----------------------------------------------------------------------------
#if defined(CS_HYDRO_MG_SMOOTH) || defined(CS_HYDRO_MG_RESIDUAL_RESTRICT)
void EvalMgStencil(
	Texture2D<float2> a_coeffTex,
	int2 a_coord,
	int a_maxC,
	float a_dxM,
	out float a_cE,
	out float a_cW,
	out float a_cN,
	out float a_cS,
	out float a_diag)
{
	const float2 center = a_coeffTex.Load(int3(a_coord, 0));
	const float c0 = center.x;
	const float pin = center.y;
	if (c0 <= 1e-6) {
		a_cE = a_cW = a_cN = a_cS = a_diag = 0.0;
		return;
	}

	const float cRight = (a_coord.x < a_maxC) ? a_coeffTex.Load(int3(a_coord + int2(1, 0), 0)).x : 0.0;
	const float cLeft = (a_coord.x > 0) ? a_coeffTex.Load(int3(a_coord + int2(-1, 0), 0)).x : 0.0;
	const float cUp = (a_coord.y < a_maxC) ? a_coeffTex.Load(int3(a_coord + int2(0, 1), 0)).x : 0.0;
	const float cDown = (a_coord.y > 0) ? a_coeffTex.Load(int3(a_coord + int2(0, -1), 0)).x : 0.0;

	a_cE = (cRight > 1e-6) ? 0.5 * (c0 + cRight) : 0.0;
	a_cW = (cLeft > 1e-6) ? 0.5 * (c0 + cLeft) : 0.0;
	a_cN = (cUp > 1e-6) ? 0.5 * (c0 + cUp) : 0.0;
	a_cS = (cDown > 1e-6) ? 0.5 * (c0 + cDown) : 0.0;

	const float kappa = (a_dxM / kFlowScreenLengthM) * (a_dxM / kFlowScreenLengthM);
	const float lam = lerp(kappa * c0, 4.0 * max(c0, 0.25), pin);
	a_diag = a_cE + a_cW + a_cN + a_cS + lam;
}
#endif

// -----------------------------------------------------------------------------
// Pass 3c-1: Initialize Level-0 Multigrid conductance, potential, and RHS
// -----------------------------------------------------------------------------
#ifdef CS_HYDRO_MG_INIT
Texture2D<float4> gHydroInput : register(t0);    // R=signedDepthM, G=cellFetch, B=macroGeoPot, A=hasMacroFlow
Texture2D<float4> gHydroMap : register(t1);      // R=shoreDistM, GB=offshoreN, A=smoothOpenSeaFetch
RWTexture2D<float2> gMgCoeffOut : register(u0);  // R=conductance c(h), G=outletPinMask [0..1]
RWTexture2D<float> gMgPhiOut : register(u1);
RWTexture2D<float> gMgRhsOut : register(u2);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= gGridSize || id.y >= gGridSize)
		return;

	const float4 inp = gHydroInput.Load(int3(id.xy, 0));
	const float4 hydro = gHydroMap.Load(int3(id.xy, 0));
	const float depthM = inp.r;
	const float smoothFetch = hydro.a;
	const float phi0 = max(inp.b, 0.0);
	const bool activeWet = (depthM > kWaterlineThresholdM) && (inp.a > 0.5) && (smoothFetch < 0.70);

	if (!activeWet) {
		gMgCoeffOut[id.xy] = float2(0.0, 0.0);
		gMgPhiOut[id.xy] = 0.0;
		gMgRhsOut[id.xy] = 0.0;
		return;
	}

	const float cond = 0.25 + clamp(depthM, 0.0, 1.80);
	// Pin ocean mouths and basin outlet terminals (phi0 <= 0.05) firmly to 0 so rivers drain cleanly.
	const float pin = (phi0 <= 0.05) ? 1.0 : 0.0;
	const float kappa = (gTexelMeters / kFlowScreenLengthM) * (gTexelMeters / kFlowScreenLengthM);
	const float lam = lerp(kappa * cond, 4.0 * max(cond, 0.25), pin);

	gMgCoeffOut[id.xy] = float2(cond, pin);
	gMgPhiOut[id.xy] = phi0;
	gMgRhsOut[id.xy] = lam * phi0;
}
#endif

// -----------------------------------------------------------------------------
// Pass 3c-2: Wet-weighted 2x2 conductance/pin restriction (level l -> level l+1)
// -----------------------------------------------------------------------------
#ifdef CS_HYDRO_MG_RESTRICT_COEFF
Texture2D<float2> gMgCoeffFine : register(t0);
RWTexture2D<float2> gMgCoeffCoarse : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= gGridSize || id.y >= gGridSize)
		return;

	const int2 base = int2(id.xy) * 2;
	const float2 c00 = gMgCoeffFine.Load(int3(base + int2(0, 0), 0));
	const float2 c10 = gMgCoeffFine.Load(int3(base + int2(1, 0), 0));
	const float2 c01 = gMgCoeffFine.Load(int3(base + int2(0, 1), 0));
	const float2 c11 = gMgCoeffFine.Load(int3(base + int2(1, 1), 0));

	const float w00 = (c00.x > 1e-6) ? 1.0 : 0.0;
	const float w10 = (c10.x > 1e-6) ? 1.0 : 0.0;
	const float w01 = (c01.x > 1e-6) ? 1.0 : 0.0;
	const float w11 = (c11.x > 1e-6) ? 1.0 : 0.0;
	const float wSum = w00 + w10 + w01 + w11;

	if (wSum <= 0.5) {
		gMgCoeffCoarse[id.xy] = float2(0.0, 0.0);
		return;
	}

	const float avgCond = (c00.x * w00 + c10.x * w10 + c01.x * w01 + c11.x * w11) / wSum;
	const float maxPin = max(max(c00.y * w00, c10.y * w10), max(c01.y * w01, c11.y * w11));
	gMgCoeffCoarse[id.xy] = float2(avgCond, maxPin);
}
#endif

// -----------------------------------------------------------------------------
// Pass 3c-3: In-place Red-Black SOR smoother on current Multigrid level
// -----------------------------------------------------------------------------
#ifdef CS_HYDRO_MG_SMOOTH
Texture2D<float2> gMgCoeff : register(t0);
Texture2D<float> gMgRhs : register(t1);
RWTexture2D<float> gMgPhi : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= gGridSize || id.y >= gGridSize)
		return;
	if (((id.x + id.y) & 1u) != (gJfaStep & 1u))
		return;

	const int2 coord = int2(id.xy);
	const int maxC = int(gGridSize) - 1;
	float cE, cW, cN, cS, diag;
	EvalMgStencil(gMgCoeff, coord, maxC, gTexelMeters, cE, cW, cN, cS, diag);
	if (diag <= 1e-6)
		return;

	float acc = gMgRhs.Load(int3(coord, 0));
	if (cE > 0.0)
		acc += cE * gMgPhi[uint2(coord + int2(1, 0))];
	if (cW > 0.0)
		acc += cW * gMgPhi[uint2(coord + int2(-1, 0))];
	if (cN > 0.0)
		acc += cN * gMgPhi[uint2(coord + int2(0, 1))];
	if (cS > 0.0)
		acc += cS * gMgPhi[uint2(coord + int2(0, -1))];

	const float oldPhi = gMgPhi[id.xy];
	const float gsPhi = acc / diag;
	gMgPhi[id.xy] = oldPhi + gPad0 * (gsPhi - oldPhi);
}
#endif

// -----------------------------------------------------------------------------
// Pass 3c-4: Compute fine residual r = rhs - A*phi and restrict 2x2 to coarse RHS
//            (gGridSize = coarseN, gTexelMeters = fineTexelM)
// -----------------------------------------------------------------------------
#ifdef CS_HYDRO_MG_RESIDUAL_RESTRICT
Texture2D<float2> gMgCoeffFine : register(t0);
Texture2D<float> gMgPhiFine : register(t1);
Texture2D<float> gMgRhsFine : register(t2);
Texture2D<float2> gMgCoeffCoarse : register(t3);
RWTexture2D<float> gMgRhsCoarse : register(u0);
RWTexture2D<float> gMgPhiCoarse : register(u1);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= gGridSize || id.y >= gGridSize)
		return;

	gMgPhiCoarse[id.xy] = 0.0;
	if (gMgCoeffCoarse.Load(int3(id.xy, 0)).x <= 1e-6) {
		gMgRhsCoarse[id.xy] = 0.0;
		return;
	}

	const int fineMaxC = int(gGridSize * 2u) - 1;
	const int2 base = int2(id.xy) * 2;
	float rSum = 0.0;

	[unroll] for (int dy = 0; dy <= 1; ++dy)
	{
		[unroll] for (int dx = 0; dx <= 1; ++dx)
		{
			const int2 fc = base + int2(dx, dy);
			float cE, cW, cN, cS, diag;
			EvalMgStencil(gMgCoeffFine, fc, fineMaxC, gTexelMeters, cE, cW, cN, cS, diag);
			if (diag <= 1e-6)
				continue;

			float aPhi = diag * gMgPhiFine.Load(int3(fc, 0));
			if (cE > 0.0)
				aPhi -= cE * gMgPhiFine.Load(int3(fc + int2(1, 0), 0));
			if (cW > 0.0)
				aPhi -= cW * gMgPhiFine.Load(int3(fc + int2(-1, 0), 0));
			if (cN > 0.0)
				aPhi -= cN * gMgPhiFine.Load(int3(fc + int2(0, 1), 0));
			if (cS > 0.0)
				aPhi -= cS * gMgPhiFine.Load(int3(fc + int2(0, -1), 0));
			rSum += gMgRhsFine.Load(int3(fc, 0)) - aPhi;
		}
	}

	// 2D finite-volume coarsening (h -> 2h): sum of 4 fine residuals = mean * 4.
	gMgRhsCoarse[id.xy] = rSum;
}
#endif

// -----------------------------------------------------------------------------
// Pass 3c-5: Prolongate coarse error correction onto fine wet texels
// -----------------------------------------------------------------------------
#ifdef CS_HYDRO_MG_PROLONGATE
Texture2D<float2> gMgCoeffFine : register(t0);
Texture2D<float> gMgPhiCoarse : register(t1);
RWTexture2D<float> gMgPhiFine : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= gGridSize || id.y >= gGridSize)
		return;
	if (gMgCoeffFine.Load(int3(id.xy, 0)).x <= 1e-6)
		return;
	gMgPhiFine[id.xy] = gMgPhiFine[id.xy] + gMgPhiCoarse.Load(int3(id.xy >> 1u, 0));
}
#endif

// -----------------------------------------------------------------------------
// Pass 4: Construct divergence-free River FlowMap from solved potential -grad(phi)
//         (RG=riverVelocityMps, B=riverTurbulence, A=riffleMask)
// -----------------------------------------------------------------------------
#ifdef CS_HYDRO_FLOW_INIT
Texture2D<float4> gHydroInput : register(t0);  // R=signedDepthM, G=cellFetch, B=macroGeoPot, A=hasMacroFlow
Texture2D<float4> gHydroMap : register(t1);    // R=shoreDistM, GB=offshoreN, A=openSeaFetch
Texture2D<float> gMgPhi : register(t2);        // Solved smooth harmonic flow potential phi
Texture2D<float2> gMgCoeff : register(t3);     // R=conductance (>0 iff active flowing wet texel)
RWTexture2D<float4> gFlowOut : register(u0);   // RG=riverVelocityMps, B=riverTurbulence, A=riffleMask

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= gGridSize || id.y >= gGridSize)
		return;

	const int2 coord = int2(id.xy);
	const int maxC = int(gGridSize) - 1;
	const float4 inp = gHydroInput.Load(int3(coord, 0));
	const float4 hydro = gHydroMap.Load(int3(coord, 0));
	const float c0 = gMgCoeff.Load(int3(coord, 0)).x;

	if (c0 <= 1e-6) {
		gFlowOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	const float depthM = max(inp.r, 0.0);
	const float shoreDistM = hydro.r;
	const float openSeaFetch = hydro.a;
	const float inlandWeight = 1.0 - smoothstep(0.20, 0.65, openSeaFetch);
	if (inlandWeight <= 1e-3) {
		gFlowOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	// Exact wet-only one-sided finite difference of -grad(phi) so dry banks/sandbars never bias velocity.
	const float pC = gMgPhi.Load(int3(coord, 0));
	const bool wL = (coord.x > 0) && (gMgCoeff.Load(int3(coord + int2(-1, 0), 0)).x > 1e-6);
	const bool wR = (coord.x < maxC) && (gMgCoeff.Load(int3(coord + int2(1, 0), 0)).x > 1e-6);
	const bool wS = (coord.y > 0) && (gMgCoeff.Load(int3(coord + int2(0, -1), 0)).x > 1e-6);
	const bool wN = (coord.y < maxC) && (gMgCoeff.Load(int3(coord + int2(0, 1), 0)).x > 1e-6);

	float gx = 0.0;
	if (wL && wR) {
		gx = 0.5 * (gMgPhi.Load(int3(coord + int2(1, 0), 0)) - gMgPhi.Load(int3(coord + int2(-1, 0), 0)));
	} else if (wR) {
		gx = gMgPhi.Load(int3(coord + int2(1, 0), 0)) - pC;
	} else if (wL) {
		gx = pC - gMgPhi.Load(int3(coord + int2(-1, 0), 0));
	}

	float gy = 0.0;
	if (wS && wN) {
		gy = 0.5 * (gMgPhi.Load(int3(coord + int2(0, 1), 0)) - gMgPhi.Load(int3(coord + int2(0, -1), 0)));
	} else if (wN) {
		gy = gMgPhi.Load(int3(coord + int2(0, 1), 0)) - pC;
	} else if (wS) {
		gy = pC - gMgPhi.Load(int3(coord + int2(0, -1), 0));
	}

	const float2 negGradM = float2(-gx, -gy) / max(gTexelMeters, 1e-3);
	const float gradMagM = length(negGradM);
	if (gradMagM <= 1e-5) {
		gFlowOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	const float2 flowDir = negGradM / gradMagM;
	// Dimensionless Venturi flux factor (~1.0 on a standard straight reach, >1.3 through narrow chutes,
	// -> 0 naturally inside calm dead-end coves and wide stagnant bays).
	const float relFlux = gradMagM * kCellSizeMeters;
	const float fluxActive = smoothstep(0.03, 0.25, relFlux);
	const float venturiScale = clamp(0.42 + 0.58 * relFlux, 0.30, 1.55);

	// Stage R2: Compute physical streamwise riverbed gradient & shallow-shoal Froude riffle/turbulence channels.
	// Using streamwise gradient abs(dot(grad(depth), flowDir)) isolates true rapids/drops & uneven cobble shoals
	// while ignoring steep vertical riverbank seawalls on calm wide rivers.
	const float dW = gHydroInput.Load(int3(clamp(coord + int2(-2, 0), int2(0, 0), int2(maxC, maxC)), 0)).r;
	const float dE = gHydroInput.Load(int3(clamp(coord + int2(2, 0), int2(0, 0), int2(maxC, maxC)), 0)).r;
	const float dS = gHydroInput.Load(int3(clamp(coord + int2(0, -2), int2(0, 0), int2(maxC, maxC)), 0)).r;
	const float dN = gHydroInput.Load(int3(clamp(coord + int2(0, 2), int2(0, 0), int2(maxC, maxC)), 0)).r;
	const float2 depthGrad = float2(dE - dW, dN - dS) / max(4.0 * gTexelMeters, 1e-3);
	const float streamSlope = abs(dot(depthGrad, flowDir));
	const float midChannelSlope = length(depthGrad) * smoothstep(2.0, 5.5, shoreDistM);
	const float effectiveBedSlope = max(streamSlope, midChannelSlope * 0.65);

	// Physical open-channel velocity profile:
	//   - Bank boundary-layer friction affects the immediate 0..2.2 m shoreline
	//   - Narrow shallow creeks naturally flow brisker than wide deep sluggish basins
	//   - Venturi continuity + Manning slope acceleration boost velocity over narrows & steep rocky drops.
	const float bankDrag = lerp(0.45, 1.0, smoothstep(0.0, 2.2, shoreDistM));
	const float channelEnergy = lerp(1.12, 0.72, smoothstep(4.5, 22.0, shoreDistM));
	const float slopeFactor = smoothstep(0.04, 0.22, effectiveBedSlope);
	const float slopeSpeedBoost = 1.0 + 0.50 * slopeFactor * smoothstep(0.06, 0.30, depthM);
	const float speedMps = 0.72 * bankDrag * channelEnergy * inlandWeight * fluxActive * venturiScale * slopeSpeedBoost;

	// Shallow cobble riffle / rapid indicator: peaks in 0.08..0.60 m shallow cobble shoals, dropping cleanly
	// to 0 in > 1.35 m deep creek pools & wide calm river channels for crisp pool-vs-riffle contrast.
	const float shallowRiffle = smoothstep(0.06, 0.20, depthM) * (1.0 - smoothstep(0.45, 1.35, depthM));
	const float narrowCreekBoost = 1.0 - smoothstep(4.5, 14.0, shoreDistM);
	const float flowActive = saturate(speedMps / 0.24);
	const float riffleMask = saturate((0.65 * slopeFactor + 0.52 * shallowRiffle * lerp(0.45, 1.0, narrowCreekBoost)) * flowActive * inlandWeight);
	const float riverTurbulence = saturate((0.48 * slopeFactor + 0.34 * shallowRiffle + 0.24 * saturate((speedMps - 0.32) / 0.65)) * inlandWeight * smoothstep(0.04, 0.20, depthM));

	gFlowOut[id.xy] = float4(flowDir * speedMps, riverTurbulence, riffleMask);
}
#endif

// -----------------------------------------------------------------------------
// Pass 5: Wet-only gentle smoothing + 1-texel shoreline apron extrapolation
//         (eliminates texel staircase derivatives while keeping bilinear bank filtering smooth)
// -----------------------------------------------------------------------------
#ifdef CS_HYDRO_FLOW_SMOOTH
Texture2D<float4> gFlowIn : register(t0);
Texture2D<float4> gHydroMap : register(t1);
Texture2D<float4> gHydroInput : register(t2);
RWTexture2D<float4> gFlowOut : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= gGridSize || id.y >= gGridSize)
		return;

	const int2 coord = int2(id.xy);
	const int maxC = int(gGridSize) - 1;
	const float4 hydro = gHydroMap.Load(int3(coord, 0));
	const float depthM = gHydroInput.Load(int3(coord, 0)).r;
	const float4 centerV = gFlowIn.Load(int3(coord, 0));
	const bool inApron = (depthM > -0.35) && (depthM <= kWaterlineThresholdM);
	if (depthM <= -0.35 || (!inApron && hydro.r <= 0.0 && dot(centerV.xy, centerV.xy) <= 1e-6)) {
		gFlowOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	static const float kG[3] = { 1.0, 2.0, 1.0 };
	float4 vSum = float4(0.0, 0.0, 0.0, 0.0);
	float wSum = 0.0;
	[unroll] for (int dy = -1; dy <= 1; ++dy)
	{
		[unroll] for (int dx = -1; dx <= 1; ++dx)
		{
			const int2 nc = clamp(coord + int2(dx, dy), int2(0, 0), int2(maxC, maxC));
			const float nDepth = gHydroInput.Load(int3(nc, 0)).r;
			const float4 nv = gFlowIn.Load(int3(nc, 0));
			if (nDepth > kWaterlineThresholdM && (gHydroMap.Load(int3(nc, 0)).r > 0.0 || dot(nv.xy, nv.xy) > 1e-8)) {
				const float gw = kG[dx + 1] * kG[dy + 1];
				vSum += nv * gw;
				wSum += gw;
			}
		}
	}

	float4 v = (wSum > 1e-4) ? (vSum / wSum) : centerV;

	// Re-enforce zero bank-penetration on immediate shoreline band.
	if (hydro.r < 4.0) {
		const float2 rawN = hydro.gb;
		const float nLen = length(rawN);
		if (nLen > 0.1) {
			const float2 N = rawN / nLen;
			const float vn = dot(v.xy, N);
			if (vn < 0.0) {
				v.xy -= N * (vn * (1.0 - saturate(hydro.r / 4.0)));
			}
		}
	}

	gFlowOut[id.xy] = v;
}
#endif

// -----------------------------------------------------------------------------
// Pass 6: FluidFlux MF_FluxFoam + MF_FluxAdvectFoam steady-state streamline foam advection (0.00 ms steady state)
// Preserves RG (flowVelMps) and B (riverTurbulence) verbatim while advecting & decaying A (riverFoamField)
// downstream along real WaterFlowMap streamlines from hydraulic rapids (bed slope, Froude shoals, bend shear).
// -----------------------------------------------------------------------------
#ifdef CS_HYDRO_FOAM_ADVECT
Texture2D<float4> gFlowIn : register(t0);      // RG=flowVelMps, B=riverTurbulence, A=prevFoamField
Texture2D<float4> gHydroMap : register(t1);    // R=shoreDistM, GB=offshoreN, A=openSeaFetch
Texture2D<float4> gHydroInput : register(t2);  // R=signedDepthM, G=cellFetch, BA=macroDownstreamXY
RWTexture2D<float4> gFlowOut : register(u0);

float SampleFoamBilinearWet(float2 a_coordF, int a_maxC)
{
	const float2 clamped = clamp(a_coordF, float2(0.0, 0.0), float2(a_maxC, a_maxC));
	const int2 c00 = int2(floor(clamped));
	const int2 c10 = min(c00 + int2(1, 0), int2(a_maxC, a_maxC));
	const int2 c01 = min(c00 + int2(0, 1), int2(a_maxC, a_maxC));
	const int2 c11 = min(c00 + int2(1, 1), int2(a_maxC, a_maxC));
	const float2 f = clamped - float2(c00);

	const float w00 = (1.0 - f.x) * (1.0 - f.y) * step(0.03, gHydroInput.Load(int3(c00, 0)).r);
	const float w10 = f.x * (1.0 - f.y) * step(0.03, gHydroInput.Load(int3(c10, 0)).r);
	const float w01 = (1.0 - f.x) * f.y * step(0.03, gHydroInput.Load(int3(c01, 0)).r);
	const float w11 = f.x * f.y * step(0.03, gHydroInput.Load(int3(c11, 0)).r);
	const float wSum = w00 + w10 + w01 + w11;
	if (wSum <= 1e-4)
		return 0.0;

	const float f00 = gFlowIn.Load(int3(c00, 0)).w;
	const float f10 = gFlowIn.Load(int3(c10, 0)).w;
	const float f01 = gFlowIn.Load(int3(c01, 0)).w;
	const float f11 = gFlowIn.Load(int3(c11, 0)).w;
	return (f00 * w00 + f10 * w10 + f01 * w01 + f11 * w11) / wSum;
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= gGridSize || id.y >= gGridSize)
		return;

	const int2 coord = int2(id.xy);
	const int maxC = int(gGridSize) - 1;
	const float4 cur = gFlowIn.Load(int3(coord, 0));
	const float4 hydro = gHydroMap.Load(int3(coord, 0));
	const float4 inp = gHydroInput.Load(int3(coord, 0));

	const float depthM = max(inp.r, 0.0);
	const float inlandWeight = 1.0 - smoothstep(0.20, 0.65, hydro.a);
	if (depthM <= 0.03 || inlandWeight <= 1e-3) {
		gFlowOut[id.xy] = float4(cur.xyz, 0.0);
		return;
	}

	const float2 vel = cur.xy;
	const float speedMps = length(vel);
	if (speedMps <= 0.05) {
		gFlowOut[id.xy] = float4(cur.xyz, cur.w * 0.65);
		return;
	}

	// Semi-Lagrangian upstream backtrace along local streamline (dt = 1.05 s/step; 16 steps = ~10-12 m trail).
	static const float kAdvectDt = 1.05;
	const float2 prevCoord = float2(coord) - vel * (kAdvectDt / max(gTexelMeters, 0.1));
	const float foamUp = SampleFoamBilinearWet(prevCoord, maxC);

	// Hydraulic foam generation sources (FluidFlux MF_FluxFoam + Chanson 2009 open-channel aeration):
	//   1) Streamwise riverbed drop (hydraulic jumps / submerged cobble steps)
	//   2) Velocity shear & convergence around bends, sandbars, and channel constrictions
	//   3) High-Froude shallow cobble riffles (Fr = v / sqrt(g * h); 0 in deep calm pools)
	const float2 fDir = vel / speedMps;
	const float dW = gHydroInput.Load(int3(clamp(coord + int2(-2, 0), int2(0, 0), int2(maxC, maxC)), 0)).r;
	const float dE = gHydroInput.Load(int3(clamp(coord + int2(2, 0), int2(0, 0), int2(maxC, maxC)), 0)).r;
	const float dS = gHydroInput.Load(int3(clamp(coord + int2(0, -2), int2(0, 0), int2(maxC, maxC)), 0)).r;
	const float dN = gHydroInput.Load(int3(clamp(coord + int2(0, 2), int2(0, 0), int2(maxC, maxC)), 0)).r;
	const float2 depthGrad = float2(dE - dW, dN - dS) / max(4.0 * gTexelMeters, 1e-3);
	const float streamSlope = abs(dot(depthGrad, fDir));

	const float2 vW = gFlowIn.Load(int3(clamp(coord + int2(-2, 0), int2(0, 0), int2(maxC, maxC)), 0)).xy;
	const float2 vE = gFlowIn.Load(int3(clamp(coord + int2(2, 0), int2(0, 0), int2(maxC, maxC)), 0)).xy;
	const float2 vS = gFlowIn.Load(int3(clamp(coord + int2(0, -2), int2(0, 0), int2(maxC, maxC)), 0)).xy;
	const float2 vN = gFlowIn.Load(int3(clamp(coord + int2(0, 2), int2(0, 0), int2(maxC, maxC)), 0)).xy;
	const float invSpan = rcp(max(4.0 * gTexelMeters, 1e-3));
	const float curl = abs((vE.y - vW.y) - (vN.x - vS.x)) * invSpan;
	const float conv = max(-((vE.x - vW.x) + (vN.y - vS.y)) * invSpan, 0.0);

	const float froude = speedMps * rsqrt(9.81 * max(depthM, 0.14));
	const float speedGate = smoothstep(0.28, 0.62, speedMps);
	const float shallowBar = smoothstep(0.05, 0.12, depthM) * (1.0 - smoothstep(0.22, 0.38, depthM));

	// True local channel half-width via +/-14 m (+/-24 texel) WaterHydroMap probe:
	// distinguishes a genuinely narrow upland creek (Sanctuary Creek: max shoreDist <= 8 m everywhere)
	// from the shallow bank/flooded seawall of a 120 m-wide urban river (Charles River: 14 m offshore is 16-20 m wide).
	const float dR0 = hydro.r;
	const float dRW = gHydroMap.Load(int3(clamp(coord + int2(-24, 0), int2(0, 0), int2(maxC, maxC)), 0)).r;
	const float dRE = gHydroMap.Load(int3(clamp(coord + int2(24, 0), int2(0, 0), int2(maxC, maxC)), 0)).r;
	const float dRS = gHydroMap.Load(int3(clamp(coord + int2(0, -24), int2(0, 0), int2(maxC, maxC)), 0)).r;
	const float dRN = gHydroMap.Load(int3(clamp(coord + int2(0, 24), int2(0, 0), int2(maxC, maxC)), 0)).r;
	const float maxChannelHalfWidthM = max(dR0, max(max(dRW, dRE), max(dRS, dRN)));
	const float narrowChannel = 1.0 - smoothstep(9.0, 15.5, maxChannelHalfWidthM);

	// Localized hydraulic aeration hotspots ONLY (submerged bed drops, sandbar/bend shear & convergence,
	// and ankle-deep <0.30 m gravel bars) gated by real channel geometry so wide-river seawalls & flooded
	// walkways never spawn false mountain-brook rapids while narrow upland creeks keep rich streamline trails.
	const float slopeGen = smoothstep(0.055, 0.20, streamSlope) * speedGate * (1.0 - smoothstep(0.70, 1.40, depthM)) * lerp(0.10, 1.0, narrowChannel);
	const float shearGen = smoothstep(0.085, 0.28, curl + conv * 1.45) * speedGate * (1.0 - smoothstep(0.65, 1.35, depthM)) * narrowChannel;
	const float froudeGen = smoothstep(0.32, 0.56, froude) * shallowBar * narrowChannel;

	const float source = saturate(0.78 * slopeGen + 0.68 * shearGen + 0.68 * froudeGen) * inlandWeight;

	// Natural streamline persistence (~6-10 m trails past rapids), cleanly decaying to 0 in deeper calm pools.
	const float depthDecay = lerp(0.86, 0.68, smoothstep(0.55, 1.30, depthM));
	const float speedDecay = lerp(0.72, 1.0, smoothstep(0.24, 0.54, speedMps));
	const float decay = depthDecay * speedDecay;
	const float foamNext = saturate(foamUp * decay + source * 0.22);

	gFlowOut[id.xy] = float4(cur.xyz, foamNext);
}
#endif
