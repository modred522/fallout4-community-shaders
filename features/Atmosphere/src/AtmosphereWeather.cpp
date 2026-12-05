// Sky & Atmosphere: the weather bridge, what one frame's weather, time and camera give the sky, fog and clouds.

#include "Atmosphere.h"
#include "AtmosphereInternal.h"

#include "CloudShadows.h"
#include "Log.h"
#include "Render/Engine.h"
#include "Render/FrameBuffer.h"
#include "SkySync.h"
#include "World/Moon.h"
#include "World/Sky.h"
#include "World/Weather/Classify.h"
#include "World/Weather/Core.h"

#include "RE/T/TES.h"
#include "RE/T/TESObjectCELL.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <mutex>
#include <optional>
#include <string>

namespace cs::features
{
	using namespace atmosphere::detail;

	namespace
	{
		auto* L = cs::log::Get("cs.feature.atmosphere");
		namespace at = atmosphere;

		// Distance (world units) at which the weather's fog reaches half its density for a haze multiplier of 1 without
		// HazeFromClearSky. NAC keeps the fog far distance at 600000 for every weather and sets density through the fog power
		// (clear 0.32, overcast 0.28, rain 0.19, fog 0.08), so the half distance is the visibility measure; NAC clear gives
		// about 70000. The base game's clear sky reaches half by 37000, so against this it took 1.9 times the aerosol.
		constexpr float kReferenceFogHalf = 70000.0f;
		// Sky radiance the game's ambient implies: an up-facing surface's ambient color equals the sky's cosine-weighted
		// irradiance over pi, and FO4 radiance carries pi (no 1/pi in its lights), so the sky's mean radiance is about pi
		// times that color, of which the sky (not the bounce) supplies about this share; 0.65 matches the stock sky at a
		// clear NAC noon with exposure locked (2026-11-29).
		constexpr float kAmbientSkyShare = 0.65f;
		// The full moon's illuminance over the sun's (about 0.25 lux against 100000 at the ground).
		constexpr float kFullMoonShare = 1.0f / 400000.0f;

		// A phase's share of the full moon's light: Allen's lunar phase law, -2.5 log10 = 0.026 a + 4e-9 a^4 for a phase
		// angle a in degrees, 45 a step from full (the half moon gives about a tenth, a crescent about a hundredth).
		float MoonPhaseShare(RE::Moon::Phase a_phase)
		{
			const int step = static_cast<int>(a_phase);
			const float angle = 45.0f * static_cast<float>((std::min)(step, 8 - step));
			return std::pow(10.0f, -0.4f * (0.026f * angle + 4e-9f * angle * angle * angle * angle));
		}

		// Distance at which the weather's fog (FNAM: near, far, power for day and night) reaches half: fog grows as
		// ((d - near) / (far - near))^power. Day or night by the sun's height.
		float FogHalfDistance(const RE::TESWeather* a_weather, float a_day)
		{
			if (!a_weather)
				return 0.0f;
			const float day = cs::weather::classify::FogHalfDistance(a_weather->fogData[0], a_weather->fogData[1], a_weather->fogData[4]);
			const float night = cs::weather::classify::FogHalfDistance(a_weather->fogData[2], a_weather->fogData[3], a_weather->fogData[5]);
			return std::lerp(night, day, a_day);
		}

		// The fog half distance a weather's haze is measured against at the same time of day: the climate's clear-sky
		// reference's (HazeFromClearSky; the reference the sun calibration uses), else NAC's clear sky's; 0 without a
		// reference.
		float ClearFogHalf(bool a_fromClearSky, const RE::TESClimate* a_climate, float a_day)
		{
			return a_fromClearSky ? FogHalfDistance(cs::weather::ClearReference(a_climate), a_day) : kReferenceFogHalf;
		}

		// The aerosol multiplier of a fog reaching half at a_half where the clear sky's reaches it at a_clear: 1 as hazy as
		// the clear sky, more for a nearer fog, within 0.75 to 8; 1 without either.
		float HazeFor(float a_half, float a_clear)
		{
			return a_half > 0.0f && a_clear > 0.0f ? std::clamp(a_clear / a_half, 0.75f, 8.0f) : 1.0f;
		}

		// The stock fog min(((d - near) / (far - near))^power, max) as a medium: a uniform extinction sigma (per km) plus a
		// veil, a thin layer of optical depth `veil` between near and near + width (VeilWidth) in front of the camera,
		// fitted in least squares over log-spaced distances between a_from and a_to (world units). Low powers are an
		// immediate veil that then grows slowly (NAC's fog weather: power 0.08 is 60 percent at 30 m and 92 at 3 km); a
		// lone exponential either misses the veil or walls off everything past 250 m. Powers of 1 and up fit no veil.
		struct FogFit
		{
			float sigma = 0.0f;
			float veil = 0.0f;
		};

