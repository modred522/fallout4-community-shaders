// FO4 Physical Shutter-Angle Motion Blur (McGuire et al. 2012 / Jimenez COD:AW 2014)
// 3-pass tile NeighborMax depth-aware reconstruction in linear HDR space (PreTonemap, post-upscale).

Texture2D<float4> TexColor : register(t0);
Texture2D<float4> TexMotionVectors : register(t1);
Texture2D<float> TexCanonicalDepth : register(t2);
Texture2D<float> TexRawDepth : register(t3);
Texture2D<float4> TexMaterialClass : register(t4);
Texture2D<float2> TexTileVelocity : register(t5);

RWTexture2D<float4> RWColorOut : register(u0);
RWTexture2D<float2> RWVelocityOut : register(u1);

SamplerState LinearClampSampler : register(s0);

cbuffer MotionBlurCB : register(b1)
{
	// xy full active dims, zw inv full active dims.
	float4 Dims;
	// xy tile dims, z tileSizePx, w colorAllocWidth.
	float4 TileAndAllocDims;
	// x shutterScale, y maxRadiusPx, z sampleCount, w excludeFirstPerson (0/1).
	float4 Params;
	// x farZ, y nearZ, z farZ - nearZ, w farZ * nearZ (FO4 units, 70u = 1m).
	float4 DepthParams;
	// x splitDividerX, y splitActive, z colorActiveW/colorAllocW, w colorActiveH/colorAllocH.
	float4 Control;
	// x depthActiveW/depthAllocW, y depthActiveH/depthAllocH, z depthMaxU, w depthMaxV.
	float4 DepthUvClamp;
};

static const float kMetersPerUnit = 1.0 / 70.0;
static const float kSoftZExtentMeters = 0.25;
static const float kPipboyClass = 4.0;

float2 ActiveToDepthUV(float2 a_activeUV)
{
	return clamp(a_activeUV * DepthUvClamp.xy, float2(0.0, 0.0), DepthUvClamp.zw);
}

float DepthToMeters(float a_canonicalDepth)
{
	const float d = saturate(a_canonicalDepth);
	const float zUnits = DepthParams.w / max(DepthParams.x - d * DepthParams.z, 1e-4);
	return max(zUnits * kMetersPerUnit, 0.05);
}

float2 ClampPixelVelocity(float2 a_velPx)
{
	const float len = length(a_velPx);
	if (len <= 1e-4)
		return 0.0;
	return a_velPx * (min(len, Params.y) / len);
}

float2 SamplePixelVelocity(float2 a_activeUV)
{
	const float2 depthUV = ActiveToDepthUV(a_activeUV);
	if (Params.w > 0.5 && TexRawDepth.SampleLevel(LinearClampSampler, depthUV, 0) <= 0.01)
		return 0.0;
	const float2 uvVel = TexMotionVectors.SampleLevel(LinearClampSampler, depthUV, 0).xy;
	// 0.5 factor: 180 deg shutter integrates over half a frame period symmetrically (±0.5 * v).
	return ClampPixelVelocity(uvVel * Dims.xy * (Params.x * 0.5));
}

