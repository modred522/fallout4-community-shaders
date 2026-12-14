#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

// Dynamic weather state simulation (W6.1): pure logic with zero engine dependencies so it can be unit-tested offline.
// Covers three coupled phenomena (snow accumulation is intentionally excluded):
//   1. Thunderstorm lightning: multi-stroke frame-integrated optical envelope synced to the engine's lightning strikes
//      (Orville 1968, J. Atmos. Sci.; Thomason & Krider 1982, J. Atmos. Sci.; Rakov & Uman 2003, ch. 4; audited from
//      upstream Community Shaders PhysicalSky/LightningPulse.h).
//   2. Atmospheric boundary-layer wind gusts: mean-preserving 3-octave gust modulation and slow direction meander
//      (Wieringa 1973, QJRMS; WMO open-terrain turbulence intensity I_u ~ 0.15-0.25, convective storm up to 0.50).
//   3. Rain wetness & puddle accumulation ODE (for W6.2 Object Wetness Layer): analytical exponential integration of
//      surface film wetness, lagged puddle depth, and active raindrop impact rate with solar + wind drying (Penman
//      aerodynamic/radiative scaling) and game-hour jump handling.
namespace cs::weather
{
	namespace lightning
	{
		// Multi-stroke in-cloud optical envelope parameters:
		// - Rakov & Uman 2003, ch. 4 & 4.8: typical thunderstorm flashes contain 2-4 strokes spaced 90-160 ms apart
		//   with 40-200 ms continuing-current glow, giving total visible flash durations of ~0.35-0.60 s.
		// - Thomason & Krider 1982 (J. Atmos. Sci. 39:2051) & Light et al. 2001 (JGR 106, FORTE satellite): multiple
		//   Mie scattering inside 2-4 km thunderclouds temporally broadens each optical pulse to ~80-170 ms rather
		//   than a bare microsecond electrical current spike.
		struct PulseParameters
		{
			std::uint32_t count = 3;
			double duration = 0.165;   // seconds per optically broadened stroke + continuing-current tail (estimate)
			double interval = 0.135;   // seconds between stroke onsets (slight overlap preserves soft in-cloud afterglow)
			double decay = 0.72;       // geometric amplitude decay across subsequent strokes
			double leadScale = 1.0;    // optional pre-flash lead stroke amplitude (< 1 makes stroke #1 the brightest peak)
		};

		[[nodiscard]] inline double Duration(const PulseParameters& a_parameters) noexcept
		{
			if (a_parameters.count == 0)
				return 0.0;
			return static_cast<double>(a_parameters.count - 1u) * a_parameters.interval + a_parameters.duration;
		}

		// Integral of a single optically broadened in-cloud stroke over [0, a_time]: rapid 6% rise (~10 ms scattered
		// onset) followed by smooth exponential decay (exp(-2.6 u) shifted to 0 at a_duration). Integrating across each
		// display frame interval [begin, end] preserves total optical energy across 30-240 Hz while letting peak frames
		// reach ~0.72-0.92 of the calibrated peak intensity (vs ~0.13-0.30 for an unbroadened 32 ms bare-bolt spike).
		[[nodiscard]] inline double StrokeIntegral(double a_time, double a_duration) noexcept
		{
			if (!(a_duration > 0.0))
				return 0.0;
			const double t = std::clamp(a_time, 0.0, a_duration);
			const double rise = a_duration * 0.06;
			if (t <= rise)
				return t * t / (2.0 * rise);
			const double fall = a_duration - rise;
			const double u = (t - rise) / fall;
			constexpr double kDecayRate = 2.6;
			const double tail = std::exp(-kDecayRate);
			return rise * 0.5 + fall * (-std::expm1(-kDecayRate * u) / kDecayRate - tail * u) / (1.0 - tail);
		}

