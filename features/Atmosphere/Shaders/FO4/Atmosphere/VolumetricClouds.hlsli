#ifndef FO4_ATMOSPHERE_VOLUMETRIC_CLOUDS_HLSLI
#define FO4_ATMOSPHERE_VOLUMETRIC_CLOUDS_HLSLI

// Volumetric clouds: a 2.5D layer in the manner of Horizon Zero Dawn and Nubis (Schneider 2015, 2017, 2022). A tiling
// world-anchored weather map gives each column a cloud field and a cloud type; the weather's coverage thresholds the
// field, a vertical profile per type shapes the column, and 3D noise erodes it. Lighting follows Hillaire 2016
// (energy-conserving integration) with the Jendersie and d'Eon 2023 droplet phase function and a two-stream diffusion
// term for the multiply scattered light. Distances are km.

cbuffer VolumetricClouds : register(b0)
{
	// x trace width, y trace height (a ray per 2x2 block of the history), z history width, w history height (pixels).
	float4 CloudViewport;
	// x layer bottom (km above sea level), y layer top, z planet radius (km), w trace distance limit (km).
	float4 CloudShell;
	// x coverage, y cloud type (0 stratus .. 1 cumulus), z extinction (per km at density 1), w weather map extent (km).
	float4 CloudWeather;
	// xy weather map offset (km, wind), zw detail noise offset (km).
	float4 CloudWind;
	// x shape noise period (km), y detail noise period (km), z detail erosion, w frame index.
	float4 CloudNoise;
	// x primary steps, y light samples, z first light step (km), w multiple scattering strength.
	float4 CloudMarch;
	// xyz camera position (km, absolute world), w opacity (weathers that keep their authored sky fade the clouds out).
	float4 CloudCamera;
	// Jendersie and d'Eon phase: x HG g, y Draine g, z Draine alpha, w Draine weight.
	float4 CloudPhase;
	// x ambient scale, y light at the base relative to the top, z pull of the game's 2D layer coverage, w scale of the
	// noise filter's footprint (1: one history pixel).
	float4 CloudLighting;
	// xy this frame's traced texel within each 2x2 block of the history, z 1 while the history is valid, w the shadow
	// map's first row.
	float4 CloudTemporal;
	// The world shadow map: xy origin (km, absolute world), z extent (km); w the cloud cube's face this frame.
	float4 CloudShadowMapView;
	// Cloud bodies: x blend from the smooth coverage field to the cell map, y the coverage inside a body (fair weather),
	// z the tops' scale, w the time of day's convection (0.35 at night, 1 in the afternoon).
	float4 CloudShape;
	// Cloud types: x the fragments between the bodies (scale of the fair-weather field's coverage there), y the types'
	// own profiles and shaping (0: the cumulus and stratocumulus profiles alone); the temporal filter: z the history's
	// share at a traced texel; w the share of the optical depth the beam that lights the scene crosses (the phase
	// function's share outside its forward peak, CloudPhase.w: the peak lights with the beam).
	float4 CloudTypes;
	// The sheets' photographs: y the altocumulus photograph (array slice), w how much of the photographs' own shading lies
	// over the lighting; x and z free (W2's altocumulus and cirrus shares, gone in W3's switch-over).
	float4 CloudHigh;
	// The edges' detail and the light's: x 1 cuts the cumulus from HDRP's Perlin-Worley noise (W4.A1, CloudShapeNoise;
	// 0 HZD's construction), y 1 takes the low coverage as the cloud fraction from above (W4.A2, CloudCoverageFraction),
	// z the swirl of the detail noise's samples (km), w the light's deep share (Nubis 2017's
	// attenuation clamp).
	float4 CloudDetail;
	// The clouds' shading: x the sky light's occlusion by the cloud above a point (0: by height only), y the ground's albedo
	// lighting the bases from below, z 1 takes the outline from the 3D noise alone (W4 restart R2, CloudNoiseOutline), w
	// the diffused light's build-up below a lit surface (HZD's powder).
	float4 CloudShade;
	// More detail: x the edge noise's finer octave (a third of its tile) mixed into the erosion, y the cheap samples' share
	// of the edge noise's mean erosion, z the development view (1 the optical depth toward the light, 2 the light alone,
	// 3 the sky light alone, 4 the opacity), w the share of the sky light on a surface facing back along the view over the sphere's mean.
	float4 CloudDetail2;
	// x the edge sharpness (the ramp from clear to opaque narrowed up to tenfold), y how far the diffused light deep in a
	// cloud turns to the sky light's colour, z 1 erodes in the noise's units with the density raised to 0.27 (W4.A4,
	// CloudEdgeErosion), w the surfaces' shadows down to the horizon (while the model lights the ground, W3.4).
	float4 CloudDetail3;
	// The middle and high clouds by genus (weather framework W3.6; CloudTraceCS.hlsl HighLayer), each
	// genus's share of the sky and its optical depth where thickest: x, y altocumulus, z, w altostratus.
	float4 CloudMiddleGenera;
	// x, y cirrus, z, w cirrostratus.
	float4 CloudHighGenera;
	// x, y cirrocumulus; w 1 while the sheets draw, which then pass the light to what lies below them (the shadows, the
	// volumetric clouds, the middle sheet, the sky's ambient); z free.
	float4 CloudUpperGenera;
	// The high sheet's ice (weather framework W3.6 step 3b): x, y, z the pristine crystals' share of the scattering for
	// cirrus, cirrostratus and cirrocumulus (the description's HighPristineCrystals); w free.
	float4 CloudIceGenera;
	// The low clouds by their description (weather framework W4, review switches): the stratocumulus elements (W4.3,
	// Elements): x the element map's tile per km of the world (0: none), y how many times longer than wide they stretch
	// along the wind (rolls), zw where the wind blows to (a unit vector in world x and y).
	float4 CloudLowGenera;
	// What the precipitation does to the base (weather framework W4.4, PrecipitationClouds; CloudDeck.h PrecipitationBase),
	// x the deck's base ramp in the layer's height fraction (0: a twentieth of the layer), y how far below the base the
	// ragged fragments' band reaches (km; 0: none), z their coverage; w 1 takes HDRP Cloudy's density curve as the cumulus
	// profile (W4 restart R3, CloudDensityCurve).
	float4 CloudPrecipitation;
};

// The noise and weather textures tile: a wrapping sampler.
Texture3D<float4> CloudShapeNoise : register(t0);
Texture3D<float4> CloudDetailNoise : register(t1);
Texture2D<float4> CloudWeatherMap : register(t2);
// The cloud bodies' heights: R base offset, G convective strength, B the cloud's size; A the stratocumulus elements
// (CloudNoiseCS.hlsl CS_CloudWeatherMap).
Texture2D<float4> CloudProfileMap : register(t10);
// HDRP's Perlin-Worley shape noise (CloudNoiseCS.hlsl CS_CloudBillowNoise; W4.A1, CloudShapeNoise).
Texture3D<float> CloudBillowNoise : register(t14);
// HDRP's Perlin erosion noise (CloudNoiseCS.hlsl CS_CloudErosionNoise; W4 restart, CloudHdrpReplica).
Texture3D<float> CloudErosionNoise : register(t15);
SamplerState CloudWrapSampler : register(s0);

