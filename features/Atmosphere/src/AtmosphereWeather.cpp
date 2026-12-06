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
#include "World/Weather/FogFit.h"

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

		// The weather's fog curve as a medium: cs::weather::fog (World/Weather/FogFit.h) fits it, the weather core's own.
		namespace fogfit = cs::weather::fog;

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
			const auto fit = fogfit::CachedFit(nearDistance, farDistance, power, shape.maxOpacity, kFrom, kTo);
			shape.sigma = fit.sigma;
			shape.veil = fit.veil;
			shape.veilStart = nearDistance;
			shape.veilWidth = fogfit::VeilWidth(nearDistance, kFrom);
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
			const auto fit = fogfit::CachedFit(nearDistance, farDistance, power, shape.maxOpacity, kFrom, kTo);
			shape.sigma = fit.sigma;
			shape.veil = fit.veil;
			shape.veilStart = nearDistance;
			shape.veilWidth = fogfit::VeilWidth(nearDistance, kFrom);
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

	// The sky's sun (W2.5 step 2; the only calibration since W3.1): above the atmosphere it is white and its illuminance one
	// value per climate, the clear-sky reference's day sunlight as the deferred sun pass takes it (its record's color as
	// light times the day imagespace's HDR sunlight scale; the light's dimmer is 1) over this model's transmittance at the
	// climate's noon sun, from sea level through the reference's own haze, so at noon on a clear day the sky's sun is the
	// game's. The weather enters as a grey factor, its day sunlight over the reference's, at most 1 (clouds and fog only take
	// light away), standing in for its clouds until the cloud decks (W3); SunFromClearSky leaves it at 1, and so does
	// CloudDeckSky, whose deck takes the light away instead (with both the same clouds dimmed the sun twice). Only directions,
	// scales and greys come from the game, never its colors: UE's SkyAtmosphere and upstream Physical Sky also keep the sun
	// above the atmosphere fixed and light the ground through the transmittance.
	Atmosphere::FixedSunReading Atmosphere::ReadFixedSun() const
	{
		FixedSunReading reading;
		const auto daylight = cs::weather::Current().daylight;
		const auto* sky = RE::Sky::GetSingleton();
		if (!sky || !sky->currentClimate || !daylight.clear || !(daylight.clearDaySunlight > 0.0f))
			return reading;
		reading.reference = daylight.clear;
		reading.noonZ = SkySync::GetSingleton()->GetNoonSunHeight(engine::climate::GetTiming(*sky->currentClimate));
		// The reference's own haze is the clear sky's: its visibility is 1 against itself.
		const float transmittance = TransmittanceLuminance(0.0f, (std::max)(reading.noonZ, 0.08f), MakeMedium(_settings, 1.0f));
		reading.top = daylight.clearDaySunlight / (std::max)(transmittance, 0.05f);
		// The full moon at midnight stands about where the sun stands at noon: the same transmittance.
		reading.moonTop = (std::max)(daylight.clearNightSunlight, 0.0f) / (std::max)(transmittance, 0.05f);
		reading.moonEv = reading.moonTop > 0.0f ? std::log2(reading.moonTop / (reading.top * kFullMoonShare)) : 0.0f;
		const float ratio = daylight.DayRatio();
		reading.factor = _settings.sunFromClearSky || _settings.cloudDeckSky || !(ratio > 0.0f) ? 1.0f : (std::min)(ratio, 1.0f);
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
			// The weather core's description: the current weather's, blended through the transition (Weather/*.toml, the
			// record level, your edits).
			// ModelFog (W3.3): the record level reads a weather's visibility from its fog curve's extinction (the air's alone,
			// its near veil left out) instead of its half distance.
			cs::weather::SetVisibilityFromExtinction(_settings.modelFog);
			const auto description = cs::weather::CurrentDescription();
			// The haze from its visibility against the climate's clear sky: the extinction goes as one over the visibility
			// (Koschmieder), which moves between night and day with the sun.
			const float day = std::clamp((_inputs.sunDir.z + 0.1f) / 0.2f, 0.0f, 1.0f);
			_inputs.visibility = cs::weather::VisibilityAt(description, day);
			_inputs.weatherHaze = 1.0f / (std::max)(_inputs.visibility, 0.05f);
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
			// ModelFog (W3.3): the air is the description's alone. Its extinction is the haze's one knob for the sky and the
			// world: the climate's clear sky's (the world haze's calibration, its fog curve's extinction: the world's distances
			// are compressed, so it is 90 to 170 times the sky's aerosol at the ground) over the visibility. The near veil fades
			// in from where the game's fog starts over as far again (at least 30 m, FogFit.h VeilWidth); the greatest opacity
			// caps the whole path. The haze is even with height (the record's height values barely varied it: 80 to 98 percent
			// higher up) up to the description's top, which the fog over the sky reaches through (Fog.hlsli SkyFogDistance:
			// base + 3 / w, at least 200 m above the camera), out to the description's reach along the horizon.
			if (_settings.modelFog) {
				const auto clearAir = cs::weather::ClearAirOf(sky->currentClimate);
				_inputs.fogSigma = clearAir.day > 0.0f && clearAir.night > 0.0f ? std::lerp(clearAir.night, clearAir.day, day) / (std::max)(_inputs.visibility, 0.05f) : 0.0f;
				_inputs.fogVeil = cs::weather::MistAt(description, day);
				const float veilStart = cs::weather::MistStartAt(description, day) * 70.0f;
				_inputs.fogVeilStart = veilStart * kUnitsToKm;
				_inputs.fogVeilWidth = fogfit::VeilWidth(veilStart, fogfit::kFitFrom) * kUnitsToKm;
				_inputs.fogMaxOpacity = std::clamp(cs::weather::MaxOpacityAt(description, day), 0.05f, 1.0f);
				const float top = (std::max)(cs::weather::HazeTopAt(description, day), 3e-4f);
				_inputs.fogFloor = 1.0f;
				_inputs.fogBase = 0.0f;
				_inputs.fogInverseHeight = 3.0f / top;
				_inputs.fogSkyDistance = cs::weather::ReachAt(description, day);
				// The fog layer (W3.3 step 4): the description's extinction and depth.
				_inputs.fogLayerSigma = (std::max)(description.fogLayerExtinction, 0.0f);
				_inputs.fogLayerDepth = _inputs.fogLayerSigma > 0.0f ? (std::max)(description.fogLayerDepth, 0.01f) : 0.0f;
				// The aerosol (W3.3 step 5): one for the sky's haze and the world's.
				_inputs.aerosol = { description.aerosolAlbedo, description.aerosolAsymmetry, description.aerosolAngstrom };
				_inputs.aerosolFromDescription = !_inputs.interior;
			} else {
				_inputs.fogLayerSigma = 0.0f;
				_inputs.fogLayerDepth = 0.0f;
				_inputs.aerosolFromDescription = false;
			}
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
			// The volumetric clouds and photo layers by the description (the inferrer or the record's flags pick a template
			// for a weather no pack lists): the low slot by its form, the middle slot's altocumulus, the high slot's cirrus.
			{
				_inputs.cloudCoverage = description.lowCoverage;
				_inputs.cloudType = description.lowForm;
				_inputs.cloudAltocumulus = cs::weather::AltocumulusShare(description);
				_inputs.cloudCirrus = cs::weather::CirrusShare(description);
				// High clouds by genus (W3.6): every middle and high genus, each genus's share blending on its own through the
				// transition.
				const auto generaOf = [&description](const cs::weather::TraitsPtr& a_traits) {
					return cs::weather::UpperGeneraOf(a_traits ? cs::weather::DescriptionOf(*a_traits) : description);
				};
				const auto genera = previousTraits ? cs::weather::Blend(generaOf(previousTraits), generaOf(currentTraits), pct) : generaOf(currentTraits);
				_inputs.cloudGeneraShare = genera.share;
				_inputs.cloudGeneraDepth = genera.opticalDepth;
				_inputs.cloudGeneraPristine = genera.pristine;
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
			// The weathers that keep their authored sky and 2D layers: the description's AuthoredSky (the keep_layers
			// template: radiation storms, dust, the bombs falling; no physical sky stands in for them). Since W3.1 the packs
			// and the inferrer decide it, not the record's colours at render time.
			const auto keptOf = [](const cs::weather::TraitsPtr& a_traits) { return a_traits ? cs::weather::DescriptionOf(*a_traits).authoredSky : 0.0f; };
			const float keptPrevious = keptOf(previousTraits), keptCurrent = keptOf(currentTraits);
			const auto kept = [&](const cs::weather::TraitsPtr& a_traits) { return a_traits == currentTraits ? keptCurrent : keptPrevious; };
			// The kept weathers, fog weathers (their daytime fog, classify::Foggy; under ModelFog the fog layer hides the
			// clouds itself, W3.3 step 4), and rain and snow unless the clouds draw in them (CloudPrecipitation) keep their 2D
			// layers.
			const auto cloudSuppress = [&](const cs::weather::TraitsPtr& a_traits) {
				if (!a_traits)
					return 0.0f;
				const bool precipitation = (a_traits->flags & (cs::weather::flags::kRainy | cs::weather::flags::kSnow)) != 0;
				return (std::max)({ kept(a_traits), precipitation && !_settings.cloudPrecipitation ? 1.0f : 0.0f, _settings.modelFog ? 0.0f : a_traits->foggy });
			};
			_inputs.cloudSuppress = throughTransition(cloudSuppress);
			// The authored sky's share: WeatherSkyBlend's of covered weathers and grey skies (switch 1 at 0 frees them), all
			// of a kept one's.
			const float coveredShare = _settings.weatherSkyBlend;
			const auto authoredWeather = [&](const cs::weather::TraitsPtr& a_traits) {
				return a_traits ? (std::max)(a_traits->covered * coveredShare, kept(a_traits)) : 0.0f;
			};
			_inputs.weatherSkyBlend = (std::max)(throughTransition(authoredWeather), (1.0f - SmoothStep(0.15f, 0.35f, _inputs.skySaturation)) * coveredShare);
			// The part of it that keeps its colours whatever CoveredSkyGrey says: the kept weathers'.
			_inputs.keptSkyBlend = throughTransition(kept);
			// Interiors take their cell's fog color whatever the weather outside.
			if (_inputs.interior) {
				_inputs.weatherSkyBlend = 1.0f;
				_inputs.keptSkyBlend = 1.0f;
			}
			_inputs.gameHour = sky->currentGameHour;
			// The climate's sunrise and sunset windows (10-minute units) are where the game lights dawn and dusk; they
			// map onto civil twilight and sunrise, -6 to +6 degrees, and the sky's sun is raised to that, never lowered.
			// Without a climate (a load in between) the last climate's windows stay, before any the Inputs defaults.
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

		// The sky's sun and moon above the atmosphere, once per climate from the records (ReadFixedSun); while the climate's
		// sun cannot be read (a menu, a load) the last ones stay. The moon is the same sun, the weather's grey included, at
		// the real full moon's share times its phase's and the exposure, so nothing depends on the hour or a load. The game's
		// own sunlight and moonlight are never read (W3.1).
		_inputs.groundSunGain = SkySync::GetSingleton()->AppliedSunlightGain();
		_fixedSun = ReadFixedSun();
		if (_fixedSun.valid) {
			_inputs.sunIlluminance = _fixedSun.illuminance;
			if (const auto* sky = RE::Sky::GetSingleton()) {
				const float phase = MoonPhaseShare(cs::engine::moon::GetPhase(*sky));
				// MoonFromClearNight (W3.5 step 3): the climate's clear night as the full moon, with the weather's grey factor as
				// the sun has it; else the sun at the real full moon's share and the exposure.
				_inputs.moonIlluminance = _settings.moonFromClearNight && _fixedSun.moonTop > 0.0f ?
				                              _fixedSun.moonTop * _fixedSun.factor * phase :
				                              _fixedSun.illuminance * kFullMoonShare * phase * std::exp2(_settings.moonExposure);
			}
		}

		// GroundSunFromModel (W3.4 step 1): the ground's sun is this model's sun at the camera, the sky's own (the climate's
		// calibrated sun with its grey factor while no cloud deck stands for the clouds, at the height BuildParams gave the
		// sky's: the twilight lift raises both) through the atmosphere to the camera, set outright by Sky Sync. The clouds
		// take their share as Cloud Shadows' shadows at full opacity: the volumetric layer fills them with its own
		// transmittance to the sun (UE's cloud shadow on surfaces at strength 1), so a deck lets no direct sun through and
		// broken clouds cast their shadows. Without Sky Sync, Cloud Shadows or that layer the game's light stays. The fog
		// takes the same light (Sky Sync reports no gain for it). GroundSunTint and CloudLitSun, its stand-ins, step aside
		// under it.
		auto* shadows = CloudShadows::GetSingleton();
		auto* skySync = SkySync::GetSingleton();
		const bool modelSun = _settings.groundSunFromModel && !_inputs.interior && _fixedSun.valid && skySync->IsEnabled() && shadows->IsEnabled() &&
		                      CloudLayersReplaced() > 0.0f;
		_inputs.groundSunFromModel = modelSun;

		// GroundSunTint (W2 七.2 item 3b): the ground's sunlight toward the hue of this model's sun at the camera, its color
		// above the atmosphere through the transmittance to it; Sky Sync keeps the light's luminance.
		SkySync::SunlightAdjust groundSun;
		if (!modelSun && _settings.groundSunTint > 0.0f && !_inputs.interior && _inputs.sunDir.z > 0.0f) {
			// The sun above the atmosphere is white, so its hue at the camera is the transmittance's.
			const auto [r, g, b] = TransmittanceRgb(_inputs.cameraAltitudeKm, _inputs.sunDir.z,
				MakeMedium(_settings, _inputs.weatherHaze, _inputs.aerosolFromDescription ? &_inputs.aerosol : nullptr));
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
		float cloudLitShare = 0.0f;
		const float occlusionRead = _cloudOcclusionRead.load(std::memory_order_relaxed);
		if (!modelSun && occlusionRead >= 0.0f && _settings.cloudLitSun > 0.0f && !_inputs.interior && shadows->IsEnabled() && skySync->IsEnabled()) {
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
		// The model's share of the ground's light (W3.7): the weathers that keep their authored sky (keep_layers) keep the
		// light their author gave the ground under it, as their sky, 2D layers and fog stay authored by the same share; the
		// ground is lit by the sky as drawn (UE's real-time sky capture, HDRP's ambient probe), and the drawn sky is theirs.
		// Without volumetric clouds a kept weather already keeps the game's sun (no shadows to take the clouds' share);
		// through a transition the share blends.
		const float modelShare = 1.0f - std::clamp(_inputs.keptSkyBlend, 0.0f, 1.0f);
		_groundSunLight = {};
		if (modelSun) {
			const auto transmittance = TransmittanceRgb(_inputs.cameraAltitudeKm, _skySunZ,
				MakeMedium(_settings, _inputs.weatherHaze, _inputs.aerosolFromDescription ? &_inputs.aerosol : nullptr));
			for (int k = 0; k < 3; ++k)
				_groundSunLight[k] = _inputs.sunIlluminance * transmittance[k];
			groundSun = {};
			groundSun.absolute = true;
			groundSun.light = RE::NiColor{ _groundSunLight[0], _groundSunLight[1], _groundSunLight[2] };
			groundSun.share = modelShare;
		}
		// GroundMoonFromModel (W3.5 step 2): by night the ground's moonlight is this model's moon at the camera, the sky's own
		// (BuildParams: the moon above the atmosphere UpdateInputs gives, with its phase) through the atmosphere to
		// the camera, set outright by Sky Sync as the sun is; the game's night light is the weather's, the same at every
		// phase. The clouds take their share as the sun's: shadows at full opacity, traced toward the moon (WriteSharedData).
		const bool modelMoon = _settings.groundMoonFromModel && !_inputs.interior && _fixedSun.valid && skySync->IsEnabled() && shadows->IsEnabled() &&
		                       CloudLayersReplaced() > 0.0f;
		_inputs.groundMoonFromModel = modelMoon;
		SkySync::SunlightAdjust groundMoon;
		_groundMoonLight = {};
		if (modelMoon) {
			const auto transmittance = TransmittanceRgb(_inputs.cameraAltitudeKm, _inputs.moonDir.z,
				MakeMedium(_settings, _inputs.weatherHaze, _inputs.aerosolFromDescription ? &_inputs.aerosol : nullptr));
			for (int k = 0; k < 3; ++k)
				_groundMoonLight[k] = _skyMoon * transmittance[k];
			groundMoon.absolute = true;
			groundMoon.light = RE::NiColor{ _groundMoonLight[0], _groundMoonLight[1], _groundMoonLight[2] };
			groundMoon.share = modelShare;
		}
		// Full opacity while the ground's direct light is the model's: the sun's by day, the moon's by night (Sky Sync knows
		// which body lights the ground).
		const bool modelLight = skySync->LightsFromMoon() ? modelMoon : modelSun;
		shadows->RequestOpacity(modelLight ? 1.0f : _cloudLitOpacity, modelLight ? 1.0f : cloudLitShare);
		skySync->SetSunlightAdjust(groundSun);
		skySync->SetMoonlightAdjust(groundMoon);

		// AmbientFromModel (W3.5 step 1): the ground's ambient is this model's light about the camera, the ambient texture the
		// fog and the clouds take their sky light from (read back a few frames late; Deck.hlsli SkyLight): the clear sky's
		// and the ground's mean radiance and first moment, under a cloud deck its share of the light under it (the deck's
		// texels carry no brightness scale, the clear ones the drawn sky's). A surface facing n gets the mean plus twice the
		// moment along n: the first order's irradiance over pi, the game's ambient colour (a uniform sky over an even ground
		// gives the sky's radiance facing up, the ground's facing down, their mean sideways). Sky Sync sets one colour per
		// axis outright, by the model's share (the kept weathers keep their own); the sky's follow of the game's ambient is
		// off under it (BuildParams).
		SkySync::AmbientAdjust ambient;
		_modelAmbientActive = _settings.ambientFromModel && !_inputs.interior && _ambientReadValid && skySync->IsEnabled();
		if (_modelAmbientActive) {
			// The deck's texels times the drawn sky's scale, which under the switch is the model's own: pi times the sky
			// brightness, nothing followed.
			const float scale = kPi * _settings.skyBrightness;
			const float share = std::clamp(_inputs.deckShare, 0.0f, 1.0f);
			const auto texel = [this](int a_index, int a_channel) { return _ambientRead[a_index * 4 + a_channel]; };
			for (int channel = 0; channel < 3; ++channel) {
				const float mean = std::lerp(texel(0, channel), texel(6, channel) * scale, share);
				const float moment[3]{ (1.0f - share) * texel(1, channel), (1.0f - share) * texel(2, channel),
					std::lerp(texel(3, channel), texel(7, channel) * scale, share) };
				for (int axis = 0; axis < 3; ++axis) {
					_modelAmbient[(axis * 2) * 3 + channel] = (std::max)(mean + 2.0f * moment[axis], 0.0f);
					_modelAmbient[(axis * 2 + 1) * 3 + channel] = (std::max)(mean - 2.0f * moment[axis], 0.0f);
				}
			}
			ambient.absolute = true;
			ambient.share = modelShare;
			for (int axis = 0; axis < 6; ++axis)
				ambient.axes[axis] = RE::NiColor{ _modelAmbient[axis * 3], _modelAmbient[axis * 3 + 1], _modelAmbient[axis * 3 + 2] };
		}
		skySync->SetAmbientAdjust(ambient);
	}
}
