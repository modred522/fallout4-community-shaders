#ifndef FO4_ATMOSPHERE_FOG_HLSLI
#define FO4_ATMOSPHERE_FOG_HLSLI

// Aerial perspective, height fog and volumetric light for the native fog consumers (DFComposite, Effect, DistantTree,
// Water, Sky). The atmosphere's haze comes from the 32^3 camera-frustum volume (CS_AerialPerspective). Within the
// volumetric range the froxel volume (CS_FroxelInject / CS_FroxelIntegrate) holds the weather's fog with the sun's
// shadows; beyond it the fog is the analytic integral of the same exponential height profile, lit by the sun and moon
// through the transmittance LUT and by the sky's ambient. Needs FO4SharedData (b7) and the substrate's FrameBuffer.

#include "FO4/Atmosphere/Deck.hlsli"
#include "FO4/Atmosphere/FogModel.hlsli"
#include "FO4/Atmosphere/Lut.hlsli"
#include "FO4/Atmosphere/SkyFog.hlsli"
#include "FO4/ForwardPosition.hlsli"
#include "FO4/LinearSampler.hlsli"
#if defined(PSHADER) && defined(FO4CS_SUBSTRATE)
#	include "FO4/WaterEffects/WaterSharedResources.hlsli"
#endif

Texture2D<float4> AtmosphereTransmittance : register(t92);
Texture2DArray<float4> AtmosphereSkyView : register(t93);
Texture3D<float4> AtmosphereAerial : register(t94);
Texture2D<float4> AtmosphereAmbient : register(t95);
Texture3D<float4> AtmosphereFroxel : register(t96);
TextureCube<float4> AtmosphereSkyFog : register(t97);
Texture3D<float4> AtmosphereFarFog : register(t104);
Texture2D<float4> AtmosphereSkyShadow : register(t105);

namespace Atmosphere
{
	// This frame's parameter rows by name (FO4/Atmosphere/Rows.hlsli).
	Frame CurrentFrame()
	{
		return MakeFrame(FO4SharedData::AtmosphereData);
	}

	Params Current()
	{
		return MakeParams(FO4SharedData::AtmosphereData);
	}

	bool Active()
	{
		return CurrentFrame().produced == kProducedMarker;
	}

	// The aerial perspective volume and the ambient have been produced.
	bool FogActive()
	{
		return Active() && CurrentFrame().aerialValid;
	}

	bool FroxelActive()
	{
		return FogActive() && CurrentFrame().froxelValid;
	}

	bool FarShaftsActive()
	{
		return FroxelActive() && CurrentFrame().farShaftsValid;
	}

	// The screen volumes follow the main camera; other views (the sky reflection cube, water reflections) read the
	// analytic fog only. A pixel belongs to the main view when its ray matches the main camera's ray through its UV.
	bool MainView(float3 a_dir, float2 a_uv)
	{
		const float4 viewPoint = mul(FrameBuffer::CameraProjInverse, float4(a_uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.5, 1.0));
		const float3 ray = normalize(FrameBuffer::ViewToWorld(viewPoint.xyz / viewPoint.w, false));
		return dot(ray, a_dir) > 0.999;
	}

	// The clear sky's radiance in FO4 units along a world direction, without the sun and moon discs.
	float3 ClearSkyRadiance(float3 a_dir)
	{
		const Params p = Current();
		const Frame f = CurrentFrame();
		const float3 sun = SkyView(AtmosphereSkyView, LinearSampler, p, a_dir, f.skySun, 0.0) * f.sunIlluminance;
		const float3 moon = SkyView(AtmosphereSkyView, LinearSampler, p, a_dir, f.moonDirection, 1.0) * f.moonIlluminance;
		const float3 airglow = AirglowRadiance(p, f, a_dir, Transmittance(AtmosphereTransmittance, LinearSampler, p, CameraRadius(p), a_dir.z));
		return (sun + moon) * f.skyRadianceScale + airglow;
	}

