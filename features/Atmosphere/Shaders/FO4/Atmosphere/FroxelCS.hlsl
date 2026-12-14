// Near-field volumetric lighting (froxels, after Wronski 2014 and Hillaire 2015): screen tiles by depth slices out to
// the volumetric range, slices ending at range * ((k + 1) / D)^2. The inject pass evaluates the weather's height fog
// (with wind-driven noise) lit by the sun and moon through the transmittance LUT and the sun cascades' variance shadow
// map (Volumetric Shadows), plus the sky's ambient, at a per-frame jittered point, and blends it with the previous
// frame's reprojected froxel. The integrate pass accumulates in-scattering and transmittance front to back with the
// energy-conserving step. Built at PreDeferredComposite with the substrate bound.

#include "FO4/Atmosphere/Clouds.hlsli"
#include "FO4/Atmosphere/Deck.hlsli"
#include "FO4/Atmosphere/FogModel.hlsli"
#include "FO4/Atmosphere/Lut.hlsli"
#include "FO4/Atmosphere/SkyFog.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/ShadowSamplingConsumer.hlsli"
// Local lights from Light Limit Fix's clusters, with its local shadows.
#include "FO4/LightLimitFixForward.hlsli"

cbuffer Froxel : register(b0)
{
	// xyz froxel counts, w frame index.
	uint4 Dims;
	// x range (km), y depth jitter (slices), zw screen jitter (froxels).
	float4 Placement;
	// x history weight (0 without history), y noise amount, z noise frequency (per km), w 1 = checkerboard injection.
	float4 Temporal;
	// xyz noise offset (wind, km), w 1 = sun cascades available.
	float4 Wind;
	// x 1 = clustered local lights, y their scattering scale, z their anisotropy, w the froxel tile in pixels.
	float4 LocalLights;
};

cbuffer BeerShadow : register(b1)
{
	float4 BsmAnchor;
	float4 BsmRight;
	float4 BsmUp;
	float4 BsmLight;
};

Texture2D<float4> TransmittanceLut : register(t0);
Texture2D<float4> AmbientTexture : register(t1);
Texture3D<float4> History : register(t2);
// The integrate pass reads this frame's scattering through an SRV (no typed RGBA16F UAV loads in cs_5_0).
Texture3D<float4> Scattering : register(t3);
Texture2D<float> CloudShadowMap : register(t4);
TextureCube<float4> SkyFogCube : register(t5);
Texture2D<float4> BeerShadowMap : register(t6);
SamplerState LutSampler : register(s0);
RWTexture3D<float4> OutScattering : register(u0);
RWTexture3D<float4> OutIntegrated : register(u1);

float SliceDistance(float a_slice)
{
	const float s = saturate(a_slice / Dims.z);
	return Placement.x * s * s;
}

float3 ViewRay(float2 a_uv)
{
	const float4 viewPoint = mul(FrameBuffer::CameraProjInverse, float4(a_uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.5, 1.0));
	return normalize(FrameBuffer::ViewToWorld(viewPoint.xyz / viewPoint.w, false));
}

float Hash(float3 a_p)
{
	a_p = frac(a_p * 0.3183099 + 0.1);
	a_p *= 17.0;
	return frac(a_p.x * a_p.y * a_p.z * (a_p.x + a_p.y + a_p.z));
}

float ValueNoise(float3 a_x)
{
	const float3 i = floor(a_x);
	float3 f = frac(a_x);
	f = f * f * (3.0 - 2.0 * f);
	return lerp(lerp(lerp(Hash(i), Hash(i + float3(1, 0, 0)), f.x), lerp(Hash(i + float3(0, 1, 0)), Hash(i + float3(1, 1, 0)), f.x), f.y),
		lerp(lerp(Hash(i + float3(0, 0, 1)), Hash(i + float3(1, 0, 1)), f.x), lerp(Hash(i + float3(0, 1, 1)), Hash(i + float3(1, 1, 1)), f.x), f.y), f.z);
}

