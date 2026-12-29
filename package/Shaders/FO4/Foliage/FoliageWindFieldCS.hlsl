// SPDX-License-Identifier: GPL-3.0-only
// Phase F3: World-space 256x256 (128 m x 128 m, 0.50 m/texel) toroidal 2D traveling wind gust & turbulence field.
// - Driven exclusively by WeatherCore's single physical 10 m wind velocity & gust state (FO4SharedData::WeatherWindState).
// - Uses exact unsigned bitwise toroidal mapping (& 255u) so negative world coordinates (e.g. x = -80,000) match positive coords.
// - Pure translation-invariant Lagrangian advection (relM = worldPosM - AdvectPosM, where AdvectPosM = integral(kAdvect * windVel dt)):
//     * Never dots absolute worldPosM with time-varying WindDir(t) (zero lever-arm rotation speed at map edges).
//     * Never multiplies SimTimeSec by variable WindSpeedMps (zero t * dv/dt phase explosion at long uptimes).
// - Outputs RGBA16F:
//     .xy = instantaneous local 2D physical wind velocity (m/s, east/north)
//     .z  = local gust surge envelope [0..1.5] (drives L2 leaf-flutter bursts & grass-wave flattening crests)
//     .w  = local cross-wind vorticity / eddy curl [-1..1] (drives L1 lateral branch sway & twist)

cbuffer WindFieldCB : register(b0)
{
	int2 OriginCell;
	float2 WindVelMps;       // WeatherCore effective 10 m wind velocity (m/s, east/north)
	float2 AdvectPosM;       // Continuously integrated Lagrangian advection offset (meters)
	float2 WindDir;          // Unit horizontal wind direction (east/north)
	float WindSpeedMps;      // Effective 10 m wind speed magnitude (m/s; 0 indoors)
	float GlobalGustFactor;  // WeatherCore positive gust surge [0..1]
	float Turbulence;        // Effective turbulence intensity [0..1]
	float SimTimeSec;        // Monotonic wind simulation clock (seconds)
};

RWTexture2D<float4> CurrWindTex : register(u0);

static const uint kFieldSize = 256u;
static const uint kFieldMask = 255u;
static const float kCellMeters = 0.50;  // 128 m / 256 texels

float Hash21(float2 a_p)
{
	a_p = frac(a_p * float2(123.34, 456.21));
	a_p += dot(a_p, a_p + 45.32);
	return frac(a_p.x * a_p.y);
}

float ValueNoise2D(float2 a_p)
{
	const float2 i = floor(a_p);
	const float2 f = frac(a_p);
	const float2 u = f * f * (3.0 - 2.0 * f);
	const float n00 = Hash21(i + float2(0.0, 0.0));
	const float n10 = Hash21(i + float2(1.0, 0.0));
	const float n01 = Hash21(i + float2(0.0, 1.0));
	const float n11 = Hash21(i + float2(1.0, 1.0));
	return lerp(lerp(n00, n10, u.x), lerp(n01, n11, u.x), u.y);
}

// Smooth 2-octave curl-friendly turbulence in [-1, 1].
float Fbm2(float2 a_p)
{
	const float n0 = ValueNoise2D(a_p) * 2.0 - 1.0;
	const float n1 = ValueNoise2D(a_p * 2.07 + float2(19.3, 37.1)) * 2.0 - 1.0;
	return n0 * 0.68 + n1 * 0.32;
}

[numthreads(8, 8, 1)] void main(uint3 a_tid : SV_DispatchThreadID) {
	if (any(a_tid.xy >= kFieldSize))
		return;

	if (WindSpeedMps <= 0.04) {
		CurrWindTex[a_tid.xy] = 0.0.xxxx;
		return;
	}

	// Exact unsigned bitwise toroidal coordinate mapping (immune to negative world coordinates).
	const uint2 wrapOrigin = uint2(OriginCell) & kFieldMask;
	const uint2 localCell = (a_tid.xy - wrapOrigin) & kFieldMask;
	const int2 worldCell = OriginCell + int2(localCell);

	// Pure translation-invariant Lagrangian frame: d(relM)/dt = -kAdvect * WindVel everywhere on the map.
	const float2 worldPosM = (float2(worldCell) + 0.5) * kCellMeters;
	const float2 relM = worldPosM - AdvectPosM;
	const float2 crossDir = float2(-WindDir.y, WindDir.x);

	// 1) Macro traveling gust wave fronts (24 m & 42 m scales with gentle organic domain warp).
	//    SimTimeSec only multiplies tiny constants (0.035 / 0.030) so weather gusts never cause phase jumps.
	const float2 warp = float2(
							Fbm2(relM * 0.024 + float2(0.0, SimTimeSec * 0.035)),
							Fbm2(relM * 0.024 + float2(31.7, -SimTimeSec * 0.030))) *
	                    0.48;
	const float macroA = ValueNoise2D(relM * (1.0 / 24.0) + warp);
	const float macroB = ValueNoise2D(relM * (1.0 / 42.0) - warp * 0.55 + float2(13.7, 29.3));
	// Sharpen crests gently to create distinct sweeping gust surges separated by calmer lulls.
	const float macroCrest = pow(smoothstep(0.18, 0.84, macroA * 0.62 + macroB * 0.38), 1.35);

	// 2) Meso-scale turbulent eddies (11.5 m patches) advected seamlessly by relM with slow internal churn.
	const float2 eddyCoord = relM * (1.0 / 11.5) + float2(SimTimeSec * 0.055, -SimTimeSec * 0.045);
	const float mesoSpeed = Fbm2(eddyCoord + float2(7.1, 13.7));
	const float mesoCurl = Fbm2(eddyCoord * 1.18 + float2(43.2, 29.5));

	const float turb = saturate(Turbulence);
	const float gustFactor = saturate(GlobalGustFactor);

	// Local speed modulation around WeatherCore's effective 10 m wind speed.
	// Troughs relax to ~0.45x mean between gusts; crests surge smoothly up to ~1.55x-1.95x.
	const float spatialMod = 0.45 + 0.88 * macroCrest + (0.20 + 0.18 * turb) * mesoSpeed;
	const float localSpeedMps = max(WindSpeedMps * max(spatialMod, 0.18) * (1.0 + 0.40 * gustFactor), 0.0);

	// Localized lateral gust deflection (+/- 13 deg in calm breeze up to +/- 27 deg in turbulent storms).
	const float lateralBias = mesoCurl * (0.22 + 0.28 * turb);
	const float2 localDir = normalize(WindDir + crossDir * lateralBias + 1e-5);
	const float2 localVelMps = localDir * localSpeedMps;

	// Local gust surge envelope [0..1.5]: peaks cleanly where macro gust fronts align with positive eddies & storm gusts.
	const float gustEnvelope = saturate(macroCrest * 0.80 + max(mesoSpeed, 0.0) * (0.35 + 0.30 * turb)) *
	                           (0.55 + 0.75 * gustFactor + 0.25 * saturate(WindSpeedMps / 10.0));

	CurrWindTex[a_tid.xy] = float4(localVelMps, gustEnvelope, clamp(mesoCurl, -1.0, 1.0));
}
