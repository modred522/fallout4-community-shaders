// SPDX-License-Identifier: GPL-3.0-only
// Dominant-axis conservative projection GS for 3D voxelization (Hasselgren et al., GPU Gems 2 Ch. 42).

cbuffer VoxelParams : register(b1)
{
	float4 RegionMinAndVoxelSize;  // xyz = boxMinWorld, w = voxelSizeUnits
	float4 RegionMaxAndInvSize;    // xyz = boxMaxWorld, w = 1 / voxelSizeUnits
	int4 RegionMinVoxel;           // xyz = inclusive min world voxel, w = cascadeIndex
	int4 RegionMaxVoxel;           // xyz = exclusive max world voxel, w = flags (bit 0 = write foliage)
	uint4 ViewportDims;            // xyz = region voxel extent, w = maxDim (<= 128)
};

struct VS_OUTPUT
{
	float3 WorldPos: TEXCOORD0;
	nointerpolation uint Valid: TEXCOORD1;
#ifdef ALPHA_TEST
	float2 TexCoord: TEXCOORD2;
	float VertexAlpha: TEXCOORD3;
	nointerpolation float AlphaRef: TEXCOORD4;
	nointerpolation uint Flags: TEXCOORD5;
#endif
};

struct GS_OUTPUT
{
	float4 Position: SV_Position;
	float3 WorldPos: TEXCOORD0;
	nointerpolation float3 TriMinWorld: TEXCOORD1;
	nointerpolation float3 TriMaxWorld: TEXCOORD2;
#ifdef ALPHA_TEST
	float2 TexCoord: TEXCOORD3;
	float VertexAlpha: TEXCOORD4;
	nointerpolation float AlphaRef: TEXCOORD5;
	nointerpolation uint Flags: TEXCOORD6;
#endif
};

float2 ProjectAxis(float3 voxLocal, uint axis)
{
	if (axis == 0u)
		return voxLocal.yz;
	if (axis == 1u)
		return voxLocal.xz;
	return voxLocal.xy;
}

[maxvertexcount(3)] void main(triangle VS_OUTPUT input[3], inout TriangleStream<GS_OUTPUT> stream) {
	if (input[0].Valid == 0u || input[1].Valid == 0u || input[2].Valid == 0u)
		return;

	float3 p0 = input[0].WorldPos;
	float3 p1 = input[1].WorldPos;
	float3 p2 = input[2].WorldPos;

	float3 triMin = min(p0, min(p1, p2));
	float3 triMax = max(p0, max(p1, p2));
	float3 regMin = RegionMinAndVoxelSize.xyz;
	float3 regMax = RegionMaxAndInvSize.xyz;
	if (any(triMax < regMin) || any(triMin > regMax))
		return;

	float invSize = RegionMaxAndInvSize.w;
	float3 v0 = (p0 - regMin) * invSize;
	float3 v1 = (p1 - regMin) * invSize;
	float3 v2 = (p2 - regMin) * invSize;

	float3 faceN = abs(cross(v1 - v0, v2 - v0));
	uint axis = 2u;
	if (faceN.x >= faceN.y && faceN.x >= faceN.z)
		axis = 0u;
	else if (faceN.y >= faceN.z)
		axis = 1u;

	float invMaxDim = 1.0 / max((float)ViewportDims.w, 1.0);
	float2 s[3];
	s[0] = ProjectAxis(v0, axis) * invMaxDim * 2.0 - 1.0;
	s[1] = ProjectAxis(v1, axis) * invMaxDim * 2.0 - 1.0;
	s[2] = ProjectAxis(v2, axis) * invMaxDim * 2.0 - 1.0;

	// Edge-normal conservative 2D dilation (+0.707 pixel = pixel half-diagonal in NDC [-1, 1],
	// Hasselgren et al. GPU Gems 2 Ch. 42) so thin poles, mullions, and grazing triangles never drop voxels.
	// WorldPos stays un-dilated and is clamped to [triMin, triMax] in PS to prevent AABB overshoot.
	float area2 = (s[1].x - s[0].x) * (s[2].y - s[0].y) - (s[1].y - s[0].y) * (s[2].x - s[0].x);
	float wSign = (area2 >= 0.0) ? 1.0 : -1.0;
	float2 edgeN[3];
	[unroll] for (uint e = 0u; e < 3u; ++e)
	{
		float2 dir = s[(e + 1u) % 3u] - s[e];
		float len = length(dir);
		edgeN[e] = (len > 1e-6) ? (wSign * float2(dir.y, -dir.x) / len) : float2(0.0, 0.0);
	}
	float radius = 1.41421356 * invMaxDim;  // sqrt(2)/2 texel in NDC [-1, 1]
	[unroll] for (uint i = 0u; i < 3u; ++i)
	{
		float2 nPrev = edgeN[(i + 2u) % 3u];
		float2 nCurr = edgeN[i];
		float2 bisector = nPrev + nCurr;
		float denom = max(1.0 + dot(nPrev, nCurr), 0.25);
		float2 offset = (dot(bisector, bisector) > 1e-6) ? (bisector / denom) * radius : (nCurr * radius);
		float offLen = length(offset);
		if (offLen > 2.5 * radius)
			offset *= (2.5 * radius) / offLen;
		float2 ndc = s[i] + offset;

		GS_OUTPUT o = (GS_OUTPUT)0;
		o.Position = float4(ndc.x, -ndc.y, 0.5, 1.0);
		o.WorldPos = input[i].WorldPos;
		o.TriMinWorld = triMin;
		o.TriMaxWorld = triMax;
#ifdef ALPHA_TEST
		o.TexCoord = input[i].TexCoord;
		o.VertexAlpha = input[i].VertexAlpha;
		o.AlphaRef = input[i].AlphaRef;
		o.Flags = input[i].Flags;
#endif
		stream.Append(o);
	}
	stream.RestartStrip();
}