		// Frame-averaged optical envelope over [a_begin, a_end] in seconds since strike onset.
		[[nodiscard]] inline float Average(double a_begin, double a_end, const PulseParameters& a_parameters) noexcept
		{
			if (a_end <= a_begin || a_parameters.count == 0)
				return 0.0f;
			const bool hasPreFlash = a_parameters.leadScale < 0.999 && a_parameters.count >= 2u;
			double energy = 0.0;
			for (std::uint32_t i = 0; i < a_parameters.count; ++i) {
				const double start = static_cast<double>(i) * a_parameters.interval;
				if (start >= a_end)
					break;
				if (start + a_parameters.duration <= a_begin)
					continue;
				const double amp = (hasPreFlash && i == 0u) ?
				                       a_parameters.leadScale :
				                       std::pow(a_parameters.decay, static_cast<double>(hasPreFlash ? i - 1u : i));
				energy += amp *
				          (StrokeIntegral(a_end - start, a_parameters.duration) - StrokeIntegral(a_begin - start, a_parameters.duration));
			}
			return static_cast<float>(energy / (a_end - a_begin));
		}
	}

	// Physical ~25,000 K lightning plasma spectrum (N II / O II emission lines, Orville 1968 J. Atmos. Sci.; Uman 2001
	// "The Lightning Discharge"; matches upstream PhysicalSky Lightning.h {0.78, 0.82, 1.0}). Never reads authored
	// TESWeather::kLightningR/G/B colors.
	inline constexpr float kLightningPlasmaRgb[3]{ 0.78f, 0.85f, 1.0f };

	// Snapshot of this frame's dynamic weather simulation, published to renderers and FO4SharedDataCB.
	struct DynamicState
	{
		// Thunderstorm lightning (camera-relative km; +X east, +Y north, +Z up).
		bool lightningActive = false;
		bool lightningOverride = false;
		std::uint32_t lightningStrikeId = 0;
		float lightningRelKm[3]{};
		float lightningRadiusKm = 0.0f;
		float lightningColor[3]{ kLightningPlasmaRgb[0], kLightningPlasmaRgb[1], kLightningPlasmaRgb[2] };
		float lightningPulse = 0.0f;

		// Atmospheric boundary-layer wind at 10 m above ground (m/s, degrees clockwise from north).
		float effectiveWindSpeed = 0.0f;
		float effectiveWindDirection = 0.0f;
		float windVelX = 0.0f;    // east (+X), m/s
		float windVelY = 0.0f;    // north (+Y), m/s
		float gustFactor = 0.0f;  // 0..1 positive gust surge above mean wind

		// Rain & surface wetness (W6.2 consumer state; snow intentionally omitted).
		float rainIntensity = 0.0f;   // 0..1 instantaneous rain rate
		float wetness = 0.0f;         // 0..1 surface film / porous wetness
		float puddleWetness = 0.0f;   // 0..1 flat-surface puddle accumulation
		float rainRippleRate = 0.0f;  // 0..1 smoothed active raindrop impact rate
	};

	struct SimulationInput
	{
		float realDeltaSec = 0.0f;
		float gameHour = 0.0f;
		bool hasGameHour = false;
		bool interior = false;
		bool reset = false;

		// Engine lightning & precipitation inputs (read exclusively by src/World/Weather/Core.cpp).
		float engineFlash = 0.0f;
		std::uint64_t engineFlashTime = 0;
		float engineWetness = 0.0f;
		float rainIntensity = 0.0f;

		// Description & atmosphere context.
		float meanWindSpeed = 0.0f;      // m/s at 10 m (Description::windSpeed)
		float meanWindDirection = 0.0f;  // degrees clockwise from north (Description::windDirection)
		float windTurbulence = 0.0f;     // 0..1
		float windDirRangeDeg = 0.0f;    // degrees (full directional swing from weather record)
		float cloudBaseKm = 1.5f;
		float cloudThicknessKm = 2.5f;
		float cloudCoverage = 0.0f;
		float cameraZKm = 0.0f;
		float sunElevationSin = 0.0f;  // sin(sun elevation)

		// Horizontal unit forward vector (east, north) for biasing natural lightning strikes into the forward storm
		// hemisphere and anchoring camera-relative test strikes at strike onset.
		float cameraForwardXY[2]{ 0.0f, 1.0f };
		bool hasCameraForward = false;
	};

