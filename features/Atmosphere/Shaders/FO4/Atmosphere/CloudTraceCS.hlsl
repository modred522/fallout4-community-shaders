// Volumetric cloud trace (FO4/Atmosphere/VolumetricClouds.hlsli): one ray per trace texel through the cloud shell,
// written as premultiplied radiance (FO4 units) and transmittance, with the transmittance-weighted cloud depth. The air
// and the weather's fog in front of the clouds scatter their own light over them (AirOver).

#include "FO4/Atmosphere/Fog.hlsli"
#include "FO4/Atmosphere/FogModel.hlsli"
#include "FO4/Atmosphere/Lut.hlsli"
#include "FO4/Atmosphere/VolumetricClouds.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/LinearSampler.hlsli"

// The reprojection's inputs: this frame's trace and the previous history.
Texture2D<float4> TraceTexture : register(t5);
// The depths carry the cloud depth (km) and the clouds' own opacity before the fade into the sky (the sky shader dims
// the stars, the moon and the sun behind them by it).
Texture2D<float2> TraceDepth : register(t6);
Texture2D<float4> HistoryTexture : register(t7);
Texture2D<float2> HistoryDepth : register(t8);
// The volumetric layer's occlusion in Cloud Shadows' lookup (64^2, every fourth frame), upsampled into its cube.
TextureCube<float> OcclusionCube : register(t9);
// The high layers' photographic textures (VolumetricClouds.cpp LoadHighClouds): R the cloud amount, G the photograph's
// own shading; slices 0-3 altocumulus, 4 cirrus.
Texture2DArray<float2> HighCloudTextures : register(t11);
// The genera without a photograph choice of their own (W3.6; VolumetricClouds.cpp EnsureUpperGenera):
// altostratus, cirrus, cirrostratus and cirrocumulus, R and G as HighCloudTextures, its size.
Texture2DArray<float2> UpperGeneraTextures : register(t13);
// The march's start offsets: a blue-noise tile, 128 x 128 (src/CloudBlueNoise.h, VolumetricClouds.cpp).
Texture2D<float> CloudBlueNoise : register(t12);
// The atmosphere's lookups at t92-t97 (FO4/Atmosphere/Fog.hlsli: the transmittance, the sky view, the aerial perspective
// volume, the ambient, the froxel volume and the sky-fog cube), bound for the trace and the cube as the fog consumers
// bind them.
RWTexture2D<float4> OutCloud : register(u0);
RWTexture2D<float2> OutDepth : register(u1);
// The cloud shadows: Cloud Shadows' lookup cube (surfaces) and the world-anchored map (the fog and the haze).
RWTexture2DArray<float> OutShadowCube : register(u3);
RWTexture2D<float> OutShadowMap : register(u4);
// The clouds for the sky's reflection cube (premultiplied radiance, transmittance), one face a frame.
RWTexture2DArray<float4> OutCloudCube : register(u5);
// The sheets in the sky ambient's directions (CS_SheetSky; LutCS.hlsl SheetSky).
RWTexture2D<float4> OutSheetSky : register(u6);

// The sky light on a cloud seen along a_dir (FO4 units, with the user's scale): the sphere's mean radiance, drawn toward
// the irradiance on a surface facing back along the view (CloudDetail2.w; from the L1 harmonics in texels 1-3,
// E(n) / pi = M0 + 2 M1.n). The faces of a cloud one sees face back toward the eye on average, so a cloud between the eye
// and a low sun takes the bluer sky behind the eye into its shadows, and one with the sun behind the eye the bright sky
// around the sun. The L1 field can overshoot below zero for a strongly lopsided sky: kept above a tenth of the mean.
float3 CloudSkyLight(float3 a_dir)
{
	const float3 mean = AtmosphereAmbient.Load(int3(0, 0, 0)).rgb;
	float3 sky = mean;
	[branch] if (CloudDetail2.w > 0.0)
	{
		const float3 n = -a_dir;
		const float3 moment = AtmosphereAmbient.Load(int3(1, 0, 0)).rgb * n.x + AtmosphereAmbient.Load(int3(2, 0, 0)).rgb * n.y + AtmosphereAmbient.Load(int3(3, 0, 0)).rgb * n.z;
		sky = lerp(mean, max(mean + 2.0 * moment, 0.1 * mean), CloudDetail2.w);
	}
	return sky * CloudLighting.x;
}

// Ground-free upper-hemisphere sky light on a cloud seen along a_dir (FO4 units, with CloudAmbient): reads
// LutCS.hlsl texels 9 (M0_sky) and 1, 2, 10 (M1_sky) so ground bounce is never double-counted with the cloud's own
// ground-hemisphere integral.
float3 CloudUpperSkyLight(float3 a_dir)
{
	const float3 mean = AtmosphereAmbient.Load(int3(9, 0, 0)).rgb;
	float3 sky = mean;
	[branch] if (CloudDetail2.w > 0.0)
	{
		const float3 n = -a_dir;
		const float3 moment = AtmosphereAmbient.Load(int3(1, 0, 0)).rgb * n.x + AtmosphereAmbient.Load(int3(2, 0, 0)).rgb * n.y + AtmosphereAmbient.Load(int3(10, 0, 0)).rgb * n.z;
		sky = lerp(mean, max(mean + 2.0 * moment, 0.1 * mean), CloudDetail2.w);
	}
	return sky * CloudLighting.x;
}

// a_color's luminance in a_hue's colour (a hue of zero keeps the colour).
float3 CloudRetint(float3 a_color, float3 a_hue)
{
	const float3 weights = float3(0.2126, 0.7152, 0.0722);
	const float hue = dot(a_hue, weights);
	return hue > 1e-8 ? a_hue * (dot(a_color, weights) / hue) : a_color;
}

float3 ViewRay(float2 a_uv)
{
	// The rays leave out the anti-aliasing's sub-pixel jitter, which the reprojection (through the unjittered matrices)
	// does not undo, so a still camera's history keeps still (its readers: FO4/Atmosphere/CloudHistory.hlsli).
	const float4 ndc = float4(a_uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.5, 1.0);
	const float4 viewPoint = mul(FrameBuffer::CameraProjUnjitteredInverse, ndc);
	return normalize(FrameBuffer::ViewToWorld(viewPoint.xyz / viewPoint.w, false));
}

// The air and the weather's fog in front of a cloud a_distance km along a_dir scatter their own light over it, and the
// cloud keeps its opacity, as Unreal applies its aerial perspective and height fog over its volumetric clouds
// (VolumetricCloud.usf: luminance times the transmittance plus the in-scatter times the coverage). The haze is the aerial
// perspective volume's in the main view, as surfaces take it (none in other views, as for surfaces: Fog.hlsli Apply); the
// fog is the weather's over the sky, out to the cloud (Fog.hlsli SkyFogTo). a_radiance is premultiplied by a_opacity.
float3 AirOver(float3 a_radiance, float a_opacity, float3 a_dir, float2 a_uv, bool a_mainView, float a_distance)
{
	float3 radiance = a_radiance;
	[branch] if (a_mainView && Atmosphere::FogActive())
	{
		const float4 aerial = Atmosphere::Aerial(a_uv, a_distance);
		radiance = radiance * aerial.a + aerial.rgb * a_opacity;
	}
	float transmittance;
	float3 inscatter;
	Atmosphere::SkyFogTo(a_dir, a_uv, a_mainView, a_distance, transmittance, inscatter);
	return radiance * transmittance + inscatter * a_opacity;
}

// The weather's coverage from the description; every pass that samples the density sets it first.
void SetCoverage()
{
	Clouds::g_coverage = saturate(CloudWeather.x);
}

// A texture of the sheets: slice a_slice of HighCloudTextures (the photographs) where it is not negative, else slice
// -1 - a_slice of UpperGeneraTextures.
float2 SheetTexture(float a_slice, float2 a_uv, float a_lod)
{
	[branch] if (a_slice >= 0.0) return HighCloudTextures.SampleLevel(CloudWrapSampler, float3(a_uv, a_slice), a_lod);
	return UpperGeneraTextures.SampleLevel(CloudWrapSampler, float3(a_uv, -1.0 - a_slice), a_lod);
}