// Pass 1a: Horizontal tile velocity max (activeW -> tileW).
[numthreads(8, 8, 1)] void CS_TileMaxH(uint2 a_tid : SV_DispatchThreadID) {
	const uint tileW = uint(TileAndAllocDims.x);
	const uint activeH = uint(Dims.y);
	if (a_tid.x >= tileW || a_tid.y >= activeH)
		return;

	const uint tileSize = max(uint(TileAndAllocDims.z), 1u);
	const uint startX = a_tid.x * tileSize;
	const uint endX = min(startX + tileSize, uint(Dims.x));

	float2 bestVel = 0.0;
	float bestLenSq = 0.0;
	// Stride-2 horizontal scan keeps 4K tile reduction ultra-fast while capturing moving silhouettes.
	for (uint x = startX; x < endX; x += 2u) {
		const float2 activeUV = (float2(x, a_tid.y) + 0.5) * Dims.zw;
		const float2 v = SamplePixelVelocity(activeUV);
		const float l2 = dot(v, v);
		if (l2 > bestLenSq) {
			bestLenSq = l2;
			bestVel = v;
		}
	}
	RWVelocityOut[a_tid] = bestVel;
}

	// Pass 1b: Vertical tile velocity max (activeH -> tileH).
	[numthreads(8, 8, 1)] void CS_TileMaxV(uint2 a_tid : SV_DispatchThreadID)
{
	const uint2 tileDims = uint2(TileAndAllocDims.xy);
	if (any(a_tid >= tileDims))
		return;

	const uint tileSize = max(uint(TileAndAllocDims.z), 1u);
	const uint startY = a_tid.y * tileSize;
	const uint endY = min(startY + tileSize, uint(Dims.y));

	float2 bestVel = 0.0;
	float bestLenSq = 0.0;
	for (uint y = startY; y < endY; y += 2u) {
		const float2 v = TexTileVelocity.Load(int3(a_tid.x, y, 0));
		const float l2 = dot(v, v);
		if (l2 > bestLenSq) {
			bestLenSq = l2;
			bestVel = v;
		}
	}
	RWVelocityOut[a_tid] = bestVel;
}

// Pass 2: 3x3 NeighborMax tile dilation so fast moving edges blur cleanly into adjacent tiles.
[numthreads(8, 8, 1)] void CS_NeighborMax(uint2 a_tid : SV_DispatchThreadID) {
	const uint2 tileDims = uint2(TileAndAllocDims.xy);
	if (any(a_tid >= tileDims))
		return;

	const int2 maxTile = int2(tileDims) - 1;
	float2 bestVel = 0.0;
	float bestLenSq = 0.0;
	[unroll] for (int dy = -1; dy <= 1; ++dy)
	{
		[unroll] for (int dx = -1; dx <= 1; ++dx)
		{
			const int2 p = clamp(int2(a_tid) + int2(dx, dy), int2(0, 0), maxTile);
			const float2 v = TexTileVelocity.Load(int3(p, 0));
			const float l2 = dot(v, v);
			if (l2 > bestLenSq) {
				bestLenSq = l2;
				bestVel = v;
			}
		}
	}
	RWVelocityOut[a_tid] = bestVel;
}

// McGuire 2012 depth comparison & cylinder spread weighting (physical meters).
float SoftDepthCompare(float a_zA, float a_zB)
{
	return saturate(1.0 - (a_zA - a_zB) / kSoftZExtentMeters);
}

float ConeWeight(float a_distPx, float a_speedPx)
{
	return saturate(1.0 - a_distPx / max(a_speedPx, 1e-3));
}

float CylinderWeight(float a_distPx, float a_speedPx)
{
	return 1.0 - smoothstep(0.95 * a_speedPx, 1.05 * a_speedPx, a_distPx);
}

