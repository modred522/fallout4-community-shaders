// SPDX-License-Identifier: GPL-3.0-only
// Phase G3b: Pure D3D11 SM5.0 World-Snapped Concentric GPU Grass Spawner & Frustum/Hi-Z Culler.
// Spawns real load-order grass species beyond vanilla BGSGrassManager fade distance (45 m -> 350+ m),
// sampling exact live 5x5 TESObjectLAND heightmaps inside loaded cells and baked .sgrs world LAND maps beyond,
// with zero swimming (integer world-grid hashing), zero roads/water leaks, and SharedHiZMax occlusion culling.

struct SgrsSpecies
{
	float4 BaseColorAndAlphaRef;  // xyz = linear fallback albedo, w = alphaTestRef
	float4 SizeAndRange;          // x = widthU, y = heightU, z = heightRange, w = colorRange
	float4 SlopeAndWater;         // x = minNormalZ, y = maxNormalZ, z = distFromWater, w = wavePeriod
	uint FirstIndex;
	uint TriCount;
	uint VertexOffset;
	uint SliceAndFlags;  // low16 = albedoSlice, high16 = SgrsSpeciesFlags
};

struct GrassVisibleInstance
{
	float3 WorldPos;     // absolute world X,Y,Z (grounded)
	uint SpeciesAndYaw;  // [0..7]=speciesId, [8..23]=unorm16 yaw, [24..31]=unorm8 scale (0..2.5)
	uint TintAndFade;    // RGBA8: sRGB landscape VCLR * jitter (rgb), fadeScale (a)
	uint SlopeAndPhase;  // [0..7]=snorm8 tiltX, [8..15]=snorm8 tiltY, [16..31]=unorm16 windPhase
};

cbuffer GrassCullCB : register(b0)
{
	row_major float4x4 CullViewProj;
	float4 FrustumPlanes[6];
	float4 CameraPosAdjustAndNear;  // xyz = PosAdjust, w = nearClip
	float4 EyeWorldAndFadeStart;    // xyz = eyeAbsWorld, w = startFadeUnits (vanilla grass start fade)
	float4 FadeParams;              // x = nearFadeEndUnits, y = maxDistUnits, z = farFadeSpanUnits, w = userDensity
	float4 WorldGridOriginAndInv;   // xy = world grid min XY (FO4 units), zw = 1 / world grid size XY
	float4 LiveLandOriginAndInv;    // xy = live 5x5 grid min XY, zw = 1 / (5 * 4096)
	float4 HiZParams;               // xy = half render dims, zw = HiZMax mip0 dims
	float4 RingSpacingAndWater;     // xyz = ring 0/1/2 spacing (FO4 units), w = defaultWaterHeight
	uint4 Counts;                   // x = speciesCount, y = maxVisibleInstances, z = ringGridDim (176), w = flags (bit0=HiZ, bit1=liveLand)
	uint4 WorldGridDims;            // xy = world biome grid W,H, zw = ring0/1/2 start/end metadata
};

StructuredBuffer<SgrsSpecies> SpeciesBuf : register(t0);
Texture2D<float> WorldHeightMap : register(t1);
Texture2D<uint4> WorldBiomeMap : register(t2);
Texture2D<float4> WorldTintSlopeMap : register(t3);
Texture2D<float> LiveLandHeightMap : register(t4);
Texture2D<float4> LiveLandTintNormalMap : register(t5);
Texture2D<float> HiZMax : register(t6);

SamplerState LinearClamp : register(s0);

RWStructuredBuffer<GrassVisibleInstance> VisibleInstances : register(u0);
RWByteAddressBuffer DrawArgs : register(u1);  // DrawInstancedIndirect: [0]=72, [1]=instanceCount, [2]=0, [3]=0

uint HashU32(uint a_x)
{
	a_x ^= a_x >> 16u;
	a_x *= 0x7FEB352Du;
	a_x ^= a_x >> 15u;
	a_x *= 0x846CA68Bu;
	a_x ^= a_x >> 16u;
	return a_x;
}

uint HashCell(int2 a_g, uint a_ring, uint a_salt)
{
	uint h = asuint(a_g.x) * 374761393u ^ asuint(a_g.y) * 668265263u ^ (a_ring * 2246822519u) ^ (a_salt * 3266489917u);
	return HashU32(h);
}

float HashToFloat01(uint a_h)
{
	return float(a_h & 0x00FFFFFFu) * (1.0 / 16777216.0);
}