	class Simulation
	{
	public:
		// Advances the simulation by one frame.
		const DynamicState& Step(const SimulationInput& a_input) noexcept
		{
			constexpr float kPi = 3.14159265358979323846f;
			constexpr float kTwoPi = 2.0f * kPi;
			constexpr float kDegToRad = kPi / 180.0f;

			const float dt = std::clamp(std::isfinite(a_input.realDeltaSec) ? a_input.realDeltaSec : 0.0f, 0.0f, 0.5f);
			if (a_input.reset) {
				if (!_lightningOverrideActive)
					ClearActiveStrike();
				_lastEngineFlash = a_input.engineFlash;
				_lastEngineFlashTime = a_input.engineFlashTime;
			}

			// Compute game-hour advance so wait/sleep/fast-travel time jumps analytically advance wetness drying/wetting
			// without freezing wetness across an 8-hour rest. At FO4 default timescale (20), 1 game hour = 180 real sec.
			float gameAdvanceSec = 0.0f;
			if (a_input.hasGameHour && std::isfinite(a_input.gameHour)) {
				if (_hasLastGameHour) {
					float dHour = a_input.gameHour - _lastGameHour;
					if (dHour < -12.0f)
						dHour += 24.0f;
					else if (dHour > 12.0f)
						dHour -= 24.0f;
					// Only treat significant forward/backward jumps (> 0.05 h = 3 game min) as wait/sleep jumps;
					// regular gameplay frames advance smoothly with realDeltaSec.
					if (std::abs(dHour) > 0.05f)
						gameAdvanceSec = std::abs(dHour) * 180.0f;
				}
				_lastGameHour = a_input.gameHour;
				_hasLastGameHour = true;
			}

			if (!_initialized) {
				_initialized = true;
				const float seed = std::clamp(a_input.engineWetness, 0.0f, 1.0f);
				_state.wetness = seed;
				_state.puddleWetness = std::clamp(seed * 0.7f, 0.0f, 1.0f);
				_state.rainRippleRate = a_input.interior ? 0.0f : std::clamp(a_input.rainIntensity, 0.0f, 1.0f);
				_lastEngineFlash = a_input.engineFlash;
				_lastEngineFlashTime = a_input.engineFlashTime;
			}

			_windTime += static_cast<double>(dt);
			// Wrap slowly to keep trig precision high across multi-hour sessions without breaking continuity:
			// exact common period isn't required if kept well below 1e6 s; double has 53 bits of significand (~1e15).

			// ---- 1. Boundary-layer wind gusts (Wieringa 1973 / WMO open-terrain turbulence) ----
			{
				const float meanSpeed = (std::max)(a_input.meanWindSpeed, 0.0f);
				const float turb = std::clamp(a_input.windTurbulence, 0.0f, 1.0f);
				const float rain = a_input.interior ? 0.0f : std::clamp(a_input.rainIntensity, 0.0f, 1.0f);

				// Three incommensurate gust periods (7.3 s, 14.9 s, 29.3 s; zero DC mean, normalized to [-1, 1]).
				const double t = _windTime;
				const float speedWave =
					static_cast<float>(0.50 * std::sin(static_cast<double>(kTwoPi) * t / 7.3 + 0.4) +
									   0.35 * std::sin(static_cast<double>(kTwoPi) * t / 14.9 + 1.9) +
									   0.25 * std::sin(static_cast<double>(kTwoPi) * t / 29.3 + 4.1)) /
					1.10f;
				// Gust amplitude: open-terrain I_u ~ 0.18 in calm weather, up to 0.55 in convective rainstorms
				// (peak gust factor ~1.18x calm, ~1.55x thunderstorm; Wieringa 1973 / WMO gust factor G = 1 + 3 I_u).
				const float gustAmp = std::clamp(0.18f + 0.22f * turb + 0.18f * rain, 0.15f, 0.55f);
				const float effectiveSpeed = a_input.interior ? 0.0f : (std::max)(meanSpeed * (1.0f + gustAmp * speedWave), 0.0f);

				// Slow directional meander (19.7 s, 41.3 s; zero DC mean, normalized to [-1, 1]).
				const float dirWave = static_cast<float>(
					0.60 * std::sin(static_cast<double>(kTwoPi) * t / 19.7 + 1.1) +
					0.40 * std::sin(static_cast<double>(kTwoPi) * t / 41.3 + 3.2));
				const float dirHalfSpan = std::clamp(a_input.windDirRangeDeg * 0.5f, 4.0f, 25.0f);
				const float effectiveDir = WrapDegrees(a_input.meanWindDirection + (a_input.interior ? 0.0f : dirHalfSpan * dirWave));
				const float rad = effectiveDir * kDegToRad;

				_state.effectiveWindSpeed = effectiveSpeed;
				_state.effectiveWindDirection = effectiveDir;
				_state.windVelX = std::sin(rad) * effectiveSpeed;
				_state.windVelY = std::cos(rad) * effectiveSpeed;
				// Positive gust surge (0..1) above the mean wind, weighted by turbulence and storminess.
				const float stormScale = std::clamp(0.35f + 0.40f * turb + 0.35f * rain, 0.0f, 1.0f);
				_state.gustFactor = a_input.interior ? 0.0f : std::clamp(speedWave, 0.0f, 1.0f) * stormScale;
			}

			// ---- 2. Rain wetness & puddle accumulation ODE (for W6.2; no snow) ----
			{
				const float rain = a_input.interior ? 0.0f : std::clamp(a_input.rainIntensity, 0.0f, 1.0f);
				_state.rainIntensity = rain;
				if (_wetnessOverrideActive) {
					_state.wetness = _wetnessOverride[0];
					_state.puddleWetness = _wetnessOverride[1];
					_state.rainRippleRate = _wetnessOverride[2];
				} else {
					const float wetDt = (std::max)(dt, gameAdvanceSec);
					// Smooth active raindrop rate over ~0.25 s (snaps across game-hour jumps).
					if (gameAdvanceSec > 0.0f || wetDt <= 0.0f) {
						_state.rainRippleRate = rain;
					} else {
						const float alpha = 1.0f - std::exp(-wetDt / 0.25f);
						_state.rainRippleRate += (rain - _state.rainRippleRate) * alpha;
					}

					// Penman-scaled drying rate: base shade/night rate 1/240 s^-1 (estimate: ~4 min film dry in shade),
					// solar boost +1/120 s^-1 in direct clear sun (~80 s dry in sun), wind aerodynamic boost up to 2x.
					const float sunFactor = std::clamp(a_input.sunElevationSin * 2.0f, 0.0f, 1.0f) *
					                        (1.0f - 0.7f * std::clamp(a_input.cloudCoverage, 0.0f, 1.0f));
					const float windBoost = 1.0f + 0.05f * (std::min)(_state.effectiveWindSpeed, 20.0f);
					const float dryRate = ((1.0f / 240.0f) + (1.0f / 120.0f) * sunFactor) * windBoost;

					if (wetDt > 0.0f) {
						if (rain > 0.01f) {
							const float targetWet = std::clamp(0.35f + 0.65f * rain, 0.0f, 1.0f);
							if (_state.wetness < targetWet) {
								// Wetting timescale ~45 s at full rain (estimate for porous concrete/asphalt saturation).
								const float wetRate = (1.0f / 45.0f) * (0.25f + 0.75f * rain);
								_state.wetness = targetWet - (targetWet - _state.wetness) * std::exp(-wetRate * wetDt);
							} else {
								const float slowDry = dryRate * (1.0f - rain);
								_state.wetness = targetWet + (_state.wetness - targetWet) * std::exp(-slowDry * wetDt);
							}
						} else {
							_state.wetness *= std::exp(-dryRate * wetDt);
						}

						// Puddles fill only once surface film exceeds 0.35 and rain is falling, and drain/dry 2.5x slower.
						const float targetPuddle = (rain > 0.05f && _state.wetness > 0.35f) ? std::clamp((rain - 0.10f) / 0.75f, 0.0f, 1.0f) : 0.0f;
						if (_state.puddleWetness < targetPuddle) {
							const float fillRate = (1.0f / 110.0f) * rain;
							_state.puddleWetness = targetPuddle - (targetPuddle - _state.puddleWetness) * std::exp(-fillRate * wetDt);
						} else {
							const float drainRate = 0.40f * dryRate;
							_state.puddleWetness = targetPuddle + (_state.puddleWetness - targetPuddle) * std::exp(-drainRate * wetDt);
						}

						if (_state.wetness < 1e-4f)
							_state.wetness = 0.0f;
						if (_state.puddleWetness < 1e-4f)
							_state.puddleWetness = 0.0f;
						_state.wetness = std::clamp(_state.wetness, 0.0f, 1.0f);
						_state.puddleWetness = std::clamp(_state.puddleWetness, 0.0f, 1.0f);
					}
				}
			}

			// ---- 3. Thunderstorm lightning (synced 1:1 to engine strikes + deterministic test override) ----
			if (a_input.interior) {
				ClearActiveStrike();
				_lastEngineFlash = a_input.engineFlash;
				_lastEngineFlashTime = a_input.engineFlashTime;
				return _state;
			}

			if (_pendingTrigger) {
				_pendingTrigger = false;
				StartTriggeredStrike(a_input);
			} else if (!_lightningOverrideActive) {
				const bool timeChanged = a_input.engineFlashTime != 0 && a_input.engineFlashTime != _lastEngineFlashTime && a_input.engineFlash > 0.0f;
				const bool flashRose = a_input.engineFlash > 0.01f && (_lastEngineFlash <= 0.01f || a_input.engineFlash > _lastEngineFlash + 0.15f);
				if (timeChanged || flashRose)
					StartEngineStrike(a_input);
			}
			_lastEngineFlash = a_input.engineFlash;
			_lastEngineFlashTime = a_input.engineFlashTime;

			if (_state.lightningActive) {
				if (_lightningOverrideActive && _overrideHoldPulse > 0.0f) {
					_state.lightningPulse = _overrideHoldPulse;
				} else {
					const double totalDuration = lightning::Duration(_pulseParams);
					const double prevT = _strikeElapsed;
					// Ensure frame 1 evaluates a finite non-zero window even if dt == 0 (e.g. paused time or first frame).
					const double step = dt > 1e-5f ? static_cast<double>(dt) : (1.0 / 60.0);
					const double nextT = prevT + step;
					_strikeElapsed = nextT;
					if (prevT >= totalDuration) {
						ClearActiveStrike();
					} else {
						_state.lightningPulse = lightning::Average(prevT, nextT, _pulseParams);
					}
				}
			}

			return _state;
		}