namespace Clouds
{
	static const float PI = 3.14159265;
	// The noise textures' sizes (VolumetricClouds.h kShapeSize, kDetailSize).
	static const float kShapeSize = 128.0, kDetailSize = 64.0;
	// The shape noise's frequency on the cloud bodies, relative to its period.
	static const float kBodyShapeScale = 3.0;
	// The share of the sky the bodies' cells take: 1 - (1 - c)^5, none at no coverage, about 0.83 for fair weather (0.3)
	// and 0.92 when cloudy (0.4), so broken cloud keeps its gaps; the shape noise's erosion leaves well under half of it.
	float BodyShare(float a_coverage)
	{
		const float clear = 1.0 - saturate(a_coverage);
		return 1.0 - clear * clear * clear * clear * clear;
	}
	// The cloud bodies' layer: from the shell's bottom up to this many km (bases up to 0.5 km up, towers to about 5.5 km
	// deep), each body within its own base and top (the vertical profile method of Nubis, Schneider 2022).
	static const float kBodyLayerHeight = 6.0;

	// The bottom of the layer the trace marches (km above sea level): the fragments' band under a precipitating base (W4.4).
	float LayerBottom()
	{
		return CloudShell.x - CloudPrecipitation.y;
	}

	// The top of the layer the trace marches (km above sea level).
	float LayerTop()
	{
		return CloudShape.x > 0.5 ? max(CloudShell.y, CloudShell.x + kBodyLayerHeight) : CloudShell.y;
	}
	// This frame's coverage (the weather's, steered by the game's 2D layers); the trace sets it once per thread.
	static float g_coverage = 0.0;

	float Remap(float a_value, float a_low, float a_high, float a_newLow, float a_newHigh)
	{
		return a_newLow + (a_value - a_low) / max(a_high - a_low, 1e-5) * (a_newHigh - a_newLow);
	}

	// Ray against a sphere centred at the planet's centre: the distances to its entry and exit (negative: none).
	float2 Sphere(float3 a_origin, float3 a_dir, float a_radius)
	{
		const float b = dot(a_origin, a_dir);
		const float c = dot(a_origin, a_origin) - a_radius * a_radius;
		const float d = b * b - c;
		if (d < 0.0)
			return float2(-1.0, -1.0);
		const float s = sqrt(d);
		return float2(-b - s, -b + s);
	}

	// The vertical profile of a cloud type over the layer's height fraction (HZD's density height gradients):
	// stratus a thin low sheet, stratocumulus a deeper band, cumulus a tall tower with a flat base.
	// a_hdrpCumulus (W4 restart R3, CloudDensityCurve) takes HDRP Cloudy's density curve for the cumulus: keys (0, 0)
	// (0.15, 1) (1, 0.1) with flat tangents (Unity's Keyframe(time, value)), a smoothstep per segment, and the LUT's last
	// texel 0 (VolumetricClouds.cs ApplyCurrentCloudPreset, HDRenderPipeline.VolumetricClouds.cs PrepareCustomLutData).
	float HeightGradient(float a_height, float a_type, bool a_hdrpCumulus = false)
	{
		const float stratus = saturate(Remap(a_height, 0.0, 0.08, 0.0, 1.0)) * saturate(Remap(a_height, 0.15, 0.25, 1.0, 0.0));
		const float stratocumulus = saturate(Remap(a_height, 0.0, 0.2, 0.0, 1.0)) * saturate(Remap(a_height, 0.4, 0.6, 1.0, 0.0));
		const float hdrp = (a_height < 0.15 ? smoothstep(0.0, 0.15, a_height) : 1.0 - 0.9 * smoothstep(0.15, 1.0, a_height)) * saturate((1.0 - a_height) * 63.0);
		const float cumulus = a_hdrpCumulus ? hdrp : saturate(Remap(a_height, 0.0, 0.1, 0.0, 1.0)) * saturate(Remap(a_height, 0.65, 0.95, 1.0, 0.0));
		return a_type < 0.5 ? lerp(stratus, stratocumulus, a_type * 2.0) : lerp(stratocumulus, cumulus, a_type * 2.0 - 1.0);
	}

	// Cloud bodies' vertical profile: a flat base at the layer's bottom and a top that falls from the core to the
	// outline (a dome for cumulus, flat for stratus), each cloud taller or lower; the top's last 40 percent is a ramp the
	// shape noise carves, so the profile is an envelope, not the cloud's surface.
	// A body's own vertical range (km above the shell's bottom): x base, y depth (its envelope, about twice the visible
	// cloud: the coverage rises from a body's outline to its core and the profile falls toward the top, so only the core
	// reaches up and the clouds dome, Schneider 2015). Bases sit level within a group of clouds. The species follow the
	// cloud's size (a_profile.z, 0.1 for the smallest cells to 1 for the largest): small cells make low, flat humilis,
	// middle ones mediocris, and only the largest grow tall, towering (congestus) where the convection is strong; the
	// convection follows its field and the time of day (CloudShape.w: low in the morning, strongest in the afternoon,
	// flattening toward evening). Size-blind envelopes raised the small cells into a crowd of pillars.
	float2 BodyRange(float a_type, float a_variation, float3 a_profile)
	{
		const float base = 0.12 * a_profile.x;
		const float size = a_profile.z;
		const float convection = saturate(a_profile.y * (0.3 + 0.9 * CloudShape.w));
		const float stratus = lerp(0.4, 0.8, a_variation);
		const float stratocumulus = lerp(0.8, 1.8, 0.5 * (size + a_variation));
		const float tower = 1.0 + 0.7 * smoothstep(0.7, 1.0, convection) * smoothstep(0.75, 1.0, size) * smoothstep(0.6, 0.95, a_variation);
		const float cumulus = lerp(0.7, 3.2, size * lerp(0.6, 1.0, convection)) * lerp(0.85, 1.15, a_variation) * tower;
		float depth = a_type < 0.5 ? lerp(stratus, stratocumulus, a_type * 2.0) : lerp(stratocumulus, cumulus, a_type * 2.0 - 1.0);
		// The smallest cells stay low, as cumulus humilis are wider than tall. At the envelope's full depth a small cell,
		// which the coverage shrinks to its core, stood as a thin pillar.
		depth *= lerp(0.5, 1.0, saturate(size / 0.5));
		return float2(base, depth * CloudShape.z);
	}

