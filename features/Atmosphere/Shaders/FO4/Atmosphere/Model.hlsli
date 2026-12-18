#ifndef FO4_ATMOSPHERE_MODEL_HLSLI
#define FO4_ATMOSPHERE_MODEL_HLSLI

// Atmosphere model shared by the LUT passes and the consumers. Hillaire 2020 ("A Scalable and Production Ready Sky
// and Atmosphere Rendering Technique"): Rayleigh, aerosol (Cornette-Shanks phase) and an ozone tent, a transmittance
// LUT in Bruneton's parameterization, a multiple-scattering LUT and a sky-view LUT per light. Distances are km, world
// z is up, positions are relative to the planet center. The parameters arrive as the 24 rows of
// FO4SharedDataCB::AtmosphereData, laid out in FO4/Atmosphere/Rows.hlsli and unpacked by MakeParams (the medium) and
// MakeFrame (everything else); read them through those, never by row index.

#include "FO4/Atmosphere/Rows.hlsli"

namespace Atmosphere
{
	static const float PI = 3.14159265;
	static const float kProducedMarker = 1234.5;

	struct Params
	{
		float bottomRadius;
		float topRadius;
		float cameraAltitude;
		float unitsToKm;
		float3 rayleighScattering;
		float rayleighScaleHeight;
		float3 mieScattering;
		float mieScaleHeight;
		float3 mieAbsorption;
		float mieG;
		float3 ozoneAbsorption;
		float ozoneCenter;
		float3 groundAlbedo;
		float ozoneHalfWidth;
		float multiScattering;
	};

	Params MakeParams(float4 a[ATMOSPHERE_ROW_COUNT])
	{
		Params p;
		p.bottomRadius = a[ATMOSPHERE_ROW_PLANET].x;
		p.topRadius = a[ATMOSPHERE_ROW_PLANET].y;
		p.cameraAltitude = a[ATMOSPHERE_ROW_PLANET].z;
		p.unitsToKm = a[ATMOSPHERE_ROW_PLANET].w;
		p.rayleighScattering = a[ATMOSPHERE_ROW_RAYLEIGH].rgb;
		p.rayleighScaleHeight = a[ATMOSPHERE_ROW_RAYLEIGH].w;
		p.mieScattering = a[ATMOSPHERE_ROW_MIE_SCATTERING].rgb;
		p.mieScaleHeight = a[ATMOSPHERE_ROW_MIE_SCATTERING].w;
		p.mieAbsorption = a[ATMOSPHERE_ROW_MIE_ABSORPTION].rgb;
		p.mieG = a[ATMOSPHERE_ROW_MIE_ABSORPTION].w;
		p.ozoneAbsorption = a[ATMOSPHERE_ROW_OZONE].rgb;
		p.ozoneCenter = a[ATMOSPHERE_ROW_OZONE].w;
		p.groundAlbedo = a[ATMOSPHERE_ROW_GROUND].rgb;
		p.ozoneHalfWidth = a[ATMOSPHERE_ROW_GROUND].w;
		p.multiScattering = a[ATMOSPHERE_ROW_SUN_LIGHT].w;
		return p;
	}

