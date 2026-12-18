// Atmosphere LUT passes (Hillaire 2020): transmittance (on parameter change), multiple scattering (on parameter
// change) and the sky-view LUT per light (every frame; slice 0 the sun, slice 1 the moon). Radiance is stored per
// unit light illuminance, so the consumers scale it by the current sun and moon illuminance.

#include "FO4/Atmosphere/Deck.hlsli"

cbuffer AtmosphereLut : register(b0)
{
	float4 AtmosphereData[ATMOSPHERE_ROW_COUNT];
	// xy transmittance size, zw multiple-scattering size.
	uint4 LutSize;
	// xy sky-view size, z sky-view steps, w multiple-scattering directions per axis.
	uint4 SkyViewInfo;
};

Texture2D<float4> TransmittanceLut : register(t0);
Texture2D<float4> MultiScatteringLut : register(t1);
Texture2DArray<float4> SkyViewLut : register(t2);
// The middle and high cloud sheets in the ambient pass's directions as the sky draws them, premultiplied radiance and
// opacity (CloudTraceCS.hlsl CS_SheetSky, the frame before; weather framework W3.6 step 2); texel 64
// their opacity along the sun (x) and the moon (y) from the camera. Unbound while the sheets do not draw: zero, no sheets.
Texture2D<float4> SheetSky : register(t3);
SamplerState LutSampler : register(s0);

RWTexture2D<float4> OutTransmittance : register(u0);
RWTexture2D<float4> OutMultiScattering : register(u1);
RWTexture2DArray<float4> OutSkyView : register(u2);
RWTexture2D<float4> OutAmbient : register(u3);

static const uint kTransmittanceSteps = 40;
static const uint kMultiScatteringSteps = 20;

[numthreads(8, 8, 1)] void CS_Transmittance(uint2 a_id : SV_DispatchThreadID) {
	if (any(a_id >= LutSize.xy))
		return;
	const Atmosphere::Params p = Atmosphere::MakeParams(AtmosphereData);
	float r, mu;
	Atmosphere::TransmittanceRMu(p, (a_id + 0.5) / float2(LutSize.xy), r, mu);
	const float3 origin = float3(0.0, 0.0, r);
	const float3 dir = float3(sqrt(max(1.0 - mu * mu, 0.0)), 0.0, mu);
	const float length = max(Atmosphere::RaySphere(origin, dir, p.topRadius), 0.0);
	const float dt = length / kTransmittanceSteps;
	float3 depth = 0.0;
	for (uint i = 0; i < kTransmittanceSteps; ++i) {
		const float3 position = origin + dir * ((i + 0.5) * dt);
		depth += Atmosphere::SampleMedium(p, sqrt(dot(position, position)) - p.bottomRadius).extinction * dt;
	}
	OutTransmittance[a_id] = float4(exp(-depth), 1.0);
}

	// Hillaire 2020 section 5.5: second-order scattering with an isotropic phase over the sphere of directions, and the
	// transfer fraction f_ms; the infinite series of higher orders sums to L2 / (1 - f_ms). The ground bounce uses the
	// ground albedo.
	[numthreads(8, 8, 1)] void CS_MultiScattering(uint2 a_id : SV_DispatchThreadID)
{
	if (any(a_id >= LutSize.zw))
		return;
	const Atmosphere::Params p = Atmosphere::MakeParams(AtmosphereData);
	const float2 uv = (a_id + 0.5) / float2(LutSize.zw);
	const float lightMu = uv.x * 2.0 - 1.0;
	const float r = p.bottomRadius + uv.y * (p.topRadius - p.bottomRadius);
	const float3 origin = float3(0.0, 0.0, max(r, p.bottomRadius + 0.001));
	const float3 light = float3(sqrt(max(1.0 - lightMu * lightMu, 0.0)), 0.0, lightMu);
	const float isotropic = 1.0 / (4.0 * Atmosphere::PI);
	const uint axis = max(SkyViewInfo.w, 2u);

	float3 secondOrder = 0.0;
	float3 transfer = 0.0;
	for (uint j = 0; j < axis; ++j) {
		const float cosTheta = 1.0 - 2.0 * (j + 0.5) / axis;
		const float sinTheta = sqrt(max(1.0 - cosTheta * cosTheta, 0.0));
		for (uint i = 0; i < axis; ++i) {
			const float phi = 2.0 * Atmosphere::PI * (i + 0.5) / axis;
			const float3 dir = float3(sinTheta * cos(phi), sinTheta * sin(phi), cosTheta);
			const float tGround = Atmosphere::RaySphere(origin, dir, p.bottomRadius);
			const float tTop = Atmosphere::RaySphere(origin, dir, p.topRadius);
			const float tMax = tGround > 0.0 ? tGround : max(tTop, 0.0);
			const float dt = tMax / kMultiScatteringSteps;
			float3 throughput = 1.0;
			float3 luminance = 0.0;
			float3 fraction = 0.0;
			for (uint s = 0; s < kMultiScatteringSteps; ++s) {
				const float3 position = origin + dir * ((s + 0.5) * dt);
				const float height = sqrt(dot(position, position));
				const Atmosphere::Medium m = Atmosphere::SampleMedium(p, height - p.bottomRadius);
				const float3 stepTransmittance = exp(-m.extinction * dt);
				const float3 extinction = max(m.extinction, 1e-6);
				const float sunMu = dot(position / height, light);
				const float3 sun = Atmosphere::SunTransmittance(TransmittanceLut, LutSampler, p, height, sunMu);
				const float3 scattered = m.scattering * sun * isotropic;
				luminance += throughput * (scattered - scattered * stepTransmittance) / extinction;
				fraction += throughput * (m.scattering - m.scattering * stepTransmittance) / extinction;
				throughput *= stepTransmittance;
			}
			if (tGround > 0.0) {
				const float3 ground = origin + dir * tGround;
				const float3 normal = normalize(ground);
				const float3 sun = Atmosphere::SunTransmittance(TransmittanceLut, LutSampler, p, p.bottomRadius + 0.001, dot(normal, light));
				luminance += throughput * sun * saturate(dot(normal, light)) * p.groundAlbedo / Atmosphere::PI;
			}
			secondOrder += luminance;
			transfer += fraction;
		}
	}
	const float count = axis * axis;
	secondOrder /= count;
	transfer = transfer / count * isotropic * 4.0 * Atmosphere::PI;
	OutMultiScattering[a_id] = float4(secondOrder / max(1.0 - transfer, 1e-3), 1.0);
}

