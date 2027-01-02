#ifndef FO4_ATMOSPHERE_VOLUMETRIC_CLOUDS_HLSLI
#define FO4_ATMOSPHERE_VOLUMETRIC_CLOUDS_HLSLI

#include "FO4/LinearSampler.hlsli"

// Volumetric clouds: single-layer 3D volumetric low clouds (formation volume + vertical cloud profile LUT +
// 128^3 cellular erosion + distance-adaptive 32^3 HF octaves, driven by Description coverage/height/wind with optical
// similarity scaling) beneath photographic middle and high cloud sheets (CloudTraceCS.hlsl HighLayer). Lighting follows
// Hillaire 2016 (energy-conserving integration) with Jendersie and d'Eon 2023 droplet scattering, 4-octave
// forward-biased multiple scattering converging to CloudDeck.h's delta-Eddington slab limit, ground-free
// upper-hemisphere sky ambient, and single-column downward ground bounce. Distances are km.

cbuffer VolumetricClouds : register(b0)
{
	// x trace width, y trace height (a ray per 2x2 block of the history), z history width, w history height (pixels).
	float4 CloudViewport;
	// x layer bottom (km above sea level), y layer top, z planet radius (km), w trace distance limit (km).
	float4 CloudShell;
	// x coverage, y cloud type (0 stratus .. 1 cumulus), z extinction (per km at density 1), w sheet weather map tile (km).
	float4 CloudWeather;
	// xy sheet weather map offset (km, wind), zw 3D volumetric horizontal tile offset (normalized [0, 1)).
	float4 CloudWind;
	// Volumetric cloud state: x calibrated FinalDensity (0..2.05; 0 when CloudVolumes/*.dds textures are absent),
	// y fixed reference scale (1.4 / 0.6 km so LowBase transitions never zoom the horizontal map), z formation volume
	// Z-evolution [0, 1), w 3D billow vertical roll [0, 1).
	float4 CloudVolume;
	// Volumetric 3D morphology overrides (all linearly blendable across weather transitions with zero UV zoom):
	// x 128^3 cellular erosion intensity (default 1.2), y 32^3 HF wisps amount (default 0.24),
	// z Floor Variation multiplier (default 1.0), w Macro Variation gain (default 0.16).
	float4 CloudVolumeShape;
	// x primary steps, y light samples, z first light step (km), w the multiple scattering's art scale.
	float4 CloudMarch;
	// xyz camera position (km, absolute world), w opacity (weathers that keep their authored sky fade the clouds out).
	float4 CloudCamera;
	// Jendersie and d'Eon phase: x HG g, y Draine g, z Draine alpha, w Draine weight.
	float4 CloudPhase;
	// x ambient scale, y sky light share at the cloud base (0.5), z directional sky light share (L1 over mean),
	// w scale of the noise filter's footprint (1: one history pixel).
	float4 CloudLighting;
	// x ground albedo lighting the cloud bases from below, y sky light occlusion (sqrt(1 - field)),
	// z how far deep diffused light turns to the sky light's colour (art, default 0), w light sample 3D erosion (> 0 on).
	float4 CloudShade;
	// xy this frame's traced texel within each 2x2 block of the history, z 1 while the cloud history is valid,
	// w 1 while the current lightning strike's spatial glow history is valid (0 on frame 1 of each new strike).
	float4 CloudTemporal;
	// The world shadow map: xy origin (km, absolute world), z extent (km); w the cloud cube's face this frame.
	float4 CloudShadowMapView;
	// x frame index (for blue-noise jitter), y temporal history share at a traced texel, z share of the optical depth
	// crossed by the beam outside the forward peak (delta-M), w 1 while the surfaces' shadows extend to the horizon (W3.4).
	float4 CloudOptions;
	// Middle/high sheets & debug: x altocumulus photograph (array slice), y photographic shading weight, z 1 while sheets
	// draw (passing light to what lies below), w development debug view (0 off, 1..6 diagnostic views).
	float4 CloudSheets;
	// The middle and high clouds by genus (weather framework W3.6; CloudTraceCS.hlsl HighLayer), each
	// genus's share of the sky and its optical depth where thickest: x, y altocumulus, z, w altostratus.
	float4 CloudMiddleGenera;
	// x, y cirrus, z, w cirrostratus.
	float4 CloudHighGenera;
	// x, y cirrocumulus, zw reserved.
	float4 CloudUpperGenera;
	// The high sheet's ice (weather framework W3.6 step 3b): x, y, z the pristine crystals' share of the scattering for
	// cirrus, cirrostratus and cirrocumulus (the description's HighPristineCrystals); w reserved.
	float4 CloudIceGenera;
	// Suspended particulate albedo tint (neutral [1, 1, 1] for pure water clouds; non-white for volumetric radstorm/dust clouds); w reserved.
	float4 CloudParticulateTint;
};

