#ifndef FO4_ATMOSPHERE_MODEL_HLSLI
#define FO4_ATMOSPHERE_MODEL_HLSLI

// Atmosphere model shared by the LUT passes and the consumers. Hillaire 2020 ("A Scalable and Production Ready Sky
// and Atmosphere Rendering Technique"): Rayleigh, aerosol (Cornette-Shanks phase) and an ozone tent, a transmittance
// LUT in Bruneton's parameterization, a multiple-scattering LUT and a sky-view LUT per light. Distances are km, world
// z is up, positions are relative to the planet center. The parameters arrive as twenty float4 (see
// Atmosphere::BuildParams and FO4SharedDataCB::AtmosphereData):
//   0  x bottom radius, y top radius, z camera altitude above the ground, w world units to km
//   1  rgb Rayleigh scattering per km, w Rayleigh scale height
//   2  rgb aerosol scattering per km, w aerosol scale height
//   3  rgb aerosol absorption per km, w aerosol anisotropy g
//   4  rgb ozone absorption per km, w ozone layer center height
//   5  rgb ground albedo, w ozone layer half width
//   6  xyz unit direction to the sun, w cosine of the sun's angular radius
//   7  rgb sun illuminance (FO4 light units), w multiple-scattering strength
//   8  xyz unit direction to the moon, w produced marker (1234.5 on frames the feature produced)
//   9  rgb moon illuminance, w sky radiance scale (pi for FO4's light convention, times the user's brightness)
//   10 x authored sky blend, y cloud relighting, z sun glare scale, w star scale
//   11 rgb night airglow radiance, w the camera's world z (km, unclamped): the fog's height reference
//   12 height fog: x ground density sigma0 (per km), y share a that does not fall off, z base height h0 (km),
//      w inverse scale height 1/H (per km); density = sigma0 * (a + (1 - a) * exp(-(h - h0) / H))
//   13 x fog single-scattering albedo, y fog phase g, z fog maximum opacity, w fog distance over the sky (km)
//   14 x aerial perspective distance (km), y 1 once the aerial volume and ambient exist, z the volumetric range (km),
//      w 1 while the froxel volume is valid
//   15 rgb the weather's authored fog color (FO4 radiance), w the authored sky share (covered weathers)
//   16-17 the cloud shadow map (FO4/Atmosphere/Clouds.hlsli); 17 yz the sky-matched fog shares (FO4/Atmosphere/SkyFog.hlsli), w the fog density setting
//   18 rgb the game's ambient (DALC mean over the six axes, FO4 radiance), w its share of the fog's ambient
//   19 x the fog's near veil (optical depth, between y and y + 1 / z km from the camera), y its start (km),
//      z one over its width (per km), w the stock fog's share outdoors (covered weathers; FO4/Atmosphere/Fog.hlsli StockShare)
//   20 x the visibility of the game's 2D cloud layers (the volumetric clouds replace them), y 1 while the volumetric
//      cloud cube is bound (off-screen views composite it over the dome), zw reserved
//   21-23 reserved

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

	Params MakeParams(float4 a[24])
	{
		Params p;
		p.bottomRadius = a[0].x;
		p.topRadius = a[0].y;
		p.cameraAltitude = a[0].z;
		p.unitsToKm = a[0].w;
		p.rayleighScattering = a[1].rgb;
		p.rayleighScaleHeight = a[1].w;
		p.mieScattering = a[2].rgb;
		p.mieScaleHeight = a[2].w;
		p.mieAbsorption = a[3].rgb;
		p.mieG = a[3].w;
		p.ozoneAbsorption = a[4].rgb;
		p.ozoneCenter = a[4].w;
		p.groundAlbedo = a[5].rgb;
		p.ozoneHalfWidth = a[5].w;
		p.multiScattering = a[7].w;
		return p;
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
}

#endif
