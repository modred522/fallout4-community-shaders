// Separable bilateral blur of the transmittance over a couple of millimetres on screen (HORIZONTAL selects the axis):
// the shadow map's texels are about a millimetre wide, and what is left of their structure after the filtered taps
// would crawl as the head moves. Weights fall off with depth difference so separate surfaces do not bleed.
#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"

cbuffer TransmissionCB : register(b0)
{
	float4 Params;  // z blur radius in game units
	uint2 Origin;
	uint2 Pad;
};

Texture2D<float4> Source : register(t0);
Texture2D<float2> Mask : register(t1);
Texture2D<float> Depth : register(t2);
RWTexture2D<float4> Output : register(u0);

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	const int2 pixel = int2(id + Origin);
	const int2 size = max(int2(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy), int2(1, 1));
	if (any(pixel >= size))
		return;
	const float4 centre = Source[pixel];
	if (!(Mask[pixel].x > 0.0)) {
		Output[pixel] = centre;
		return;
	}
	const float centreDepth = SharedData::GetScreenDepth(Depth[pixel]);
	// Pixels per game unit at this depth.
	const float pixelsPerUnit = 0.5 * SharedData::BufferDim.y * FrameBuffer::DynamicResolutionParams1.y * abs(FrameBuffer::CameraProj[1][1]) / max(centreDepth, 1.0);
	const float sigma = clamp(Params.z * pixelsPerUnit, 0.75, 12.0);
	const int radius = (int)ceil(sigma * 2.0);
#if defined(HORIZONTAL)
	const int2 axis = int2(1, 0);
#else
	const int2 axis = int2(0, 1);
#endif
	float4 sum = centre;
	float weightSum = 1.0;
	for (int i = 1; i <= radius; ++i) {
		const float g = exp(-0.5 * i * i / (sigma * sigma));
		[unroll] for (int s = -1; s <= 1; s += 2)
		{
			const int2 tap = clamp(pixel + axis * (i * s), 0, size - 1);
			if (!(Mask[tap].x > 0.0))
				continue;
			// Depth difference against a few millimetres per pixel of reach.
			const float dz = abs(SharedData::GetScreenDepth(Depth[tap]) - centreDepth);
			const float w = g * saturate(1.0 - dz / (Params.z * 2.0 + 0.05 * i / pixelsPerUnit));
			sum += Source[tap] * w;
			weightSum += w;
		}
	}
	Output[pixel] = sum / weightSum;
}