	// The frame's lights, fog, volumes and shares (the rows MakeParams leaves, FO4/Atmosphere/Rows.hlsli).
	struct Frame
	{
		float unitsToKm;        // world units to km (also Params.unitsToKm)
		float3 skySun;          // the sky's sun direction, raised near the horizon at twilight
		float3 sunIlluminance;  // FO4 light units
		float3 moonDirection;
		float produced;  // kProducedMarker on frames the feature produced
		float3 moonIlluminance;
		float skyRadianceScale;  // pi, times the sky brightness setting and the match to the game's ambient
		float starScale;
		float3 nightSkyglow;  // upward nocturnal skyglow flux reflected by cloud decks (FO4 illuminance units; 0 off)
		float nightVanRhijn;  // 1 when spherical 90 km Van Rhijn airglow profile is active, 0 for flat airglow
		float3 airglow;       // night airglow radiance (zenith value when nightVanRhijn > 0)
		float cameraZ;        // the camera's world z (km, unclamped): the fog's height reference
		float4 heightFog;     // x sigma0 (per km), y share a that does not fall off, z base h0 (km), w 1/H (per km)
		float fogAlbedo;
		float fogPhase;
		float fogMaxOpacity;
		float fogSkyDistance;   // the fog's distance over the sky (km); 0 without fog
		float aerialDistance;   // km
		bool aerialValid;       // the aerial volume and the ambient exist
		float volumetricRange;  // km
		bool froxelValid;
		float3 authoredFog;   // the weather's authored fog color (FO4 radiance)
		float authoredShare;  // the authored share of the sky and the fog (ATMOSPHERE_ROW_AUTHORED w)
		float4 cloudMap;      // the cloud shadow map: xy origin, z extent (absolute world units), w 1 while valid
		float cloudShadowStrength;
		float skyMatchedFog;  // the kept weathers' sky-matched fog weight (FO4/Atmosphere/SkyFog.hlsli)
		bool farShaftsValid;  // the cloud-shadowed far fog and sky shaft volumes exist (outdoor volumetric clouds)
		float fogDensitySetting;
		float4 veil;            // the near veil: x optical depth, y start (km), z 1 / width (per km)
		float stockFogShare;    // the stock fog's share outdoors (the kept weathers)
		float layerVisibility;  // the game's 2D cloud layers (the volumetric clouds replace them)
		float3 sunDisc;         // the drawn sun disc's direction (without the twilight lift)
		float sunRadius;        // its angular radius (radians)
		float sunLuminance;     // the sun disc's mean luminance above the atmosphere (FO4 units)
		float moonLuminance;    // the full texture moon's mean luminance above the atmosphere (FO4 units)
		bool celestialBodies;   // the sky draws the sun and moon itself (outdoors; Sky.hlsli Sun, Moon)
		// The cloud deck (W3.2; FO4/Atmosphere/Deck.hlsli).
		float deckShare;             // the share of the sky it covers; 0 off
		float deckBottom;            // its base, km (world z)
		float deckTop;               // its top, km
		float deckOpticalDepth;      // vertical, droplets (CloudDeck.h)
		float deckSkyTransmittance;  // the share of the sky's diffuse light it passes (CloudDeck.h SkyTransmittance; 1 off)
		float2 deckSun;              // the sun's beam it passes, per unit above: x unscattered, y scattered through
		float2 deckMoon;             // the moon's
		float deckFadeStart;         // the distances (km) over which the volumetric clouds fade into the sky behind them
		float deckFadeEnd;
		float deckCloudOpacity;  // the volumetric clouds' opacity (0 where they do not draw)
		float cloudCoverage;     // low-layer cloud coverage [0, 1] (ATMOSPHERE_ROW_DECK_VIEW w)
		float deckMeanDensity;   // relative to the volumetric clouds' extinction
		float deckGroundSun;     // the share of the sun's beam that reaches the ground under the deck and its gaps
		float deckGroundMoon;    // the moon's
		float4 fogLayer;         // the fog layer: x extinction per km, y depth above the camera (km), z g, w reach (km)
	};

