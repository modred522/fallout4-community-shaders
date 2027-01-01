// FO4 Linear HDR Physical Diaphragm Depth of Field (PreTonemap, Post-Upscale Compute Pipeline)
// References:
//   - Lee et al. (2008): Thin-lens physical Circle of Confusion CoC = (f^2 / N) / (S1 - f) * |Z - S1| / Z
//   - Jimenez (SIGGRAPH 2014) / UE 5.6 DiaphragmDoF: 16x16 CoC tile dilation + CoC-aware mip pyramid adaptive gather
//   - Bouma (CinematicDoF): Scatter-as-gather polygonal iris blades & Petzval tangential bokeh stretch

#include "Common/Color.hlsli"

#ifndef DOF_RING_COUNT
#	define DOF_RING_COUNT 4
#endif

#if DOF_RING_COUNT == 4
#	define DOF_SAMPLE_COUNT 80u
#	define DOF_RING_SCALE 1.222222222f
#else
#	define DOF_SAMPLE_COUNT 120u
#	define DOF_RING_SCALE 1.0f
#endif

// Strictly non-overlapping SRV/UAV bindings across all entry points.
Texture2D<float4> TexColor : register(t0);
Texture2D<float> TexPreviousFocus : register(t1);
Texture2D<float> TexCanonicalDepth : register(t2);
Texture2D<float> TexRawDepth : register(t3);
Texture2D<float4> TexMaterialClass : register(t4);
Texture2D<float> TexCoCFull : register(t5);
Texture2D<float> TexCoCHalf : register(t6);
Texture2D<float4> TexTileCoC : register(t7);
Texture2D<float4> TexGatherColor1 : register(t8);   // quarter res
Texture2D<float4> TexGatherColor2 : register(t9);   // eighth res
Texture2D<float4> TexGatherColor3 : register(t10);  // sixteenth res
Texture2D<float> TexGatherCoC1 : register(t11);
Texture2D<float> TexGatherCoC2 : register(t12);
Texture2D<float> TexGatherCoC3 : register(t13);
Texture2D<float4> TexFarBlur : register(t14);
Texture2D<float4> TexNearBlur : register(t15);
StructuredBuffer<float4> BokehSamples : register(t16);

RWTexture2D<float4> RWColorOut : register(u0);
RWTexture2D<float> RWScalarOut : register(u1);

SamplerState LinearClampSampler : register(s0);
SamplerState PointClampSampler : register(s1);

cbuffer DepthOfFieldCB : register(b1)
{
	// xy full active dims, zw inv full active dims.
	float4 FullDims;
	// xy half active dims, zw inv half active dims.
	float4 HalfDims;
	// xy tile dims (16x16 full-res tiles), zw allocated full texture dims.
	float4 TileAndAllocDims;
	// x focalLengthMM, y fNumber, z effectiveSensorWidthMM, w transitionAlpha.
	float4 Optics;
	// x manualFocusMeters, yz focusCoordUV, w focusMode (0=SmartAuto, 1=DialogueTarget, 2=Manual).
	float4 Focus;
	// x targetActive, y targetProjected, z targetDistanceMeters, w gameplayFade.
	float4 Target;
	// x farBlurScale, y nearBlurScale, z maxCoCRadius, w firstPersonProtection.
	float4 Blur;
	// x catEyeVignetting, y petzvalSwirl, z highlightBoost, w apertureRotationRad.
	float4 Bokeh;
	// x farZ, y nearZ, z farZ - nearZ, w farZ * nearZ (FO4 units, 70u = 1m).
	float4 DepthParams;
	// x splitDividerX, y splitActive, z tileDilateRadius, w nearMaxReachPx.
	float4 Control;
	// x activeW/allocW, y activeH/allocH, z maxU, w maxV.
	float4 UvClamp;
};

static const float kMetersPerUnit = 1.0 / 70.0;
static const float kPipboyClass = 4.0;
static const float kNearFullOpacityPx = 8.0;

