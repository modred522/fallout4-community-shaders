// Sky & Atmosphere: the LUTs, the parameter rows the shaders read, the bright celestial sources.

#include "Atmosphere.h"
#include "AtmosphereInternal.h"

#include "Celestial.h"
#include "Render/Annotation.h"
#include "Render/Engine.h"
#include "Render/FrameBuffer.h"
#include "Render/RendererContext.h"
#include "Render/SharedData.h"
#include "Render/SubstrateSlots.h"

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
		constexpr float kOzone[3]{ 0.650e-3f, 1.881e-3f, 0.085e-3f };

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
			return a_medium.rayleigh[a_channel] * a_densities.rayleigh + (a_medium.mieScattering + a_medium.mieAbsorption) * a_densities.mie +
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
					const float mie = a_medium.mieScattering * densities.mie;
					const float extinction = Extinction(a_medium, densities, k);
					const float step = std::exp(-extinction * dt);
					const float scattered = (rayleigh * rayleighPhase + mie * miePhase) * sunRgb[k];
					result[k] += throughput[k] * scattered * (1.0f - step) / (std::max)(extinction, 1e-6f);
					throughput[k] *= step;
				}
			}
			return Luminance(result[0], result[1], result[2]);
		}

		// A sky's mean luminance as the brightness follow measures it, for the physical sky and the game's alike: the
		// zenith and four directions 15 degrees up around the light, each a fifth. a_sky gives the luminance in a view.
		template <class Sky>
		float FollowMean(const DirectX::XMFLOAT3& a_light, Sky&& a_sky)
		{
			const float horizontal = std::sqrt(a_light.x * a_light.x + a_light.y * a_light.y);
			const float ax = horizontal > 1e-5f ? a_light.x / horizontal : 1.0f;
			const float ay = horizontal > 1e-5f ? a_light.y / horizontal : 0.0f;
			const float c = std::cos(15.0f * kPi / 180.0f);
			const float s = std::sin(15.0f * kPi / 180.0f);
			const DirectX::XMFLOAT3 views[5]{ { 0.0f, 0.0f, 1.0f }, { ax * c, ay * c, s }, { -ay * c, ax * c, s }, { -ax * c, -ay * c, s }, { ay * c, -ax * c, s } };
			float sum = 0.0f;
			for (const auto& view : views)
				sum += a_sky(view);
			return sum / 5.0f;
		}

		float MeanSkyLuminance(float a_altitudeKm, const DirectX::XMFLOAT3& a_light, const Medium& a_medium)
		{
			return FollowMean(a_light, [&](const DirectX::XMFLOAT3& a_view) { return SingleScattering(a_altitudeKm, a_view, a_light, a_medium); });
		}

		// The game's own sky by the same views: the stock dome as the Sky shader draws it (W2.5 night, B).
		float MeanDomeLuminance(const cs::weather::dome::Colors& a_dome, const DirectX::XMFLOAT3& a_light)
		{
			return FollowMean(a_light, [&](const DirectX::XMFLOAT3& a_view) { return cs::weather::dome::Luminance(a_dome, std::asin(std::clamp(a_view.z, -1.0f, 1.0f))); });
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
		Medium MakeMedium(float a_haze, float a_ozone, float a_groundAlbedo)
		{
			return { { kRayleigh[0], kRayleigh[1], kRayleigh[2] }, kRayleighScaleHeight, kMieScattering * a_haze, kMieAbsorption * a_haze, kMieScaleHeight, kMieG,
				{ kOzone[0] * a_ozone, kOzone[1] * a_ozone, kOzone[2] * a_ozone }, kOzoneCenter, kOzoneHalfWidth, a_groundAlbedo };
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

	Atmosphere::Params Atmosphere::BuildParams()
	{
		const float haze = _settings.haze * (_settings.weatherHaze ? _inputs.weatherHaze : 1.0f);
		const float sun = _inputs.sunIlluminance > 0.0f ? _inputs.sunIlluminance : _settings.sunIlluminance;
		const float moonMeasured = _inputs.moonIlluminance > 0.0f ? _inputs.moonIlluminance : sun * 0.01f;
		const float moon = _inputs.moonVisible ? moonMeasured * _settings.moonBrightness : 0.0f;
		const float ozone = _settings.ozone;
		const float albedo = _settings.groundAlbedo;
		const float glow = _settings.nightAirglow;
		Params p{};
		p[ATMOSPHERE_ROW_PLANET] = { kBottomRadius, kTopRadius, _inputs.cameraAltitudeKm, kUnitsToKm };
		const Medium medium = MakeMedium(haze, ozone, albedo);
		p[ATMOSPHERE_ROW_RAYLEIGH] = { medium.rayleigh[0], medium.rayleigh[1], medium.rayleigh[2], medium.rayleighScaleHeight };
		p[ATMOSPHERE_ROW_MIE_SCATTERING] = { medium.mieScattering, medium.mieScattering, medium.mieScattering, medium.mieScaleHeight };
		p[ATMOSPHERE_ROW_MIE_ABSORPTION] = { medium.mieAbsorption, medium.mieAbsorption, medium.mieAbsorption, medium.mieG };
		p[ATMOSPHERE_ROW_OZONE] = { medium.ozone[0], medium.ozone[1], medium.ozone[2], medium.ozoneCenter };
		p[ATMOSPHERE_ROW_GROUND] = { medium.groundAlbedo, medium.groundAlbedo, medium.groundAlbedo, medium.ozoneHalfWidth };
		// The sky's sun raised to the climate's twilight (UpdateInputs; never above the horizon while the disc is down). Without
		// TwilightToWindowEnd, Twilight lift caps the raise and it fades out while the disc is 10 to 20 degrees down.
		float lift = _inputs.twilightLift;
		if (!_settings.twilightToWindowEnd) {
			constexpr float kDegree = kPi / 180.0f;
			const float elevation = std::asin(std::clamp(_inputs.sunDir.z, -1.0f, 1.0f));
			lift = (std::min)(lift, _settings.twilightLift * kDegree) * SmoothStep(-20.0f * kDegree, -10.0f * kDegree, elevation);
		}
		const auto skySun = RaiseElevation(_inputs.sunDir, lift);
		// Overall brightness: the physical mean (single scattering plus about 40 percent from higher orders) against the
		// game's own sky (its dome with FollowSkyDome, else the sky its ambient implies), followed by the chosen share of
		// their log ratio and smoothed over half a second.
		{
			const float multiple = 1.0f + 0.4f * _settings.multipleScattering;
			// Render thread only (BuildParams); the moon's term only while it shines (W0.4).
			static MeanSkyCache sunMean, moonMean;
			const float physical = (sun * sunMean.Get(_inputs.cameraAltitudeKm, skySun, medium) +
									   (moon > 0.0f ? moon * moonMean.Get(_inputs.cameraAltitudeKm, _inputs.moonDir, medium) : 0.0f)) *
			                           multiple * kPi * _settings.skyBrightness +
			                       Luminance(glow * 0.5f, glow * 0.65f, glow);
			_inputs.physicalLuminance = physical;
			_inputs.domeSkyLuminance = MeanDomeLuminance(_inputs.dome, skySun);
			_inputs.gameSkyLuminance = _settings.followSkyDome ? _inputs.domeSkyLuminance : _inputs.ambientSkyLuminance;
			const float game = _inputs.gameSkyLuminance;
			float target = 1.0f;
			if (_settings.authoredBrightness > 0.0f && physical > 1e-6f && game > 1e-6f)
				target = std::clamp(std::pow(game / physical, _settings.authoredBrightness), 1.0f / 16.0f, 16.0f);
			const auto* timer = RE::BSTimer::GetSingleton();
			const float delta = timer ? (std::max)(timer->realTimeDelta, 0.0f) : 0.0f;
			const float blend = _frames <= 1 || _snapFrames > 0 ? 1.0f : 1.0f - std::exp(-delta / 0.5f);
			_inputs.brightnessScale = std::exp(std::lerp(std::log(_inputs.brightnessScale), std::log(target), blend));
		}
		p[ATMOSPHERE_ROW_SKY_SUN] = { skySun.x, skySun.y, skySun.z, std::cos(atmosphere::celestial::SunRadius(_settings)) };
		const float sunLight = _inputs.interior ? 0.0f : sun;
		// The sun's color above the atmosphere (luminance 1; white, its colours come from the transmittance).
		p[ATMOSPHERE_ROW_SUN_LIGHT] = { sunLight * _inputs.sunColor.x, sunLight * _inputs.sunColor.y, sunLight * _inputs.sunColor.z, _settings.multipleScattering };
		p[ATMOSPHERE_ROW_SUN_COLOR] = { _inputs.sunColor.x, _inputs.sunColor.y, _inputs.sunColor.z, _inputs.groundSunGain - 1.0f };
		p[ATMOSPHERE_ROW_MOON] = { _inputs.moonDir.x, _inputs.moonDir.y, _inputs.moonDir.z, kProducedMarker };
		// FO4's lights carry no 1/pi (DFLight: diffuse = color * NdotL), so radiance is pi times the physical value.
		const float moonLight = _inputs.interior ? 0.0f : moon;
		p[ATMOSPHERE_ROW_MOON_LIGHT] = { moonLight, moonLight, moonLight, kPi * _settings.skyBrightness * _inputs.brightnessScale };
		const float authored = (std::max)(_settings.authoredBlend, _inputs.weatherSkyBlend);
		p[ATMOSPHERE_ROW_SKY_LOOK] = { 0.0f, _settings.cloudRelight, _settings.sunGlare, _settings.starBrightness };
		p[ATMOSPHERE_ROW_AIRGLOW] = { glow * 0.5f, glow * 0.65f, glow, _inputs.cameraZKm };
		const float fogDensity = _settings.fog ? _settings.fogDensity : 0.0f;
		p[ATMOSPHERE_ROW_HEIGHT_FOG] = { _inputs.fogSigma * fogDensity, _inputs.fogFloor, _inputs.fogBase, _inputs.fogInverseHeight };
		p[ATMOSPHERE_ROW_FOG_LOOK] = { _settings.fogAlbedo, _settings.fogPhase, _settings.fog ? _inputs.fogMaxOpacity : 0.0f, _settings.fog ? _inputs.fogSkyDistance : 0.0f };
		const bool froxels = _settings.fog && _settings.volumetric && _froxelValid.load(std::memory_order_acquire);
		p[ATMOSPHERE_ROW_VOLUMES] = { kAerialDistance, _settings.fog && _ambientValid && _aerialValid.load(std::memory_order_acquire) ? 1.0f : 0.0f,
			_settings.volumetricRange / 1000.0f, froxels ? 1.0f : 0.0f };
		p[ATMOSPHERE_ROW_AUTHORED] = { _inputs.authoredFog.x, _inputs.authoredFog.y, _inputs.authoredFog.z, authored };
		const bool clouds = _settings.cloudShadows && !_inputs.interior && _cloudMapReady.load(std::memory_order_acquire);
		p[ATMOSPHERE_ROW_CLOUD_MAP] = { _cloudOriginX, _cloudOriginY, kCloudMapExtent, clouds ? 1.0f : 0.0f };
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
		p[ATMOSPHERE_ROW_SHARES] = { _settings.cloudShadowStrength, skyFogWeight * _settings.skyMatchedFog, skyFogWeight * _settings.skyMatchedHaze, _settings.fogDensity };
		p[ATMOSPHERE_ROW_GAME_AMBIENT] = { _ambientMean[0].load(std::memory_order_relaxed), _ambientMean[1].load(std::memory_order_relaxed), _ambientMean[2].load(std::memory_order_relaxed),
			_settings.fogGameAmbient };
		// The weather's 2D cloud layers give way where the volumetric clouds drew last frame.
		const float replaced = CloudLayersReplaced();
		p[ATMOSPHERE_ROW_LAYERS] = { 1.0f - replaced, 0.0f, 0.0f, 0.0f };
		p[ATMOSPHERE_ROW_VEIL] = { _inputs.fogVeil * fogDensity, _inputs.fogVeilStart, 1.0f / (std::max)(_inputs.fogVeilWidth, 1e-4f),
			_inputs.interior ? 0.0f : authored * _settings.coveredStockFog };
		const atmosphere::celestial::Inputs celestial{ .sunDisc = _inputs.sunDir,
			.sunIlluminance = sun,
			.moonIlluminance = moonMeasured,
			.moonDirection = _inputs.moonDir,
			.moonRadius = _inputs.moonVisible ? _inputs.moonRadius : 0.0f,
			.sunFade = _inputs.sunFade,
			.moonFade = _inputs.moonFade,
			.interior = _inputs.interior };
		const auto celestialRows = atmosphere::celestial::MakeRows(_settings, celestial);
		_celestialSources = atmosphere::celestial::MakeSources(_settings, celestial);
		p[ATMOSPHERE_ROW_SUN_DISC] = { celestialRows.sunDisc.x, celestialRows.sunDisc.y, celestialRows.sunDisc.z, celestialRows.sunDisc.w };
		p[ATMOSPHERE_ROW_CELESTIAL] = { celestialRows.celestial.x, celestialRows.celestial.y, celestialRows.celestial.z, celestialRows.celestial.w };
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
			pass(_ambientCS.get(), { _transmittance->srv.get(), _multiScattering->srv.get(), _skyViewSRV.get() }, 3, _ambient->uav.get(), 1, 1, 1);
			_ambientValid = true;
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
		ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
		context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &sampler);
		_brightSources->Update(context, _celestialSources, views, delta);
		const ConsumerViews none;
		context->CSSetShaderResources(cs::render::kAtmosphereSkySlot.first, 4, none.sky.data());
		context->CSSetShaderResources(cs::render::kAtmosphereFroxelSlot.first, 2, none.froxel.data());
		context->CSSetShaderResources(cs::render::kAtmosphereCloudSlot.first, 2, none.clouds.data());
		ID3D11SamplerState* noSampler = nullptr;
		context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &noSampler);
	}
}