	// A body's vertical profile over its own height fraction, by type: a flat base rising over at least 0.25 km (a sharper
	// floor bands into rings between the steps), then a fall to the top, 1 - h^p, the flatter the more stratiform (Nubis
	// blends type gradients, HDRP looks them up by type and height; WMO: cumulus dome, stratocumulus and stratus are flat
	// topped decks and sheets). Under the coverage's erosion the tops reach h = c^(1/p): with p = 2 (cumulus) only a
	// body's core reaches far up, so small clouds stay low and large ones dome; p of about 3.5 (stratocumulus) and 8
	// (stratus) keep the tops level across a body and round only its edges. A plateau (Nubis' trapezoids) raised small
	// clouds into pillars and large ones into mesas, as the coverage here rises from a body's outline to its core.
	float BodyGradient(float a_fraction, float a_depth, float a_type)
	{
		const float base = saturate(a_fraction * a_depth / max(0.08 * a_depth, 0.25));
		const float h = saturate(a_fraction);
		const float h2 = h * h, h4 = h2 * h2;
		const float stratocumulus = lerp(1.0 - h2, 1.0 - h4, 0.7);
		const float profile = a_type < 0.5 ? lerp(1.0 - h4 * h4, stratocumulus, a_type * 2.0) : lerp(stratocumulus, 1.0 - h2, a_type * 2.0 - 1.0);
		const float previous = lerp(1.0 - h2, 1.0 - h4, (1.0 - saturate(a_type * 2.0 - 1.0)) * 0.7);
		return base * lerp(previous, profile, CloudTypes.y);
	}

	// How much the shape noise shapes a type (x) and how much the detail erodes it (y), relative to cumulus (HDRP's
	// presets, shape and erosion factors: sparse 0.95 and 0.8, cloudy 0.9 and 0.8, overcast 0.5 and 0.5, the shape factor
	// taken to 0.1..1): stratus are smoother, more even sheets.
	float2 TypeShaping(float a_type)
	{
		[branch] if (CloudTypes.y <= 0.0) return 1.0;
		return a_type < 0.5 ? lerp(float2(0.58, 0.62), float2(0.95, 1.0), a_type * 2.0) : lerp(float2(0.95, 1.0), float2(1.0, 1.0), a_type * 2.0 - 1.0);
	}

	// The column at a world position (km): x its coverage, y its type, z its depth into a cloud body, w the body's own
	// variation. The smooth field raises and lowers the weather's coverage so the sky has clearer stretches and denser
	// groups; the cell map (CloudShape.x) instead covers the coverage's share of the sky with distinct clouds, 0 at the
	// outlines and 1 at the cores. The noise erosion below applies the coverage once (Nubis).
	// The body field's quantiles (33 knots, SkinTests/c1_proto.py on noise_proto.weather_field, the same field as
	// CloudNoiseCS.hlsl BodyField): the field value above which the share q of the map lies is the knot at 1 - q.
	// Regenerate after any change to BodyField.
	static const float kBodyQuantiles[33] = { -0.0292, 0.1258, 0.1607, 0.1840, 0.2024, 0.2188, 0.2332, 0.2464, 0.2587, 0.2705, 0.2819, 0.2935, 0.3049, 0.3167, 0.3288, 0.3411, 0.3540, 0.3671, 0.3809, 0.3951, 0.4101, 0.4258, 0.4421, 0.4596, 0.4781, 0.4981, 0.5207, 0.5461, 0.5757, 0.6126, 0.6617, 0.7408, 1.1284 };

	// Toward overcast the sky closes into a deck (stratocumulus and stratus decks, nimbostratus): the deck's share of the
	// full coverage field rises from 0.6 coverage to 0.9, and the bodies and the fragments between them give way to it
	// from 0.8 to 0.95. Packed bodies drew a full sky as cells with clear seams, whose thin rims glowed as rings against
	// the sun, and bodies under a closed deck hung from it as dark lenses.
	float DeckShare(float a_coverage)
	{
		return smoothstep(0.6, 0.9, a_coverage);
	}

	float BodyFade(float a_coverage)
	{
		return 1.0 - smoothstep(0.8, 0.95, a_coverage);
	}

	// A deck's vertical profile over the layer (HDRP's overcast preset, (0,0)(0.05,1)(0.9,0): a sharp base and a long fall
	// to the top, so the shape noise thins and thickens it), its top over the bodies' cells (a_cells): a stratocumulus
	// deck's closed cells are thicker, darker cores between thinner, brighter seams; a stratus sheet's top is more even.
	// A slab of even density (the old layer's stratus profile) drew a full deck one flat grey.
	// The base's ramp from clear to full deck (layer fraction): a twentieth of the layer, deeper under precipitation (weather
	// framework W4.4: nimbostratus is diffuse from the rain or snow falling out of it).
	float BaseRamp()
	{
		return max(0.05, CloudPrecipitation.x);
	}

	float DeckGradient(float a_height, float a_type, float a_cells)
	{
		const float cumuliform = saturate(a_type * 2.0);
		const float top = lerp(0.6, 0.9, cumuliform) * lerp(1.0, saturate(a_cells * 1.25), lerp(0.4, 0.7, cumuliform));
		const float ramp = BaseRamp();
		return saturate(a_height / ramp) * saturate((top - a_height) / max(top - ramp, 0.05));
	}

	// The stratocumulus elements at a world position (km; weather framework W4.3): 1 at an element's core, 0 on the seam
	// between two (the profile map's alpha, CloudNoiseCS.hlsl ElementField), drifting with the clouds and stretched along the
	// wind into rolls.
	float Elements(float2 a_xy)
	{
		const float2 p = a_xy + CloudWind.xy;
		const float2 along = CloudLowGenera.zw;
		const float2 local = float2(dot(p, along) / CloudLowGenera.y, dot(p, float2(-along.y, along.x)));
		return CloudProfileMap.SampleLevel(CloudWrapSampler, local * CloudLowGenera.x, 0).a;
	}

	// How far a deck's elements stand out (weather framework W4.3): none for stratus sheets, fully from the stratocumulus
	// form (WMO: stratus is an even layer, stratocumulus is made of rounded masses or rolls); the thresholds are estimates.
	// The seams' top lies kElementTopRelief km lower and their base kElementBaseRelief km higher than a core's, and their
	// density is kSeamDensity of a core's (estimates; CloudDeck.h holds the same for the analytic deck): the elements are
	// optically thicker cores, darker from below, between thinner and lighter seams that the coverage's erosion opens as
	// the cover breaks. A relief of a share of the layer (600 m of a 2 km deck) hung each element as a lobe between sharp
	// creases, mammatus rather than stratocumulus (run 20261206-222146_w43_cells).
	static const float kElementTopRelief = 0.25, kElementBaseRelief = 0.06, kSeamDensity = 0.25;
	float ElementStrength(float a_type)
	{
		return smoothstep(0.05, 0.4, a_type);
	}

	// A stratocumulus deck's column over the layer (weather framework W4.3), as DeckGradient's profile (a sharp base and a long
	// fall to the top) but shaped by the elements' relief (ElementStrength). Replaces the top that followed the cumulus
	// cells' field, whose clouds are 0.7 to 3.5 km across.
	float DeckColumn(float a_height, float a_type, float a_elements)
	{
		const float top = lerp(0.6, 0.9, saturate(a_type * 2.0));
		const float seam = ElementStrength(a_type) * (1.0 - a_elements) / max(CloudShell.y - CloudShell.x, 0.1);
		const float bottom = kElementBaseRelief * seam, columnTop = top - kElementTopRelief * seam;
		const float ramp = BaseRamp();
		return saturate((a_height - bottom) / ramp) * saturate((columnTop - a_height) / max(columnTop - bottom - ramp, 0.05));
	}

