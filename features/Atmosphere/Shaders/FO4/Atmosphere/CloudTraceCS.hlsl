// Volumetric cloud trace (FO4/Atmosphere/VolumetricClouds.hlsli): one ray per trace texel through the cloud shell,
// written as premultiplied radiance (FO4 units) and transmittance, with the transmittance-weighted cloud depth. Under the
// cloud deck model the air and the weather's fog in front of the clouds scatter their own light over them (AirOver);
// without it the atmosphere's transmittance and the fog fade the clouds toward the sky behind them (which already carries
// both), so distant clouds sink into the horizon haze. CS_CloudCoverage reduces the game's 2D cloud layers (Cloud
// Shadows' occlusion cube) to the share of sky they cover, which steers the volumetric coverage.

#include "FO4/Atmosphere/Fog.hlsli"
#include "FO4/Atmosphere/FogModel.hlsli"
#include "FO4/Atmosphere/Lut.hlsli"
#include "FO4/Atmosphere/VolumetricClouds.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/LinearSampler.hlsli"

Texture2D<float> CoverageTexture : register(t3);
TextureCube<float> CloudOcclusion : register(t4);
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
RWTexture2D<float> OutCoverage : register(u2);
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

// Transmittance of the atmosphere between the camera and a point a_distance km along a_dir (Bruneton's ratio).
float ViewTransmittance(Atmosphere::Params a_p, float3 a_origin, float3 a_dir, float a_distance)
{
	const float r0 = length(a_origin);
	const float mu0 = dot(a_origin, a_dir) / r0;
	const float3 end = a_origin + a_dir * a_distance;
	const float r1 = length(end);
	const float mu1 = dot(end, a_dir) / r1;
	const float3 t0 = Atmosphere::Transmittance(AtmosphereTransmittance, LinearSampler, a_p, r0, mu0);
	const float3 t1 = Atmosphere::Transmittance(AtmosphereTransmittance, LinearSampler, a_p, r1, mu1);
	return saturate(dot(t0 / max(t1, 1e-6), float3(0.2126, 0.7152, 0.0722)));
}

// The weather's fog in front of the sky (FO4/Atmosphere/Fog.hlsli SkyFog without the veil): a ground layer out to the
// fog distance along the horizon and up to the layer's top above it. Unlike SkyFog it keeps the layer's density at the
// camera along the whole path (no FogPathDepth rise), so it is the denser of the two toward the zenith.
float WeatherFogTransmittance(float3 a_dir)
{
	const Atmosphere::Frame f = Atmosphere::MakeFrame(FO4SharedData::AtmosphereData);
	[branch] if (f.fogSkyDistance <= 0.0) return 1.0;
	const float opticalDepth = f.heightFog.x * Atmosphere::SkyFogDistance(f, a_dir) * Atmosphere::FogProfile(f, Atmosphere::FogLayer(f, f.cameraZ)) +
	                           f.fogLayer.x * Atmosphere::FogLayerSkyDistance(f, a_dir);
	return max(exp(-opticalDepth), 1.0 - f.fogMaxOpacity);
}

// Under the cloud deck model (Frame.deckModel; weather framework W3.2): the air and the weather's fog in front
// of a cloud a_distance km along a_dir scatter their own light over it, and the cloud keeps its opacity, as Unreal applies
// its aerial perspective and height fog over its volumetric clouds (VolumetricCloud.usf: luminance times the
// transmittance plus the in-scatter times the coverage). The haze is the aerial perspective volume's in the main view, as
// surfaces take it (none in other views, as for surfaces: Fog.hlsli Apply); the fog is the weather's over the sky, out to
// the cloud (Fog.hlsli SkyFogTo). a_radiance is premultiplied by a_opacity.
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

