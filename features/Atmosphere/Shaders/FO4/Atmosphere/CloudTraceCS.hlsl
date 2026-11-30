// Volumetric cloud trace (FO4/Atmosphere/VolumetricClouds.hlsli): one ray per trace texel through the cloud shell,
// written as premultiplied radiance (FO4 units) and transmittance, with the transmittance-weighted cloud depth. The
// atmosphere's transmittance and the weather's fog fade the clouds toward the sky behind them (which already carries
// both), so distant clouds sink into the horizon haze. CS_CloudCoverage reduces the game's 2D cloud layers (Cloud
// Shadows' occlusion cube) to the share of sky they cover, which steers the volumetric coverage.

#include "FO4/Atmosphere/Clouds.hlsli"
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
// The world cloud shadow map (FO4/Atmosphere/Clouds.hlsli), for the crepuscular rays over the sky.
Texture2D<float> WorldCloudShadows : register(t10);
Texture2D<float4> TransmittanceLut : register(t92);
Texture2D<float4> AmbientTexture : register(t95);
RWTexture2D<float4> OutCloud : register(u0);
RWTexture2D<float2> OutDepth : register(u1);
RWTexture2D<float> OutCoverage : register(u2);
// The cloud shadows: Cloud Shadows' lookup cube (surfaces) and the world-anchored map (the fog and the haze).
RWTexture2DArray<float> OutShadowCube : register(u3);
RWTexture2D<float> OutShadowMap : register(u4);
// The clouds for the sky's reflection cube (premultiplied radiance, transmittance), one face a frame.
RWTexture2DArray<float4> OutCloudCube : register(u5);

float3 ViewRay(float2 a_uv)
{
	const float4 viewPoint = mul(FrameBuffer::CameraProjInverse, float4(a_uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.5, 1.0));
	return normalize(FrameBuffer::ViewToWorld(viewPoint.xyz / viewPoint.w, false));
}

float Hash(float2 a_p)
{
	return frac(sin(dot(a_p, float2(12.9898, 78.233))) * 43758.5453);
}

// History texels per trace texel along each axis (4: full-resolution history, 2: half).
uint BlockSize()
{
	return (uint)round(CloudViewport.z / CloudViewport.x);
}

// The ray's start offset for a history texel: white noise across texels (interleaved gradient noise left diagonal
// hatching in the accumulated edges), stepped by the golden ratio each time the texel is traced again, so its
// samples spread evenly over the step.
float TemporalJitter(float2 a_pixel)
{
	const uint size = BlockSize();
	const float refresh = floor(CloudNoise.w / (size * size));
	return frac(Hash(a_pixel) + 0.6180339887 * refresh);
}

// Transmittance of the atmosphere between the camera and a point a_distance km along a_dir (Bruneton's ratio).
float AtmosphereTransmittance(Atmosphere::Params a_p, float3 a_origin, float3 a_dir, float a_distance)
{
	const float r0 = length(a_origin);
	const float mu0 = dot(a_origin, a_dir) / r0;
	const float3 end = a_origin + a_dir * a_distance;
	const float r1 = length(end);
	const float mu1 = dot(end, a_dir) / r1;
	const float3 t0 = Atmosphere::Transmittance(TransmittanceLut, LinearSampler, a_p, r0, mu0);
	const float3 t1 = Atmosphere::Transmittance(TransmittanceLut, LinearSampler, a_p, r1, mu1);
	return saturate(dot(t0 / max(t1, 1e-6), float3(0.2126, 0.7152, 0.0722)));
}

