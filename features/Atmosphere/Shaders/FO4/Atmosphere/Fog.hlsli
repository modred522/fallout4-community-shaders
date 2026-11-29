#ifndef FO4_ATMOSPHERE_FOG_HLSLI
#define FO4_ATMOSPHERE_FOG_HLSLI

// Aerial perspective, height fog and volumetric light for the native fog consumers (DFComposite, Effect, DistantTree,
// Water, Sky). The atmosphere's haze comes from the 32^3 camera-frustum volume (CS_AerialPerspective). Within the
// volumetric range the froxel volume (CS_FroxelInject / CS_FroxelIntegrate) holds the weather's fog with the sun's
// shadows; beyond it the fog is the analytic integral of the same exponential height profile, lit by the sun and moon
// through the transmittance LUT and by the sky's ambient. Needs FO4SharedData (b7) and the substrate's FrameBuffer.

#include "FO4/Atmosphere/Lut.hlsli"
#include "FO4/Atmosphere/SkyFog.hlsli"
#include "FO4/ForwardPosition.hlsli"
#include "FO4/LinearSampler.hlsli"

Texture2D<float4> AtmosphereTransmittance : register(t92);
Texture2DArray<float4> AtmosphereSkyView : register(t93);
Texture3D<float4> AtmosphereAerial : register(t94);
Texture2D<float4> AtmosphereAmbient : register(t95);
Texture3D<float4> AtmosphereFroxel : register(t96);
TextureCube<float4> AtmosphereSkyFog : register(t97);

namespace Atmosphere
{
	bool Active()
	{
		return FO4SharedData::AtmosphereData[8].w == kProducedMarker;
	}

	// The aerial perspective volume and the ambient have been produced.
	bool FogActive()
	{
		return Active() && FO4SharedData::AtmosphereData[14].y > 0.5;
	}

	bool FroxelActive()
	{
		return FogActive() && FO4SharedData::AtmosphereData[14].w > 0.5;
	}

	Params Current()
	{
		return MakeParams(FO4SharedData::AtmosphereData);
	}

	float HenyeyGreenstein(float a_g, float a_cos)
	{
		const float g2 = a_g * a_g;
		return (1.0 - g2) / (4.0 * PI * pow(max(1.0 + g2 - 2.0 * a_g * a_cos, 1e-4), 1.5));
	}

	// The screen volumes follow the main camera; other views (the sky reflection cube, water reflections) read the
	// analytic fog only. A pixel belongs to the main view when its ray matches the main camera's ray through its UV.
	bool MainView(float3 a_dir, float2 a_uv)
	{
		const float4 viewPoint = mul(FrameBuffer::CameraProjInverse, float4(a_uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.5, 1.0));
		const float3 ray = normalize(FrameBuffer::ViewToWorld(viewPoint.xyz / viewPoint.w, false));
		return dot(ray, a_dir) > 0.999;
	}