// The weather's coverage, drawn toward the share of sky the game's own cloud layers cover; every pass that samples
// the density sets it first.
void SetCoverage()
{
	Clouds::g_coverage = saturate(lerp(CloudWeather.x, 0.2 + 1.5 * CoverageTexture.Load(int3(0, 0, 0)), CloudLighting.z));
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
	float depth = 0.0, farDepth = 0.0, shading = 0.0, pristine = 0.0;
	[unroll] for (int k = 0; k < 3; ++k)
	{
		const float2 own = GenusDepth(genera[k], field, drift / tile, lod);
		[branch] if (own.x <= 0.0) continue;
		depth += own.x;
		farDepth += GenusDepth(genera[k], field, (drift + toward) / tile, lod + 2.5).x;
		shading += own.x * own.y;
		pristine += own.x * CloudIceGenera[k];
	}
	[branch] if (depth <= 0.0) return 0.0;
	const bool peakFree = a_peakFree && CloudTypes.w < 1.0;
	const float share = peakFree ? CloudTypes.w : 1.0;
	const float opacity = 1.0 - exp(-share * depth / mu);
	const float lightDepth = (0.5 * depth + 0.5 * farDepth) / elevation;
	const float lightCos = dot(a_dir, lightDir);
	// The volumetric clouds' diffusion formula (March; W3.6 step 4), the slab seen at its middle, half its optical depth
	// along the light on either side, with its particles' asymmetry (droplets 0.85 in the middle sheet, ice 0.75 in the high
	// one: the MODIS Collection 6 ice model, severely roughened aggregated columns (Yang et al. 2013): g about 0.75 in the mid-visible (ACPD 15, 29455, 2015)): a thin veil holds little diffused light, a thick altostratus's base shines as the deck's. The build-up just under
	// the lit face (CloudShade.w) as the volumetric clouds take it; CloudMarch.w the art scale (CloudMultipleScattering).
	const float g = a_sheet == 0 ? 0.85 : 0.75;
	const float side = 0.375 * (1.0 - g) * lightDepth;
	const float flow = max(2.0 * (1.0 + 2.0 * side) + 3.0 * g * lightCos, 0.0) / (1.0 + 2.0 * side);
	const float multiple = CloudMarch.w * (1.0 - exp(-lightDepth)) * flow / (4.0 * Clouds::PI) * (1.0 - CloudShade.w * exp(-lightDepth / 3.0));
	// The high sheet is ice: the ice crystals' phase function, with the halo, per channel.
	float3 phase = (peakFree ? Clouds::PhaseOutsidePeak(lightCos) : Clouds::Phase(lightCos, 1.0)).xxx;
	[branch] if (a_sheet == 1) phase = Clouds::IcePhase(lightCos, pristine / depth, peakFree);
	const float3 scatter = exp(-share * lightDepth) * phase + multiple;
	const float3 lightTransmittance = Atmosphere::SunTransmittance(AtmosphereTransmittance, LinearSampler, a_p, r, dot(position, lightDir) / r);
	// The light about the sheet without the sheets (texel 8): it does not take its own.
	const float3 ambient = AtmosphereAmbient.Load(int3(8, 0, 0)).rgb * CloudLighting.x;
	float3 light = lightIlluminance * lightTransmittance * scatter * Clouds::PI + ambient;
	// The textures' own light and shade over the lighting (0.5: the cloud's average).
	light *= lerp(1.0, shading / depth * 2.0, CloudHigh.w);
	a_t = t;
	const float reach = CloudCamera.w * saturate((limit - t) / (0.25 * limit));
	[branch] if (f.deckModel) return float4(AirOver(light * opacity, opacity, a_dir, a_uv, a_mainView, t), opacity) * reach;
	const float fade = reach * ViewTransmittance(a_p, a_origin, a_dir, t) * lerp(WeatherFogTransmittance(a_dir), 1.0, f.authoredShare);
	return float4(light * opacity * fade, opacity * fade);
}

