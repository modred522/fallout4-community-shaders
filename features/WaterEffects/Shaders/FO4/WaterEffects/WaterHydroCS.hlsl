// SPDX-License-Identifier: GPL-3.0-only
// Stage W3B: World-space 2D Hydrology & River FlowMap Compute Pipeline (256x256 over loaded 5x5 cells).
// Runs ONCE on cell transition / land stream-in (0.00 ms/frame steady state):
//   1. CS_HydroSeed          : Seeds Jump Flooding Algorithm (JFA) on dry shoreline texels
//   2. CS_HydroJFA           : 8-pass Euclidean 2D JFA nearest-shoreline solver (Rong & Tan 2006)
//   3. CS_HydroDistAndFetch  : Computes world shoreDistM + smooth wet-weighted openSeaFetch
//   4. CS_HydroNormalAndPack : Computes Gaussian-smoothed 2D offshore unit normal & packs WaterHydroMap (t113)
//   5. CS_HydroFlowInit      : Aligns macro downstream direction with riverbank tangents + monotonic mid-channel speed
//   6. CS_HydroFlowSmooth    : Wet-weighted bend smoothing (incl. still-water neighbors) + zero bank-penetration -> WaterFlowMap (t114)

cbuffer HydroParams : register(b0)
{
	uint gGridSize;      // 256
	uint gJfaStep;       // 128, 64, 32, 16, 8, 4, 2, 1
	float gTexelMeters;  // (5 * 4096 / 70) / 256 = 1.142857 m/texel
	float gPad0;
};

