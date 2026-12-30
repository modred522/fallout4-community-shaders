// Skin transmission from one FO4 focus shadow map (a per-actor sun shadow that reuses the cascade array), run right after
// that map renders. Light that reaches a skin pixel through the skin is summed over nearby entry points on the sunward
// side, each found by projecting the pixel, moved slightly inside, into the map:
//  - a kernel a few millimetres wide (the lateral spread of transmitted light), so the result does not depend on the
//    map's resolution, with each tap bilinear over four texels so texel edges never show;
//  - a texel whose occluder lies in front of the receiver is an entry point; its path length is receiver minus occluder
//    depth, and the Burley transmission profile (Christensen and Burley 2015) of that length times the cosine of the
//    entry surface (from the map's depth slope: grazing entry admits little light, which keeps the terminator clean);
//  - a texel with nothing in front contributes nothing, so silhouettes fall off instead of reading as thin, and a path
//    under a couple of millimetres fades in (it is the receiver's own lit surface, and a hit that jumped straight to full
//    transmittance would show every texel edge as a step);
//  - a texel on the receiver's own surface plane (the skin beside it, lit just past its shadow edge) is not an entry
//    point either: light entering there scatters sideways, which the screen-space blur already carries;
//  - only skin whose own surface lies in the actor's shadow in that map receives it: the map holds the actual geometry,
//    while the shading normal (low-poly mesh plus normal map) can face away up to a centimetre before the geometry stops
//    seeing the sun, which would add a second dose of light along the terminator. The test's tolerance grows with the
//    surface's slope, so grazing skin at the terminator counts as lit; a mild N.L ramp on a normal averaged over a few
//    millimetres backs it up;
//  - the entry point is tested against the sun cascade copied before the focus maps overwrote it (focus maps hold only
//    actors), so skin in a building's shade does not glow.
// The result is RGB transmittance relative to a sun-facing surface; the maximum over every focus map is kept.
#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "FO4/Depth.hlsli"
#include "FO4/GBuffer.hlsli"

cbuffer ThicknessCB : register(b0)
{
	// Engine row-vector matrices: (absolute world position, 1) to full-texture UV and forward depth.
	column_major float4x4 WorldToShadow;
	column_major float4x4 EnvWorldToShadow;
	float4 ShadowParams;     // x array slice, y game units per depth unit, z receiver inset (units), w kernel radius (texels)
	float4 ViewportUV;       // the map's sub-rect, top-down: min u, max u, min v, max v
	float4 LightDir;         // xyz unit vector toward the sun, w game units per focus texel
	float4 ScatterDistance;  // rgb Burley scattering distance per unit of measured path (units), w normal smoothing radius (units)
	float4 EnvParams;        // xy copy origin in cascade texels, z 1 when the copy is valid, w occluder bias (depth units)
	float4 EnvSize;          // xy cascade size, zw copy size (texels)
	float4 EnvLift;          // x lift of the entry point toward the sun (units), y diagnostics (1: path mm / 20, entry cosine, visibility)
	uint2 Origin;
	uint2 ShadowSize;
};

Texture2D<float2> Normal : register(t0);
Texture2D<float4> Material : register(t1);
Texture2D<float> RawDepth : register(t2);
Texture2DArray<float> ShadowMap : register(t3);
Texture2D<float> EnvShadow : register(t4);
Texture2D<float4> Albedo : register(t5);

// rgb transmittance, a 1 where a focus map covers the pixel.
RWTexture2D<float4> Transmission : register(u0);

static const uint kTaps = 16;

bool IsSkinPixel(int2 a_pixel)
{
	// FO4: class 5 is skin.
	return abs(Material[a_pixel].w * 255.0 - 5.0) < 0.25;
}

// Normal averaged over a few millimetres on screen: keeps the shape, drops pores and normal-map detail.
float3 SmoothedViewNormal(int2 a_pixel, float a_distance)
{
	const float pixelsPerUnit = 0.5 * SharedData::BufferDim.y * FrameBuffer::DynamicResolutionParams1.y * abs(FrameBuffer::CameraProj[1][1]) / max(a_distance, 1.0);
	const int stride = clamp((int)round(ScatterDistance.w * pixelsPerUnit), 1, 24);
	const int2 limit = max(int2(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy), int2(1, 1)) - 1;
	float3 sum = 0.0;
	[unroll] for (int y = -1; y <= 1; ++y)
	{
		[unroll] for (int x = -1; x <= 1; ++x)
		{
			const int2 tap = clamp(a_pixel + int2(x, y) * stride, 0, limit);
			if (IsSkinPixel(tap))
				sum += FO4GBuffer::DecodeViewNormal(Normal[tap]);
		}
	}
	return normalize(sum);
}

