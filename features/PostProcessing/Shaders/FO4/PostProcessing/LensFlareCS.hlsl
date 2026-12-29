// FO4 Modern Physical 4-Component Lens Flare (Quarter-Resolution Compute Pipeline)
// References:
//   - UE 5.6 PostProcessLensFlares.usf (multi-order ghosts, radial chromatic dispersion, exposure-invariant threshold)
//   - Masaki Kawase (GDC 2003 / 2004): Practical Implementation of Glare / Multi-Pass Exponential 1D Star Streaks
//   - Jimenez (SIGGRAPH 2014): Anti-flicker prefiltered bloom pyramid reuse

#include "PostProcessing/common.hlsli"

Texture2D<float4> TexInput0 : register(t0);
Texture2D<float4> TexInput1 : register(t1);
StructuredBuffer<float> AdaptationBuffer : register(t2);

RWTexture2D<float4> RWOutput : register(u0);

SamplerState LinearClampSampler : register(s0);
SamplerState LinearBorderSampler : register(s1);

cbuffer LensFlareCB : register(b1)
{
	// xy quarter-res output dims, zw inv quarter-res output dims.
	float4 Dims;
	// x linear threshold (exposed units), y soft knee, z ghost intensity, w ghost dispersion.
	float4 Threshold;
	// x halo intensity, y halo radius, z halo width, w halo fisheye compression.
	float4 Halo;
	// x starburst intensity, y starburst length, z aperture blades, w aperture rotation (rad).
	float4 Starburst;
	// x anamorphic intensity, y anamorphic length, z f-number diffraction scale, w aspect ratio (W/H).
	float4 Anamorphic;
	// xyz anamorphic tint, w master lens flare intensity.
	float4 AnamorphicTint;
	// xy streak step vector in UV space (or tint*weight in accum pass), z stride scale, w attenuation.
	float4 PassParam;
	// x exposureScale, y darkest, z brightest, w 1 = autoExposure.
	float4 Exposure;
	// x nightExposureCurveEV, y dirtModulation (0..1), zw sourceUvScale (1,1 for Bloom mip 0; active/alloc when reading kMain directly).
	float4 Extras;
};

static const uint kGhostCount = 8u;
static const float kGhostScales[kGhostCount] = { -1.45, 2.25, -3.40, 0.72, -0.45, 0.35, -0.22, 0.14 };
static const float3 kGhostTints[kGhostCount] = {
	float3(1.00, 0.76, 0.42),
	float3(0.55, 0.85, 1.00),
	float3(0.86, 0.62, 1.00),
	float3(0.45, 0.96, 0.78),
	float3(1.00, 0.92, 0.60),
	float3(0.58, 0.78, 1.00),
	float3(1.00, 0.65, 0.55),
	float3(0.85, 0.94, 1.00)
};

float ResolveExposureScale()
{
	if (Exposure.w < 0.5)
		return Exposure.x;
	const float adapted = clamp(AdaptationBuffer[0], Exposure.y, Exposure.z);
	float scale = Exposure.x / max(adapted, 1e-6);
	if (Extras.x != 0.0) {
		const float darkWeight = 1.0 - smoothstep(-9.5, -5.0, log2(max(adapted, 1e-6)));
		scale *= exp2(Extras.x * darkWeight);
	}
	return scale;
}

float2 FisheyeUV(float2 a_uv, float a_compression)
{
	const float2 p = a_uv * 2.0 - 1.0;
	const float scale = a_compression * atan(rcp(max(a_compression, 1e-3)));
	const float rDist = length(p) * scale;
	const float rDir = a_compression * tan(min(rDist / max(a_compression, 1e-3), 1.48));
	const float phi = atan2(p.y, p.x);
	return float2(rDir * cos(phi), rDir * sin(phi)) * 0.5 + 0.5;
}