	Frame MakeFrame(float4 a[ATMOSPHERE_ROW_COUNT])
	{
		Frame f;
		f.unitsToKm = a[ATMOSPHERE_ROW_PLANET].w;
		f.skySun = a[ATMOSPHERE_ROW_SKY_SUN].xyz;
		f.sunIlluminance = a[ATMOSPHERE_ROW_SUN_LIGHT].rgb;
		f.moonDirection = a[ATMOSPHERE_ROW_MOON].xyz;
		f.produced = a[ATMOSPHERE_ROW_MOON].w;
		f.moonIlluminance = a[ATMOSPHERE_ROW_MOON_LIGHT].rgb;
		f.skyRadianceScale = a[ATMOSPHERE_ROW_MOON_LIGHT].w;
		f.starScale = a[ATMOSPHERE_ROW_SKY_LOOK].w;
		f.nightSkyglow = a[ATMOSPHERE_ROW_SKY_LOOK].rgb;
		f.nightVanRhijn = a[ATMOSPHERE_ROW_LIGHT_SCALES].w;
		f.airglow = a[ATMOSPHERE_ROW_AIRGLOW].rgb;
		f.cameraZ = a[ATMOSPHERE_ROW_AIRGLOW].w;
		f.heightFog = a[ATMOSPHERE_ROW_HEIGHT_FOG];
		f.fogAlbedo = a[ATMOSPHERE_ROW_FOG_LOOK].x;
		f.fogPhase = a[ATMOSPHERE_ROW_FOG_LOOK].y;
		f.fogMaxOpacity = a[ATMOSPHERE_ROW_FOG_LOOK].z;
		f.fogSkyDistance = a[ATMOSPHERE_ROW_FOG_LOOK].w;
		f.aerialDistance = a[ATMOSPHERE_ROW_VOLUMES].x;
		f.aerialValid = a[ATMOSPHERE_ROW_VOLUMES].y > 0.5;
		f.volumetricRange = a[ATMOSPHERE_ROW_VOLUMES].z;
		f.froxelValid = a[ATMOSPHERE_ROW_VOLUMES].w > 0.5;
		f.authoredFog = a[ATMOSPHERE_ROW_AUTHORED].rgb;
		f.authoredShare = a[ATMOSPHERE_ROW_AUTHORED].w;
		f.cloudMap = a[ATMOSPHERE_ROW_CLOUD_MAP];
		f.cloudShadowStrength = a[ATMOSPHERE_ROW_SHARES].x;
		f.skyMatchedFog = a[ATMOSPHERE_ROW_SHARES].y;
		f.farShaftsValid = a[ATMOSPHERE_ROW_SHARES].z > 0.5;
		f.fogDensitySetting = a[ATMOSPHERE_ROW_SHARES].w;
		f.veil = a[ATMOSPHERE_ROW_VEIL];
		f.stockFogShare = a[ATMOSPHERE_ROW_VEIL].w;
		f.layerVisibility = a[ATMOSPHERE_ROW_LAYERS].x;
		f.sunDisc = a[ATMOSPHERE_ROW_SUN_DISC].xyz;
		f.sunRadius = a[ATMOSPHERE_ROW_SUN_DISC].w;
		f.sunLuminance = a[ATMOSPHERE_ROW_CELESTIAL].x;
		f.deckSkyTransmittance = a[ATMOSPHERE_ROW_LIGHT_SCALES].y;
		f.moonLuminance = a[ATMOSPHERE_ROW_CELESTIAL].y;
		f.celestialBodies = a[ATMOSPHERE_ROW_CELESTIAL].z > 0.5;
		f.deckShare = a[ATMOSPHERE_ROW_DECK].x;
		f.deckBottom = a[ATMOSPHERE_ROW_DECK].y;
		f.deckTop = a[ATMOSPHERE_ROW_DECK].z;
		f.deckOpticalDepth = a[ATMOSPHERE_ROW_DECK].w;
		f.deckSun = a[ATMOSPHERE_ROW_DECK_LIGHT].xy;
		f.deckMoon = a[ATMOSPHERE_ROW_DECK_LIGHT].zw;
		f.deckFadeStart = a[ATMOSPHERE_ROW_DECK_VIEW].x;
		f.deckFadeEnd = a[ATMOSPHERE_ROW_DECK_VIEW].y;
		f.deckCloudOpacity = a[ATMOSPHERE_ROW_DECK_VIEW].z;
		f.cloudCoverage = a[ATMOSPHERE_ROW_DECK_VIEW].w;
		f.deckMeanDensity = a[ATMOSPHERE_ROW_LAYERS].y;
		f.deckGroundSun = a[ATMOSPHERE_ROW_LAYERS].z;
		f.deckGroundMoon = a[ATMOSPHERE_ROW_LAYERS].w;
		f.fogLayer = a[ATMOSPHERE_ROW_FOG_LAYER];
		return f;
	}