		float VeilWidth(float a_near, float a_from) { return (std::max)(a_near, a_from); }

		FogFit FitFog(float a_near, float a_far, float a_power, float a_max, float a_from, float a_to)
		{
			constexpr int kSamples = 12;
			std::array<float, kSamples> distance{}, target{}, ramp{};
			const float width = VeilWidth(a_near, a_from);
			for (int i = 0; i < kSamples; ++i) {
				distance[i] = a_from * std::pow(a_to / a_from, i / (kSamples - 1.0f));
				const float x = std::clamp((distance[i] - a_near) / (std::max)(a_far - a_near, 1.0f), 0.0f, 1.0f);
				target[i] = (std::min)(std::pow(x, a_power), a_max);
				ramp[i] = std::clamp((distance[i] - a_near) / width, 0.0f, 1.0f);
			}
			const auto error = [&](float a_logSigma, float a_veil) {
				const float sigma = std::exp(a_logSigma);
				float sum = 0.0f;
				for (int i = 0; i < kSamples; ++i) {
					const float fog = (std::min)(1.0f - std::exp(-a_veil * ramp[i] - sigma * distance[i] * kUnitsToKm), a_max);
					sum += (fog - target[i]) * (fog - target[i]);
				}
				return sum;
			};
			FogFit best;
			float bestError = (std::numeric_limits<float>::max)();
			for (int v = 0; v <= 60; ++v) {
				const float veil = 0.05f * v;
				float low = std::log(1e-4f), high = std::log(1e3f);
				for (int step = 0; step < 40; ++step) {
					const float a = low + (high - low) * 0.381966f, b = low + (high - low) * 0.618034f;
					if (error(a, veil) < error(b, veil))
						high = b;
					else
						low = a;
				}
				const float logSigma = 0.5f * (low + high);
				if (const float e = error(logSigma, veil); e < bestError) {
					bestError = e;
					best = { std::exp(logSigma), veil };
				}
			}
			return best;
		}

		// The fit runs once per distinct fog (a weather's day and night values are fitted apart and blended).
		FogFit CachedFogFit(float a_near, float a_far, float a_power, float a_max, float a_from, float a_to)
		{
			struct Entry
			{
				std::array<float, 6> key{};
				FogFit fit;
			};
			static std::mutex mutex;
			static std::array<Entry, 16> cache{};
			static std::size_t used = 0, next = 0;
			const std::array<float, 6> key{ a_near, a_far, a_power, a_max, a_from, a_to };
			std::scoped_lock lock(mutex);
			for (std::size_t i = 0; i < used; ++i)
				if (cache[i].key == key)
					return cache[i].fit;
			const FogFit fit = FitFog(a_near, a_far, a_power, a_max, a_from, a_to);
			cache[next] = { key, fit };
			next = (next + 1) % cache.size();
			used = (std::min)(used + 1, cache.size());
			return fit;
		}

		// The weather's FO4 fog as an exponential height fog: extinction and near veil fitted to the stock curve over 30 m
		// to 3 km (FitFog). The height profile comes from the near height mid and range
		// and the high density scale (fog at height relative to low), the cap from the maximum opacity.
		struct FogShape
		{
			float sigma = 0.0f;      // per km
			float veil = 0.0f;       // optical depth
			float veilStart = 0.0f;  // world units
			float veilWidth = 1.0f;  // world units
			float floor = 1.0f;
			float base = 0.0f;    // world units
			float height = 1.0f;  // world units
			float maxOpacity = 1.0f;
			float farDistance = 0.0f;  // world units
		};

		FogShape Lerp(const FogShape& a_from, const FogShape& a_to, float a_t)
		{
			return { std::lerp(a_from.sigma, a_to.sigma, a_t), std::lerp(a_from.veil, a_to.veil, a_t), std::lerp(a_from.veilStart, a_to.veilStart, a_t),
				std::lerp(a_from.veilWidth, a_to.veilWidth, a_t), std::lerp(a_from.floor, a_to.floor, a_t), std::lerp(a_from.base, a_to.base, a_t),
				std::lerp(a_from.height, a_to.height, a_t), std::lerp(a_from.maxOpacity, a_to.maxOpacity, a_t), std::lerp(a_from.farDistance, a_to.farDistance, a_t) };
		}