// Smooth tiling field for the middle and high cloud sheets (CloudNoiseCS.hlsl CS_CloudWeatherMap).
Texture2D<float4> CloudWeatherMap : register(t0);
// Procedural volumetric cloud DX10 DDS textures (Data/Shaders/FO4/Atmosphere/CloudVolumes):
// t18 cloud_formation (256x256x128 RG8: R=coverage/formation, G=floor variation), t19 cloud_shape_128 (128^3 RGBA8),
// t20 cloud_detail_32 (32^3 R8), t21 cloud_profile (64x256 RGBA8 LUT, sampled with LinearSampler clamp).
Texture3D<float2> CloudFormationVolume : register(t18);
Texture3D<float4> CloudShape128 : register(t19);
Texture3D<float> CloudDetail32 : register(t20);
Texture2D<float4> CloudProfileLUT : register(t21);
SamplerState CloudWrapSampler : register(s0);

namespace Clouds
{
	static const float PI = 3.14159265;

	// The top of the layer the trace marches (km above sea level).
	float LayerTop()
	{
		return CloudShell.y;
	}
	// This frame's vertical FOV (radians, for distance-adaptive HF octaves); set once per thread.
	static float g_vFovRad = 1.0;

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

	// Single-layer 3D volumetric low clouds:
	// Conservative density & volumetric extinction over CloudFormationVolume (256x256x128 with continuous Z-evolution),
	// macro & floor variation, CloudProfileLUT (64x256), CloudShape128 primary erosion, and distance-adaptive 32^3 HF
	// detail octaves, scaled by fixed horizontal reference scale (CloudVolume.y = 1.4 / 0.6) so weather transitions
	// never zoom horizontal UVs while conserving vertical optical depth tau.
	float VolumeConservativeDensity(float3 a_position, float a_height, float a_footprint, out float a_floorVarLevel, out float3 a_profile)
	{
		a_floorVarLevel = saturate(a_height);
		a_profile = 0.0;
		const float baseDensity = CloudVolume.x;
		[branch] if (baseDensity <= 1e-4) return 0.0;
		const float scale = max(CloudVolume.y, 0.5);
		const float cloudsScale = 12.0 * scale;
		const float2 uv = a_position.xy / cloudsScale + CloudWind.zw;
		const float alt = saturate(a_height);
		const float formMip = max(log2(max(a_footprint, 1e-4) * 256.0 / cloudsScale), 0.0);
		const float2 form = CloudFormationVolume.SampleLevel(CloudWrapSampler, float3(uv, CloudVolume.z), formMip);
		// Volumetric cloud Macro Variation: CloudVolumeShape.w (default 0.16) ramped in over coverage 0..0.3,
		// out over 1.75..1.95; unit-period sine over Macro Scale 1.3 * 1.35.
		const float macroGain = CloudVolumeShape.w * saturate(baseDensity / 0.3) * (1.0 - saturate((baseDensity - 1.75) / 0.2));
		const float2 mSin = sin(frac(uv / (1.3 * 1.35)) * (2.0 * PI));
		const float finalDensity = clamp(baseDensity + mSin.x * mSin.y * macroGain, -0.2, 3.0);
		const float oneMinus = 1.0 - finalDensity / 6.5;
		const float threshold = oneMinus * oneMinus * oneMinus - 0.25;
		[branch] if (form.x <= threshold) return 0.0;
		const float formCarved = saturate(form.x - threshold) / max(1.0 - threshold, 1e-4);
		// Cloud Floor Variation (Base 0.1 -> Overcast 0.8, height multiplier 0.8, scaled by CloudVolumeShape.z; no sun-angle
		// flattening so geometry is physical): alt - (1 - alt) * form.y^2 * fv.
		const float fv = lerp(0.1, 0.8, saturate(finalDensity - 1.5)) * 0.8 * CloudVolumeShape.z;
		const float floorVarLevel = saturate(alt - (1.0 - alt) * (form.y * form.y * fv));
		a_floorVarLevel = floorVarLevel;
		const float3 profile = CloudProfileLUT.SampleLevel(LinearSampler, float2(saturate(finalDensity / 3.0), 1.0 - floorVarLevel), 0).rgb;
		[branch] if (profile.g <= 1e-3) return 0.0;
		a_profile = profile;
		return saturate(formCarved - (1.0 - profile.r));
	}