// The sheets: a_sheet 0 the middle one at 4.3 km tiling every 6.4 km, 1 the high one at 8.5 km every 8 km, each at its own
// offset into the weather's smooth field.
void SheetPlace(int a_sheet, out float a_altitude, out float a_tile, out float2 a_patchOffset)
{
	a_altitude = a_sheet == 0 ? 4.3 : 8.5;
	a_tile = CloudWeather.w / (a_sheet == 0 ? 5.0 : 4.0);
	a_patchOffset = a_sheet == 0 ? float2(0.37, 0.61) : float2(0.71, 0.13);
}

// A sheet's genera (share, optical depth where thickest, texture as SheetTexture's slice, form): every middle and high
// genus the description names (weather framework W3.6). The form, as the low layer's (0 stratiform .. 1 cumuliform), is the genus's: altocumulus,
// cirrocumulus and cirrus come in patches and fibres (1); altostratus and cirrostratus are veils "totally or partly
// covering the sky" (WMO International Cloud Atlas), their stratiform layers 100 to 1000 km across (0; W3.7 step 6).
void SheetGenera(int a_sheet, out float4 a_genera[3])
{
	[branch] if (a_sheet == 0)
	{
		a_genera[0] = float4(CloudMiddleGenera.xy, CloudHigh.y, 1.0);
		a_genera[1] = float4(CloudMiddleGenera.zw, -1.0, 0.0);
		a_genera[2] = float4(0.0, 0.0, 0.0, 1.0);
	}
	else
	{
		a_genera[0] = float4(CloudHighGenera.xy, -2.0, 1.0);
		a_genera[1] = float4(CloudHighGenera.zw, -3.0, 0.0);
		a_genera[2] = float4(CloudUpperGenera.xy, -4.0, 1.0);
	}
}

// The weather's smooth field under a sheet at a_drift (km) for its genera's forms: x the patches' (the weather map's
// own period, 32 km: features a few km across), y the sheets' (eight times that, 256 km: a veil's edge and its rare gaps
// tens of km apart, within the 100-1000 km of stratiform layers; the factor is an estimate).
float2 SheetFields(float2 a_drift, float2 a_patchOffset)
{
	const float patches = CloudWeatherMap.SampleLevel(CloudWrapSampler, a_drift / CloudWeather.w + a_patchOffset, 0).r;
	const float sheets = CloudWeatherMap.SampleLevel(CloudWrapSampler, a_drift / (8.0 * CloudWeather.w) + a_patchOffset, 0).r;
	return float2(patches, sheets);
}

// One genus's vertical optical depth at a point of its sheet (a_genus as SheetGenera's), at a_fields of the weather's
// smooth field (SheetFields: the patches' and the sheets', taken by the genus's form) and a_uv in its texture's tiles; y
// its texture's own shading. Thin where the photograph is grey-blue (translucent cloud over sky), thick only in its white
// cores.
float2 GenusDepth(float4 a_genus, float2 a_fields, float2 a_uv, float a_lod)
{
	const float field = lerp(a_fields.y, a_fields.x, a_genus.w);
	const float cover = smoothstep(0.0, 1.0, (field - (1.0 - a_genus.x)) / 0.45);
	[branch] if (cover <= 0.0) return 0.0;
	const float2 photo = SheetTexture(a_genus.z, a_uv, a_lod);
	const float amount = photo.x * cover;
	[branch] if (amount <= 1e-3) return 0.0;
	return float2(amount * sqrt(amount) * a_genus.y, photo.y);
}

// The sheets' optical depth along a light ray from a_point (km: x and y as CloudCamera's, z above sea level) through those
// above it (weather framework W3.6 step 2): each crossed where the ray reaches its
// height, its genera's vertical optical depth over the ray's zenith cosine there, read with a footprint of a_footprint km.
// On the sphere, as the sky draws the sheets: toward the horizon the slant through a sheet stays finite (about 27 times
// its vertical optical depth from a cloud top under the high sheet), so a setting sun fades behind it continuously.
// 0 while the sheets do not draw (CloudUpperGenera.w).
float SheetOpticalDepth(float3 a_point, float3 a_lightDir, float a_footprint)
{
	[branch] if (CloudUpperGenera.w < 0.5) return 0.0;
	uint width, height, slices, mips;
	HighCloudTextures.GetDimensions(0, width, height, slices, mips);
	const float radius = CloudShell.z;
	const float r = radius + a_point.z;
	const float b = r * a_lightDir.z;
	float depth = 0.0;
	[unroll] for (int s = 0; s < 2; ++s)
	{
		float altitude, tile;
		float2 patchOffset;
		SheetPlace(s, altitude, tile, patchOffset);
		const float shell = radius + altitude;
		[branch] if (r >= shell) continue;
		float4 genera[3];
		SheetGenera(s, genera);
		const float t = -b + sqrt(b * b + shell * shell - r * r);
		const float mu = max((b + t) / shell, 0.02);
		const float2 drift = a_point.xy + a_lightDir.xy * t + CloudWind.xy;
		const float2 field = SheetFields(drift, patchOffset);
		const float lod = max(log2(a_footprint * width / tile), 0.0);
		float vertical = 0.0;
		[unroll] for (int k = 0; k < 3; ++k)
			vertical += GenusDepth(genera[k], field, drift / tile, lod).x;
		depth += vertical / mu;
	}
	// The beam that lights the scene crosses CloudTypes.w of it (the forward peak lights with the beam).
	return depth * CloudTypes.w;
}

// The clouds' light model (2026-12-09, after Nubis Evolved 2022 and Nubis Cubed 2023; refs/cloud_lighting_plan_2026-12-09.md),
// for the volumetric clouds (March) and the sheets (HighLayer) alike: direct = transmittance * primary phase + multiple
// scattering * secondary phase, the multiple scattering and the sky light's occlusion both driven by one low-frequency
// field (0 at a cloud's outline, 1 deep inside). The multiple scattering: its strength (CloudDetail.x, CloudMsStrength)
// times its art scale (CloudMarch.w, CloudMultipleScattering, a weather variable; 1: the model's) times the field times
// its shadow times the secondary phase. The shadow, from a_lightDepth, the optical depth toward the light: a broken cloud
// loses the diffused light out of its sides, so it falls off as a soft Beer's law (times CloudHigh.z); a closed one is a
// slab the light diffuses down through (the two-stream transmittance 1 / (1 + 3/4 (1 - g) tau), the cloud deck's own
// model, features/Atmosphere/src/CloudDeck.h), blended by a_closed (with Beer's law alone an overcast deck went dark and
// flat: round 4, 2026-12-09). The secondary phase's lobes (HG -0.3 and 0.5) are the reference project's (unsourced);
// their weights (CloudDetail.y) and every strength are estimates chosen by eye in the quick iterations (B4d), not fitted.
float MultipleScattering(float a_field, float a_lightDepth, float a_g, float a_closed, float a_lightCos)
{
	const float slab = 1.0 / (1.0 + 0.75 * (1.0 - a_g) * a_lightDepth);
	const float phase = lerp(Clouds::HenyeyGreenstein(0.5, a_lightCos), Clouds::HenyeyGreenstein(-0.3, a_lightCos), CloudDetail.y);
	return CloudDetail.x * CloudMarch.w * a_field * lerp(exp(-CloudHigh.z * a_lightDepth), slab, saturate(a_closed)) * phase;
}