// Burley's transmission through a slab: the fraction of diffused light travelling farther than the path.
float3 BurleyTransmission(float3 a_scaled)
{
	return 0.25 * (exp(-a_scaled) + 3.0 * exp(-a_scaled * (1.0 / 3.0)));
}

// A path of length a_units (game units) through the skin: Burley transmittance, faded in from 0.5 to 2 mm.
float3 PathTransmission(float a_units, float3 a_perUnit)
{
	return BurleyTransmission(a_units * a_perUnit) * smoothstep(0.035, 0.14, a_units);
}

// One axis of the entry surface's slope (game units of depth per unit across) from the quad's two texel pairs. A pair with
// one texel inside the map's silhouette and one outside straddles the edge of the actor as the sun sees it, where the
// entry surface is seen edge-on (past the terminator, at a helix rim): that axis counts as steep. Between two valid
// pairs a far steeper one is a depth jump between surfaces and gives way to the other.
float AxisSlope(float a_first, bool a_first0, bool a_first1, float a_second, bool a_second0, bool a_second1, float a_blend, float a_scale)
{
	if (a_first0 != a_first1 || a_second0 != a_second1)
		return 20.0;
	const bool firstValid = a_first0 && a_first1, secondValid = a_second0 && a_second1;
	float slope = 0.0;
	if (firstValid && secondValid) {
		const float small = min(abs(a_first), abs(a_second));
		const float large = max(abs(a_first), abs(a_second));
		slope = large > 3.0 * small + 1e-5 ? small : lerp(abs(a_first), abs(a_second), a_blend);
	} else if (firstValid || secondValid) {
		slope = abs(firstValid ? a_first : a_second);
	}
	return slope * a_scale;
}

float ShadowTexel(int2 a_texel, int2 a_lo, int2 a_hi)
{
	return ShadowMap.Load(int4(clamp(a_texel, a_lo, a_hi), (int)ShadowParams.x, 0));
}

// Fraction of the sun the entry point receives from the environment (2x2 bilinear comparisons at four offsets).
float EnvironmentVisibility(float3 a_entryWS)
{
	if (!(EnvParams.z > 0.5))
		return 1.0;
	const float3 env = mul(EnvWorldToShadow, float4(a_entryWS, 1.0)).xyz;
	const float2 texel = env.xy * EnvSize.xy - EnvParams.xy - 0.5;
	if (any(texel < 1.0) || any(texel > EnvSize.zw - 2.0))
		return 1.0;
	const float reference = env.z - EnvParams.w;
	float visibility = 0.0;
	[unroll] for (int i = 0; i < 4; ++i)
	{
		const float2 q = texel + float2((i & 1) ? 0.6 : -0.6, (i & 2) ? 0.6 : -0.6);
		const int2 b = (int2)floor(q);
		const float2 f = q - b;
		const float l00 = EnvShadow.Load(int3(b, 0)) >= reference ? 1.0 : 0.0;
		const float l10 = EnvShadow.Load(int3(b + int2(1, 0), 0)) >= reference ? 1.0 : 0.0;
		const float l01 = EnvShadow.Load(int3(b + int2(0, 1), 0)) >= reference ? 1.0 : 0.0;
		const float l11 = EnvShadow.Load(int3(b + int2(1, 1), 0)) >= reference ? 1.0 : 0.0;
		visibility += lerp(lerp(l00, l10, f.x), lerp(l01, l11, f.x), f.y);
	}
	return visibility * 0.25;
}