	float BodyThreshold(float a_coverage)
	{
		const float k = saturate(1.0 - a_coverage) * 32.0;
		const int i = min((int)k, 31);
		return lerp(kBodyQuantiles[i], kBodyQuantiles[i + 1], k - i);
	}

	// The smooth field's coverage that gives a low cloud fraction (seen from straight above) of i / 32 (W4.A2,
	// CloudCoverageFraction, with CloudShapeNoise on the smooth field): measured offline on a line-by-line replica of that
	// path, its erosion included, over the weather map's 32 km tile at the cloudy template's layer (1.4 km base, 2.6 km
	// deep, form 0.8), a column counting as cloud from an optical depth of 0.3 (SkinTests/coverage_calib_a2.py). Other
	// layer depths and forms give a somewhat different fraction.
	static const float kFieldCoverage[33] = { 0.000, 0.097, 0.110, 0.122, 0.133, 0.144, 0.157, 0.168, 0.180, 0.190, 0.201, 0.211, 0.221, 0.232, 0.242, 0.253, 0.264, 0.275, 0.287, 0.299, 0.312, 0.326, 0.340, 0.355, 0.370, 0.387, 0.405, 0.425, 0.448, 0.476, 0.513, 0.568, 1.000 };

	// The same for CloudEdgeErosion's density (W4.A4; coverage_calib_a2.py --edge).
	static const float kFieldCoverageEdge[33] = { 0.000, 0.278, 0.303, 0.321, 0.336, 0.349, 0.362, 0.373, 0.383, 0.393, 0.403, 0.412, 0.422, 0.430, 0.439, 0.448, 0.456, 0.465, 0.474, 0.484, 0.494, 0.504, 0.514, 0.525, 0.537, 0.550, 0.563, 0.578, 0.598, 0.620, 0.649, 0.691, 1.000 };

	bool CoverageFraction()
	{
		return CloudShape.x < 0.5 && CloudDetail.x > 0.5 && CloudDetail.y > 0.5;
	}

	// CloudEdgeErosion (W4.A4): the edge noise subtracted from the shape's offset form and the density raised to 0.27.
	bool EdgeErosion()
	{
		return CoverageFraction() && CloudDetail3.z > 0.5;
	}

	// CloudNoiseOutline (W4 restart R2): the outline from the 3D noise alone, the coverage constant (HDRP's simple mode).
	bool NoiseOutline()
	{
		return EdgeErosion() && CloudShade.z > 0.5;
	}

	// CloudDensityCurve (W4 restart R3): HDRP Cloudy's density curve as the cumulus profile, scaling the coverage.
	bool DensityCurve()
	{
		return NoiseOutline() && CloudPrecipitation.w > 0.5;
	}

	// The same for CloudDensityCurve (SkinTests/profile_r3.py, variant R3n).
	static const float kFieldCoverageCurve[33] = { 0.000, 0.306, 0.327, 0.343, 0.355, 0.366, 0.376, 0.386, 0.394, 0.403, 0.411, 0.419, 0.427, 0.435, 0.444, 0.452, 0.460, 0.470, 0.479, 0.489, 0.499, 0.510, 0.521, 0.533, 0.545, 0.558, 0.573, 0.590, 0.609, 0.633, 0.661, 0.704, 1.000 };

	// The same for CloudNoiseOutline's constant coverage and HDRP's shear (coverage_calib_r2.py).
	static const float kFieldCoverageNoise[33] = { 0.000, 0.310, 0.331, 0.347, 0.360, 0.369, 0.379, 0.388, 0.397, 0.405, 0.413, 0.420, 0.428, 0.436, 0.444, 0.452, 0.461, 0.469, 0.477, 0.487, 0.496, 0.506, 0.516, 0.527, 0.538, 0.550, 0.564, 0.579, 0.597, 0.619, 0.647, 0.686, 1.000 };

	// Row a_i of the coverage table for the switches on.
	float FieldCoverageRow(int a_i)
	{
		const float edge = EdgeErosion() ? kFieldCoverageEdge[a_i] : kFieldCoverage[a_i];
		const float noise = NoiseOutline() ? kFieldCoverageNoise[a_i] : edge;
		return DensityCurve() ? kFieldCoverageCurve[a_i] : noise;
	}

	float FieldCoverage(float a_fraction)
	{
		const float k = saturate(a_fraction) * 32.0;
		const int i = min((int)k, 31);
		return lerp(FieldCoverageRow(i), FieldCoverageRow(i + 1), k - i);
	}

	float4 Column(float2 a_xy, out float a_field, out float2 a_deck)
	{
		const float4 map = CloudWeatherMap.SampleLevel(CloudWrapSampler, (a_xy + CloudWind.xy) / CloudWeather.w, 0);
		const float coverage = g_coverage;
		// CloudCoverageFraction (W4.A2): the field's coverage that gives the weather's cloud fraction.
		const float fieldCoverage = CoverageFraction() ? FieldCoverage(coverage) : coverage;
		// CloudNoiseOutline (W4 restart R2): the coverage alone, the outline the 3D noise's (HDRP's simple mode).
		const float field = NoiseOutline() ? fieldCoverage : saturate(fieldCoverage + (map.r - 0.5) * 0.7 * saturate(fieldCoverage * 3.0)) * saturate(fieldCoverage * 8.0);
		// Depth into a body: 0 at its outline (the field value that covers the coverage's share of the sky), 1 well
		// inside, linear in the field (about linear in the distance from the outline) and rising over most of a large
		// body, so its top domes instead of levelling off into a mesa.
		const float depth = saturate((map.b * 1.2 - 0.05 - BodyThreshold(BodyShare(coverage))) / 0.5);
		// Inside the bodies the coverage stays below one (CloudShape.y, rising with the weather's coverage: cloudier skies
		// have more solid clouds), so the shape noise still carves every surface; it rises smoothly from the outline to
		// the core (the clouds dome) and is zero between them.
		const float body = (CloudShape.y + 0.5 * saturate(coverage - 0.3)) * smoothstep(0.0, 1.0, depth);
		const float type = saturate(CloudWeather.y + (map.g - 0.5) * 0.6);
		// The fragments between the bodies take the fair-weather field (its coverage at most 0.3) whatever the weather:
		// cloudier skies add and fill bodies, not a deck of fragments; toward overcast the full field makes the deck.
		const float fair = min(coverage, 0.3);
		a_field = saturate(fair + (map.r - 0.5) * 0.7 * saturate(fair * 3.0)) * saturate(fair * 8.0);
		a_deck = float2(field * DeckShare(coverage), map.b);
		return float4(lerp(field, body, CloudShape.x), type, depth, map.a);
	}

	float3 ColumnProfile(float2 a_xy)
	{
		return CloudProfileMap.SampleLevel(CloudWrapSampler, (a_xy + CloudWind.xy) / CloudWeather.w, 0).rgb;
	}