float2 ActiveToAllocUV(float2 a_activeUV)
{
	return clamp(a_activeUV * UvClamp.xy, float2(0.0, 0.0), UvClamp.zw);
}

float DepthToMeters(float a_canonicalDepth)
{
	const float d = saturate(a_canonicalDepth);
	const float zUnits = DepthParams.w / max(DepthParams.x - d * DepthParams.z, 1e-4);
	return max(zUnits * kMetersPerUnit, 0.05);
}

// Karis reversible luminance compression preserves HDR specular highlights without firefly explosion.
float3 CompressHDR(float3 a_hdr)
{
	const float3 c = max(a_hdr, 0.0);
	const float boost = saturate(Bokeh.z);
	// Lower compression knee when HighlightBoost > 0 gives crisp, bright nocturnal bokeh discs.
	const float knee = lerp(1.0, 0.25, boost);
	const float luma = Color::RGBToLuminance(c);
	return c / (1.0 + luma * knee);
}

float3 ExpandHDR(float3 a_compressed)
{
	const float3 c = max(a_compressed, 0.0);
	const float boost = saturate(Bokeh.z);
	const float knee = lerp(1.0, 0.25, boost);
	const float luma = Color::RGBToLuminance(c);
	return c / max(1.0 - luma * knee, 1e-3);
}

float DofIGN(uint2 a_px)
{
	return frac(52.9829189 * frac(dot(float2(a_px), float2(0.06711056, 0.00583715))));
}

bool SampleAutofocusDepth(float2 a_uv, out float a_meters)
{
	const float2 allocUV = ActiveToAllocUV(a_uv);
	const float rawD = TexRawDepth.SampleLevel(PointClampSampler, allocUV, 0);
	const float canonD = TexCanonicalDepth.SampleLevel(PointClampSampler, allocUV, 0);
	// Reject first-person weapon (rawDepth <= 0.01) and sky far plane so focus never locks onto gun barrel or sky.
	if (rawD <= 0.01 || canonD >= 0.9998) {
		a_meters = 250.0;
		return false;
	}
	a_meters = DepthToMeters(canonD);
	return true;
}

