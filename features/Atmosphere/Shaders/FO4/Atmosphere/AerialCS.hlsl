// Aerial perspective volume (Hillaire 2020): 32 x 32 columns over the screen, 32 slices ending at
// maxDistance * ((k + 1) / 32)^2, each holding the atmosphere's in-scattered radiance (FO4 units, sun and moon, with
// the sky's brightness scale) and the mean transmittance from the camera. Built every frame after the camera is set
// (PreDeferredComposite); the substrate supplies the camera (FrameBuffer) and the parameters (FO4SharedData). Under a
// cloud deck (weather framework W3.2) the air below its base takes the deck's light (FO4/Atmosphere/Deck.hlsli).

#include "FO4/Atmosphere/Clouds.hlsli"
#include "FO4/Atmosphere/Deck.hlsli"
#include "FO4/Atmosphere/FogModel.hlsli"
#include "FO4/FO4ShaderData.hlsli"

cbuffer BeerShadow : register(b1)
{
	float4 BsmAnchor;
	float4 BsmRight;
	float4 BsmUp;
	float4 BsmLight;
};

Texture2D<float4> TransmittanceLut : register(t0);
Texture2D<float4> MultiScatteringLut : register(t1);
Texture2D<float> CloudShadowMap : register(t2);
Texture2D<float4> AmbientTexture : register(t3);
Texture2D<float4> BeerShadowMap : register(t4);
Texture2D<float> AerialHiZMax : register(t5);
SamplerState LutSampler : register(s0);
RWTexture3D<float4> OutAerial : register(u0);
RWTexture3D<float4> OutFarFog : register(u1);
RWTexture2D<float4> OutSkyShadow : register(u2);