// The weather's fog in front of the sky (FO4/Atmosphere/Fog.hlsli SkyFog without the veil): a ground layer out to the
// fog distance along the horizon and up to the layer's top above it.
float WeatherFogTransmittance(float3 a_dir)
{
	const float4 fog0 = FO4SharedData::AtmosphereData[12];
	const float4 fog1 = FO4SharedData::AtmosphereData[13];
	const float skyDistance = fog1.w;
	[branch] if (skyDistance <= 0.0) return 1.0;
	const float cameraHeight = FO4SharedData::AtmosphereData[11].w;
	const float layerTop = max(fog0.z + 3.0 / max(fog0.w, 1e-4) - cameraHeight, 0.2);
	const float distance = a_dir.z > 0.0 ? min(skyDistance, layerTop / a_dir.z) : skyDistance;
	const float layer = exp(-(cameraHeight - fog0.z) * fog0.w);
	const float opticalDepth = fog0.x * distance * (fog0.y + (1.0 - fog0.y) * min(layer, 64.0));
	return max(exp(-opticalDepth), 1.0 - fog1.z);
}

// The weather's coverage, drawn toward the share of sky the game's own cloud layers cover; every pass that samples
// the density sets it first.
void SetCoverage()
{
	Clouds::g_coverage = saturate(lerp(CloudWeather.x, 0.2 + 1.5 * CoverageTexture.Load(int3(0, 0, 0)), CloudLighting.z));
}