// Pass 1: Temporal autofocus / dialogue-target / manual focus resolver (1x1 R32F in meters).
[numthreads(1, 1, 1)] void CS_UpdateFocus(uint2 a_tid : SV_DispatchThreadID) {
	const float prevM = TexPreviousFocus.Load(int3(0, 0, 0));
	const bool prevValid = (prevM > 0.05 && prevM < 10000.0);
	const uint mode = (uint)(Focus.w + 0.5);
	float desiredM = Focus.x;

	if (mode == 1u) {
		// Dialogue / Target Only mode.
		if (Target.x < 0.5) {
			RWScalarOut[uint2(0, 0)] = -1.0;
			return;
		}
		desiredM = max(Target.z, 0.25);
		if (Target.y > 0.5) {
			float sampledM = desiredM;
			if (SampleAutofocusDepth(Focus.yz, sampledM) && abs(sampledM - desiredM) < max(desiredM * 0.45, 0.8)) {
				desiredM = sampledM;
			}
		}
	} else if (mode == 0u) {
		// Smart Auto: prioritize dialogue speaker head when active, else 5-tap median around FocusCoord.
		if (Target.x > 0.5) {
			desiredM = max(Target.z, 0.25);
			if (Target.y > 0.5) {
				float sampledM = desiredM;
				if (SampleAutofocusDepth(Focus.yz, sampledM) && abs(sampledM - desiredM) < max(desiredM * 0.45, 0.8)) {
					desiredM = sampledM;
				}
			}
		} else {
			const float2 offsets[5] = {
				float2(0.0, 0.0),
				float2(-0.012, 0.0),
				float2(0.012, 0.0),
				float2(0.0, -0.012),
				float2(0.0, 0.012)
			};
			float validDepths[5];
			uint validCount = 0u;
			[unroll] for (uint i = 0u; i < 5u; ++i)
			{
				float dM = 0.0;
				if (SampleAutofocusDepth(clamp(Focus.yz + offsets[i], 0.02, 0.98), dM)) {
					validDepths[validCount++] = dM;
				}
			}
			if (validCount > 0u) {
				// Sort tiny valid list and pick median to ignore thin foliage / crosshair gaps.
				for (uint a = 0u; a < validCount; ++a) {
					for (uint b = a + 1u; b < validCount; ++b) {
						if (validDepths[b] < validDepths[a]) {
							float tmp = validDepths[a];
							validDepths[a] = validDepths[b];
							validDepths[b] = tmp;
						}
					}
				}
				desiredM = validDepths[validCount / 2u];
			} else {
				desiredM = prevValid ? prevM : 80.0;
			}
		}
	}

	desiredM = clamp(desiredM, 0.15, 500.0);
	// Smooth in log-distance space so near-field and far-field focus pulls feel optically uniform.
	const float nextM = prevValid ? exp2(lerp(log2(prevM), log2(desiredM), saturate(Optics.w))) : desiredM;
	RWScalarOut[uint2(0, 0)] = nextM;
}

	// Pass 2: Full-resolution signed physical thin-lens Circle of Confusion (screen-width fraction).
	[numthreads(8, 8, 1)] void CS_CalculateCoC(uint2 a_tid : SV_DispatchThreadID)
{
	const uint2 fullDims = uint2(FullDims.xy);
	if (any(a_tid >= fullDims))
		return;

	const float focusM = TexPreviousFocus.Load(int3(0, 0, 0));
	if (focusM <= 0.0 || Target.w <= 1e-3) {
		RWScalarOut[a_tid] = 0.0;
		return;
	}

	const float2 activeUV = (float2(a_tid) + 0.5) * FullDims.zw;
	const float2 allocUV = ActiveToAllocUV(activeUV);
	// Point-sample depth and material class to prevent bilinear interpolation across foreground silhouettes
	// from synthesizing fake intermediate depths and CoC rings around sharp edges.
	const float rawD = TexRawDepth.SampleLevel(PointClampSampler, allocUV, 0);
	const float canonD = TexCanonicalDepth.SampleLevel(PointClampSampler, allocUV, 0);

	// Protect Pip-Boy screen pixels cleanly.
	const float matClass = TexMaterialClass.SampleLevel(PointClampSampler, allocUV, 0).w;
	if (abs(matClass * 255.0 - kPipboyClass) < 0.25) {
		RWScalarOut[a_tid] = 0.0;
		return;
	}

	const float depthM = DepthToMeters(canonD);
	const float focalMM = max(Optics.x, 1.0);
	const float fNumber = max(Optics.y, 0.7);
	const float sensorMM = max(Optics.z, 1.0);
	const float focusMM = focusM * 1000.0;
	const float denomMM = max(focusMM - focalMM, 1.0);

	const float cocDiameterMM = ((focalMM * focalMM) / fNumber) / denomMM * (abs(depthM - focusM) / max(depthM, 0.05));
	float cocRadius = (0.5 * cocDiameterMM) / sensorMM;

	const bool isNear = depthM < focusM;
	// First-person weapon protection: attenuate or zero near blur on weapon pixels (rawDepth <= 0.01).
	if (rawD <= 0.01) {
		cocRadius *= (1.0 - saturate(Blur.w));
	}

	cocRadius = min(cocRadius, Blur.z) * Target.w;
	RWScalarOut[a_tid] = isNear ? -cocRadius : cocRadius;
}

float SelectSetupCoC(float a_c[4])
{
	float minC = min(min(a_c[0], a_c[1]), min(a_c[2], a_c[3]));
	float maxC = max(max(a_c[0], a_c[1]), max(a_c[2], a_c[3]));
	return (abs(minC) > abs(maxC)) ? minC : maxC;
}