	// The shape noise at a period (km) over a profile, eroded by a coverage (Schneider 2015): thin cover keeps only the
	// noise's cores.
	// a_billows (optional, W4.A1) takes HDRP's Perlin-Worley instead (CloudBillowNoise, no second remap). HZD's composite
	// spans only 0.77-0.89 (5th to 95th percentile, SkinTests/cumulus_slice.py), so a threshold of 1 - coverage fell outside
	// it and filled a cloud whole: the cells' or the field's outline was the cloud's (refs/w4/cumulus_research.md). HDRP's
	// spans 0.54-0.91 (SkinTests/shape_noise_a1.py), so the threshold cuts its billows. a_fullDensity (optional, W4.A2) keeps
	// the density from scaling with the coverage (HZD's): the coverage sets the threshold alone, as in HDRP's presets, and
	// the low clouds' density is the extinction at full density (the description's LowDensity).
	float ShapeBase(float3 a_position, float a_footprint, float a_period, float a_gradient, float a_coverage, float a_shapeFactor, bool a_billows = false, bool a_fullDensity = false)
	{
		const float mip = max(log2(a_footprint * kShapeSize / a_period), 0.0);
		float raw;
		[branch] if (a_billows)
			raw = CloudBillowNoise.SampleLevel(CloudWrapSampler, a_position / a_period, mip);
		else
		{
			const float4 shape = CloudShapeNoise.SampleLevel(CloudWrapSampler, a_position / a_period, mip);
			const float lowFrequency = shape.g * 0.625 + shape.b * 0.25 + shape.a * 0.125;
			raw = saturate(Remap(shape.r, -(1.0 - lowFrequency), 1.0, 0.0, 1.0));
		}
		// The shape factor fades the noise toward 1 (HDRP): smoother, more even clouds.
		const float noise = lerp(1.0, raw, a_shapeFactor);
		const float base = noise * a_gradient;
		return saturate(Remap(base, 1.0 - a_coverage, 1.0, 0.0, 1.0)) * (a_fullDensity ? 1.0 : a_coverage);
	}

	// The deck's shape (as ShapeBase) and, in a_thickness, how thick it is here: the shape noise's low frequencies (its
	// Worley cells, a few km across) scale the deck's density from 0.3 to 1, so it has optically thick cores and thin
	// stretches between, which the light through it turns into the darker and lighter mottling of an overcast's underside.
	// A deck of even density was lit one flat grey: the noise alone (and a top over the cells) barely moved the optical
	// depth toward the light.
	float DeckBase(float3 a_position, float a_footprint, float a_period, float a_gradient, float a_coverage, float a_shapeFactor, out float a_thickness)
	{
		const float mip = max(log2(a_footprint * kShapeSize / a_period), 0.0);
		const float4 shape = CloudShapeNoise.SampleLevel(CloudWrapSampler, a_position / a_period, mip);
		const float lowFrequency = shape.g * 0.625 + shape.b * 0.25 + shape.a * 0.125;
		const float noise = lerp(1.0, saturate(Remap(shape.r, -(1.0 - lowFrequency), 1.0, 0.0, 1.0)), a_shapeFactor);
		a_thickness = lerp(0.3, 1.0, smoothstep(0.3, 0.7, lowFrequency));
		return saturate(Remap(noise * a_gradient, 1.0 - a_coverage, 1.0, 0.0, 1.0)) * a_coverage;
	}

	// Where the eroded density reaches full: the remap's top, pulled toward its threshold by the edge sharpness
	// (CloudDetail3.x) so the ramp from clear to opaque narrows up to tenfold. A cumulus' edge is a sharp interface; the
	// noise's ramp of a few hundred metres drew a fringe tens of pixels wide. Only inside the solid bodies (the uneroded
	// shape past 0.35, fully by 0.65; Nubis Cubed keeps its crisp edges to the dimensional profile's core in the same way)
	// and above the base's lowest quarter: P7's sharpening everywhere filled in the thin wisps and the fragments.
	float EdgeTop(float a_threshold, float a_height, float a_base, float a_sharpness)
	{
		const float share = CloudDetail3.x * a_sharpness * saturate(a_height * 4.0) * saturate((a_base - 0.35) / 0.3);
		return lerp(1.0, a_threshold + 0.1 * (1.0 - a_threshold), share);
	}