		[[nodiscard]] const DynamicState& Current() const noexcept { return _state; }

		// Queues a deterministic strike for testing/capture.
		// a_azimuthDeg: degrees clockwise from camera forward (if a_relativeToCamera) or from world north.
		// a_distanceKm: horizontal distance from camera (km).
		// a_heightFrac: normalized height inside the low cloud layer [0..1].
		// a_holdPulse: > 0 holds steady peak pulse for 1:1 captures; <= 0 plays a real-time multi-stroke envelope.
		// a_radiusKm: finite emitter core radius (km); <= 0 picks cloud-thickness default.
		void TriggerLightning(float a_azimuthDeg, float a_distanceKm, float a_heightFrac = 0.45f, float a_holdPulse = 0.0f, float a_radiusKm = 0.0f,
			bool a_relativeToCamera = true) noexcept
		{
			_pendingTrigger = true;
			_triggerAzimuthDeg = a_azimuthDeg;
			_triggerDistanceKm = std::clamp(a_distanceKm, 0.4f, 30.0f);
			_triggerHeightFrac = std::clamp(a_heightFrac, 0.0f, 1.0f);
			_triggerHoldPulse = std::clamp(a_holdPulse, 0.0f, 4.0f);
			_triggerRadiusKm = a_radiusKm;
			_triggerRelativeToCamera = a_relativeToCamera;
		}

