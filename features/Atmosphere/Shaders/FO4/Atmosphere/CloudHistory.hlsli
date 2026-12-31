#ifndef FO4_ATMOSPHERE_CLOUD_HISTORY_HLSLI
#define FO4_ATMOSPHERE_CLOUD_HISTORY_HLSLI

// Where a view direction lies in the volumetric clouds' history (FO4/Atmosphere/CloudTraceCS.hlsl CS_CloudReproject).
// The history is traced without the anti-aliasing's jitter, so a still camera's history keeps still; its readers (the
// composite, the sky's mask) look it up at their direction's unjittered position, which puts the geometry's jitter back
// on the clouds the TAA resolves. Needs the substrate (FrameBuffer).
//
// The history has half the screen's resolution (CloudResolution 0). Read bilinearly its texels showed at cloud edges as
// steps and clusters; the readers take a cubic B-spline instead (Sigg and Hadwiger 2005, GPU Gems 2 ch. 20: four
// bilinear taps), a smoothing filter about 0.6 texel wide.

#include "FO4/FO4ShaderData.hlsli"

namespace Atmosphere
{
	float2 CloudHistoryUV(float3 a_dir)
	{
		const float4 clip = mul(FrameBuffer::CameraViewProjUnjittered, float4(a_dir, 0.0));
		const float invW = (abs(clip.w) > 1e-5) ? rcp(clip.w) : 0.0;
		return clip.xy * invW * float2(0.5, -0.5) + 0.5;
	}

	// The cubic B-spline over a texture of a_size texels as four bilinear taps: xy the taps' uv along x (left, right), zw
	// along y (top, bottom); a_weights the taps' x weights (left, right) and y weights (top, bottom).
	void CloudBSplineTaps(float2 a_uv, float2 a_size, out float4 a_taps, out float4 a_weights)
	{
		const float2 position = a_uv * a_size - 0.5;
		const float2 base = floor(position);
		const float2 f = position - base;
		const float2 f2 = f * f, f3 = f2 * f;
		const float2 w0 = (1.0 - 3.0 * f + 3.0 * f2 - f3) / 6.0;
		const float2 w1 = (4.0 - 6.0 * f2 + 3.0 * f3) / 6.0;
		const float2 w2 = (1.0 + 3.0 * f + 3.0 * f2 - 3.0 * f3) / 6.0;
		const float2 w3 = f3 / 6.0;
		const float2 g0 = w0 + w1, g1 = w2 + w3;
		// Each pair of texels as one bilinear tap between them, at its weights' centre.
		const float2 t0 = (base - 0.5 + w1 / g0) / a_size, t1 = (base + 1.5 + w3 / g1) / a_size;
		a_taps = float4(t0.x, t1.x, t0.y, t1.y);
		a_weights = float4(g0.x, g1.x, g0.y, g1.y);
	}

	float4 SampleCloudHistory(Texture2D<float4> a_texture, SamplerState a_sampler, float3 a_dir)
	{
		uint width, height;
		a_texture.GetDimensions(width, height);
		if (width == 0u || height == 0u)
			return 0.0;
		const float2 uv = CloudHistoryUV(a_dir);
		float4 t, w;
		CloudBSplineTaps(uv, float2(width, height), t, w);
		return (a_texture.SampleLevel(a_sampler, t.xz, 0) * w.x + a_texture.SampleLevel(a_sampler, t.yz, 0) * w.y) * w.z +
		       (a_texture.SampleLevel(a_sampler, t.xw, 0) * w.x + a_texture.SampleLevel(a_sampler, t.yw, 0) * w.y) * w.w;
	}

	float2 SampleCloudHistory(Texture2D<float2> a_texture, SamplerState a_sampler, float3 a_dir)
	{
		uint width, height;
		a_texture.GetDimensions(width, height);
		if (width == 0u || height == 0u)
			return 0.0;
		const float2 uv = CloudHistoryUV(a_dir);
		float4 t, w;
		CloudBSplineTaps(uv, float2(width, height), t, w);
		return (a_texture.SampleLevel(a_sampler, t.xz, 0) * w.x + a_texture.SampleLevel(a_sampler, t.yz, 0) * w.y) * w.z +
		       (a_texture.SampleLevel(a_sampler, t.xw, 0) * w.x + a_texture.SampleLevel(a_sampler, t.yw, 0) * w.y) * w.w;
	}

	float SampleCloudHistory(Texture2D<float> a_texture, SamplerState a_sampler, float3 a_dir)
	{
		uint width, height;
		a_texture.GetDimensions(width, height);
		if (width == 0u || height == 0u)
			return 0.0;
		const float2 uv = CloudHistoryUV(a_dir);
		float4 t, w;
		CloudBSplineTaps(uv, float2(width, height), t, w);
		return (a_texture.SampleLevel(a_sampler, t.xz, 0) * w.x + a_texture.SampleLevel(a_sampler, t.yz, 0) * w.y) * w.z +
		       (a_texture.SampleLevel(a_sampler, t.xw, 0) * w.x + a_texture.SampleLevel(a_sampler, t.yw, 0) * w.y) * w.w;
	}
}

#endif