// Pass 3: Symmetric depth-aware motion blur reconstruction.
[numthreads(8, 8, 1)] void CS_MotionBlur(uint2 a_tid : SV_DispatchThreadID) {
	const uint2 fullDims = uint2(Dims.xy);
	if (any(a_tid >= fullDims))
		return;

	const float3 centerColor = TexColor.Load(int3(a_tid, 0)).rgb;
	const float2 activeUV = (float2(a_tid) + 0.5) * Dims.zw;

	// Live split-screen compare left side stays untouched.
	if (Control.y > 0.5 && Control.x > 0.0 && activeUV.x < Control.x) {
		RWColorOut[a_tid] = float4(centerColor, 1.0);
		return;
	}

	// Protect Pip-Boy screen pixels and optionally first-person weapon pixels.
	const float2 centerDepthUV = ActiveToDepthUV(activeUV);
	const float matClass = TexMaterialClass.SampleLevel(LinearClampSampler, centerDepthUV, 0).w;
	if (abs(matClass * 255.0 - kPipboyClass) < 0.25 ||
		(Params.w > 0.5 && TexRawDepth.SampleLevel(LinearClampSampler, centerDepthUV, 0) <= 0.01)) {
		RWColorOut[a_tid] = float4(centerColor, 1.0);
		return;
	}

	const uint tileSize = max(uint(TileAndAllocDims.z), 1u);
	const uint2 tileIdx = min(a_tid / tileSize, uint2(TileAndAllocDims.xy) - 1u);
	const float2 domVel = TexTileVelocity.Load(int3(tileIdx, 0));
	const float domSpeed = length(domVel);
	if (domSpeed < 0.75) {
		RWColorOut[a_tid] = float4(centerColor, 1.0);
		return;
	}

	const float2 centerVel = SamplePixelVelocity(activeUV);
	const float centerSpeed = length(centerVel);
	const float centerZ = DepthToMeters(TexCanonicalDepth.SampleLevel(LinearClampSampler, centerDepthUV, 0));

	// Interleaved gradient noise jitter eliminates sample banding along motion streaks.
	const float jitter = frac(52.9829189 * frac(dot(float2(a_tid), float2(0.06711056, 0.00583715)))) - 0.5;
	const uint halfSamples = max(uint(Params.z) / 2u, 4u);
	const float2 dir = domVel / domSpeed;

	// Anchor weight prevents fully static foreground from vanishing into moving background.
	const float centerWeight = 1.0 / max(centerSpeed, 0.5);
	float3 sumColor = centerColor * centerWeight;
	float sumWeight = centerWeight;

	const float2 allocMaxUV = Control.zw - Dims.zw * Control.zw * 0.5;

	for (uint i = 0u; i < halfSamples; ++i) {
		// Full-bin IGN jitter (Jimenez COD:AW 2014) eliminates stepped sample ghosting on high-contrast edges during whip-pans.
		const float t = clamp((float(i) + 0.5 + jitter) / float(halfSamples), 0.0, 1.0);
		const float distPx = t * domSpeed;
		const float2 stepPx = dir * distPx;

		[unroll] for (int sign = -1; sign <= 1; sign += 2)
		{
			const float2 sampleActivePx = clamp(float2(a_tid) + 0.5 + stepPx * float(sign), float2(0.5, 0.5), Dims.xy - 0.5);
			const float2 sampleActiveUV = sampleActivePx * Dims.zw;
			const float2 sampleDepthUV = ActiveToDepthUV(sampleActiveUV);
			if (Params.w > 0.5 && TexRawDepth.SampleLevel(LinearClampSampler, sampleDepthUV, 0) <= 0.01)
				continue;

			const float sampleZ = DepthToMeters(TexCanonicalDepth.SampleLevel(LinearClampSampler, sampleDepthUV, 0));
			const float sampleSpeed = length(SamplePixelVelocity(sampleActiveUV));

			const float f = SoftDepthCompare(centerZ, sampleZ);  // sample in front of center
			const float b = SoftDepthCompare(sampleZ, centerZ);  // sample behind center
			const float w = f * ConeWeight(distPx, sampleSpeed) +
			                b * ConeWeight(distPx, centerSpeed) +
			                CylinderWeight(distPx, sampleSpeed) * CylinderWeight(distPx, centerSpeed) * 2.0;

			if (w > 1e-4) {
				const float2 sampleAllocUV = clamp(sampleActiveUV * Control.zw, float2(0.0, 0.0), allocMaxUV);
				sumColor += TexColor.SampleLevel(LinearClampSampler, sampleAllocUV, 0).rgb * w;
				sumWeight += w;
			}
		}
	}

	RWColorOut[a_tid] = float4(max(sumColor / max(sumWeight, 1e-4), 0.0), 1.0);
}
