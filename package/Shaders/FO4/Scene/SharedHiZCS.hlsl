// SPDX-License-Identifier: GPL-3.0-only
// Full-engine shared dual-semantic Standard-Z Hi-Z Pyramid (0 = near, 1 = far):
//   - MinDepth (Mip 0..6): closest surface depth for SSR raymarching (1:1 drop-in replacement for SSR HiZBuildCS).
//   - MaxDepth (Mip 0..7, starting at half-res 2x2px): conservative farthest occluder depth for
//     two-phase GPU Cluster occlusion culling and LightLimitFix wall-occluded light culling.

cbuffer SharedHiZParams : register(b0)
{
	uint2 RenderDim;
	uint2 AllocDim;
	uint2 PassDim;
	uint Flags;  // bit 0: input is raw FO4 segmented depth ([0.01..1.0] world, <= 0.01 first-person)
	uint Pad0;
};

Texture2D<float> SrcDepth : register(t0);

RWTexture2D<float> OutUAV0 : register(u0);
RWTexture2D<float> OutUAV1 : register(u1);
RWTexture2D<float> OutUAV2 : register(u2);
RWTexture2D<float> OutUAV3 : register(u3);
RWTexture2D<float> OutUAV4 : register(u4);
RWTexture2D<float> OutUAV5 : register(u5);
RWTexture2D<float> OutUAV6 : register(u6);
RWTexture2D<float> OutUAV7 : register(u7);

groupshared float gsMin[8][8];
groupshared float gsMax[8][8];

float LoadCanonicalWorldDepth(uint2 pixel)
{
	if (any(pixel >= RenderDim))
		return 1.0;
	float d = SrcDepth.Load(int3(pixel, 0));
	if (isnan(d) || isinf(d))
		return 1.0;
	d = saturate(d);
	if (Flags & 1u) {
		// Raw FO4 depth: <= 0.01 is first-person weapon/arms (never treat as a far world occluder -> 1.0 for MaxDepth);
		// > 0.01 is world depth stored via viewport [0.01..1.0]. Invert to canonical [0..1] world clip Z.
		if (d <= 0.01)
			return 1.0;
		d = saturate(mad(d, 1.0 / 0.99, -0.01 / 0.99));
	}
	return d;
}