		// The day or night fog of a weather's FNAM (near, far for day and night; power, max; height and density pairs).
		FogShape WeatherFogAt(const float* a_fog, bool a_night)
		{
			FogShape shape;
			const int n = a_night ? 1 : 0;
			const float nearDistance = a_fog[0 + 2 * n];
			const float farDistance = (std::max)(a_fog[1 + 2 * n], nearDistance + 1.0f);
			const float power = (std::max)(a_fog[4 + n], 0.01f);
			shape.maxOpacity = std::clamp(a_fog[6 + n], 0.05f, 1.0f);
			constexpr float kFrom = 2100.0f, kTo = 210000.0f;
			const FogFit fit = CachedFogFit(nearDistance, farDistance, power, shape.maxOpacity, kFrom, kTo);
			shape.sigma = fit.sigma;
			shape.veil = fit.veil;
			shape.veilStart = nearDistance;
			shape.veilWidth = VeilWidth(nearDistance, kFrom);
			shape.base = a_fog[8 + 2 * n];
			shape.height = (std::max)(a_fog[9 + 2 * n] / 3.0f, 1.0f);
			shape.floor = std::clamp(a_fog[12 + n], 0.0f, 1.0f);
			shape.farDistance = farDistance;
			return shape;
		}

		FogShape WeatherFog(const RE::TESWeather* a_weather, float a_day)
		{
			if (!a_weather)
				return {};
			return Lerp(WeatherFogAt(a_weather->fogData, true), WeatherFogAt(a_weather->fogData, false), a_day);
		}

		// An interior's fog (its XCLL, or its lighting template's when the cell has none) as the same height fog.
		const RE::INTERIOR_DATA* InteriorLighting(const RE::TESObjectCELL& a_cell)
		{
			// cellData is a union: an exterior cell holds EXTERIOR_DATA there (engine::IsInterior() is also true outdoors
			// in worldspaces without a sky).
			if (!a_cell.IsInterior())
				return nullptr;
			const auto* data = a_cell.cellData.interior;
			if ((!data || data->fogFar <= data->fogNear) && a_cell.lightingTemplate)
				data = &a_cell.lightingTemplate->data;
			return data;
		}

		FogShape InteriorFog(const RE::INTERIOR_DATA& a_data, DirectX::XMFLOAT3& a_color)
		{
			FogShape shape;
			const float nearDistance = a_data.fogNear;
			const float farDistance = (std::max)(a_data.fogFar, nearDistance + 1.0f);
			const float power = (std::max)(a_data.fogPower, 0.01f);
			shape.maxOpacity = std::clamp(a_data.fogClamp > 0.0f ? a_data.fogClamp : 1.0f, 0.05f, 1.0f);
			// Interiors are seen from 1 m to 60 m.
			constexpr float kFrom = 70.0f, kTo = 4200.0f;
			const FogFit fit = CachedFogFit(nearDistance, farDistance, power, shape.maxOpacity, kFrom, kTo);
			shape.sigma = fit.sigma;
			shape.veil = fit.veil;
			shape.veilStart = nearDistance;
			shape.veilWidth = VeilWidth(nearDistance, kFrom);
			shape.base = a_data.fogHeightMid;
			shape.height = (std::max)(a_data.fogHeightRange / 3.0f, 1.0f);
			shape.floor = a_data.fogHeightRange > 0.0f ? std::clamp(a_data.fogHighDensityScale, 0.0f, 1.0f) : 1.0f;
			shape.farDistance = farDistance;
			const auto unpack = [](std::uint32_t a_rgba, float a_scale) {
				return DirectX::XMFLOAT3{ (a_rgba & 0xFF) / 255.0f * a_scale, ((a_rgba >> 8) & 0xFF) / 255.0f * a_scale, ((a_rgba >> 16) & 0xFF) / 255.0f * a_scale };
			};
			const auto nearColor = unpack(a_data.fogColorNear, a_data.fogNearColorScale > 0.0f ? a_data.fogNearColorScale : 1.0f);
			const auto farColor = unpack(a_data.fogColorFar, a_data.fogFarColorScale > 0.0f ? a_data.fogFarColorScale : 1.0f);
			a_color = { 0.5f * (nearColor.x + farColor.x), 0.5f * (nearColor.y + farColor.y), 0.5f * (nearColor.z + farColor.z) };
			return shape;
		}

		void Normalize(DirectX::XMFLOAT3& a_v)
		{
			const float length = std::sqrt(Dot(a_v, a_v));
			if (length > 1e-6f) {
				a_v.x /= length;
				a_v.y /= length;
				a_v.z /= length;
			}
		}
	}