// The sky seen from the camera per light: single scattering with the Rayleigh and aerosol phase functions, the
// planet's shadow, and the multiple-scattering LUT. Steps follow t = (i / N)^1.5: denser near the camera for the
// haze, yet fine enough far out that twilight rays (about 1000 km toward the horizon) do not switch their high, lit
// stretch on in bands.
[numthreads(8, 8, 1)] void CS_SkyView(uint3 a_id : SV_DispatchThreadID) {
	if (any(a_id.xy >= SkyViewInfo.xy))
		return;
	const Atmosphere::Params p = Atmosphere::MakeParams(AtmosphereData);
	const Atmosphere::Frame f = Atmosphere::MakeFrame(AtmosphereData);
	const float3 lightWorld = a_id.z == 0 ? f.skySun : f.moonDirection;
	const float3 light = float3(sqrt(max(1.0 - lightWorld.z * lightWorld.z, 0.0)), 0.0, lightWorld.z);
	const float r = Atmosphere::CameraRadius(p);
	float zenith, azimuth;
	Atmosphere::SkyViewAngles(p, r, (a_id.xy + 0.5) / float2(SkyViewInfo.xy), zenith, azimuth);
	const float3 view = float3(sin(zenith) * cos(azimuth), sin(zenith) * sin(azimuth), cos(zenith));
	const float3 origin = float3(0.0, 0.0, r);
	const float tGround = Atmosphere::RaySphere(origin, view, p.bottomRadius);
	const float tTop = Atmosphere::RaySphere(origin, view, p.topRadius);
	const float tMax = tGround > 0.0 ? tGround : max(tTop, 0.0);

	const float cosViewLight = dot(view, light);
	const float rayleighPhase = Atmosphere::RayleighPhase(cosViewLight);
	const float miePhase = Atmosphere::CornetteShanksPhase(p.mieG, cosViewLight);
	const uint steps = max(SkyViewInfo.z, 4u);

	float3 throughput = 1.0;
	float3 luminance = 0.0;
	float t = 0.0;
	for (uint i = 0; i < steps; ++i) {
		const float next = tMax * pow((i + 1.0) / steps, 1.5);
		const float dt = next - t;
		const float3 position = origin + view * (t + 0.3 * dt);
		t = next;
		const float height = sqrt(dot(position, position));
		const Atmosphere::Medium m = Atmosphere::SampleMedium(p, height - p.bottomRadius);
		const float3 stepTransmittance = exp(-m.extinction * dt);
		const float3 extinction = max(m.extinction, 1e-6);
		const float lightMu = dot(position / height, light);
		const float3 sun = Atmosphere::SunTransmittance(TransmittanceLut, LutSampler, p, height, lightMu);
		const float3 multiple = Atmosphere::MultiScattering(MultiScatteringLut, LutSampler, p, height, lightMu) * p.multiScattering;
		const float3 scattered = (m.rayleigh * rayleighPhase + m.mie * miePhase) * sun + m.scattering * multiple;
		luminance += throughput * (scattered - scattered * stepTransmittance) / extinction;
		throughput *= stepTransmittance;
	}
	OutSkyView[a_id] = float4(luminance, 1.0);
}