	// The uneroded density at a world position (km) of height fraction a_height: the clouds' outer bound, as the erosion
	// only removes. Density's first half; the outs are what the erosion takes from it (a_scale scales the eroded density,
	// a_erodeHeight is the height fraction the erosion follows, a_erosionScale and a_sharpness its strength and the edge's).
	float BaseDensity(float3 a_position, float a_height, float a_footprint, out float a_scale, out float a_erodeHeight, out float a_erosionScale, out float a_sharpness)
	{
		float field;
		float2 deck;
		const float4 column = Column(a_position.xy, field, deck);
		const float2 shaping = TypeShaping(column.y);
		float base = 0.0, scale = 1.0, height = a_height, erosionScale = 1.0, sharpness = 1.0;
		a_scale = 1.0;
		a_erodeHeight = a_height;
		a_erosionScale = 1.0;
		a_sharpness = 1.0;
		[branch] if (CloudShape.x < 0.5)
		{
			[branch] if (column.x <= 0.0) return 0.0;
			// CloudDensityCurve (W4 restart R3): the profile as HDRP applies its density curve, to the coverage in the threshold
			// (thr = 1 - dens * coverage * (1 - shapeFactor)) and to the window above it ((n - thr) / (1 - thr)), not to the noise.
			const bool curve = DensityCurve();
			const float gradient = HeightGradient(a_height, column.y, curve);
			[branch] if (gradient <= 0.0) return 0.0;
			// CloudShapeNoise (W4.A1): the cumulus cut from HDRP's Perlin-Worley; CloudCoverageFraction (W4.A2): at full density,
			// unless CloudEdgeErosion (W4.A4) keeps the offset form (the shape times the coverage is the noise minus 1 - coverage,
			// whose slope is the noise's at every coverage, so the erosion carves as deep).
			// CloudNoiseOutline (W4 restart R2): the billows sheared upward by x / 3 + y / 7 (HDRP's AnimateShapeNoisePosition), so
			// the tile's horizontal repeats sample other heights of it.
			const float3 shapePosition = a_position + float3(0.0, 0.0, NoiseOutline() ? a_position.x / 3.0 + a_position.y / 7.0 : 0.0);
			base = ShapeBase(shapePosition, a_footprint, CloudNoise.x, curve ? 1.0 : gradient, curve ? column.x * gradient : column.x, 1.0, CloudDetail.x > 0.5, CoverageFraction() && !EdgeErosion());
			base = curve ? base / gradient : base;
		}
		else
		{
			// The bodies, within their own vertical range; the detail's wisps and billows follow its height fraction. Toward
			// overcast they give way to the deck.
			const float bodyFade = BodyFade(g_coverage);
			[branch] if (column.x > 0.0 && bodyFade > 0.0)
			{
				const float3 profile = ColumnProfile(a_position.xy);
				float2 range = BodyRange(column.y, column.w, profile);
				// Weak cells stay low. At a low coverage a cell keeps only a narrow core, which at its size's full height stood
				// as a pillar (NAC_HalfClear toward the sun); the strong cores keep theirs.
				range.y *= lerp(0.35, 1.0, saturate(column.x / 0.6));
				const float h = (a_position.z - CloudShell.x - range.x) / max(range.y, 1e-3);
				[branch] if (h >= 0.0 && h < 1.0)
				{
					// The bodies take the shape noise at a finer scale than their own (its billows inside each cloud).
					// CloudShapeNoise (W4.A1): from HDRP's Perlin-Worley.
					base = ShapeBase(a_position, a_footprint, CloudNoise.x / kBodyShapeScale, BodyGradient(h, range.y, column.y), column.x * bodyFade, shaping.x, CloudDetail.x > 0.5);
					erosionScale = shaping.y;
					height = h;
					// Small clouds are thinner too (a solid little block otherwise).
					scale = lerp(0.6, 1.0, saturate((profile.z - 0.15) / 0.6));
				}
			}
			// The fragments between and about the bodies (cumulus humilis and fractus): the smooth coverage field and the
			// shape noise at its own scale over the old layer's type profile, as the clouds were before the bodies. HDRP's
			// sparse preset and Nubis make fragments the same way, from the main shape noise at low coverage; a separate
			// thin layer of them read as a decal, and the bodies' finer noise in a thin domed layer as messy bits.
			const float legacy = (a_position.z - CloudShell.x) / max(CloudShell.y - CloudShell.x, 1e-3);
			[branch] if (CloudTypes.x > 0.0 && bodyFade > 0.0 && base * scale < 1.0 && legacy > 0.0 && legacy < 1.0)
			{
				// The fragments stay in the layer's lowest 40 percent, as cumulus humilis and fractus are low and flat; over the
				// type's full profile a fragment's small footprint rose a couple of km.
				const float low = saturate((0.4 - legacy) / 0.15);
				const float fragment = ShapeBase(a_position, a_footprint, CloudNoise.x, HeightGradient(legacy, column.y) * low, saturate(field * CloudTypes.x * bodyFade), 1.0);
				if (fragment > base * scale) {
					base = fragment;
					scale = 1.0;
					height = legacy;
					erosionScale = 1.0;
				}
			}
			// The deck: the full coverage field over the deck's own profile (DeckGradient) and thickness (DeckBase), with the
			// bodies' finer shape noise (at the fragments' 9 km a full deck was an even grey) and the type's shaping (stratus
			// sheets are more even than stratocumulus).
			[branch] if (deck.x > 0.0 && base * scale < 1.0 && legacy > 0.0 && legacy < 1.0)
			{
				float thickness;
				const float elements = CloudLowGenera.x > 0.0 ? Elements(a_position.xy) : 1.0;
				const float gradient = CloudLowGenera.x > 0.0 ? DeckColumn(legacy, column.y, elements) : DeckGradient(legacy, column.y, deck.y);
				const float sheet = gradient > 0.0 ? DeckBase(a_position, a_footprint, CloudNoise.x / kBodyShapeScale, gradient, deck.x, shaping.x, thickness) : 0.0;
				// The seams are thinner than the cores (W4.3, ElementStrength).
				thickness *= lerp(1.0, lerp(kSeamDensity, 1.0, elements), ElementStrength(column.y));
				// The thickness scales the eroded density (as a small body's), so the thin stretches stay closed.
				if (sheet * thickness > base * scale) {
					base = sheet;
					scale = thickness;
					height = legacy;
					erosionScale = shaping.y;
					// A sheet's density keeps its variation (sharpened, a full deck was one even slab): its thicker and
					// thinner stretches and diffuse edges.
					sharpness = 0.0;
				}
			}
			// The ragged fragments under a precipitating deck (pannus, weather framework W4.4): in their band below the base, its
			// lower 60 percent with a gap above (photographs show distinct pieces apart from the base; the shares are estimates),
			// from the shape noise at a finer scale (pieces of a few hundred metres; the scale is an estimate), their coverage
			// varying over the sky with the fair-weather field; ragged all over (the erosion of a cloud's wispy base throughout)
			// and without the solid bodies' sharp edges.
			const float band = (a_position.z - LayerBottom()) / max(CloudPrecipitation.y, 1e-3);
			[branch] if (CloudPrecipitation.y > 0.0 && base * scale < 1.0 && band > 0.0 && band < 1.0)
			{
				const float profile = saturate(band / 0.2) * saturate((0.6 - band) / 0.25);
				const float fragment = ShapeBase(a_position, a_footprint, CloudNoise.x / 9.0, profile, saturate(CloudPrecipitation.z * field / 0.3), 1.0);
				if (fragment > base * scale) {
					base = fragment;
					scale = 1.0;
					height = 0.0;
					erosionScale = 1.2;
					sharpness = 0.0;
				}
			}
		}
		a_scale = scale;
		a_erodeHeight = height;
		a_erosionScale = erosionScale;
		a_sharpness = sharpness;
		return base;
	}

	// CloudHdrpReplica (W4 restart, review): Unity HDRP's volumetric cloud density for the low clouds, simple mode, Cloudy
	// preset, Quality, line by line (Packages/com.unity.render-pipelines.high-definition, VolumetricCloudsUtilities.hlsl
	// EvaluateCloudProperties; VolumetricClouds.cs ApplyCurrentCloudPreset; SkinTests/refs/hdrp_clouds/README.md). No weather
	// map: the clouds are the shape noise's peaks above a threshold the height's density curve sets. Labelled differences:
	// the layer is the description's (HDRP Cloudy: 1.2 km base, 2 km deep); the curves interpolate linearly (Unity's keys
	// have flat tangents, a smoothstep per segment); the mips follow the footprint (HDRP: the light step and the distance);
	// no altitude distortion or noise wind (the comparisons freeze the clouds). A compile-time variant (CLOUD_DENSITY_HDRP, VolumetricClouds.cpp
	// EnsureHdrpShaders): a runtime branch at Density's top overflowed FXC's stack.
	static const float kHdrpShapeTile = 20.0;      // km: 1e5 m / shapeScale 5
	static const float kHdrpErosionTile = 1.3333;  // km: 1e5 m / erosionScale 75 (Quality)
	static const float kHdrpMicroTile = 0.3333;    // km: 1e5 m / microErosionScale 300
	static const float kHdrpErosionSize = 32.0;    // texels (VolumetricClouds.h kErosionSize)
	static const float kHdrpCoverage = 0.9;        // the simple mode's constant cloud map

	// HDRP's extinction in this renderer's units: its density times 2 x 0.4^2 (densityMultiplier, Cloudy) times 0.04 per
	// metre, over the weather's low cloud extinction (per km) that the march multiplies by.
	float HdrpScale()
	{
		return 2.0 * 0.4 * 0.4 * 40.0 / max(CloudWeather.z, 1e-3);
	}

	// HDRP Cloudy's density and erosion curves over the layer's height fraction: density (0,0)(0.15,1)(1,0.1), erosion
	// (0,1)(0.1,0.9)(1,1).
	float2 HdrpCurves(float a_height)
	{
		const float density = a_height < 0.15 ? a_height / 0.15 : lerp(1.0, 0.1, (a_height - 0.15) / 0.85);
		const float erosion = a_height < 0.1 ? lerp(1.0, 0.9, a_height / 0.1) : lerp(0.9, 1.0, (a_height - 0.1) / 0.9);
		return float2(density, erosion);
	}

