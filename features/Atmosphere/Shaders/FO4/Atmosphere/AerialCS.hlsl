// Aerial perspective volume (Hillaire 2020): 32 x 32 columns over the screen, 32 slices ending at
// maxDistance * ((k + 1) / 32)^2, each holding the atmosphere's in-scattered radiance (FO4 units, sun and moon, with
// the sky's brightness scale) and the mean transmittance from the camera. Built every frame after the camera is set
// (PreDeferredComposite); the substrate supplies the camera (FrameBuffer) and the parameters (FO4SharedData). Under a
// cloud deck (weather framework W3.2) the air below its base takes the deck's light (FO4/Atmosphere/Deck.hlsli).

#include "FO4/Atmosphere/Clouds.hlsli"
#include "FO4/Atmosphere/Deck.hlsli"
#include "FO4/FO4ShaderData.hlsli"

Texture2D<float4> TransmittanceLut : register(t0);
Texture2D<float4> MultiScatteringLut : register(t1);
Texture2D<float> CloudShadowMap : register(t2);
Texture2D<float4> AmbientTexture : register(t3);
SamplerState LutSampler : register(s0);
RWTexture3D<float4> OutAerial : register(u0);

[numthreads(8, 8, 1)] void CS_AerialPerspective(uint2 a_id : SV_DispatchThreadID) {
	uint width, height, depth;
	OutAerial.GetDimensions(width, height, depth);
	if (any(a_id >= uint2(width, height)))
		return;
	const Atmosphere::Params p = Atmosphere::MakeParams(FO4SharedData::AtmosphereData);
	const Atmosphere::Frame f = Atmosphere::MakeFrame(FO4SharedData::AtmosphereData);

	// The column's camera-relative world ray, through the same unprojection the consumers' screen UVs use.
	const float2 uv = (a_id + 0.5) / float2(width, height);
	const float4 viewPoint = mul(FrameBuffer::CameraProjInverse, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.5, 1.0));
	const float3 view = normalize(FrameBuffer::ViewToWorld(viewPoint.xyz / viewPoint.w, false));

	const float3 origin = float3(0.0, 0.0, Atmosphere::CameraRadius(p));
	const float3 sunDir = f.skySun;
	const float3 moonDir = f.moonDirection;
	const float3 sunE = f.sunIlluminance;
	const float3 moonE = f.moonIlluminance;
	const float scale = f.skyRadianceScale;
	const float maxDistance = f.aerialDistance;
	const float sunCos = dot(view, sunDir);
	const float moonCos = dot(view, moonDir);
	const float sunRayleigh = Atmosphere::RayleighPhase(sunCos), sunMie = Atmosphere::CornetteShanksPhase(p.mieG, sunCos);
	// Under a cloud deck: the mean radiance about the air below its base, in place of the clear sky's multiple scattering.
	const float deckShare = Atmosphere::DeckShareAt(f);
	const float3 deckMean = deckShare > 0.0 ? Atmosphere::LoadDeckUnder(AmbientTexture).mean : 0.0;
	const float moonRayleigh = Atmosphere::RayleighPhase(moonCos), moonMie = Atmosphere::CornetteShanksPhase(p.mieG, moonCos);

	float3 throughput = 1.0;
	float3 luminance = 0.0;
	float t = 0.0;
	for (uint k = 0; k < depth; ++k) {
		const float next = maxDistance * ((k + 1.0) / depth) * ((k + 1.0) / depth);
		const float dt = next - t;
		const float3 position = origin + view * (t + 0.5 * dt);
		t = next;
		const float radius = sqrt(dot(position, position));
		const float3 up = position / radius;
		const Atmosphere::Medium m = Atmosphere::SampleMedium(p, radius - p.bottomRadius);
		const float3 stepTransmittance = exp(-m.extinction * dt);
		const float3 extinction = max(m.extinction, 1e-6);
		const float sunMu = dot(up, sunDir);
		const float moonMu = dot(up, moonDir);
		// Cloud shadows on the haze: crepuscular rays through the gaps; past the map, the deck's mean.
		const float height = radius - p.bottomRadius;
		const float clouds = Atmosphere::CloudShadow(CloudShadowMap, LutSampler, f.cloudMap, f.cloudShadowStrength,
			view * ((t - 0.5 * dt) / f.unitsToKm), FrameBuffer::CameraPosAdjust.xy, sunDir, Atmosphere::DeckShadow(f, height, f.deckSun.x));
		const float3 sunLight = Atmosphere::SunTransmittance(TransmittanceLut, LutSampler, p, radius, sunMu) * sunE * clouds;
		const float3 moonLight = Atmosphere::SunTransmittance(TransmittanceLut, LutSampler, p, radius, moonMu) * moonE * Atmosphere::DeckShadow(f, height, f.deckMoon.x);
		float3 multiple = (Atmosphere::MultiScattering(MultiScatteringLut, LutSampler, p, radius, sunMu) * sunE +
							  Atmosphere::MultiScattering(MultiScatteringLut, LutSampler, p, radius, moonMu) * moonE) *
		                  p.multiScattering;
		if (height < f.deckBottom)
			multiple = lerp(multiple, deckMean, deckShare);
		const float3 scattered = m.rayleigh * (sunRayleigh * sunLight + moonRayleigh * moonLight) +
		                         m.mie * (sunMie * sunLight + moonMie * moonLight) + m.scattering * multiple;
		luminance += throughput * (scattered - scattered * stepTransmittance) / extinction;
		throughput *= stepTransmittance;
		OutAerial[uint3(a_id, k)] = float4(luminance * scale, dot(throughput, 1.0 / 3.0));
	}
}