		void ClearLightningOverride() noexcept
		{
			_pendingTrigger = false;
			_lightningOverrideActive = false;
			_overrideHoldPulse = 0.0f;
			ClearActiveStrike();
		}

		void SetWetnessOverride(float a_wetness, float a_puddleWetness, float a_rainRippleRate) noexcept
		{
			_wetnessOverrideActive = true;
			_wetnessOverride[0] = std::clamp(a_wetness, 0.0f, 1.0f);
			_wetnessOverride[1] = std::clamp(a_puddleWetness, 0.0f, 1.0f);
			_wetnessOverride[2] = std::clamp(a_rainRippleRate, 0.0f, 1.0f);
		}

		void ClearWetnessOverride() noexcept { _wetnessOverrideActive = false; }

	private:
		[[nodiscard]] static float WrapDegrees(float a_deg) noexcept
		{
			const float wrapped = std::fmod(a_deg, 360.0f);
			return wrapped < 0.0f ? wrapped + 360.0f : wrapped;
		}

		[[nodiscard]] static std::uint32_t SplitMix32(std::uint32_t& a_state) noexcept
		{
			a_state += 0x9E3779B9u;
			std::uint32_t z = a_state;
			z = (z ^ (z >> 16)) * 0x85EBCA6Bu;
			z = (z ^ (z >> 13)) * 0xC2B2AE35u;
			return z ^ (z >> 16);
		}