	// HDRP's shape before the erosion (times the coverage squared, as HDRP's), 0 outside every cloud; a_erosion returns the
	// erosion curve's value.
	float HdrpBase(float3 a_position, float a_footprint, out float a_erosion)
	{
		const float h = (a_position.z - CloudShell.x) / max(CloudShell.y - CloudShell.x, 1e-3);
		a_erosion = 1.0;
		[branch] if (h <= 0.0 || h >= 1.0) return 0.0;
		const float2 curves = HdrpCurves(h);
		a_erosion = curves.y;
		const float shapeFactor = lerp(0.1, 1.0, 0.875) * curves.y;  // Cloudy, Quality
		// AnimateShapeNoisePosition: the noise sheared upward by x / 3 + z / 7 (Unity's y is up).
		const float3 p = a_position + float3(0.0, 0.0, a_position.x / 3.0 + a_position.y / 7.0);
		const float mip = max(log2(a_footprint * kShapeSize / kHdrpShapeTile), 0.0);
		const float n = lerp(1.0, CloudBillowNoise.SampleLevel(CloudWrapSampler, p / kHdrpShapeTile, mip), shapeFactor);
		const float threshold = 1.0 - curves.x * kHdrpCoverage * (1.0 - shapeFactor);
		return saturate((n - threshold) / (1.0 - threshold)) * kHdrpCoverage * kHdrpCoverage;
	}

	// HDRP's eroded density (scaled to its extinction); a_bound the uneroded one. The light's and the sky's samples (cheap)
	// skip the erosion and subtract erosionFactor * 0.1 and microErosionFactor * 0.15 instead, as HDRP's light rays.
	float HdrpDensity(float3 a_position, float a_footprint, bool a_cheap, out float a_bound)
	{
		float erosionCurve;
		float base = HdrpBase(a_position, a_footprint, erosionCurve);
		const float scale = HdrpScale();
		a_bound = base * scale;
		[branch] if (base <= 0.0) return 0.0;
		const float erosionFactor = 0.9 * erosionCurve, microFactor = 0.65 * erosionCurve;  // Cloudy, Quality
		[branch] if (a_cheap) return max(base - erosionFactor * 0.1 - microFactor * 0.15, 0.0) * scale;
		// The erosion times 0.75 * coverage * 0.75 (the Perlin noise's compensation), remapped as DensityRemap (unclamped);
		// then the micro erosion times 0.5 * coverage * 0.75.
		const float erosionMip = max(log2(a_footprint * kHdrpErosionSize / kHdrpErosionTile), 0.0);
		const float e = (1.0 - CloudErosionNoise.SampleLevel(CloudWrapSampler, a_position / kHdrpErosionTile, erosionMip)) * erosionFactor * 0.75 * kHdrpCoverage * 0.75;
		base = (base - e) / (1.0 - e);
		const float microMip = max(log2(a_footprint * kHdrpErosionSize / kHdrpMicroTile), 0.0);
		const float f = (1.0 - CloudErosionNoise.SampleLevel(CloudWrapSampler, a_position / kHdrpMicroTile, microMip)) * microFactor * 0.5 * kHdrpCoverage * 0.75;
		base = (base - f) / (1.0 - f);
		return max(base, 0.0) * scale;
	}

	// The clouds' outer bound at a world position: the uneroded density, 0 outside every cloud (the long steps over clear
	// sky test it alone: CloudTraceCS.hlsl March).
	float Bound(float3 a_position, float a_height, float a_footprint)
	{
#if defined(CLOUD_DENSITY_HDRP)
		float erosion;
		return HdrpBase(a_position, a_footprint, erosion) * HdrpScale();
#else
		float scale, height, erosionScale, sharpness;
		return BaseDensity(a_position, a_height, a_footprint, scale, height, erosionScale, sharpness) * scale;
#endif
	}

	// Density (0..1) at a world position (km) of height fraction a_height (the smooth field's shell); a_footprint (km) is
	// the width the sample stands for, which picks each noise's mip (a texel per footprint); a_cheap skips the detail
	// erosion, a_fine its finer octave (the light's samples and the view's past 70 percent opacity, where it barely shows).
	// a_bound returns the uneroded density (Bound).
	float Density(float3 a_position, float a_height, float a_footprint, bool a_cheap, bool a_fine, out float a_bound)
	{
#if defined(CLOUD_DENSITY_HDRP)
		return HdrpDensity(a_position, a_footprint, a_cheap, a_bound);
#else
		float scale, height, erosionScale, sharpness;
		const float base = BaseDensity(a_position, a_height, a_footprint, scale, height, erosionScale, sharpness);
		a_bound = base * scale;
		[branch] if (base <= 0.0) return base * scale;
		[branch] if (a_cheap)
		{
			// The cheap samples (toward the light and the sky) skip the edge noise. Uneroded they saw a fatter cloud than the
			// march draws: its shell of up to a few hundred metres that the erosion removes shadowed the lit faces too, so
			// the sunlit lobes went as grey as the shadowed ones. The edge noise's mean (its coarsest mip), as it averages
			// over the long segments these samples stand for, keeps them on the cloud that is drawn.
			[branch] if (CloudDetail2.y > 0.0)
			{
				const float meanNoise = dot(CloudDetailNoise.SampleLevel(CloudWrapSampler, 0.0.xxx, 8.0).rgb, float3(0.625, 0.25, 0.125));
				const float meanModifier = lerp(meanNoise, 1.0 - meanNoise, saturate(height * 8.0));
				const float meanErosion = CloudNoise.z * erosionScale * (1.0 + 0.8 * (1.0 - saturate(height * 6.0)));
				const float meanThreshold = meanModifier * meanErosion * CloudDetail2.y;
				[branch] if (EdgeErosion()) return pow(saturate(base - meanThreshold), 0.27) * scale;
				return saturate(Remap(base, meanThreshold, EdgeTop(meanThreshold, height, base, sharpness), 0.0, 1.0)) * scale;
			}
			return base * scale;
		}
		const float detailMip = max(log2(a_footprint * kDetailSize / CloudNoise.y), 0.0);
		// The detail noise sampled in a rotated frame (iq's fBm rotation): none of its texel planes is vertical, so what is
		// left of the trilinear filter's creases does not line up into vertical stripes under the erosion's steep remap.
		static const float3x3 kDetailRotation = float3x3(0.00, 0.80, 0.60, -0.80, 0.36, -0.48, -0.60, -0.48, 0.64);
		float3 detailPosition = mul(kDetailRotation, a_position + float3(CloudWind.zw, 0.0));
		// The swirl (HZD 2015: the detail noise distorted by curl noise to fake the turbulence's swirls): the detail noise's
		// samples displaced by its own low frequencies at four times its scale, most at the base, least at the top.
		[branch] if (CloudDetail.z > 0.0)
		{
			const float2 swirl = CloudDetailNoise.SampleLevel(CloudWrapSampler, detailPosition / (CloudNoise.y * 4.0), max(detailMip - 2.0, 0.0)).gb - 0.5;
			detailPosition.xy += swirl * 2.0 * CloudDetail.z * (1.0 - 0.7 * saturate(height));
		}
		const float3 detail = CloudDetailNoise.SampleLevel(CloudWrapSampler, detailPosition / CloudNoise.y, detailMip).rgb;
		float highFrequency = detail.r * 0.625 + detail.g * 0.25 + detail.b * 0.125;
		// A finer octave (HZD's and Nubis' detail noise is an fBm of several): texture within the lobes the detail noise
		// carves, fading out once its texels shrink below the footprint.
		[branch] if (a_fine && CloudDetail2.x > 0.0)
		{
			const float finePeriod = CloudNoise.y / 3.0;
			const float fineMip = max(log2(a_footprint * kDetailSize / finePeriod), 0.0);
			const float share = CloudDetail2.x * saturate(1.0 - fineMip / 3.0);
			[branch] if (share > 0.0)
			{
				// One mip coarser than the footprint asks for (32^3 texels per fine tile): at the full mip its threefold
				// frequency scattered the reads across the whole 64^3 texture and cost 0.25-0.45 ms at 4K.
				const float3 fine = CloudDetailNoise.SampleLevel(CloudWrapSampler, detailPosition / finePeriod + 0.37, fineMip + 1.0).rgb;
				highFrequency = lerp(highFrequency, fine.r * 0.625 + fine.g * 0.25 + fine.b * 0.125, share);
			}
		}
		// Wispy at the base, billowy above; the erosion is stronger toward the base, so the undersides break up into ragged
		// wisps instead of one smooth floor.
		const float modifier = lerp(highFrequency, 1.0 - highFrequency, saturate(height * 8.0));
		const float erosion = CloudNoise.z * erosionScale * (1.0 + 0.8 * (1.0 - saturate(height * 6.0)));
		const float threshold = modifier * erosion;
		// CloudEdgeErosion (W4.A4; Nubis Evolved, SIGGRAPH 2022, envelope model): the edge noise subtracted in the noise's
		// units, the density near its full value just inside the eroded surface (crisp edges, full cores).
		[branch] if (EdgeErosion()) return pow(saturate(base - threshold), 0.27) * scale;
		return saturate(Remap(base, threshold, EdgeTop(threshold, height, base, sharpness), 0.0, 1.0)) * scale;
#endif
	}