// Single read of CanonicalDepth -> MinDepth mip 0..3 + MinMip3Staging (u4) + MaxDepth mip 0..2 (u5..u7).
[numthreads(8, 8, 1)] void CS_SharedHiZDual03(uint2 dtid : SV_DispatchThreadID, uint2 gtid : SV_GroupThreadID, uint2 gid : SV_GroupID) {
	float d0 = LoadCanonicalWorldDepth(dtid);
	if (all(dtid < AllocDim))
		OutUAV0[dtid] = d0;

	gsMin[gtid.y][gtid.x] = d0;
	gsMax[gtid.y][gtid.x] = d0;
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 1u) == 0u)) {
		float mn1 = min(min(d0, gsMin[gtid.y][gtid.x + 1u]), min(gsMin[gtid.y + 1u][gtid.x], gsMin[gtid.y + 1u][gtid.x + 1u]));
		float mx1 = max(max(d0, gsMax[gtid.y][gtid.x + 1u]), max(gsMax[gtid.y + 1u][gtid.x], gsMax[gtid.y + 1u][gtid.x + 1u]));
		uint2 p1 = dtid >> 1u;
		if (all(p1 < (AllocDim >> 1u)))
			OutUAV1[p1] = mn1;
		if (all(p1 < PassDim))
			OutUAV5[p1] = mx1;
		gsMin[gtid.y][gtid.x] = mn1;
		gsMax[gtid.y][gtid.x] = mx1;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 3u) == 0u)) {
		float mn2 = min(min(gsMin[gtid.y][gtid.x], gsMin[gtid.y][gtid.x + 2u]), min(gsMin[gtid.y + 2u][gtid.x], gsMin[gtid.y + 2u][gtid.x + 2u]));
		float mx2 = max(max(gsMax[gtid.y][gtid.x], gsMax[gtid.y][gtid.x + 2u]), max(gsMax[gtid.y + 2u][gtid.x], gsMax[gtid.y + 2u][gtid.x + 2u]));
		uint2 p2 = dtid >> 2u;
		if (all(p2 < (AllocDim >> 2u)))
			OutUAV2[p2] = mn2;
		if (all(p2 < (PassDim >> 1u)))
			OutUAV6[p2] = mx2;
		gsMin[gtid.y][gtid.x] = mn2;
		gsMax[gtid.y][gtid.x] = mx2;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all(gtid == 0u)) {
		float mn3 = min(min(gsMin[0][0], gsMin[0][4]), min(gsMin[4][0], gsMin[4][4]));
		float mx3 = max(max(gsMax[0][0], gsMax[0][4]), max(gsMax[4][0], gsMax[4][4]));
		if (all(gid < (AllocDim >> 3u))) {
			OutUAV3[gid] = mn3;
			OutUAV4[gid] = mn3;
		}
		if (all(gid < (PassDim >> 2u)))
			OutUAV7[gid] = mx3;
	}
}

	// Mid-frame Z-Prepass MaxDepth mip 0..2 + MaxMip2Staging (u3) from raw segmented scene depth.
	[numthreads(8, 8, 1)] void CS_SharedHiZMaxOnly02(uint2 dtid : SV_DispatchThreadID, uint2 gtid : SV_GroupThreadID, uint2 gid : SV_GroupID)
{
	float d0 = LoadCanonicalWorldDepth(dtid);
	gsMax[gtid.y][gtid.x] = d0;
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 1u) == 0u)) {
		float mx1 = max(max(d0, gsMax[gtid.y][gtid.x + 1u]), max(gsMax[gtid.y + 1u][gtid.x], gsMax[gtid.y + 1u][gtid.x + 1u]));
		uint2 p1 = dtid >> 1u;
		if (all(p1 < PassDim))
			OutUAV0[p1] = mx1;
		gsMax[gtid.y][gtid.x] = mx1;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 3u) == 0u)) {
		float mx2 = max(max(gsMax[gtid.y][gtid.x], gsMax[gtid.y][gtid.x + 2u]), max(gsMax[gtid.y + 2u][gtid.x], gsMax[gtid.y + 2u][gtid.x + 2u]));
		uint2 p2 = dtid >> 2u;
		if (all(p2 < (PassDim >> 1u)))
			OutUAV1[p2] = mx2;
		gsMax[gtid.y][gtid.x] = mx2;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all(gtid == 0u)) {
		float mx3 = max(max(gsMax[0][0], gsMax[0][4]), max(gsMax[4][0], gsMax[4][4]));
		if (all(gid < (PassDim >> 2u))) {
			OutUAV2[gid] = mx3;
			OutUAV3[gid] = mx3;
		}
	}
}

// MinDepth mip 4..6 (from MinMip3Staging).
[numthreads(8, 8, 1)] void CS_SharedHiZMin46(uint2 dtid : SV_DispatchThreadID, uint2 gtid : SV_GroupThreadID, uint2 gid : SV_GroupID) {
	float d3 = all(dtid < PassDim) ? SrcDepth.Load(int3(dtid, 0)) : 1.0;
	gsMin[gtid.y][gtid.x] = d3;
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 1u) == 0u)) {
		float d4 = min(min(d3, gsMin[gtid.y][gtid.x + 1u]), min(gsMin[gtid.y + 1u][gtid.x], gsMin[gtid.y + 1u][gtid.x + 1u]));
		if (all((dtid >> 1u) < (PassDim >> 1u)))
			OutUAV0[dtid >> 1u] = d4;
		gsMin[gtid.y][gtid.x] = d4;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 3u) == 0u)) {
		float d5 = min(min(gsMin[gtid.y][gtid.x], gsMin[gtid.y][gtid.x + 2u]), min(gsMin[gtid.y + 2u][gtid.x], gsMin[gtid.y + 2u][gtid.x + 2u]));
		if (all((dtid >> 2u) < (PassDim >> 2u)))
			OutUAV1[dtid >> 2u] = d5;
		gsMin[gtid.y][gtid.x] = d5;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all(gtid == 0u)) {
		float d6 = min(min(gsMin[0][0], gsMin[0][4]), min(gsMin[4][0], gsMin[4][4]));
		if (all(gid < (PassDim >> 3u)))
			OutUAV2[gid] = d6;
	}
}

