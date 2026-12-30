// SPDX-License-Identifier: GPL-3.0-only
// Phase D3-A + O2-5: Merges Hardware VisBuffer (RevZ D32_FLOAT + Payload R32_UINT) with optional
// O2-5 Software Rasterizer 64-bit VisBuffer (RWStructuredBuffer<uint64_t>, self-cleaning non-zero entries
// back to 0 in-place so steady-state frames need zero clear passes!) into 2-pixel-packed SharedVisTex.
//   Mode 0: Export + merge HW & SW + self-clean SwVis64 -> SharedVisTex
//   Mode 1: One-time initial zero clear of SwVis64 right after resize

#include "NaniteVisCommon.hlsli"

cbuffer RootConsts : register(b0)
{
	uint ExportMode;  // 0 = merge/export, 1 = one-time clear SwVis64
	uint Pad0;
	uint Pad1;
	uint Pad2;
};

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	uint renderW = uint(RenderParams.x);
	uint renderH = uint(RenderParams.y);
	uint packedW = (renderW + 1u) >> 1u;
	if (dtid.x >= packedW || dtid.y >= renderH)
		return;

	uint x0 = dtid.x << 1u;
	uint x1 = x0 + 1u;
	uint swUavIdx = asuint(AtlasParams.z);
	bool hasSw = ((Counts.w & 8u) != 0u) && (swUavIdx != kInvalidDescriptor);

	if (ExportMode == 1u) {
		if (hasSw) {
			RWStructuredBuffer<uint64_t> swVisBuf = ResourceDescriptorHeap[swUavIdx];
			uint rowBase = dtid.y * renderW;
			swVisBuf[rowBase + x0] = (uint64_t)0;
			if (x1 < renderW) {
				swVisBuf[rowBase + x1] = (uint64_t)0;
			}
		}
		return;
	}

	Texture2D<uint> payloadTex = ResourceDescriptorHeap[UavIndices1.y];
	Texture2D<float> revZTex = ResourceDescriptorHeap[UavIndices1.x];

	uint payload0 = payloadTex.Load(int3(int(x0), int(dtid.y), 0));
	uint payload1 = (x1 < renderW) ? payloadTex.Load(int3(int(x1), int(dtid.y), 0)) : 0u;

	uint64_t swKey0 = (uint64_t)0;
	uint64_t swKey1 = (uint64_t)0;
	if (hasSw) {
		RWStructuredBuffer<uint64_t> swVisBuf = ResourceDescriptorHeap[swUavIdx];
		uint rowBase = dtid.y * renderW;
		swKey0 = swVisBuf[rowBase + x0];
		if (swKey0 != (uint64_t)0) {
			swVisBuf[rowBase + x0] = (uint64_t)0;  // Self-clean for next frame (zero clear pass!).
		}
		if (x1 < renderW) {
			swKey1 = swVisBuf[rowBase + x1];
			if (swKey1 != (uint64_t)0) {
				swVisBuf[rowBase + x1] = (uint64_t)0;
			}
		}
	}

	RWTexture2D<uint4> sharedVisTex = ResourceDescriptorHeap[UavIndices1.z];
	bool anyHit = (payload0 | payload1) != 0u || swKey0 != (uint64_t)0 || swKey1 != (uint64_t)0;
	if (WaveActiveAllTrue(!anyHit)) {
		sharedVisTex[dtid.xy] = uint4(0u, 0u, 0u, 0u);
		return;
	}

	uint revZBits0 = 0u;
	if (payload0 != 0u || swKey0 != (uint64_t)0) {
		// Always compare against revZTex (which holds BOTH NearRevZ and HW VisBuffer depth!).
		uint hwZ0 = asuint(saturate(revZTex.Load(int3(int(x0), int(dtid.y), 0))));
		if (payload0 != 0u) {
			revZBits0 = hwZ0;
		}
		if (swKey0 != (uint64_t)0) {
			uint swZ0 = uint(swKey0 >> 32u);
			if (swZ0 > hwZ0) {
				revZBits0 = swZ0;
				payload0 = uint(swKey0 & 0xFFFFFFFFull);
			}
		}
	}

	uint revZBits1 = 0u;
	if (x1 < renderW && (payload1 != 0u || swKey1 != (uint64_t)0)) {
		uint hwZ1 = asuint(saturate(revZTex.Load(int3(int(x1), int(dtid.y), 0))));
		if (payload1 != 0u) {
			revZBits1 = hwZ1;
		}
		if (swKey1 != (uint64_t)0) {
			uint swZ1 = uint(swKey1 >> 32u);
			if (swZ1 > hwZ1) {
				revZBits1 = swZ1;
				payload1 = uint(swKey1 & 0xFFFFFFFFull);
			}
		}
	}

	sharedVisTex[dtid.xy] = uint4(revZBits0, payload0, revZBits1, payload1);
}