float3 ReduceColorCoC(float3 a_col[4], float a_coc[4], float a_refCoC, float a_scale)
{
	const float pxScale = FullDims.x * a_scale;
	float3 sum = 0.0;
	float wSum = 0.0;
	[unroll] for (uint i = 0u; i < 4u; ++i)
	{
		const float cocDiff = abs(a_coc[i] - a_refCoC) * pxScale;
		// Do not enforce a 0.0625 bleed floor: keeping mismatched foreground pixels near zero stops
		// sharp foreground color from leaking into every coarse mip of the far gather pyramid.
		const float w = max(saturate(1.0 - cocDiff), 1e-4);
		sum += a_col[i] * w;
		wSum += w;
	}
	return sum / max(wSum, 1e-4);
}

// Pass 3: Bilateral half-resolution HDR color + signed CoC downsample.
[numthreads(8, 8, 1)] void CS_Downsample(uint2 a_tid : SV_DispatchThreadID) {
	const uint2 halfDims = uint2(HalfDims.xy);
	if (any(a_tid >= halfDims))
		return;

	const int2 fullMax = int2(FullDims.xy) - 1;
	const int2 base = int2(a_tid) * 2;
	float3 cols[4];
	float cocs[4];
	[unroll] for (uint i = 0u; i < 4u; ++i)
	{
		const int2 p = clamp(base + int2(int(i & 1u), int(i >> 1u)), int2(0, 0), fullMax);
		cols[i] = CompressHDR(TexColor.Load(int3(p, 0)).rgb);
		cocs[i] = TexCoCFull.Load(int3(p, 0));
	}

	const float outCoC = SelectSetupCoC(cocs);
	const float3 outCol = ReduceColorCoC(cols, cocs, outCoC, 0.25);
	RWColorOut[a_tid] = float4(outCol, 1.0);
	RWScalarOut[a_tid] = outCoC;
}

	// Pass 4a: Generic 2x2 CoC-aware pyramid reduction (half -> 1/4 -> 1/8 -> 1/16).
	[numthreads(8, 8, 1)] void CS_ReduceColorCoC(uint2 a_tid : SV_DispatchThreadID)
{
	uint srcW, srcH;
	TexColor.GetDimensions(srcW, srcH);
	const uint2 outDims = max(uint2(1u, 1u), (uint2(srcW, srcH) + 1u) / 2u);
	if (any(a_tid >= outDims))
		return;

	const int2 srcMax = int2(srcW, srcH) - 1;
	const int2 base = int2(a_tid) * 2;
	float3 cols[4];
	float cocs[4];
	[unroll] for (uint i = 0u; i < 4u; ++i)
	{
		const int2 p = clamp(base + int2(int(i & 1u), int(i >> 1u)), int2(0, 0), srcMax);
		cols[i] = TexColor.Load(int3(p, 0)).rgb;
		cocs[i] = TexCoCHalf.Load(int3(p, 0));
	}
	const float outCoC = SelectSetupCoC(cocs);
	const float mipScale = max(float(srcW) / max(FullDims.x * 0.5, 1.0), 0.125);
	RWColorOut[a_tid] = float4(ReduceColorCoC(cols, cocs, outCoC, 0.5 * mipScale), 1.0);
	RWScalarOut[a_tid] = outCoC;
}

