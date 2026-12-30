// SPDX-License-Identifier: GPL-3.0-only
// Phase D3-B: SM6.6 Native FP16-LDS 512-Point Radix-2 IFFT Butterfly on D3D12 AsyncComputeQueue.
// Uses groupshared half4 gFftA[2][512] (8 KB LDS vs 16 KB in SM5.0) for 2x SM/CU occupancy,
// matching the RGBA16F spectrum/ping textures natively with float twiddle trig precision.
//   Mode 0: Horizontal 512-point IFFT (Spec -> Ping), Dispatch(1, 512, 2)
//   Mode 1: Vertical   512-point IFFT (Ping -> Spec), Dispatch(512, 1, 2)

#include "WaterFftCommon.hlsli"

groupshared half4 gFftA[2][kWaveN];

float4 Run512PointIfftHalfLds(uint tid)
{
	uint src = 0u;
	[unroll] for (uint stage = 0u; stage < kWaveLog2N; ++stage)
	{
		const uint halfLen = 1u << stage;
		const uint fullLen = halfLen << 1u;
		const uint k = tid & (fullLen - 1u);
		const uint base = tid - k;
		const uint evenIdx = base + (k & (halfLen - 1u));
		const uint oddIdx = evenIdx + halfLen;

		const float angle = (kTwoPi * float(k)) / float(fullLen);
		float s, c;
		sincos(angle, s, c);
		const float2 w = float2(c, s);

		const float4 a0 = float4(gFftA[src][evenIdx]);
		const float4 a1 = float4(gFftA[src][oddIdx]);
		gFftA[1u - src][tid] = half4(a0.xy + ComplexMul(w, a1.xy), a0.zw + ComplexMul(w, a1.zw));

		src = 1u - src;
		GroupMemoryBarrierWithGroupSync();
	}
	return float4(gFftA[src][tid]);
}

[numthreads(kWaveN, 1, 1)] void main(uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID) {
	const uint i = gtid.x;
	const uint rev = reversebits(i) >> (32u - kWaveLog2N);

	if (Mode == 0u) {
		Texture2DArray<float4> inSpec = ResourceDescriptorHeap[SrvIndices.y];
		RWTexture2DArray<float4> outPing = ResourceDescriptorHeap[UavIndices.z];
		gFftA[0][i] = half4(inSpec.Load(int4(rev, gid.y, gid.z, 0)));
		GroupMemoryBarrierWithGroupSync();

		const float4 outA = Run512PointIfftHalfLds(i);
		outPing[uint3(i, gid.y, gid.z)] = outA;
	} else {
		Texture2DArray<float4> inPing = ResourceDescriptorHeap[SrvIndices.z];
		RWTexture2DArray<float4> outSpec = ResourceDescriptorHeap[UavIndices.y];
		gFftA[0][i] = half4(inPing.Load(int4(gid.x, rev, gid.z, 0)));
		GroupMemoryBarrierWithGroupSync();

		const float4 outA = Run512PointIfftHalfLds(i);
		outSpec[uint3(gid.x, i, gid.z)] = outA;
	}
}