	// FixedSunCalibration (W2.5 step 2): the sky's sun above the atmosphere is white and its illuminance one value per
	// climate, the clear-sky reference's day sunlight as the deferred sun pass takes it (its record's color as light times
	// the day imagespace's HDR sunlight scale; the light's dimmer is 1) over this model's transmittance at the climate's
	// noon sun, from sea level through the reference's own haze, so at noon on a clear day the sky's sun is the game's.
	// The weather enters as a grey factor, its day sunlight over the reference's, at most 1 (clouds and fog only take light
	// away), standing in for its clouds until the cloud decks (W3); SunFromClearSky leaves it at 1. Only directions, scales
	// and greys come from the game, never its colors: UE's SkyAtmosphere and upstream Physical Sky also keep the sun above
	// the atmosphere fixed and light the ground through the transmittance.
	Atmosphere::FixedSunReading Atmosphere::ReadFixedSun() const
	{
		FixedSunReading reading;
		const auto daylight = cs::weather::Current().daylight;
		const auto* sky = RE::Sky::GetSingleton();
		if (!sky || !sky->currentClimate || !daylight.clear || !(daylight.clearDaySunlight > 0.0f))
			return reading;
		reading.reference = daylight.clear;
		reading.noonZ = SkySync::GetSingleton()->GetNoonSunHeight(engine::climate::GetTiming(*sky->currentClimate));
		// The reference's own haze as the sky gives it (UpdateInputs): 1 with HazeFromClearSky, which measures it against itself.
		const float clearHaze = HazeFor(FogHalfDistance(daylight.clear, 1.0f), ClearFogHalf(_settings.hazeFromClearSky, sky->currentClimate, 1.0f));
		const float haze = _settings.haze * (_settings.weatherHaze ? clearHaze : 1.0f);
		const float transmittance = TransmittanceLuminance(0.0f, (std::max)(reading.noonZ, 0.08f), MakeMedium(haze, _settings.ozone, _settings.groundAlbedo));
		reading.top = daylight.clearDaySunlight / (std::max)(transmittance, 0.05f);
		const float ratio = daylight.DayRatio();
		reading.factor = _settings.sunFromClearSky || !(ratio > 0.0f) ? 1.0f : (std::min)(ratio, 1.0f);
		reading.illuminance = reading.top * reading.factor;
		reading.valid = std::isfinite(reading.illuminance) && reading.illuminance > 0.0f;
		return reading;
	}

	void Atmosphere::ReleaseGroundSun() noexcept
	{
		SkySync::GetSingleton()->SetSunlightAdjust({});
		CloudShadows::GetSingleton()->RequestOpacity(0.0f, 0.0f);
		_cloudOcclusionFresh = true;
	}

