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
// own shading; slices 0-3 altocumulus.
Texture2DArray<float2> HighCloudTextures : register(t11);
// The genera without a photograph choice of their own (W3.6; VolumetricClouds.cpp EnsureUpperGenera):
// altostratus, cirrus, cirrostratus and cirrocumulus, R and G as HighCloudTextures, its size.
Texture2DArray<float2> UpperGeneraTextures : register(t13);
// The march's start offsets: a blue-noise tile, 128 x 128 (src/CloudBlueNoise.h, VolumetricClouds.cpp).
Texture2D<float> CloudBlueNoise : register(t12);
// Unit-intensity spatial cloud lightning glow (W6.1, lazily bound only during an active strike with CloudLightning on).
Texture2D<float> TraceLightning : register(t14);
Texture2D<float> HistoryLightning : register(t15);
// Conservative SharedHiZMax depth pyramid for occluded-pixel early-out (bound in CS_CloudTrace only).
Texture2D<float> CloudHiZMax : register(t16);
// The atmosphere's lookups at t92-t97 (FO4/Atmosphere/Fog.hlsli: the transmittance, the sky view, the aerial perspective
// volume, the ambient, the froxel volume and the sky-fog cube), bound for the trace and the cube as the fog consumers
// bind them.
RWTexture2D<float4> OutCloud : register(u0);
RWTexture2D<float2> OutDepth : register(u1);
// The cloud shadows: Cloud Shadows' lookup cube (surfaces) and the light-space 3-channel Beer Shadow Map
// (UE 5.6 VolumetricCloud.usf) for 3D volumetric crepuscular rays across fog, aerial perspective and sky.
RWTexture2D<float4> OutBeerShadowMap : register(u2);
RWTexture2DArray<float> OutShadowCube : register(u3);
// Unit-intensity spatial lightning glow output (1/4-res trace in CS_CloudTrace, 1/2-res history in CS_CloudReproject).
RWTexture2D<float> OutLightning : register(u4);

cbuffer BeerShadow : register(b1)
{
	float4 BsmAnchor;  // xyz camera-relative snapped anchor (km), w near-plane distance toward sun (km)
	float4 BsmRight;   // xyz unit horizontal light-right basis, w orthographic extent (km)
	float4 BsmUp;      // xyz unit light-up basis, w texel resolution
	float4 BsmLight;   // xyz unit sun direction (toward sun), w far-plane depth (km)
};
// The clouds for the sky's reflection cube (premultiplied radiance, transmittance), one face a frame.
RWTexture2DArray<float4> OutCloudCube : register(u5);
// The sheets in the sky ambient's directions (CS_SheetSky; LutCS.hlsl SheetSky).
RWTexture2D<float4> OutSheetSky : register(u6);