// Pass 4b: Color-only 2x2 pyramid reduction from resolved far layer for near gather.
[numthreads(8, 8, 1)] void CS_ReduceColor(uint2 a_tid : SV_DispatchThreadID) {
	uint srcW, srcH;
	TexColor.GetDimensions(srcW, srcH);
	const uint2 outDims = max(uint2(1u, 1u), (uint2(srcW, srcH) + 1u) / 2u);
	if (any(a_tid >= outDims))
		return;

	const int2 srcMax = int2(srcW, srcH) - 1;
	const int2 base = int2(a_tid) * 2;
	float3 sum = 0.0;
	[unroll] for (uint i = 0u; i < 4u; ++i)
		sum += TexColor.Load(int3(clamp(base + int2(int(i & 1u), int(i >> 1u)), int2(0, 0), srcMax), 0)).rgb;
	RWColorOut[a_tid] = float4(sum * 0.25, 1.0);
}

	// Pass 5a: Flatten full-res CoC into 16x16 tiles storing (minCoC, maxCoC, nearReachPx, 0).
	[numthreads(8, 8, 1)] void CS_CoCTileFlatten(uint2 a_tid : SV_DispatchThreadID)
{
	const uint2 tileDims = uint2(TileAndAllocDims.xy);
	if (any(a_tid >= tileDims))
		return;

	const int2 fullMax = int2(FullDims.xy) - 1;
	const int2 origin = int2(a_tid) * 16;
	float minCoC = 1.0;
	float maxCoC = -1.0;
	// 8x8 strided-2 scan covers the 16x16 tile cleanly in 64 loads with low register pressure.
	for (int y = 0; y < 16; y += 2) {
		for (int x = 0; x < 16; x += 2) {
			const float c = TexCoCFull.Load(int3(clamp(origin + int2(x, y), int2(0, 0), fullMax), 0));
			minCoC = min(minCoC, c);
			maxCoC = max(maxCoC, c);
		}
	}
	const float nearReachPx = max(-minCoC, 0.0) * Blur.y * FullDims.x;
	RWColorOut[a_tid] = float4(minCoC, maxCoC, nearReachPx, 0.0);
}

void DilateTileAxis(uint2 a_tid, int2 a_axis)
{
	const uint2 tileDims = uint2(TileAndAllocDims.xy);
	if (any(a_tid >= tileDims))
		return;

	const int radius = int(Control.z);
	const int2 maxTile = int2(tileDims) - 1;
	float4 best = TexTileCoC.Load(int3(a_tid, 0));
	for (int d = -radius; d <= radius; ++d) {
		if (d == 0)
			continue;
		const int2 p = clamp(int2(a_tid) + a_axis * d, int2(0, 0), maxTile);
		const float4 s = TexTileCoC.Load(int3(p, 0));
		const float distPx = abs(float(d)) * 16.0;
		const float propagated = (s.z >= distPx) ? s.z : 0.0;
		best.x = min(best.x, s.x);
		best.y = max(best.y, s.y);
		best.z = max(best.z, min(propagated, Control.w));
	}
	RWColorOut[a_tid] = best;
}

[numthreads(8, 8, 1)] void CS_CoCTileDilateH(uint2 a_tid : SV_DispatchThreadID) {
	DilateTileAxis(a_tid, int2(1, 0));
}

	[numthreads(8, 8, 1)] void CS_CoCTileDilateV(uint2 a_tid : SV_DispatchThreadID)
{
	DilateTileAxis(a_tid, int2(0, 1));
}

float SelectGatherMip(float a_kernelRadiusPx)
{
	const float halfResRadius = a_kernelRadiusPx * 0.5;
	const float spacing = halfResRadius / (float(DOF_RING_COUNT) + 0.5);
	return clamp(floor(0.5 + log2(max(spacing, 1.0))), 0.0, 3.0);
}

float3 SamplePyramidColor(float2 a_uv, float a_mip)
{
	[branch] if (a_mip < 0.5) return TexColor.SampleLevel(LinearClampSampler, a_uv, 0).rgb;
	else if (a_mip < 1.5) return TexGatherColor1.SampleLevel(LinearClampSampler, a_uv, 0).rgb;
	else if (a_mip < 2.5) return TexGatherColor2.SampleLevel(LinearClampSampler, a_uv, 0).rgb;
	else return TexGatherColor3.SampleLevel(LinearClampSampler, a_uv, 0).rgb;
}