	struct Medium
	{
		float3 rayleigh;
		float3 mie;
		float3 scattering;
		float3 extinction;
	};

	Medium SampleMedium(Params p, float a_height)
	{
		const float h = max(a_height, 0.0);
		const float rayleighDensity = exp(-h / p.rayleighScaleHeight);
		const float mieDensity = exp(-h / p.mieScaleHeight);
		const float ozoneDensity = saturate(1.0 - abs(h - p.ozoneCenter) / p.ozoneHalfWidth);
		Medium m;
		m.rayleigh = p.rayleighScattering * rayleighDensity;
		m.mie = p.mieScattering * mieDensity;
		m.scattering = m.rayleigh + m.mie;
		m.extinction = m.scattering + p.mieAbsorption * mieDensity + p.ozoneAbsorption * ozoneDensity;
		return m;
	}

	float RayleighPhase(float a_cos)
	{
		return 3.0 / (16.0 * PI) * (1.0 + a_cos * a_cos);
	}

	// Cornette-Shanks: Henyey-Greenstein with a Rayleigh-like back lobe, closer to measured aerosol phase functions.
	float CornetteShanksPhase(float a_g, float a_cos)
	{
		const float g2 = a_g * a_g;
		const float k = 3.0 / (8.0 * PI) * (1.0 - g2) / (2.0 + g2);
		return k * (1.0 + a_cos * a_cos) / pow(max(1.0 + g2 - 2.0 * a_g * a_cos, 1e-4), 1.5);
	}

	// Nearest positive hit of a ray from inside or outside a sphere at the origin; -1 without one.
	float RaySphere(float3 a_origin, float3 a_dir, float a_radius)
	{
		const float b = dot(a_origin, a_dir);
		const float c = dot(a_origin, a_origin) - a_radius * a_radius;
		const float disc = b * b - c;
		if (disc < 0.0)
			return -1.0;
		const float s = sqrt(disc);
		const float near = -b - s;
		const float far = -b + s;
		return near >= 0.0 ? near : (far >= 0.0 ? far : -1.0);
	}

	// Bruneton's transmittance LUT parameterization (view height r, view zenith cosine mu).
	float2 TransmittanceUv(Params p, float a_r, float a_mu)
	{
		const float H = sqrt(max(p.topRadius * p.topRadius - p.bottomRadius * p.bottomRadius, 0.0));
		const float rho = sqrt(max(a_r * a_r - p.bottomRadius * p.bottomRadius, 0.0));
		const float disc = a_r * a_r * (a_mu * a_mu - 1.0) + p.topRadius * p.topRadius;
		const float d = max(0.0, -a_r * a_mu + sqrt(max(disc, 0.0)));
		const float dMin = p.topRadius - a_r;
		const float dMax = rho + H;
		return float2((d - dMin) / max(dMax - dMin, 1e-6), rho / max(H, 1e-6));
	}

	void TransmittanceRMu(Params p, float2 a_uv, out float a_r, out float a_mu)
	{
		const float H = sqrt(max(p.topRadius * p.topRadius - p.bottomRadius * p.bottomRadius, 0.0));
		const float rho = H * a_uv.y;
		a_r = sqrt(rho * rho + p.bottomRadius * p.bottomRadius);
		const float dMin = p.topRadius - a_r;
		const float dMax = rho + H;
		const float d = dMin + a_uv.x * (dMax - dMin);
		a_mu = d == 0.0 ? 1.0 : (H * H - rho * rho - d * d) / (2.0 * a_r * d);
		a_mu = clamp(a_mu, -1.0, 1.0);
	}

	// Multiple-scattering LUT: x the light zenith cosine, y the height in the atmosphere.
	float2 MultiScatteringUv(Params p, float a_r, float a_lightMu)
	{
		return float2(saturate(a_lightMu * 0.5 + 0.5), saturate((a_r - p.bottomRadius) / (p.topRadius - p.bottomRadius)));
	}