// Multi-scattering octaves (Step 1 toggle, CloudHigh.x > 0.5; Wrenninge et al. 2013, Hillaire 2016 s5.7-5.8 eq. 18-20,
// UE 5.6 VolumetricCloud.usf): 3 higher-order octaves above single scattering (octave 0), with forward-biased phase
// relaxing toward isotropic 1/(4*PI). Octave 1 uses Hillaire 2016 s5.7 dual-lobe phase (0.65 HG(0.55) + 0.35 HG(-0.25),
// ~5.8:1 forward-biased) so sunlit front-facing billows keep crisp cauliflower relief while backlit rims keep strong
// forward glow; kM = 2.6, kA = 0.55, kB = 0.48 keep shallow octaves dominant over deep cores (3.6x front ridge/crevice
// contrast vs Round 1's 2.2x) while matching mc_cumulus.py conservative MC scale. Under a closed horizontal deck
// (a_closed -> 1, no lateral escape), multiple scattering converges to CloudDeck.h's delta-Eddington slab transmittance
// (1 / PI) / (1 + 0.75 (1 - g) tau).
float MultipleScatteringOctaves(float a_lightDepth, float a_g, float a_closed, float a_lightCos)
{
	static const float kM = 2.6, kA = 0.55, kB = 0.48;
	const float b1 = kB, b2 = kB * kB, b3 = b2 * kB;
	const float p1 = lerp(Clouds::HenyeyGreenstein(0.55 * (a_g / 0.85), a_lightCos), Clouds::HenyeyGreenstein(-0.25, a_lightCos), 0.35);
	const float p2 = Clouds::HenyeyGreenstein(0.25 * (a_g / 0.85), a_lightCos);
	const float iso = 1.0 / (4.0 * Clouds::PI);
	const float broken = kM * (exp(-b1 * a_lightDepth) * p1 + kA * exp(-b2 * a_lightDepth) * p2 + kA * kA * exp(-b3 * a_lightDepth) * iso);
	const float slab = (1.0 / Clouds::PI) / (1.0 + 0.75 * (1.0 - a_g) * a_lightDepth);
	return CloudMarch.w * lerp(broken, slab, saturate(a_closed));
}

// The sky light's occlusion by the field (Nubis 2022: sqrt(1 - field), CloudShade.z of it).
float SkyOcclusion(float a_field)
{
	return lerp(1.0, sqrt(1.0 - a_field), CloudShade.z);
}

// The high cloud layers, as Horizon Zero Dawn draws its alto and cirro clouds (Schneider 2015, slides 72, 85, 86:
// photographic tiling textures scrolling above the volumetric clouds, sampled at the end of the march and shaded with
// the same model; Nubis 2017 draws its cirrus the same way) with Unity HDRP's Cloud Layer self-shadowing (the map sampled
// toward the light): the thin sheet a_sheet (SheetPlace: its height, its tiles and its offset into the weather's smooth
// field) holding up to three genera (SheetGenera: each its share of the sky, its optical depth where thickest, its
// texture). A genus's texture tiles a whole number of times per weather map, so it wraps with the wind, in patches where
// the field is above 1 - its share, at most its optical depth through it vertically (GenusDepth). The genera's
// optical depths add, as they lie at one height in one light, so through a transition the genus leaving fades as the one
// arriving grows. Returns premultiplied radiance and opacity, with the atmosphere and fog in front as the volumetric
// clouds take them (a_uv and a_mainView as for AirOver); a_t the distance (km, -1: missed).
// a_peakFree (the sky ambient's sheets, CS_SheetSky) takes the sheet without its forward peak where the peak lights with
// the beam: CloudTypes.w of its optical depth, the phase function outside the peak (delta-M scaling).
float4 HighLayer(Atmosphere::Params a_p, float3 a_origin, float3 a_dir, int a_sheet, float a_pixelAngle, float2 a_uv, bool a_mainView, bool a_peakFree,
	out float a_t)
{
	a_t = -1.0;
	float altitude, tile;
	float2 patchOffset;
	SheetPlace(a_sheet, altitude, tile, patchOffset);
	float4 genera[3];
	SheetGenera(a_sheet, genera);
	const float radius = CloudShell.z;
	const float shell = radius + altitude;
	[branch] if (genera[0].x + genera[1].x + genera[2].x <= 0.0 || a_origin.z >= shell) return 0.0;
	const float t = Clouds::Sphere(a_origin, a_dir, shell).y;
	const float2 ground = Clouds::Sphere(a_origin, a_dir, radius);
	const float limit = 2.0 * CloudShell.w;
	[branch] if (t <= 0.0 || t > limit || (ground.x > 0.0 && ground.x < t)) return 0.0;
	const float3 position = a_origin + a_dir * t;
	const float r = length(position);
	const float3 up = position / r;
	const float mu = max(dot(up, a_dir), 0.02);
	const float2 drift = CloudCamera.xy + a_dir.xy * t + CloudWind.xy;
	const float2 field = SheetFields(drift, patchOffset);
	// The footprint's geometric mean across and along the view (the ray grazes the sheet toward the horizon).
	uint width, height, slices, mips;
	HighCloudTextures.GetDimensions(0, width, height, slices, mips);
	const float texel = tile / width;
	const float lod = max(log2(t * a_pixelAngle / sqrt(mu) / texel), 0.0);
	// The light: the sun until it sets for the cloud tops, then the moon (March).
	const Atmosphere::Frame f = Atmosphere::MakeFrame(FO4SharedData::AtmosphereData);
	const float3 sunDir = f.skySun;
	const float3 moonDir = f.moonDirection;
	const float skyScale = f.skyRadianceScale / Clouds::PI;
	const bool sunLit = sunDir.z > -0.055;
	const float3 lightDir = sunLit ? sunDir : moonDir;
	// The middle sheet's light passes the high sheet (SheetOpticalDepth).
	const float3 lightIlluminance = (sunLit ? f.sunIlluminance : f.moonIlluminance * smoothstep(-0.055, -0.12, sunDir.z)) * skyScale *
	                                exp(-SheetOpticalDepth(float3(CloudCamera.xy + a_dir.xy * t, altitude), lightDir, 0.05));
	// Self-shadowing: the sheet's thickness toward the light, from here and one blurred sample where a light ray crosses
	// the middle of a 0.4 km slab (HDRP marches the map; one sample along the light drew no streaks in the prototype).
	const float elevation = max(dot(up, lightDir), 0.05);
	const float run = min(0.2 * sqrt(1.0 - elevation * elevation) / elevation, 3.0);
	const float2 toward = normalize(lightDir.xy + float2(1e-5, 0.0)) * run;
	// The genera's optical depths here and toward the light, and their own shading weighted by their optical depth.
	// The high sheet's genera weigh their pristine crystals by their optical depth too (CloudIceGenera, by slot).
	// The share of it in veils (stratiform genera, SheetGenera's form 0), likewise.
	float depth = 0.0, farDepth = 0.0, shading = 0.0, pristine = 0.0, veil = 0.0;
	[unroll] for (int k = 0; k < 3; ++k)
	{
		const float2 own = GenusDepth(genera[k], field, drift / tile, lod);
		[branch] if (own.x <= 0.0) continue;
		depth += own.x;
		farDepth += GenusDepth(genera[k], field, (drift + toward) / tile, lod + 2.5).x;
		shading += own.x * own.y;
		pristine += own.x * CloudIceGenera[k];
		veil += own.x * (1.0 - genera[k].w);
	}
	[branch] if (depth <= 0.0) return 0.0;
	const bool peakFree = a_peakFree && CloudTypes.w < 1.0;
	const float share = peakFree ? CloudTypes.w : 1.0;
	const float opacity = 1.0 - exp(-share * depth / mu);
	const float lightDepth = (0.5 * depth + 0.5 * farDepth) / elevation;
	const float lightCos = dot(a_dir, lightDir);
	// The clouds' light model (MultipleScattering), the sheet seen at its middle. Its field (inside), how much cloud lies about the
	// point to send the diffused light back: 1 - exp(-optical depth) of the slab, the share of the light it scatters at all
	// (the multiply scattered light grows with the optical depth while that is small), so a thin veil holds little diffused
	// light and a thick altostratus is deep inside (an estimate: the volumetric clouds' field is their uneroded density,
	// which a sheet has not). Closed where its genera are veils, broken where they come in patches and fibres; the
	// particles' asymmetry: droplets 0.85 in the middle sheet, ice 0.75 in the high one (the MODIS Collection 6 ice model,
	// severely roughened aggregated columns (Yang et al. 2013): g about 0.75 in the mid-visible (ACPD 15, 29455, 2015)).
	const float inside = 1.0 - exp(-share * depth);
	const float sheetG = a_sheet == 0 ? 0.85 : 0.75;
	const float multiple = CloudHigh.x > 0.5 ? inside * MultipleScatteringOctaves(lightDepth, sheetG, veil / depth, lightCos) :
	                                           MultipleScattering(inside, lightDepth, sheetG, veil / depth, lightCos);
	// The high sheet is ice: the ice crystals' phase function, with the halo, per channel.
	float3 phase = (peakFree ? Clouds::PhaseOutsidePeak(lightCos) : Clouds::Phase(lightCos, 1.0)).xxx;
	[branch] if (a_sheet == 1) phase = Clouds::IcePhase(lightCos, pristine / depth, peakFree);
	const float3 scatter = exp(-share * lightDepth) * phase + multiple;
	const float3 lightTransmittance = Atmosphere::SunTransmittance(AtmosphereTransmittance, LinearSampler, a_p, r, dot(position, lightDir) / r);
	// The light about the sheet without the sheets (texel 8): it does not take its own. Dimmed by the field
	// (SkyOcclusion); the volumetric clouds' height term stands for the cloud above a point within their thick layer, which
	// within a sheet is the slab the field already takes.
	const float3 ambient = AtmosphereAmbient.Load(int3(8, 0, 0)).rgb * CloudLighting.x * SkyOcclusion(inside);
	float3 light = lightIlluminance * lightTransmittance * scatter * Clouds::PI + ambient;
	// The textures' own light and shade over the lighting (0.5: the cloud's average).
	light *= lerp(1.0, shading / depth * 2.0, CloudHigh.w);
	a_t = t;
	const float reach = CloudCamera.w * saturate((limit - t) / (0.25 * limit));
	return float4(AirOver(light * opacity, opacity, a_dir, a_uv, a_mainView, t), opacity) * reach;
}