float SamplePyramidCoC(float2 a_uv, float a_mip)
{
	[branch] if (a_mip < 0.5) return TexCoCHalf.SampleLevel(LinearClampSampler, a_uv, 0);
	else if (a_mip < 1.5) return TexGatherCoC1.SampleLevel(LinearClampSampler, a_uv, 0);
	else if (a_mip < 2.5) return TexGatherCoC2.SampleLevel(LinearClampSampler, a_uv, 0);
	else return TexGatherCoC3.SampleLevel(LinearClampSampler, a_uv, 0);
}

// Cat's-eye optical vignetting (two-circle lens barrel aperture intersection) + optional vintage Petzval tangential stretch.
float2 ShapeBokehOffset(float2 a_sampleXY, float2 a_uv, float2 a_rotSinCos, out float a_catEyeMask)
{
	float2 rotXY = float2(
		a_sampleXY.x * a_rotSinCos.y - a_sampleXY.y * a_rotSinCos.x,
		a_sampleXY.x * a_rotSinCos.x + a_sampleXY.y * a_rotSinCos.y);

	const float aspect = FullDims.x * FullDims.w;
	const float2 offAxis = (a_uv - 0.5) * float2(aspect, 1.0) * 2.0;

	// Cat's-eye mechanical barrel clipping increases smoothly with off-axis distance.
	a_catEyeMask = 1.0;
	if (Bokeh.x > 1e-3) {
		const float2 barrelShift = offAxis * (Bokeh.x * 0.48);
		const float d = length(rotXY + barrelShift);
		a_catEyeMask = 1.0 - smoothstep(0.86, 1.08, d);
	}

	// Vintage Petzval tangential swirl stretches off-axis bokeh along the tangent direction.
	if (Bokeh.y > 1e-3) {
		const float rLen = length(offAxis);
		if (rLen > 1e-4) {
			const float2 radial = offAxis / rLen;
			const float2 tangent = float2(-radial.y, radial.x);
			const float rComp = dot(rotXY, radial);
			const float tComp = dot(rotXY, tangent);
			const float swirl = saturate(rLen * 0.7) * Bokeh.y;
			rotXY = radial * (rComp * (1.0 - 0.42 * swirl)) + tangent * (tComp * (1.0 + 0.55 * swirl));
		}
	}

	return rotXY;
}