	float Luminance(float3 a_color)
	{
		return dot(a_color, float3(0.2126, 0.7152, 0.0722));
	}

	// The authored color's luminance in the physical hue.
	float3 Retint(float3 a_authored, float3 a_hue)
	{
		const float hue = Luminance(a_hue);
		// Unlit (the sun and moon both down) keeps the authored color: a hue of zero is no hue.
		return hue > 1e-8 ? a_hue * (Luminance(a_authored) / hue) : a_authored;
	}

	// Height fog between the camera and a camera-relative offset (world units): transmittance and in-scattered
	// radiance (FO4 units), the FogModel.hlsli profile integrated in closed form. a_overSky: the fog in front of the
	// sky itself (excludes the near surface veil). a_clampOpacity: applies FogMaxOpacity to the haze+veil share while
	// leaving the physical water-droplet fog layer (FogLayer) unclamped.
	void HeightFog(float3 a_offset, float3 a_authored, bool a_overSky, bool a_clampOpacity, out float a_transmittance, out float3 a_inscatter)
	{
		const Frame f = CurrentFrame();
		const float length = sqrt(dot(a_offset, a_offset)) * f.unitsToKm;
		const float3 view = length > 0.0 ? a_offset * (f.unitsToKm / length) : float3(0.0, 0.0, 1.0);
		// Over the sky the haze and the fog layer each reach as far as they do (SkyFogDistance, FogLayerSkyDistance).
		const float hazeLength = a_overSky ? min(length, SkyFogDistance(f, view)) : length;
		const float layerLength = a_overSky ? min(length, FogLayerSkyDistance(f, view)) : length;
		const float hazeDepth = FogPathDepth(f, hazeLength, view.z * hazeLength);
		const float layerDepth = FogLayerPathDepth(f, layerLength, view.z * layerLength);
		// The near veil covers surfaces only and stays off the sky (removing it before clamping avoids dividing a
		// clamped transmittance by exp(-veil), which previously erased sky fog whenever FogMist was large).
		const float veilDepth = a_overSky ? 0.0 : FogVeilDepth(f, length);
		const float hazeTransmittance = exp(-(hazeDepth + veilDepth));
		const float layerTransmittance = exp(-layerDepth);
		a_transmittance = (a_clampOpacity ? max(hazeTransmittance, 1.0 - f.fogMaxOpacity) : hazeTransmittance) * layerTransmittance;
		// The droplets' share along the path, lit as at the camera, under all of the layer.
		LayerPoint layer;
		layer.droplets = layerDepth / max(hazeDepth + layerDepth, 1e-6);
		layer.above = f.fogLayer.x * f.fogLayer.y;

		const Params p = Current();
		const float r = CameraRadius(p);
		const float3 ambient = SkyLight(f, AtmosphereAmbient, f.cameraZ, view, FogScattering(f, layer.droplets).y);
		// The sun and moon through the cloud deck at the camera's height (no shadow map reaches this far).
		const float3 physical = FogLight(f, view, SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, f.skySun.z),
			SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, f.moonDirection.z), DeckShadow(f, f.cameraZ, f.deckSun.x),
			DeckShadow(f, f.cameraZ, f.deckMoon.x), 1.0, ambient, layer, p.groundAlbedo);
		// Where the weather keeps its authored sky so does the fog: the weather's fog color
		// already holds its lighting.
		a_inscatter = (1.0 - a_transmittance) * lerp(physical, a_authored, f.authoredShare);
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

	// The atmosphere's haze: rgb in-scatter, a transmittance. Where the weather keeps its authored sky the clear-sky haze
	// loses its blue (under a cloud deck the volume holds the deck's light, CS_AerialPerspective).
	float4 Aerial(float2 a_uv, float a_distanceKm)
	{
		const Frame f = CurrentFrame();
		const float4 sample = SampleSliced(AtmosphereAerial, a_uv, a_distanceKm, f.aerialDistance);
		const float3 haze = lerp(sample.rgb, dot(sample.rgb, float3(0.2126, 0.7152, 0.0722)).xxx, f.authoredShare);
		return float4(haze, sample.a);
	}

	// The weather's fog in front of a camera-relative offset: the froxel volume within the volumetric range (with the
	// sun's shadows), the analytic height fog for the stretch beyond it. a_overSky: in front of the sky itself.
	void Fog(float3 a_offset, float2 a_uv, bool a_mainView, float3 a_authored, bool a_overSky, out float a_transmittance, out float3 a_inscatter)
	{
		[branch] if (a_mainView && FroxelActive())
		{
			const Frame f = CurrentFrame();
			const float distance = sqrt(dot(a_offset, a_offset)) * f.unitsToKm;
			const float3 view = distance > 0.0 ? a_offset * (f.unitsToKm / distance) : float3(0.0, 0.0, 1.0);
			const float range = f.volumetricRange;
			const float volumeDistance = min(distance, range);
			const float4 volume = SampleSliced(AtmosphereFroxel, a_uv, volumeDistance, range);
			// Over the sky, strip the near surface veil from the unclamped froxel volume before combining and clamping.
			float volTransmittance = volume.a;
			float3 volInscatter = volume.rgb;
			if (a_overSky) {
				const float veilTransmittance = exp(-FogVeilDepth(f, volumeDistance));
				volTransmittance = saturate(volume.a / max(veilTransmittance, 1e-4));
				volInscatter *= (1.0 - volTransmittance) / max(1.0 - volume.a, 1e-4);
			}
			float beyond = 1.0;
			float3 beyondLight = 0.0;
			const float kept = f.authoredShare;
			const bool farShafts = f.farShaftsValid && distance > range;
			const float analyticStart = farShafts ? f.aerialDistance : range;
			float shaftsTransmittance = 1.0;
			if (farShafts) {
				const float farDist = min(distance, f.aerialDistance);
				const float4 farVol = SampleSliced(AtmosphereFarFog, a_uv, farDist, f.aerialDistance);
				beyond = farVol.a;
				beyondLight = farVol.rgb * (1.0 - kept);
				if (!a_overSky) {
					const float veilTail = max(FogVeilDepth(f, farDist) - FogVeilDepth(f, range), 0.0);
					if (veilTail > 1e-5) {
						const float tailT = exp(-veilTail);
						beyondLight *= tailT;
						beyond *= tailT;
					}
				}
				shaftsTransmittance = beyond;
			}
			if (distance > analyticStart) {
				float total, start;
				float3 totalLight, startLight;
				HeightFog(a_offset, a_authored, a_overSky, false, total, totalLight);
				HeightFog(a_offset * (analyticStart / distance), a_authored, a_overSky, false, start, startLight);
				const float tail = saturate(total / max(start, 1e-4));
				const float3 tailLight = (1.0 - tail) * totalLight / max(1.0 - total, 1e-4);
				beyondLight += tailLight * beyond;
				beyond *= tail;
			}
			a_transmittance = beyond * volTransmittance;
			// The volume carries the physical share and the local lights; the authored share fills its extinction.
			a_inscatter = beyondLight * volTransmittance + volInscatter + kept * a_authored * (1.0 - volTransmittance * shaftsTransmittance);
			// FogMaxOpacity caps the haze+veil share; the physical water-droplet fog layer (FogLayer) attenuates past it.
			const float layerLength = a_overSky ? min(distance, FogLayerSkyDistance(f, view)) : distance;
			const float layerTransmittance = exp(-FogLayerPathDepth(f, layerLength, view.z * layerLength));
			const float floorTransmittance = (1.0 - f.fogMaxOpacity) * layerTransmittance;
			if (a_transmittance < floorTransmittance) {
				a_inscatter *= (1.0 - floorTransmittance) / max(1.0 - a_transmittance, 1e-4);
				a_transmittance = floorTransmittance;
			}
			return;
		}
		HeightFog(a_offset, a_authored, a_overSky, true, a_transmittance, a_inscatter);
	}

	// The weathers that keep their layers (keep_layers) follow the stock fog where a site computes it: its amount (a_stockAmount, negative when
	// the site has none) and its final color (a_stockColor: sun or moon glow and the stock's gray modulation, which keeps
	// lit surfaces readable) replace the fitted model's authored share; the model keeps the physical share and the local
	// lights. The fitted curve cannot follow every stock term (the near ramp, height blends, the gray modulation), and NAC's
	// night fog walled buildings off flat against its sky. Frame.stockFogShare is the share (the kept weathers'
	// authored share outdoors; 0 indoors and in every other weather).
	void StockShare(float3 a_authored, float3 a_stockColor, float a_stockAmount, inout float a_transmittance, inout float3 a_inscatter)
	{
		const Frame f = CurrentFrame();
		const float share = f.stockFogShare;
		[branch] if (share <= 0.0 || a_stockAmount < 0.0) return;
		const float authoredShare = f.authoredShare;
		const float3 rest = max(a_inscatter - authoredShare * a_authored * (1.0 - a_transmittance), 0.0);
		// The fog density setting scales the stock fog's optical depth as it scales the fitted model's.
		const float stockTransmittance = pow(max(1.0 - saturate(a_stockAmount), 1e-6), max(f.fogDensitySetting, 0.0));
		const float transmittance = lerp(a_transmittance, stockTransmittance, share);
		a_inscatter = rest + authoredShare * lerp(a_authored, a_stockColor, share) * (1.0 - transmittance);
		a_transmittance = transmittance;
	}

	// The weathers that keep their layers: the authored fog color becomes the sky along the view (the stock's gray modulation kept
	// on top), so far surfaces fade into the authored sky behind them. The stock fog color is one color for the whole
	// view; under NAC's night fog it stood brighter than the sky behind the buildings. a_hasColor: a_color is the surface.
	void SkyMatch(float3 a_offset, float a_distance, float3 a_color, bool a_hasColor, inout float3 a_authored, inout float3 a_stockColor)
	{
		const Frame f = CurrentFrame();
		const float share = f.skyMatchedFog;
		// Both colors reach the result only through the authored share (HeightFog, Fog's froxel path, StockShare), which
		// clear weathers leave at 0: no cube sample there (W0.4).
		[branch] if (share <= 0.0 || a_distance <= 0.0 || f.authoredShare <= 0.0) return;
		const float3 sky = SkyFogColor(AtmosphereSkyFog, LinearSampler, a_offset / a_distance, a_distance * f.unitsToKm);
		const bool gray = a_hasColor && any(abs(a_stockColor - a_authored) > 1e-4);
		const float g = saturate(dot(a_color, float3(1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0)));
		a_stockColor = lerp(a_stockColor, gray ? lerp(sky, g.xxx, g) : sky, share);
		a_authored = lerp(a_authored, sky, share);
	}

	// Stage W3.4: Physical underwater volume scattering & 3D-wave-synced waterline meniscus
	// (aligned to UE 5.7 PPM_EasyWaterscapeUnderwater & L_Example_Underwater_BETA):
	//   - Tracks live 3D FFT ocean wave elevation (WaterWaveDisplacement t67) at camera & pixel XY
	//   - Uses UE 5.7's exact aboveWaterGate * max(pixMeniscusMask, camFullyUnderMask) so distant geometry
	//     seen from fully underwater stays seamlessly enveloped in underwater scattering (no horizon cutoff)
	//   - Shares the SINGLE WaterUnderwater::EvaluateOpticalModel with BSWATER_SURFACE UNDERWATER (Water.hlsl)
	//     and Atmosphere's physical sun/moon/sky irradiance (pitch dark at night, zero air-fog stacking).
	bool TryApplyPhysicalUnderwater(float3 a_color, float3 a_offset, out float3 a_outUnderwater, out float a_underwaterMask)
	{
		a_outUnderwater = a_color;
		a_underwaterMask = 0.0;
		// Allow generous 3D wave headroom (up to 1.8 m swells) above flat mean sea level before early-outing.
		if ((FO4SharedData::WaterEffectsFlags & 1u) == 0u || SharedData::InInterior || FO4SharedData::WaterCameraSubmersionM <= -1.80)
			return false;

		// SharedData::GetWaterData(a_offset) only spans the loaded 5x5 cell grid (~+-146 m); distant LOD terrain
		// beyond the 5x5 grid returns -FLT_MAX and MUST inherit the camera cell's worldspace water plane so
		// underwater distant horizons stay seamlessly enveloped in underwater scattering (zero un-fogged LOD band).
		float4 wData = SharedData::GetWaterData(a_offset);
		if (wData.w <= -1.0e6) {
			wData = SharedData::GetWaterData(float3(0.0, 0.0, 0.0));
			if (wData.w <= -1.0e6)
				return false;
		}

		const float kUnitsToM = 0.0142857;
#if defined(PSHADER) && defined(FO4CS_SUBSTRATE)
		const float camFetch = WaterUnderwater::SampleOpenSeaFetch(LinearSampler, float2(0.0, 0.0), FrameBuffer::CameraPosAdjust.xy);
		float openFetch = WaterUnderwater::SampleOpenSeaFetch(LinearSampler, a_offset.xy, FrameBuffer::CameraPosAdjust.xy);
		const float camWaveM = WaterUnderwater::SampleLiveWaveHeightM(LinearSampler, float2(0.0, 0.0), FrameBuffer::CameraPosAdjust.xy, camFetch);
		const float pixWaveM = WaterUnderwater::SampleLiveWaveHeightM(LinearSampler, a_offset.xy, FrameBuffer::CameraPosAdjust.xy, openFetch);
#else
		const float2 absPos = a_offset.xy + FrameBuffer::CameraPosAdjust.xy;
		const int2 cellInt = int2(floor(absPos / 4096.0) - floor(FrameBuffer::CameraPosAdjust.xy / 4096.0)) + 2;
		const float camFetch = saturate(FO4SharedData::WaterOpenSeaFetch);
		float openFetch = camFetch;
		if (cellInt.x >= 0 && cellInt.x < 5 && cellInt.y >= 0 && cellInt.y < 5) {
			openFetch = ((FO4SharedData::WaterCellOceanMask & (1u << uint(cellInt.x + cellInt.y * 5))) != 0u) ? 1.0 : 0.0;
		}
		const float camWaveM = 0.0;
		const float pixWaveM = 0.0;
#endif
		// Live 3D camera & pixel submersion relative to the actual undulating ocean surface (WaterlineSurfaceBias = 4 cm).
		const float camSubM = FO4SharedData::WaterCameraSubmersionM + camWaveM - 0.04;
		if (camSubM <= -0.35)
			return false;
		const float pixSubM = (wData.w - a_offset.z) * kUnitsToM + pixWaveM - 0.04;

		// Exact PPM_EasyWaterscapeUnderwater:25-27 smooth waterline meniscus:
		//   - Half-submerged (camSubM in [-0.24, +0.16] m): pixMeniscusMask smoothly follows the 3D wave contour (~24 cm band)
		//     while preventing double-fogging when the camera is clearly above water (> 24 cm).
		//   - Fully underwater (camSubM > +0.16 m): camFullyUnderMask -> 1.0 keeps distant horizons seamlessly fogged.
		const float aboveWaterGate = smoothstep(-0.24, 0.02, camSubM);
		const float camFullyUnderMask = smoothstep(0.04, 0.18, camSubM);
		const float pixMeniscusMask = smoothstep(-0.12, 0.12, pixSubM);
		a_underwaterMask = aboveWaterGate * max(pixMeniscusMask, camFullyUnderMask);
		if (a_underwaterMask <= 1e-4)
			return false;
		openFetch = max(openFetch, camFetch * camFullyUnderMask);

		const float distM = sqrt(dot(a_offset, a_offset)) * kUnitsToM;
		const float3 viewDir = distM > 1e-4 ? (a_offset * (kUnitsToM / distM)) : float3(0.0, 0.0, -1.0);

		// Gather physical sun/moon/sky/lightning irradiance directly from the active Atmosphere frame (zero self-illumination).
		const Params p = Current();
		const Frame f = CurrentFrame();
		const float r = CameraRadius(p);
		const float3 sunDir = normalize(f.skySun + float3(0.0, 0.0, 1e-5));
		const float3 moonDir = normalize(f.moonDirection + float3(0.0, 0.0, 1e-5));
		const float sunDeck = DeckShadow(f, f.cameraZ, f.deckSun.x);
		const float moonDeck = DeckShadow(f, f.cameraZ, f.deckMoon.x);
		const float3 sunIrrad = (sunDir.z > -0.02) ? (f.sunIlluminance * SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, sunDir.z) * sunDeck) : 0.0;
		const float3 moonIrrad = (moonDir.z > 0.0) ? (f.moonIlluminance * SunTransmittance(AtmosphereTransmittance, LinearSampler, p, r, moonDir.z) * moonDeck) : 0.0;
		const float3 clearSkyIrrad = 12.5663706 * AtmosphereAmbient.Load(int3(10, 0, 0)).rgb / max(f.skyRadianceScale, 3.14159265);
		const float3 deckSkyIrrad = AtmosphereAmbient.Load(int3(5, 0, 0)).rgb;
		const float3 skyIrrad = lerp(clearSkyIrrad, deckSkyIrrad, DeckShareAt(f)) + f.airglow;
		float3 lightningIrrad = 0.0;
		const float4 lPos = FO4SharedData::WeatherLightningPos;
		const float4 lCol = FO4SharedData::WeatherLightningLight;
		[branch] if (lCol.w > 0.0 && lPos.w > 0.0)
		{
			const float3 toBoltKm = lPos.xyz - a_offset * f.unitsToKm;
			const float d2 = dot(toBoltKm, toBoltKm);
			const float airRadius = max(lPos.w, 1.5);
			lightningIrrad = lCol.rgb * (lCol.w / (d2 + airRadius * airRadius));
		}

		float3 uwInscatter;
		float3 extCoeff;
