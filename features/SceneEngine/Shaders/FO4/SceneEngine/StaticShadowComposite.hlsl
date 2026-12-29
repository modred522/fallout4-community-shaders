// SPDX-License-Identifier: GPL-3.0-only
// Phase G2s: Fullscreen depth-only composite of world-stable static sun shadow caches (Cascades 1 & 2)
// into FO4's live directional shadow map slices (which already hold real-time dynamic actors/foliage).
// Bound with DepthEnable=TRUE, DepthWriteMask=ALL, DepthFunc=LESS, ColorWriteMask=0 so closer live
// dynamic occluders and closer cached static occluders merge exactly with zero dynamic ghosting.

cbuffer StaticShadowCompositeCB : register(b0)
{
	float4 UvRow0;             // xy = d(cacheUV)/d(liveU)
	float4 UvRow1;             // xy = d(cacheUV)/d(liveV)
	float4 UvOffsetAndZ;       // xy = cacheUV origin offset, z = 1/T_33, w = -T_43/T_33
	float4 TargetAndCacheDim;  // xy = 1/liveTargetDim, zw = cacheTexDim
	uint4 SliceAndFlags;       // x = cache array slice index
};

Texture2DArray<float> StaticShadowCache : register(t0);

float4 VS_FullscreenShadow(uint a_vid : SV_VertexID) : SV_Position
{
	float2 uv = float2((a_vid << 1u) & 2u, a_vid & 2u);
	return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

void PS_CompositeStaticShadow(float4 a_pos : SV_Position, out float a_outDepth : SV_Depth)
{
	float2 liveUV = a_pos.xy * TargetAndCacheDim.xy;
	float2 cacheUV = liveUV.x * UvRow0.xy + liveUV.y * UvRow1.xy + UvOffsetAndZ.xy;
	if (any(cacheUV < 0.0) || any(cacheUV >= 1.0))
		discard;

	int2 cacheMax = max(int2(TargetAndCacheDim.zw) - 1, int2(0, 0));
	int2 texel = clamp(int2(floor(cacheUV * TargetAndCacheDim.zw)), int2(0, 0), cacheMax);
	float cachedZ = StaticShadowCache.Load(int4(texel, (int)SliceAndFlags.x, 0));

	// Empty sky texel in static cache: discard so live dynamic depth / clear 1.0 stays untouched.
	if (cachedZ >= 0.99999)
		discard;

	a_outDepth = saturate(cachedZ * UvOffsetAndZ.z + UvOffsetAndZ.w);
}