	float Density(float3 a_position, float a_height, float a_footprint, bool a_cheap, bool a_fine = true)
	{
		float bound;
		return Density(a_position, a_height, a_footprint, a_cheap, a_fine, bound);
	}

	float HenyeyGreenstein(float a_g, float a_cos)
	{
		const float g2 = a_g * a_g;
		return (1.0 - g2) / (4.0 * PI * pow(max(1.0 + g2 - 2.0 * a_g * a_cos, 1e-4), 1.5));
	}

	// Draine's phase function (normalized): eccentricity a_g, a_alpha the weight of its cos^2 term.
	float Draine(float a_cos, float a_g, float a_alpha)
	{
		const float g2 = a_g * a_g;
		return (1.0 - g2) / (4.0 * PI * pow(max(1.0 + g2 - 2.0 * a_g * a_cos, 1e-4), 1.5)) * (1.0 + a_alpha * a_cos * a_cos) /
		       (1.0 + a_alpha * (1.0 + 2.0 * g2) / 3.0);
	}

	// Jendersie and d'Eon 2023: a Henyey-Greenstein lobe for the forward peak and Draine's for the rest.
	float Phase(float a_cos, float a_gScale)
	{
		const float gHG = CloudPhase.x * a_gScale, gD = CloudPhase.y * a_gScale, alpha = CloudPhase.z, weight = CloudPhase.w;
		return lerp(HenyeyGreenstein(gHG, a_cos), Draine(a_cos, gD, alpha), weight);
	}

	// The phase function without its forward peak (Draine's lobe alone), where the peak lights with the beam
	// (delta-M scaling, weather framework W3.6).
	float PhaseOutsidePeak(float a_cos)
	{
		return Draine(a_cos, CloudPhase.y, CloudPhase.z);
	}

	// The 22 degree halo (weather framework W3.6 step 3b), per channel: light through two side faces of randomly oriented
	// hexagonal crystals, 60 degrees apart, leaves at no less than the minimum deviation D = 2 arcsin(n / 2) - 60 degrees
	// (n 1.308, 1.3105, 1.315: 21.7, 21.9, 22.2 degrees, so the inner edge is red), most of it just past D (the stationary
	// phase's 1 / sqrt), fading outward over some 6 degrees; the inner edge softened by the sun's disc (0.27 degrees).
	// Normalized over the sphere: 2 pi sin(D + half the tail) times the profile's integral, sqrt(pi tail).
	float3 IceHalo(float a_cos)
	{
		// The caustic, broadened (weather framework W3.7): the crystals' finite size, the sun's disc and each channel's
		// spectral width spread it over a Gaussian of 1 degree (kBroad), which three Wikimedia Commons photographs give
		// (measured 12-06: full width at half maximum about 3.4 degrees, the peak about 1.4 outside the inner half maximum;
		// SkinTests/refs/photos/halo). The shift, onset and softened caustic below follow that convolution to 2% of its peak
		// (halo_fit2.py there); kNorm normalises each channel over the sphere.
		static const float3 kMinDeviation = float3(0.37838, 0.38188, 0.38781);
		static const float kTail = 0.1, kBroad = 0.01745;
		static const float3 kNorm = float3(1.47391, 1.48510, 1.50402);
		const float3 x = acos(clamp(a_cos, -1.0, 1.0)) - kMinDeviation - 0.72 * kBroad;
		const float3 lobe = smoothstep(-3.3 * kBroad, 1.1 * kBroad, x) * exp(-max(x, 0.0) / kTail) * rsqrt(max(x, 0.0) + 0.73 * kBroad);
		return lobe / kNorm;
	}

	// Ice crystals' phase function (weather framework W3.6): the droplets' forward diffraction peak (half the extinction for any
	// particle much larger than the wavelength, the extinction paradox), and outside it the distorted crystals' smooth lobe,
	// its asymmetry such that the whole is the high sheet's 0.75 (the MODIS Collection 6 ice model, severely roughened aggregated columns (Yang et al. 2013): g about 0.75 in the mid-visible (ACPD 15, 29455, 2015)), mixed with the pristine crystals' halo: a_pristine their
	// share of the scattering, about a third of their light taking the 60 degree prism paths (an estimate). a_peakFree:
	// outside the peak alone (the delta-M view).
	float3 IcePhase(float a_cos, float a_pristine, bool a_peakFree)
	{
		const float w = CloudPhase.w, gPeak = CloudPhase.x;
		const float gRest = saturate((0.75 - (1.0 - w) * gPeak) / w);
		const float3 rest = lerp(HenyeyGreenstein(gRest, a_cos).xxx, IceHalo(a_cos), saturate(a_pristine) / 3.0);
		return a_peakFree ? rest : (1.0 - w) * HenyeyGreenstein(gPeak, a_cos) + w * rest;
	}
}

#endif