// One ray through the cloud shell: premultiplied radiance and transmittance (faded into the sky behind), the
// transmittance-weighted cloud depth (km) and the clouds' own opacity before the fade. a_jitter offsets the first step,
// a_lightJitter the near light samples within their segments (each its own random number); a_steps and a_lightSamples
// set the cost; a_uv is the ray's screen position where a_mainView (AirOver).
void March(float3 dir, float a_jitter, float a_lightJitter, float a_steps, float a_lightSamples, float a_pixelAngle, float2 a_uv, bool a_mainView, out float4 a_cloud, out float a_depth,
	out float a_opacity)
{
	const Atmosphere::Params p = Atmosphere::MakeParams(FO4SharedData::AtmosphereData);
	const float radius = CloudShell.z;
	const float bottom = radius + CloudShell.x, top = radius + Clouds::LayerTop();
	// The camera sits on top of the planet; noise positions use its absolute world position.
	const float3 origin = float3(0.0, 0.0, radius + max(CloudCamera.z, 0.0));

	float start = 0.0, end = 0.0;
	const float2 inner = Clouds::Sphere(origin, dir, bottom);
	const float2 outer = Clouds::Sphere(origin, dir, top);
	const float altitude = origin.z;
	if (altitude < bottom) {
		start = inner.y;
		end = outer.y;
	} else if (altitude < top) {
		start = 0.0;
		end = inner.x > 0.0 ? inner.x : outer.y;
	} else {
		start = outer.x;
		end = inner.x > 0.0 ? inner.x : outer.y;
	}
	const float2 ground = Clouds::Sphere(origin, dir, radius);
	if (ground.x > 0.0)
		end = min(end, ground.x);
	end = min(end, CloudShell.w);

	float3 radiance = 0.0;
	float transmittance = 1.0;
	float depthSum = 0.0;
	[branch] if (end > start && start >= 0.0 && CloudCamera.w > 0.0)
	{
		// Steps by the ray's path through the layer (HZD's view-angle count): a steep ray crosses the layer in a few km
		// and takes half the steps, a ray along the horizon (20 km and more for the default layer) all of them.
		const float steps = max(round(a_steps * lerp(0.5, 1.0, saturate((end - start) / (8.0 * (CloudShell.y - CloudShell.x))))), 8.0);
		// The cloud bodies' taller layer takes steps that grow with the distance (a constant share of it, about a constant
		// angle per pixel; Takram's clouds grow theirs by a factor per step), 50 m to 0.8 km. Over clear sky they double
		// after four samples outside every cloud's uneroded shape (Clouds::Bound, which the erosion only cuts into); the
		// long steps test that shape alone and back up half a step on it (HZD 2015's and Unity HDRP's cheap samples), so the
		// gaps the erosion cuts into a cloud and its thin edges are never stepped over. Long steps that tested the eroded
		// density skipped parts of small clouds and thin edges by each frame's start, which flickered and left small clouds
		// about 5 percent thinner (2026-12-03).
		const bool perspective = CloudShape.x > 0.5;
		const float growth = 0.01 * 64.0 / a_steps;
		// The steps' cap: twice the normal steps (the clouds' shapes take normal steps throughout).
		const float iterations = (perspective ? a_steps * 3.0 : steps) * 2.0;
		float dt = perspective ? clamp(start * growth, 0.05, 0.8) : (end - start) / steps;
		const float jitter = a_jitter;
		const Atmosphere::Frame f = Atmosphere::MakeFrame(FO4SharedData::AtmosphereData);
		const float3 sunDir = f.skySun;
		const float3 moonDir = f.moonDirection;
		// The sky behind carries the brightness the game's ambient implies (Frame.skyRadianceScale: pi times the user's
		// brightness times that match, up to 16 at night); the clouds' sun and moon light take the same scale, so they
		// keep their physical ratio to the sky around them instead of sinking below a lifted night sky.
		const float skyScale = f.skyRadianceScale / Clouds::PI;
		// One light: the sun until it sets for the cloud tops (SunTransmittance's soft planet shadow ends near 3 degrees
		// below the horizon at 4 km), then the moon, fading in so the switch does not pop; the other is negligible by day.
		// Its phase is fixed along the ray.
		const bool sunLit = sunDir.z > -0.055;
		const float3 lightDir = sunLit ? sunDir : moonDir;
		// The light as a brightness and a colour (white: the sun above the atmosphere has no colour of its own): the colour rides on the
		// atmosphere's transmittance below, so the march's light terms stay one channel wide (a float3 illuminance held
		// through the loop cost about 8 percent of the trace), and the deep light's retint toward the ambient starts from
		// the coloured light. White gives the one-channel code exactly.
		const float3 lightRgb = (sunLit ? f.sunIlluminance : f.moonIlluminance * smoothstep(-0.055, -0.12, sunDir.z)) * skyScale;
		const float lightPeak = max(lightRgb.r, max(lightRgb.g, lightRgb.b));
		const float3 lightColor = lightPeak > 0.0 ? lightRgb / lightPeak : 1.0;
		// The light passes the sheets above, once per ray where it enters the layer (W3.6 step 2).
		const float lightIlluminance =
			lightPeak * exp(-SheetOpticalDepth(float3(CloudCamera.xy + dir.xy * start, max(CloudCamera.z, 0.0) + dir.z * start), lightDir, 0.05));
		const float lightCos = dot(dir, lightDir);
		const float lightPhase = Clouds::Phase(lightCos, 1.0);
		// The light's transmittance through the atmosphere, refreshed every 5 km along the ray (it barely changes
		// within a cloud).
		float3 lightTransmittance = 0.0;
		float lightT = -1e9;
		// The sky light: under CloudOctaveLighting (CloudHigh.x > 0.5), ground-free upper-hemisphere ambient (texels 9, 1, 2, 10)
		// because ground bounce is integrated once below; otherwise the legacy full-sphere ambient (texels 0-3).
		const bool octaveLighting = CloudHigh.x > 0.5;
		const float3 ambient = octaveLighting ? CloudUpperSkyLight(dir) : CloudSkyLight(dir);
		const float3 upperSkyMean = octaveLighting ? (2.0 * AtmosphereAmbient.Load(int3(9, 0, 0)).rgb) : 0.0;
		const float extinction = CloudWeather.z;
		const float thickness = CloudShell.y - CloudShell.x;
		const float layerTop = top - radius;
		// A closed deck's mean density and its top (km above sea level; Clouds::DeckGradient's top, a fifth below it for the
		// cells' relief): the light's optical depth past the samples' reach. The deck only closes past half its share (the
		// coverage's remap of a profile and noise of about half): broken skies (very cloudy) have gaps the light comes through.
		// One definition with the cloud deck's light model (features/Atmosphere/src/CloudDeck.h LowDeck).
		const float deckDensity = f.deckMeanDensity;
		const float deckTop = f.deckTop;
		// Under octaveLighting, extend shadow reach to 3.2 km (2x legacy 1.6 km: spans cumulus bodies and nearby towers
		// without 3.7 km single-tap segments that stamped hard sunset cutouts from mip-0 weather-map outlines).
		const float lightReach = octaveLighting ? max(CloudMarch.z * 64.0, 2.4) : CloudMarch.z * exp2(a_lightSamples - 1.0);
		const float lightGrowth = octaveLighting ? pow(lightReach / max(CloudMarch.z, 1e-4), 1.0 / max(a_lightSamples - 1.0, 1.0)) : 2.0;
		float t = start + dt * jitter;
		float empty = 0.0;
		[loop] for (float i = 0.0; i < iterations && t < end; i += 1.0)
		{
			const bool longStep = perspective && empty >= 4.0;
			[branch] if (perspective)
				dt = clamp(t * growth, 0.05, 0.8) * (longStep ? 2.0 : 1.0);
			// The steps sample on their lattice, as Unreal's march does (VolumetricCloud.usf: one blue-noise start per pixel,
			// then whole steps): the start's offset alone spreads each step's samples evenly over the step across the frames,
			// the steps growing by a constant factor so it keeps its share of every step. An offset within each step,
			// frac(jitter + i * 0.618), came from the same jitter: the samples' spread then depended on the step's number, the
			// light at a cloud's surface on which step the surface fell in, and the history kept bands one step apart across
			// the lit faces (2026-12-09, refs/phases/cloud_stripes; with the lattice 48 steps look as 96 do).
			const float3 position = origin + dir * t;
			const float r = length(position);
			const float height = (r - bottom) / (top - bottom);
			const float3 world = float3(CloudCamera.xy + dir.xy * t, r - radius);
			// The noise filtered over the pixel's footprint at this distance (a distance-only mip, log2(1 + 0.3 t), blurred
			// clouds a few kilometres away two mips too far).
			const float footprint = t * a_pixelAngle * CloudLighting.w;
			// A long step tests the clouds' uneroded shape alone; in it, back up half of the step and go on with normal steps.
			[branch] if (longStep)
			{
				[branch] if (Clouds::Bound(world, height, footprint) > 0.0)
				{
					empty = 0.0;
					t -= dt * 0.5;
				}
				else
				{
					t += dt;
				}
				continue;
			}
			float bound, localHeight;
			const float density = Clouds::Density(world, height, footprint, false, transmittance > 0.3, bound, localHeight);
			[branch] if (density > 0.0)
			{
				empty = 0.0;
				// Optical depth toward the light (the moon once the sun is down): samples at geometric distances. With the light
				// erosion on (CloudDetail2.y), the samples take the edge erosion while a segment is shorter than about a sixth of
				// the detail noise's tile, the size of the lobes it carves, so the lobes shade one another (a lit and a shadowed
				// side to each; with the first sample alone the light saw only the smooth body and every lobe took the same
				// light); the longer segments span more than the detail's features and take the cheap density with its mean
				// erosion; past 70 percent opacity (behind the surface) all take the cheap density. Without it only the first sample
				// is eroded. Past 70 percent
				// opacity the light matters little: half the samples over the same reach (Schneider 2015 likewise turns to
				// cheap light samples in dense parts).
				const float lightSamples = transmittance > 0.3 ? a_lightSamples : max(ceil(a_lightSamples * 0.5), 2.0);
				const float stride = (a_lightSamples - 1.0) / max(lightSamples - 1.0, 1.0);
				float lightDepth = 0.0, previous = 0.0;
				[loop] for (float j = 0.0; j < lightSamples; j += 1.0)
				{
					const float distance = octaveLighting ? CloudMarch.z * pow(lightGrowth, j * stride) : CloudMarch.z * exp2(j * stride);
					const float segment = distance - previous;
					// The near segments take the density at a jittered point within them (the frames' offsets average out in
					// the history), not at their far end, which steps the optical depth with the position. The offset is its
					// own random number: drawn from the march's jitter, it was tied to where the view sample lies in its step,
					// so a point of a cloud got the same light samples in every frame and their error, large for segments of
					// optical depth ten, stayed in the history in bands at equal distance from the camera (horizontal stripes
					// across the lit faces looking up; 2026-12-09, refs/phases/cloud_stripes). The long segments read the
					// density filtered over their own length (the cheap reads below), already about their mean: they take
					// their midpoint, as all of Unreal's light samples do (VolumetricCloud.usf, ShadowJitterNorm 0.5), where a
					// random point only added grain.
					const float within = segment > CloudNoise.y * 0.15 ? 0.5 : frac(a_lightJitter + j * 0.618034 + i * 0.381966);
					const float along = previous + segment * within;
					const float3 samplePosition = world + lightDir * along;
					// UE 5.6 VolumetricCloud.usf L1132: exit once the shadow ray leaves the cloud layer.
					[branch] if (octaveLighting && ((lightDir.z >= 0.0 && samplePosition.z > layerTop) || (lightDir.z <= 0.0 && samplePosition.z < CloudShell.x))) break;
					const float sampleHeight = (samplePosition.z - CloudShell.x) / thickness;
					const bool cheap = CloudDetail2.y > 0.0 && transmittance > 0.3 ? segment > CloudNoise.y * 0.15 : j > 0.0;
					lightDepth += Clouds::Density(samplePosition, saturate(sampleHeight), max(footprint * 2.0, segment), cheap, false) * extinction * segment;
					previous = distance;
				}
				// Past the samples' reach a deck goes on: a low sun's ray through it still has most of the deck
				// ahead, which the samples miss, so a full overcast at sunset was lit from the side through its thin base and glowed
				// red throughout. The rest of the ray's path below the deck's top, at the deck's mean density.
				[branch] if (deckDensity > 0.0)
				{
					const float rest = (deckTop - world.z) / max(lightDir.z, 0.02) - lightReach;
					lightDepth += deckDensity * extinction * clamp(rest, 0.0, 40.0);
				}
				[branch] if (t - lightT > 5.0)
				{
					lightTransmittance = Atmosphere::SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, dot(position, lightDir) / r) * lightColor;
					lightT = t;
				}
				// Single scattering with plain Beer's law: the multiple scattering carries the light deep into a cloud and
				// through its thin edges (which Nubis 2017's attenuation clamp had done).
				const float beer = exp(-lightDepth);
				float multiple;
				float3 skyLight;
				[branch] if (octaveLighting)
				{
					multiple = MultipleScatteringOctaves(lightDepth, 0.85, f.deckShare, lightCos);
					// Ground-free upper-hemisphere sky light over the cloud's own vertical fraction (localHeight, fixing the
					// / 6.0 km crush bug), smoothly occluded inside dense cores by sqrt(1 - bound) (Nubis 2022, without B4d's
					// bound / 0.15 saturation cliff that caused sunset purple blotches).
					const float ao = lerp(1.0, sqrt(1.0 - saturate(bound)), CloudShade.z);
					skyLight = ambient * ao * lerp(CloudLighting.y, 1.0, saturate(localHeight));
					// Sole ground-bounce path (UE 5.6 VolumetricCloud.usf L973-1041): 3 x^2-spaced cheap samples straight down
					// to the shell bottom (capped at 3 km, gated to transmittance > 0.1), attenuated by the CloudDeck.h diffuse
					// slab transmittance 1 / (1 + 0.75 (1 - 0.85) groundDepth).
					[branch] if (CloudShade.y > 0.0 && transmittance > 0.1)
					{
						const float groundSpan = min(max(world.z - CloudShell.x, 0.0), 3.0);
						float groundDepth = 0.0;
						[branch] if (groundSpan > 0.01)
						{
							float prevG = 0.0;
							[loop] for (float g = 1.0; g <= 3.0; g += 1.0)
							{
								const float curG = (g / 3.0) * (g / 3.0);
								const float segG = (curG - prevG) * groundSpan;
								const float sampleZ = world.z - (prevG * groundSpan + 0.5 * segG);
								prevG = curG;
								const float3 gPos = float3(world.xy, sampleZ);
								const float gHeight = saturate((sampleZ - CloudShell.x) / thickness);
								groundDepth += Clouds::Density(gPos, gHeight, max(footprint * 2.0, segG), true, false) * extinction * segG;
							}
						}
						const float groundTrans = 1.0 / (1.0 + 0.75 * (1.0 - 0.85) * groundDepth);
						const float groundLit = sunLit ? f.deckGroundSun : f.deckGroundMoon;
						const float3 groundDirect = lightIlluminance * lightTransmittance * (groundLit * saturate(lightDir.z));
						const float3 groundSky = upperSkyMean * lerp(1.0, f.deckSkyTransmittance, f.deckShare);
						// Lower hemisphere solid angle (2*PI) * isotropic phase (1/(4*PI)) = 0.5 (FO4 radiance units).
						skyLight += 0.5 * CloudShade.y * (groundDirect + groundSky) * groundTrans;
					}
				}
				else
				{
					// The legacy B4d light model (MultipleScattering): the field is the uneroded density over CloudDetail3.z;
					// a deck closes over the share of the sky it covers.
					const float field = saturate(bound / max(CloudDetail3.z, 1e-3));
					multiple = MultipleScattering(field, lightDepth, 0.85, f.deckShare, lightCos);
					// The sky light, dimmed by the field (SkyOcclusion) and by height (the
					// bases see less of the sky). The ground's reflection of the sun lights the cloud from below (HDRP, UE5,
					// Takram), dimmed likewise: its albedo times the sun's irradiance on the ground, scattered evenly. Under a deck
					// the ground lies in its shadow: AtmosphereSky.cpp writes the single deck-transmitted ground share into
					// f.deckGroundSun / f.deckGroundMoon (1 without a deck).
					const float ao = SkyOcclusion(field);
					skyLight = ambient * ao * lerp(CloudLighting.y, 1.0, saturate(height));
					[branch] if (CloudShade.y > 0.0 && lightDir.z > 0.0)
					{
						const float groundLit = sunLit ? f.deckGroundSun : f.deckGroundMoon;
						skyLight += lightIlluminance * lightTransmittance * (CloudShade.y * groundLit * lightDir.z / (4.0 * Clouds::PI)) * Clouds::PI * ao;
					}
				}
				// FO4 radiance carries pi: a light of illuminance E scatters pi * E * phase.
				// The diffused light deep in a cloud has scattered many times and mixes the light about it: it turns from the sun's
				// colour toward the sky light's (keeping its strength) with the optical depth crossed, so thick decks and the bases
				// of large clouds take the white balance of the scene's own light (the weather's ambient) instead of the physical
				// sun's warmth, which lit a deck sepia under NAC's grey-blue skies. The colour of a lit face's light (sun and sky
				// together) barely moved it: at noon the sun's diffused light outshines the sky's tenfold.
				const float deepShare = CloudDetail3.y * (1.0 - exp(-lightDepth / 12.0));
				const float3 deepTint = lerp(lightTransmittance, CloudRetint(lightTransmittance, ambient), deepShare);
				float3 light = lightIlluminance * (lightTransmittance * beer * lightPhase + deepTint * multiple) * Clouds::PI + skyLight;
				[branch] if (CloudDetail2.z > 0.5)
				{
					// Development views: 1 the optical depth toward the light (red within 2, green within 10, blue within 50),
					// 2 the light alone, 3 the sky light alone, 4 the opacity alone (an even grey: the outline's sharpness).
					light = CloudDetail2.z < 1.5 ? lightIlluminance * float3(exp(-lightDepth / 2.0), exp(-lightDepth / 10.0), exp(-lightDepth / 50.0)) * 0.3 :
					        CloudDetail2.z < 2.5 ? lightIlluminance * (lightTransmittance * beer * lightPhase + deepTint * multiple) * Clouds::PI :
					        CloudDetail2.z < 3.5 ? skyLight :
					        CloudDetail2.z < 4.5 ? lightIlluminance * 0.08 :
					        CloudDetail2.z < 5.5 ? lightIlluminance * lightTransmittance * beer * lightPhase * Clouds::PI :
					                               lightIlluminance * deepTint * multiple * Clouds::PI;
				}
				const float sigma = density * extinction;
				const float step = exp(-sigma * dt);
				const float3 scattered = light * (1.0 - step);  // energy-conserving: (S - S * T_step) / sigma with S = sigma * light
				radiance += transmittance * scattered;
				depthSum += t * transmittance * (1.0 - step);
				transmittance *= step;
				// Zero transmittance on early-out (Unity HDRP hdrp_common.hlsl): breaking with non-zero residual transmittance
				// left opacity < 1 and leaked bright sun disc and night stars straight through opaque clouds.
				if (transmittance < 0.003) {
					transmittance = 0.0;
					break;
				}
			}
			else
			{
				// Inside a cloud's uneroded shape (a gap the erosion cuts, a thin edge) the sky is not clear.
				empty = bound > 0.0 ? 0.0 : empty + 1.0;
			}
			t += dt;
		}
	}
	const float opacity = 1.0 - transmittance;
	const float depth = opacity > 1e-4 ? depthSum / opacity : end;
	// Distant clouds sink into the sky behind them over the last quarter of their reach, where the dome's deck takes over.
	float reach = CloudCamera.w;
	[branch] if (opacity > 1e-4)
		reach *= saturate((CloudShell.w - depth) / (0.25 * CloudShell.w));
	[branch] if (opacity > 1e-4)
	{
		// The air and the weather's fog in front scatter their own light over the cloud, which keeps its opacity (AirOver).
		a_cloud = float4(AirOver(radiance, opacity, dir, a_uv, a_mainView, depth) * reach, 1.0 - opacity * reach);
	}
	else
	{
		a_cloud = float4(0.0, 0.0, 0.0, 1.0);
	}
	a_depth = depth;
	// The fade reveals the sky behind as the haze in front of a distant cloud; whatever lies beyond the atmosphere (stars,
	// moon, sun) stays behind the cloud's full opacity.
	a_opacity = opacity * CloudCamera.w;
	// The high layers behind the volumetric clouds (a camera below them): the middle sheet at 4.3 km tiling every 6.4 km, the
	// high one at 8.5 km every 8 km; the reprojection takes their distance where the volumetric clouds leave the sky clear.
	// (Behind a cloud the march found opaque, where the march stops, the layers do not show: skipped.) Their genera:
	// SheetGenera.
	float4 middle[3], upper[3];
	SheetGenera(0, middle);
	SheetGenera(1, upper);
	[branch] if (middle[0].x + middle[1].x + upper[0].x + upper[1].x + upper[2].x > 0.0 && opacity < 0.99)
	{
		float tMid, tHigh;
		const float4 mid = HighLayer(p, origin, dir, 0, a_pixelAngle, a_uv, a_mainView, false, tMid);
		const float4 high = HighLayer(p, origin, dir, 1, a_pixelAngle, a_uv, a_mainView, false, tHigh);
		// Behind the volumetric clouds' own transmittance, not their faded opacity: a distant cloud sinks into the haze in
		// front of it (the sky's colour), it does not turn transparent to the layers behind.
		const float through = 1.0 - opacity;
		const float covered = 1.0 - (1.0 - mid.a) * (1.0 - high.a);
		a_cloud.rgb += through * (mid.rgb + (1.0 - mid.a) * high.rgb);
		a_cloud.w = max(a_cloud.w - through * covered, 0.0);
		[branch] if (opacity <= 1e-4) a_depth = mid.a > 1e-3 ? tMid : (high.a > 1e-3 ? tHigh : a_depth);
		a_opacity = 1.0 - (1.0 - a_opacity) * (1.0 - mid.a) * (1.0 - high.a);
	}
}