[numthreads(8, 8, 1)] void CS_FroxelInject(uint3 a_id : SV_DispatchThreadID) {
	if (any(a_id >= Dims.xyz))
		return;
	const Atmosphere::Frame f = Atmosphere::MakeFrame(FO4SharedData::AtmosphereData);
	const float unitsToKm = f.unitsToKm;

	// The froxel's center (unjittered) for the history, and the jittered sample for the new estimate.
	const float2 centerUV = (a_id.xy + 0.5) / float2(Dims.xy);
	const float centerDistance = SliceDistance(a_id.z + 0.5);
	const float3 centerOffsetKm = ViewRay(centerUV) * centerDistance;

	float4 history = 0.0;
	bool historyValid = false;
	if (Temporal.x > 0.0) {
		// FrameBuffer positions are camera-relative world units; the previous camera sat at the previous adjust.
		const float3 previousOffset = centerOffsetKm / unitsToKm + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz;
		const float4 clip = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(previousOffset, 1.0));
		if (clip.w > 0.0) {
			const float2 previousUV = clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
			const float w = sqrt(sqrt(dot(previousOffset, previousOffset)) * unitsToKm / Placement.x);
			const float3 coord = float3(previousUV, w);
			if (all(coord >= 0.0) && all(coord <= 1.0)) {
				history = History.SampleLevel(LutSampler, coord, 0);
				historyValid = true;
			}
		}
	}
	if (Temporal.w > 0.5 && historyValid && ((a_id.x + a_id.y + a_id.z + Dims.w) & 1u)) {
		OutScattering[a_id] = history;
		return;
	}

	const float2 uv = (a_id.xy + 0.5 + Placement.zw) / float2(Dims.xy);
	const float distance = SliceDistance(a_id.z + Placement.y);
	const float3 view = ViewRay(uv);
	const float3 offsetKm = view * distance;
	// The fog's height reference is the camera's world z (Frame.cameraZ); the LUTs' camera altitude is clamped above
	// the ground.
	const float heightKm = f.cameraZ + offsetKm.z;

	// The weather's height fog, broken up by drifting noise. The near veil is spread exactly over this slice's depth.
	const float4 veil = f.veil;
	const float sliceStart = SliceDistance(a_id.z), sliceEnd = SliceDistance(a_id.z + 1.0);
	const float veilDensity = veil.x * (saturate((sliceEnd - veil.y) * veil.z) - saturate((sliceStart - veil.y) * veil.z)) / max(sliceEnd - sliceStart, 1e-6);
	const float hazeDensity = (f.heightFog.x + veilDensity) * Atmosphere::FogProfile(f, Atmosphere::FogLayer(f, heightKm));
	// The fog layer's droplets (W3.3 step 4), and how much of them lies above the froxel.
	float dropletDensity;
	const Atmosphere::LayerPoint layer = Atmosphere::FogLayerAt(f, hazeDensity, heightKm, dropletDensity);
	float density = hazeDensity + dropletDensity;
	[branch] if (Temporal.y > 0.0)
	{
		const float3 world = offsetKm + FrameBuffer::CameraPosAdjust.xyz * unitsToKm;
		const float3 p = world * Temporal.z + Wind.xyz;
		const float noise = 0.6 * ValueNoise(p) + 0.3 * ValueNoise(p * 2.03 + 17.1) + 0.1 * ValueNoise(p * 4.1 + 31.7);
		density *= max(lerp(1.0, noise * 2.0, Temporal.y), 0.0);
	}

	float3 light = 0.0;
	[branch] if (density > 0.0)
	{
		const Atmosphere::Params p = Atmosphere::MakeParams(FO4SharedData::AtmosphereData);
		const float r = Atmosphere::CameraRadius(p) + offsetKm.z;
		const float3 sunDir = f.skySun;
		const float3 moonDir = f.moonDirection;
		float shadow = 1.0;
		[branch] if (Wind.w > 0.5)
		{
			float detailed;
			shadow = ShadowSampling::GetLightingShadow(offsetKm / unitsToKm, detailed);
		}
		// The sun through the clouds' shadow map (light-space Beer Shadow Map under volumetric clouds, else the 2D
		// cloud-layer fallback map), past it through the cloud deck's mean; the moon through the deck.
		const float deckShare = Atmosphere::DeckShareAt(f);
		const float deckSun = Atmosphere::DeckShadow(f, heightKm, f.deckSun.x);
		const float atmShadowStrength = Atmosphere::AtmosphereCloudShadowStrength(f.cloudShadowStrength, deckShare);
		float cloudTau = 0.0;
		const float clouds = BsmUp.w > 0.5 ? Atmosphere::BeerCloudShadow(BeerShadowMap, LutSampler, BsmAnchor, BsmRight, BsmUp, BsmLight,
												 atmShadowStrength, offsetKm, deckSun, cloudTau) :
		                                     Atmosphere::CloudShadow(CloudShadowMap, LutSampler, f.cloudMap, f.cloudShadowStrength, offsetKm / unitsToKm,
												 FrameBuffer::CameraPosAdjust.xy, sunDir, deckSun);
		const float cloudDiffuse = BsmUp.w > 0.5 ? Atmosphere::CloudDiffuseTransmission(cloudTau, f.cloudShadowStrength, deckShare) : 0.0;
		const float3 ambient = Atmosphere::SkyLight(f, AmbientTexture, heightKm, view, Atmosphere::FogScattering(f, layer.droplets).y);
		const float3 physical = Atmosphere::FogLight(f, view, Atmosphere::SunTransmittance(TransmittanceLut, LutSampler, p, r, sunDir.z),
			Atmosphere::SunTransmittance(TransmittanceLut, LutSampler, p, r, moonDir.z), clouds, Atmosphere::DeckShadow(f, heightKm, f.deckMoon.x), shadow, ambient, layer,
			p.groundAlbedo, cloudDiffuse);
		// The kept weathers' authored share is the consumers' (with the stock fog color at each site); the volume keeps
		// the physical share and the local lights.
		light = physical * (1.0 - f.authoredShare);

		// Lamps and fires: the froxel's cluster, each light's color at the point (attenuation, cone, local shadow).
		[branch] if (LocalLights.x > 0.5)
		{
			const float3 world = offsetKm / unitsToKm;
			const float3 viewPosition = FrameBuffer::WorldToView(world);
			uint lightOffset, lightCount;
			float3 local = 0.0;
			if (FO4LightLimitFix::GetClusterLights(viewPosition, lightOffset, lightCount)) {
				[loop] for (uint i = 0; i < min(lightCount, 32u); ++i)
				{
					const uint index = LightLimitFix::lightList[lightOffset + i];
					const LightLimitFix::Light lamp = LightLimitFix::lights[index];
					// Shadow casters without a local shadow still light the fog (unshadowed).
					if (LightLimitFix::IsLightIgnored(lamp))
						continue;
					const float3 toLight = normalize(lamp.positionWS.xyz - world);
					const float3 color = FO4LightLimitFix::GetEffectLightColor(index, lamp, viewPosition, world, uv * Dims.xy * LocalLights.w);
					// The lamps scatter as the sun does, by the fog's medium (the haze's aerosol, the fog layer's droplets; review
					// item 26: one phase function for every light, as UE's volumetric fog).
					const float cosine = dot(view, toLight);
					local += max(color, 0.0) * Atmosphere::FogPhase(f, layer.droplets, cosine);
				}
			}
			light += local * Atmosphere::PI * LocalLights.y;
		}
	}
	const float4 current = float4(light * density, density);
	OutScattering[a_id] = historyValid ? lerp(current, history, Temporal.x) : current;
}

	// Front to back along each column: in-scattered radiance (FO4 units) and transmittance up to each slice's end.
	// Analytic lightning single-scattering is added here (non-temporal!) using the already-smoothed slice extinction
	// Scattering.a so flashes hit full brightness on frame 1 and leave zero post-flash temporal ghosting (W6.1).
	[numthreads(8, 8, 1)] void CS_FroxelIntegrate(uint2 a_id : SV_DispatchThreadID)
{
	if (any(a_id >= Dims.xy))
		return;
	const float4 lightningPos = FO4SharedData::WeatherLightningPos;
	const float4 lightningLight = FO4SharedData::WeatherLightningLight;
	const bool hasLightning = lightningLight.w > 0.0 && lightningPos.w > 0.0;
	const float boltRadius2 = lightningPos.w * lightningPos.w;
	Atmosphere::Frame f = (Atmosphere::Frame)0;
	float3 view = float3(0.0, 1.0, 0.0);
	[branch] if (hasLightning)
	{
		f = Atmosphere::MakeFrame(FO4SharedData::AtmosphereData);
		view = ViewRay((a_id + 0.5) / float2(Dims.xy));
	}
	float3 luminance = 0.0;
	float transmittance = 1.0;
	float previous = 0.0;
	for (uint k = 0; k < Dims.z; ++k) {
		const float next = SliceDistance(k + 1.0);
		const float dt = next - previous;
		const float dMid = 0.5 * (previous + next);
		previous = next;
		const float4 scattering = Scattering.Load(int4(a_id, k, 0));
		float3 scatRgb = scattering.rgb;
		[branch] if (hasLightning && scattering.a > 1e-5)
		{
			const float3 pRel = view * dMid;
			const float3 toBolt = lightningPos.xyz - pRel;
			const float dist2 = dot(toBolt, toBolt);
			const float boltCos = dot(view, toBolt * rsqrt(max(dist2, 1e-6)));
			const float boltAlt = max(f.cameraZ, 0.0) + lightningPos.z;
			// Photons from an in-cloud discharge exit the cloud base diffusely (multiple-scattered through tau >> 1)
			// across a broad canopy rather than as a collimated forward spotlight cone (avoids a circular fog orb).
			const float inCloud = smoothstep(f.deckBottom - 0.1, f.deckBottom + 0.2, boltAlt);
			const float deckAtt = lerp(1.0, lerp(1.0, f.deckSkyTransmittance, Atmosphere::DeckShareAt(f)), inCloud);
			const float airRadius = lerp(lightningPos.w, max(lightningPos.w, 2.5), inCloud);
			const float att = deckAtt / (dist2 + airRadius * airRadius);
			const float droplets = (pRel.z < f.fogLayer.y && f.fogLayer.x > 0.0) ? saturate(f.fogLayer.x / scattering.a) : 0.0;
			const float phase = lerp(Atmosphere::FogPhase(f, droplets, boltCos), 0.25 / Atmosphere::PI, inCloud);
			scatRgb += lightningLight.rgb * att * phase * Atmosphere::PI * scattering.a;
		}
		const float extinction = max(scattering.a, 1e-6);
		const float step = exp(-extinction * dt);
		luminance += transmittance * (scatRgb - scatRgb * step) / extinction;
		transmittance *= step;
		OutIntegrated[uint3(a_id, k)] = float4(luminance, transmittance);
	}
}