// Ground-free upper-hemisphere sky light on a cloud seen along a_dir (FO4 units, with CloudAmbient): reads
// LutCS.hlsl texels 9 (M0_sky) and 1, 2, 10 (M1_sky) so ground bounce is never double-counted with the cloud's own
// ground-hemisphere integral. The L1 directional term (CloudLighting.z) draws the mean toward a surface facing back
// along the view; kept above a tenth of the mean when a lopsided sky overshoots.
float3 CloudUpperSkyLight(float3 a_dir)
{
	const float3 mean = AtmosphereAmbient.Load(int3(9, 0, 0)).rgb;
	float3 sky = mean;
	[branch] if (CloudLighting.z > 0.0)
	{
		const float3 n = -a_dir;
		const float3 moment = AtmosphereAmbient.Load(int3(1, 0, 0)).rgb * n.x + AtmosphereAmbient.Load(int3(2, 0, 0)).rgb * n.y + AtmosphereAmbient.Load(int3(10, 0, 0)).rgb * n.z;
		sky = lerp(mean, max(mean + 2.0 * moment, 0.1 * mean), CloudLighting.z);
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
float3 AirOver(float3 a_radiance, float a_opacity, float3 a_dir, float2 a_uv, bool a_mainView, float a_distance, out float a_airTransmittance)
{
	float3 radiance = a_radiance;
	float airTrans = 1.0;
	[branch] if (a_mainView && Atmosphere::FogActive())
	{
		const float4 aerial = Atmosphere::Aerial(a_uv, a_distance);
		radiance = radiance * aerial.a + aerial.rgb * a_opacity;
		airTrans *= aerial.a;
	}
	float transmittance;
	float3 inscatter;
	Atmosphere::SkyFogTo(a_dir, a_uv, a_mainView, a_distance, transmittance, inscatter);
	a_airTransmittance = airTrans * transmittance;
	return radiance * transmittance + inscatter * a_opacity;
}

float3 AirOver(float3 a_radiance, float a_opacity, float3 a_dir, float2 a_uv, bool a_mainView, float a_distance)
{
	float unusedTrans;
	return AirOver(a_radiance, a_opacity, a_dir, a_uv, a_mainView, a_distance, unusedTrans);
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
	const uint mask = uint(CloudUpperGenera.z + 0.5);
	[branch] if (a_sheet == 0)
	{
		a_genera[0] = float4(CloudMiddleGenera.xy, CloudSheets.x, 1.0);
		a_genera[1] = float4(CloudMiddleGenera.zw, -(1.0 + float(mask & 1u)), 0.0);
		a_genera[2] = float4(0.0, 0.0, 0.0, 1.0);
	}
	else
	{
		a_genera[0] = float4(CloudHighGenera.xy, -(3.0 + float((mask >> 1) & 1u)), 1.0);
		a_genera[1] = float4(CloudHighGenera.zw, -(5.0 + float((mask >> 2) & 1u)), 0.0);
		a_genera[2] = float4(CloudUpperGenera.xy, -(7.0 + float((mask >> 3) & 1u)), 1.0);
	}
}

// Minimum camera-space sunDir.z where a cloud top at altitude a_topKm, up to a_reachKm toward the sun, still receives
// non-zero SunTransmittance (Lut.hlsli soft planet shadow ends at horizonMu - 0.02). Switching to moonlight below this
// threshold guarantees sun radiance has already smoothly reached zero everywhere in the layer (zero single-frame pop).
float CloudSunEnd(float a_radius, float a_topKm, float a_reachKm)
{
	const float rTop = a_radius + max(a_topKm, 0.1);
	const float horizonMu = -sqrt(max(1.0 - (a_radius * a_radius) / (rTop * rTop), 0.0));
	return horizonMu - 0.02 - a_reachKm / max(a_radius, 1.0);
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
// 0 while the sheets do not draw (CloudSheets.z).
float SheetOpticalDepth(float3 a_point, float3 a_lightDir, float a_footprint)
{
	[branch] if (CloudSheets.z < 0.5) return 0.0;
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
	// The beam that lights the scene crosses CloudOptions.z of it (the forward peak lights with the beam).
	return depth * CloudOptions.z;
}

// Multi-scattering octaves (Wrenninge et al. 2013, van de Hulst 1974 transport extinction 1 - g = 0.15, Hillaire 2016
// s5.7 dual-lobe phase, UE 5.6 VolumetricCloud MultiScatteringOcclusion in [0.25, 0.50]), shared by the volumetric low
// clouds (March) and the photographic sheets (HighLayer): kB = 0.35 puts b2 = 0.1225 near 1 - g so backlit rims at
// tau = 3..30 retain real forward-peaked multi-scattered sunlight; forward asymmetries follow exact droplet convolution
// powers g^2 (0.7225) and g^4 (0.522), with dual-lobe back-scatter weights (0.48 / 0.30, kM = 2.45, kA = 0.55) matched
// jointly to backlit slab MC and 3D cumulus sphere MC. Under a closed horizontal deck (a_closed -> 1, no lateral escape),
// multiple scattering converges to CloudDeck.h's delta-Eddington slab transmittance (1 / PI) / (1 + 0.75 (1 - g) tau).
float MultipleScatteringOctaves(float a_lightDepth, float a_g, float a_closed, float a_lightCos)
{
	static const float kM = 2.45, kA = 0.55, kB = 0.35;
	const float b1 = kB, b2 = kB * kB, b3 = b2 * kB;
	const float g1 = a_g * a_g;
	const float g2 = g1 * g1;
	const float g3 = 0.15 * (a_g / 0.85);
	const float p1 = lerp(Clouds::HenyeyGreenstein(g1, a_lightCos), Clouds::HenyeyGreenstein(-0.25, a_lightCos), 0.48);
	const float p2 = lerp(Clouds::HenyeyGreenstein(g2, a_lightCos), Clouds::HenyeyGreenstein(-0.15, a_lightCos), 0.30);
	const float p3 = Clouds::HenyeyGreenstein(g3, a_lightCos);
	const float broken = kM * (exp(-b1 * a_lightDepth) * p1 + kA * exp(-b2 * a_lightDepth) * p2 + kA * kA * exp(-b3 * a_lightDepth) * p3);
	const float slab = (1.0 / Clouds::PI) / (1.0 + 0.75 * (1.0 - a_g) * a_lightDepth);
	return CloudMarch.w * lerp(broken, slab, saturate(a_closed));
}

// Delta-M forward diffraction multiple scattering (Wiscombe 1977; van de Hulst 1980 HG convolution semigroup):
// water droplets and ice crystals scatter f = 1 - w_D (0.5018 for 20 um droplets, Jendersie & d'Eon 2023) of their
// extinction into the narrow forward diffraction cone. The collimated flux remaining in that forward cone after
// optical depth tau is exp(-w_D * tau) - exp(-tau) (unscattered + diffracted beam minus unscattered beam), which
// vanishes as tau -> 0 and peaks at tau = 1.4..8 along backlit cloud edges. Each forward diffraction convolves the
// HG peak g_0 -> g_0^(1 + f * tau), floored at 0.85 so it stays orthogonal to the wide-angle octaves above.
float DeltaMForwardScatter(float a_lightDepth, float a_lightCos)
{
	const float wD = CloudPhase.w;
	const float fDiff = 1.0 - wD;
	const float beam = max(exp(-wD * a_lightDepth) - exp(-a_lightDepth), 0.0);
	const float gDiff = max(pow(max(CloudPhase.x, 1e-4), 1.0 + min(fDiff * a_lightDepth, 30.0)), 0.85);
	return fDiff * beam * Clouds::HenyeyGreenstein(gDiff, a_lightCos);
}

// The sky light's occlusion by cloud solidity (Nubis 2022: sqrt(1 - field), scaled by CloudShade.y).
float SkyOcclusion(float a_field)
{
	return lerp(1.0, sqrt(1.0 - saturate(a_field)), CloudShade.y);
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
	// The light: the sun until SunTransmittance reaches zero across the entire sheet (spherical horizon + soft shadow
	// + horizon reach), then the moon fading in smoothly from zero.
	const Atmosphere::Frame f = Atmosphere::MakeFrame(FO4SharedData::AtmosphereData);
	const float3 sunDir = f.skySun;
	const float3 moonDir = f.moonDirection;
	const float skyScale = f.skyRadianceScale / Clouds::PI;
	const float sunEnd = CloudSunEnd(radius, altitude, limit);
	const bool sunLit = sunDir.z > sunEnd;
	const float3 lightDir = sunLit ? sunDir : moonDir;
	// The middle sheet's light passes the high sheet (SheetOpticalDepth).
	const float3 lightIlluminance = (sunLit ? f.sunIlluminance : f.moonIlluminance * smoothstep(sunEnd, sunEnd - 0.065, sunDir.z)) * skyScale *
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
	const bool peakFree = a_peakFree && CloudOptions.z < 1.0;
	const float share = peakFree ? CloudOptions.z : 1.0;
	const float opacity = 1.0 - exp(-share * depth / mu);
	const float lightDepth = (0.5 * depth + 0.5 * farDepth) / elevation;
	const float lightCos = dot(a_dir, lightDir);
	// Unified cloud scattering model (MultipleScatteringOctaves), the sheet seen at its middle. Its solidity factor
	// (inside = 1 - exp(-tau)) scales multiple scattering smoothly to zero in optically thin veils; closed where its
	// genera are veils, broken where they come in patches and fibres; particle asymmetry: droplets 0.85 in the middle
	// sheet, ice 0.75 in the high one (MODIS Collection 6 ice model, Yang et al. 2013: g about 0.75 in the mid-visible).
	const float inside = 1.0 - exp(-share * depth);
	const float sheetG = a_sheet == 0 ? 0.85 : 0.75;
	const float multiple = inside * MultipleScatteringOctaves(lightDepth, sheetG, veil / depth, lightCos);
	// The high sheet is ice: the ice crystals' phase function, with the halo, per channel.
	float3 phase = (peakFree ? Clouds::PhaseOutsidePeak(lightCos) : Clouds::Phase(lightCos, 1.0)).xxx;
	[branch] if (a_sheet == 1) phase = Clouds::IcePhase(lightCos, pristine / depth, peakFree);
	const float forwardDiff = peakFree ? 0.0 : DeltaMForwardScatter(lightDepth, lightCos);
	const float3 scatter = exp(-share * lightDepth) * phase + forwardDiff + multiple;
	const float3 lightTransmittance = Atmosphere::SunTransmittance(AtmosphereTransmittance, LinearSampler, a_p, r, dot(position, lightDir) / r);
	// The light about the sheet without the sheets (texel 8): it does not take its own. Dimmed by the field
	// (SkyOcclusion); the volumetric clouds' height term stands for the cloud above a point within their thick layer, which
	// within a sheet is the slab the field already takes.
	const float3 ambient = AtmosphereAmbient.Load(int3(8, 0, 0)).rgb * CloudLighting.x * SkyOcclusion(inside);
	float3 light = lightIlluminance * lightTransmittance * scatter * Clouds::PI + ambient;
	// The textures' own light and shade over the lighting (0.5: the cloud's average).
	light *= lerp(1.0, shading / depth * 2.0, CloudSheets.y);
	a_t = t;
	const float reach = CloudCamera.w * saturate((limit - t) / (0.25 * limit));
	return float4(AirOver(light * opacity, opacity, a_dir, a_uv, a_mainView, t), opacity) * reach;
}

// One ray through the cloud shell: premultiplied radiance and transmittance (faded into the sky behind), the
// transmittance-weighted cloud depth (km) and the clouds' own opacity before the fade. a_jitter offsets the first step,
// a_lightJitter the near light samples within their segments (each its own random number); a_steps and a_lightSamples
// set the cost; a_uv is the ray's screen position where a_mainView (AirOver).
void March(float3 dir, float a_jitter, float a_lightJitter, float a_steps, float a_lightSamples, float a_pixelAngle, float2 a_uv, bool a_mainView, out float4 a_cloud, out float a_depth,
	out float a_opacity, out float a_lightning)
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
	float lightningGlow = 0.0;
	const float4 lightningPos = FO4SharedData::WeatherLightningPos;
	const bool hasLightning = lightningPos.w > 0.0;
	const float3 boltWorld = float3(CloudCamera.xy + lightningPos.xy, max(CloudCamera.z, 0.0) + lightningPos.z);
	const float boltRadius2 = lightningPos.w * lightningPos.w;
	[branch] if (end > start && start >= 0.0 && CloudCamera.w > 0.0)
	{
		// Perspective steps grow with distance (about a constant angle per pixel; Takram), 50 m to 0.8 km. Over clear
		// sky they double after four samples outside every cloud's conservative bound (Clouds::Bound, which 3D erosion
		// only cuts into); long steps test that bound alone and back up half a step on entry (HZD 2015 / HDRP cheap
		// stepping), so gaps and thin edges are never skipped.
		Clouds::g_vFovRad = a_mainView ? max(2.0 * atan(1.0 / max(abs(FrameBuffer::CameraProjUnjittered._22), 0.1)), 0.2) : 1.57;
		const float growth = 0.01 * 64.0 / a_steps;
		const float iterations = a_steps * 6.0;
		float dt = clamp(start * growth, 0.05, 0.8);
		const float jitter = a_jitter;
		const Atmosphere::Frame f = Atmosphere::MakeFrame(FO4SharedData::AtmosphereData);
		const float3 sunDir = f.skySun;
		const float3 moonDir = f.moonDirection;
		// The sky behind carries the brightness the game's ambient implies (Frame.skyRadianceScale: pi times the user's
		// brightness times that match, up to 16 at night); the clouds' sun and moon light take the same scale, so they
		// keep their physical ratio to the sky around them instead of sinking below a lifted night sky.
		const float skyScale = f.skyRadianceScale / Clouds::PI;
		// One light: the sun until SunTransmittance reaches zero across the cloud tops up to CloudShell.w, then the moon
		// fading in smoothly so twilight switches never pop even for tall cumulonimbus tops.
		const float sunEnd = CloudSunEnd(radius, CloudShell.y, CloudShell.w);
		const bool sunLit = sunDir.z > sunEnd;
		const float3 lightDir = sunLit ? sunDir : moonDir;
		// The light as a brightness and a colour (white: the sun above the atmosphere has no colour of its own): the colour rides on the
		// atmosphere's transmittance below, so the march's light terms stay one channel wide (a float3 illuminance held
		// through the loop cost about 8 percent of the trace), and the deep light's retint toward the ambient starts from
		// the coloured light. White gives the one-channel code exactly.
		const float3 lightRgb = (sunLit ? f.sunIlluminance : f.moonIlluminance * smoothstep(sunEnd, sunEnd - 0.065, sunDir.z)) * skyScale;
		const float lightPeak = max(lightRgb.r, max(lightRgb.g, lightRgb.b));
		const float3 lightColor = lightPeak > 0.0 ? lightRgb / lightPeak : 1.0;
		// The light passes the sheets above, once per ray where it enters the layer (W3.6 step 2).
		const float lightIlluminance =
			lightPeak * exp(-SheetOpticalDepth(float3(CloudCamera.xy + dir.xy * start, max(CloudCamera.z, 0.0) + dir.z * start), lightDir, 0.05));
		const float lightCos = dot(dir, lightDir);
		const float lightPhase = Clouds::Phase(lightCos, 1.0);
		// The light's transmittance through the atmosphere, refreshed every 1.5 km along the ray or 250 m in altitude
		// so low-sun vertical colour gradients from cloud base to cloud top stay accurate.
		float3 lightTransmittance = 0.0;
		float lightT = -1e9;
		float lightR = -1e9;
		// Ground-free upper-hemisphere sky ambient (texels 9, 1, 2, 10); ground bounce is integrated once below.
		const float3 ambient = CloudUpperSkyLight(dir);
		const float3 upperSkyMean = 2.0 * AtmosphereAmbient.Load(int3(9, 0, 0)).rgb;
		const float extinction = CloudWeather.z;
		const float thickness = max(top - bottom, 0.3);
		const float layerTop = top - radius;
		// A closed deck's mean density and its top (km above sea level): the light's optical depth past the samples' reach.
		// One definition with the cloud deck's light model (features/Atmosphere/src/CloudDeck.h LowDeck).
		const float deckDensity = f.deckMeanDensity;
		const float deckTop = f.deckTop;
		// 3.2 km geometric shadow reach spans cumulus bodies and nearby towers without stamping hard long-range cutouts.
		const float lightReach = max(CloudMarch.z * 64.0, 2.4);
		const float lightGrowth = pow(lightReach / max(CloudMarch.z, 1e-4), 1.0 / max(a_lightSamples - 1.0, 1.0));
		float t = start + dt * jitter;
		float empty = 0.0;
		[loop] for (float i = 0.0; i < iterations && t < end; i += 1.0)
		{
			const bool longStep = empty >= 4.0;
			dt = clamp(t * growth, 0.05, 0.8) * (longStep ? 2.0 : 1.0);
			// The steps sample on their lattice, as Unreal's march does (VolumetricCloud.usf: one blue-noise start per pixel,
			// then whole steps): the start's offset alone spreads each step's samples evenly over the step across the frames,
			// the steps growing by a constant factor so it keeps its share of every step.
			const float3 position = origin + dir * t;
			const float r = length(position);
			const float height = (r - bottom) / (top - bottom);
			const float3 world = float3(CloudCamera.xy + dir.xy * t, r - radius);
			// The noise filtered over the pixel's footprint at this distance.
			const float footprint = t * a_pixelAngle * CloudLighting.w;
			// A long step tests the clouds' conservative bound alone; in it, back up half of the step and go on with normal steps.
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
			const float density = Clouds::Density(world, height, footprint, false, a_mainView && transmittance > 0.3, bound, localHeight);
			[branch] if (density > 0.0)
			{
				empty = 0.0;
				// Optical depth toward the light (the moon once the sun is down): samples at geometric distances. With
				// CloudShade.w > 0, near segments within a lobe's scale take 3DCells_128 erosion so lobes shade one another;
				// longer segments and samples past 70% opacity take cheap mean erosion.
				const float lightSamples = transmittance > 0.3 ? a_lightSamples : max(ceil(a_lightSamples * 0.5), 2.0);
				const float stride = (a_lightSamples - 1.0) / max(lightSamples - 1.0, 1.0);
				float lightDepth = 0.0, previous = 0.0;
				const float detailSpan = 0.09 * max(CloudVolume.y, 0.5);
				[loop] for (float j = 0.0; j < lightSamples; j += 1.0)
				{
					const float distance = CloudMarch.z * pow(lightGrowth, j * stride);
					const float segment = distance - previous;
					// Near segments sample at a jittered point within them; long segments take their midpoint (UE 5.6
					// VolumetricCloud.usf ShadowJitterNorm 0.5) where random jitter only adds grain.
					const float within = segment > detailSpan ? 0.5 : frac(a_lightJitter + j * 0.618034 + i * 0.381966);
					const float along = previous + segment * within;
					const float3 samplePosition = world + lightDir * along;
					// UE 5.6 VolumetricCloud.usf L1132: exit once the shadow ray leaves the cloud layer.
					[branch] if ((lightDir.z >= 0.0 && samplePosition.z > layerTop) || (lightDir.z <= 0.0 && samplePosition.z < CloudShell.x)) break;
					const float sampleHeight = (samplePosition.z - CloudShell.x) / thickness;
					const bool cheap = CloudShade.w > 0.0 && transmittance > 0.3 ? segment > detailSpan : j > 0.0;
					lightDepth += Clouds::Density(samplePosition, saturate(sampleHeight), max(footprint * 2.0, segment), cheap, false) * extinction * segment;
					previous = distance;
				}
				// Past the samples' reach a deck goes on: spherical exit distance to the deck top, weighted by f.deckShare so
				// broken low-sun clouds (coverage 0.6..0.9) stay backlit while closed decks (deckShare = 1) never leak light.
				[branch] if (deckDensity > 0.0 && f.deckShare > 0.0)
				{
					const float deckExit = r < radius + deckTop ? max(Clouds::Sphere(position, lightDir, radius + deckTop).y, 0.0) : 0.0;
					lightDepth += deckDensity * f.deckShare * extinction * clamp(deckExit - lightReach, 0.0, 40.0);
				}
				[branch] if (t - lightT > 1.5 || abs(r - lightR) > 0.25)
				{
					lightTransmittance = Atmosphere::SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, dot(position, lightDir) / r) * lightColor;
					lightT = t;
					lightR = r;
				}
				// Single scattering with plain Beer's law + Delta-M forward diffraction + 4-octave transport multiple scattering.
				const float beer = exp(-lightDepth);
				const float forwardDiff = DeltaMForwardScatter(lightDepth, lightCos);
				const float multiple = MultipleScatteringOctaves(lightDepth, 0.85, f.deckShare, lightCos);
				// Ground-free upper-hemisphere sky light over the cloud's own vertical fraction (localHeight), smoothly
				// occluded inside dense billow cores by sqrt(1 - bound) (Nubis 2022).
				const float ao = SkyOcclusion(bound);
				float3 skyLight = ambient * ao * lerp(CloudLighting.y, 1.0, saturate(localHeight));
				// Sole ground-bounce path (UE 5.6 VolumetricCloud.usf L973-1041): 3 x^2-spaced cheap samples straight down
				// to the shell bottom (capped at 3 km, gated to transmittance > 0.1), attenuated by CloudDeck.h diffuse
				// slab transmittance 1 / (1 + 0.75 (1 - 0.85) groundDepth).
				[branch] if (CloudShade.x > 0.0 && transmittance > 0.1)
				{
					const float groundSpan = min(max(world.z - CloudShell.x, 0.0), 3.0);
					float groundDepth = 0.0;
					[branch] if (groundSpan > 0.01)
						groundDepth = Clouds::VolumeGroundColumnDepth(world, groundSpan, thickness, footprint);
					const float groundTrans = 1.0 / (1.0 + 0.75 * (1.0 - 0.85) * groundDepth);
					const float groundLit = sunLit ? f.deckGroundSun : f.deckGroundMoon;
					const float3 groundDirect = lightIlluminance * lightTransmittance * (groundLit * saturate(lightDir.z));
					const float3 groundSky = upperSkyMean * lerp(1.0, f.deckSkyTransmittance, f.deckShare);
					// Lower hemisphere solid angle (2*PI) * isotropic phase (1/(4*PI)) = 0.5 (FO4 radiance units); upward
					// nocturnal skyglow (f.nightSkyglow; 0 when NightSkyModel is off) illuminates cloud bases directly.
					skyLight += 0.5 * (CloudShade.x * (groundDirect + groundSky) + f.nightSkyglow) * groundTrans;
				}
				// FO4 radiance carries pi: a light of illuminance E scatters pi * E * phase. Forward-diffracted sunlight
				// stays in the direct solar beam's atmospheric colour (lightTransmittance), not the deep ambient retint.
				const float deepShare = CloudShade.z * (1.0 - exp(-lightDepth / 12.0));
				const float3 deepTint = lerp(lightTransmittance, CloudRetint(lightTransmittance, ambient), deepShare);
				float3 light = (lightIlluminance * (lightTransmittance * (beer * lightPhase + forwardDiff) + deepTint * multiple) * Clouds::PI + skyLight) * CloudParticulateTint.rgb;
				[branch] if (CloudSheets.w > 0.5)
				{
					// Development views: 1 optical depth toward the light, 2 direct light, 3 sky light, 4 opacity,
					// 5 single scattering, 6 multiple scattering.
					light = CloudSheets.w < 1.5 ? lightIlluminance * float3(exp(-lightDepth / 2.0), exp(-lightDepth / 10.0), exp(-lightDepth / 50.0)) * 0.3 :
					        CloudSheets.w < 2.5 ? lightIlluminance * (lightTransmittance * (beer * lightPhase + forwardDiff) + deepTint * multiple) * Clouds::PI :
					        CloudSheets.w < 3.5 ? skyLight :
					        CloudSheets.w < 4.5 ? lightIlluminance * 0.08 :
					        CloudSheets.w < 5.5 ? lightIlluminance * lightTransmittance * beer * lightPhase * Clouds::PI :
					                              lightIlluminance * (lightTransmittance * forwardDiff + deepTint * multiple) * Clouds::PI;
				}
				const float sigma = density * extinction;
				const float step = exp(-sigma * dt);
				const float3 scattered = light * (1.0 - step);  // energy-conserving: (S - S * T_step) / sigma with S = sigma * light
				radiance += transmittance * scattered;
				// Unit-intensity in-cloud lightning glow (W6.1): inverse-square finite spherical emitter 1 / (d^2 + R^2)
				// + 4 geometric optical-depth taps toward the bolt (first 2 with full 3DCells_128 billow erosion so
				// foreground cloud towers cast sharp dark silhouettes against glowing interior crevices)
				// + 3D lateral-escape transport diffusion exp(-(1-g)*tau) / (1 + 0.75*(1-g)*tau) (Thomason & Krider 1982;
				// van de Hulst 1974: 1 - g = 0.15) + forward-peaked single scattering.
				[branch] if (hasLightning)
				{
					const float3 toBolt = boltWorld - world;
					const float dist2 = dot(toBolt, toBolt);
					const float dist = sqrt(max(dist2, 1e-6));
					[branch] if (dist < 14.0)
					{
						const float3 boltDir = toBolt / dist;
						const float span = min(dist, 4.0);
						float tauBolt = 0.0;
						float prevB = 0.0;
						[unroll] for (int lb = 1; lb <= 4; ++lb)
						{
							const float fracB = (float)lb * 0.25;
							const float curB = span * fracB * fracB;
							const float seg = curB - prevB;
							const float3 bp = world + boltDir * (prevB + 0.5 * seg);
							prevB = curB;
							const float bh = (bp.z - CloudShell.x) / thickness;
							if (bh > 0.0 && bh < 1.0)
								tauBolt += Clouds::Density(bp, bh, max(footprint * 2.0, seg), lb > 2, false) * extinction * seg;
						}
						const float att = 1.0 / (dist2 + boltRadius2);
						const float boltBeer = exp(-tauBolt);
						const float boltDirect = boltBeer * Clouds::HenyeyGreenstein(0.7, dot(dir, boltDir)) * Clouds::PI;
						// Conservative 3D point-source diffusion escape through water droplets (omega_0 ~ 1, zero
						// visible absorption; 3D lateral escape scales as (1 + 0.75*(1-g)*tau)^-1.5 vs ^-1 for 1D slab,
						// preserving dark thick foreground cloud silhouettes while letting thin interior crevices glow).
						const float transportTau = (1.0 - 0.85) * tauBolt;
						const float slab3d = pow(1.0 / (1.0 + 0.75 * transportTau), 1.5);
						const float boltDiffuse = 0.5 * max(slab3d - boltBeer, 0.0);
						lightningGlow += transmittance * (1.0 - step) * att * (boltDirect + boltDiffuse) * skyScale;
					}
				}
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
	float airTransmittance = 1.0;
	[branch] if (opacity > 1e-4)
	{
		// The air and the weather's fog in front scatter their own light over the cloud, which keeps its opacity (AirOver).
		a_cloud = float4(AirOver(radiance, opacity, dir, a_uv, a_mainView, depth, airTransmittance) * reach, 1.0 - opacity * reach);
	}
	else
	{
		a_cloud = float4(0.0, 0.0, 0.0, 1.0);
	}
	a_lightning = hasLightning && opacity > 1e-4 ? lightningGlow * airTransmittance * reach : 0.0;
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
	// Phase P5-A (C-4): Conservative 3x3 SharedHiZMax occlusion early-out. When the entire 3x3 trace-texel
	// footprint is strictly opaque geometry (maxDepth < 0.99999), neither this texel nor any neighboring
	// 3x3 CloudReproject / bilinear tap can ever composite sky here -> skip 100% of cloud raymarch!
	if (CloudUpperGenera.w >= 0.0) {
		const uint hizMip = (uint)(CloudUpperGenera.w + 0.5);
		const uint packedDim = asuint(CloudIceGenera.w);
		const int2 activeDim = int2(packedDim & 0xFFFFu, packedDim >> 16u);
		if (activeDim.x > 0 && activeDim.y > 0) {
			const int2 maxTap = activeDim - 1;
			const int2 centerTap = clamp(int2(((float2(a_id) + 0.5) / CloudViewport.xy) * float2(activeDim)), int2(0, 0), maxTap);
			float maxDepth = 0.0;
			[unroll] for (int dy = -1; dy <= 1; ++dy)
			{
				[unroll] for (int dx = -1; dx <= 1; ++dx)
				{
					maxDepth = max(maxDepth, CloudHiZMax.Load(int3(clamp(centerTap + int2(dx, dy), int2(0, 0), maxTap), hizMip)));
				}
			}
			if (maxDepth < 0.99999) {
				OutCloud[a_id] = float4(0.0, 0.0, 0.0, 1.0);
				OutDepth[a_id] = float2(CloudShell.w, 0.0);
				[branch] if (FO4SharedData::WeatherLightningPos.w > 0.0)
					OutLightning[a_id] = 0.0;
				return;
			}
		}
	}
	// This frame's texel of the block (the history fills the other three by reprojection).
	const float2 uv = (a_id * 2.0 + CloudTemporal.xy + 0.5) / CloudViewport.zw;
	float4 cloud;
	float depth, opacity, lightning;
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
	const uint frame = (uint)CloudOptions.x;
	const float jitter = frac(CloudBlueNoise.Load(int3(a_id & 127u, 0)) + (float)(frame >> 2) * 0.6180340 + (float)(frame & 3u) * 0.25);
	// The light samples' own dimension: the same tile half its period away, nearly uncorrelated with the
	// march's value at the same pixel yet blue across the pixels, stepped once a refresh cycle by the plastic constant's
	// reciprocal (the R2 sequence's first coordinate, Roberts 2018) so the pair (march, light) spreads over the cycles
	// instead of moving together. Each sampled dimension needs its own random number; shared, the error turns into
	// structure instead of noise (Pharr, Jakob and Humphreys, Physically Based Rendering, 4th ed., ch. 8).
	const float lightJitter = frac(CloudBlueNoise.Load(int3((a_id + 64u) & 127u, 0)) + (float)(frame >> 2) * 0.7548777 + (float)(frame & 3u) * 0.25);
	March(dir, jitter, lightJitter, CloudMarch.x, CloudMarch.y, pixelAngle, uv, true, cloud, depth, opacity, lightning);
	OutCloud[a_id] = cloud;
	// The sky dims what lies beyond the atmosphere by 1 - mask (Sky.hlsli CloudVisibility) and the composite again by the
	// clouds' transmittance (cloud.a). The mask holds only the share the composite leaves, so the two together dim it by
	// the clouds' full opacity once.
	OutDepth[a_id] = float2(depth, 1.0 - saturate((1.0 - opacity) / max(cloud.a, 1e-4)));
	[branch] if (FO4SharedData::WeatherLightningPos.w > 0.0)
		OutLightning[a_id] = lightning;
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
	const bool hasLightning = FO4SharedData::WeatherLightningPos.w > 0.0;
	float resultLightning = 0.0;
	[branch] if (hasLightning)
	{
		const float exactL = TraceLightning.Load(int3(min(block, (uint2)CloudViewport.xy - 1), 0));
		const float currentL = TraceLightning.SampleLevel(LinearSampler, uv, 0);
		resultLightning = traced ? exactL : currentL;
	}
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
				const float fresh = 1.0 - CloudOptions.y;
				const float weight = traced ? fresh : 0.2 * fresh;
				result = lerp(history, result, weight);
				float2 historyDepth = HistoryDepth.SampleLevel(LinearSampler, previousUV, 0);
				historyDepth.y = clamp(historyDepth.y, lowOpacity, highOpacity);
				resultDepth = lerp(historyDepth, resultDepth, weight);
				// Refine the unit-intensity spatial lightning glow across the 2x2 block only on frames 2+ of the same
				// strike (CloudTemporal.w > 0.5); frame 1 uses this frame's trace directly for zero onset lag.
				[branch] if (hasLightning && CloudTemporal.w > 0.5)
				{
					float lowL = 1e9, highL = -1e9;
					[unroll] for (int ly = -1; ly <= 1; ++ly)
					{
						[unroll] for (int lx = -1; lx <= 1; ++lx)
						{
							const int2 tap = clamp(int2(block) + int2(lx, ly), 0, int2(CloudViewport.xy) - 1);
							const float sampleL = TraceLightning.Load(int3(tap, 0));
							lowL = min(lowL, sampleL);
							highL = max(highL, sampleL);
						}
					}
					const float historyL = clamp(HistoryLightning.SampleLevel(LinearSampler, previousUV, 0), lowL, highL);
					resultLightning = lerp(historyL, resultLightning, traced ? 0.5 : 0.15);
				}
			}
		}
	}
	OutCloud[a_id] = result;
	OutDepth[a_id] = resultDepth;
	[branch] if (hasLightning)
		OutLightning[a_id] = resultLightning;
}

// Optical depth of the cloud layer along the sun's ray through a world point (km), sampled at 12 points between the
// layer's base and top without the detail erosion.
float SunOpticalDepth(float3 a_point, float3 a_sunDir)
{
	// Where the ground's sun is the model's (CloudOptions.w; W3.4) the surfaces' sun is the model's down to the horizon,
	// so a sun under 1.26 degrees (including the twilight tail while direct sunlight still lights surfaces) crosses the
	// cloud layer at exact sine sinMin = 0.022 (> 0.02 threshold, avoiding normalize(xy, 0.02*L).z = 0.019996 < 0.02!).
	[branch] if (CloudOptions.w > 0.5 && a_sunDir.z > -0.05 && a_sunDir.z < 0.022)
	{
		const float horizLen = max(length(a_sunDir.xy), 1e-4);
		const float sinMin = 0.022;
		const float cosMin = sqrt(1.0 - sinMin * sinMin);
		a_sunDir = float3(a_sunDir.xy * (cosMin / horizLen), sinMin);
	}
	[branch] if (a_sunDir.z < 0.02) return 0.0;
	// The whole crossing of the layer by the sun's ray through the point (a point inside the layer counts the part below
	// it too: Cloud Shadows' shell point stands for the ground point under it).
	const float start = (CloudShell.x - a_point.z) / a_sunDir.z;
	const float end = (Clouds::LayerTop() - a_point.z) / a_sunDir.z;
	const float span = end - start;
	[branch] if (span <= 0.0) return 0.0;
	const float thickness = max(Clouds::LayerTop() - CloudShell.x, 0.3);
	float depth = 0.0;
	[loop] for (float i = 0.0; i < 12.0; i += 1.0)
	{
		const float3 position = a_point + a_sunDir * (start + span * (i + 0.5) / 12.0);
		depth += Clouds::Density(position, (position.z - CloudShell.x) / thickness, span / 12.0, true);
	}
	// The beam that lights the scene crosses CloudOptions.z of it (the forward peak lights with the beam).
	return depth * CloudWeather.z * span / 12.0 * CloudOptions.z;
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
	float3 dir = normalize(CubeDirection(a_id.z, (a_id.xy + 0.5) / size * 2.0 - 1.0));
	// Where the ground's sun is the model's the band under 0.7 degrees holds the occlusion just above it: a low sun's lookups end there.
	[branch] if (CloudOptions.w > 0.5 && dir.z <= 0.012)
	{
		const float horizLen = max(length(dir.xy), 1e-4);
		const float sinMin = 0.012;
		const float cosMin = sqrt(1.0 - sinMin * sinMin);
		dir = float3(dir.xy * (cosMin / horizLen), sinMin);
	}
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

	// Light-space orthographic 3-channel Beer Shadow Map (UE 5.6 VolumetricCloud.usf L2067-2219): each texel traces
	// along -sunDir from the light-space near plane through the spherical 3D volumetric cloud shell (matching
	// CS_CloudTrace exactly), writing (frontDepthKm, meanExtinction, maxOpticalDepth, 0). Thin high/middle cirrus sheets
	// are intentionally excluded (as in UE 5.6 VolumetricCloud.usf) because translucent upper sheets forward-scatter light
	// rather than casting opaque crepuscular shadow curtains at low solar elevations. On a miss frontDepthKm = tMax so
	// hardware bilinear filtering along cloud edges produces a smooth penumbra without front-depth bias.
	[numthreads(8, 8, 1)] void CS_BeerShadowMap(uint2 a_id : SV_DispatchThreadID)
{
	uint size, height;
	OutBeerShadowMap.GetDimensions(size, height);
	if (any(a_id >= uint2(size, height)))
		return;
	const float3 L = BsmLight.xyz;
	const float3 rayDir = -L;
	const float extentKm = BsmRight.w;
	const float u = ((a_id.x + 0.5) / size - 0.5) * extentKm;
	const float v = ((a_id.y + 0.5) / height - 0.5) * extentKm;
	const float3 rayOriginRel = BsmAnchor.xyz + BsmRight.xyz * u + BsmUp.xyz * v + L * BsmAnchor.w;
	const float radius = CloudShell.z;
	const float camAlt = max(CloudCamera.z, 0.0);
	const float3 planetOrigin = rayOriginRel + float3(0.0, 0.0, radius + camAlt);
	const float rTop = radius + Clouds::LayerTop();
	const float rBot = radius + CloudShell.x;
	const float2 tTop = Clouds::Sphere(planetOrigin, rayDir, rTop);
	[branch] if (tTop.y <= 0.0 || CloudCamera.w <= 0.0)
	{
		OutBeerShadowMap[a_id] = float4(BsmLight.w, 0.0, 0.0, 0.0);
		return;
	}
	float tMin = max(tTop.x, 0.0);
	float tMax = tTop.y;
	const float2 tBot = Clouds::Sphere(planetOrigin, rayDir, rBot);
	if (tBot.x > 0.0) {
		tMax = min(tMax, tBot.x);
	} else if (tBot.y > 0.0) {
		// Ray started inside or below the cloud bottom shell; no cloud sits above it along this ray.
		OutBeerShadowMap[a_id] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}
	[branch] if (tMax <= tMin)
	{
		OutBeerShadowMap[a_id] = float4(tMax, 0.0, 0.0, 0.0);
		return;
	}
	tMax = min(tMax, tMin + 60.0);
	const float span = tMax - tMin;
	const float thickness = max(Clouds::LayerTop() - CloudShell.x, 0.3);
	const float footprint = max(extentKm / max((float)size, 1.0), 0.05);
	const float kSteps = 32.0;
	const float dt = span / kSteps;
	float nearDepth = BsmLight.w;
	float extAcc = 0.0;
	float extCount = 0.0;
	float maxTau = 0.0;
	[loop] for (float i = 0.0; i < kSteps; i += 1.0)
	{
		const float t = tMin + (i + 0.5) * dt;
		const float3 pPlanet = planetOrigin + rayDir * t;
		const float altKm = length(pPlanet) - radius;
		const float hFrac = saturate((altKm - CloudShell.x) / thickness);
		const float3 world = float3(CloudCamera.xy + pPlanet.xy, altKm);
		[branch] if (Clouds::Bound(world, hFrac, footprint) <= 0.0) continue;
		const float density = Clouds::Density(world, hFrac, footprint, false, false);
		const float sigma = density * CloudWeather.z * CloudOptions.z * CloudCamera.w;
		if (sigma > 1e-4) {
			nearDepth = min(nearDepth, t);
			extAcc += sigma;
			extCount += 1.0;
			maxTau += sigma * dt;
		}
	}
	const float frontDepth = extCount > 0.5 ? nearDepth : tMax;
	const float meanExt = extCount > 0.5 ? extAcc / extCount : 0.0;
	OutBeerShadowMap[a_id] = float4(frontDepth, meanExt, maxTau, 0.0);
}

// The clouds over the sky in the reflection cube (the sky shader composites them over its dome while the host renders
// the cube): premultiplied radiance and opacity (an unbound cube reads as no cloud), one face a frame
// (CloudShadowMapView.w), fewer steps than the screen.
[numthreads(8, 8, 1)] void CS_CloudCube(uint2 a_id : SV_DispatchThreadID) {
	uint size, height, faces;
	OutCloudCube.GetDimensions(size, height, faces);
	if (any(a_id >= size))
		return;
	const uint face = (uint)CloudShadowMapView.w;
	const float3 dir = normalize(CubeDirection(face, (a_id + 0.5) / size * 2.0 - 1.0));
	float4 cloud = float4(0.0, 0.0, 0.0, 1.0);
	float depth, opacity, lightning = 0.0;
	[branch] if (dir.z > -0.05)
	{
		March(dir, 0.5, 0.5, 32.0, 3.0, 2.0 / size, 0.0, false, cloud, depth, opacity, lightning);
		[branch] if (FO4SharedData::WeatherLightningLight.w > 0.0)
			cloud.rgb += lightning * FO4SharedData::WeatherLightningLight.rgb;
	}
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