[numthreads(8, 8, 1)] void CS_CloudTrace(uint2 a_id : SV_DispatchThreadID) {
	if (any(a_id >= (uint2)CloudViewport.xy))
		return;
	SetCoverage();
	// This frame's texel of the block (the history fills the other three by reprojection).
	const float2 uv = (a_id * 2.0 + CloudTemporal.xy + 0.5) / CloudViewport.zw;
	float4 cloud;
	float depth, opacity;
	const float3 dir = ViewRay(uv);
	// The history pixel's angular width.
	const float pixelAngle = length(ViewRay(uv + float2(1.0 / CloudViewport.z, 0.0)) - dir);
	// The march's start: a blue-noise tile across the pixels, stepped by the golden ratio once a refresh cycle (each
	// history texel's own samples then spread evenly over the cycles, as HDRP's accumulation index is the frame over
	// four), the cycle's four texels a quarter apart. Blue noise gives neighbouring rays starts as different as they can
	// be, so what is left of the march's noise in the history is fine-grained and the composite's B-spline read smooths
	// it. With each pixel's own random start (white across the pixels) the history kept texel-sized grain, redrawn about
	// every second, that showed as cells changing along drifting edges (2026-12-03). HDRP draws its offsets from a
	// blue-noise dithered sequence (Heitz et al. 2019), Takram's clouds from spatiotemporal blue noise.
	const uint frame = (uint)CloudNoise.w;
	const float jitter = frac(CloudBlueNoise.Load(int3(a_id & 127u, 0)) + (float)(frame >> 2) * 0.6180340 + (float)(frame & 3u) * 0.25);
	// The light samples' own dimension: the same tile half its period away, nearly uncorrelated with the
	// march's value at the same pixel yet blue across the pixels, stepped once a refresh cycle by the plastic constant's
	// reciprocal (the R2 sequence's first coordinate, Roberts 2018) so the pair (march, light) spreads over the cycles
	// instead of moving together. Each sampled dimension needs its own random number; shared, the error turns into
	// structure instead of noise (Pharr, Jakob and Humphreys, Physically Based Rendering, 4th ed., ch. 8).
	const float lightJitter = frac(CloudBlueNoise.Load(int3((a_id + 64u) & 127u, 0)) + (float)(frame >> 2) * 0.7548777 + (float)(frame & 3u) * 0.25);
	March(dir, jitter, lightJitter, CloudMarch.x, CloudMarch.y, pixelAngle, uv, true, cloud, depth, opacity);
	OutCloud[a_id] = cloud;
	// The sky dims what lies beyond the atmosphere by 1 - mask (Sky.hlsli CloudVisibility) and the composite again by the
	// clouds' transmittance (cloud.a). The mask holds only the share the composite leaves, so the two together dim it by
	// the clouds' full opacity once.
	OutDepth[a_id] = float2(depth, 1.0 - saturate((1.0 - opacity) / max(cloud.a, 1e-4)));
}

	// The history at twice the trace's resolution: each frame refreshes one texel of every 2x2 block from the trace, the
	// rest come from the previous history reprojected through the cloud depth, clamped to this frame's neighbourhood
	// (the trace texels around) so moving or changing clouds do not smear.
	[numthreads(8, 8, 1)] void CS_CloudReproject(uint2 a_id : SV_DispatchThreadID)
{
	if (any(a_id >= (uint2)CloudViewport.zw))
		return;
	const uint2 block = a_id / 2;
	const bool traced = all(a_id == block * 2 + (uint2)CloudTemporal.xy);
	const float2 uv = (a_id + 0.5) / CloudViewport.zw;
	const float4 exact = TraceTexture.Load(int3(min(block, (uint2)CloudViewport.xy - 1), 0));
	const float4 current = TraceTexture.SampleLevel(LinearSampler, uv, 0);
	const float2 exactDepth = TraceDepth.Load(int3(min(block, (uint2)CloudViewport.xy - 1), 0));
	const float2 currentDepth = TraceDepth.SampleLevel(LinearSampler, uv, 0);
	const float depth = currentDepth.x;
	float4 result = traced ? exact : current;
	float2 resultDepth = traced ? exactDepth : currentDepth;
	[branch] if (CloudTemporal.z > 0.5)
	{
		const float unitsToKm = Atmosphere::MakeFrame(FO4SharedData::AtmosphereData).unitsToKm;
		const float3 dir = ViewRay(uv);
		const float3 previousOffset = dir * (depth / unitsToKm) + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz;
		const float4 clip = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(previousOffset, 1.0));
		if (clip.w > 0.0) {
			const float2 previousUV = clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
			if (all(previousUV >= 0.0) && all(previousUV <= 1.0)) {
				// The clamp box at this texel's own position: the 3x3 boxes of the four nearest trace texels blended by its
				// bilinear weights. It equals the block's box at the trace texels' centres and changes smoothly between them;
				// one box per 2x2 block stepped at the blocks' edges, which showed as steps and clusters along cloud edges.
				const float2 position = uv * CloudViewport.xy - 0.5;
				const int2 origin = int2(floor(position)) - 1;
				const float2 f = position - floor(position);
				float4 texel[16];
				float opacityTexel[16];
				[unroll] for (int ty = 0; ty < 4; ++ty)
				{
					[unroll] for (int tx = 0; tx < 4; ++tx)
					{
						const int2 tap = clamp(origin + int2(tx, ty), 0, int2(CloudViewport.xy) - 1);
						texel[ty * 4 + tx] = TraceTexture.Load(int3(tap, 0));
						opacityTexel[ty * 4 + tx] = TraceDepth.Load(int3(tap, 0)).y;
					}
				}
				float4 low = 0.0, high = 0.0;
				float lowOpacity = 0.0, highOpacity = 0.0;
				[unroll] for (int cy = 0; cy < 2; ++cy)
				{
					[unroll] for (int cx = 0; cx < 2; ++cx)
					{
						float4 boxLow = 1e9, boxHigh = -1e9;
						float boxLowOpacity = 1e9, boxHighOpacity = -1e9;
						[unroll] for (int y = 0; y < 3; ++y)
						{
							[unroll] for (int x = 0; x < 3; ++x)
							{
								const int index = (cy + y) * 4 + cx + x;
								boxLow = min(boxLow, texel[index]);
								boxHigh = max(boxHigh, texel[index]);
								boxLowOpacity = min(boxLowOpacity, opacityTexel[index]);
								boxHighOpacity = max(boxHighOpacity, opacityTexel[index]);
							}
						}
						const float weight = (cx ? f.x : 1.0 - f.x) * (cy ? f.y : 1.0 - f.y);
						low += boxLow * weight;
						high += boxHigh * weight;
						lowOpacity += boxLowOpacity * weight;
						highOpacity += boxHighOpacity * weight;
					}
				}
				const float4 history = clamp(HistoryTexture.SampleLevel(LinearSampler, previousUV, 0), low, high);
				// The new sample's share: a traced texel's (HDRP's temporal accumulation factor is the history's share), the
				// others take a fifth of it from the trace's upsampling.
				const float fresh = 1.0 - CloudTypes.z;
				const float weight = traced ? fresh : 0.2 * fresh;
				result = lerp(history, result, weight);
				float2 historyDepth = HistoryDepth.SampleLevel(LinearSampler, previousUV, 0);
				historyDepth.y = clamp(historyDepth.y, lowOpacity, highOpacity);
				resultDepth = lerp(historyDepth, resultDepth, weight);
			}
		}
	}
	OutCloud[a_id] = result;
	OutDepth[a_id] = resultDepth;
}