// One ray through the cloud shell: premultiplied radiance and transmittance (faded into the sky behind), the
// transmittance-weighted cloud depth (km) and the clouds' own opacity before the fade. a_jitter offsets the first step;
// a_steps and a_lightSamples set the cost; a_pixelAngle (radians) is the output pixel's width, which sets the noise's mips.
void March(float3 dir, float a_jitter, float a_steps, float a_lightSamples, float a_pixelAngle, out float4 a_cloud, out float a_depth, out float a_opacity)
{
	const Atmosphere::Params p = Atmosphere::MakeParams(FO4SharedData::AtmosphereData);
	const float radius = CloudShell.z;
	const float bottom = radius + CloudShell.x, top = radius + CloudShell.y;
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
		const float dt = (end - start) / steps;
		const float jitter = a_jitter;
		const float3 sunDir = FO4SharedData::AtmosphereData[6].xyz;
		const float3 moonDir = FO4SharedData::AtmosphereData[8].xyz;
		// The sky behind carries the brightness the game's ambient implies (row 9 w: pi times the user's brightness times
		// that match, up to 16 at night); the clouds' sun and moon light take the same scale, so they keep their
		// physical ratio to the sky around them instead of sinking below a lifted night sky.
		const float skyScale = FO4SharedData::AtmosphereData[9].w / Clouds::PI;
		// One light: the sun until it sets for the cloud tops (SunTransmittance's soft planet shadow ends near 3 degrees
		// below the horizon at 4 km), then the moon, fading in so the switch does not pop; the other is negligible by day.
		// Its phase is fixed along the ray.
		const bool sunLit = sunDir.z > -0.055;
		const float3 lightDir = sunLit ? sunDir : moonDir;
		const float lightIlluminance = (sunLit ? FO4SharedData::AtmosphereData[7].x : FO4SharedData::AtmosphereData[9].x * smoothstep(-0.055, -0.12, sunDir.z)) * skyScale;
		const float cosLight = dot(dir, lightDir);
		const float lightPhase = Clouds::Phase(cosLight, 1.0);
		// The light's transmittance through the atmosphere, refreshed every 5 km along the ray (it barely changes
		// within a cloud).
		float3 lightTransmittance = 0.0;
		float lightT = -1e9;
		// The sky light, drawn toward the game's ambient as the fog's is (FogGameAmbient): the physical night sky alone left
		// moonlit clouds near black against NAC's nights.
		const float3 ambient = lerp(AmbientTexture.Load(int3(0, 0, 0)).rgb, FO4SharedData::AtmosphereData[18].rgb, FO4SharedData::AtmosphereData[18].w) * CloudLighting.x;
		const float extinction = CloudWeather.z;
		const float msStrength = CloudMarch.w;
		const float thickness = CloudShell.y - CloudShell.x;
		float t = start + dt * jitter;
		[loop] for (float i = 0.0; i < steps; i += 1.0)
		{
			const float3 position = origin + dir * t;
			const float r = length(position);
			const float height = (r - bottom) / (top - bottom);
			const float3 world = float3(CloudCamera.xy + dir.xy * t, r - radius);
			// The noise filtered over the pixel's footprint at this distance (a distance-only mip, log2(1 + 0.3 t), blurred
			// clouds a few kilometres away two mips too far).
			const float footprint = t * a_pixelAngle * CloudLighting.w;
			const float density = Clouds::Density(world, height, footprint, false);
			const float profile = Clouds::g_profile;
			[branch] if (density > 0.0)
			{
				// Optical depth toward the light (the moon once the sun is down): samples at doubling distances, only the
				// first with the edge erosion (the later ones span more than the detail noise's features). Past 70 percent
				// opacity the light matters little: half the samples over the same reach (Schneider 2015 likewise turns to
				// cheap light samples in dense parts).
				const float lightSamples = transmittance > 0.3 ? a_lightSamples : max(ceil(a_lightSamples * 0.5), 2.0);
				const float stride = (a_lightSamples - 1.0) / max(lightSamples - 1.0, 1.0);
				float lightDepth = 0.0, previous = 0.0;
				[loop] for (float j = 0.0; j < lightSamples; j += 1.0)
				{
					const float distance = CloudMarch.z * exp2(j * stride);
					const float3 samplePosition = world + lightDir * distance;
					const float sampleHeight = (samplePosition.z - CloudShell.x) / thickness;
					lightDepth += Clouds::Density(samplePosition, saturate(sampleHeight), max(footprint * 2.0, distance - previous), j > 0.0) * extinction * (distance - previous);
					previous = distance;
				}
				[branch] if (t - lightT > 5.0)
				{
					lightTransmittance = Atmosphere::SunTransmittance(TransmittanceLut, LinearSampler, p, r, dot(position, lightDir) / r);
					lightT = t;
				}
				// Single scattering through the cloud toward the light, plus the multiply scattered light: for an
				// optically thick, conservative medium the diffuse transmission falls as 1 / (1 + 0.75 (1 - g) tau)
				// (two-stream diffusion, g about 0.85 for droplets), scattered about isotropically. Octave sums
				// (Wrenninge) lose most of this energy in thick clouds, which then render as storm grey. Near the lit
				// surface the diffusive field's fluence is two to three times the incident flux, so the isotropic share
				// 1 / (4 pi) is scaled by CloudMarch.w (2.5 by default: fair cumulus white rather than grey).
				const float diffuse = 1.0 / (1.0 + 0.11 * lightDepth);
				const float beer = exp(-lightDepth);
				float direct = beer * lightPhase;
				float multiple = 0.0;
				float ambientShare = 1.0;
				const float model = CloudShape.y;
				[branch] if (model < 0.5)
				{
					multiple = msStrength * diffuse / (4.0 * Clouds::PI);
				}
				else if (model < 1.5)
				{
					// Wrenninge's octaves (Hillaire 2016, UE5): each scatters half as much, sees half the extinction and half
					// the phase's anisotropy; the diffusion term keeps the deep interior from going black.
					float a = 0.5, b = 0.5, c = 0.5;
					[unroll] for (int octave = 0; octave < 2; ++octave)
					{
						multiple += a * exp(-b * lightDepth) * Clouds::Phase(cosLight, c);
						a *= 0.5;
						b *= 0.5;
						c *= 0.5;
					}
					multiple += msStrength * 0.4 * diffuse / (4.0 * Clouds::PI);
					// Schneider 2015's powder: in-scattering grows with the depth below the lit surface, so edges facing
					// the viewer away from the sun darken.
					const float powder = lerp(1.0, 1.0 - exp(-2.0 * lightDepth), saturate(0.5 - 0.5 * cosLight) * CloudShape.w);
					direct *= powder;
					multiple *= powder;
				}
				else
				{
					// Nubis (2022, 2023): the multiply scattered light is a probability field over the dimensional profile,
					// deeper inside more likely, attenuated toward the light with a relaxed extinction (more so toward the
					// sun and inside: the inner glow), and directional through its own phase; near the surface little of it
					// reaches the eye (dark edges).
					const float k = lerp(CloudTuning.z, lerp(CloudTuning.z, CloudTuning.w, profile), saturate(cosLight / 0.9));
					multiple = msStrength * lerp(CloudTuning.y, 1.0, profile) * exp(-lightDepth * k) * Clouds::HenyeyGreenstein(0.3, cosLight);
					// The sky's light reaches the surface and less of the core.
					ambientShare = lerp(CloudTuning.x, 1.0, sqrt(saturate(1.0 - profile)));
				}
				// FO4 radiance carries pi: a light of illuminance E scatters pi * E * phase.
				const float3 sunPart = lightIlluminance * lightTransmittance * Clouds::PI;
				// The light from around: the sky above and the ground below (a Lambertian ground of the atmosphere's albedo
				// lit by the sun and the sky; FO4 lights carry no 1/pi, so its radiance is albedo times irradiance). A point
				// near the base sees mostly the ground, one near the top mostly the sky. CloudLighting.y scales the ground.
				const float3 groundLight = FO4SharedData::AtmosphereData[5].rgb * (lightIlluminance * lightTransmittance * saturate(lightDir.z) + ambient) * CloudLighting.y * 2.0;
				const float up = saturate(height);
				const float3 skyLight = (ambient * lerp(0.5, 1.0, up) + groundLight * lerp(0.5, 0.0, up)) * ambientShare;
				float3 light = sunPart * (direct + multiple) + skyLight;
				[branch] if (CloudShape.z > 0.5)
				{
					const uint view = (uint)CloudShape.z;
					light = view == 1 ? sunPart * direct : view == 2 ? sunPart * multiple :
					                                   view == 3     ? skyLight :
					                                   view == 4     ? float3(saturate(lightDepth / 50.0), saturate(lightDepth / 10.0), saturate(lightDepth / 2.0)) :
					                                                   float3(profile, profile, profile);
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
			t += dt;
		}
	}
	const float opacity = 1.0 - transmittance;
	const float depth = opacity > 1e-4 ? depthSum / opacity : end;
	// Distant clouds sink into the sky behind them, which already carries the atmosphere and the weather's fog.
	float fade = CloudCamera.w;
	[branch] if (opacity > 1e-4)
	{
		// Weathers that keep their authored sky leave the sky unfogged (FO4/Atmosphere/Fog.hlsli SkyFog): so do the clouds.
		fade *= AtmosphereTransmittance(p, origin, dir, depth) * lerp(WeatherFogTransmittance(dir), 1.0, FO4SharedData::AtmosphereData[15].w);
		fade *= saturate((CloudShell.w - depth) / (0.25 * CloudShell.w));
	}
	a_cloud = float4(radiance * fade, 1.0 - opacity * fade);
	a_depth = depth;
	// The fade reveals the sky behind as the haze in front of a distant cloud; whatever lies beyond the atmosphere (stars,
	// moon, sun) stays behind the cloud's full opacity.
	a_opacity = opacity * CloudCamera.w;
}

// Crepuscular rays over the sky: the share of the sun's single scattering along the view, out to a_end km, that the
// clouds' shadows take away (Hillaire 2016 and UE5 shadow the atmosphere's march with the cloud shadow map). The
// composite multiplies the sky (and the haze share of a distant cloud) by one minus it, so the shafts darken the sky
// behind them and never go negative. Points above the layer's top are lit; within the layer the shadow fades in.
float ShaftFactor(float3 a_dir, float a_end)
{
	[branch] if (CloudShafts.x <= 0.0 || FO4SharedData::AtmosphereData[16].w < 0.5) return 1.0;
	const float3 sunDir = FO4SharedData::AtmosphereData[6].xyz;
	[branch] if (sunDir.z <= 0.02) return 1.0;
	const Atmosphere::Params p = Atmosphere::MakeParams(FO4SharedData::AtmosphereData);
	const float3 origin = float3(0.0, 0.0, p.bottomRadius + max(CloudCamera.z, 0.0));
	const float cosSun = dot(a_dir, sunDir);
	const float phaseR = Atmosphere::RayleighPhase(cosSun), phaseM = Atmosphere::CornetteShanksPhase(p.mieG, cosSun);
	const float unitsToKm = FO4SharedData::AtmosphereData[0].w;
	const float steps = CloudShafts.z;
	float3 throughput = 1.0;
	float lost = 0.0, total = 0.0, t = 0.0;
	[loop] for (float k = 0.0; k < steps; k += 1.0)
	{
		// Denser near the camera, where the shafts are widest on screen.
		const float next = a_end * pow((k + 1.0) / steps, 2.0);
		const float dt = next - t;
		const float mid = t + 0.5 * dt;
		t = next;
		const float3 position = origin + a_dir * mid;
		const float r = length(position);
		const Atmosphere::Medium m = Atmosphere::SampleMedium(p, r - p.bottomRadius);
		const float3 sunT = Atmosphere::SunTransmittance(TransmittanceLut, LinearSampler, p, r, dot(position, sunDir) / r);
		const float s = dot((m.rayleigh * phaseR + m.mie * phaseM) * sunT * throughput, float3(0.2126, 0.7152, 0.0722)) * dt;
		const float altitude = r - p.bottomRadius;
		const float below = saturate((CloudShell.y - altitude) / max(CloudShell.y - CloudShell.x, 0.01));
		const float shadow = Atmosphere::CloudShadow(WorldCloudShadows, LinearSampler, FO4SharedData::AtmosphereData[16], FO4SharedData::AtmosphereData[17],
			a_dir * (mid / unitsToKm), FrameBuffer::CameraPosAdjust.xy, sunDir);
		lost += s * (1.0 - shadow) * below;
		total += s;
		throughput *= exp(-m.extinction * dt);
	}
	return saturate(1.0 - lost / max(total * CloudShafts.w, 1e-8) * CloudShafts.x);
}

[numthreads(8, 8, 1)] void CS_CloudTrace(uint2 a_id : SV_DispatchThreadID) {
	if (any(a_id >= (uint2)CloudViewport.xy))
		return;
	SetCoverage();
	// This frame's texel of the block (the history fills the rest by reprojection).
	const float2 pixel = a_id * BlockSize() + CloudTemporal.xy;
	const float2 uv = (pixel + 0.5) / CloudViewport.zw;
	float4 cloud;
	float depth, opacity;
	const float3 dir = ViewRay(uv);
	// The history pixel's angular width.
	const float pixelAngle = length(ViewRay(uv + float2(1.0 / CloudViewport.z, 0.0)) - dir);
	March(dir, TemporalJitter(pixel), CloudMarch.x, CloudMarch.y, pixelAngle, cloud, depth, opacity);
	// The rays reach past an opaque cloud only as far as the cloud.
	const float shaft = ShaftFactor(dir, opacity > 0.5 ? min(depth, CloudShafts.y) : CloudShafts.y);
	[branch] if ((uint)CloudShape.z == 6)
	{
		// Debug: blue without a shadow map or strength, green with the sun too low, red the shafts' share.
		const bool noMap = CloudShafts.x <= 0.0 || FO4SharedData::AtmosphereData[16].w < 0.5;
		const bool lowSun = FO4SharedData::AtmosphereData[6].z <= 0.02;
		cloud = float4(noMap ? float3(0.0, 0.0, 2.0) : lowSun ? float3(0.0, 2.0, 0.0) :
																float3((1.0 - shaft) * 8.0, 0.0, 0.0),
			0.0);
	}
	// The shafts dim what the composite lets through (the sky behind and the haze share of a distant cloud), not the
	// cloud's own light.
	OutCloud[a_id] = float4(cloud.rgb, cloud.a * shaft);
	OutDepth[a_id] = float2(depth, opacity);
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

// The history: each frame refreshes one texel of every block (4x4 at full resolution, 2x2 at half) from the trace; the
// rest come from the previous history reprojected through the cloud depth and the wind's drift, clamped to this
// frame's neighbourhood (the 3x3 trace texels around) so moving or changing clouds do not smear. The group shares the
// trace texels its blocks need, read once.
static const uint kReprojectGroup = 8;
static const uint kWindowMax = kReprojectGroup / 2 + 2;  // trace texels across a group's window at 2x2 blocks
groupshared float4 g_traceColor[kWindowMax * kWindowMax];
groupshared float g_traceOpacity[kWindowMax * kWindowMax];

[numthreads(kReprojectGroup, kReprojectGroup, 1)] void CS_CloudReproject(uint2 a_id : SV_DispatchThreadID, uint2 a_group : SV_GroupID, uint a_index : SV_GroupIndex) {
	const uint size = BlockSize();
	const int window = (int)(kReprojectGroup / size) + 2;
	const int2 first = int2(a_group * kReprojectGroup / size) - 1;
	if (a_index < (uint)(window * window)) {
		const int2 tap = clamp(first + int2(a_index % window, a_index / window), 0, int2(CloudViewport.xy) - 1);
		g_traceColor[a_index] = TraceTexture.Load(int3(tap, 0));
		g_traceOpacity[a_index] = TraceDepth.Load(int3(tap, 0)).y;
	}
	GroupMemoryBarrierWithGroupSync();
	if (any(a_id >= (uint2)CloudViewport.zw))
		return;
	const uint2 block = a_id / size;
	const int2 local = int2(block) - first;
	const bool traced = all(a_id == block * size + (uint2)CloudTemporal.xy);
	const float2 uv = (a_id + 0.5) / CloudViewport.zw;
	const float4 exact = g_traceColor[local.y * window + local.x];
	const float4 current = TraceTexture.SampleLevel(LinearSampler, uv, 0);
	const float2 exactDepth = TraceDepth.Load(int3(min(block, (uint2)CloudViewport.xy - 1), 0));
	const float2 currentDepth = TraceDepth.SampleLevel(LinearSampler, uv, 0);
	const float depth = currentDepth.x;
	float4 result = traced ? exact : current;
	float2 resultDepth = traced ? exactDepth : currentDepth;
	[branch] if (CloudTemporal.z > 0.5)
	{
		const float unitsToKm = FO4SharedData::AtmosphereData[0].w;
		const float3 dir = ViewRay(uv);
		// The cloud point a frame ago: where the wind carried it from (the clouds move by minus the drift).
		const float3 previousOffset = dir * (depth / unitsToKm) + float3(CloudMotion.xy / unitsToKm, 0.0) + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz;
		const float4 clip = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(previousOffset, 1.0));
		if (clip.w > 0.0) {
			const float2 previousUV = clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
			if (all(previousUV >= 0.0) && all(previousUV <= 1.0)) {
				float4 low = 1e9, high = -1e9;
				float lowOpacity = 1e9, highOpacity = -1e9;
				[unroll] for (int y = -1; y <= 1; ++y)
				{
					[unroll] for (int x = -1; x <= 1; ++x)
					{
						const int index = (local.y + y) * window + local.x + x;
						low = min(low, g_traceColor[index]);
						high = max(high, g_traceColor[index]);
						lowOpacity = min(lowOpacity, g_traceOpacity[index]);
						highOpacity = max(highOpacity, g_traceOpacity[index]);
					}
				}
				const float4 history = clamp(HistoryTexture.SampleLevel(LinearSampler, previousUV, 0), low, high);
				// Only this frame's traced texel adds a sample; the others keep their reprojected history inside the
				// neighbourhood (blending them toward the upsampled trace pulled the detail back to the trace's resolution).
				// A quarter per refresh with 16-frame blocks (about four samples kept), half with 4-frame blocks.
				const float weight = traced ? (size >= 4 ? 0.25 : 0.5) : 0.0;
				result = lerp(history, exact, weight);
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
	[branch] if (a_sunDir.z < 0.02) return 0.0;
	// The whole crossing of the layer by the sun's ray through the point (a point inside the layer counts the part below
	// it too: Cloud Shadows' shell point stands for the ground point under it).
	const float start = (CloudShell.x - a_point.z) / a_sunDir.z;
	const float end = (CloudShell.y - a_point.z) / a_sunDir.z;
	const float span = end - start;
	[branch] if (span <= 0.0) return 0.0;
	const float thickness = CloudShell.y - CloudShell.x;
	float depth = 0.0;
	[loop] for (float i = 0.0; i < 12.0; i += 1.0)
	{
		const float3 position = a_point + a_sunDir * (start + span * (i + 0.5) / 12.0);
		depth += Clouds::Density(position, (position.z - CloudShell.x) / thickness, span / 12.0, true);
	}
	return depth * CloudWeather.z * span / 12.0;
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
// the surfaces' shadows follow the volumetric clouds.
[numthreads(8, 8, 1)] void CS_CloudShadowCube(uint3 a_id : SV_DispatchThreadID) {
	uint size, height, faces;
	OutShadowCube.GetDimensions(size, height, faces);
	if (any(a_id.xy >= size) || a_id.z >= 6)
		return;
	SetCoverage();
	const float3 dir = normalize(CubeDirection(a_id.z, (a_id.xy + 0.5) / size * 2.0 - 1.0));
	float occlusion = 0.0;
	[branch] if (dir.z > 0.01 && CloudCamera.w > 0.0)
	{
		// Cloud Shadows' shell: 2 km above a planet of 6371 km, the camera on its surface.
		const float radius = 6371.0, shell = 2.0;
		const float b = radius * dir.z;
		const float t = -b + sqrt(max(b * b + (radius + shell) * (radius + shell) - radius * radius, 0.0));
		const float3 offset = dir * t;
		const float3 world = float3(CloudCamera.xy + offset.xy, max(CloudCamera.z, 0.0) + offset.z);
		occlusion = (1.0 - exp(-SunOpticalDepth(world, FO4SharedData::AtmosphereData[6].xyz))) * CloudCamera.w;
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
	OutShadowMap[uint2(a_id.x, row)] = exp(-SunOpticalDepth(world, FO4SharedData::AtmosphereData[6].xyz) * CloudCamera.w);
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
		March(dir, 0.5, 32.0, 3.0, 2.0 / size, cloud, depth, opacity);
	OutCloudCube[uint3(a_id, face)] = float4(cloud.rgb, 1.0 - cloud.a);
}

	// Cloud Shadows' cube (any size) from the small occlusion cube, every frame: Cloud Shadows rewrites its cube from the
	// 2D layers' draws each frame.
	[numthreads(8, 8, 1)] void CS_CloudShadowCubeCopy(uint3 a_id : SV_DispatchThreadID)
{
	uint size, height, faces;
	OutShadowCube.GetDimensions(size, height, faces);
	if (any(a_id.xy >= size) || a_id.z >= 6)
		return;
	const float3 dir = normalize(CubeDirection(a_id.z, (a_id.xy + 0.5) / size * 2.0 - 1.0));
	OutShadowCube[a_id] = OcclusionCube.SampleLevel(LinearSampler, dir, 0);
}