#if defined(PSHADER) && defined(FO4CS_SUBSTRATE)
		WaterUnderwater::EvaluateOpticalModel(
			viewDir, sunDir, sunIrrad, moonIrrad, skyIrrad, lightningIrrad,
			max(camSubM, 0.0), openFetch, wData.rgb, uwInscatter, extCoeff);
#else
		const float sunAlign = pow(saturate(dot(viewDir, sunDir) * 0.5 + 0.5), 4.5);
		const float depthDarken = exp(-max(camSubM, 0.0) * 0.052);
		const float3 oceanScatter = lerp(float3(0.016, 0.195, 0.255), float3(0.062, 0.425, 0.450), sunAlign);
		const float3 inlandTint = clamp(wData.rgb, 0.03, 0.55);
		const float3 inlandScatter = lerp(inlandTint * float3(0.35, 0.55, 0.48), inlandTint * float3(0.75, 1.05, 0.85), sunAlign);
		const float3 uwLight = (sunIrrad * (0.30 + 0.90 * sunAlign) + moonIrrad * 0.20 + skyIrrad * 0.48 + lightningIrrad * 0.45) * depthDarken;
		uwInscatter = uwLight * lerp(inlandScatter, oceanScatter, openFetch);
		extCoeff = lerp(float3(0.48, 0.28, 0.24), float3(0.26, 0.092, 0.065), openFetch);