float ValueNoise2D(float2 a_p)
{
	int2 i = int2(floor(a_p));
	float2 f = frac(a_p);
	float2 u = f * f * (3.0 - 2.0 * f);
	float a = HashToFloat01(HashCell(i, 7u, 11u));
	float b = HashToFloat01(HashCell(i + int2(1, 0), 7u, 11u));
	float c = HashToFloat01(HashCell(i + int2(0, 1), 7u, 11u));
	float d = HashToFloat01(HashCell(i + int2(1, 1), 7u, 11u));
	return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

// 2-octave organic world-space meadow patch mask (breaks up any uniform grid alignment).
float MeadowClumpNoise(float2 a_worldXY)
{
	float n0 = ValueNoise2D(a_worldXY * (1.0 / 520.0));  // ~7.4 m patches
	float n1 = ValueNoise2D(a_worldXY * (1.0 / 185.0));  // ~2.6 m clusters
	return n0 * 0.65 + n1 * 0.35;
}

bool SphereOutsideFrustum(float3 a_centerWorld, float a_radius)
{
	[unroll] for (uint i = 0u; i < 6u; ++i)
	{
		if (dot(FrustumPlanes[i].xyz, a_centerWorld) + FrustumPlanes[i].w < -a_radius)
			return true;
	}
	return false;
}

bool IsSphereOccludedByHiZ(float3 a_centerWorld, float a_radius)
{
	if ((Counts.w & 1u) == 0u || HiZParams.z <= 0.0 || HiZParams.w <= 0.0)
		return false;

	float3 relCenter = a_centerWorld - CameraPosAdjustAndNear.xyz;
	float safeR = a_radius * 1.15 + 16.0 + CameraPosAdjustAndNear.w * 2.0;
	if (dot(relCenter, relCenter) <= safeR * safeR)
		return false;

	float3 bmin = relCenter - a_radius;
	float3 bmax = relCenter + a_radius;
	float2 uvMin = float2(1.0, 1.0);
	float2 uvMax = float2(0.0, 0.0);
	float minClipZ = 1.0;

	[unroll] for (uint c = 0u; c < 8u; ++c)
	{
		float3 corner = float3(
			(c & 1u) ? bmax.x : bmin.x,
			(c & 2u) ? bmax.y : bmin.y,
			(c & 4u) ? bmax.z : bmin.z);
		float4 clip = mul(CullViewProj, float4(corner, 1.0));
		if (clip.w <= 1e-4)
			return false;
		float invW = rcp(clip.w);
		float2 ndc = clip.xy * invW;
		float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
		uvMin = min(uvMin, uv);
		uvMax = max(uvMax, uv);
		minClipZ = min(minClipZ, clip.z * invW);
	}

	if (uvMax.x < 0.0 || uvMax.y < 0.0 || uvMin.x > 1.0 || uvMin.y > 1.0 || minClipZ <= 0.0)
		return false;

	uvMin = saturate(uvMin);
	uvMax = saturate(uvMax);

	int2 maxHalfPx = max(int2(ceil(HiZParams.xy)) - 1, int2(0, 0));
	int2 pMinI = clamp(int2(floor(uvMin * HiZParams.xy)), int2(0, 0), maxHalfPx);
	int2 pMaxI = clamp(int2(floor(uvMax * HiZParams.xy)), int2(0, 0), maxHalfPx);
	int2 spanPx = max(pMaxI - pMinI + 1, int2(1, 1));
	uint mip = (uint)clamp(ceil(log2(float(max(spanPx.x, spanPx.y)))), 0.0, 7.0);

	int2 mipDim = max(int2(uint2(HiZParams.zw) >> mip), int2(1, 1));
	int2 tMin = clamp(pMinI >> mip, int2(0, 0), mipDim - 1);
	int2 tMax = clamp(pMaxI >> mip, int2(0, 0), mipDim - 1);

	if ((tMax.x - tMin.x) > 3 || (tMax.y - tMin.y) > 3)
		return false;

	float maxOccZ = 0.0;
	[loop] for (int ty = tMin.y; ty <= tMax.y; ++ty)
	{
		[loop] for (int tx = tMin.x; tx <= tMax.x; ++tx)
		{
			maxOccZ = max(maxOccZ, HiZMax.Load(int3(tx, ty, mip)));
		}
	}

	if (maxOccZ >= 0.999995)
		return false;

	return minClipZ > maxOccZ + 4e-4;
}

uint PackUnorm8x4(float4 a_v)
{
	uint4 q = uint4(round(saturate(a_v) * 255.0));
	return q.x | (q.y << 8u) | (q.z << 16u) | (q.w << 24u);
}

[numthreads(8, 8, 1)] void CS_GrassSpawnCull(uint3 a_dtid : SV_DispatchThreadID) {
	uint ringDim = Counts.z;
	uint ringIdx = a_dtid.z;
	if (a_dtid.x >= ringDim || a_dtid.y >= ringDim || ringIdx >= 3u)
		return;

	float spacing = (ringIdx == 0u) ? RingSpacingAndWater.x : ((ringIdx == 1u) ? RingSpacingAndWater.y : RingSpacingAndWater.z);
	float maxDist = FadeParams.y;
	float nearStart = EyeWorldAndFadeStart.w;

	// Concentric ring radial ownership (mutually exclusive world-snapped bands -> zero double-draw!).
	float ringMinR = (ringIdx == 0u) ? max(nearStart - 600.0, 1200.0) : ((ringIdx == 1u) ? min(6400.0, maxDist * 0.35) : min(11400.0, maxDist * 0.62));
	float ringMaxR = (ringIdx == 0u) ? min(6400.0, maxDist * 0.35) : ((ringIdx == 1u) ? min(11400.0, maxDist * 0.62) : maxDist);
	if (ringMinR >= ringMaxR)
		return;

	int halfDim = int(ringDim >> 1u);
	int2 camGrid = int2(floor(EyeWorldAndFadeStart.xy / spacing));
	int2 worldGrid = camGrid + int2(a_dtid.xy) - int2(halfDim, halfDim);

	uint h0 = HashCell(worldGrid, ringIdx, 1u);
	uint h1 = HashCell(worldGrid, ringIdx, 2u);
	uint h2 = HashCell(worldGrid, ringIdx, 3u);

	// Full-cell stochastic jitter + slight low-freq warp completely eliminates grid/row striping.
	float2 jitter = (float2(HashToFloat01(h0), HashToFloat01(h1)) - 0.5) * (spacing * 0.94);
	float2 worldXY = (float2(worldGrid) + 0.5) * spacing + jitter;

	float2 deltaXY = worldXY - EyeWorldAndFadeStart.xy;
	float dist2D = length(deltaXY);
	if (dist2D < ringMinR || dist2D >= ringMaxR)
		return;

	// Sample baked .sgrs world biome grid (roads, bridges, Boston streets & waterbeds have sp0 == 255 / dens0 == 0).
	float2 worldUV = (worldXY - WorldGridOriginAndInv.xy) * WorldGridOriginAndInv.zw;
	if (any(worldUV < 0.001) || any(worldUV > 0.999))
		return;

	int2 biomeCoord = clamp(int2(floor(worldUV * float2(WorldGridDims.xy))), int2(0, 0), int2(WorldGridDims.xy) - 1);
	uint4 biome = WorldBiomeMap.Load(int3(biomeCoord, 0));
	uint sp0 = biome.x;
	uint sp1 = biome.y;
	uint d0 = biome.z;
	uint d1 = biome.w;
	if (sp0 >= Counts.x || d0 == 0u)
		return;

	// Choose primary vs secondary species proportionally by baked LTEX/GRAS density.
	uint chosenSp = sp0;
	uint chosenDens = d0;
	if (sp1 < Counts.x && d1 > 0u) {
		float p1 = float(d1) / float(d0 + d1);
		if (HashToFloat01(h2) < p1) {
			chosenSp = sp1;
			chosenDens = d1;
		}
	}

	// Density probability test (modulated by user density slider and near-field overlap fade-in).
	float nearFadeIn = smoothstep(ringMinR, max(FadeParams.x, ringMinR + 500.0), dist2D);
	float farFadeOut = 1.0 - smoothstep(max(maxDist - FadeParams.z, ringMinR + 400.0), maxDist, dist2D);
	float effFade = nearFadeIn * farFadeOut;
	if (effFade <= 0.02)
		return;

	float clumpMask = MeadowClumpNoise(worldXY);
	float densProb = saturate(sqrt(float(chosenDens) / 255.0) * (0.78 + 0.72 * clumpMask) * FadeParams.w * (0.60 + 0.40 * effFade));
	if (HashToFloat01(HashU32(h0 ^ h2)) > densProb)
		return;

	// Dual-precision terrain height, normal & landscape vertex color:
	//   - Inside live 5x5 loaded cells: exact TESObjectLAND LoadedLandData heightmap (0.00 cm floating!)
	//   - Beyond 5x5 cells (.btr LOD terrain): baked .sgrs world LAND heightmap with slight root sink (-5 u).
	float landZ = -1.0e8;
	float3 landTintSrgb = float3(1.0, 1.0, 1.0);
	float normalZ = 1.0;
	float2 slopeTilt = float2(0.0, 0.0);

	float2 liveUV = (worldXY - LiveLandOriginAndInv.xy) * LiveLandOriginAndInv.zw;
	bool inLive = ((Counts.w & 2u) != 0u) && all(liveUV > 0.015) && all(liveUV < 0.985);
	if (inLive) {
		float liveH = LiveLandHeightMap.SampleLevel(LinearClamp, liveUV, 0);
		if (liveH > -1.0e7) {
			landZ = liveH - 1.5;
			float4 liveTN = LiveLandTintNormalMap.SampleLevel(LinearClamp, liveUV, 0);
			landTintSrgb = liveTN.rgb;
			normalZ = liveTN.a;
			// Central difference slope estimate for FitToSlope tilt.
			float stepUV = 1.0 / 164.0;
			float hx = LiveLandHeightMap.SampleLevel(LinearClamp, liveUV + float2(stepUV, 0.0), 0);
			float hy = LiveLandHeightMap.SampleLevel(LinearClamp, liveUV + float2(0.0, stepUV), 0);
			if (hx > -1.0e7 && hy > -1.0e7) {
				float cellStepU = (5.0 * 4096.0) * stepUV;
				slopeTilt = clamp(float2((hx - liveH) / cellStepU, (hy - liveH) / cellStepU), -0.65, 0.65);
			}
		}
	}

	if (landZ <= -1.0e7) {
		float worldH = WorldHeightMap.SampleLevel(LinearClamp, worldUV, 0);
		if (worldH <= -1.0e7)
			return;
		landZ = worldH - 5.5;
		float4 worldTS = WorldTintSlopeMap.SampleLevel(LinearClamp, worldUV, 0);
		landTintSrgb = worldTS.rgb;
		normalZ = worldTS.a;
	}

	SgrsSpecies sp = SpeciesBuf[chosenSp];
	if (sp.TriCount == 0u)
		return;
	if (normalZ < sp.SlopeAndWater.x || landZ < RingSpacingAndWater.w + sp.SlopeAndWater.z + 4.0)
		return;

	// Natural grounded meadow scale (full feathery coverage across rings without towering hedge walls).
	float ringScaleBoost = (ringIdx == 0u) ? 0.94 : ((ringIdx == 1u) ? 1.14 : 1.38);
	float randH = 1.0 + (HashToFloat01(HashU32(h1 + 19u)) * 2.0 - 1.0) * min(sp.SizeAndRange.z, 0.32);
	float clumpScale = 0.82 + 0.36 * clumpMask;
	float scale = clamp(randH * ringScaleBoost * clumpScale * (0.62 + 0.38 * effFade), 0.45, 1.70);
	float tuftRadius = max(sp.SizeAndRange.x, sp.SizeAndRange.y) * 0.65 * scale;
	float3 worldPos = float3(worldXY, landZ);
	float3 sphereCenter = worldPos + float3(0.0, 0.0, sp.SizeAndRange.y * 0.45 * scale);

	if (SphereOutsideFrustum(sphereCenter, tuftRadius))
		return;
	if (IsSphereOccludedByHiZ(sphereCenter, tuftRadius))
		return;

	uint outIdx = 0u;
	DrawArgs.InterlockedAdd(4u, 1u, outIdx);
	if (outIdx >= Counts.y) {
		DrawArgs.InterlockedMin(4u, Counts.y);
		return;
	}

	float colorJitter = 1.0 + (HashToFloat01(HashU32(h2 + 53u)) * 2.0 - 1.0) * sp.SizeAndRange.w;
	float3 finalTint = saturate(landTintSrgb * colorJitter);

	uint yaw16 = (h1 >> 8u) & 0xFFFFu;
	uint scale8 = uint(round(saturate(scale / 2.5) * 255.0));
	int sx8 = clamp(int(round(slopeTilt.x * 127.0)), -127, 127) & 0xFF;
	int sy8 = clamp(int(round(slopeTilt.y * 127.0)), -127, 127) & 0xFF;
	uint phase16 = (h2 >> 16u) & 0xFFFFu;

	GrassVisibleInstance inst;
	inst.WorldPos = worldPos;
	inst.SpeciesAndYaw = (chosenSp & 0xFFu) | (yaw16 << 8u) | (scale8 << 24u);
	inst.TintAndFade = PackUnorm8x4(float4(finalTint, effFade));
	inst.SlopeAndPhase = uint(sx8) | (uint(sy8) << 8u) | (phase16 << 16u);
	VisibleInstances[outIdx] = inst;
}
