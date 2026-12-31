// Pass 4 (PreDeferredComposite): Roughness-Adaptive A-Trous Bilateral Spatial Denoiser.
// Replaces vanilla's blind separable Gaussian ISBlur (root cause R5):
// - Preserves 100% razor-sharp reflections on mirror/puddle surfaces (roughness < 0.06).
// - Applies depth/normal/roughness-aware A-Trous filtering on glossy/rough surfaces with zero cross-edge bleed.
// - Filters in Karis 2014 compressed HDR space so bright specular hits never create white halos.

#include "FO4/ScreenSpaceReflections/SSRCommon.hlsli"

Texture2D<float4> InColor : register(t0);
Texture2D<float2> InHitData : register(t1);
Texture2D<float4> GBufferNormal : register(t2);
Texture2D<float> HiZDepth : register(t3);

RWTexture2D<float4> OutColor : register(u0);

// Phase P5-D (C-8): Split into two dedicated entry points so SpatialDenoise2 (stepSize > 1, `main`)
// pays ZERO TGSM / ZERO barrier / ZERO branch overhead while SpatialDenoise1 (`CS_Step1LDS`) gets
// full 10x10 cooperative TGSM caching (5.7x fewer global loads & ToneCompress/DecodeNormalView ops).
groupshared uint gsNeedFilter;
groupshared float4 gsColorCompA[100];  // rgb = ToneCompress(straight) * alpha, a = alpha
groupshared float gsDepthM[100];       // < 0.0 for sky
groupshared float4 gsNormRough[100];   // xyz = normalVS, w = roughness

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	uint2 traceDim = uint2(TraceDim.xy);
	if (any(dtid >= traceDim))
		return;

	float4 centerRaw = InColor.Load(int3(dtid, 0));
	float roughness = InHitData.Load(int3(dtid, 0)).y;

	// Mirror-smooth surfaces (mirrors, chrome, standing puddles) bypass blur completely for crisp detail.
	float filterStrength = smoothstep(0.06, 0.22, roughness);
	if (filterStrength <= 1e-3) {
		OutColor[dtid] = centerRaw;
		return;
	}

	uint2 fullPx = SSR::TraceToFullPixel(dtid);
	float centerZ = HiZDepth.Load(int3(fullPx, 0));
	if (centerZ >= SSR::kSkyDepth) {
		OutColor[dtid] = 0.0;
		return;
	}

	float centerDepthM = SSR::LinearDepthMeters(centerZ);
	float3 centerNormal = SSR::DecodeNormalView(GBufferNormal.Load(int3(fullPx, 0)).xy);
	float invDepthTol = rcp(max(0.04 * centerDepthM, 0.06));
	int stepSize = max((int)Control.w, 1);
	int2 maxTrace = int2(traceDim) - 1;

	static const float kKernel1D[3] = { 0.25, 0.50, 0.25 };

	float3 sumColor = 0.0;
	float sumAlpha = 0.0;
	float sumWeight = 0.0;

	[unroll] for (int dy = -1; dy <= 1; ++dy)
	{
		[unroll] for (int dx = -1; dx <= 1; ++dx)
		{
			int2 tapPx = clamp(int2(dtid) + int2(dx, dy) * stepSize, int2(0, 0), maxTrace);
			uint2 tapFullPx = SSR::TraceToFullPixel(uint2(tapPx));

			float tapZ = HiZDepth.Load(int3(tapFullPx, 0));
			if (tapZ >= SSR::kSkyDepth)
				continue;

			float tapDepthM = SSR::LinearDepthMeters(tapZ);
			float3 tapNormal = SSR::DecodeNormalView(GBufferNormal.Load(int3(tapFullPx, 0)).xy);
			float tapRoughness = InHitData.Load(int3(tapPx, 0)).y;

			float wKernel = kKernel1D[dx + 1] * kKernel1D[dy + 1];
			float wDepth = exp(-abs(tapDepthM - centerDepthM) * invDepthTol);
			float wNormal = pow(saturate(dot(centerNormal, tapNormal)), 32.0);
			float wRough = exp(-abs(tapRoughness - roughness) * (1.0 / 0.12));
			float w = (dx == 0 && dy == 0) ? wKernel : (wKernel * wDepth * wNormal * wRough);

			float4 tapRaw = InColor.Load(int3(tapPx, 0));
			float tapA = saturate(tapRaw.a);
			float3 tapStraight = (tapA > 1e-4) ? (tapRaw.rgb / tapA) : 0.0;
			float3 tapComp = SSR::ToneCompress(tapStraight);

			sumColor += tapComp * (tapA * w);
			sumAlpha += tapA * w;
			sumWeight += w;
		}
	}

	float avgA = (sumWeight > 1e-5) ? (sumAlpha / sumWeight) : centerRaw.a;
	float3 avgComp = (sumAlpha > 1e-5) ? (sumColor / sumAlpha) : 0.0;
	float3 filteredHDR = SSR::SanitizeHDR(SSR::ToneDecompress(avgComp));
	float4 filteredPremult = float4(filteredHDR * avgA, avgA);

	OutColor[dtid] = lerp(centerRaw, filteredPremult, filterStrength);
}

	[numthreads(8, 8, 1)] void CS_Step1LDS(uint2 dtid : SV_DispatchThreadID, uint2 gtid : SV_GroupThreadID, uint2 gid : SV_GroupID, uint gidx : SV_GroupIndex)
{
	uint2 traceDim = uint2(TraceDim.xy);
	bool inBounds = all(dtid < traceDim);

	float4 centerRaw = float4(0.0, 0.0, 0.0, 0.0);
	float roughness = 0.0;
	float filterStrength = 0.0;
	float centerZ = SSR::kSkyDepth;

	if (inBounds) {
		centerRaw = InColor.Load(int3(dtid, 0));
		roughness = InHitData.Load(int3(dtid, 0)).y;
		filterStrength = smoothstep(0.06, 0.22, roughness);
		if (filterStrength > 1e-3) {
			uint2 fullPx = SSR::TraceToFullPixel(dtid);
			centerZ = HiZDepth.Load(int3(fullPx, 0));
		}
	}

	bool activePixel = inBounds && (filterStrength > 1e-3) && (centerZ < SSR::kSkyDepth);

	if (gidx == 0u) {
		gsNeedFilter = 0u;
	}
	GroupMemoryBarrierWithGroupSync();
	if (activePixel) {
		InterlockedOr(gsNeedFilter, 1u);
	}
	GroupMemoryBarrierWithGroupSync();

	if (gsNeedFilter == 0u) {
		if (inBounds) {
			OutColor[dtid] = (filterStrength <= 1e-3) ? centerRaw : float4(0.0, 0.0, 0.0, 0.0);
		}
		return;
	}

	int2 maxTrace = max(int2(traceDim) - 1, int2(0, 0));
	int2 tileBase = int2(gid * 8u) - int2(1, 1);
	for (uint idx = gidx; idx < 100u; idx += 64u) {
		int2 lxy = int2(idx % 10u, idx / 10u);
		int2 tapPx = clamp(tileBase + lxy, int2(0, 0), maxTrace);
		uint2 tapFullPx = SSR::TraceToFullPixel(uint2(tapPx));
		float tapZ = HiZDepth.Load(int3(tapFullPx, 0));
		if (tapZ >= SSR::kSkyDepth) {
			gsDepthM[idx] = -1.0;
			gsNormRough[idx] = float4(0.0, 0.0, -1.0, 0.0);
			gsColorCompA[idx] = float4(0.0, 0.0, 0.0, 0.0);
		} else {
			gsDepthM[idx] = SSR::LinearDepthMeters(tapZ);
			float3 tapN = SSR::DecodeNormalView(GBufferNormal.Load(int3(tapFullPx, 0)).xy);
			float tapR = InHitData.Load(int3(tapPx, 0)).y;
			gsNormRough[idx] = float4(tapN, tapR);
			float4 tapRaw = InColor.Load(int3(tapPx, 0));
			float tapA = saturate(tapRaw.a);
			float3 tapStraight = (tapA > 1e-4) ? (tapRaw.rgb / tapA) : 0.0;
			float3 tapComp = SSR::ToneCompress(tapStraight);
			gsColorCompA[idx] = float4(tapComp * tapA, tapA);
		}
	}
	GroupMemoryBarrierWithGroupSync();

	if (!inBounds)
		return;

	if (filterStrength <= 1e-3) {
		OutColor[dtid] = centerRaw;
		return;
	}
	if (centerZ >= SSR::kSkyDepth) {
		OutColor[dtid] = 0.0;
		return;
	}

	uint centerLds = (gtid.y + 1u) * 10u + (gtid.x + 1u);
	float centerDepthM = gsDepthM[centerLds];
	float3 centerNormal = gsNormRough[centerLds].xyz;
	float invDepthTol = rcp(max(0.04 * centerDepthM, 0.06));

	static const float kKernel1D[3] = { 0.25, 0.50, 0.25 };

	float3 sumColor = 0.0;
	float sumAlpha = 0.0;
	float sumWeight = 0.0;

	[unroll] for (int dy = -1; dy <= 1; ++dy)
	{
		uint rowBase = uint(int(gtid.y) + 1 + dy) * 10u;
		[unroll] for (int dx = -1; dx <= 1; ++dx)
		{
			uint lidx = rowBase + uint(int(gtid.x) + 1 + dx);
			float tapDepthM = gsDepthM[lidx];
			if (tapDepthM < 0.0)
				continue;
			float wKernel = kKernel1D[dx + 1] * kKernel1D[dy + 1];
			float4 nr = gsNormRough[lidx];
			float wDepth = exp(-abs(tapDepthM - centerDepthM) * invDepthTol);
			float wNormal = pow(saturate(dot(centerNormal, nr.xyz)), 32.0);
			float wRough = exp(-abs(nr.w - roughness) * (1.0 / 0.12));
			float w = (dx == 0 && dy == 0) ? wKernel : (wKernel * wDepth * wNormal * wRough);

			float4 compA = gsColorCompA[lidx];
			sumColor += compA.rgb * w;
			sumAlpha += compA.a * w;
			sumWeight += w;
		}
	}

	float avgA = (sumWeight > 1e-5) ? (sumAlpha / sumWeight) : centerRaw.a;
	float3 avgComp = (sumAlpha > 1e-5) ? (sumColor / sumAlpha) : 0.0;
	float3 filteredHDR = SSR::SanitizeHDR(SSR::ToneDecompress(avgComp));
	float4 filteredPremult = float4(filteredHDR * avgA, avgA);

	OutColor[dtid] = lerp(centerRaw, filteredPremult, filterStrength);
}