[numthreads(8, 8, 1)] void CS_AerialPerspective(uint2 a_id : SV_DispatchThreadID) {
	uint width, height, depth;
	OutAerial.GetDimensions(width, height, depth);
	if (any(a_id >= uint2(width, height)))
		return;
	const Atmosphere::Params p = Atmosphere::MakeParams(FO4SharedData::AtmosphereData);
	const Atmosphere::Frame f = Atmosphere::MakeFrame(FO4SharedData::AtmosphereData);

	// The column's camera-relative world ray, through the same unprojection the consumers' screen UVs use.
	const float2 uv = (a_id + 0.5) / float2(width, height);
	const float4 viewPoint = mul(FrameBuffer::CameraProjUnjitteredInverse, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.5, 1.0));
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
	// Clear-sky nocturnal airglow + ground reflection isotropic background (physical radiance units, matching clearMultiple;
	// night_overhaul sign-off 2026-12-18) so moonless/crescent distant hills and skylines retain natural aerial perspective.
	const float3 airglowMultiple = 0.5 * (1.0 + p.groundAlbedo) * f.airglow / max(scale, 1e-6);
	const float moonRayleigh = Atmosphere::RayleighPhase(moonCos), moonMie = Atmosphere::CornetteShanksPhase(p.mieG, moonCos);
	const bool hasSun = (sunE.x + sunE.y + sunE.z) > 1e-6;
	const bool hasMoon = (moonE.x + moonE.y + moonE.z) > 1e-6;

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
		const float height = radius - p.bottomRadius;
		float3 sunLight = 0.0;
		float3 multiAccum = 0.0;
		if (hasSun) {
			const float sunMu = dot(up, sunDir);
			// Cloud shadows on the haze: crepuscular rays through the gaps; past the map, the deck's mean.
			const float clouds = Atmosphere::CloudShadow(CloudShadowMap, LutSampler, f.cloudMap, f.cloudShadowStrength,
				view * ((t - 0.5 * dt) / f.unitsToKm), FrameBuffer::CameraPosAdjust.xy, sunDir, Atmosphere::DeckShadow(f, height, f.deckSun.x));
			sunLight = Atmosphere::SunTransmittance(TransmittanceLut, LutSampler, p, radius, sunMu) * sunE * clouds;
			multiAccum += Atmosphere::MultiScattering(MultiScatteringLut, LutSampler, p, radius, sunMu) * sunE;
		}
		float3 moonLight = 0.0;
		if (hasMoon) {
			const float moonMu = dot(up, moonDir);
			moonLight = Atmosphere::SunTransmittance(TransmittanceLut, LutSampler, p, radius, moonMu) * moonE * Atmosphere::DeckShadow(f, height, f.deckMoon.x);
			multiAccum += Atmosphere::MultiScattering(MultiScatteringLut, LutSampler, p, radius, moonMu) * moonE;
		}
		float3 multiple = multiAccum * p.multiScattering + airglowMultiple;
		const float localDeckShare = Atmosphere::DeckShareAtHeight(f, height);
		if (localDeckShare > 0.0)
			multiple = lerp(multiple, deckMean, localDeckShare);
		const float3 scattered = m.rayleigh * (sunRayleigh * sunLight + moonRayleigh * moonLight) +
		                         m.mie * (sunMie * sunLight + moonMie * moonLight) + m.scattering * multiple;
		luminance += throughput * (scattered - scattered * stepTransmittance) / extinction;
		throughput *= stepTransmittance;
		OutAerial[uint3(a_id, k)] = float4(luminance * scale, dot(throughput, 1.0 / 3.0));
	}
}

	// High-resolution cloud-shadowed aerial perspective, far height fog (beyond Froxel volumetricRange) and sky
	// radiative-transfer correction (outdoor volumetric clouds): single 192x108x64 ray-march with 2 stratified substeps
	// per slice (128 samples) sharing one light-space Beer Shadow Map lookup per substep across both physical media
	// (Model.hlsli Rayleigh+Mie and FogModel.hlsli heightFog+fogLayer — zero dual model).
	[numthreads(8, 8, 1)] void CS_AerialPerspectiveShafts(uint2 a_id : SV_DispatchThreadID)
{
	uint width, height, depth;
	OutAerial.GetDimensions(width, height, depth);
	if (any(a_id >= uint2(width, height)))
		return;
	const Atmosphere::Params p = Atmosphere::MakeParams(FO4SharedData::AtmosphereData);
	const Atmosphere::Frame f = Atmosphere::MakeFrame(FO4SharedData::AtmosphereData);

	const float2 uv = (a_id + 0.5) / float2(width, height);
	const float4 viewPoint = mul(FrameBuffer::CameraProjUnjitteredInverse, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.5, 1.0));
	const float3 viewVS = normalize(viewPoint.xyz / viewPoint.w);
	const float3 view = normalize(FrameBuffer::ViewToWorld(viewVS, false));

	// Phase P5-A (C-4): Conservative 3x3 SharedHiZMax mip-3 (48x48 full-res footprint) occlusion check.
	// Columns with zero sky pixels skip clearLuminance/OutSkyShadow and stop marching past the farthest visible surface (+20% margin).
	bool columnHasSky = true;
	float maxSurfaceKm = f.aerialDistance;
	{
		uint mipW = 0u, mipH = 0u, numLevels = 0u;
		AerialHiZMax.GetDimensions(3u, mipW, mipH, numLevels);
		if (mipW > 0u && mipH > 0u) {
			const float2 renderDim = max(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy, float2(1.0, 1.0));
			const int2 activeDim = min(int2(mipW, mipH), max(int2(ceil(renderDim / 16.0)), int2(1, 1)));
			const int2 maxTap = activeDim - 1;
			const int2 centerTap = clamp(int2(uv * float2(activeDim)), int2(0, 0), maxTap);
			float maxDepth = 0.0;
			[unroll] for (int dy = -1; dy <= 1; ++dy)
			{
				[unroll] for (int dx = -1; dx <= 1; ++dx)
				{
					maxDepth = max(maxDepth, AerialHiZMax.Load(int3(clamp(centerTap + int2(dx, dy), int2(0, 0), maxTap), 3u)));
				}
			}
			if (maxDepth < 0.99999) {
				columnHasSky = false;
				const float4 maxViewH = mul(FrameBuffer::CameraProjInverse, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), maxDepth, 1.0));
				const float maxViewZ = abs(maxViewH.z / max(abs(maxViewH.w), 1e-6));
				const float maxRayUnits = maxViewZ / max(abs(viewVS.z), 0.25);
				maxSurfaceKm = min(f.aerialDistance, maxRayUnits * f.unitsToKm * 1.20 + 0.08);
			}
		}
	}

	const float3 origin = float3(0.0, 0.0, Atmosphere::CameraRadius(p));
	const float3 sunDir = f.skySun;
	const float3 moonDir = f.moonDirection;
	const float3 sunE = f.sunIlluminance;
	const float3 moonE = f.moonIlluminance;
	const bool hasSun = (sunE.x + sunE.y + sunE.z) > 1e-6;
	const bool hasMoon = (moonE.x + moonE.y + moonE.z) > 1e-6;
	const float scale = f.skyRadianceScale;
	const float maxDistance = f.aerialDistance;
	const float sunCos = dot(view, sunDir);
	const float moonCos = dot(view, moonDir);
	const float sunRayleigh = Atmosphere::RayleighPhase(sunCos), sunMie = Atmosphere::CornetteShanksPhase(p.mieG, sunCos);
	const float moonRayleigh = Atmosphere::RayleighPhase(moonCos), moonMie = Atmosphere::CornetteShanksPhase(p.mieG, moonCos);
	const float deckShare = Atmosphere::DeckShareAt(f);
	const float3 deckMean = deckShare > 0.0 ? Atmosphere::LoadDeckUnder(AmbientTexture).mean : 0.0;
	const float3 airglowMultiple = 0.5 * (1.0 + p.groundAlbedo) * f.airglow / max(scale, 1e-6);
	const float atmShadowStrength = Atmosphere::AtmosphereCloudShadowStrength(f.cloudShadowStrength, deckShare);
	// Humid Planetary Boundary Layer (PBL) aerosol below cloud base (OPAC Hess, Koepke & Schult 1998: humid maritime
	// and continental boundary-layer extinction 0.04-0.08/km at RH 80-90% vs Bruneton dry clear-sky 0.004/km; Stull
	// 1988 boundary-layer scale height H_pbl ~ 0.55 km capped smoothly at cloudBase). Strictly zero in dry clear skies
	// (coverage <= 0.25) so clear skies never fog; soft-capped at kPblBaseCap = 0.008/km (estimate) with growth
	// kPblGrowth = 13.0 (estimate, ~0.038-0.048/km sea-level in humid broken-cloud air) to preserve each weather's
	// Angstrom hue without over-thickening already misty weathers. Uses the weather's pure forward Mie phase p.mieG so
	// off-sun blue sky holes remain crisp while sunlit overhead shafts glow cleanly across dark cloud bellies and hills.
	const float cloudHumidity = smoothstep(0.25, 0.70, f.cloudCoverage);
	const float cloudBase = max(f.deckBottom, 0.5);
	const float3 pblScale = 1.0 / (1.0 + p.mieScattering / 0.008);
	const float3 pblBaseS = p.mieScattering * pblScale;
	const float3 pblBaseE = (p.mieScattering + p.mieAbsorption) * pblScale;
	const float fogStart = f.volumetricRange;
	const bool hasWeatherFog = f.heightFog.x > 0.0 || f.fogLayer.x > 0.0;
	// FO4 compresses world terrain distances relative to the 1:1 sky/cloud layer (AtmosphereWeather.cpp: heightFog
	// extinction is scaled by the world compression factor so horizon fog reaches fogSkyDistance while real clouds span
	// aerialDistance; cf. UE 5.6 SkyAtmosphere.usf AerialPerspectiveViewDistanceScale). Integrating heightFog along
	// s = fogStart + hazeScale * (d - fogStart) preserves exact optical depth tau = sigma * d (bit-identical in clear or
	// overcast skies) while letting far fog traverse the true 1:1 3D cloud shadow volume instead of saturating within 1 km.
	const float maxHazeScale = f.fogSkyDistance > 0.0 ? clamp(maxDistance / max(f.fogSkyDistance, 0.5), 1.0, 12.0) : 1.0;
	const float groundMaxT = view.z < -1e-4 ? max(f.cameraZ, 0.05) / (-view.z) : maxDistance;
	// True spherical intersection with the 1:1 cloud base (continuous across view.z == 0, no flat-earth overshoot).
	const float cloudBaseHeight = max(f.deckBottom - 0.05, max(f.cameraZ, 0.0) + 0.05);
	const float cloudHitT = Atmosphere::RaySphere(origin, view, p.bottomRadius + cloudBaseHeight);
	const float cloudMaxT = cloudHitT > 0.0 ? cloudHitT : maxDistance;
	// Scale each ray's compressed fog reach [fogStart, fogReach] monotonically onto [fogStart, physMaxT] instead
	// of hard-clamping stretched slices onto a single groundMaxT/cloudMaxT point (which collapsed remaining fog
	// optical depth onto one BSM sample and flashed bright white horizontal bars whenever that point crossed a gap).
	const float physMaxT = min(maxDistance, min(groundMaxT, cloudMaxT));
	const float fogReach = max(Atmosphere::SkyFogDistance(f, view), fogStart + 0.5);
	const float rayHazeScale = f.fogSkyDistance > 0.0 ? clamp((physMaxT - fogStart) / max(fogReach - fogStart, 0.5), 1.0, maxHazeScale) : 1.0;
	const float sReach = fogStart + rayHazeScale * (fogReach - fogStart);

	float3 throughput = 1.0;
	float3 luminance = 0.0;
	float3 clearThroughput = 1.0;
	float3 clearLuminance = 0.0;
	float3 fogLuminance = 0.0;
	float fogTransmittance = 1.0;
	float tSlice = 0.0;
	for (uint k = 0; k < depth; ++k) {
		const float nextSlice = maxDistance * ((k + 1.0) / depth) * ((k + 1.0) / depth);
		if (!columnHasSky && k >= 1u && tSlice > maxSurfaceKm) {
			OutAerial[uint3(a_id, k)] = float4(luminance * scale, dot(throughput, 1.0 / 3.0));
			OutFarFog[uint3(a_id, k)] = float4(fogLuminance, fogTransmittance);
			tSlice = nextSlice;
			continue;
		}
		const float halfDt = 0.5 * (nextSlice - tSlice);
		[unroll] for (uint sub = 0; sub < 2; ++sub)
		{
			const float t0 = tSlice + sub * halfDt;
			const float t1 = t0 + halfDt;
			const float tMid = 0.5 * (t0 + t1);
			const float3 position = origin + view * tMid;
			const float radius = sqrt(dot(position, position));
			const float3 up = position / radius;
			const float atmHeight = radius - p.bottomRadius;
			const Atmosphere::Medium mBase = Atmosphere::SampleMedium(p, atmHeight);
			const float hCap = smoothstep(1.10, 0.85, atmHeight / cloudBase);
			// Estimate: kPblGrowth = 13.0, kPblScaleHeight = 0.55 km (OPAC humid PBL aerosol under broken clouds).
			const float pblGrowth = 13.0 * cloudHumidity * exp(-max(atmHeight, 0.0) / 0.55) * hCap;
			const float3 subMieS = pblBaseS * pblGrowth;
			const float3 subMieE = pblBaseE * pblGrowth;
			const float3 totalExtinction = max(mBase.extinction + subMieE, 1e-6);
			const float3 totalScattering = mBase.scattering + subMieS;
			const float3 stepTransmittance = exp(-(mBase.extinction + subMieE) * halfDt);
			float3 sunTrans = 0.0;
			float3 moonTrans = 0.0;
			float3 sunUnshadowed = 0.0;
			float3 moonUnshadowed = 0.0;
			float3 moonLight = 0.0;
			float clouds = 1.0;
			float3 multiAccum = 0.0;
			if (hasSun) {
				const float sunMu = dot(up, sunDir);
				clouds = Atmosphere::BeerCloudShadow(BeerShadowMap, LutSampler, BsmAnchor, BsmRight, BsmUp, BsmLight,
					atmShadowStrength, view * tMid, Atmosphere::DeckShadow(f, atmHeight, f.deckSun.x));
				sunTrans = Atmosphere::SunTransmittance(TransmittanceLut, LutSampler, p, radius, sunMu);
				sunUnshadowed = sunTrans * sunE;
				multiAccum += Atmosphere::MultiScattering(MultiScatteringLut, LutSampler, p, radius, sunMu) * sunE;
			}
			if (hasMoon) {
				const float moonMu = dot(up, moonDir);
				moonTrans = Atmosphere::SunTransmittance(TransmittanceLut, LutSampler, p, radius, moonMu);
				moonUnshadowed = moonTrans * moonE;
				moonLight = moonUnshadowed * Atmosphere::DeckShadow(f, atmHeight, f.deckMoon.x);
				multiAccum += Atmosphere::MultiScattering(MultiScatteringLut, LutSampler, p, radius, moonMu) * moonE;
			}
			const float3 clearMultiple = multiAccum * p.multiScattering + airglowMultiple;
			float3 multiple = clearMultiple;
			const float localDeckShare = Atmosphere::DeckShareAtHeight(f, atmHeight);
			if (localDeckShare > 0.0)
				multiple = lerp(multiple, deckMean, localDeckShare);
			const float3 singleSun = hasSun ? (mBase.rayleigh * sunRayleigh + (mBase.mie + subMieS) * sunMie) * sunUnshadowed : 0.0;
			const float3 singleMoon = hasMoon ? (mBase.rayleigh * moonRayleigh + (mBase.mie + subMieS) * moonMie) * moonLight : 0.0;
			const float3 scattered = singleSun * clouds + singleMoon + totalScattering * multiple;
			luminance += throughput * (scattered - scattered * stepTransmittance) / totalExtinction;
			throughput *= stepTransmittance;
			// Unshadowed clear-sky baseline matching CS_SkyView over [0, aerialDistance] for exact Dome continuity (sky columns only).
			if (columnHasSky) {
				const float3 clearExtinction = max(mBase.extinction, 1e-6);
				const float3 clearStepTransmittance = exp(-mBase.extinction * halfDt);
				const float3 clearScattered = (hasSun ? (mBase.rayleigh * sunRayleigh + mBase.mie * sunMie) * sunUnshadowed : 0.0) +
				                              (hasMoon ? (mBase.rayleigh * moonRayleigh + mBase.mie * moonMie) * moonUnshadowed : 0.0) +
				                              mBase.scattering * clearMultiple;
				clearLuminance += clearThroughput * (clearScattered - clearScattered * clearStepTransmittance) / clearExtinction;
				clearThroughput *= clearStepTransmittance;
			}

			// Weather height fog + droplet fog layer past the near Froxel volume's reach (same FogModel.hlsli formula as FroxelCS).
			const float fogT0 = max(t0, fogStart);
			const float dtFog = t1 - fogT0;
			if (hasWeatherFog && dtFog > 0.0) {
				// 2 fine substeps inside the compressed fog reach (4 per slice) keep decompressed shaft edges smooth without jitter.
				const uint fogSubs = t0 < f.fogSkyDistance ? 2u : 1u;
				const float subDt = dtFog / fogSubs;
				for (uint fs = 0; fs < fogSubs; ++fs) {
					const float subT0 = fogT0 + fs * subDt;
					const float subT1 = subT0 + subDt;
					const float dMid = 0.5 * (subT0 + subT1);
					const float fogHeight = f.cameraZ + view.z * dMid;
					const float hazeDensity = f.heightFog.x * Atmosphere::FogProfile(f, Atmosphere::FogLayer(f, fogHeight));
					// Exact fraction of [subT0, subT1] lying under the droplet fog layer top (eliminates concentric slice rings
					// when unjittered substeps straddle fogLayer.y at steep upward viewing angles).
					const float layerTopH = f.cameraZ + f.fogLayer.y;
					const float h0 = f.cameraZ + view.z * subT0;
					const float h1 = f.cameraZ + view.z * subT1;
					const float dropletFrac = view.z > 1e-5  ? saturate((layerTopH - h0) / max(h1 - h0, 1e-6)) :
					                          view.z < -1e-5 ? saturate((layerTopH - h1) / max(h0 - h1, 1e-6)) :
					                                           (h0 < layerTopH ? 1.0 : 0.0);
					const float dropletDensity = f.fogLayer.x * dropletFrac;
					Atmosphere::LayerPoint layer;
					layer.droplets = dropletDensity / max(dropletDensity + hazeDensity, 1e-6);
					layer.above = f.fogLayer.x * max(layerTopH - min(fogHeight, layerTopH), 0.0);
					const float fogDensity = hazeDensity + dropletDensity;
					if (fogDensity > 0.0) {
						// Uncompressed water-droplet fog layer (layer.droplets -> 1) samples at 1:1 world distance dMid;
						// world-compressed heightFog haze maps onto the 1:1 cloud shadow field via hazeScale, clamped above ground
						// and below the 1:1 cloud base so upward rays never punch through overcast cloud tops into unshadowed sky.
						const float sHaze = dMid <= fogReach ? (fogStart + rayHazeScale * (dMid - fogStart)) : min(sReach + (dMid - fogReach), maxDistance);
						const float sCloud = lerp(sHaze, dMid, layer.droplets);
						float fogCloudTau = 0.0;
						const float fogClouds = Atmosphere::BeerCloudShadow(BeerShadowMap, LutSampler, BsmAnchor, BsmRight, BsmUp, BsmLight,
							atmShadowStrength, view * sCloud, Atmosphere::DeckShadow(f, fogHeight, f.deckSun.x), fogCloudTau);
						const float fogCloudDiffuse = Atmosphere::CloudDiffuseTransmission(fogCloudTau, f.cloudShadowStrength, deckShare);
						const float3 ambient = Atmosphere::SkyLight(f, AmbientTexture, fogHeight, view, Atmosphere::FogScattering(f, layer.droplets).y);
						const float3 physical = Atmosphere::FogLight(f, view, sunTrans, moonTrans, fogClouds,
							Atmosphere::DeckShadow(f, fogHeight, f.deckMoon.x), 1.0, ambient, layer, p.groundAlbedo, fogCloudDiffuse, Atmosphere::HazeSpectralTint(p));
						const float stepFog = exp(-fogDensity * subDt);
						fogLuminance += fogTransmittance * physical * (1.0 - stepFog);
						fogTransmittance *= stepFog;
					}
				}
			}
		}
		tSlice = nextSlice;
		OutAerial[uint3(a_id, k)] = float4(luminance * scale, dot(throughput, 1.0 / 3.0));
		OutFarFog[uint3(a_id, k)] = float4(fogLuminance, fogTransmittance);
	}
	// Exact radiative-transfer replacement for Sky.hlsli::Dome:
	//   L_clear(0..inf) * skyTransRatio + (L_act(0..maxD) - skyTransRatio * L_clear(0..maxD))
	//   == L_act(0..maxD) + T_act(0..maxD) * L_clear(maxD..inf),
	// bit-identical to (0, 0, 0, 1) on dry clear skies and seamless against AirOver at every cloud silhouette.
	if (columnHasSky) {
		const float skyTransRatio = saturate(dot(throughput, 1.0 / 3.0) / max(dot(clearThroughput, 1.0 / 3.0), 1e-4));
		OutSkyShadow[a_id] = float4((luminance - skyTransRatio * clearLuminance) * scale, skyTransRatio);
	} else {
		OutSkyShadow[a_id] = float4(0.0, 0.0, 0.0, 1.0);
	}
}