	// Cheap downward column optical depth for ground bounce: samples CloudFormationVolume once at (x, y) (formation is
	// constant along the vertical column) and integrates 3 x^2 steps through CloudProfileLUT with mean 3D erosion.
	float VolumeGroundColumnDepth(float3 a_world, float a_groundSpan, float a_thickness, float a_footprint)
	{
		const float baseDensity = CloudVolume.x;
		[branch] if (baseDensity <= 1e-4 || a_groundSpan <= 0.01) return 0.0;
		const float scale = max(CloudVolume.y, 0.5);
		const float cloudsScale = 12.0 * scale;
		const float2 baseUV = a_world.xy / cloudsScale + CloudWind.zw;
		const float baseMip = max(log2(max(a_footprint * 2.0, 1e-4) * 256.0 / cloudsScale), 0.0);
		const float2 form0 = CloudFormationVolume.SampleLevel(CloudWrapSampler, float3(baseUV, CloudVolume.z), baseMip);
		const float macroGain = CloudVolumeShape.w * saturate(baseDensity / 0.3) * (1.0 - saturate((baseDensity - 1.75) / 0.2));
		const float2 mSin0 = sin(frac(baseUV / (1.3 * 1.35)) * (2.0 * PI));
		const float fd0 = clamp(baseDensity + mSin0.x * mSin0.y * macroGain, -0.2, 3.0);
		const float om0 = 1.0 - fd0 / 6.5;
		const float th0 = om0 * om0 * om0 - 0.25;
		const float fc0 = saturate(form0.x - th0) / max(1.0 - th0, 1e-4);
		const float fv0 = lerp(0.1, 0.8, saturate(fd0 - 1.5)) * 0.8 * CloudVolumeShape.z;
		const float extScaleBase = (10000.0 / (a_thickness / 0.7)) * clamp(CloudWeather.z / 200.0, 0.0, 3.0);
		float depth = 0.0;
		float prevG = 0.0;
		[unroll] for (int g = 1; g <= 3; ++g)
		{
			const float curG = (g / 3.0) * (g / 3.0);
			const float segG = (curG - prevG) * a_groundSpan;
			const float sampleZ = a_world.z - (prevG * a_groundSpan + 0.5 * segG);
			prevG = curG;
			const float h = saturate((sampleZ - CloudShell.x) / a_thickness);
			const float fvl = saturate(h - (1.0 - h) * (form0.y * form0.y * fv0));
			const float3 prof = CloudProfileLUT.SampleLevel(LinearSampler, float2(saturate(fd0 / 3.0), 1.0 - fvl), 0).rgb;
			const float cons = saturate(fc0 - (1.0 - prof.r));
			const float cheapShape = max(cons - 0.1474 * (CloudVolumeShape.x * prof.b), 0.0);
			depth += cheapShape * extScaleBase * (prof.g * prof.g * prof.g) * segG;
		}
		return depth;
	}