float3 SampleChromaticBorder(Texture2D<float4> a_tex, float2 a_uv, float2 a_dir, float a_disp)
{
	const float r = a_tex.SampleLevel(LinearBorderSampler, a_uv + a_dir * a_disp, 0).r;
	const float g = a_tex.SampleLevel(LinearBorderSampler, a_uv, 0).g;
	const float b = a_tex.SampleLevel(LinearBorderSampler, a_uv - a_dir * a_disp, 0).b;
	return max(float3(r, g, b), 0.0);
}

// Smooth, repeatable low-frequency procedural lens coating micro-scatter (no external texture required).
float ProceduralCoatingModulation(float2 a_uv)
{
	const float2 p = a_uv * float2(Anamorphic.w, 1.0) * 6.5;
	const float w1 = sin(p.x * 1.7 + sin(p.y * 1.3)) * 0.5 + 0.5;
	const float w2 = sin(p.y * 2.9 - cos(p.x * 2.1 + 1.4)) * 0.5 + 0.5;
	const float w3 = sin((p.x + p.y) * 4.3 + 0.7) * 0.5 + 0.5;
	const float dust = pow(saturate(w1 * w2), 2.2) * 0.75 + pow(w3, 4.0) * 0.25;
	return lerp(1.0, 0.72 + 0.85 * dust, saturate(Extras.y));
}