		[[nodiscard]] static float Rand01(std::uint32_t& a_state) noexcept
		{
			return static_cast<float>(SplitMix32(a_state) >> 8) * (1.0f / 16777216.0f);
		}

		[[nodiscard]] static float CameraYawRad(const SimulationInput& a_input) noexcept
		{
			if (!a_input.hasCameraForward)
				return 0.0f;
			const float x = a_input.cameraForwardXY[0];
			const float y = a_input.cameraForwardXY[1];
			if (x * x + y * y < 1e-6f)
				return 0.0f;
			return std::atan2(x, y);  // 0 = +Y north, +pi/2 = +X east
		}

		void ClearActiveStrike() noexcept
		{
			_state.lightningActive = false;
			_state.lightningOverride = false;
			_state.lightningPulse = 0.0f;
			_state.lightningRadiusKm = 0.0f;
			_state.lightningRelKm[0] = 0.0f;
			_state.lightningRelKm[1] = 0.0f;
			_state.lightningRelKm[2] = 0.0f;
			_strikeElapsed = 0.0;
			_lightningOverrideActive = false;
			_overrideHoldPulse = 0.0f;
		}

		void StartEngineStrike(const SimulationInput& a_input) noexcept
		{
			constexpr float kPi = 3.14159265358979323846f;
			constexpr float kDegToRad = kPi / 180.0f;

			const std::uint32_t id = ++_nextStrikeId;
			std::uint32_t rng = id * 0x9E3779B9u ^ static_cast<std::uint32_t>(a_input.engineFlashTime ^ (a_input.engineFlashTime >> 32));
			if (rng == 0)
				rng = 0x517CC1B7u;

			// Multi-stroke in-cloud parameters (Rakov & Uman 2003 ch. 4 & 4.8; Thomason & Krider 1982; Light et al.
			// 2001 FORTE: 2-4 optically broadened strokes, 105-155 ms spacing, 130-195 ms duration including continuing
			// current tail; ~35% of flashes open with a dimmer leader pre-flash before the peak return stroke).
			_pulseParams.count = 2u + (SplitMix32(rng) % 3u);
			_pulseParams.duration = 0.130 + 0.065 * static_cast<double>(Rand01(rng));
			_pulseParams.interval = 0.105 + 0.050 * static_cast<double>(Rand01(rng));
			_pulseParams.decay = 0.65 + 0.15 * static_cast<double>(Rand01(rng));
			_pulseParams.leadScale = (_pulseParams.count >= 2u && Rand01(rng) < 0.35f) ? (0.45 + 0.20 * static_cast<double>(Rand01(rng))) : 1.0;

			// Placement (estimate): 75% biased into the camera's forward 140-degree storm sector so natural flashes are
			// frequently visible in the clouds ahead, 25% across the full 360 degrees for peripheral & water reflections.
			const float camYaw = CameraYawRad(a_input);
			const bool forwardBiased = a_input.hasCameraForward && Rand01(rng) < 0.75f;
			const float azimuthRad = forwardBiased ? camYaw + (Rand01(rng) * 2.0f - 1.0f) * (70.0f * kDegToRad) :
			                                         Rand01(rng) * (2.0f * kPi);
			// Horizontal distance 1.8..6.0 km (estimate: spans near-overhead thunderheads to mid-distance cloud banks).
			const float distKm = 1.8f + 4.2f * Rand01(rng);
			const float cloudBase = std::clamp(a_input.cloudBaseKm, 0.4f, 6.0f);
			const float cloudThick = std::clamp(a_input.cloudThicknessKm, 0.5f, 8.0f);
			// Krehbiel 1986: main negative charge layer sits in the lower-middle thundercloud (16-50% of cloud depth),
			// letting foreground dark cloud lobes silhouette sharply against glowing interior cloud crevices.
			const float altKm = std::clamp(cloudBase + (0.16f + 0.34f * Rand01(rng)) * cloudThick, 0.6f, 8.0f);
			const float relZKm = altKm - (std::max)(a_input.cameraZKm, 0.0f);
			// Effective optical core radius of horizontally branched intracloud spider/leader network (Thomason & Krider
			// 1982; Rakov & Uman 2003 ch. 9: horizontal discharge spans 1-3 km; estimate: 0.65-1.05 km core radius
			// illuminates a wide 3D swath of surrounding thunderhead billows without clipping the center).
			const float radiusKm = std::clamp(0.32f * cloudThick, 0.65f, 1.05f);

			_state.lightningActive = true;
			_state.lightningOverride = false;
			_state.lightningStrikeId = id;
			_state.lightningRelKm[0] = std::sin(azimuthRad) * distKm;
			_state.lightningRelKm[1] = std::cos(azimuthRad) * distKm;
			_state.lightningRelKm[2] = relZKm;
			_state.lightningRadiusKm = radiusKm;
			_state.lightningColor[0] = kLightningPlasmaRgb[0];
			_state.lightningColor[1] = kLightningPlasmaRgb[1];
			_state.lightningColor[2] = kLightningPlasmaRgb[2];
			_state.lightningPulse = 0.0f;
			_strikeElapsed = 0.0;
			_lightningOverrideActive = false;
			_overrideHoldPulse = 0.0f;
		}