	// Normalized density at a world position (km) of layer height fraction a_height: returns extinction / CloudWeather.z so
	// callers multiplying by CloudWeather.z obtain exact extinction (per km). a_bound returns 3D-eroded solidity when
	// inside the cloud (or uneroded cons when eroded <= 0 so empty-space stepping never skips eroded pockets).
	float Density(float3 a_position, float a_height, float a_footprint, bool a_cheap, bool a_fine, out float a_bound, out float a_localHeight)
	{
		float3 profile;
		const float cons = VolumeConservativeDensity(a_position, a_height, a_footprint, a_localHeight, profile);
		a_bound = cons;
		[branch] if (cons <= 1e-4) return 0.0;
		const float scale = max(CloudVolume.y, 0.5);
		const float thickness = max(CloudShell.y - CloudShell.x, 0.3);
		const float g3 = profile.g * profile.g * profile.g;
		// Extinction scale 10.0 / m (= 10000 / km) divided by thickness / 0.7 km conserves vertical optical depth tau,
		// scaled by Description.lowDensity relative to cumulus reference 200 / km (up to 3x = 600 / km for dense overcast/rain),
		// and normalized by CloudWeather.z.
		const float extNorm = (10000.0 / (thickness / 0.7)) * g3 * clamp(CloudWeather.z / 200.0, 0.0, 3.0) / max(CloudWeather.z, 1.0);
		[branch] if (a_cheap)
		{
			// Analytical mean 3D erosion over CloudShape128: E[r^3] = 0.1474 (generate_cloud_volumes.py).
			const float cheapShape = max(cons - 0.1474 * (CloudVolumeShape.x * profile.b), 0.0);
			return cheapShape * extNorm;
		}
		// Volumetric cloud erosion: 3D noise scale (1.2, 1.2, 0.696) km * scale.
		// CloudWind.zw is normalized to 12 * scale km (= 10 * 1.2 * scale km), so multiplying by 10 wraps seamlessly.
		const float3 noiseScale = float3(1.2, 1.2, 0.696) * scale;
		const float3 uvw3D = float3(a_position.xy / noiseScale.xy + CloudWind.zw * 10.0, (a_position.z - CloudShell.x) / noiseScale.z + CloudVolume.w);
		const float cellMip = max(log2(max(a_footprint, 1e-4) * 128.0 / noiseScale.x), 0.0);
		const float3 mainRGB = CloudShape128.SampleLevel(CloudWrapSampler, uvw3D, cellMip).rgb;
		const float r3 = mainRGB.r * mainRGB.r * mainRGB.r;          // 3D Erosion Power = 3.0
		float shape = cons - r3 * (CloudVolumeShape.x * profile.b);  // 3D Erosion Intensity (default 1.2)
		// 2-octave distance-adaptive HF wisps on 32^3 cellular noise (primary visible rays only: a_fine).
		// Skip whenever wisps == 0 or CloudShape128 already eroded shape below -0.6 * wisps (HF cannot lift shape above 0).
		[branch] if (a_fine && CloudVolumeShape.y > 1e-4 && shape > -0.6 * CloudVolumeShape.y)
		{
			const float distKm = length(a_position - float3(CloudCamera.xy, max(CloudCamera.z, 0.0)));
			float octaves = min((1.3 * scale / max(distKm, 0.05)) / max(g_vFovRad, 0.2), 2.0);
			[branch] if (octaves > 0.3)
			{
				float hfResult = 0.5;
				float hfStrength = 1.0;
				float3 hfUVW = uvw3D * 3.5;               // HF Scale = 3.5
				const float3 hfDistort = mainRGB * 0.21;  // Distort High Frequency Noise = 0.21
				[loop] while (octaves > 0.3)
				{
					hfResult += (CloudDetail32.SampleLevel(CloudWrapSampler, hfUVW + hfDistort, 0).x - 0.55) * hfStrength * saturate(octaves * 4.0);
					hfStrength *= 0.6;
					hfUVW *= 2.0;
					octaves -= 1.0;
				}
				shape += (hfResult - 0.55) * (CloudVolumeShape.y * mainRGB.b);  // High Frequency Noise Amount (default 0.24)
			}
		}
		// Unscaled camera-near fade (50..550 m) prevents stepping when flying into a cloud without softening overhead bases.
		const float distFade = a_fine ? length(a_position - float3(CloudCamera.xy, max(CloudCamera.z, 0.0))) : 10.0;
		const float closeFade = a_fine ? saturate((distFade - 0.05) / 0.5) : 1.0;
		const float eroded = max(shape, 0.0);
		const float result = eroded * extNorm * closeFade;
		// Skip sub-0.02/km invisible fringe steps (<0.1% opacity per 50m step) so shadow & ground loops don't run on empty air.
		if (result * CloudWeather.z < 0.02)
			return 0.0;
		a_bound = eroded;
		return result;
	}

	// The clouds' outer bound at a world position: the uneroded density, 0 outside every cloud (the long steps over clear
	// sky test it alone: CloudTraceCS.hlsl March).
	float Bound(float3 a_position, float a_height, float a_footprint)
	{
		float floorVarLevel;
		float3 profile;
		return VolumeConservativeDensity(a_position, a_height, a_footprint, floorVarLevel, profile);
	}

	float Density(float3 a_position, float a_height, float a_footprint, bool a_cheap, bool a_fine = true)
	{
		float bound, localHeight;
		return Density(a_position, a_height, a_footprint, a_cheap, a_fine, bound, localHeight);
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
		// The caustic, broadened by finite crystal size, the solar disc, and per-channel spectral width (~1 deg Gaussian
		// kBroad, FWHM ~3.4 deg, peak ~1.4 deg outside inner half-maximum). Shift, onset, and softened caustic follow the
		// convolution to within 2% of its peak; kNorm normalizes each channel over the sphere.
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