	// Height fog between the camera and a camera-relative offset (world units): transmittance and in-scattered
	// radiance (FO4 units). Density is sigma0 * (a + (1 - a) * exp(-(h - h0) / H)), integrated in closed form.
	void HeightFog(float3 a_offset, float3 a_authored, out float a_transmittance, out float3 a_inscatter)
	{
		const float4 fog0 = FO4SharedData::AtmosphereData[12];
		const float4 fog1 = FO4SharedData::AtmosphereData[13];
		const float unitsToKm = FO4SharedData::AtmosphereData[0].w;
		const float length = sqrt(dot(a_offset, a_offset)) * unitsToKm;
		const float cameraHeight = FO4SharedData::AtmosphereData[11].w;
		const float deltaHeight = a_offset.z * unitsToKm;
		const float x = deltaHeight * fog0.w;
		const float slope = abs(x) > 1e-4 ? (1.0 - exp(-x)) / x : 1.0 - 0.5 * x;
		const float layer = exp(-(cameraHeight - fog0.z) * fog0.w);
		// The near veil (a thin layer in front of the camera) at the camera's height.
		const float4 veil = FO4SharedData::AtmosphereData[19];
		const float opticalDepth = fog0.x * length * (fog0.y + (1.0 - fog0.y) * min(layer * slope, 64.0)) +
		                           veil.x * saturate((length - veil.y) * veil.z) * (fog0.y + (1.0 - fog0.y) * min(layer, 64.0));
		a_transmittance = max(exp(-opticalDepth), 1.0 - fog1.z);

		const Params p = Current();
		const float r = CameraRadius(p);
		const float3 view = length > 0.0 ? a_offset * (unitsToKm / length) : float3(0.0, 0.0, 1.0);
		const float3 sunDir = FO4SharedData::AtmosphereData[6].xyz;
		const float3 moonDir = FO4SharedData::AtmosphereData[8].xyz;
		// FO4 radiance carries pi: a light of illuminance E scatters pi * E * phase.
		const float3 sun = FO4SharedData::AtmosphereData[7].rgb * SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, sunDir.z) *
		                   HenyeyGreenstein(fog1.y, dot(view, sunDir));
		const float3 moon = FO4SharedData::AtmosphereData[9].rgb * SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, moonDir.z) *
		                    HenyeyGreenstein(fog1.y, dot(view, moonDir));
		float3 ambient = lerp(AtmosphereAmbient.Load(int3(0, 0, 0)).rgb, FO4SharedData::AtmosphereData[18].rgb, FO4SharedData::AtmosphereData[18].w);
		// Clear weathers: the ambient part of the airlight is the sky along the view, so far surfaces fade into the sky
		// behind them rather than into one haze color.
		ambient = lerp(ambient, SkyFogColor(AtmosphereSkyFog, LinearSampler, view, length), FO4SharedData::AtmosphereData[17].z);
		// Under cloud cover the sky is the authored one, and so is the fog's color: the weather's fog color already holds
		// its lighting, which the clear-sky model cannot.
		const float3 light = lerp(fog1.x * ((sun + moon) * PI + ambient), a_authored, FO4SharedData::AtmosphereData[15].w);
		a_inscatter = (1.0 - a_transmittance) * light;
	}

	// A camera-frustum volume whose slices end at range * ((k + 1) / N)^2; the first slice fades in from the camera.
	float4 SampleSliced(Texture3D<float4> a_volume, float2 a_uv, float a_distanceKm, float a_rangeKm)
	{
		uint width, height, depth;
		a_volume.GetDimensions(width, height, depth);
		const float w = sqrt(saturate(a_distanceKm / a_rangeKm));
		const float slice = w * depth - 1.0;
		const float4 sample = a_volume.SampleLevel(LinearSampler, float3(a_uv, (max(slice, 0.0) + 0.5) / depth), 0);
		const float fade = saturate(slice + 1.0);
		return float4(sample.rgb * fade, lerp(1.0, sample.a, fade));
	}

	// The atmosphere's haze: rgb in-scatter, a transmittance. Under cloud cover the clear-sky haze loses its blue.
	float4 Aerial(float2 a_uv, float a_distanceKm)
	{
		const float4 sample = SampleSliced(AtmosphereAerial, a_uv, a_distanceKm, FO4SharedData::AtmosphereData[14].x);
		const float3 haze = lerp(sample.rgb, dot(sample.rgb, float3(0.2126, 0.7152, 0.0722)).xxx, FO4SharedData::AtmosphereData[15].w);
		return float4(haze, sample.a);
	}

	// The weather's fog in front of a camera-relative offset: the froxel volume within the volumetric range (with the
	// sun's shadows), the analytic height fog for the stretch beyond it.
	void Fog(float3 a_offset, float2 a_uv, bool a_mainView, float3 a_authored, out float a_transmittance, out float3 a_inscatter)
	{
		[branch] if (a_mainView && FroxelActive())
		{
			const float unitsToKm = FO4SharedData::AtmosphereData[0].w;
			const float distance = sqrt(dot(a_offset, a_offset)) * unitsToKm;
			const float range = FO4SharedData::AtmosphereData[14].z;
			const float4 volume = SampleSliced(AtmosphereFroxel, a_uv, min(distance, range), range);
			float beyond = 1.0;
			float3 beyondLight = 0.0;
			if (distance > range) {
				float total, start;
				float3 totalLight, startLight;
				HeightFog(a_offset, a_authored, total, totalLight);
				HeightFog(a_offset * (range / distance), a_authored, start, startLight);
				beyond = saturate(total / max(start, 1e-4));
				beyondLight = (1.0 - beyond) * totalLight / max(1.0 - total, 1e-4);
			}
			a_transmittance = beyond * volume.a;
			// The volume carries the physical share and the local lights; the authored share fills its extinction.
			a_inscatter = beyondLight * volume.a + volume.rgb + FO4SharedData::AtmosphereData[15].w * a_authored * (1.0 - volume.a);
			// The weather's maximum opacity holds for the whole path (HeightFog caps the analytic stretch on its own).
			const float floorTransmittance = 1.0 - FO4SharedData::AtmosphereData[13].z;
			if (a_transmittance < floorTransmittance) {
				a_inscatter *= (1.0 - floorTransmittance) / max(1.0 - a_transmittance, 1e-4);
				a_transmittance = floorTransmittance;
			}
			return;
		}
		HeightFog(a_offset, a_authored, a_transmittance, a_inscatter);
	}

	// Covered weathers outdoors follow the stock fog where a site computes it: its amount (a_stockAmount, negative when
	// the site has none) and its final color (a_stockColor: sun or moon glow and the stock's gray modulation, which keeps
	// lit surfaces readable) replace the fitted model's authored share; the model keeps the physical share and the local
	// lights. The fitted curve cannot follow every stock term (the near ramp, height blends, the gray modulation), and NAC's
	// night fog walled buildings off flat against its sky. Row 19 w is the share (0 indoors and in clear weathers).
	void StockShare(float3 a_authored, float3 a_stockColor, float a_stockAmount, inout float a_transmittance, inout float3 a_inscatter)
	{
		const float share = FO4SharedData::AtmosphereData[19].w;
		[branch] if (share <= 0.0 || a_stockAmount < 0.0) return;
		const float authoredShare = FO4SharedData::AtmosphereData[15].w;
		const float3 rest = max(a_inscatter - authoredShare * a_authored * (1.0 - a_transmittance), 0.0);
		// The fog density setting scales the stock fog's optical depth as it scales the fitted model's.
		const float stockTransmittance = pow(max(1.0 - saturate(a_stockAmount), 1e-6), max(FO4SharedData::AtmosphereData[17].w, 0.0));
		const float transmittance = lerp(a_transmittance, stockTransmittance, share);
		a_inscatter = rest + authoredShare * lerp(a_authored, a_stockColor, share) * (1.0 - transmittance);
		a_transmittance = transmittance;
	}

	// Covered weathers outdoors: the authored fog color becomes the sky along the view (the stock's gray modulation kept
	// on top), so far surfaces fade into the authored sky behind them. The stock fog color is one color for the whole
	// view; under NAC's night fog it stood brighter than the sky behind the buildings. a_hasColor: a_color is the surface.
	void SkyMatch(float3 a_offset, float a_distance, float3 a_color, bool a_hasColor, inout float3 a_authored, inout float3 a_stockColor)
	{
		const float share = FO4SharedData::AtmosphereData[17].y;
		[branch] if (share <= 0.0 || a_distance <= 0.0) return;
		const float3 sky = SkyFogColor(AtmosphereSkyFog, LinearSampler, a_offset / a_distance, a_distance * FO4SharedData::AtmosphereData[0].w);
		const bool gray = a_hasColor && any(abs(a_stockColor - a_authored) > 1e-4);
		const float g = saturate(dot(a_color, float3(1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0)));
		a_stockColor = lerp(a_stockColor, gray ? lerp(sky, g.xxx, g) : sky, share);
		a_authored = lerp(a_authored, sky, share);
	}

	// Fogged color of a surface: the haze, then the fog in front of it. a_authored is the stock fog color at the site
	// (sunlit, without the gray modulation); a_stockColor and a_stockAmount are the stock fog's final color and amount
	// there (StockShare).
	float3 Apply(float3 a_color, float3 a_offset, float2 a_uv, float3 a_authored, float3 a_stockColor, float a_stockAmount)
	{
		const float unitsToKm = FO4SharedData::AtmosphereData[0].w;
		const float distance = sqrt(dot(a_offset, a_offset));
		const bool mainView = distance > 0.0 && MainView(a_offset / distance, a_uv);
		const float4 aerial = mainView ? Aerial(a_uv, distance * unitsToKm) : float4(0.0, 0.0, 0.0, 1.0);
		float3 authored = a_authored, stockColor = a_stockColor;
		SkyMatch(a_offset, distance, a_color, true, authored, stockColor);
		float transmittance;
		float3 inscatter;
		Fog(a_offset, a_uv, mainView, authored, transmittance, inscatter);
		StockShare(authored, stockColor, a_stockAmount, transmittance, inscatter);
		return (a_color * aerial.a + aerial.rgb) * transmittance + inscatter;
	}

	float3 Apply(float3 a_color, float3 a_offset, float2 a_uv, float3 a_authored)
	{
		return Apply(a_color, a_offset, a_uv, a_authored, a_authored, -1.0);
	}

	// Without a stock fog color at hand: the weather's.
	float3 Apply(float3 a_color, float3 a_offset, float2 a_uv)
	{
		return Apply(a_color, a_offset, a_uv, FO4SharedData::AtmosphereData[15].rgb);
	}

	// Deferred composite sites: a view-space position.
	float3 ApplyView(float3 a_color, float3 a_viewPosition, float3 a_authored, float3 a_stockColor, float a_stockAmount)
	{
		return Apply(a_color, FrameBuffer::ViewToWorld(a_viewPosition), FrameBuffer::ViewToUV(a_viewPosition), a_authored, a_stockColor, a_stockAmount);
	}

	float3 ApplyView(float3 a_color, float3 a_viewPosition, float3 a_authored)
	{
		return ApplyView(a_color, a_viewPosition, a_authored, a_authored, -1.0);
	}

	// Hardware-blended fog (lerp(destination, color, amount)): the same result with the mean transmittance.
	float4 Layer(float3 a_offset, float2 a_uv, float3 a_authored, float3 a_stockColor, float a_stockAmount)
	{
		const float unitsToKm = FO4SharedData::AtmosphereData[0].w;
		const float distance = sqrt(dot(a_offset, a_offset));
		const bool mainView = distance > 0.0 && MainView(a_offset / distance, a_uv);
		const float4 aerial = mainView ? Aerial(a_uv, distance * unitsToKm) : float4(0.0, 0.0, 0.0, 1.0);
		float3 authored = a_authored, stockColor = a_stockColor;
		SkyMatch(a_offset, distance, 0.0, false, authored, stockColor);
		float transmittance;
		float3 inscatter;
		Fog(a_offset, a_uv, mainView, authored, transmittance, inscatter);
		StockShare(authored, stockColor, a_stockAmount, transmittance, inscatter);
		const float amount = 1.0 - aerial.a * transmittance;
		return float4((aerial.rgb * transmittance + inscatter) / max(amount, 1e-4), amount);
	}

	float4 Layer(float3 a_offset, float2 a_uv, float3 a_authored)
	{
		return Layer(a_offset, a_uv, a_authored, a_authored, -1.0);
	}

	float4 LayerView(float3 a_viewPosition, float3 a_authored, float3 a_stockColor, float a_stockAmount)
	{
		return Layer(FrameBuffer::ViewToWorld(a_viewPosition), FrameBuffer::ViewToUV(a_viewPosition), a_authored, a_stockColor, a_stockAmount);
	}

	float4 LayerView(float3 a_viewPosition, float3 a_authored)
	{
		return LayerView(a_viewPosition, a_authored, a_authored, -1.0);
	}

	// The weather's fog in front of the sky (the sky-view LUT already holds the atmosphere's own haze); in the main view
	// the froxel volume adds the light shafts against the sky. The stock fog only covers surfaces, and its density barely
	// falls with height (NAC's high density scale is 0.9), so the fog is taken as a ground layer: out to the fog distance
	// along the horizon, where distant terrain meets the sky, but only up to the layer's top (its height range above its
	// base, at least 200 m above the camera) higher up. The near veil fits how fast the stock fog covers nearby surfaces
	// and stays off the sky. Out to the fog distance in every direction, a clear NAC sky was 75-85 percent fog.
	void SkyFog(float3 a_dir, float2 a_uv, out float a_transmittance, out float3 a_inscatter)
	{
		a_transmittance = 1.0;
		a_inscatter = 0.0;
		const float skyDistance = FO4SharedData::AtmosphereData[13].w;
		if (skyDistance > 0.0) {
			const float4 fog0 = FO4SharedData::AtmosphereData[12];
			const float unitsToKm = FO4SharedData::AtmosphereData[0].w;
			const float cameraHeight = FO4SharedData::AtmosphereData[11].w;
			const float layerTop = max(fog0.z + 3.0 / max(fog0.w, 1e-4) - cameraHeight, 0.2);
			const float distance = a_dir.z > 0.0 ? min(skyDistance, layerTop / a_dir.z) : skyDistance;
			Fog(a_dir * (distance / unitsToKm), a_uv, MainView(a_dir, a_uv), FO4SharedData::AtmosphereData[15].rgb, a_transmittance, a_inscatter);
			const float4 veil = FO4SharedData::AtmosphereData[19];
			const float layer = exp(-(cameraHeight - fog0.z) * fog0.w);
			const float veilTransmittance = exp(-veil.x * saturate((distance - veil.y) * veil.z) * (fog0.y + (1.0 - fog0.y) * min(layer, 64.0)));
			const float transmittance = saturate(a_transmittance / max(veilTransmittance, 1e-4));
			a_inscatter *= (1.0 - transmittance) / max(1.0 - a_transmittance, 1e-4);
			a_transmittance = transmittance;
		}
		// Covered weathers keep their authored sky, which already is the fog's sky (the stock fog leaves the sky alone).
		const float share = FO4SharedData::AtmosphereData[15].w;
		a_transmittance = lerp(a_transmittance, 1.0, share);
		a_inscatter *= 1.0 - share;
	}

	// Alpha-blended sky layers (dome, clouds): over the fogged dome, a fogged layer composites to the fogged result.
	float3 FogSky(float3 a_dir, float2 a_uv, float3 a_sky)
	{
		float transmittance;
		float3 inscatter;
		SkyFog(a_dir, a_uv, transmittance, inscatter);
		return a_sky * transmittance + inscatter;
	}

	// Additive sky elements (sun, moon, glare, stars) only fade.
	float SkyFogTransmittance(float3 a_dir, float2 a_uv)
	{
		float transmittance;
		float3 inscatter;
		SkyFog(a_dir, a_uv, transmittance, inscatter);
		return transmittance;
	}
}

#endif