// Pass 1: Soft-knee exposure-invariant highlight extraction at quarter resolution from Bloom mip 0.
[numthreads(8, 8, 1)] void CS_FlareThreshold(uint2 a_tid : SV_DispatchThreadID) {
	const uint2 outDims = uint2(Dims.xy);
	if (any(a_tid >= outDims))
		return;

	const float2 uvScale = (Extras.z > 0.0 && Extras.w > 0.0) ? Extras.zw : float2(1.0, 1.0);
	const float2 uv = ((float2(a_tid) + 0.5) * Dims.zw) * uvScale;
	const float2 halfPx = Dims.zw * uvScale * 0.35;
	// 4-tap bilinear box downsample eliminates subpixel highlight shimmer under both Bloom mip 0 and direct kMain fallback.
	float3 c = 0.25 * (TexInput0.SampleLevel(LinearClampSampler, clamp(uv + float2(-halfPx.x, -halfPx.y), 0.0, uvScale), 0).rgb +
						  TexInput0.SampleLevel(LinearClampSampler, clamp(uv + float2(halfPx.x, -halfPx.y), 0.0, uvScale), 0).rgb +
						  TexInput0.SampleLevel(LinearClampSampler, clamp(uv + float2(-halfPx.x, halfPx.y), 0.0, uvScale), 0).rgb +
						  TexInput0.SampleLevel(LinearClampSampler, clamp(uv + float2(halfPx.x, halfPx.y), 0.0, uvScale), 0).rgb);
	c = max(c, 0.0);

	// Threshold in exposed display-proportional radiance so day sun and night streetlights trigger consistently.
	// Use a high-energy physical gate (offset +2.0 exposed units above middle grey so diffuse bright sky/clouds never fog the frame)
	// and smooth log rolloff so extreme sun radiance (100+ exposed) and interior lamps (4-15 exposed) both produce balanced flares.
	const float expScale = ResolveExposureScale();
	const float exposedLuma = Color::RGBToLuminance(c) * expScale;
	// Gate above sunlit cumulus clouds (~2.5-3.2 exposed) so only the solar disk, intense specular glints, and bright lamps flare.
	const float thresh = max(Threshold.x, 0.05) + 2.2;
	const float knee = max(thresh * min(Threshold.y, 0.35), 0.15);
	const float soft = clamp(exposedLuma - thresh + knee, 0.0, 2.0 * knee);
	const float contribution = max(exposedLuma - thresh, 0.0) + (soft * soft) / max(4.0 * knee, 1e-4);
	const float gain = contribution / max(exposedLuma, 1e-4);

	// Soft upper ceiling keeps extreme solar core spikes from blowing out the entire screen in white.
	float3 extracted = c * gain;
	const float maxComp = max(extracted.r, max(extracted.g, extracted.b)) * expScale;
	const float rolloff = maxComp > 8.0 ? (8.0 + 2.0 * log2(1.0 + (maxComp - 8.0) * 0.25)) / maxComp : 1.0;

	// Gentle border fade prevents abrupt pop when a bright light enters/exits the viewport edge.
	const float2 uv01 = (float2(a_tid) + 0.5) * Dims.zw;
	const float2 border = smoothstep(0.0, 0.035, uv01) * smoothstep(0.0, 0.035, 1.0 - uv01);
	RWOutput[a_tid] = float4(extracted * (rolloff * border.x * border.y), 1.0);
}

	// Pass 2: Multi-order chromatic ghosts + optical fisheye halo.
	[numthreads(8, 8, 1)] void CS_FlareGhostHalo(uint2 a_tid : SV_DispatchThreadID)
{
	const uint2 outDims = uint2(Dims.xy);
	if (any(a_tid >= outDims))
		return;

	const float2 uv = (float2(a_tid) + 0.5) * Dims.zw;
	const float2 centered = uv - 0.5;
	const float2 screenPos = centered * 2.0;
	const float edgeFade = saturate(1.0 - dot(screenPos * 0.92, screenPos * 0.92));
	float3 accum = 0.0;

	// A. 8-order internal reflection chromatic ghosts.
	[branch] if (Threshold.z > 1e-4)
	{
		float3 ghostSum = 0.0;
		const float2 dispDir = normalize(centered + 1e-5);
		[unroll] for (uint i = 0u; i < kGhostCount; ++i)
		{
			const float scale = kGhostScales[i];
			const float2 ghostVec = centered * scale;
			const float2 sampleUV = ghostVec + 0.5;
			const float d = length(ghostVec * 2.0);
			const float localMask = saturate(1.0 - d);
			const float weight = localMask * localMask * (3.0 - 2.0 * localMask);
			if (weight <= 1e-4)
				continue;

			// Sample strictly from thresholded TexInput0 (never unthresholded Bloom mip 2, which would fog the whole sky).
			// Combine a crisp chromatic core with a 4-tap soft radial halo for smooth, alias-free optical discs.
			const float3 sharpGhost = SampleChromaticBorder(TexInput0, sampleUV, dispDir, Threshold.w);
			const float2 blurPx = Dims.zw * 2.5;
			const float3 softGhost = 0.25 * (SampleChromaticBorder(TexInput0, sampleUV + float2(-blurPx.x, -blurPx.y), dispDir, Threshold.w * 1.25) +
												SampleChromaticBorder(TexInput0, sampleUV + float2(blurPx.x, -blurPx.y), dispDir, Threshold.w * 1.25) +
												SampleChromaticBorder(TexInput0, sampleUV + float2(-blurPx.x, blurPx.y), dispDir, Threshold.w * 1.25) +
												SampleChromaticBorder(TexInput0, sampleUV + float2(blurPx.x, blurPx.y), dispDir, Threshold.w * 1.25));
			ghostSum += lerp(sharpGhost, softGhost, 0.45) * kGhostTints[i] * weight;
		}
		accum += ghostSum * (Threshold.z * edgeFade * 0.055);
	}

	// B. Optical barrel-reflection chromatic halo (strictly from thresholded pinpoint highlights).
	[branch] if (Halo.x > 1e-4)
	{
		const float2 fishUV = FisheyeUV(uv, Halo.w);
		const float2 toCenter = normalize(0.5 - uv + 1e-5);
		const float2 haloOffset = toCenter * (Halo.z * 0.5);
		const float radial = saturate(length(screenPos));
		const float ringMask = smoothstep(max(Halo.y - Halo.z * 0.5, 0.0), Halo.y, radial) *
		                       (1.0 - smoothstep(Halo.y, min(Halo.y + Halo.z * 0.75, 1.35), radial));
		const float disp = max(Threshold.w * 0.85, 0.008);
		const float2 uvR = (fishUV - 0.5) * (1.0 + disp) + 0.5 + haloOffset;
		const float2 uvG = fishUV + haloOffset;
		const float2 uvB = (fishUV - 0.5) * (1.0 - disp) + 0.5 + haloOffset;
		float3 haloColor;
		haloColor.r = TexInput0.SampleLevel(LinearBorderSampler, uvR, 0).r;
		haloColor.g = TexInput0.SampleLevel(LinearBorderSampler, uvG, 0).g;
		haloColor.b = TexInput0.SampleLevel(LinearBorderSampler, uvB, 0).b;
		accum += max(haloColor, 0.0) * (Halo.x * ringMask * edgeFade * 0.085);
	}

	RWOutput[a_tid] = float4(accum, 1.0);
}