static const float kWaterlineThresholdM = 0.05;
static const float kMaxShoreDistM = 250.0;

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

	// Smooth cell-level openSeaFetch across a 5x5 wet-weighted kernel so estuaries transition
	// smoothly and shoreline texels never dip to 0 from adjacent dry land cells.
	static const float kW[5] = { 1.0, 4.0, 6.0, 4.0, 1.0 };
	float fetchSum = 0.0;
	float wSum = 0.0;
	[unroll] for (int dy = -2; dy <= 2; ++dy)
	{
		[unroll] for (int dx = -2; dx <= 2; ++dx)
		{
			const int2 nc = clamp(coord + int2(dx, dy) * 2, int2(0, 0), int2(maxC, maxC));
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

	// 5x5 derivative-of-Gaussian gradient of shoreDistM eliminates 1.83 m LAND vertex stair-stepping.
	static const float kG[5] = { 1.0, 4.0, 6.0, 4.0, 1.0 };
	static const float kD[5] = { -2.0, -1.0, 0.0, 1.0, 2.0 };
	float gx = 0.0;
	float gy = 0.0;
	float distSmooth = 0.0;
	float wSmooth = 0.0;

	[unroll] for (int dy = -2; dy <= 2; ++dy)
	{
		[unroll] for (int dx = -2; dx <= 2; ++dx)
		{
			const int2 nc = clamp(coord + int2(dx, dy), int2(0, 0), int2(maxC, maxC));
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
// Pass 4: Construct riverbank-aligned downstream river FlowMap (m/s)
// -----------------------------------------------------------------------------
#ifdef CS_HYDRO_FLOW_INIT
Texture2D<float4> gHydroInput : register(t0);  // R=signedDepthM, G=cellFetch, BA=macroDownstreamXY
Texture2D<float4> gHydroMap : register(t1);    // R=shoreDistM, GB=offshoreN, A=openSeaFetch
RWTexture2D<float2> gFlowOut : register(u0);   // RG=riverVelocityMps

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= gGridSize || id.y >= gGridSize)
		return;

	const int2 coord = int2(id.xy);
	const float4 inp = gHydroInput.Load(int3(coord, 0));
	const float4 hydro = gHydroMap.Load(int3(coord, 0));

	// Keep a 1-texel wet apron (-0.35 m) so bilinear shoreline filtering never zeroes bank velocity.
	if (inp.r <= -0.35) {
		gFlowOut[id.xy] = float2(0.0, 0.0);
		return;
	}

	const float shoreDistM = hydro.r;
	const float openSeaFetch = hydro.a;
	const float inlandWeight = 1.0 - smoothstep(0.20, 0.65, openSeaFetch);
	if (inlandWeight <= 1e-3) {
		gFlowOut[id.xy] = float2(0.0, 0.0);
		return;
	}

	const float2 macroD = inp.ba;
	const float macroLen = length(macroD);
	if (macroLen <= 0.05) {
		// Stagnant zero-gradient pond/puddle: keep essentially calm instead of inventing wind drift.
		gFlowOut[id.xy] = float2(0.0, 0.0);
		return;
	}
	const float2 D = macroD / macroLen;

	float2 flowDir = D;
	const float2 rawN = hydro.gb;
	const float nLen = length(rawN);
	if (nLen > 0.1) {
		const float2 N = rawN / nLen;
		const float2 T = float2(-N.y, N.x);
		const float align = dot(T, D);
		const float2 Tdown = (align >= 0.0) ? T : -T;

		// Align strictly parallel to curved riverbanks within 0..24 m while staying smooth at hairpin bends.
		const float bankProx = 1.0 - smoothstep(3.5, 24.0, shoreDistM);
		const float cornerSafe = smoothstep(0.08, 0.35, abs(align));
		flowDir = lerp(D, Tdown, bankProx * cornerSafe * 0.88);
		const float fLen = length(flowDir);
		flowDir = (fLen > 1e-4) ? (flowDir / fLen) : D;

		// Zero bank-penetration projection near shorelines so flow never rams into or out of a bank.
		if (shoreDistM < 8.5) {
			const float vn = dot(flowDir, N);
			if (vn < 0.0) {
				const float wallW = 1.0 - saturate(shoreDistM / 8.5);
				flowDir -= N * (vn * wallW);
				const float pLen = length(flowDir);
				flowDir = (pLen > 1e-4) ? (flowDir / pLen) : Tdown;
			}
		}
	}

	// Monotonic open-channel cross-section velocity profile (estimate: boundary-layer bank drag ramps
	// smoothly from 0.35x at bank waterline to 1.00x in mid-channel, strictly fastest in center, P1-11).
	const float channelProfile = lerp(0.35, 1.0, smoothstep(0.0, 14.0, shoreDistM));
	const float macroStrength = saturate(macroLen * 1.6);
	const float speedMps = 0.72 * channelProfile * inlandWeight * macroStrength;

	gFlowOut[id.xy] = flowDir * speedMps;
}
#endif

// -----------------------------------------------------------------------------
// Pass 5: Wet-weighted bend smoothing + zero bank-penetration cleanup
// -----------------------------------------------------------------------------
#ifdef CS_HYDRO_FLOW_SMOOTH
Texture2D<float2> gFlowIn : register(t0);
Texture2D<float4> gHydroMap : register(t1);
RWTexture2D<float2> gFlowOut : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= gGridSize || id.y >= gGridSize)
		return;

	const int2 coord = int2(id.xy);
	const int maxC = int(gGridSize) - 1;
	const float4 hydro = gHydroMap.Load(int3(coord, 0));
	const float2 centerV = gFlowIn.Load(int3(coord, 0));
	if (hydro.r <= 0.0 && dot(centerV, centerV) <= 1e-6) {
		gFlowOut[id.xy] = float2(0.0, 0.0);
		return;
	}

	static const float kG[5] = { 1.0, 4.0, 6.0, 4.0, 1.0 };
	float2 vSum = float2(0.0, 0.0);
	float wSum = 0.0;
	[unroll] for (int dy = -2; dy <= 2; ++dy)
	{
		[unroll] for (int dx = -2; dx <= 2; ++dx)
		{
			const int2 nc = clamp(coord + int2(dx, dy), int2(0, 0), int2(maxC, maxC));
			const float4 nHydro = gHydroMap.Load(int3(nc, 0));
			const float2 nv = gFlowIn.Load(int3(nc, 0));
			// Include zero-velocity wet neighbors (still ponds / open estuaries) in smoothing weights
			// while excluding dry land so river velocity decays naturally at river-mouth boundaries (P2-15).
			if (nHydro.r > 0.0 || dot(nv, nv) > 1e-8) {
				const float gw = kG[dx + 2] * kG[dy + 2];
				vSum += nv * gw;
				wSum += gw;
			}
		}
	}

	float2 v = (wSum > 1e-4) ? (vSum / wSum) : centerV;

	// Re-enforce zero bank-penetration after smoothing.
	if (hydro.r < 6.0) {
		const float2 rawN = hydro.gb;
		const float nLen = length(rawN);
		if (nLen > 0.1) {
			const float2 N = rawN / nLen;
			const float vn = dot(v, N);
			if (vn < 0.0) {
				v -= N * (vn * (1.0 - saturate(hydro.r / 6.0)));
			}
		}
	}

	gFlowOut[id.xy] = v;
}
#endif