// Optical depth of the cloud layer along the sun's ray through a world point (km), sampled at 12 points between the
// layer's base and top without the detail erosion.
float SunOpticalDepth(float3 a_point, float3 a_sunDir)
{
	// Where the ground's sun is the model's (CloudDetail3.w; W3.4) the surfaces' sun is the model's down to the horizon, so a sun
	// under 1.1 degrees crosses the layer as one at 1.1 degrees (already some 50 thicknesses: a deck stays opaque)
	// rather than leaving the surfaces unshadowed.
	[branch] if (CloudDetail3.w > 0.5 && a_sunDir.z >= 0.0 && a_sunDir.z < 0.02)
		a_sunDir = normalize(float3(a_sunDir.xy, 0.02 * length(a_sunDir.xy)));
	[branch] if (a_sunDir.z < 0.02) return 0.0;
	// The whole crossing of the layer by the sun's ray through the point (a point inside the layer counts the part below
	// it too: Cloud Shadows' shell point stands for the ground point under it).
	const float start = (CloudShell.x - a_point.z) / a_sunDir.z;
	const float end = (Clouds::LayerTop() - a_point.z) / a_sunDir.z;
	const float span = end - start;
	[branch] if (span <= 0.0) return 0.0;
	const float thickness = CloudShell.y - CloudShell.x;
	float depth = 0.0;
	[loop] for (float i = 0.0; i < 12.0; i += 1.0)
	{
		const float3 position = a_point + a_sunDir * (start + span * (i + 0.5) / 12.0);
		depth += Clouds::Density(position, (position.z - CloudShell.x) / thickness, span / 12.0, true);
	}
	// The beam that lights the scene crosses CloudTypes.w of it (the forward peak lights with the beam).
	return depth * CloudWeather.z * span / 12.0 * CloudTypes.w;
}