#endif

		// Subtle optical meniscus sheen along the narrow ~6 cm half-submerged lens crossing band.
		const float halfSubWeight = aboveWaterGate * (1.0 - camFullyUnderMask);
		const float meniscusBand = exp(-pow(pixSubM / 0.055, 2.0)) * halfSubWeight;

		// Physical Beer-Lambert spectral extinction (red absorbs fastest, turquoise/blue penetrate deeper in clear ocean).
		const float3 trans = exp(-extCoeff * distM);
		a_outUnderwater = a_color * trans + uwInscatter * (1.0 - trans);
		a_outUnderwater = lerp(a_outUnderwater, uwInscatter * 1.15, meniscusBand * 0.28);
		return true;
	}

	// Fogged color of a surface: the haze, then the fog in front of it. a_authored is the stock fog color at the site
	// (sunlit, without the gray modulation); a_stockColor and a_stockAmount are the stock fog's final color and amount
	// there (StockShare).
	float3 Apply(float3 a_color, float3 a_offset, float2 a_uv, float3 a_authored, float3 a_stockColor, float a_stockAmount)
	{
		float3 uwColor;
		float uwMask;
		[branch] if (TryApplyPhysicalUnderwater(a_color, a_offset, uwColor, uwMask))
		{
			if (uwMask >= 0.999)
				return uwColor;
		}
		const float unitsToKm = CurrentFrame().unitsToKm;
		const float distance = sqrt(dot(a_offset, a_offset));
		const bool mainView = distance > 0.0 && MainView(a_offset / distance, a_uv);
		const float4 aerial = mainView ? Aerial(a_uv, distance * unitsToKm) : float4(0.0, 0.0, 0.0, 1.0);
		float3 authored = a_authored, stockColor = a_stockColor;
		SkyMatch(a_offset, distance, a_color, true, authored, stockColor);
		float transmittance;
		float3 inscatter;
		Fog(a_offset, a_uv, mainView, authored, false, transmittance, inscatter);
		StockShare(authored, stockColor, a_stockAmount, transmittance, inscatter);
		const float3 airResult = (a_color * aerial.a + aerial.rgb) * transmittance + inscatter;
		return lerp(airResult, uwColor, uwMask);
	}

	// Deferred composite sites: a view-space position.
	float3 ApplyView(float3 a_color, float3 a_viewPosition, float3 a_authored, float3 a_stockColor, float a_stockAmount)
	{
		return Apply(a_color, FrameBuffer::ViewToWorld(a_viewPosition), FrameBuffer::ViewToUV(a_viewPosition), a_authored, a_stockColor, a_stockAmount);
	}

	// Hardware-blended fog (lerp(destination, color, amount)): the same result with the mean transmittance.
	// a_allowUnderwater = false is used by above-water air-side Water.hlsl !UNDERWATER surfaces so dry-air wave
	// tops never receive underwater fog while submerged DFComposite geometry gets smooth 3D-wave meniscus blending.
	float4 Layer(float3 a_offset, float2 a_uv, float3 a_authored, float3 a_stockColor, float a_stockAmount, bool a_allowUnderwater = true)
	{
		float4 uwFog = 0.0;
		float uwMask = 0.0;
		[branch] if (a_allowUnderwater)
		{
			float3 uwLayer;
			if (TryApplyPhysicalUnderwater(0.0.xxx, a_offset, uwLayer, uwMask)) {
				float3 uwWhite;
				float unusedMask;
				TryApplyPhysicalUnderwater(1.0.xxx, a_offset, uwWhite, unusedMask);
				const float meanTrans = saturate(dot(uwWhite - uwLayer, float3(1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0)));
				const float uwAmount = saturate(1.0 - meanTrans);
				uwFog = float4(uwLayer / max(uwAmount, 1e-4), uwAmount);
				if (uwMask >= 0.999)
					return uwFog;
			}
		}
		const float unitsToKm = CurrentFrame().unitsToKm;
		const float distance = sqrt(dot(a_offset, a_offset));
		const bool mainView = distance > 0.0 && MainView(a_offset / distance, a_uv);
		const float4 aerial = mainView ? Aerial(a_uv, distance * unitsToKm) : float4(0.0, 0.0, 0.0, 1.0);
		float3 authored = a_authored, stockColor = a_stockColor;
		SkyMatch(a_offset, distance, 0.0, false, authored, stockColor);
		float transmittance;
		float3 inscatter;
		Fog(a_offset, a_uv, mainView, authored, false, transmittance, inscatter);
		StockShare(authored, stockColor, a_stockAmount, transmittance, inscatter);
		const float amount = 1.0 - aerial.a * transmittance;
		const float4 airFog = float4((aerial.rgb * transmittance + inscatter) / max(amount, 1e-4), amount);
		if (uwMask <= 0.0)
			return airFog;
		const float blendedAmount = lerp(airFog.a, uwFog.a, uwMask);
		const float3 blendedPremul = lerp(airFog.rgb * airFog.a, uwFog.rgb * uwFog.a, uwMask);
		return float4(blendedPremul / max(blendedAmount, 1e-4), blendedAmount);
	}

	float4 LayerView(float3 a_viewPosition, float3 a_authored, float3 a_stockColor, float a_stockAmount, bool a_allowUnderwater = true)
	{
		return Layer(FrameBuffer::ViewToWorld(a_viewPosition), FrameBuffer::ViewToUV(a_viewPosition), a_authored, a_stockColor, a_stockAmount, a_allowUnderwater);
	}

	// The weather's fog in front of the sky (the sky-view LUT already holds the atmosphere's own haze); in the main view
	// the froxel volume adds the light shafts against the sky. The stock fog only covers surfaces, and its density barely
	// falls with height (NAC's high density scale is 0.9), so the fog is taken as a ground layer: out to the fog distance
	// along the horizon, where distant terrain meets the sky, but only up to the layer's top (its height range above its
	// base, at least 200 m above the camera) higher up. The near veil fits how fast the stock fog covers nearby surfaces
	// and stays off the sky. Out to the fog distance in every direction, a clear NAC sky was 75-85 percent fog.
	//
	// SkyFogTo: the same fog in front of a point a_distanceKm along a_dir, out to the fog's reach over the sky at most: the
	// volumetric clouds take it so (CloudTraceCS.hlsl AirOver). a_mainView: the screen volumes apply.
	void SkyFogTo(float3 a_dir, float2 a_uv, bool a_mainView, float a_distanceKm, out float a_transmittance, out float3 a_inscatter)
	{
		a_transmittance = 1.0;
		a_inscatter = 0.0;
		const Frame f = CurrentFrame();
		// Weathers that keep their authored sky: it already is the fog's sky (the stock fog leaves the sky alone).
		const float share = f.authoredShare;
		[branch] if (f.fogSkyDistance <= 0.0 || share >= 1.0) return;
		const float distance = min(a_distanceKm, max(SkyFogDistance(f, a_dir), FogLayerSkyDistance(f, a_dir)));
		Fog(a_dir * (distance / f.unitsToKm), a_uv, a_mainView, f.authoredFog, true, a_transmittance, a_inscatter);
		a_inscatter *= (1.0 - share);
		a_transmittance = lerp(a_transmittance, 1.0, share);
	}

	void SkyFog(float3 a_dir, float2 a_uv, out float a_transmittance, out float3 a_inscatter)
	{
		SkyFogTo(a_dir, a_uv, MainView(a_dir, a_uv), 1e9, a_transmittance, a_inscatter);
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