	void Atmosphere::UpdateInputs()
	{
		const float delta = [] {
			const auto* timer = RE::BSTimer::GetSingleton();
			return timer ? (std::max)(timer->realTimeDelta, 0.0f) : 0.0f;
		}();

		if (const auto camera = cs::engine::GetCapturedWorldCameraRecord()) {
			_inputs.cameraZKm = cs::engine::CameraWorldOrigin(*camera).z * kUnitsToKm;
			_inputs.cameraAltitudeKm = (std::max)(_inputs.cameraZKm, 0.002f);
		}

		// The drawn sun disc; the light's direction when the disc is unavailable.
		float lx = 0.0f, ly = 0.0f, lz = -1.0f;
		const bool haveLight = cs::engine::TryGetSunDirectionWS(lx, ly, lz);
		const DirectX::XMFLOAT3 toLight{ -lx, -ly, -lz };
		_inputs.lightZ = toLight.z;
		DirectX::XMFLOAT3 sun{};
		if (cs::engine::TryGetSunDiscDirectionWS(sun.x, sun.y, sun.z))
			_inputs.sunDir = sun;
		else if (haveLight)
			_inputs.sunDir = toLight;
		_inputs.sunFade = cs::engine::GetSunGlare().intensity;
		// Test tooling reads these (SkinTests/survey.py aims its views by them): the heading that faces the sun or the
		// moon (0 north, 90 east) and its elevation, logged when either moves by more than 2 degrees.
		const auto logHeading = [](const char* a_body, const DirectX::XMFLOAT3& a_dir, float& a_heading, float& a_elevation) {
			constexpr float kDegrees = 57.2957795f;
			const float heading = std::fmod(std::atan2(a_dir.x, a_dir.y) * kDegrees + 360.0f, 360.0f);
			const float elevation = std::asin(std::clamp(a_dir.z, -1.0f, 1.0f)) * kDegrees;
			if (std::abs(heading - a_heading) > 2.0f || std::abs(elevation - a_elevation) > 2.0f) {
				a_heading = heading;
				a_elevation = elevation;
				L->info("Sky & Atmosphere: {} heading {:.1f} elevation {:.1f}", a_body, heading, elevation);
			}
		};
		logHeading("sun", _inputs.sunDir, _loggedSunHeading, _loggedSunElevation);

		_inputs.moonVisible = false;
		_inputs.moonFade = 0.0f;
		_inputs.moonRadius = 0.0f;
		if (const auto* sky = RE::Sky::GetSingleton()) {
			const RE::Moon* moon = sky->masser ? sky->masser : sky->secunda;
			if (moon && moon->root && !moon->root->GetAppCulled()) {
				const auto dir = cs::engine::moon::GetDirection(*moon);
				_inputs.moonDir = { dir.x, dir.y, dir.z };
				Normalize(_inputs.moonDir);
				_inputs.moonVisible = true;
				_inputs.moonFade = cs::engine::moon::GetFade(*moon);
				if (const auto camera = cs::engine::GetCapturedWorldCameraRecord()) {
					const auto origin = cs::engine::CameraWorldOrigin(*camera);
					_inputs.moonRadius = cs::engine::moon::GetDiscRadius(*moon, { origin.x, origin.y, origin.z });
				}
				if (std::abs(_inputs.moonRadius - _loggedMoonRadius) > 0.05f * _loggedMoonRadius) {
					_loggedMoonRadius = _inputs.moonRadius;
					L->info("Sky & Atmosphere: moon disc radius {:.2f} degrees", _inputs.moonRadius * 57.2957795f);
				}
				logHeading("moon", _inputs.moonDir, _loggedMoonHeading, _loggedMoonElevation);
			}
			// The weather core: this frame's weather, the one its transition comes from (held to the transition's end, which
			// the engine's lastWeather is not) and their traits and templates.
			const auto moment = cs::weather::Current();
			const auto* currentWeather = moment.current;
			const auto* previousWeather = moment.previous;
			const float pct = moment.pct;
			const auto currentTraits = cs::weather::TraitsOf(currentWeather);
			const auto previousTraits = cs::weather::TraitsOf(previousWeather);
			// Haze from the weather's fog distance, blended through weather transitions.
			const float day = std::clamp((_inputs.sunDir.z + 0.1f) / 0.2f, 0.0f, 1.0f);
			const float current = FogHalfDistance(currentWeather, day);
			const float last = FogHalfDistance(previousWeather, day);
			_inputs.fogFar = previousWeather && last > 0.0f ? std::lerp(last, current, pct) : current;
			_inputs.weatherHaze = HazeFor(_inputs.fogFar, ClearFogHalf(_settings.hazeFromClearSky, sky->currentClimate, day));
			const FogShape currentFog = WeatherFog(currentWeather, day);
			_inputs.weatherID = currentWeather ? currentWeather->GetFormID() : 0;
			const FogShape fog = previousWeather ? Lerp(WeatherFog(previousWeather, day), currentFog, pct) : currentFog;
			_inputs.fogSigma = fog.sigma;
			_inputs.fogVeil = fog.veil;
			_inputs.fogVeilStart = fog.veilStart * kUnitsToKm;
			_inputs.fogVeilWidth = fog.veilWidth * kUnitsToKm;
			_inputs.fogFloor = fog.floor;
			_inputs.fogBase = fog.base * kUnitsToKm;
			_inputs.fogInverseHeight = 1.0f / (std::max)(fog.height * kUnitsToKm, 1e-4f);
			_inputs.fogMaxOpacity = fog.maxOpacity;
			_inputs.fogSkyDistance = fog.farDistance * kUnitsToKm;
			// The authored fog color (FO4 radiance of fully fogged pixels), for weathers that keep their authored sky.
			if (const auto* weather = currentWeather) {
				_fogScaleLog = { weather->fogColorScales[0][1], weather->fogColorScales[0][3], weather->fogColorScales[1][1], weather->fogColorScales[1][3] };
			}
			const auto& fogNear = sky->skyColor[RE::TESWeather::kFogNear];
			const auto& fogFar = sky->skyColor[RE::TESWeather::kFogFar];
			_inputs.authoredFog = { 0.5f * (fogNear.r + fogFar.r), 0.5f * (fogNear.g + fogFar.g), 0.5f * (fogNear.b + fogFar.b) };
			// Interiors: the cell's fog, lit by its own lights only.
			if (_inputs.interior) {
				// The interior being drawn (the player's cell only as a fallback).
				const auto* tes = RE::TES::GetSingleton();
				const auto* player = RE::PlayerCharacter::GetSingleton();
				const auto* cell = tes ? tes->interiorCell : nullptr;
				if (!cell && player)
					cell = player->parentCell;
				const auto* lighting = cell ? InteriorLighting(*cell) : nullptr;
				if (lighting) {
					DirectX::XMFLOAT3 color{};
					const FogShape interiorFog = InteriorFog(*lighting, color);
					_inputs.fogSigma = interiorFog.sigma * _settings.interiorFogDensity;
					_inputs.fogVeil = interiorFog.veil * _settings.interiorFogDensity;
					_inputs.fogVeilStart = interiorFog.veilStart * kUnitsToKm;
					_inputs.fogVeilWidth = interiorFog.veilWidth * kUnitsToKm;
					_inputs.fogFloor = interiorFog.floor;
					_inputs.fogBase = interiorFog.base * kUnitsToKm;
					_inputs.fogInverseHeight = 1.0f / (std::max)(interiorFog.height * kUnitsToKm, 1e-4f);
					_inputs.fogMaxOpacity = interiorFog.maxOpacity;
					_inputs.fogSkyDistance = 0.0f;
					_inputs.authoredFog = color;
				} else {
					_inputs.fogSigma = 0.0f;
					_inputs.fogVeil = 0.0f;
				}
			}
			_inputs.ambientSkyLuminance = kPi * kAmbientSkyShare * _ambientUp.load(std::memory_order_relaxed);
			_inputs.skySaturation = moment.skySaturation;
			// The volumetric clouds and photo layers by the weather core's description (Weather/*.toml; the record's flags
			// pick a template for a weather no pack lists), with your edits, blended through the transition: the low slot
			// by its form, the middle slot's altocumulus, the high slot's cirrus.
			{
				const auto description = cs::weather::CurrentDescription();
				_inputs.cloudCoverage = description.lowCoverage;
				_inputs.cloudType = description.lowForm;
				_inputs.cloudAltocumulus = cs::weather::AltocumulusShare(description);
				_inputs.cloudCirrus = cs::weather::CirrusShare(description);
				_inputs.cloudBase = description.lowBase;
				_inputs.cloudThickness = description.lowThickness;
				_inputs.cloudDensity = description.lowDensity;
				_inputs.cloudTemplate = currentTraits ? currentTraits->resolved.templateName : std::string{};
				_inputs.cloudLastTemplate = previousTraits ? previousTraits->resolved.templateName : _inputs.cloudTemplate;
			}
			// A weather's value, blended through the transition.
			const auto throughTransition = [&](const auto& a_of) {
				return previousTraits ? std::lerp(a_of(previousTraits), a_of(currentTraits), pct) : a_of(currentTraits);
			};
			// Weathers that keep their own 2D layers (the description's AuthoredSky), tinted ones (radiation fog and storms,
			// dust), fog weathers (their daytime fog, classify::Foggy), and rain and snow unless the clouds draw in them
			// (CloudPrecipitation) keep their authored skies and 2D layers.
			const auto cloudSuppress = [this](const cs::weather::TraitsPtr& a_traits) {
				if (!a_traits)
					return 0.0f;
				const float keep = cs::weather::DescriptionOf(*a_traits).authoredSky;
				const bool precipitation = (a_traits->flags & (cs::weather::flags::kRainy | cs::weather::flags::kSnow)) != 0;
				return (std::max)({ keep, precipitation && !_settings.cloudPrecipitation ? 1.0f : 0.0f, a_traits->tinted, a_traits->foggy });
			};
			_inputs.cloudSuppress = throughTransition(cloudSuppress);
			// The authored sky's share: WeatherSkyBlend's of covered weathers and grey skies (switch 1 at 0 frees them), all
			// of a tinted one's (radiation storms, dust: no physical sky stands in for them).
			const float coveredShare = _settings.weatherSkyBlend;
			const auto authoredWeather = [coveredShare](const cs::weather::TraitsPtr& a_traits) {
				return a_traits ? (std::max)(a_traits->covered * coveredShare, a_traits->tinted) : 0.0f;
			};
			_inputs.weatherSkyBlend = (std::max)(throughTransition(authoredWeather), (1.0f - SmoothStep(0.15f, 0.35f, _inputs.skySaturation)) * coveredShare);
			// The part of it that keeps its colours whatever CoveredSkyGrey says: the tinted weathers'.
			_inputs.tintedSkyBlend = throughTransition([](const cs::weather::TraitsPtr& a_traits) { return a_traits ? a_traits->tinted : 0.0f; });
			// Interiors take their cell's fog color whatever the weather outside.
			if (_inputs.interior) {
				_inputs.weatherSkyBlend = 1.0f;
				_inputs.tintedSkyBlend = 1.0f;
			}
			_inputs.gameHour = sky->currentGameHour;
			// The climate's sunrise and sunset windows (10-minute units) are where the game lights dawn and dusk; they
			// map onto civil twilight and sunrise, -6 to +6 degrees, and the sky's sun is raised to that, never lowered.
			if (const auto* climate = sky->currentClimate) {
				_inputs.sunriseBegin = climate->sunriseBegin / 6.0f;
				_inputs.sunriseEnd = (std::max)(climate->sunriseEnd / 6.0f, _inputs.sunriseBegin + 0.25f);
				_inputs.sunsetBegin = climate->sunsetBegin / 6.0f;
				_inputs.sunsetEnd = (std::max)(climate->sunsetEnd / 6.0f, _inputs.sunsetBegin + 0.25f);
			}
			constexpr float kSix = 6.0f * kPi / 180.0f;
			const float hour = _inputs.gameHour;
			const bool morning = hour < (_inputs.sunriseEnd + _inputs.sunsetBegin) * 0.5f;
			const float progress = morning ? (hour - _inputs.sunriseBegin) / (_inputs.sunriseEnd - _inputs.sunriseBegin) : (_inputs.sunsetEnd - hour) / (_inputs.sunsetEnd - _inputs.sunsetBegin);
			// Outside the window the target keeps falling at the same rate, to -18 degrees (night) a window before sunrise's and
			// after sunset's, however deep the disc: the game lights the long windows (17:00 to 21:00) to their end.
			const float target = -kSix + 2.0f * kSix * std::clamp(progress, -1.0f, 1.0f);
			const float elevation = std::asin(std::clamp(_inputs.sunDir.z, -1.0f, 1.0f));
			_inputs.twilightLift = (std::max)(target - elevation, 0.0f);
			// The sky's sun no higher than the disc while it is up, and than the horizon while it is down. The engine puts the
			// disc on the horizon before the sunrise window's middle and after the sunset window's (half fSunAlphaTransTime,
			// Sky Sync's GetSunHorizonHours), where the target crosses 0, so this binds only where a short window's target
			// climbs faster than the disc.
			_inputs.twilightLift = (std::min)(_inputs.twilightLift, (std::max)(-elevation, 0.0f));
		}

		// Calibration of the sky's sun above the atmosphere. FixedSunCalibration: once per climate from the records
		// (ReadFixedSun); while it cannot be read, the last value stays, and before there is one it is measured. Otherwise
		// the game's directional light divided by this model's transmittance gives the illuminance above the atmosphere, so
		// the sky's brightness follows the weather's sunlight. The moonlight is measured either way.
		_inputs.groundSunGain = SkySync::GetSingleton()->AppliedSunlightGain();
		// The climate's sun is read once, for both that use it.
		_fixedSun = _settings.fixedSunCalibration || _settings.moonFromSun ? ReadFixedSun() : FixedSunReading{};
		if (_settings.fixedSunCalibration && _fixedSun.valid)
			_inputs.sunIlluminance = _fixedSun.illuminance;
		// MoonFromSun: the moon above the atmosphere from the same climate's sun, the weather's grey included, so nothing
		// depends on the hour or a load: the real full moon's share times its phase's and the exposure.
		_inputs.moonFromSun = 0.0f;
		if (const auto* sky = _settings.moonFromSun && _fixedSun.valid ? RE::Sky::GetSingleton() : nullptr)
			_inputs.moonFromSun = _fixedSun.illuminance * kFullMoonShare * MoonPhaseShare(cs::engine::moon::GetPhase(*sky)) * std::exp2(_settings.moonExposure);
		const bool measureSun = !_settings.fixedSunCalibration || (!_fixedSun.valid && !(_inputs.sunIlluminance > 0.0f));
		DirectX::XMFLOAT3 color{};
		if (haveLight && cs::engine::TryGetSunLightColor(color)) {
			const float luminance = Luminance(color.x, color.y, color.z);
			const float haze = _settings.haze * (_settings.weatherHaze ? _inputs.weatherHaze : 1.0f);
			const Medium medium = MakeMedium(haze, _settings.ozone, _settings.groundAlbedo);
			const float blend = _inputs.sunIlluminance > 0.0f && _snapFrames == 0 ? 1.0f - std::exp(-delta / 1.0f) : 1.0f;
			const bool lightIsSun = Dot(toLight, _inputs.sunDir) > 0.995f && _inputs.sunDir.z > 0.08f;
			if (lightIsSun && measureSun) {
				// SunFromClearSky: the clear sky's sunlight at the same time of day in place of this weather's (the same in the
				// reference weather), as light (pow 2.2). Sky Sync's dimming and the light's own scale stay in, as they scale
				// both alike.
				// CloudLitSun's gain on the light is the ground's under the clouds, not the sun's above the atmosphere.
				float sunLuminance = luminance / (std::max)(_inputs.groundSunGain, 1e-3f);
				if (_settings.sunFromClearSky) {
					if (const float ratio = cs::weather::Current().daylight.LinearRatio(); ratio > 1e-4f)
						sunLuminance /= ratio;
				}
				const float transmittance = TransmittanceLuminance(_inputs.cameraAltitudeKm, _inputs.sunDir.z, medium);
				const float measured = sunLuminance / (std::max)(transmittance, 0.05f);
				_inputs.sunIlluminance = std::lerp(_inputs.sunIlluminance, measured, _inputs.sunIlluminance > 0.0f ? blend : 1.0f);
			} else if (!lightIsSun && _inputs.moonVisible && Dot(toLight, _inputs.moonDir) > 0.995f && _inputs.moonDir.z > 0.08f) {
				const float transmittance = TransmittanceLuminance(_inputs.cameraAltitudeKm, _inputs.moonDir.z, medium);
				const float measured = luminance / (std::max)(transmittance, 0.05f);
				const float moonBlend = _inputs.moonIlluminance > 0.0f && _snapFrames == 0 ? 1.0f - std::exp(-delta / 1.0f) : 1.0f;
				_inputs.moonIlluminance = std::lerp(_inputs.moonIlluminance, measured, moonBlend);
			}
		}

		// GroundSunTint (W2 七.2 item 3b): the ground's sunlight toward the hue of this model's sun at the camera, its color
		// above the atmosphere through the transmittance to it; Sky Sync keeps the light's luminance.
		SkySync::SunlightAdjust groundSun;
		if (_settings.groundSunTint > 0.0f && !_inputs.interior && _inputs.sunDir.z > 0.0f) {
			const float haze = _settings.haze * (_settings.weatherHaze ? _inputs.weatherHaze : 1.0f);
			const auto transmittance = TransmittanceRgb(_inputs.cameraAltitudeKm, _inputs.sunDir.z, MakeMedium(haze, _settings.ozone, _settings.groundAlbedo));
			const float r = _inputs.sunColor.x * transmittance[0];
			const float g = _inputs.sunColor.y * transmittance[1];
			const float b = _inputs.sunColor.z * transmittance[2];
			if (const float y = Luminance(r, g, b); y > 1e-6f) {
				groundSun.hue = RE::NiColor{ r / y, g / y, b / y };
				groundSun.hueShare = (std::min)(_settings.groundSunTint, 1.0f);
			}
		}

		// CloudLitSun (W2 七.2 item 3c): the ground's sun is the clear sky's through the clouds overhead, its mean the
		// weather's: today the weather's dimmed sunlight is shadowed again at the weather's opacity. From Cloud Shadows'
		// occlusion around the camera (its mean and the mean of its square, read back from the GPU): a broken field (all or
		// nothing) casts its full shadow, an even cover none (an even shadow only dims, which the weather's sunlight already
		// does), the contrast between; the light rises so its mean under that shadow moves from today's toward the weather's
		// own by the share, never above the clear sky's sun at this hour, nor dimmed. It fades out toward the horizon, where
		// the shadow lookups end.
		auto* shadows = CloudShadows::GetSingleton();
		float cloudLitShare = 0.0f;
		const float occlusionRead = _cloudOcclusionRead.load(std::memory_order_relaxed);
		if (occlusionRead >= 0.0f && _settings.cloudLitSun > 0.0f && !_inputs.interior && shadows->IsEnabled() && SkySync::GetSingleton()->IsEnabled()) {
			const float squareRead = _cloudOcclusionSquareRead.load(std::memory_order_relaxed);
			const float blend = _cloudOcclusionFresh || _snapFrames > 0 ? 1.0f : 1.0f - std::exp(-delta / 2.0f);
			_cloudOcclusion = std::lerp(_cloudOcclusion, occlusionRead, blend);
			_cloudOcclusionSquare = std::lerp(_cloudOcclusionSquare, squareRead, blend);
			_cloudOcclusionFresh = false;
			cloudLitShare = (std::min)(_settings.cloudLitSun, 1.0f) * SmoothStep(0.02f, 0.08f, _inputs.sunDir.z);
		} else {
			_cloudOcclusionFresh = true;
		}
		_inputs.groundSunScale = 1.0f;
		_cloudLitOpacity = 0.0f;
		if (cloudLitShare > 0.0f) {
			const float occlusion = _cloudOcclusion;
			const float spread = occlusion * (1.0f - occlusion);  // the variance of an all-or-nothing field of this mean
			_cloudContrast = spread > 1e-4f ? std::clamp((_cloudOcclusionSquare - occlusion * occlusion) / spread, 0.0f, 1.0f) : 0.0f;
			_cloudLitOpacity = _cloudContrast;
			const float weatherOpacity = shadows->GetWeatherOpacity();
			const float todayMean = 1.0f - occlusion * weatherOpacity;
			const float mean = 1.0f - occlusion * std::lerp(weatherOpacity, _cloudLitOpacity, cloudLitShare);
			const float ratio = cs::weather::Current().daylight.LinearRatio();  // this weather's sunlight over the clear sky's
			const float limit = ratio > 1e-4f ? (std::max)(1.0f / ratio, 1.0f) : 1.0f;
			_inputs.groundSunScale = std::clamp(std::lerp(todayMean, 1.0f, cloudLitShare) / (std::max)(mean, 1e-3f), 1.0f, limit);
		}
		groundSun.scale = _inputs.groundSunScale;
		shadows->RequestOpacity(_cloudLitOpacity, cloudLitShare);
		SkySync::GetSingleton()->SetSunlightAdjust(groundSun);
	}
}
