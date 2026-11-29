#ifndef FO4_ATMOSPHERE_FOG_HLSLI
#define FO4_ATMOSPHERE_FOG_HLSLI

// Aerial perspective and height fog for the native fog consumers (DFComposite, Effect, DistantTree, Water, Sky).
// The atmosphere's haze comes from the 32^3 camera-frustum volume (CS_AerialPerspective); the weather's fog is the
// analytic integral of an exponential height profile, lit by the sun and moon through the transmittance LUT and by
// the sky's ambient radiance. Needs FO4SharedData (b7) and the substrate's FrameBuffer.

#include "FO4/Atmosphere/Lut.hlsli"
#include "FO4/LinearSampler.hlsli"

Texture2D<float4> AtmosphereTransmittance : register(t92);
Texture2DArray<float4> AtmosphereSkyView : register(t93);
Texture3D<float4> AtmosphereAerial : register(t94);
Texture2D<float4> AtmosphereAmbient : register(t95);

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

	Params Current()
	{
		return MakeParams(FO4SharedData::AtmosphereData);
	}

	float HenyeyGreenstein(float a_g, float a_cos)
	{
		const float g2 = a_g * a_g;
		return (1.0 - g2) / (4.0 * PI * pow(max(1.0 + g2 - 2.0 * a_g * a_cos, 1e-4), 1.5));
	}

	// Height fog between the camera and a camera-relative offset (world units): transmittance and in-scattered
	// radiance (FO4 units). Density is sigma0 * (a + (1 - a) * exp(-(h - h0) / H)), integrated in closed form.
	void HeightFog(float3 a_offset, out float a_transmittance, out float3 a_inscatter)
	{
		const float4 fog0 = FO4SharedData::AtmosphereData[12];
		const float4 fog1 = FO4SharedData::AtmosphereData[13];
		const float unitsToKm = FO4SharedData::AtmosphereData[0].w;
		const float length = sqrt(dot(a_offset, a_offset)) * unitsToKm;
		const float cameraHeight = FO4SharedData::AtmosphereData[0].z;
		const float deltaHeight = a_offset.z * unitsToKm;
		const float x = deltaHeight * fog0.w;
		const float slope = abs(x) > 1e-4 ? (1.0 - exp(-x)) / x : 1.0 - 0.5 * x;
		const float layer = exp(-(cameraHeight - fog0.z) * fog0.w);
		const float opticalDepth = fog0.x * length * (fog0.y + (1.0 - fog0.y) * min(layer * slope, 64.0));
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
		const float3 ambient = AtmosphereAmbient.Load(int3(0, 0, 0)).rgb;
		// Under cloud cover the sky is the authored one, and so is the fog's color: the weather's fog color already holds
		// its lighting, which the clear-sky model cannot.
		const float3 light = lerp(fog1.x * ((sun + moon) * PI + ambient), FO4SharedData::AtmosphereData[15].rgb, FO4SharedData::AtmosphereData[15].w);
		a_inscatter = (1.0 - a_transmittance) * light;
	}

	// The atmosphere's haze from the aerial perspective volume: rgb in-scatter, a transmittance. Slices end at
	// maxDistance * ((k + 1) / N)^2; the first slice fades in from the camera.
	float4 Aerial(float2 a_uv, float a_distanceKm)
	{
		uint width, height, depth;
		AtmosphereAerial.GetDimensions(width, height, depth);
		const float w = sqrt(saturate(a_distanceKm / FO4SharedData::AtmosphereData[14].x));
		const float slice = w * depth - 1.0;
		const float4 sample = AtmosphereAerial.SampleLevel(LinearSampler, float3(a_uv, (max(slice, 0.0) + 0.5) / depth), 0);
		const float fade = saturate(slice + 1.0);
		// Under cloud cover the clear-sky haze loses its blue.
		const float3 haze = lerp(sample.rgb, dot(sample.rgb, float3(0.2126, 0.7152, 0.0722)).xxx, FO4SharedData::AtmosphereData[15].w);
		return float4(haze * fade, lerp(1.0, sample.a, fade));
	}

	// Fogged color of a surface: the haze, then the height fog in front of it.
	float3 Apply(float3 a_color, float3 a_offset, float2 a_uv)
	{
		const float4 aerial = Aerial(a_uv, sqrt(dot(a_offset, a_offset)) * FO4SharedData::AtmosphereData[0].w);
		float transmittance;
		float3 inscatter;
		HeightFog(a_offset, transmittance, inscatter);
		return (a_color * aerial.a + aerial.rgb) * transmittance + inscatter;
	}

	// Deferred composite sites: a view-space position.
	float3 ApplyView(float3 a_color, float3 a_viewPosition)
	{
		return Apply(a_color, FrameBuffer::ViewToWorld(a_viewPosition), FrameBuffer::ViewToUV(a_viewPosition));
	}

	// Hardware-blended fog (lerp(destination, color, amount)): the same result with the mean transmittance.
	float4 Layer(float3 a_offset, float2 a_uv)
	{
		const float4 aerial = Aerial(a_uv, sqrt(dot(a_offset, a_offset)) * FO4SharedData::AtmosphereData[0].w);
		float transmittance;
		float3 inscatter;
		HeightFog(a_offset, transmittance, inscatter);
		const float total = aerial.a * transmittance;
		const float amount = 1.0 - total;
		return float4((aerial.rgb * transmittance + inscatter) / max(amount, 1e-4), amount);
	}

	float4 LayerView(float3 a_viewPosition)
	{
		return Layer(FrameBuffer::ViewToWorld(a_viewPosition), FrameBuffer::ViewToUV(a_viewPosition));
	}

	// The weather's fog in front of the sky, out to the fog distance (the sky-view LUT already holds the atmosphere).
	void SkyFog(float3 a_dir, out float a_transmittance, out float3 a_inscatter)
	{
		a_transmittance = 1.0;
		a_inscatter = 0.0;
		if (FO4SharedData::AtmosphereData[13].w > 0.0)
			HeightFog(a_dir * (FO4SharedData::AtmosphereData[13].w / FO4SharedData::AtmosphereData[0].w), a_transmittance, a_inscatter);
	}

	// Alpha-blended sky layers (dome, clouds): over the fogged dome, a fogged layer composites to the fogged result.
	float3 FogSky(float3 a_dir, float3 a_sky)
	{
		float transmittance;
		float3 inscatter;
		SkyFog(a_dir, transmittance, inscatter);
		return a_sky * transmittance + inscatter;
	}

	// Additive sky elements (sun, moon, glare, stars) only fade.
	float SkyFogTransmittance(float3 a_dir)
	{
		float transmittance;
		float3 inscatter;
		SkyFog(a_dir, transmittance, inscatter);
		return transmittance;
	}
}

#endif