// Fraction of the receiver's own surface in the actor's shadow: four bilinear comparisons around its projection, with a
// tolerance of a millimetre plus one texel of the surface's own depth change.
float SelfShadow(float3 a_surface, int2 a_lo, int2 a_hi, float a_slopeScale)
{
	const float2 texel = a_surface.xy * ShadowSize - 0.5;
	float shadowed = 0.0;
	[unroll] for (int i = 0; i < 4; ++i)
	{
		const float2 q = texel + float2((i & 1) ? 0.5 : -0.5, (i & 2) ? 0.5 : -0.5);
		const int2 b = (int2)floor(q);
		const float2 f = q - b;
		const float z00 = ShadowTexel(b, a_lo, a_hi), z10 = ShadowTexel(b + int2(1, 0), a_lo, a_hi);
		const float z01 = ShadowTexel(b + int2(0, 1), a_lo, a_hi), z11 = ShadowTexel(b + int2(1, 1), a_lo, a_hi);
		// The surface itself: texels within a few centimetres in front count as hits for the slope.
		const float near = a_surface.z + 0.002;
		const bool h00 = z00 < near, h10 = z10 < near, h01 = z01 < near, h11 = z11 < near;
		const float gx = AxisSlope(z10 - z00, h00, h10, z11 - z01, h01, h11, f.y, a_slopeScale);
		const float gy = AxisSlope(z01 - z00, h00, h01, z11 - z10, h10, h11, f.x, a_slopeScale);
		const float tolerance = (0.07 + LightDir.w * sqrt(gx * gx + gy * gy)) / ShadowParams.y;
		const float reference = a_surface.z - tolerance;
		const float s00 = z00 < reference ? 1.0 : 0.0, s10 = z10 < reference ? 1.0 : 0.0;
		const float s01 = z01 < reference ? 1.0 : 0.0, s11 = z11 < reference ? 1.0 : 0.0;
		shadowed += lerp(lerp(s00, s10, f.x), lerp(s01, s11, f.x), f.y);
	}
	return shadowed * 0.25;
}

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	const int2 pixel = int2(id + Origin);
	const int2 renderDim = max(int2(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy), int2(1, 1));
	if (any(pixel >= renderDim) || !IsSkinPixel(pixel) || FO4Depth::IsFirstPerson(RawDepth[pixel]))
		return;
	// FO4: pixels are dynamic-resolution texels; shared depth takes unadjusted UVs.
	const float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition((pixel + 0.5) * SharedData::BufferDim.zw);
	const float depth = SharedData::GetDepth(uv);
	if (depth >= 1.0)
		return;
	const float4 view = mul(FrameBuffer::CameraProjInverse, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), depth, 1.0));
	const float3 viewPosition = view.xyz / view.w;
	const float3 normalWS = normalize(FrameBuffer::ViewToWorld(SmoothedViewNormal(pixel, length(viewPosition)), false));
	const float3 surfaceWS = FrameBuffer::ViewToWorld(viewPosition) + FrameBuffer::CameraPosAdjust.xyz;
	const float3 receiverWS = surfaceWS - normalWS * ShadowParams.z;
	const float3 shadow = mul(WorldToShadow, float4(receiverWS, 1.0)).xyz;
	if (shadow.x <= ViewportUV.x || shadow.x >= ViewportUV.y || shadow.y <= ViewportUV.z || shadow.y >= ViewportUV.w)
		return;
	const float4 previous = Transmission[pixel];
	const int2 lo = int2(ViewportUV.xz * ShadowSize);
	const int2 hi = int2(ViewportUV.yw * ShadowSize) - 1;
	const float slopeScale = ShadowParams.y / LightDir.w;
	// Only skin in the actor's own shadow (geometric), and not facing the light (0 from N.L 0.1, full by -0.2).
	const float3 surfaceShadow = mul(WorldToShadow, float4(surfaceWS, 1.0)).xyz;
	const float selfShadow = SelfShadow(surfaceShadow, lo, hi, slopeScale);
	const float exitWeight = selfShadow * smoothstep(0.0, 0.3, 0.1 - dot(normalWS, LightDir.xyz));
	if (!(exitWeight > 0.0)) {
		Transmission[pixel] = EnvLift.y > 0.5 ? float4(0.0, 0.0, 0.0, 1.0) : float4(previous.rgb, 1.0);
		return;
	}

	// Burley's perpendicular scaling from the skin's albedo, per channel.
	const float3 albedo = pow(saturate(Albedo[pixel].rgb), 2.2);
	const float3 bend = abs(albedo - 0.8);
	const float3 perUnit = (1.85 - albedo + 7.0 * bend * bend * bend) / ScatterDistance.rgb;

	const float2 centre = shadow.xy * ShadowSize;
	const float receiver = shadow.z;
	// The receiver's surface plane in the map: depth change per texel along u and v, from the smoothed normal and the
	// matrix rows (u, v, depth per world unit). Solving [u; v; n] dw = (du, dv, 0) gives the depth change z . dw.
	const float3 rowU = WorldToShadow[0].xyz, rowV = WorldToShadow[1].xyz, rowZ = WorldToShadow[2].xyz;
	const float3 vxn = cross(rowV, normalWS), nxu = cross(normalWS, rowU);
	const float determinant = dot(rowU, vxn);
	float2 planeSlope = abs(determinant) > 1e-12 ? float2(dot(rowZ, vxn), dot(rowZ, nxu)) / (determinant * float2(ShadowSize)) : 0.0;
	// At most a slope of 20 (grazing): beyond that the plane says nothing useful.
	const float maxSlope = 20.0 / slopeScale;
	planeSlope = clamp(planeSlope, -maxSlope, maxSlope);
	const float2 surfaceTexel = surfaceShadow.xy * ShadowSize;
	const float ownTolerance = (0.1 + LightDir.w * length(planeSlope) * slopeScale) / ShadowParams.y;
	float3 sum = 0.0;
	float weightSum = 0.0, pathSum = 0.0, pathWeight = 0.0, cosineSum = 0.0;
	[unroll] for (uint k = 0; k < kTaps; ++k)
	{
		// Vogel spiral over the unit disk, Gaussian weights.
		const float radius = sqrt((k + 0.5) / kTaps);
		const float angle = k * 2.3999632;
		const float2 q = centre + float2(cos(angle), sin(angle)) * (radius * ShadowParams.w) - 0.5;
		const int2 b = (int2)floor(q);
		const float2 f = q - b;
		const float z00 = ShadowTexel(b, lo, hi), z10 = ShadowTexel(b + int2(1, 0), lo, hi);
		const float z01 = ShadowTexel(b + int2(0, 1), lo, hi), z11 = ShadowTexel(b + int2(1, 1), lo, hi);
		// In front of the receiver's own plane by more than the tolerance: a separate surface the light crossed.
		const float plane00 = surfaceShadow.z + dot(planeSlope, b + 0.5 - surfaceTexel) - ownTolerance;
		const bool h00 = z00 < min(receiver, plane00);
		const bool h10 = z10 < min(receiver, plane00 + planeSlope.x);
		const bool h01 = z01 < min(receiver, plane00 + planeSlope.y);
		const bool h11 = z11 < min(receiver, plane00 + planeSlope.x + planeSlope.y);
		const float d00 = (receiver - z00) * ShadowParams.y, d10 = (receiver - z10) * ShadowParams.y;
		const float d01 = (receiver - z01) * ShadowParams.y, d11 = (receiver - z11) * ShadowParams.y;
		const float3 t00 = h00 ? PathTransmission(d00, perUnit) : 0.0;
		const float3 t10 = h10 ? PathTransmission(d10, perUnit) : 0.0;
		const float3 t01 = h01 ? PathTransmission(d01, perUnit) : 0.0;
		const float3 t11 = h11 ? PathTransmission(d11, perUnit) : 0.0;
		const float3 transmitted = lerp(lerp(t00, t10, f.x), lerp(t01, t11, f.x), f.y);
		const float gx = AxisSlope(z10 - z00, h00, h10, z11 - z01, h01, h11, f.y, slopeScale);
		const float gy = AxisSlope(z01 - z00, h00, h01, z11 - z10, h10, h11, f.x, slopeScale);
		const float entryCosine = rsqrt(1.0 + gx * gx + gy * gy);
		const float weight = exp(-2.0 * radius * radius);
		sum += weight * entryCosine * transmitted;
		cosineSum += weight * entryCosine;
		weightSum += weight;
		const float hits = (h00 ? 1.0 : 0.0) + (h10 ? 1.0 : 0.0) + (h01 ? 1.0 : 0.0) + (h11 ? 1.0 : 0.0);
		pathSum += weight * ((h00 ? d00 : 0.0) + (h10 ? d10 : 0.0) + (h01 ? d01 : 0.0) + (h11 ? d11 : 0.0));
		pathWeight += weight * hits;
	}
	float visibility = 1.0;
	if (pathWeight > 0.0)
		visibility = EnvironmentVisibility(receiverWS + LightDir.xyz * (pathSum / pathWeight + EnvLift.x));
	const float3 transmittance = sum / weightSum * (visibility * exitWeight);
	if (EnvLift.y > 0.5) {
		// Diagnostics: r path length (mm / 20), g mean entry cosine, b self-shadow times environment visibility.
		const float path = pathWeight > 0.0 ? pathSum / pathWeight * 14.28 : 99.0;
		Transmission[pixel] = float4(saturate(path / 20.0), cosineSum / weightSum, selfShadow * visibility, 1.0);
		return;
	}
	Transmission[pixel] = float4(max(previous.rgb, transmittance), 1.0);
}