// Ambient radiance for the fog (and later the froxel volume): the mean over the sphere of the sky above (FO4 units,
// with the brightness scale) and the ground below, lit by the sun, moon and that sky, in texel 0; its first moment (the
// mean of the radiance times the direction, per axis) in texels 1-3, the L1 harmonics the clouds take their sky light
// by direction from (E(n) / pi = M0 + 2 M1.n); in texel 4 the light on a level white surface above the clouds, which a
// cloud deck passes on (Fog.hlsli DeckLight); in texels 5-7 the light under the cloud deck (W3.2,
// FO4/Atmosphere/Deck.hlsli). The sky holds the middle and high sheets as it draws them, and the beams pass through them
// (SheetSky, W3.6); texel 8 is texel 0 without them, the light about the sheets themselves (CloudTraceCS.hlsl
// HighLayer), which do not take their own; texels 9-10 are the ground-free upper-hemisphere sky mean and Z moment
// (M0_sky, M1z_sky; M1xy_sky are texels 1-2) for consumers that integrate ground bounce separately. One group of 64
// stratified directions over the upper hemisphere (Atmosphere::AmbientDirection).
groupshared float3 AmbientSum[64];
groupshared float3 ClearSum[64];
groupshared float3 MomentX[64];
groupshared float3 MomentY[64];
groupshared float3 MomentZ[64];
groupshared float3 AirglowMomentZ[64];