// MaxDepth mip 3..7 (from MaxMip2Staging: 16px, 32px, 64px, 128px, 256px blocks in 1 dispatch!).
// 32x32 threadgroup reduces 5 mip levels in shared memory cleanly within SM5.0 (1024 threads/group).
groupshared float gsMax32[32][32];

[numthreads(32, 32, 1)] void CS_SharedHiZMax37(uint2 dtid : SV_DispatchThreadID, uint2 gtid : SV_GroupThreadID, uint2 gid : SV_GroupID) {
	// PassDim is MaxDepth mip 2 dims (MaxMip0 >> 2).
	float d2 = all(dtid < PassDim) ? SrcDepth.Load(int3(dtid, 0)) : 1.0;
	gsMax32[gtid.y][gtid.x] = d2;
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 1u) == 0u)) {
		float d3 = max(max(d2, gsMax32[gtid.y][gtid.x + 1u]), max(gsMax32[gtid.y + 1u][gtid.x], gsMax32[gtid.y + 1u][gtid.x + 1u]));
		if (all((dtid >> 1u) < (PassDim >> 1u)))
			OutUAV0[dtid >> 1u] = d3;  // MaxDepth mip 3 (16x16 px)
		gsMax32[gtid.y][gtid.x] = d3;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 3u) == 0u)) {
		float d4 = max(max(gsMax32[gtid.y][gtid.x], gsMax32[gtid.y][gtid.x + 2u]), max(gsMax32[gtid.y + 2u][gtid.x], gsMax32[gtid.y + 2u][gtid.x + 2u]));
		if (all((dtid >> 2u) < (PassDim >> 2u)))
			OutUAV1[dtid >> 2u] = d4;  // MaxDepth mip 4 (32x32 px)
		gsMax32[gtid.y][gtid.x] = d4;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 7u) == 0u)) {
		float d5 = max(max(gsMax32[gtid.y][gtid.x], gsMax32[gtid.y][gtid.x + 4u]), max(gsMax32[gtid.y + 4u][gtid.x], gsMax32[gtid.y + 4u][gtid.x + 4u]));
		if (all((dtid >> 3u) < (PassDim >> 3u)))
			OutUAV2[dtid >> 3u] = d5;  // MaxDepth mip 5 (64x64 px -> 1:1 LLF cluster tile!)
		gsMax32[gtid.y][gtid.x] = d5;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all((gtid & 15u) == 0u)) {
		float d6 = max(max(gsMax32[gtid.y][gtid.x], gsMax32[gtid.y][gtid.x + 8u]), max(gsMax32[gtid.y + 8u][gtid.x], gsMax32[gtid.y + 8u][gtid.x + 8u]));
		if (all((dtid >> 4u) < (PassDim >> 4u)))
			OutUAV3[dtid >> 4u] = d6;  // MaxDepth mip 6 (128x128 px)
		gsMax32[gtid.y][gtid.x] = d6;
	}
	GroupMemoryBarrierWithGroupSync();

	if (all(gtid == 0u)) {
		float d7 = max(max(gsMax32[0][0], gsMax32[0][16]), max(gsMax32[16][0], gsMax32[16][16]));
		if (all(gid < (PassDim >> 5u)))
			OutUAV4[gid] = d7;  // MaxDepth mip 7 (256x256 px)
	}
}
