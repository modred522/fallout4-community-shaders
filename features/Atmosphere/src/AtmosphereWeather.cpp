// Sky & Atmosphere: the weather bridge, what one frame's weather, time and camera give the sky, fog and clouds.

#include "Atmosphere.h"
#include "AtmosphereInternal.h"
#include "CloudDeck.h"

#include "Log.h"
#include "LogThrottle.h"
#include "Render/Engine.h"
#include "Render/FrameBuffer.h"
#include "SkySync.h"
#include "World/Climate.h"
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

		// The full moon's illuminance over the sun's (about 0.25 lux against 100000 at the ground).
		constexpr float kFullMoonShare = 1.0f / 400000.0f;
		// Playable nocturnal dynamic-range ceiling for record-calibrated full moonlight relative to TOA noon sun
		// (1/450 = -8.81 EV; matches UE 5.6 / Frostbite night-to-day dynamic range so point lights stay legible and
		// luminance-driven night exposure / Purkinje engage cleanly, leaving dark-night climates (~1/500) untouched
		// while clamping vanilla Fallout4.esm's legacy 1/57 (-5.8 EV) clearNightSunlight).
		constexpr float kMaxFullMoonShare = 1.0f / 450.0f;

		[[nodiscard]] float CalibrateFullMoonTop(float a_sunTop, float a_clearNightSunlight, float a_transmittance) noexcept
		{
			if (!(a_clearNightSunlight > 0.0f))
				return 0.0f;
			const float raw = a_clearNightSunlight / (std::max)(a_transmittance, 0.05f);
			return a_sunTop > 0.0f ? (std::min)(raw, a_sunTop * kMaxFullMoonShare) : raw;
		}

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

		// Resolves an interior cell's effective fog data honoring TESObjectCELL::lightingTemplateInheritanceFlags
		// bit-for-bit against vanilla FO4 (f4_decomp TESObjectCELL::GetDataFog*: 0x4 color/height, 0x8 near, 0x10 far,
		// 0x100 power, 0x400 clamp).
		std::optional<RE::INTERIOR_DATA> InteriorLighting(const RE::TESObjectCELL& a_cell)
		{
			// cellData is a union: an exterior cell holds EXTERIOR_DATA there (engine::IsInterior() is also true outdoors
			// in worldspaces without a sky).
			if (!a_cell.IsInterior())
				return std::nullopt;
			const auto* cellData = a_cell.cellData.interior;
			const auto* tmplData = a_cell.lightingTemplate ? &a_cell.lightingTemplate->data : nullptr;
			if (!cellData) {
				if (tmplData)
					return *tmplData;
				return std::nullopt;
			}
			RE::INTERIOR_DATA resolved = *cellData;
			if (tmplData) {
				const std::uint32_t inherit = cellData->lightingTemplateInheritanceFlags;
				constexpr std::uint32_t kInheritFogColor = 0x004u;
				constexpr std::uint32_t kInheritFogNear = 0x008u;
				constexpr std::uint32_t kInheritFogFar = 0x010u;
				constexpr std::uint32_t kInheritFogPower = 0x100u;
				constexpr std::uint32_t kInheritFogClamp = 0x400u;
				if ((inherit & kInheritFogColor) != 0u) {
					resolved.fogColorNear = tmplData->fogColorNear;
					resolved.fogColorFar = tmplData->fogColorFar;
					resolved.fogNearColorScale = tmplData->fogNearColorScale;
					resolved.fogFarColorScale = tmplData->fogFarColorScale;
					resolved.fogHeightMid = tmplData->fogHeightMid;
					resolved.fogHeightRange = tmplData->fogHeightRange;
					resolved.fogHighDensityScale = tmplData->fogHighDensityScale;
				}
				if ((inherit & kInheritFogNear) != 0u)
					resolved.fogNear = tmplData->fogNear;
				if ((inherit & kInheritFogFar) != 0u)
					resolved.fogFar = tmplData->fogFar;
				if ((inherit & kInheritFogPower) != 0u)
					resolved.fogPower = tmplData->fogPower;
				if ((inherit & kInheritFogClamp) != 0u)
					resolved.fogClamp = tmplData->fogClamp;
				if (resolved.fogFar <= resolved.fogNear && tmplData->fogFar > tmplData->fogNear) {
					resolved.fogNear = tmplData->fogNear;
					resolved.fogFar = tmplData->fogFar;
				}
			}
			return resolved;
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
	// game's. The weather takes no light away here: its cloud deck does (W3; the grey factor that stood in for the clouds
	// went in the switch-over, with both the same clouds dimmed the sun twice). Only directions and scales come from the
	// game, never its colors: UE's SkyAtmosphere and upstream Physical Sky also keep the sun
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
		// The reference's own haze is the clear sky's: its visibility is 1 against itself, using the base live settings
		// (not per-weather _frameSettings overrides, so raising atmosphere.Haze on a hazy weather never boosts TOA sun).
		const float transmittance = TransmittanceLuminance(0.0f, (std::max)(reading.noonZ, 0.08f), MakeMedium(_live.Get(), 1.0f));
		reading.top = daylight.clearDaySunlight / (std::max)(transmittance, 0.05f);
		// The full moon at midnight stands about where the sun stands at noon: the same transmittance.
		reading.moonTop = CalibrateFullMoonTop(reading.top, daylight.clearNightSunlight, transmittance);
		reading.moonEv = reading.moonTop > 0.0f ? std::log2(reading.moonTop / (reading.top * kFullMoonShare)) : 0.0f;
		reading.illuminance = reading.top;
		reading.valid = std::isfinite(reading.illuminance) && reading.illuminance > 0.0f;
		return reading;
	}

	void Atmosphere::ReleaseGroundSun() noexcept
	{
		auto* sync = SkySync::GetSingleton();
		sync->SetSunlightAdjust({});
		sync->SetMoonlightAdjust({});
		sync->SetAmbientAdjust({});
		sync->SetInteriorEmittanceAdjust({});
		cs::weather::SetIndoorLightningSync(false);
	}

	void Atmosphere::UpdateInputs()
	{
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
		// Log solar/lunar heading (0 north, 90 east) and elevation whenever either moves by more than 2 degrees.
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
			const auto description = cs::weather::CurrentDescription();
			// Keep the ExteriorWeatherBridge snapshot continuously updated while outdoors so entering any interior
			// immediately inherits the true pre-entry exterior climate, weather, cloud deck, and storm state.
			if (!_inputs.interior)
				static_cast<void>(cs::weather::ExteriorBridge());
			// The haze from its visibility against the climate's clear sky: the extinction goes as one over the visibility
			// (Koschmieder), which moves between night and day with the sun.
			const float day = std::clamp((_inputs.sunDir.z + 0.1f) / 0.2f, 0.0f, 1.0f);
			_inputs.visibility = cs::weather::VisibilityAt(description, day);
			_inputs.weatherHaze = 1.0f / (std::max)(_inputs.visibility, 0.05f);
			_inputs.weatherID = currentWeather ? currentWeather->GetFormID() : 0;
			// The fog from the model (W3.3): the air is the description's alone. Its extinction is the haze's one knob for the sky and the
			// world: the climate's clear sky's (the world haze's calibration, its fog curve's extinction: the world's distances
			// are compressed, so it is 90 to 170 times the sky's aerosol at the ground) over the visibility. The near veil fades
			// in from where the game's fog starts over as far again (at least 30 m, FogFit.h VeilWidth); the greatest opacity
			// caps the whole path. The haze is even with height (the record's height values barely varied it: 80 to 98 percent
			// higher up) up to the description's top, which the fog over the sky reaches through (Fog.hlsli SkyFogDistance:
			// base + 3 / w, at least 200 m above the camera), out to the description's reach along the horizon.
			{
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
				// The aerosol (W3.3 step 5 + CW-0 spectral tint): one for the sky's haze and the world's.
				_inputs.aerosol = { description.aerosolAlbedo, description.aerosolAsymmetry, description.aerosolAngstrom, description.aerosolTint };
				_inputs.aerosolFromDescription = !_inputs.interior;
			}
			// The authored fog color (FO4 radiance of fully fogged pixels), for weathers that keep their authored sky.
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
				const auto lighting = cell ? InteriorLighting(*cell) : std::nullopt;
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
					if (_settings.interiorVolumetricOverhaul) {
						// Subtle physical suspended-dust floor (1.5/km = 0.0015/m, ~1.5% over 10 m) so spotlights and
						// skylight shafts scatter cleanly without greying out unlit corners.
						constexpr float kMinInteriorDustSigma = 1.5f;
						_inputs.fogSigma = (std::max)(_inputs.fogSigma, kMinInteriorDustSigma * _settings.interiorFogDensity);
					}
				} else {
					_inputs.fogSigma = _settings.interiorVolumetricOverhaul ? (1.5f * _settings.interiorFogDensity) : 0.0f;
					_inputs.fogVeil = 0.0f;
					if (_settings.interiorVolumetricOverhaul) {
						_inputs.fogFloor = 1.0f;
						_inputs.fogMaxOpacity = 0.25f;
					}
				}
			}
			// The volumetric clouds and the sheets by the description (the inferrer or the record's flags pick a template for a
			// weather no pack lists): the low slot by its form; every middle and high genus (W3.6), each genus's share blending
			// on its own through the transition.
			{
				_inputs.cloudCoverage = description.lowCoverage;
				_inputs.cloudType = description.lowForm;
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
				_inputs.cloudTint = description.cloudTint;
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
			// The authored sky's share: a kept weather's, through the transition (the cloud deck draws every other weather's);
			// the kept weathers keep their 2D layers in place of the volumetric clouds. Rain and snow draw their templates'
			// clouds (CloudPrecipitation's default since W1; its off state, which sent them back to their 2D layers by the
			// record's flags, went with W3's switch-over). In fog weathers the fog layer hides the clouds itself (W3.3 step 4).
			_inputs.keptSkyBlend = throughTransition(kept);
			// Interiors take their cell's fog color by default; Phase 5 cinematic interior volumetrics dials this veil
			// down to InteriorFogVeilKeep so real local lights, DDGI air bounce, and skylight godrays own the volume.
			if (_inputs.interior)
				_inputs.keptSkyBlend = _settings.interiorVolumetricOverhaul ? std::clamp(_settings.interiorFogVeilKeep, 0.0f, 1.0f) : 1.0f;
			_needsSkyFog.store(!_inputs.interior && _inputs.keptSkyBlend > 1e-4f, std::memory_order_relaxed);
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
		// sun cannot be read (a menu, a load) the last ones stay, so nothing depends on the hour or a load. The game's own
		// sunlight and moonlight are never read (W3.1). Only a reading replaces the last one: the sky's colours stop while a
		// menu pauses the game (ReadDaylight), and an unread frame had sent the ground's sun and moon back to the game's light
		// behind every menu, the CS menu's own included (W3 menu check, 12-06).
		if (auto reading = ReadFixedSun(); reading.valid)
			_fixedSun = reading;
		if (_fixedSun.valid) {
			_inputs.sunIlluminance = _fixedSun.illuminance;
			if (const auto* sky = RE::Sky::GetSingleton()) {
				const float phase = MoonPhaseShare(cs::engine::moon::GetPhase(*sky));
				// The moon is calibrated as the sun is (W3.5 step 3; the default since W3's switch-over): the climate's clear night
				// as the full moon, times its phase's share (Allen's phase law). A climate whose records hold no clear night gets
				// the real full moon, the sun at its share.
				_inputs.moonIlluminance = (_fixedSun.moonTop > 0.0f ? _fixedSun.moonTop : _fixedSun.illuminance * kFullMoonShare) * phase;
			}
		}
	}

	void Atmosphere::UpdateInteriorWeatherSync()
	{
		auto* skySync = SkySync::GetSingleton();
		const auto* sky = RE::Sky::GetSingleton();
		if (!skySync || !skySync->IsEnabled() || !sky || !_inputs.interior || !_settings.syncExteriorWeatherIndoors) {
			cs::weather::SetIndoorLightningSync(false);
			if (skySync)
				skySync->SetInteriorEmittanceAdjust({});
			return;
		}
		cs::weather::SetIndoorLightningSync(_settings.cloudLightning);
		const auto bridge = cs::weather::ExteriorBridge();
		if (!bridge.valid || !bridge.climate) {
			skySync->SetSunlightAdjust({});
			skySync->SetMoonlightAdjust({});
			skySync->SetAmbientAdjust({});
			skySync->SetInteriorEmittanceAdjust({});
			return;
		}

		// 1. Live exterior sun & moon trajectory at Sky::currentGameHour (Choice A: diurnal progression indoors while
		//    holding pre-entry exterior weather type until exiting).
		const auto timing = cs::engine::climate::GetTiming(*bridge.climate);
		const auto sunDir = skySync->GetSunDirectionForClimate(timing, bridge.hour);
		const float noonZ = (std::max)(skySync->GetNoonSunHeight(timing), 0.25f);
		const float sunElev = std::asin(std::clamp(sunDir.z, -1.0f, 1.0f));
		constexpr float kSixRad = 6.0f * kPi / 180.0f;
		const bool morning = bridge.hour < 0.5f * (bridge.sunriseEnd + bridge.sunsetBegin);
		const float progress = morning ?
		                           (bridge.hour - bridge.sunriseBegin) / (std::max)(bridge.sunriseEnd - bridge.sunriseBegin, 0.25f) :
		                           (bridge.sunsetEnd - bridge.hour) / (std::max)(bridge.sunsetEnd - bridge.sunsetBegin, 0.25f);
		const float targetElev = -kSixRad + 2.0f * kSixRad * std::clamp(progress, -1.0f, 1.0f);
		const float civilLift = (std::min)((std::max)(targetElev - sunElev, 0.0f), (std::max)(-sunElev, 0.0f));
		const float liftedSunZ = std::sin(sunElev + civilLift);

		// 2. Climate TOA sun & moon illuminance calibration (reuse outdoor _fixedSun, or derive once on indoor cold load).
		const auto userSettings = _live.Get();
		const Medium clearMedium = MakeMedium(userSettings, 1.0f);
		const auto clearNoonTrans = TransmittanceRgb(0.01f, noonZ, clearMedium);
		const float clearNoonTransLuma = (std::max)(Luminance(clearNoonTrans[0], clearNoonTrans[1], clearNoonTrans[2]), 0.05f);
		float sunTop = _fixedSun.valid ? _fixedSun.illuminance : userSettings.sunIlluminance;
		float moonTop = _fixedSun.valid ? _fixedSun.moonTop : 0.0f;
		if (!_fixedSun.valid && bridge.daylight.clearDaySunlight > 0.0f) {
			sunTop = bridge.daylight.clearDaySunlight / clearNoonTransLuma;
			moonTop = CalibrateFullMoonTop(sunTop, bridge.daylight.clearNightSunlight, clearNoonTransLuma);
		}
		const float moonPhase = MoonPhaseShare(cs::engine::moon::GetPhase(*sky));
		const float moonIllum = (moonTop > 0.0f ? moonTop : sunTop * kFullMoonShare) * moonPhase * userSettings.moonBrightness;

		// 3. Exterior atmospheric medium, cloud deck, and fog-layer attenuation (same single physical model as outdoors).
		const float dayWeight = std::clamp((sunDir.z + 0.1f) / 0.2f, 0.0f, 1.0f);
		const float vis = cs::weather::VisibilityAt(bridge.description, dayWeight);
		const float haze = 1.0f / (std::max)(vis, 0.05f);
		const at::Aerosol aero{ bridge.description.aerosolAlbedo, bridge.description.aerosolAsymmetry, bridge.description.aerosolAngstrom, bridge.description.aerosolTint };
		const Medium medium = MakeMedium(userSettings, haze, &aero);

		namespace deck = atmosphere::deck;
		const float keepShare = std::clamp(bridge.keepLayersShare, 0.0f, 1.0f);
		deck::Deck cloudDeck = deck::LowDeck(std::clamp(bridge.description.lowCoverage * userSettings.cloudCoverage, 0.0f, 1.0f),
			userSettings.cloudErosion, bridge.description.lowDensity, bridge.description.lowBase,
			bridge.description.lowBase + bridge.description.lowThickness);
		cloudDeck.share *= (1.0f - keepShare);
		cloudDeck.layer.beam = deck::kDropletPeakFree;
		const auto sunPass = deck::Pass(cloudDeck.layer, liftedSunZ);

		// Moon elevation: use live moon node if visible, else anti-solar night arc so clear nights illuminate windows &
		// skylights cleanly even when Fallout 4 culls moon billboards in interior sky mode.
		float moonZ = _inputs.moonVisible ? _inputs.moonDir.z : std::clamp(-sunDir.z * 0.9f, -1.0f, 0.85f);
		const auto moonPass = deck::Pass(cloudDeck.layer, (std::max)(moonZ, 0.0f));

		const auto fogLayerAtten = [&](float a_mu) {
			if (!(bridge.description.fogLayerExtinction > 0.0f && bridge.description.fogLayerDepth > 0.0f))
				return 1.0f;
			return std::exp(-bridge.description.fogLayerExtinction * bridge.description.fogLayerDepth / (std::max)(a_mu, 0.15f));
		};
		const float sunDirectAtten = std::lerp(1.0f, sunPass.direct, cloudDeck.share) * fogLayerAtten(liftedSunZ);
		const float moonDirectAtten = std::lerp(1.0f, moonPass.direct, cloudDeck.share) * fogLayerAtten(moonZ);

		// 4. Thunderstorm lightning plasma flash (Orville 1968 / Rakov & Uman 2003 unified dynamic state).
		float flashPulse = 0.0f;
		std::array<float, 3> flashPlasma{ 0.78f, 0.85f, 1.0f };
		if (_settings.cloudLightning) {
			const auto dynamic = cs::weather::CurrentDynamicState();
			if (dynamic.lightningActive && dynamic.lightningPulse > 0.0f) {
				flashPulse = dynamic.lightningPulse * std::clamp(userSettings.lightningIntensity, 0.0f, 4.0f);
				flashPlasma = { dynamic.lightningColor[0], dynamic.lightningColor[1], dynamic.lightningColor[2] };
			}
		}

		// 5. Skylight interiors (kUseSkyLighting, with or without kSunlightShadows): drive direct sun/moon/lightning.
		const auto sunTrans = TransmittanceRgb(0.01f, liftedSunZ, medium);
		const auto moonTrans = TransmittanceRgb(0.01f, (std::max)(moonZ, 0.0f), medium);
		SkySync::SunlightAdjust groundSun;
		SkySync::SunlightAdjust groundMoon;
		_groundSunLight = {};
		_groundMoonLight = {};
		const auto* tes = RE::TES::GetSingleton();
		const auto* intCell = tes ? tes->interiorCell : nullptr;
		const bool hasSkylight = cs::engine::HasSunShadows() ||
		                         (intCell && intCell->cellFlags.all(RE::TESObjectCELL::Flag::kUseSkyLighting));
		_inputs.groundSunFromModel = hasSkylight;
		_inputs.groundMoonFromModel = hasSkylight;
		if (hasSkylight) {
			const float keptSun[3]{ bridge.keptSunRgb.r, bridge.keptSunRgb.g, bridge.keptSunRgb.b };
			for (int k = 0; k < 3; ++k) {
				const float physSun = sunTop * sunTrans[k] * sunDirectAtten;
				const float physMoon = moonZ > 0.0f ? moonIllum * moonTrans[k] * moonDirectAtten : 0.0f;
				_groundSunLight[k] = std::lerp(physSun, keptSun[k], keepShare);
				_groundMoonLight[k] = std::lerp(physMoon, keptSun[k], keepShare);
			}
			// Estimate: nearby exterior lightning illuminates skylight apertures at ~0.65x TOA sun peak (clip-free).
			constexpr float kSkylightLightningGain = 0.65f;
			const RE::NiColor skyFlash{
				flashPlasma[0] * sunTop * kSkylightLightningGain * flashPulse,
				flashPlasma[1] * sunTop * kSkylightLightningGain * flashPulse,
				flashPlasma[2] * sunTop * kSkylightLightningGain * flashPulse
			};
			groundSun.absolute = true;
			groundSun.light = { _groundSunLight[0], _groundSunLight[1], _groundSunLight[2] };
			groundSun.share = 1.0f;
			groundSun.lightning = skyFlash;
			groundMoon.absolute = true;
			groundMoon.light = { _groundMoonLight[0], _groundMoonLight[1], _groundMoonLight[2] };
			groundMoon.share = 1.0f;
			groundMoon.lightning = skyFlash;
		}
		skySync->SetSunlightAdjust(groundSun);
		skySync->SetMoonlightAdjust(groundMoon);
		skySync->SetAmbientAdjust({});

		// 6. Daylight XEMI windows, beams, and window bounce lights: vertical aperture radiance anchored to clear noon
		//    = 1.0 linear luminance so clear-noon exposure matches vanilla calibration while sunset warmth, overcast/rain
		//    cloud-deck dimming, fog veil, radstorm tint, moonlight phase, and lightning flashes emerge physically.
		// Rayleigh sky scattering tint from atmospheric extinction (1 - T_clear), normalized to unit luminance.
		const float skyTintRaw[3]{ (std::max)(1.0f - clearNoonTrans[0], 0.05f), (std::max)(1.0f - clearNoonTrans[1], 0.05f),
			(std::max)(1.0f - clearNoonTrans[2], 0.05f) };
		const float skyTintLuma = (std::max)(Luminance(skyTintRaw[0], skyTintRaw[1], skyTintRaw[2]), 0.05f);
		const float clearSkyRgb[3]{ skyTintRaw[0] / skyTintLuma, skyTintRaw[1] / skyTintLuma, skyTintRaw[2] / skyTintLuma };

		// Vertical aperture sees horizon sunlight at low solar elevation (golden sunrise/sunset) plus zenith sky dome.
		const float horizVis = SmoothStep(-0.025f, 0.085f, liftedSunZ);
		const float elevScale = 0.38f + 0.62f * std::clamp(liftedSunZ / noonZ, 0.0f, 1.0f);
		const float deckInterref = deck::Interreflection(cloudDeck.layer, userSettings.groundAlbedo);
		const float deckDiffuse = (sunPass.direct + sunPass.diffuse) * deckInterref;
		// Foggy skies diffuse light rather than turning black; blend a cool hazy diffuse floor under heavy fog layers.
		const float fogDiffuse = 1.0f - fogLayerAtten(liftedSunZ);
		const float overcastSkyRgb[3]{ 0.84f, 0.91f, 1.02f };

		// Clear-sky daylight window composition: vertical architectural windows view predominantly the blue sky dome
		// (62% sky dome + 38% direct solar beam, normalized against clear noon -> ~1.0 linear luminance), preserving
		// natural cool-vs-warm contrast against interior warm lamps instead of turning window bounce orange-grey.
		const float noonNormDirect = 0.38f / clearNoonTransLuma;
		const float twilightSky = SmoothStep(-0.14f, 0.04f, liftedSunZ);
		const float sunUpCos = std::clamp(liftedSunZ / noonZ, 0.0f, 1.0f);
		const float sunTransLuma = (std::max)(Luminance(sunTrans[0], sunTrans[1], sunTrans[2]), 1e-3f);
		const float horizonWarmth = (1.0f - SmoothStep(0.02f, 0.36f, liftedSunZ)) * SmoothStep(-0.04f, 0.05f, liftedSunZ) * (1.0f - cloudDeck.share);
		const float skyEnergyClear = 0.62f * twilightSky * (0.20f + 0.80f * std::pow(sunUpCos, 0.55f));
		// Overcast / rain deck replaces clear sky + direct sun with cloud-transmitted diffuse irradiance (~0.26-0.36x noon).
		const float skyEnergyDeck = 0.88f * twilightSky * deckDiffuse * (0.20f + 0.80f * std::pow(sunUpCos, 0.65f));
		const float skyEnergy = std::lerp(skyEnergyClear, skyEnergyDeck, cloudDeck.share);
		const float fogHazeFill = 0.34f * twilightSky * fogDiffuse * (0.20f + 0.80f * sunUpCos);

		float winDay[3]{};
		for (int k = 0; k < 3; ++k) {
			const float directTerm = sunTrans[k] * noonNormDirect * horizVis * elevScale * sunDirectAtten;
			const float warmHorizonRgb = sunTrans[k] / sunTransLuma;
			const float clearApertureSky = std::lerp(clearSkyRgb[k], warmHorizonRgb, 0.40f * horizonWarmth);
			const float skyColorK = std::lerp(clearApertureSky, overcastSkyRgb[k], std::clamp(cloudDeck.share + 0.5f * fogDiffuse, 0.0f, 1.0f));
			const float physDay = directTerm + (skyEnergy + fogHazeFill) * skyColorK;
			// Keep-layers weathers (radstorms, dust storms): scale authored sky/effect linear color against clear noon
			// reference (~0.32 linear sky luminance) so toxic green radstorm or ochre dust light reads clearly indoors.
			const float keptEffK = (k == 0 ? bridge.keptEffectRgb.r : k == 1 ? bridge.keptEffectRgb.g :
																			   bridge.keptEffectRgb.b) *
			                       2.8f;
			winDay[k] = std::lerp(physDay, keptEffK, keepShare);
		}

		// Nocturnal window glow: physical moon phase + cloud-deck attenuation + faint clear/overcast night skyglow floor
		// (anchored so clear full moon ~0.042 linear -> gamma ~0.24 matching vanilla moonlight bounce, dimming smoothly
		// on crescent/new/overcast nights while fading cleanly to 0 during full daylight).
		const float nightMask = 1.0f - SmoothStep(-0.06f, 0.06f, liftedSunZ);
		const float moonDeckTrans = std::lerp(1.0f, (moonPass.direct + moonPass.diffuse) * deckInterref, cloudDeck.share);
		const float moonElevFactor = SmoothStep(-0.04f, 0.25f, moonZ);
		const float nightEnergyPhys = nightMask * (0.036f * moonPhase * moonElevFactor * moonDeckTrans * fogLayerAtten((std::max)(moonZ, 0.15f)) +
													  0.008f * std::lerp(1.0f, 0.55f, cloudDeck.share));
		const float nightTint[3]{ 0.52f, 0.72f, 1.08f };
		float winNight[3]{};
		for (int k = 0; k < 3; ++k) {
			const float physNight = nightEnergyPhys * nightTint[k];
			const float keptNight = (k == 0 ? bridge.keptEffectRgb.r : k == 1 ? bridge.keptEffectRgb.g :
																				bridge.keptEffectRgb.b) *
			                        0.65f * nightMask;
			winNight[k] = std::lerp(physNight, keptNight, keepShare);
		}

		// Estimate: peak thunderstorm flash on window apertures (~0.90 linear -> ~0.85 gamma crisp electric blue-white).
		constexpr float kWindowLightningGain = 0.90f;
		SkySync::InteriorEmittanceAdjust emittance;
		emittance.active = true;
		emittance.dayColor = { winDay[0], winDay[1], winDay[2] };
		emittance.nightColor = { winNight[0], winNight[1], winNight[2] };
		emittance.lightningColor = {
			flashPlasma[0] * kWindowLightningGain * flashPulse,
			flashPlasma[1] * kWindowLightningGain * flashPulse,
			flashPlasma[2] * kWindowLightningGain * flashPulse
		};
		skySync->SetInteriorEmittanceAdjust(emittance);
		skySync->ApplyInteriorEmittanceNow();

		CS_LOG_EVERY_MS(L, 3000, spdlog::level::info,
			"Sky & Atmosphere: interior sync hour {:.2f}, weather {:08X} (ext {}), sunZ {:.3f}, cloudDeck {:.2f}, keep {:.2f}, winDay ({:.3f},{:.3f},{:.3f}), winNight ({:.4f},{:.4f},{:.4f}), flash {:.2f}, skylight {}",
			bridge.hour, bridge.current ? bridge.current->GetFormID() : 0u, bridge.fromExterior, liftedSunZ, cloudDeck.share, keepShare,
			winDay[0], winDay[1], winDay[2], winNight[0], winNight[1], winNight[2], flashPulse, hasSkylight);
	}

	void Atmosphere::UpdateGroundLight()
	{
		if (_inputs.interior) {
			if (_settings.syncExteriorWeatherIndoors)
				UpdateInteriorWeatherSync();
			else
				ReleaseGroundSun();
			return;
		}
		cs::weather::SetIndoorLightningSync(false);
		auto* skySync = SkySync::GetSingleton();
		skySync->SetInteriorEmittanceAdjust({});
		// The ground's sun and moon are this model's at the camera (W3.4 / W3.5), computed right after BuildParams so
		// _skySunZ, _skyMoon and _inputs.deckShare are current-frame with zero lag. VolumetricClouds binds its occlusion
		// cube directly to t25 at full opacity. Without Sky Sync or volumetric layers the game's light stays.
		const bool modelDirect = !_inputs.interior && _fixedSun.valid && skySync->IsEnabled() && CloudLayersReplaced() > 0.0f;
		_inputs.groundSunFromModel = modelDirect;
		_inputs.groundMoonFromModel = modelDirect;
		SkySync::SunlightAdjust groundSun;
		// The model's share of the ground's light (W3.7): keep_layers weathers keep their authored light.
		const float modelShare = 1.0f - std::clamp(_inputs.keptSkyBlend, 0.0f, 1.0f);
		_groundSunLight = {};
		if (modelDirect) {
			const auto transmittance = TransmittanceRgb(_inputs.cameraAltitudeKm, _skySunZ,
				MakeMedium(_settings, _inputs.weatherHaze, _inputs.aerosolFromDescription ? &_inputs.aerosol : nullptr));
			for (int k = 0; k < 3; ++k)
				_groundSunLight[k] = _inputs.sunIlluminance * transmittance[k];
			groundSun.absolute = true;
			groundSun.light = RE::NiColor{ _groundSunLight[0], _groundSunLight[1], _groundSunLight[2] };
			groundSun.share = modelShare;
		}
		SkySync::SunlightAdjust groundMoon;
		_groundMoonLight = {};
		if (modelDirect) {
			const auto transmittance = TransmittanceRgb(_inputs.cameraAltitudeKm, _inputs.moonDir.z,
				MakeMedium(_settings, _inputs.weatherHaze, _inputs.aerosolFromDescription ? &_inputs.aerosol : nullptr));
			for (int k = 0; k < 3; ++k)
				_groundMoonLight[k] = _skyMoon * transmittance[k];
			groundMoon.absolute = true;
			groundMoon.light = RE::NiColor{ _groundMoonLight[0], _groundMoonLight[1], _groundMoonLight[2] };
			groundMoon.share = modelShare;
		}
		skySync->SetSunlightAdjust(groundSun);
		skySync->SetMoonlightAdjust(groundMoon);

		// The ground's ambient (W3.5 step 1) is this model's light about the camera, the ambient texture the
		// fog and the clouds take their sky light from (read back a few frames late; Deck.hlsli SkyLight): the clear sky's
		// and the ground's mean radiance and first moment, under a cloud deck its share of the light under it (the deck's
		// texels carry no brightness scale, the clear ones the drawn sky's). A surface facing n gets the mean plus twice the
		// moment along n: the first order's irradiance over pi, the game's ambient colour (a uniform sky over an even ground
		// gives the sky's radiance facing up, the ground's facing down, their mean sideways). Sky Sync sets one colour per
		// axis outright, by the model's share (the kept weathers keep their own). The default since W3's switch-over.
		SkySync::AmbientAdjust ambient;
		_modelAmbientActive = !_inputs.interior && _ambientReadValid && skySync->IsEnabled();
		if (_modelAmbientActive) {
			// The deck's texels times the drawn sky's scale: pi times the sky brightness.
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