// One ray through the cloud shell: premultiplied radiance and transmittance (faded into the sky behind), the
// transmittance-weighted cloud depth (km) and the clouds' own opacity before the fade. a_jitter offsets the first step;
// a_steps and a_lightSamples set the cost; a_uv is the ray's screen position where a_mainView (AirOver).
void March(float3 dir, float a_jitter, float a_steps, float a_lightSamples, float a_pixelAngle, float2 a_uv, bool a_mainView, out float4 a_cloud, out float a_depth,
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
		// Lighting prototype (CloudLightModel 1, 2026-12-09; refs/cloud_lighting_plan_2026-12-09.md): Nubis 2022's light model,
		// direct = transmittance * primary phase + multiple scattering * secondary phase, the multiple scattering and the sky
		// light's occlusion both driven by one low-frequency field (here the uneroded density). The secondary phase's lobes
		// (HG -0.3 and 0.5) are the reference project's (unsourced); every value is an estimate for looking, not fitted.
		const bool modelB = CloudHigh.x > 0.5;
		const float msPhase = lerp(Clouds::HenyeyGreenstein(0.5, lightCos), Clouds::HenyeyGreenstein(-0.3, lightCos), CloudDetail.y);
		// The light's transmittance through the atmosphere, refreshed every 5 km along the ray (it barely changes
		// within a cloud).
		float3 lightTransmittance = 0.0;
		float lightT = -1e9;
		// The sky light: the model's own (CloudSkyLight; the pull toward the game's ambient went with W3's switch-over).
		const float3 ambient = CloudSkyLight(dir);
		const float extinction = CloudWeather.z;
		const float msStrength = CloudMarch.w;  // the art scale on the diffused light (CloudMultipleScattering, 1: the theory)
		const float thickness = CloudShell.y - CloudShell.x;
		// A closed deck's mean density and its top (km above sea level; Clouds::DeckGradient's top, a fifth below it for the
		// cells' relief): the light's optical depth past the samples' reach. The deck only closes past half its share (the
		// coverage's remap of a profile and noise of about half): broken skies (very cloudy) have gaps the light comes through.
		// One definition with the cloud deck's light model (features/Atmosphere/src/CloudDeck.h LowDeck).
		const bool deckModel = f.deckShare > 0.0;
		const float deckDensity = f.deckMeanDensity;
		const float deckTop = f.deckTop;
		const float lightReach = CloudMarch.z * exp2(a_lightSamples - 1.0);
		float t = start + dt * jitter;
		float empty = 0.0;
		float3 cachedSky = 0.0;
		bool skyCached = false;
		[loop] for (float i = 0.0; i < iterations && t < end; i += 1.0)
		{
			const bool longStep = perspective && empty >= 4.0;
			[branch] if (perspective)
				dt = clamp(t * growth, 0.05, 0.8) * (longStep ? 2.0 : 1.0);
			// Each step samples at its own jittered point (the growing steps let a start offset drift into bands across
			// thin parts); the frames' different offsets average out in the history.
			const float sampleT = perspective ? t + (frac(jitter + i * 0.618034) - 0.5) * dt : t;
			const float3 position = origin + dir * sampleT;
			const float r = length(position);
			const float height = (r - bottom) / (top - bottom);
			const float3 world = float3(CloudCamera.xy + dir.xy * sampleT, r - radius);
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
			float bound;
			const float density = Clouds::Density(world, height, footprint, false, transmittance > 0.3, bound);
			[branch] if (density > 0.0)
			{
				empty = 0.0;
				// Optical depth toward the light (the moon once the sun is down): samples at doubling distances. With the light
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
					const float distance = CloudMarch.z * exp2(j * stride);
					// Model 1: the density at a jittered point within the segment (the frames' offsets average out in the
					// history), not at its far end, which steps the optical depth with the position.
					const float along = modelB ? previous + (distance - previous) * frac(jitter + j * 0.618034 + i * 0.381966) : distance;
					const float3 samplePosition = world + lightDir * along;
					const float sampleHeight = (samplePosition.z - CloudShell.x) / thickness;
					const float segment = distance - previous;
					const bool cheap = CloudDetail2.y > 0.0 && transmittance > 0.3 ? segment > CloudNoise.y * 0.15 : j > 0.0;
					lightDepth += Clouds::Density(samplePosition, saturate(sampleHeight), max(footprint * 2.0, segment), cheap, false) * extinction * segment;
					previous = distance;
				}
				// Past the samples' reach (1.6 km by default) a deck goes on: a low sun's ray through it still has most of the deck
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
				// Single scattering through the cloud toward the light, plus the multiply scattered light from diffusion theory
				// (W3.3 step 4b; octave sums (Wrenninge) lose most of this energy in thick clouds, which then render as storm
				// grey), the cloud deck's two-stream solution
				// (features/Atmosphere/src/CloudDeck.h) taken along the light through the point. With a = 3/4 (1 - g) times the
				// optical depth toward the light and b the same beyond the point, a conservative slab's fluence is 2 F (1 + 2b) /
				// (1 + a + b) (4 F just under a thick slab's lit face, 2 T F at its base, T = 1 / (1 + a + b)) and its net flux T F
				// flows on along the light. The diffused light scattered toward the eye is the fluence over 4 pi plus 3 g times the
				// net flux along the view over 4 pi (the first order, as the fog's sky light: Deck.hlsli SkyLight), so a base seen
				// from below shines 2.5 times the mean (the Eddington solution's zenith radiance, the CIE overcast zenith the deck
				// takes) and a lit face as a white Lambertian surface. A slab thin enough to scatter little holds little of it: times
				// 1 - exp(-(optical depth toward the light and beyond)). The build-up just under a lit surface (CloudShade.w) stays.
				float multiple;
				// Model 1: the field, 0 at a cloud's outline, 1 deep inside.
				const float field = saturate(bound / max(CloudDetail3.z, 1e-3));
				[branch] if (modelB)
				{
					// Its shadow: a broken cloud loses the diffused light out of its sides, so it falls off as a soft Beer's law; a closed
					// deck is a slab the light diffuses down through (the two-stream transmittance 1 / (1 + 3/4 (1 - g) tau), the cloud
					// deck's own model, CloudDeck.h), blended by the share of the sky the deck covers (round 4, 2026-12-09: with Beer's
					// law alone an overcast deck went dark and flat).
					const float slab = 1.0 / (1.0 + 0.75 * (1.0 - 0.85) * lightDepth);
					multiple = CloudDetail.x * field * lerp(exp(-CloudHigh.z * lightDepth), slab, saturate(f.deckShare)) * msPhase;
				}
				else
				{
					float beyond = 0.0, last = 0.0;
					[unroll] for (int k = 0; k < 3; ++k)
					{
						const float d = 0.1 * exp2(k * 1.5);
						const float3 on = world - lightDir * d;
						beyond += Clouds::Density(on, saturate((on.z - CloudShell.x) / thickness), max(footprint * 2.0, d - last), true) * (d - last);
						last = d;
					}
					beyond *= extinction;
					// A deck goes on past the samples, down to its base at its mean density (as the light ray goes on up to its top).
					[branch] if (deckDensity > 0.0)
					{
						const float rest = (world.z - f.deckBottom) / max(lightDir.z, 0.02) - last;
						beyond += deckDensity * extinction * clamp(rest, 0.0, 40.0);
					}
					const float dropletG = 0.85;
					const float toward = 0.75 * (1.0 - dropletG) * lightDepth, past = 0.75 * (1.0 - dropletG) * beyond;
					const float flow = max(2.0 * (1.0 + 2.0 * past) + 3.0 * dropletG * lightCos, 0.0) / (1.0 + toward + past);
					multiple = msStrength * (1.0 - exp(-(lightDepth + beyond))) * flow / (4.0 * Clouds::PI) * (1.0 - CloudShade.w * exp(-lightDepth / 1.5));
				}
				// Nubis 2017's attenuation clamp: a share of the light falls off four times slower, the forward-scattered light that
				// reaches deep into a cloud and through its thin edges (plain Beer's law leaves a backlit edge, crossed by a few
				// hundred metres of thin cloud, black).
				const float beer = modelB ? exp(-lightDepth) : max(exp(-lightDepth), CloudDetail.w * exp(-0.25 * lightDepth));
				const float scatter = beer * lightPhase + multiple;
				// The sky light: by height alone, or (Nubis Cubed, HDRP) dimmed by the cloud above the point, diffused through it
				// as the sun's light is (1 / (1 + 0.75 (1 - g) tau)): bright tops, darker bases and cores, from cheap samples of
				// the density up to 1.5 km above. Past 70 percent opacity the rest of the ray keeps the last value, as the light
				// samples halve there: it changes little along the ray, and its seven density samples were about a tenth of the march.
				float3 skyLight = cachedSky;
				[branch] if (modelB)
				{
					// Model 1: the sky light dimmed by the field (Nubis 2022: sqrt(1 - field)) and by height (the bases see
					// less of the sky); the ground's light on the bases likewise, no density samples above or below.
					const float ao = lerp(1.0, sqrt(1.0 - field), CloudShade.z);
					skyLight = ambient * ao * lerp(CloudLighting.y, 1.0, saturate(height));
					[branch] if (CloudShade.y > 0.0 && lightDir.z > 0.0)
					{
						const float groundLit = deckModel ? (sunLit ? f.deckGroundSun : f.deckGroundMoon) : 1.0 - 0.9 * Clouds::DeckShare(Clouds::g_coverage);
						skyLight += lightIlluminance * lightTransmittance * (CloudShade.y * groundLit * lightDir.z / (4.0 * Clouds::PI)) * Clouds::PI * ao;
					}
				}
				else if (transmittance > 0.3 || !skyCached)
				{
					[branch] if (CloudShade.x > 0.0)
					{
						float above = 0.0, below = 0.0, last = 0.0;
						[unroll] for (int k = 0; k < 4; ++k)
						{
							const float d = 0.1 * exp2(k * 1.1);
							const float3 up = world + float3(0.0, 0.0, d);
							above += Clouds::Density(up, saturate((up.z - CloudShell.x) / thickness), max(footprint * 2.0, d - last), true) * (d - last);
							last = d;
						}
						skyLight = ambient / (1.0 + 0.11 * CloudShade.x * above * extinction);
					}
					else
					{
						skyLight = ambient * lerp(CloudLighting.y, 1.0, saturate(height));
					}
					// The ground's reflection of the sun lighting the cloud from below (HDRP, UE5, Takram): its albedo times the sun's
					// irradiance on the ground, scattered evenly, dimmed by the cloud below the point.
					[branch] if (CloudShade.y > 0.0 && lightDir.z > 0.0)
					{
						float under = 0.0, last = 0.0;
						[unroll] for (int k = 0; k < 3; ++k)
						{
							const float d = 0.1 * exp2(k * 1.2);
							const float3 down = world - float3(0.0, 0.0, d);
							under += Clouds::Density(down, saturate((down.z - CloudShell.x) / thickness), max(footprint * 2.0, d - last), true) * (d - last);
							last = d;
						}
						// Under a deck the ground lies in its shadow: under the cloud deck model (outdoors) what it passes of
						// this light, the ground and the base reflecting between them; elsewhere the deck's diffuse transmission
						// (about a tenth).
						const float groundLit = deckModel ? (sunLit ? f.deckGroundSun : f.deckGroundMoon) : 1.0 - 0.9 * Clouds::DeckShare(Clouds::g_coverage);
						skyLight += lightIlluminance * lightTransmittance * (CloudShade.y * groundLit * lightDir.z / (4.0 * Clouds::PI)) * Clouds::PI / (1.0 + 0.11 * under * extinction);
					}
					cachedSky = skyLight;
					skyCached = true;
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
				if (transmittance < 0.01)
					break;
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
	[branch] if (opacity > 1e-4 && Atmosphere::MakeFrame(FO4SharedData::AtmosphereData).deckModel)
	{
		// Under the cloud deck model the air and the weather's fog in front scatter their own light over the cloud, which
		// keeps its opacity (AirOver).
		a_cloud = float4(AirOver(radiance, opacity, dir, a_uv, a_mainView, depth) * reach, 1.0 - opacity * reach);
	}
	else
	{
		// Otherwise they fade it into the sky behind, which already carries the atmosphere and the weather's fog. Weathers
		// that keep their authored sky leave the sky unfogged (FO4/Atmosphere/Fog.hlsli SkyFog): so do the clouds.
		float fade = reach;
		[branch] if (opacity > 1e-4)
			fade *= ViewTransmittance(p, origin, dir, depth) * lerp(WeatherFogTransmittance(dir), 1.0, Atmosphere::MakeFrame(FO4SharedData::AtmosphereData).authoredShare);
		a_cloud = float4(radiance * fade, 1.0 - opacity * fade);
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
	March(dir, jitter, CloudMarch.x, CloudMarch.y, pixelAngle, uv, true, cloud, depth, opacity);
	OutCloud[a_id] = cloud;
	// The sky dims what lies beyond the atmosphere by 1 - mask (Sky.hlsli CloudVisibility) and the composite again by the
	// clouds' transmittance (cloud.a). The mask holds only the share the composite leaves, so the two together dim it by
	// the clouds' full opacity once.
	OutDepth[a_id] = float2(depth, 1.0 - saturate((1.0 - opacity) / max(cloud.a, 1e-4)));
}

// The share of the upper sky the game's 2D cloud layers cover (one group, 64 directions).
groupshared float g_coverage[64];

[numthreads(64, 1, 1)] void CS_CloudCoverage(uint a_index : SV_GroupIndex) {
	// Fibonacci directions over the sky above 10 degrees.
	const float golden = 2.39996323;
	const float z = lerp(0.17, 1.0, (a_index + 0.5) / 64.0);
	const float ring = sqrt(1.0 - z * z);
	const float3 dir = float3(cos(golden * a_index) * ring, sin(golden * a_index) * ring, z);
	g_coverage[a_index] = CloudOcclusion.SampleLevel(LinearSampler, dir, 0);
	GroupMemoryBarrierWithGroupSync();
	[unroll] for (uint stride = 32; stride > 0; stride >>= 1)
	{
		if (a_index < stride)
			g_coverage[a_index] += g_coverage[a_index + stride];
		GroupMemoryBarrierWithGroupSync();
	}
	if (a_index == 0)
		OutCoverage[uint2(0, 0)] = g_coverage[0] / 64.0;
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
		March(dir, 0.5, 32.0, 3.0, 2.0 / size, 0.0, false, cloud, depth, opacity);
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