		void StartTriggeredStrike(const SimulationInput& a_input) noexcept
		{
			constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
			const std::uint32_t id = ++_nextStrikeId;
			const float azimuthRad = (_triggerRelativeToCamera ? CameraYawRad(a_input) : 0.0f) + _triggerAzimuthDeg * kDegToRad;
			const float cloudBase = std::clamp(a_input.cloudBaseKm, 0.4f, 6.0f);
			const float cloudThick = std::clamp(a_input.cloudThicknessKm, 0.5f, 8.0f);
			const float altKm = std::clamp(cloudBase + _triggerHeightFrac * cloudThick, 0.5f, 9.0f);
			const float relZKm = altKm - (std::max)(a_input.cameraZKm, 0.0f);
			const float radiusKm = _triggerRadiusKm > 0.0f ? std::clamp(_triggerRadiusKm, 0.15f, 4.0f) : std::clamp(0.32f * cloudThick, 0.65f, 1.05f);

			_pulseParams = {};
			_state.lightningActive = true;
			_state.lightningOverride = true;
			_state.lightningStrikeId = id;
			_state.lightningRelKm[0] = std::sin(azimuthRad) * _triggerDistanceKm;
			_state.lightningRelKm[1] = std::cos(azimuthRad) * _triggerDistanceKm;
			_state.lightningRelKm[2] = relZKm;
			_state.lightningRadiusKm = radiusKm;
			_state.lightningColor[0] = kLightningPlasmaRgb[0];
			_state.lightningColor[1] = kLightningPlasmaRgb[1];
			_state.lightningColor[2] = kLightningPlasmaRgb[2];
			_state.lightningPulse = _triggerHoldPulse > 0.0f ? _triggerHoldPulse : 0.0f;
			_strikeElapsed = 0.0;
			_lightningOverrideActive = true;
			_overrideHoldPulse = _triggerHoldPulse;
		}

		DynamicState _state{};
		bool _initialized = false;
		double _windTime = 0.0;
		float _lastGameHour = 0.0f;
		bool _hasLastGameHour = false;

		std::uint32_t _nextStrikeId = 0;
		float _lastEngineFlash = 0.0f;
		std::uint64_t _lastEngineFlashTime = 0;
		lightning::PulseParameters _pulseParams{};
		double _strikeElapsed = 0.0;

		bool _pendingTrigger = false;
		bool _lightningOverrideActive = false;
		float _triggerAzimuthDeg = 0.0f;
		float _triggerDistanceKm = 3.5f;
		float _triggerHeightFrac = 0.45f;
		float _triggerHoldPulse = 0.0f;
		float _triggerRadiusKm = 0.0f;
		bool _triggerRelativeToCamera = true;
		float _overrideHoldPulse = 0.0f;

		bool _wetnessOverrideActive = false;
		float _wetnessOverride[3]{};
	};
}