[numthreads(64, 1, 1)] void CS_SkyAmbient(uint a_index : SV_GroupIndex) {
	const Atmosphere::Params p = Atmosphere::MakeParams(AtmosphereData);
	const float3 dir = Atmosphere::AmbientDirection(a_index);
	const float r = Atmosphere::CameraRadius(p);
	const Atmosphere::Frame f = Atmosphere::MakeFrame(AtmosphereData);
	const float3 sunDir = f.skySun;
	const float3 moonDir = f.moonDirection;
	const float3 sky = Atmosphere::SkyView(SkyViewLut, LutSampler, p, dir, sunDir, 0.0) * f.sunIlluminance +
	                   Atmosphere::SkyView(SkyViewLut, LutSampler, p, dir, moonDir, 1.0) * f.moonIlluminance;
	const float3 airglowDir = f.nightVanRhijn > 0.0 ?
	                              Atmosphere::AirglowRadiance(p, f, dir, Atmosphere::Transmittance(TransmittanceLut, LutSampler, p, r, dir.z)) :
	                              f.airglow;
	const float3 clear = sky * f.skyRadianceScale + airglowDir;
	const float4 sheet = SheetSky.Load(int3(a_index, 0, 0));
	const float3 radiance = clear * (1.0 - sheet.a) + sheet.rgb;
	AmbientSum[a_index] = radiance;
	ClearSum[a_index] = clear;
	MomentX[a_index] = radiance * dir.x;
	MomentY[a_index] = radiance * dir.y;
	MomentZ[a_index] = radiance * dir.z;
	AirglowMomentZ[a_index] = airglowDir * dir.z;
	GroupMemoryBarrierWithGroupSync();
	for (uint stride = 32; stride > 0; stride >>= 1) {
		if (a_index < stride) {
			AmbientSum[a_index] += AmbientSum[a_index + stride];
			ClearSum[a_index] += ClearSum[a_index + stride];
			MomentX[a_index] += MomentX[a_index + stride];
			MomentY[a_index] += MomentY[a_index + stride];
			MomentZ[a_index] += MomentZ[a_index + stride];
			AirglowMomentZ[a_index] += AirglowMomentZ[a_index + stride];
		}
		GroupMemoryBarrierWithGroupSync();
	}
	if (a_index == 0) {
		const float3 skyMean = AmbientSum[0] / 64.0;
		// FO4 radiance of the ground: albedo * (direct illuminance + the sky's irradiance over pi times pi).
		const float3 sunClear = f.sunIlluminance * Atmosphere::SunTransmittance(TransmittanceLut, LutSampler, p, r, sunDir.z) * saturate(sunDir.z);
		const float3 moonClear = f.moonIlluminance * Atmosphere::SunTransmittance(TransmittanceLut, LutSampler, p, r, moonDir.z) * saturate(moonDir.z);
		const float2 sheetsPass = 1.0 - SheetSky.Load(int3(64, 0, 0)).xy;
		const float3 sunTop = sunClear * sheetsPass.x;
		const float3 moonTop = moonClear * sheetsPass.y;
		const float3 direct = sunTop + moonTop;
		const float3 ground = p.groundAlbedo * (direct + skyMean);
		OutAmbient[uint2(0, 0)] = float4(0.5 * (skyMean + ground), 1.0);
		// The sphere's first moment: half the sky's over the upper hemisphere, half the even ground's (its mean direction
		// points half a unit down).
		OutAmbient[uint2(1, 0)] = float4(0.5 * MomentX[0] / 64.0, 1.0);
		OutAmbient[uint2(2, 0)] = float4(0.5 * MomentY[0] / 64.0, 1.0);
		OutAmbient[uint2(3, 0)] = float4(0.5 * (MomentZ[0] / 64.0 - 0.5 * ground), 1.0);
		// Above the clouds the sun and the sky keep their physical ratio: the clear sky's irradiance on a level surface
		// (2 pi times the hemisphere's mean of the radiance times cos), without the brightness scales the drawn sky carries
		// and the game's ambient sets (they lifted the sky over the weather's dimmed sun, and a rain sky went blue), plus the
		// airglow, which shines from above them.
		const float3 airglowZ = AirglowMomentZ[0] / 64.0;
		const float3 skyIrradiance = 2.0 * Atmosphere::PI * (MomentZ[0] / 64.0 - airglowZ) / max(f.skyRadianceScale, 1e-6) + 2.0 * airglowZ;
		OutAmbient[uint2(4, 0)] = float4(direct + skyIrradiance, 1.0);
		// Under the cloud deck, from that light over it.
		const float3 skyTop = Atmosphere::DeckSkyTop(p, f, p.groundAlbedo, sunTop, moonTop, skyIrradiance);
		const Atmosphere::DeckUnder under = Atmosphere::UnderDeck(f, p.groundAlbedo, sunTop, moonTop, skyTop);
		OutAmbient[uint2(5, 0)] = float4(under.down, 1.0);
		OutAmbient[uint2(6, 0)] = float4(under.mean, 1.0);
		OutAmbient[uint2(7, 0)] = float4(under.moment, 1.0);
		// The clouds' sky light: the clear sky's, its sky part over the deck's share as the deck takes it (DeckSkyTop's
		// over the clear sky's irradiance by the deck's share; 1 without a deck).
		const float3 skyGain = lerp(1.0, skyTop / max(skyIrradiance, 1e-8), saturate(f.deckShare));
		const float3 clearMean = ClearSum[0] / 64.0 * skyGain;
		OutAmbient[uint2(8, 0)] = float4(0.5 * (clearMean + p.groundAlbedo * (sunClear + moonClear + clearMean)), 1.0);
		// Ground-free upper-hemisphere sky ambient (M0 and M1.z; M1.xy are texels 1-2 because an even ground has zero
		// horizontal moment): volumetric clouds add ground bounce separately, so reading texels 9, 1, 2, 10 avoids
		// double-counting the ground.
		OutAmbient[uint2(9, 0)] = float4(0.5 * skyMean, 1.0);
		OutAmbient[uint2(10, 0)] = float4(0.5 * MomentZ[0] / 64.0, 1.0);
	}
}
