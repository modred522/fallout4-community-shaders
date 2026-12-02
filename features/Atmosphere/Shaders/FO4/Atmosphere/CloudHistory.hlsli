#ifndef FO4_ATMOSPHERE_CLOUD_HISTORY_HLSLI
#define FO4_ATMOSPHERE_CLOUD_HISTORY_HLSLI

// Where a view direction lies in the volumetric clouds' history (FO4/Atmosphere/CloudTraceCS.hlsl CS_CloudReproject).
// The history is traced without the anti-aliasing's jitter, so a still camera's history keeps still; its readers (the
// composite, the sky's mask) look it up at their direction's unjittered position, which puts the geometry's jitter back
// on the clouds the TAA resolves. Needs the substrate (FrameBuffer).

#include "FO4/FO4ShaderData.hlsli"

namespace Atmosphere
{
	float2 CloudHistoryUV(float3 a_dir)
	{
		const float4 clip = mul(FrameBuffer::CameraViewProjUnjittered, float4(a_dir, 0.0));
		return clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
	}
}

#endif