// The D3D cube face convention: the direction through (u, v) in [-1, 1] on a face.
float3 CubeDirection(uint a_face, float2 a_uv)
{
	switch (a_face) {
	case 0:
		return float3(1.0, -a_uv.y, -a_uv.x);
	case 1:
		return float3(-1.0, -a_uv.y, a_uv.x);
	case 2:
		return float3(a_uv.x, 1.0, a_uv.y);
	case 3:
		return float3(a_uv.x, -1.0, -a_uv.y);
	case 4:
		return float3(a_uv.x, -a_uv.y, 1.0);
	default:
		return float3(-a_uv.x, -a_uv.y, -1.0);
	}
}

// Cloud Shadows' lookup (CloudShadows.hlsli): a surface point moves along the sun to a shell 2 km above the camera,
// and the cube holds the clouds' occlusion in that point's direction from the camera. Filled from the volumetric layer,
// the surfaces' shadows follow the volumetric clouds. The occlusion is taken along the direction the lookup follows
// (CLOUD_SHADOWS_SUN_DIRECTION, FO4/ShadowSamplingConsumer.hlsli: the drawn disc), not the sky's raised sun, or the
// shadows would fall where no lookup finds them.
[numthreads(8, 8, 1)] void CS_CloudShadowCube(uint3 a_id : SV_DispatchThreadID) {
	uint size, height, faces;
	OutShadowCube.GetDimensions(size, height, faces);
	if (any(a_id.xy >= size) || a_id.z >= 6)
		return;
	SetCoverage();
	float3 dir = normalize(CubeDirection(a_id.z, (a_id.xy + 0.5) / size * 2.0 - 1.0));
	// Where the ground's sun is the model's the band under 0.6 degrees holds the occlusion just above it: a low sun's lookups end there.
	[branch] if (CloudDetail3.w > 0.5 && dir.z <= 0.01)
		dir = normalize(float3(dir.xy, 0.0101 * max(length(dir.xy), 1e-3)));
	float occlusion = 0.0;
	const float3 sun = FO4SharedData::SunDiscDirection.xyz;
	[branch] if (dir.z > 0.01 && CloudCamera.w > 0.0 && dot(sun, sun) > 0.25)
	{
		// Cloud Shadows' shell: 2 km above a planet of 6371 km, the camera on its surface.
		const float radius = 6371.0, shell = 2.0;
		const float b = radius * dir.z;
		const float t = -b + sqrt(max(b * b + (radius + shell) * (radius + shell) - radius * radius, 0.0));
		const float3 offset = dir * t;
		const float3 world = float3(CloudCamera.xy + offset.xy, max(CloudCamera.z, 0.0) + offset.z);
		// The sheets above join the volumetric layer (W3.6 step 2), read at about the cube texel's size.
		occlusion = (1.0 - exp(-SunOpticalDepth(world, normalize(sun)) - SheetOpticalDepth(world, normalize(sun), 0.1))) * CloudCamera.w;
	}
	OutShadowCube[a_id] = occlusion;
}

	// The world-anchored cloud shadow map (FO4/Atmosphere/Clouds.hlsli): the sun's transmittance through the layer from
	// each ground point (on the camera's plane). x origin, y origin (km), z extent (km), w first row; CloudTemporal.w size.
	[numthreads(8, 8, 1)] void CS_CloudShadowMap(uint2 a_id : SV_DispatchThreadID)
{
	uint size, height;
	OutShadowMap.GetDimensions(size, height);
	const uint row = a_id.y + (uint)CloudTemporal.w;
	if (a_id.x >= size || row >= size)
		return;
	SetCoverage();
	const float2 ground = CloudShadowMapView.xy + ((float2(a_id.x, row) + 0.5) / size - 0.5) * CloudShadowMapView.z;
	const float3 world = float3(ground, max(CloudCamera.z, 0.0));
	const float3 sun = Atmosphere::MakeFrame(FO4SharedData::AtmosphereData).skySun;
	OutShadowMap[uint2(a_id.x, row)] = exp(-(SunOpticalDepth(world, sun) + SheetOpticalDepth(world, sun, CloudShadowMapView.z / size)) * CloudCamera.w);
}