// Pass 6: Half-resolution far-field adaptive polygonal bokeh gather with group-uniform tile early-out.
[numthreads(8, 8, 1)] void CS_FarGather(uint2 a_tid : SV_DispatchThreadID, uint2 a_gid : SV_GroupID) {
	const uint2 halfDims = uint2(HalfDims.xy);
	if (any(a_tid >= halfDims))
		return;

	const float4 center = TexColor.Load(int3(a_tid, 0));
	const uint2 tileIdx = min(a_gid, uint2(TileAndAllocDims.xy) - 1u);
	const float4 tile = TexTileCoC.Load(int3(tileIdx, 0));
	const float onePxCoC = FullDims.z;
	// Group-uniform early-out: skip entire 16x16 in-focus tiles at zero gather cost!
	if (tile.y < onePxCoC || Blur.x <= 1e-4) {
		RWColorOut[a_tid] = center;
		return;
	}

	const float centerCoC = TexCoCHalf.Load(int3(a_tid, 0));
	if (centerCoC < onePxCoC) {
		RWColorOut[a_tid] = center;
		return;
	}

	const float2 uv = (float2(a_tid) + 0.5) * HalfDims.zw;
	const float kernelPx = centerCoC * Blur.x * FullDims.x;
	const float mip = SelectGatherMip(kernelPx);
	const float footprintPx = exp2(mip + 1.0);
	// Per-pixel IGN rotational & radial dithering eliminates concentric-ring banding / vertical stripes
	// near sharp silhouettes, then CS_PostFilter's 3x3 tent resolves it into smooth bokeh.
	const float ign0 = DofIGN(a_tid);
	const float ign1 = DofIGN(a_tid + uint2(17u, 31u));
	const float jitterAngle = (ign0 - 0.5) * (6.2831853 / (float(DOF_RING_COUNT) * 4.0));
	const float jitterRadius = lerp(0.90, 1.10, ign1);
	float2 rotSC;
	sincos(-Bokeh.w + jitterAngle, rotSC.x, rotSC.y);

	float3 colSum = center.rgb * 0.5;
	float wSum = 0.5;

	for (uint i = 0u; i < DOF_SAMPLE_COUNT; ++i) {
		const float4 s = BokehSamples[i];
		float catEye = 1.0;
		const float2 offset = ShapeBokehOffset(-s.xy * (DOF_RING_SCALE * jitterRadius), uv, rotSC, catEye);
		if (catEye <= 1e-3)
			continue;
		const float ringDistPx = s.w * DOF_RING_SCALE * jitterRadius * kernelPx;
		const float2 tapUV = uv + offset * kernelPx * FullDims.zw;
		const float tapCoC = SamplePyramidCoC(tapUV, mip);
		if (tapCoC <= 0.0)
			continue;
		const float tapRadiusPx = tapCoC * Blur.x * FullDims.x;
		// Smooth CoC intersection test prevents sharp foreground objects from bleeding into blurred background.
		const float intersect = saturate((tapRadiusPx - ringDistPx) / footprintPx + 0.5);
		// Attenuate taps with smaller CoC (closer to the sharp foreground plane) rather than amplifying them,
		// eliminating silhouette ringing and bright/dark stripes along foreground boundaries.
		const float cocRatio = tapCoC / max(centerCoC, 1e-4);
		const float depthBias = smoothstep(0.15, 0.85, cocRatio);
		const float w = intersect * s.z * DOF_RING_SCALE * catEye * depthBias;
		if (w > 1e-4) {
			colSum += SamplePyramidColor(tapUV, mip) * w;
			wSum += w;
		}
	}

	RWColorOut[a_tid] = float4(colSum / max(wSum, 1e-4), 1.0);
}

	// Pass 7: Half-resolution near-field adaptive polygonal gather (foreground bleed over background).
	[numthreads(8, 8, 1)] void CS_NearGather(uint2 a_tid : SV_DispatchThreadID, uint2 a_gid : SV_GroupID)
{
	const uint2 halfDims = uint2(HalfDims.xy);
	if (any(a_tid >= halfDims))
		return;

	const float4 center = TexColor.Load(int3(a_tid, 0));
	const uint2 tileIdx = min(a_gid, uint2(TileAndAllocDims.xy) - 1u);
	const float4 tile = TexTileCoC.Load(int3(tileIdx, 0));
	if (tile.z <= 1.0 || Blur.y <= 1e-4) {
		RWColorOut[a_tid] = float4(center.rgb, 0.0);
		return;
	}

	const float2 uv = (float2(a_tid) + 0.5) * HalfDims.zw;
	const float centerCoC = TexCoCHalf.Load(int3(a_tid, 0));
	const float localNearPx = max(-centerCoC, 0.0) * Blur.y * FullDims.x;
	const float tileNearPx = TexTileCoC.SampleLevel(LinearClampSampler, uv, 0).z;
	const float kernelPx = max(localNearPx, tileNearPx);
	if (kernelPx <= 1.0) {
		RWColorOut[a_tid] = float4(center.rgb, 0.0);
		return;
	}

	const float mip = SelectGatherMip(kernelPx);
	const float ign0 = DofIGN(a_tid + uint2(7u, 13u));
	const float ign1 = DofIGN(a_tid + uint2(23u, 5u));
	const float jitterAngle = (ign0 - 0.5) * (6.2831853 / (float(DOF_RING_COUNT) * 4.0));
	const float jitterRadius = lerp(0.92, 1.08, ign1);
	float2 rotSC;
	sincos(-Bokeh.w + jitterAngle, rotSC.x, rotSC.y);

	float3 colSum = center.rgb * 0.5;
	float wSum = 0.5;

	for (uint i = 0u; i < DOF_SAMPLE_COUNT; ++i) {
		const float4 s = BokehSamples[i];
		float catEye = 1.0;
		const float2 offset = ShapeBokehOffset(-s.xy * (DOF_RING_SCALE * jitterRadius), uv, rotSC, catEye);
		if (catEye <= 1e-3)
			continue;
		const float2 tapUV = uv + offset * kernelPx * FullDims.zw;
		const float w = s.z * DOF_RING_SCALE * catEye;
		colSum += SamplePyramidColor(tapUV, mip) * w;
		wSum += w;
	}

	const float nearCoverage = saturate((kernelPx / max(Blur.y, 0.25)) * ((centerCoC <= 0.0) ? 1.5 : 0.85) / kNearFullOpacityPx);
	RWColorOut[a_tid] = float4(colSum / max(wSum, 1e-4), nearCoverage);
}

