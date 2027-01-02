// Sky & Atmosphere: the LUTs, the parameter rows the shaders read, the bright celestial sources.

#include "Atmosphere.h"
#include "AtmosphereInternal.h"

#include "Celestial.h"
#include "CloudDeck.h"
#include "Render/Annotation.h"
#include "Render/Engine.h"
#include "Render/FrameBuffer.h"
#include "Render/RendererContext.h"
#include "Render/SharedData.h"
#include "Render/SubstrateSlots.h"

#include <DirectXPackedVector.h>
#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace cs::features
{
	using namespace atmosphere::detail;

	namespace
	{
		namespace at = atmosphere;

		// Model.hlsli: the consumers draw the feature only when this marker is set.
		constexpr float kProducedMarker = 1234.5f;
		constexpr float kRayleighScaleHeight = 8.0f;
		constexpr float kMieScaleHeight = 1.2f;
		constexpr float kMieScattering = 3.996e-3f;
		constexpr float kMieAbsorption = 4.4e-4f;
		constexpr float kMieG = 0.8f;
		constexpr float kOzoneCenter = 25.0f;
		constexpr float kOzoneHalfWidth = 15.0f;
		constexpr float kRayleigh[3]{ 5.802e-3f, 13.558e-3f, 33.1e-3f };
		// CIE 1931 2 deg broadband linear-sRGB Chappuis ozone absorption (Brion et al. 1998 / Serdyuchenko et al. 2014, 300 DU):
		// replaces Bruneton's 3-wavelength (680/550/440 nm) sampling which missed the 602 nm Chappuis peak on Red
		// and over-absorbed Green (G/R = 2.89x), producing magenta low-sun / storm dusk skies and over-yellow morning sun.
		constexpr float kOzone[3]{ 2.632e-3f, 1.722e-3f, 0.085e-3f };

		// The constituents' relative densities at a height above the ground (km), as Model.hlsli's SampleMedium.
		struct Densities
		{
			float rayleigh, mie, ozone;
		};

		Densities DensitiesAt(const Medium& a_medium, float a_height)
		{
			return { std::exp(-a_height / a_medium.rayleighScaleHeight), std::exp(-a_height / a_medium.mieScaleHeight),
				std::clamp(1.0f - std::abs(a_height - a_medium.ozoneCenter) / a_medium.ozoneHalfWidth, 0.0f, 1.0f) };
		}

		float Extinction(const Medium& a_medium, const Densities& a_densities, int a_channel)
		{
			return a_medium.rayleigh[a_channel] * a_densities.rayleigh + (a_medium.mieScattering[a_channel] + a_medium.mieAbsorption[a_channel]) * a_densities.mie +
			       a_medium.ozone[a_channel] * a_densities.ozone;
		}

		struct Rgb
		{
			float r, g, b;
		};

		// RGB transmittance to the top of the atmosphere with the LUT's soft planet shadow.
		Rgb SunTransmittance(float a_radius, float a_mu, const Medium& a_medium)
		{
			const float horizonMu = -std::sqrt((std::max)(1.0f - (kBottomRadius * kBottomRadius) / (a_radius * a_radius), 0.0f));
			const float t = std::clamp((a_mu - (horizonMu - 0.02f)) / 0.04f, 0.0f, 1.0f);
			const float visibility = t * t * (3.0f - 2.0f * t);
			if (visibility <= 0.0f)
				return {};
			const float mu = (std::max)(a_mu, horizonMu);
			const float sinTheta = std::sqrt((std::max)(1.0f - mu * mu, 0.0f));
			const float b = a_radius * mu;
			const float length = -b + std::sqrt((std::max)(b * b - (a_radius * a_radius - kTopRadius * kTopRadius), 0.0f));
			constexpr int kSteps = 24;
			const float dt = length / kSteps;
			float depth[3]{};
			for (int i = 0; i < kSteps; ++i) {
				const float s = (i + 0.5f) * dt;
				const float x = sinTheta * s;
				const float z = a_radius + mu * s;
				const float h = (std::max)(std::sqrt(x * x + z * z) - kBottomRadius, 0.0f);
				const Densities densities = DensitiesAt(a_medium, h);
				for (int k = 0; k < 3; ++k)
					depth[k] += Extinction(a_medium, densities, k) * dt;
			}
			return { std::exp(-depth[0]) * visibility, std::exp(-depth[1]) * visibility, std::exp(-depth[2]) * visibility };
		}

		// Single-scattered sky luminance per unit illuminance along a direction (the CPU twin of the sky-view pass,
		// coarser), for matching the sky's overall brightness.
		float SingleScattering(float a_altitudeKm, const DirectX::XMFLOAT3& a_view, const DirectX::XMFLOAT3& a_light, const Medium& a_medium)
		{
			const float r0 = kBottomRadius + (std::max)(a_altitudeKm, 0.001f);
			const float b = r0 * a_view.z;
			const float length = -b + std::sqrt((std::max)(b * b - (r0 * r0 - kTopRadius * kTopRadius), 0.0f));
			const float cosTheta = Dot(a_view, a_light);
			const float rayleighPhase = 3.0f / (16.0f * kPi) * (1.0f + cosTheta * cosTheta);
			const float g = a_medium.mieG;
			const float g2 = g * g;
			const float miePhase = 3.0f / (8.0f * kPi) * (1.0f - g2) / (2.0f + g2) * (1.0f + cosTheta * cosTheta) /
			                       std::pow((std::max)(1.0f + g2 - 2.0f * g * cosTheta, 1e-4f), 1.5f);
			constexpr int kSteps = 16;
			float throughput[3]{ 1.0f, 1.0f, 1.0f };
			float result[3]{};
			float t = 0.0f;
			for (int i = 0; i < kSteps; ++i) {
				const float next = length * std::pow((i + 1.0f) / kSteps, 1.5f);
				const float dt = next - t;
				const float s = t + 0.5f * dt;
				t = next;
				const DirectX::XMFLOAT3 position{ a_view.x * s, a_view.y * s, r0 + a_view.z * s };
				const float radius = std::sqrt(Dot(position, position));
				const float h = (std::max)(radius - kBottomRadius, 0.0f);
				const Densities densities = DensitiesAt(a_medium, h);
				const float lightMu = (position.x * a_light.x + position.y * a_light.y + position.z * a_light.z) / radius;
				const Rgb sun = SunTransmittance(radius, lightMu, a_medium);
				const float sunRgb[3]{ sun.r, sun.g, sun.b };
				for (int k = 0; k < 3; ++k) {
					const float rayleigh = a_medium.rayleigh[k] * densities.rayleigh;
					const float mie = a_medium.mieScattering[k] * densities.mie;
					const float extinction = Extinction(a_medium, densities, k);
					const float step = std::exp(-extinction * dt);
					const float scattered = (rayleigh * rayleighPhase + mie * miePhase) * sunRgb[k];
					result[k] += throughput[k] * scattered * (1.0f - step) / (std::max)(extinction, 1e-6f);
					throughput[k] *= step;
				}
			}
			return Luminance(result[0], result[1], result[2]);
		}

		// Mean of the zenith and four directions 15 degrees up around the light.
		float MeanSkyLuminance(float a_altitudeKm, const DirectX::XMFLOAT3& a_light, const Medium& a_medium)
		{
			const float horizontal = std::sqrt(a_light.x * a_light.x + a_light.y * a_light.y);
			const float ax = horizontal > 1e-5f ? a_light.x / horizontal : 1.0f;
			const float ay = horizontal > 1e-5f ? a_light.y / horizontal : 0.0f;
			const float c = std::cos(15.0f * kPi / 180.0f);
			const float s = std::sin(15.0f * kPi / 180.0f);
			const DirectX::XMFLOAT3 views[5]{ { 0.0f, 0.0f, 1.0f }, { ax * c, ay * c, s }, { -ay * c, ax * c, s }, { -ax * c, -ay * c, s }, { ay * c, -ax * c, s } };
			float sum = 0.0f;
			for (const auto& view : views)
				sum += SingleScattering(a_altitudeKm, view, a_light, a_medium);
			return sum / 5.0f;
		}

		// MeanSkyLuminance (about 4,500 exp a call) again only when its inputs changed.
		class MeanSkyCache
		{
		public:
			float Get(float a_altitudeKm, const DirectX::XMFLOAT3& a_light, const Medium& a_medium)
			{
				if (!_valid || _altitudeKm != a_altitudeKm || _light.x != a_light.x || _light.y != a_light.y || _light.z != a_light.z ||
					std::memcmp(&_medium, &a_medium, sizeof(Medium)) != 0) {
					_value = MeanSkyLuminance(a_altitudeKm, a_light, a_medium);
					_valid = true;
					_altitudeKm = a_altitudeKm;
					_light = a_light;
					_medium = a_medium;
				}
				return _value;
			}

		private:
			bool _valid = false;
			float _altitudeKm = 0.0f;
			DirectX::XMFLOAT3 _light{};
			Medium _medium{};
			float _value = 0.0f;
		};

		// The clear sky's irradiance on a level surface per unit of the light's illuminance above the atmosphere: its single
		// scattering over three rings of zenith cosine (0.88, 0.57 and 0.23, the cosine-weighted centres of the bands 0.75 to
		// 1, 0.35 to 0.75 and 0 to 0.35, weighted pi (b^2 - a^2)) at four azimuths from the light. What lights a cloud deck
		// from above besides the beam (W3.2; the follow's deck factor in BuildParams).
		float SkyIrradiance(float a_altitudeKm, const DirectX::XMFLOAT3& a_light, const Medium& a_medium)
		{
			constexpr float kRings[3][2]{ { 0.881f, 1.3744f }, { 0.574f, 1.3823f }, { 0.233f, 0.3848f } };
			const float horizontal = std::sqrt(a_light.x * a_light.x + a_light.y * a_light.y);
			const float ax = horizontal > 1e-5f ? a_light.x / horizontal : 1.0f;
			const float ay = horizontal > 1e-5f ? a_light.y / horizontal : 0.0f;
			float irradiance = 0.0f;
			for (const auto& ring : kRings) {
				const float s = std::sqrt(1.0f - ring[0] * ring[0]);
				const DirectX::XMFLOAT3 views[4]{ { ax * s, ay * s, ring[0] }, { -ay * s, ax * s, ring[0] }, { -ax * s, -ay * s, ring[0] }, { ay * s, -ax * s, ring[0] } };
				float sum = 0.0f;
				for (const auto& view : views)
					sum += SingleScattering(a_altitudeKm, view, a_light, a_medium);
				irradiance += ring[1] * sum / 4.0f;
			}
			return irradiance;
		}

		// SkyIrradiance again only when the light has moved by a thousandth or the air has changed: the sun creeps every
		// frame, and twelve single-scattering rays a frame are not needed for a factor the follow smooths over half a second.
		class SkyIrradianceCache
		{
		public:
			float Get(float a_altitudeKm, const DirectX::XMFLOAT3& a_light, const Medium& a_medium)
			{
				const float moved = std::abs(_light.x - a_light.x) + std::abs(_light.y - a_light.y) + std::abs(_light.z - a_light.z);
				if (!_valid || moved > 1e-3f || std::abs(_altitudeKm - a_altitudeKm) > 1e-3f || std::memcmp(&_medium, &a_medium, sizeof(Medium)) != 0) {
					_value = SkyIrradiance(a_altitudeKm, a_light, a_medium);
					_valid = true;
					_altitudeKm = a_altitudeKm;
					_light = a_light;
					_medium = a_medium;
				}
				return _value;
			}

		private:
			bool _valid = false;
			float _altitudeKm = 0.0f;
			DirectX::XMFLOAT3 _light{};
			Medium _medium{};
			float _value = 0.0f;
		};

		// The sky under a cloud deck at MeanSkyLuminance's five directions (the zenith and four 15 degrees up) per unit of
		// one light's illuminance above the atmosphere: the deck's base, the CIE overcast sky, lit by what the deck passes of
		// the light's beam (a_beamTop, its level irradiance over the deck) and of the clear sky's light (a_skyTop), the ground
		// (albedo a_albedo) and the base reflecting between them (CloudDeck.h; on the GPU FO4/Atmosphere/Deck.hlsli).
		// a_air: the air's spherical albedo over the deck's top and over the camera (CloudDeck.h SkyOverDeck, W3.7).
		float DeckMeanSky(const atmosphere::deck::Deck& a_deck, const atmosphere::deck::Passage& a_pass, float a_beamTop, float a_skyTop, float a_albedo,
			const std::array<float, 2>& a_air, float a_upwardSkyglow = 0.0f)
		{
			namespace deck = atmosphere::deck;
			const float direct = a_beamTop * a_pass.direct;
			const float skyTop = deck::SkyOverDeck(a_skyTop, a_beamTop, a_beamTop * (1.0f - a_pass.direct - a_pass.diffuse), deck::SkyReflectance(a_deck.layer), a_albedo,
				a_air[0], a_air[1]);
			const float skyTrans = deck::SkyTransmittance(a_deck.layer);
			const float diffuse = a_beamTop * a_pass.diffuse + skyTop * skyTrans + a_upwardSkyglow * (1.0f - skyTrans);
			const float down = (direct + diffuse) * deck::Interreflection(a_deck.layer, a_albedo) - direct;
			const float up15 = std::sin(15.0f * kPi / 180.0f);
			return down * (deck::OvercastRadiance(1.0f) + 4.0f * deck::OvercastRadiance(up15)) / 5.0f;
		}

		// The air's spherical albedo over a_altitudeKm in luminance (CloudDeck.h AirReflectance per channel; on the GPU
		// FO4/Atmosphere/Deck.hlsli AirReflectance).
		float AirReflectanceLuminance(const Medium& a_medium, float a_altitudeKm)
		{
			const float h = (std::max)(a_altitudeKm, 0.0f);
			float s[3];
			for (int c = 0; c < 3; ++c)
				s[c] = atmosphere::deck::AirReflectance(a_medium.rayleigh[c] * a_medium.rayleighScaleHeight * std::exp(-h / a_medium.rayleighScaleHeight),
					a_medium.mieScattering[c] * a_medium.mieScaleHeight * std::exp(-h / a_medium.mieScaleHeight), a_medium.mieG);
			return Luminance(s[0], s[1], s[2]);
		}

		// A direction raised by a_lift radians of elevation, its azimuth kept.
		DirectX::XMFLOAT3 RaiseElevation(const DirectX::XMFLOAT3& a_dir, float a_lift)
		{
			const float lifted = std::asin(std::clamp(a_dir.z, -1.0f, 1.0f)) + a_lift;
			const float horizontal = std::sqrt(a_dir.x * a_dir.x + a_dir.y * a_dir.y);
			const float scale = horizontal > 1e-5f ? std::cos(lifted) / horizontal : 0.0f;
			return { a_dir.x * scale, a_dir.y * scale, std::sin(lifted) };
		}
	}

	namespace atmosphere::detail
	{
		Medium MakeMedium(float a_haze, float a_ozone, float a_groundAlbedo, const Aerosol* a_aerosol)
		{
			Medium medium{ { kRayleigh[0], kRayleigh[1], kRayleigh[2] }, kRayleighScaleHeight, { kMieScattering * a_haze, kMieScattering * a_haze, kMieScattering * a_haze },
				{ kMieAbsorption * a_haze, kMieAbsorption * a_haze, kMieAbsorption * a_haze }, kMieScaleHeight, kMieG,
				{ kOzone[0] * a_ozone, kOzone[1] * a_ozone, kOzone[2] * a_ozone }, kOzoneCenter, kOzoneHalfWidth, a_groundAlbedo };
			// The description's aerosol (W3.3 step 5 + CW-0 spectral tint): scattering at 550 nm follows Angstrom power law,
			// while optional non-neutral AerosolTint shifts per-channel single-scattering albedo omega(lambda) while conserving
			// total extinction at 550 nm (bit-for-bit identical to scalar absorption when tint == [1, 1, 1]).
			if (a_aerosol) {
				constexpr float kWavelength[3]{ 680.0f, 550.0f, 440.0f };
				const float albedo = std::clamp(a_aerosol->albedo, 0.05f, 1.0f);
				const float baseScat550 = kMieScattering * a_haze;
				const float baseAbs550 = baseScat550 * (1.0f - albedo) / albedo;
				const bool tinted =
					std::abs(a_aerosol->tint[0] - 1.0f) > 1e-4f ||
					std::abs(a_aerosol->tint[1] - 1.0f) > 1e-4f ||
					std::abs(a_aerosol->tint[2] - 1.0f) > 1e-4f;
				if (!tinted) {
					for (int k = 0; k < 3; ++k) {
						medium.mieScattering[k] = baseScat550 * std::pow(kWavelength[k] / 550.0f, -a_aerosol->angstrom);
						medium.mieAbsorption[k] = baseAbs550;
					}
				} else {
					const float t[3]{
						std::clamp(a_aerosol->tint[0], 0.2f, 2.0f),
						std::clamp(a_aerosol->tint[1], 0.2f, 2.0f),
						std::clamp(a_aerosol->tint[2], 0.2f, 2.0f)
					};
					const float luma = (std::max)(Luminance(t[0], t[1], t[2]), 1e-4f);
					const float baseExt550 = baseScat550 + baseAbs550;
					for (int k = 0; k < 3; ++k) {
						const float extK = baseExt550 * std::pow(kWavelength[k] / 550.0f, -a_aerosol->angstrom);
						const float omegaK = std::clamp(albedo * (t[k] / luma), 0.05f, 0.99f);
						medium.mieScattering[k] = extK * omegaK;
						medium.mieAbsorption[k] = extK * (1.0f - omegaK);
					}
				}
				medium.mieG = std::clamp(a_aerosol->asymmetry, 0.0f, 0.95f);
			}
			return medium;
		}

		std::array<float, 3> TransmittanceRgb(float a_altitudeKm, float a_mu, const Medium& a_medium)
		{
			const float r = kBottomRadius + (std::max)(a_altitudeKm, 0.001f);
			const float horizonMu = -std::sqrt((std::max)(1.0f - (kBottomRadius * kBottomRadius) / (r * r), 0.0f));
			if (a_mu < horizonMu)
				return {};
			const float sinTheta = std::sqrt((std::max)(1.0f - a_mu * a_mu, 0.0f));
			const float b = r * a_mu;
			const float c = r * r - kTopRadius * kTopRadius;
			const float length = -b + std::sqrt((std::max)(b * b - c, 0.0f));
			constexpr int kSteps = 48;
			const float dt = length / kSteps;
			float depth[3]{};
			for (int i = 0; i < kSteps; ++i) {
				const float t = (i + 0.5f) * dt;
				const float x = sinTheta * t;
				const float z = r + a_mu * t;
				const float h = (std::max)(std::sqrt(x * x + z * z) - kBottomRadius, 0.0f);
				const Densities densities = DensitiesAt(a_medium, h);
				for (int k = 0; k < 3; ++k)
					depth[k] += Extinction(a_medium, densities, k) * dt;
			}
			return { std::exp(-depth[0]), std::exp(-depth[1]), std::exp(-depth[2]) };
		}

		float TransmittanceLuminance(float a_altitudeKm, float a_mu, const Medium& a_medium)
		{
			const auto t = TransmittanceRgb(a_altitudeKm, a_mu, a_medium);
			return Luminance(t[0], t[1], t[2]);
		}
	}

	void Atmosphere::ReadBackAmbient(ID3D11DeviceContext* a_context)
	{
		if (!a_context || !_ambient) {
			// Copies in flight are dropped; a new request starts over.
			_ambientPending.fill(false);
			_ambientReadValid = false;
			return;
		}
		auto& staging = _ambientStaging[_ambientSlot];
		if (!staging)
			return;
		// The oldest copy first; while the GPU has not reached it, no new copy takes its slot.
		if (_ambientPending[_ambientSlot]) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(a_context->Map(staging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)))
				return;
			const auto* halves = static_cast<const DirectX::PackedVector::HALF*>(mapped.pData);
			std::array<float, 32> read{};
			bool finite = true;
			for (std::size_t i = 0; i < read.size(); ++i) {
				read[i] = DirectX::PackedVector::XMConvertHalfToFloat(halves[i]);
				finite = finite && std::isfinite(read[i]);
			}
			a_context->Unmap(staging.get(), 0);
			_ambientPending[_ambientSlot] = false;
			if (finite) {
				_ambientRead = read;
				_ambientReadValid = true;
			}
		}
		a_context->CopyResource(staging.get(), _ambient->resource.get());
		_ambientPending[_ambientSlot] = true;
		_ambientSlot = (_ambientSlot + 1) % kAmbientLatency;
	}

	Atmosphere::Params Atmosphere::BuildParams()
	{
		const float sun = _inputs.sunIlluminance > 0.0f ? _inputs.sunIlluminance : _settings.sunIlluminance;
		// The moon above the atmosphere (UpdateInputs: the climate's sun at the full moon's share and its phase's).
		const float moon = _inputs.moonVisible ? _inputs.moonIlluminance * _settings.moonBrightness : 0.0f;
		_skyMoon = moon;  // the ground's moon from the model is this one (W3.5)
		const float glow = _settings.nightAirglow;
		// Cool nocturnal boundary-layer upward skyglow (Kyba et al. 2011; Jechow et al. 2019; 0.0012 estimate,
		// night_overhaul sign-off 2026-12-18), reflected downward by cloud-deck reflectance (1 - T_sky); 0 indoors.
		const float skyglowBase = !_inputs.interior ? _settings.nightCloudSkyglow : 0.0f;
		const float skyglowRgb[3]{ skyglowBase * 0.55f, skyglowBase * 0.72f, skyglowBase };
		const float skyglowLuma = Luminance(skyglowRgb[0], skyglowRgb[1], skyglowRgb[2]);
		Params p{};
		p[ATMOSPHERE_ROW_PLANET] = { kBottomRadius, kTopRadius, _inputs.cameraAltitudeKm, kUnitsToKm };
		const Medium medium = MakeMedium(_settings, _inputs.weatherHaze, _inputs.aerosolFromDescription ? &_inputs.aerosol : nullptr);
		p[ATMOSPHERE_ROW_RAYLEIGH] = { medium.rayleigh[0], medium.rayleigh[1], medium.rayleigh[2], medium.rayleighScaleHeight };
		p[ATMOSPHERE_ROW_MIE_SCATTERING] = { medium.mieScattering[0], medium.mieScattering[1], medium.mieScattering[2], medium.mieScaleHeight };
		p[ATMOSPHERE_ROW_MIE_ABSORPTION] = { medium.mieAbsorption[0], medium.mieAbsorption[1], medium.mieAbsorption[2], medium.mieG };
		p[ATMOSPHERE_ROW_OZONE] = { medium.ozone[0], medium.ozone[1], medium.ozone[2], medium.ozoneCenter };
		p[ATMOSPHERE_ROW_GROUND] = { medium.groundAlbedo, medium.groundAlbedo, medium.groundAlbedo, medium.ozoneHalfWidth };
		// The sky's sun raised to the climate's twilight (UpdateInputs; never above the horizon while the disc is down).
		const auto skySun = RaiseElevation(_inputs.sunDir, _inputs.twilightLift);
		_skySunZ = skySun.z;  // the ground's sun from the model is this one (W3.4)
		// The volumetric clouds' deck from the weather's low layer as the 3D volumetric layer draws it (its coverage, CloudErosion,
		// LowDensity and layer; CloudDeck.h LowDeck): its geometry and mean density, which the clouds' light rays go on
		// through past their samples' reach. Outdoors its light model (weather framework W3.2): how it passes the sky's
		// sun, the moon and the sky; none indoors and for the share of the weather that keeps its authored sky.
		namespace deck = atmosphere::deck;
		const deck::Deck lowDeck = deck::LowDeck(std::clamp(_inputs.cloudCoverage * _settings.cloudCoverage, 0.0f, 1.0f), _settings.cloudErosion, _inputs.cloudDensity,
			_inputs.cloudBase, _inputs.cloudBase + _inputs.cloudThickness);
		deck::Deck cloudDeck{};
		if (!_inputs.interior) {
			cloudDeck = lowDeck;
			cloudDeck.share *= 1.0f - std::clamp(_inputs.keptSkyBlend, 0.0f, 1.0f);
			cloudDeck.layer.beam = deck::kDropletPeakFree;
		}
		const auto sunPass = deck::Pass(cloudDeck.layer, skySun.z);
		const auto moonPass = deck::Pass(cloudDeck.layer, _inputs.moonDir.z);
		// The sky's mean luminance about the camera (single scattering plus about 40 percent from higher orders), which the
		// sky-fog cube's clamp takes (the sun disc and the moon over it) and the diagnostics show.
		{
			const float multiple = 1.0f + 0.4f * _settings.multipleScattering;
			// Render thread only (BuildParams); the moon's term only while it shines (W0.4).
			static MeanSkyCache sunMean, moonMean;
			float physical = (sun * sunMean.Get(_inputs.cameraAltitudeKm, skySun, medium) +
								 (moon > 0.0f ? moon * moonMean.Get(_inputs.cameraAltitudeKm, _inputs.moonDir, medium) : 0.0f)) *
			                     multiple * kPi * _settings.skyBrightness +
			                 Luminance(glow * 0.5f, glow * 0.65f, glow);
			// Under a cloud deck the mean is the deck's over its share (the clear sky's in the gaps).
			if (cloudDeck.share > 0.0f) {
				static SkyIrradianceCache sunSky, moonSky;
				const float altitude = _inputs.cameraAltitudeKm;
				const std::array<float, 2> air{ AirReflectanceLuminance(medium, cloudDeck.top), AirReflectanceLuminance(medium, altitude) };
				const auto under = [&](const DirectX::XMFLOAT3& a_light, const deck::Passage& a_pass, MeanSkyCache& a_mean, SkyIrradianceCache& a_sky) {
					const float clear = a_mean.Get(altitude, a_light, medium) * multiple;
					const float beamTop = TransmittanceLuminance(altitude, a_light.z, medium) * (std::max)(a_light.z, 0.0f);
					const float covered = DeckMeanSky(cloudDeck, a_pass, beamTop, a_sky.Get(altitude, a_light, medium) * multiple, _settings.groundAlbedo, air);
					return std::lerp(clear, covered, cloudDeck.share);
				};
				const float glowUnder = std::lerp(1.0f, deck::SkyTransmittance(cloudDeck.layer), cloudDeck.share);
				const float skyglowBounce = cloudDeck.share * DeckMeanSky(cloudDeck, { 0.0f, 0.0f }, 0.0f, 0.0f, _settings.groundAlbedo, air, skyglowLuma) * kPi * _settings.skyBrightness;
				physical = (sun * under(skySun, sunPass, sunMean, sunSky) + (moon > 0.0f ? moon * under(_inputs.moonDir, moonPass, moonMean, moonSky) : 0.0f)) *
				               kPi * _settings.skyBrightness +
				           Luminance(glow * 0.5f, glow * 0.65f, glow) * glowUnder + skyglowBounce;
			}
			_inputs.physicalLuminance = physical;
		}
		p[ATMOSPHERE_ROW_SKY_SUN] = { skySun.x, skySun.y, skySun.z, std::cos(atmosphere::celestial::SunRadius(_settings)) };
		const float sunLight = _inputs.interior ? 0.0f : sun;
		// White: the sun above the atmosphere has no colour of its own, the sky's come from the transmittance (W2.5).
		p[ATMOSPHERE_ROW_SUN_LIGHT] = { sunLight, sunLight, sunLight, _settings.multipleScattering };
		const bool deckModel = !_inputs.interior;  // the cloud deck model runs outdoors (W3.2)
		p[ATMOSPHERE_ROW_LIGHT_SCALES] = { 0.0f, deck::SkyTransmittance(cloudDeck.layer), deckModel ? 1.0f : 0.0f, 0.0f };
		p[ATMOSPHERE_ROW_MOON] = { _inputs.moonDir.x, _inputs.moonDir.y, _inputs.moonDir.z, kProducedMarker };
		// FO4's lights carry no 1/pi (DFLight: diffuse = color * NdotL), so radiance is pi times the physical value.
		const float moonLight = _inputs.interior ? 0.0f : moon;
		p[ATMOSPHERE_ROW_MOON_LIGHT] = { moonLight, moonLight, moonLight, kPi * _settings.skyBrightness };
		// The authored sky's and fog's share: what the weather keeps (keep_layers, the one explicit authored look; all of it
		// indoors).
		const float authored = _inputs.keptSkyBlend;
		p[ATMOSPHERE_ROW_SKY_LOOK] = { skyglowRgb[0], skyglowRgb[1], skyglowRgb[2], _settings.starBrightness };
		p[ATMOSPHERE_ROW_AIRGLOW] = { glow * 0.5f, glow * 0.65f, glow, _inputs.cameraZKm };
		const float fogDensity = _settings.fog ? _settings.fogDensity : 0.0f;
		p[ATMOSPHERE_ROW_HEIGHT_FOG] = { _inputs.fogSigma * fogDensity, _inputs.fogFloor, _inputs.fogBase, _inputs.fogInverseHeight };
		// Outdoors the world's haze is the sky's aerosol (W3.3 step 5): its albedo and its g. Interiors keep legacy
		// medium defaults unless Phase 5 interior volumetrics selects forward-scattering suspended dust anisotropy.
		constexpr float kInteriorFogAlbedo = 0.9f, kInteriorFogPhase = 0.3f;
		const float interiorPhaseG = _settings.interiorVolumetricOverhaul ? std::clamp(_settings.interiorDustPhaseG, 0.15f, 0.85f) : kInteriorFogPhase;
		const bool aerosolHaze = _inputs.aerosolFromDescription;
		p[ATMOSPHERE_ROW_FOG_LOOK] = { aerosolHaze ? _inputs.aerosol.albedo : kInteriorFogAlbedo, aerosolHaze ? _inputs.aerosol.asymmetry : interiorPhaseG, _settings.fog ? _inputs.fogMaxOpacity : 0.0f, _settings.fog ? _inputs.fogSkyDistance : 0.0f };
		const bool froxels = _settings.fog && _settings.volumetric && _froxelValid.load(std::memory_order_acquire);
		// Under the cloud deck model the volumetric clouds take their haze from the volume (CloudTraceCS.hlsl AirOver): it
		// reaches as far as they do.
		const float aerialRange = deckModel ? (std::max)(kAerialDistance, _settings.cloudDistance) : kAerialDistance;
		const float activeVolRange = (_inputs.interior && _settings.interiorVolumetricOverhaul) ? _settings.interiorVolumetricRange : _settings.volumetricRange;
		p[ATMOSPHERE_ROW_VOLUMES] = { aerialRange, _settings.fog && _ambientValid && _aerialValid.load(std::memory_order_acquire) ? 1.0f : 0.0f,
			activeVolRange / 1000.0f, froxels ? 1.0f : 0.0f };
		p[ATMOSPHERE_ROW_AUTHORED] = { _inputs.authoredFog.x, _inputs.authoredFog.y, _inputs.authoredFog.z, authored };
		// Volumetric clouds shadow air via the light-space Beer Shadow Map and surfaces via the volumetric occlusion cube.
		p[ATMOSPHERE_ROW_CLOUD_MAP] = { 0.0f, 0.0f, 0.0f, 0.0f };
		float skyFogWeight = 0.0f;
		if (!_inputs.interior) {
			const auto* timer = RE::BSTimer::GetSingleton();
			const float delta = timer ? (std::max)(timer->realTimeDelta, 0.0f) : 0.0f;
			const float target = _skyFogValid.load(std::memory_order_acquire) ? 1.0f : 0.0f;
			skyFogWeight = _snapFrames > 0 ? target : std::lerp(_skyFogWeight.load(std::memory_order_relaxed), target, 1.0f - std::exp(-delta / 0.5f));
			if (std::abs(skyFogWeight - target) < 1e-3f)
				skyFogWeight = target;
		}
		_skyFogWeight.store(skyFogWeight, std::memory_order_relaxed);
		// High-res cloud-shadowed aerial perspective, far fog and sky shadow volumes for outdoor volumetric clouds.
		const bool farShafts = !_inputs.interior && _settings.volumetricClouds && _farShaftsValid.load(std::memory_order_acquire) && froxels;
		p[ATMOSPHERE_ROW_SHARES] = { _settings.cloudShadowStrength, skyFogWeight, farShafts ? 1.0f : 0.0f, _settings.fogDensity };
		p[ATMOSPHERE_ROW_GAME_AMBIENT] = { 0.0f, 0.0f, 0.0f, 0.0f };
		// The weather's 2D cloud layers give way where the volumetric clouds drew last frame, and to the cloud deck the dome
		// draws: they stood in for the same clouds.
		const float replaced = CloudLayersReplaced();
		// The deck's for the volumetric clouds (CloudTraceCS.hlsl): its mean density, and under the switch how much of the
		// sun's and the moon's beam reaches the ground under it and its gaps, which the ground reflects onto their bases.
		const auto groundLight = [&](const deck::Passage& a_pass) {
			return std::lerp(1.0f, (a_pass.direct + a_pass.diffuse) * deck::Interreflection(cloudDeck.layer, _settings.groundAlbedo), cloudDeck.share);
		};
		p[ATMOSPHERE_ROW_LAYERS] = { (1.0f - replaced) * (1.0f - cloudDeck.share), lowDeck.meanDensity, groundLight(sunPass), groundLight(moonPass) };
		p[ATMOSPHERE_ROW_VEIL] = { _inputs.fogVeil * fogDensity, _inputs.fogVeilStart, 1.0f / (std::max)(_inputs.fogVeilWidth, 1e-4f),
			_inputs.interior ? 0.0f : authored };
		const atmosphere::celestial::Inputs celestial{ .sunDisc = _inputs.sunDir,
			.sunIlluminance = sun,
			.moonIlluminance = _inputs.moonIlluminance,
			.moonDirection = _inputs.moonDir,
			.moonRadius = _inputs.moonVisible ? _inputs.moonRadius : 0.0f,
			.sunFade = _inputs.sunFade,
			.moonFade = _inputs.moonFade,
			.interior = _inputs.interior };
		const auto celestialRows = atmosphere::celestial::MakeRows(_settings, celestial);
		_celestialSources = atmosphere::celestial::MakeSources(_settings, celestial);
		p[ATMOSPHERE_ROW_SUN_DISC] = { celestialRows.sunDisc.x, celestialRows.sunDisc.y, celestialRows.sunDisc.z, celestialRows.sunDisc.w };
		p[ATMOSPHERE_ROW_CELESTIAL] = { celestialRows.celestial.x, celestialRows.celestial.y, celestialRows.celestial.z, celestialRows.celestial.w };
		// The cloud deck (FO4/Atmosphere/Deck.hlsli). The dome takes it over where the volumetric clouds fade out (the last
		// quarter of their distance, CloudTraceCS.hlsl) or do not draw.
		p[ATMOSPHERE_ROW_DECK] = { cloudDeck.share, lowDeck.bottom, lowDeck.top, cloudDeck.layer.opticalDepth };
		p[ATMOSPHERE_ROW_DECK_LIGHT] = { sunPass.direct, sunPass.diffuse, moonPass.direct, moonPass.diffuse };
		const float cloudOpacity = _settings.volumetricClouds && !_inputs.interior ? 1.0f - std::clamp(_inputs.keptSkyBlend, 0.0f, 1.0f) : 0.0f;
		const float lowCoverage = !_inputs.interior ? std::clamp(_inputs.cloudCoverage * _settings.cloudCoverage, 0.0f, 1.0f) : 0.0f;
		p[ATMOSPHERE_ROW_DECK_VIEW] = { 0.75f * _settings.cloudDistance, _settings.cloudDistance, cloudOpacity, lowCoverage };
		// The fog layer (W3.3 step 4), outdoors: water droplets as the cloud deck's, out along the horizon to where a level
		// ray leaves a layer that deep on the round planet.
		p[ATMOSPHERE_ROW_FOG_LAYER] = { !_inputs.interior ? _inputs.fogLayerSigma * fogDensity : 0.0f, _inputs.fogLayerDepth, deck::kDropletG,
			std::sqrt(2.0f * kBottomRadius * _inputs.fogLayerDepth) };
		_inputs.deckShare = cloudDeck.share;
		_inputs.deckOpticalDepth = cloudDeck.layer.opticalDepth;
		// Physical outdoor diffuse ambient irradiance for Post Processing's exposure floor (Batch 1, Layer 3 -> Layer 4):
		// max of the upward-facing sky hemisphere (+Z, open shade) and sideways spherical mean (0.5*(+Z + -Z), vertical
		// surfaces / overhangs receiving sunlit ground bounce). Uses only the model's already-solved 6-axis ambient
		// cube (LutCS.hlsl CS_SkyAmbient), with zero direct-beam magic constant; 0 indoors, on kept authored skies or
		// before ambient readback.
		float groundIrradiance = 0.0f;
		if (!_inputs.interior && _modelAmbientActive) {
			const float modelShare = 1.0f - std::clamp(_inputs.keptSkyBlend, 0.0f, 1.0f);
			if (modelShare > 0.0f) {
				const float skyUp = Luminance(_modelAmbient[12], _modelAmbient[13], _modelAmbient[14]);
				const float skyDown = Luminance(_modelAmbient[15], _modelAmbient[16], _modelAmbient[17]);
				const float sideways = 0.5f * (skyUp + skyDown);
				const float candidate = (std::max)(skyUp, sideways) * modelShare;
				if (std::isfinite(candidate) && candidate > 0.0f)
					groundIrradiance = candidate;
			}
		}
		_physicalGroundIrradiance.store(groundIrradiance, std::memory_order_relaxed);
		return p;
	}

	void Atmosphere::RenderLuts(ID3D11DeviceContext* a_context, const Params& a_params)
	{
		cs::engine::ComputeOMScope scope(a_context, 3, 1, 4, 1);
		LutCB data{};
		std::memcpy(data.atmosphere, a_params.data(), sizeof(data.atmosphere));
		data.lutSize[0] = kTransmittanceWidth;
		data.lutSize[1] = kTransmittanceHeight;
		data.lutSize[2] = kMultiScatteringSize;
		data.lutSize[3] = kMultiScatteringSize;
		data.skyViewInfo[0] = kSkyViewWidth;
		data.skyViewInfo[1] = kSkyViewHeight;
		data.skyViewInfo[2] = std::clamp(_settings.skyViewSteps, 8u, 64u);
		data.skyViewInfo[3] = kMultiScatteringAxis;
		_lutCB->Update(data);
		ID3D11Buffer* buffer = _lutCB->CB();
		a_context->CSSetConstantBuffers(0, 1, &buffer);
		ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
		a_context->CSSetSamplers(0, 1, &sampler);

		const auto pass = [&](ID3D11ComputeShader* a_shader, std::initializer_list<ID3D11ShaderResourceView*> a_srvs, UINT a_uavSlot,
							  ID3D11UnorderedAccessView* a_uav, UINT a_x, UINT a_y, UINT a_z) {
			ID3D11ShaderResourceView* srvs[3]{};
			std::copy(a_srvs.begin(), a_srvs.end(), srvs);
			a_context->CSSetShaderResources(0, 3, srvs);
			a_context->CSSetUnorderedAccessViews(a_uavSlot, 1, &a_uav, nullptr);
			a_context->CSSetShader(a_shader, nullptr, 0);
			a_context->Dispatch(a_x, a_y, a_z);
			ID3D11ShaderResourceView* noSRVs[3]{};
			ID3D11UnorderedAccessView* noUAV = nullptr;
			a_context->CSSetShaderResources(0, 3, noSRVs);
			a_context->CSSetUnorderedAccessViews(a_uavSlot, 1, &noUAV, nullptr);
		};

		// The medium LUTs ignore the camera altitude and the lights' illuminance; the key covers what they read.
		std::size_t key = 0;
		const auto mix = [&key](float a_value) { key = key * 1099511628211ull ^ std::hash<float>{}(a_value); };
		for (int row = ATMOSPHERE_ROW_RAYLEIGH; row <= ATMOSPHERE_ROW_GROUND; ++row) {
			mix(a_params[row].x);
			mix(a_params[row].y);
			mix(a_params[row].z);
			mix(a_params[row].w);
		}
		mix(a_params[ATMOSPHERE_ROW_SUN_LIGHT].w);
		if (!_mediumValid)
			at::FrameScheduler::Invalidate(_mediumTask);
		if (_scheduler.Due(_mediumTask, key)) {
			{
				cs::render::annotation::ScopedEvent event("Atmosphere::Transmittance");
				pass(_transmittanceCS.get(), {}, 0, _transmittance->uav.get(), Groups(kTransmittanceWidth, 8), Groups(kTransmittanceHeight, 8), 1);
			}
			{
				cs::render::annotation::ScopedEvent event("Atmosphere::MultiScattering");
				pass(_multiScatteringCS.get(), { _transmittance->srv.get() }, 1, _multiScattering->uav.get(), Groups(kMultiScatteringSize, 8), Groups(kMultiScatteringSize, 8), 1);
			}
			_mediumValid = true;
		}
		if (_scheduler.Due(_skyViewTask)) {
			cs::render::annotation::ScopedEvent event("Atmosphere::SkyView");
			// The moon's slice (1) only while the moon lights anything: every reader scales it by the moon's illuminance
			// (W0.4). It is drawn once first, so it never holds the texture's initial contents.
			const bool moonSlice = a_params[ATMOSPHERE_ROW_MOON_LIGHT].x > 0.0f || !_skyViewMoonFilled;
			pass(_skyViewCS.get(), { _transmittance->srv.get(), _multiScattering->srv.get() }, 2, _skyViewUAV.get(),
				Groups(kSkyViewWidth, 8), Groups(kSkyViewHeight, 8), moonSlice ? kSkyViewSlices : 1u);
			_skyViewMoonFilled = _skyViewMoonFilled || moonSlice;
		}
		if (_ambientCS && _ambient) {
			cs::render::annotation::ScopedEvent event("Atmosphere::Ambient");
			// The sheets as the clouds drew them the frame before (W3.6), or none.
			ID3D11ShaderResourceView* sheets = _volumetricClouds ? _volumetricClouds->SheetSky() : nullptr;
			a_context->CSSetShaderResources(3, 1, &sheets);
			pass(_ambientCS.get(), { _transmittance->srv.get(), _multiScattering->srv.get(), _skyViewSRV.get() }, 3, _ambient->uav.get(), 1, 1, 1);
			sheets = nullptr;
			a_context->CSSetShaderResources(3, 1, &sheets);
			_ambientValid = true;
			ReadBackAmbient(a_context);
		}

		ID3D11SamplerState* noSampler = nullptr;
		a_context->CSSetSamplers(0, 1, &noSampler);
		buffer = nullptr;
		a_context->CSSetConstantBuffers(0, 1, &buffer);
	}

	void Atmosphere::UpdateBrightSources()
	{
		if (!_brightSources)
			return;
		auto* context = cs::engine::GetImmediateContext();
		if (!context || !CanRun() || !_produced.load(std::memory_order_acquire) || _inputs.interior) {
			_brightSources->Reset();
			return;
		}
		const auto* timer = RE::BSTimer::GetSingleton();
		const float delta = timer ? (std::max)(timer->realTimeDelta, 0.0f) : 0.0f;
		// The sky's own lookups (Fog.hlsli, Sky.hlsli) as the main view's sky draws bind them, the clouds' opacity among them.
		const auto consumers = GetConsumerViews(false);
		atmosphere::celestial::SourceViews views{ .depth = cs::engine::GetDepthStencilDepthSRV(RE::BSGraphics::DepthStencilTargetID::kMain) };
		if (consumers.clouds[1] && _volumetricClouds) {
			views.cloudHistory = _volumetricClouds->CloudHistory();
			views.cloudMask = consumers.clouds[1];
		}
		cs::render::ScopedComputeSharedDataBinding substrate(context);
		context->CSSetShaderResources(cs::render::kAtmosphereSkySlot.first, 4, consumers.sky.data());
		context->CSSetShaderResources(cs::render::kAtmosphereFroxelSlot.first, 2, consumers.froxel.data());
		context->CSSetShaderResources(cs::render::kAtmosphereCloudSlot.first, 2, consumers.clouds.data());
		context->CSSetShaderResources(cs::render::kAtmosphereShaftsSlot.first, 2, consumers.shafts.data());
		ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
		context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &sampler);
		_brightSources->Update(context, _celestialSources, views, delta);
		const ConsumerViews none;
		context->CSSetShaderResources(cs::render::kAtmosphereSkySlot.first, 4, none.sky.data());
		context->CSSetShaderResources(cs::render::kAtmosphereFroxelSlot.first, 2, none.froxel.data());
		context->CSSetShaderResources(cs::render::kAtmosphereCloudSlot.first, 2, none.clouds.data());
		context->CSSetShaderResources(cs::render::kAtmosphereShaftsSlot.first, 2, none.shafts.data());
		ID3D11SamplerState* noSampler = nullptr;
		context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &noSampler);
	}
}
