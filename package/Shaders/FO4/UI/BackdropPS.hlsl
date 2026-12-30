// The panel's backdrop and the small plates: the scene behind them, out of focus and in the dark. Across the backdrop's
// inner edge the scene first comes back into focus and only then into the light, so no smear shows beside the panel.
// The sharp part of the scene is never drawn: alpha says how much of it is covered, and the rest shows through, whether it
// is in the target already or an upscaler adds it later. Works on display values, as the interface does.

cbuffer LookCB : register(b0)
{
	float4 Axis;  // distance from the docked edge in panel units = dot(pixel, Axis.xy) + Axis.z
	float3 Ink;   // what the scene sinks into
	float Tint;   // how far it sinks behind the text
	float2 InvScreen;
	float PixelsPerUnit;  // panel units are pixels at 1080p and the standard interface size
	float Focus;          // the blur's standard deviation behind the text, in panel units
	float Reach;          // where the content ends; 0 for a plate, which is even throughout
	float Key;            // the soft light from above
	float2 CropOrigin;    // top-left pixel origin of the cropped blur pyramid
};

Texture2D<float3> Blurred : register(t0);
SamplerState LinearClamp : register(s1);

struct Input
{
	float4 position: SV_POSITION;
	float4 color: COLOR0;
	float2 uv: TEXCOORD0;
};

// A blurred level's standard deviation is about nine tenths of its texel; the first level's texel is four pixels.
static const float kFirstLevel = 3.6;

float Ease(float t)
{
	t = saturate(t);
	return t * t * (3.0 - 2.0 * t);
}

// Cubic B-spline through four bilinear taps, which hides the texels of the small levels.
float3 SampleLevel(float2 uv, uint level)
{
	float2 size;
	float levels;
	Blurred.GetDimensions(level, size.x, size.y, levels);
	const float2 at = uv * size - 0.5;
	const float2 cell = floor(at);
	const float2 f = at - cell;
	const float2 r = 1.0 - f;
	const float2 w0 = r * r * r / 6.0;
	const float2 w1 = (4.0 - 6.0 * f * f + 3.0 * f * f * f) / 6.0;
	const float2 w3 = f * f * f / 6.0;
	const float2 g0 = w0 + w1;
	const float2 g1 = 1.0 - g0;
	const float2 lo = (cell - 0.5 + w1 / g0) / size;
	const float2 hi = (cell + 1.5 + w3 / g1) / size;
	return g0.y * (g0.x * Blurred.SampleLevel(LinearClamp, lo, level) + g1.x * Blurred.SampleLevel(LinearClamp, float2(hi.x, lo.y), level)) +
	       g1.y * (g0.x * Blurred.SampleLevel(LinearClamp, float2(lo.x, hi.y), level) + g1.x * Blurred.SampleLevel(LinearClamp, hi, level));
}

float Noise(float2 cell)
{
	float3 p = frac(float3(cell.xyx) * 0.1031);
	p += dot(p, p.yzx + 33.33);
	return frac((p.x + p.y) * p.z);
}

// Two throws added up: around zero, up to one either way, mostly small.
float Grain(float2 cell)
{
	return Noise(cell) + Noise(cell + 171.0) - 1.0;
}

float4 main(Input input) : SV_Target
{
	const float2 pixel = input.position.xy;
	float tint = Tint;
	float sigma = Focus * PixelsPerUnit;
	float light = 0.0;
	if (Reach > 0.0) {
		const float across = dot(pixel, Axis.xy) + Axis.z;
		const float at = across / Reach;
		tint *= 1.0 - Ease(pow(saturate((at - 0.60) / 0.90), 1.35));
		const float blur = 1.0 - Ease((at - 0.42) / 0.68);
		sigma *= blur * blur;
		light = Key * saturate(1.0 - length(float2((at - 0.37) / 0.90, (pixel.y / PixelsPerUnit + 120.0) / 434.0)));
	}

	const float blurred = saturate(sigma / kFirstLevel);
	float3 color = 0.0;
	if (blurred > 0.0) {
		uint2 size;
		uint levels;
		Blurred.GetDimensions(0, size.x, size.y, levels);
		const float level = clamp(log2(sigma / kFirstLevel), 0.0, levels - 1.0);
		const uint lower = uint(level);
		const float2 blurUv = saturate((pixel - CropOrigin) * InvScreen);
		float3 soft = SampleLevel(blurUv, lower);
		if (level > lower)
			soft = lerp(soft, SampleLevel(blurUv, lower + 1), level - lower);
		// The dark takes the color out of what is left of the scene; this gives some back.
		soft = max(lerp(dot(soft, float3(0.2126, 0.7152, 0.0722)).xxx, soft, 1.3), 0.0);
		color = soft * blurred;
	}

	// Our share of the pixel; the scene keeps the rest.
	color = lerp(color, Ink, tint);
	color = lerp(color, float3(1.0, 0.925, 0.81), light);
	float covered = 1.0 - (1.0 - blurred) * (1.0 - tint) * (1.0 - light);
	const float2 cell = floor(pixel / max(1.0, round(PixelsPerUnit)));
	color += Grain(cell) * 0.008 * tint;
	// The target rounds both to eight bits, which would show as fine stripes along the gradient; one step of noise hides it.
	color = max(color + Grain(pixel + 57.0) / 255.0, 0.0);
	covered = saturate(covered + Grain(pixel + 311.0) / 255.0);
	return float4(color / max(covered, 1e-4), covered * input.color.a);
}