	// Sky-view LUT: u = sqrt(azimuth / pi) from the light (dense near the light for the aerosol peak; the sky is
	// symmetric about the light's vertical plane), v Hillaire's horizon-dense zenith mapping.
	float2 SkyViewUv(Params p, float a_r, float a_viewZenith, float a_azimuth)
	{
		const float horizonDistance = sqrt(max(a_r * a_r - p.bottomRadius * p.bottomRadius, 0.0));
		const float beta = acos(clamp(horizonDistance / a_r, -1.0, 1.0));
		const float zenithHorizon = PI - beta;
		float v;
		if (a_viewZenith < zenithHorizon) {
			const float c = saturate(a_viewZenith / zenithHorizon);
			v = 0.5 * (1.0 - sqrt(1.0 - c));
		} else {
			const float c = saturate((a_viewZenith - zenithHorizon) / max(beta, 1e-5));
			v = 0.5 + 0.5 * sqrt(c);
		}
		return float2(sqrt(saturate(a_azimuth / PI)), v);
	}

	void SkyViewAngles(Params p, float a_r, float2 a_uv, out float a_viewZenith, out float a_azimuth)
	{
		const float horizonDistance = sqrt(max(a_r * a_r - p.bottomRadius * p.bottomRadius, 0.0));
		const float beta = acos(clamp(horizonDistance / a_r, -1.0, 1.0));
		const float zenithHorizon = PI - beta;
		if (a_uv.y < 0.5) {
			const float c = 1.0 - 2.0 * a_uv.y;
			a_viewZenith = zenithHorizon * (1.0 - c * c);
		} else {
			const float c = 2.0 * a_uv.y - 1.0;
			a_viewZenith = zenithHorizon + beta * c * c;
		}
		a_azimuth = PI * a_uv.x * a_uv.x;
	}

	// Azimuth of a view direction from a light direction about world up, in [0, pi].
	float RelativeAzimuth(float3 a_view, float3 a_light)
	{
		const float2 v = a_view.xy;
		const float2 l = a_light.xy;
		const float lengths = sqrt(dot(v, v) * dot(l, l));
		if (lengths < 1e-6)
			return 0.0;
		return acos(clamp(dot(v, l) / lengths, -1.0, 1.0));
	}

	float CameraRadius(Params p)
	{
		return p.bottomRadius + max(p.cameraAltitude, 0.001);
	}

	// Upper-atmosphere night airglow & integrated starlight background (Roach & Gordon 1973; Jensen et al. 2001 s4.3):
	// thin emitting shell at h_a = 90 km gives Van Rhijn slant factor V(mu) = 1 / sqrt(1 - (R / (R + 90))^2 * (1 - mu^2)).
	// Attenuated by luminance transmittance so horizon haze softly rolls off the peak (~2x zenith at 15-25 deg) without
	// red-shifting the cool Rayleigh-scattered nocturnal background (Krisciunas & Schaefer 1991). Normalized by the clear-sky
	// upper-hemisphere solid-angle mean (1.461) so total clear-night sky energy stays conserved while zenith deepens (~0.63x)
	// and the low-elevation airglow band rises (~1.30x). Identity when nightVanRhijn == 0.
	float3 AirglowRadiance(Params p, Frame f, float3 a_dir, float3 a_transmittance)
	{
		if (f.nightVanRhijn <= 0.0)
			return f.airglow;
		const float mu = max(a_dir.z, 0.0);
		const float rShell = p.bottomRadius / (p.bottomRadius + 90.0);
		const float vanRhijn = min(rsqrt(max(1.0 - (rShell * rShell) * (1.0 - mu * mu), 0.02)), 2.5);
		const float extLuma = dot(a_transmittance, float3(0.2126, 0.7152, 0.0722));
		const float profile = vanRhijn * (0.45 + 0.55 * extLuma) / 1.461;
		return f.airglow * profile;
	}
}

#endif
