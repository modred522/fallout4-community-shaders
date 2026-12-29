// SPDX-License-Identifier: GPL-3.0-only
// @dxc-skip
// Phase D2 D3D11 SM5.0 full-resolution debug overlay visualizer for RayTracing.
// Displays live 1:1 visual diagnostics for:
//   1 = rt-sun-shadow    (t48 PhysicalShadowMask: vis grayscale + cyan penumbra tint)
//   2 = rt-local-shadow  (t62/t63: active light-ID count + combined local shadow visibility)
//   3 = rt-gi            (t123 GINearField: denoised multi-bounce RTGI irradiance, Reinhard tonemapped)
//   4 = rt-reflections   (t46 SSRDeferredTexture: denoised RT reflections HDR + magenta confidence border)
//   5 = rt-radiance-cache (raw RTGI / cache hit heatmap)

cbuffer RtDebugBlitCB : register(b0)
{
	uint4 DstAndSrcDims;  // xy = dstW/H, zw = activeSrcW/H
	uint4 ModeAndFlags;   // x = mode (1..5), y = unused, z = unused, w = unused
};

Texture2D<float4> SrcFloatTex : register(t0);
Texture2D<uint4> SrcUintTex : register(t1);
RWTexture2D<float4> DstTex : register(u0);

float3 ReinhardMap(float3 hdr)
{
	float3 c = max(hdr, 0.0);
	return c / (1.0 + c);
}

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID) {
	if (a_dtid.x >= DstAndSrcDims.x || a_dtid.y >= DstAndSrcDims.y)
		return;

	float2 uv = (float2(a_dtid.xy) + 0.5) / max(float2(DstAndSrcDims.xy), float2(1.0, 1.0));
	int2 srcMax = max(int2(DstAndSrcDims.zw) - 1, int2(0, 0));
	int2 srcPx = clamp(int2(uv * float2(DstAndSrcDims.zw)), int2(0, 0), srcMax);

	uint mode = ModeAndFlags.x;
	float3 outCol = float3(0.0, 0.0, 0.0);

	if (mode == 1u) {
		// Sun shadow mask: vis in grayscale, soft penumbra tinted cyan-blue for visual audit
		float2 mask = SrcFloatTex.Load(int3(srcPx, 0)).xy;
		float3 base = mask.xxx;
		outCol = lerp(base, float3(0.15, 0.85, 1.0), saturate(mask.y * 0.75) * (1.0 - abs(mask.x * 2.0 - 1.0)));
	} else if (mode == 2u) {
		// Local shadows: R=min vis across active slots, G=mean vis, B=slot occupancy (0..4 -> 0..1)
		uint4 tags = SrcUintTex.Load(int3(srcPx, 0));
		float4 vis = SrcFloatTex.Load(int3(srcPx, 0));
		float count = 0.0;
		float sumV = 0.0;
		float minV = 1.0;
		if (tags.x != 0u) {
			count += 1.0;
			sumV += vis.x;
			minV = min(minV, vis.x);
		}
		if (tags.y != 0u) {
			count += 1.0;
			sumV += vis.y;
			minV = min(minV, vis.y);
		}
		if (tags.z != 0u) {
			count += 1.0;
			sumV += vis.z;
			minV = min(minV, vis.z);
		}
		if (tags.w != 0u) {
			count += 1.0;
			sumV += vis.w;
			minV = min(minV, vis.w);
		}
		if (count > 0.5) {
			float meanV = sumV / count;
			outCol = float3(minV, meanV, count * 0.25);
		} else {
			outCol = float3(0.12, 0.12, 0.14);
		}
	} else if (mode == 3u || mode == 5u) {
		// Denoised RTGI irradiance (mode 3) or Raw RTGI + Radiance Cache feed (mode 5)
		float3 irr = SrcFloatTex.Load(int3(srcPx, 0)).rgb;
		outCol = pow(saturate(ReinhardMap(irr * 1.35)), 1.0 / 2.2);
	} else if (mode == 4u) {
		// Denoised RT Reflections (premultiplied HDR + alpha confidence)
		float4 refl = SrcFloatTex.Load(int3(srcPx, 0));
		float3 straight = (refl.a > 1e-4) ? (refl.rgb / refl.a) : float3(0.0, 0.0, 0.0);
		float3 mapped = pow(saturate(ReinhardMap(straight)), 1.0 / 2.2);
		outCol = lerp(float3(0.05, 0.06, 0.10), mapped, saturate(refl.a));
	}

	DstTex[a_dtid.xy] = float4(outCol, 1.0);
}

	// =========================================================================
	// Entry 2: Half-res HDR PrevSceneColor downsample (RT::kMain -> shared D3D12)
	// Enables crisp textured on-screen reflection hits in RtReflectionsCS with
	// zero extra cross-API sync fences (piggybacks on next frame's JoinD3D11).
	// =========================================================================
	[numthreads(8, 8, 1)] void CS_DownsamplePrevSceneColor(uint3 a_dtid : SV_DispatchThreadID)
{
	// DstAndSrcDims: xy = dstHalfActiveW/H, zw = srcRenderW/H
	if (a_dtid.x >= DstAndSrcDims.x || a_dtid.y >= DstAndSrcDims.y)
		return;

	int2 srcMax = max(int2(DstAndSrcDims.zw) - 1, int2(0, 0));
	int2 base = int2(a_dtid.xy * 2u);
	float3 s0 = SrcFloatTex.Load(int3(min(base + int2(0, 0), srcMax), 0)).rgb;
	float3 s1 = SrcFloatTex.Load(int3(min(base + int2(1, 0), srcMax), 0)).rgb;
	float3 s2 = SrcFloatTex.Load(int3(min(base + int2(0, 1), srcMax), 0)).rgb;
	float3 s3 = SrcFloatTex.Load(int3(min(base + int2(1, 1), srcMax), 0)).rgb;

	// Karis-weighted 2x2 average prevents bright emissive sub-pixels from flickering in reflections!
	s0 = (any(isnan(s0)) || any(isinf(s0))) ? 0.0 : clamp(s0, 0.0, 16.0);
	s1 = (any(isnan(s1)) || any(isinf(s1))) ? 0.0 : clamp(s1, 0.0, 16.0);
	s2 = (any(isnan(s2)) || any(isinf(s2))) ? 0.0 : clamp(s2, 0.0, 16.0);
	s3 = (any(isnan(s3)) || any(isinf(s3))) ? 0.0 : clamp(s3, 0.0, 16.0);

	float w0 = 1.0 / (1.0 + dot(s0, float3(0.2126, 0.7152, 0.0722)));
	float w1 = 1.0 / (1.0 + dot(s1, float3(0.2126, 0.7152, 0.0722)));
	float w2 = 1.0 / (1.0 + dot(s2, float3(0.2126, 0.7152, 0.0722)));
	float w3 = 1.0 / (1.0 + dot(s3, float3(0.2126, 0.7152, 0.0722)));
	float3 avg = (s0 * w0 + s1 * w1 + s2 * w2 + s3 * w3) / max(w0 + w1 + w2 + w3, 1e-4);

	DstTex[a_dtid.xy] = float4(avg, 1.0);
}