// The clouds over the sky in the reflection cube (the sky shader composites them over its dome while the host renders
// the cube): premultiplied radiance and opacity (an unbound cube reads as no cloud), one face a frame
// (CloudShadowMapView.w), fewer steps than the screen.
[numthreads(8, 8, 1)] void CS_CloudCube(uint2 a_id : SV_DispatchThreadID) {
	uint size, height, faces;
	OutCloudCube.GetDimensions(size, height, faces);
	if (any(a_id >= size))
		return;
	SetCoverage();
	const uint face = (uint)CloudShadowMapView.w;
	const float3 dir = normalize(CubeDirection(face, (a_id + 0.5) / size * 2.0 - 1.0));
	float4 cloud = float4(0.0, 0.0, 0.0, 1.0);
	float depth, opacity;
	[branch] if (dir.z > -0.05)
		March(dir, 0.5, 0.5, 32.0, 3.0, 2.0 / size, 0.0, false, cloud, depth, opacity);
	OutCloudCube[uint3(a_id, face)] = float4(cloud.rgb, 1.0 - cloud.a);
}

	// The middle and high sheets in the sky ambient's 64 directions (LutCS.hlsl CS_SkyAmbient, the next frame), drawn from the
	// camera as the sky draws them, the high one behind the middle one, each read at a stratum's footprint (its textures'
	// mean over it); texel 64 their opacity along the sun (x) and the moon (y) from the camera, as Cloud Shadows takes them
	// (SheetOpticalDepth). Since weather framework W3.6 step 2 the ambient then holds the light the sheets
	// scatter down and loses the sky they hide, from the one optical depth field the sky draws.
	[numthreads(64, 1, 1)] void CS_SheetSky(uint a_index : SV_GroupIndex)
{
	const Atmosphere::Params p = Atmosphere::MakeParams(FO4SharedData::AtmosphereData);
	const float3 origin = float3(0.0, 0.0, CloudShell.z + max(CloudCamera.z, 0.0));
	const float3 dir = Atmosphere::AmbientDirection(a_index);
	float tMid, tHigh;
	const float4 mid = HighLayer(p, origin, dir, 0, Atmosphere::kAmbientStratum, 0.0, false, true, tMid);
	const float4 high = HighLayer(p, origin, dir, 1, Atmosphere::kAmbientStratum, 0.0, false, true, tHigh);
	OutSheetSky[uint2(a_index, 0)] = float4(mid.rgb + (1.0 - mid.a) * high.rgb, 1.0 - (1.0 - mid.a) * (1.0 - high.a));
	[branch] if (a_index == 0)
	{
		const Atmosphere::Frame f = Atmosphere::MakeFrame(FO4SharedData::AtmosphereData);
		const float3 here = float3(CloudCamera.xy, max(CloudCamera.z, 0.0));
		OutSheetSky[uint2(64, 0)] = float4(1.0 - exp(-SheetOpticalDepth(here, f.skySun, 1.0)), 1.0 - exp(-SheetOpticalDepth(here, f.moonDirection, 1.0)), 0.0, 0.0);
	}
}

// Cloud Shadows' cube (any size) from the small occlusion cube, every frame: Cloud Shadows rewrites its cube from the
// 2D layers' draws each frame.
[numthreads(8, 8, 1)] void CS_CloudShadowCubeCopy(uint3 a_id : SV_DispatchThreadID) {
	uint size, height, faces;
	OutShadowCube.GetDimensions(size, height, faces);
	if (any(a_id.xy >= size) || a_id.z >= 6)
		return;
	const float3 dir = normalize(CubeDirection(a_id.z, (a_id.xy + 0.5) / size * 2.0 - 1.0));
	OutShadowCube[a_id] = OcclusionCube.SampleLevel(LinearSampler, dir, 0);
}