// Pass 8: 3x3 tent smoothing filter at half resolution (Jimenez 2014 / KinoBokeh).
[numthreads(8, 8, 1)] void CS_PostFilter(uint2 a_tid : SV_DispatchThreadID) {
	const uint2 halfDims = uint2(HalfDims.xy);
	if (any(a_tid >= halfDims))
		return;

	const float2 uv = (float2(a_tid) + 0.5) * HalfDims.zw;
	const float2 px = HalfDims.zw;
	float4 sum = 0.0;
	[unroll] for (int y = -1; y <= 1; ++y)
	{
		[unroll] for (int x = -1; x <= 1; ++x)
		{
			const float w = float(1 << ((!x) + (!y))) * 0.0625;
			sum += TexColor.SampleLevel(LinearClampSampler, uv + float2(x, y) * px, 0) * w;
		}
	}
	RWColorOut[a_tid] = sum;
}

	// Pass 9: Full-resolution linear HDR combine (in-focus sharp + far bokeh + near foreground bleed).
	[numthreads(8, 8, 1)] void CS_Combiner(uint2 a_tid : SV_DispatchThreadID)
{
	const uint2 fullDims = uint2(FullDims.xy);
	if (any(a_tid >= fullDims))
		return;

	const float2 activeUV = (float2(a_tid) + 0.5) * FullDims.zw;
	const float3 sharpHDR = TexColor.Load(int3(a_tid, 0)).rgb;

	// Live split-screen compare: left side stays strictly unmodified baseline.
	if (Control.y > 0.5 && Control.x > 0.0 && activeUV.x < Control.x) {
		RWColorOut[a_tid] = float4(sharpHDR, 1.0);
		return;
	}

	// Pass Pip-Boy screen pixels through untouched.
	const float2 allocUV = ActiveToAllocUV(activeUV);
	const float matClass = TexMaterialClass.SampleLevel(LinearClampSampler, allocUV, 0).w;
	if (abs(matClass * 255.0 - kPipboyClass) < 0.25) {
		RWColorOut[a_tid] = float4(sharpHDR, 1.0);
		return;
	}

	const float coc = TexCoCFull.Load(int3(a_tid, 0));
	const float farPx = max(coc, 0.0) * Blur.x * FullDims.x;
	const float farBlend = smoothstep(0.5, 2.5, farPx);

	const float3 farHDR = ExpandHDR(TexFarBlur.SampleLevel(LinearClampSampler, activeUV, 0).rgb);
	const float4 nearSample = TexNearBlur.SampleLevel(LinearClampSampler, activeUV, 0);
	const float3 nearHDR = ExpandHDR(nearSample.rgb);

	float3 result = lerp(sharpHDR, farHDR, farBlend);
	result = lerp(result, nearHDR, saturate(nearSample.a));
	RWColorOut[a_tid] = float4(max(result, 0.0), 1.0);
}