// Pass 3a: Bidirectional Kawase 1D exponential streak blur (energy-preserving 7-tap per pass).
[numthreads(8, 8, 1)] void CS_FlareStreakPass(uint2 a_tid : SV_DispatchThreadID) {
	const uint2 outDims = uint2(Dims.xy);
	if (any(a_tid >= outDims))
		return;

	const float2 uv = (float2(a_tid) + 0.5) * Dims.zw;
	const float2 stepUV = PassParam.xy * PassParam.z;
	// Balanced 4-tap exponential Kawase decay tapers smoothly to zero at the tips with no abrupt box-cutoff edges.
	const float atten = pow(saturate(PassParam.w), 0.52);

	float3 sum = TexInput0.SampleLevel(LinearBorderSampler, uv, 0).rgb;
	float weightSum = 1.0;
	float w = atten;
	[unroll] for (int k = 1; k <= 4; ++k)
	{
		const float2 delta = stepUV * float(k);
		sum += TexInput0.SampleLevel(LinearBorderSampler, uv + delta, 0).rgb * w;
		sum += TexInput0.SampleLevel(LinearBorderSampler, uv - delta, 0).rgb * w;
		weightSum += 2.0 * w;
		w *= atten;
	}

	// Controlled sub-linear normalization preserves delicate cinema needles without over-exposing wide emissive signs.
	RWOutput[a_tid] = float4(sum / max(pow(weightSum, 0.62), 1e-4), 1.0);
}

	// Pass 3b: Additive axis accumulation into shared streak buffer.
	[numthreads(8, 8, 1)] void CS_FlareStreakAccum(uint2 a_tid : SV_DispatchThreadID)
{
	const uint2 outDims = uint2(Dims.xy);
	if (any(a_tid >= outDims))
		return;

	const float3 axisColor = TexInput0.Load(int3(a_tid, 0)).rgb * PassParam.rgb;
	RWOutput[a_tid] = float4(RWOutput[a_tid].rgb + max(axisColor, 0.0), 1.0);
}

// Pass 4: 5-tap gentle tent smoothing + procedural coating scatter + master intensity.
[numthreads(8, 8, 1)] void CS_FlareCompose(uint2 a_tid : SV_DispatchThreadID) {
	const uint2 outDims = uint2(Dims.xy);
	if (any(a_tid >= outDims))
		return;

	const float2 uv = (float2(a_tid) + 0.5) * Dims.zw;
	const float2 px = Dims.zw;

	float3 ghost = TexInput0.SampleLevel(LinearClampSampler, uv, 0).rgb * 0.40 +
	               (TexInput0.SampleLevel(LinearClampSampler, uv + float2(px.x, 0.0), 0).rgb +
					   TexInput0.SampleLevel(LinearClampSampler, uv - float2(px.x, 0.0), 0).rgb +
					   TexInput0.SampleLevel(LinearClampSampler, uv + float2(0.0, px.y), 0).rgb +
					   TexInput0.SampleLevel(LinearClampSampler, uv - float2(0.0, px.y), 0).rgb) *
	                   0.15;

	const float3 streaks = TexInput1.SampleLevel(LinearClampSampler, uv, 0).rgb * 0.28;
	const float coating = ProceduralCoatingModulation(uv);
	const float3 total = max(ghost + streaks, 0.0) * (coating * AnamorphicTint.w);

	RWOutput[a_tid] = float4(total, 1.0);
}
