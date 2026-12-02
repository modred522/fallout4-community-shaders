#include "Atmosphere.h"

#include <limits>
#include <mutex>

#include "Celestial.h"
#include "CloudShadows.h"
#include "LightLimitFix.h"
#include "Log.h"
#include "LogThrottle.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "Render/Annotation.h"
#include "Render/ComputePasses.h"
#include "Render/Engine.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameProfiler.h"
#include "Render/FrameState.h"
#include "Render/RenderHooks.h"
#include "Render/RendererContext.h"
#include "Render/ShaderInjection.h"
#include "Render/SharedData.h"
#include "Render/SharedDataLayout.h"
#include "Render/SkyReflectionCube.h"
#include "Render/SubstrateSlots.h"
#include "SkySync.h"
#include "Telemetry/Telemetry.h"
#include "Utils/CSUtil.h"
#include "VolumetricShadows.h"
#include "World/Moon.h"
#include "World/Sky.h"
#include "World/SunPlacement.h"

#include "RE/T/TES.h"
#include "RE/T/TESObjectCELL.h"

#include <DearModdingUI/Client.h>
#include <d3d11.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <functional>
#include <stdexcept>
#include <string>
#include <unordered_map>

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.atmosphere");
		namespace at = atmosphere;

		constexpr auto kLutPath = L"Data\\Shaders\\FO4\\Atmosphere\\LutCS.hlsl";
		constexpr auto kAerialPath = L"Data\\Shaders\\FO4\\Atmosphere\\AerialCS.hlsl";
		constexpr auto kFroxelPath = L"Data\\Shaders\\FO4\\Atmosphere\\FroxelCS.hlsl";
		constexpr auto kCloudsPath = L"Data\\Shaders\\FO4\\Atmosphere\\CloudsCS.hlsl";
		constexpr auto kSkyFogPath = L"Data\\Shaders\\FO4\\Atmosphere\\SkyFogCS.hlsl";
		// The host's sky reflection cube is in world directions (checked in game against the drawn sky).
		constexpr float kSkyCubeSign = 1.0f;
		// Volumetric quality presets: tile pixels and depth slices.
		constexpr std::array<std::pair<UINT, UINT>, 3> kFroxelPresets{ { { 24, 48 }, { 16, 64 }, { 12, 96 } } };
		constexpr UINT kMaxAdaptiveExtra = 16;

		// Halton sequence for the per-frame froxel jitter.
		float Halton(std::uint32_t a_index, std::uint32_t a_base)
		{
			float result = 0.0f;
			float fraction = 1.0f / a_base;
			while (a_index > 0) {
				result += fraction * (a_index % a_base);
				a_index /= a_base;
				fraction /= a_base;
			}
			return result;
		}
		// Model.hlsli: the consumers draw the feature only when this marker is set.
		constexpr float kProducedMarker = 1234.5f;
		constexpr float kPi = 3.14159265f;
		// FO4 world units: 1 unit is 1.428 cm, so 70000 units make a kilometre.
		constexpr float kUnitsToKm = 1.0f / 70000.0f;
		// Earth (Hillaire 2020 defaults), km.
		constexpr float kBottomRadius = 6360.0f;
		constexpr float kTopRadius = 6460.0f;
		constexpr float kRayleighScaleHeight = 8.0f;
		constexpr float kMieScaleHeight = 1.2f;
		constexpr float kMieScattering = 3.996e-3f;
		constexpr float kMieAbsorption = 4.4e-4f;
		constexpr float kMieG = 0.8f;
		constexpr float kOzoneCenter = 25.0f;
		constexpr float kOzoneHalfWidth = 15.0f;
		constexpr float kRayleigh[3]{ 5.802e-3f, 13.558e-3f, 33.1e-3f };
		constexpr float kOzone[3]{ 0.650e-3f, 1.881e-3f, 0.085e-3f };
		// Distance (world units) at which the weather's fog reaches half its density for a haze multiplier of 1. NAC keeps
		// the fog far distance at 600000 for every weather and sets density through the fog power (clear 0.32, overcast
		// 0.28, rain 0.19, fog 0.08), so the half distance is the visibility measure; NAC clear gives about 70000.
		constexpr float kReferenceFogHalf = 70000.0f;
		// Sky radiance the game's ambient implies: an up-facing surface's ambient color equals the sky's cosine-weighted
		// irradiance over pi, and FO4 radiance carries pi (no 1/pi in its lights), so the sky's mean radiance is about pi
		// times that color, of which the sky (not the bounce) supplies about this share; 0.65 matches the stock sky at a
		// clear NAC noon with exposure locked (2026-11-29).
		constexpr float kAmbientSkyShare = 0.65f;

		winrt::com_ptr<ID3D11ComputeShader> Compile(std::string_view a_name, const char* a_entry, const wchar_t* a_path = kLutPath, const cs::util::ShaderDefines& a_defines = {})
		{
			auto shader = cs::util::CompileShaderAs<ID3D11ComputeShader>(a_path, a_defines, a_entry);
			if (shader)
				cs::util::detail::SetShaderName(shader.get(), a_name);
			else
				L->error("Sky & Atmosphere: {} did not compile", a_name);
			return shader;
		}

		UINT Groups(UINT a_size, UINT a_group)
		{
			return (a_size + a_group - 1) / a_group;
		}

		float Luminance(float a_r, float a_g, float a_b)
		{
			return 0.2126f * a_r + 0.7152f * a_g + 0.0722f * a_b;
		}

		float Dot(const DirectX::XMFLOAT3& a_a, const DirectX::XMFLOAT3& a_b)
		{
			return a_a.x * a_b.x + a_a.y * a_b.y + a_a.z * a_b.z;
		}

		// The atmosphere's medium: the one source of the parameter rows 1-5 (the shaders' MakeParams) and of the CPU twins
		// of the LUTs below, so a medium the weather drives reaches the calibration and the brightness match too.
		struct Medium
		{
			float rayleigh[3];  // scattering per km
			float rayleighScaleHeight;
			float mieScattering, mieAbsorption;  // per km
			float mieScaleHeight, mieG;
			float ozone[3];  // absorption per km
			float ozoneCenter, ozoneHalfWidth;
			float groundAlbedo;
		};

		Medium MakeMedium(float a_haze, float a_ozone, float a_groundAlbedo)
		{
			return { { kRayleigh[0], kRayleigh[1], kRayleigh[2] }, kRayleighScaleHeight, kMieScattering * a_haze, kMieAbsorption * a_haze, kMieScaleHeight, kMieG,
				{ kOzone[0] * a_ozone, kOzone[1] * a_ozone, kOzone[2] * a_ozone }, kOzoneCenter, kOzoneHalfWidth, a_groundAlbedo };
		}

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

		// CPU twin of the transmittance LUT (luminance only), for calibrating the sun and moon illuminance.
		float TransmittanceLuminance(float a_altitudeKm, float a_mu, const Medium& a_medium)
		{
			const float r = kBottomRadius + (std::max)(a_altitudeKm, 0.001f);
			const float horizonMu = -std::sqrt((std::max)(1.0f - (kBottomRadius * kBottomRadius) / (r * r), 0.0f));
			if (a_mu < horizonMu)
				return 0.0f;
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
			return Luminance(std::exp(-depth[0]), std::exp(-depth[1]), std::exp(-depth[2]));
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

		// Distance at which the weather's fog (FNAM: near, far, power for day and night) reaches half: fog grows as
		// ((d - near) / (far - near))^power. Day or night by the sun's height.
		float FogHalfDistance(const RE::TESWeather* a_weather, float a_day)
		{
			if (!a_weather)
				return 0.0f;
			const auto half = [](float a_near, float a_far, float a_power) {
				return a_near + (std::max)(a_far - a_near, 0.0f) * std::pow(0.5f, 1.0f / (std::max)(a_power, 0.01f));
			};
			const float day = half(a_weather->fogData[0], a_weather->fogData[1], a_weather->fogData[4]);
			const float night = half(a_weather->fogData[2], a_weather->fogData[3], a_weather->fogData[5]);
			return std::lerp(night, day, a_day);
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

		// Saturation of the current authored upper sky color. Weather flags cannot tell overcast apart (NAC flags its
		// clear weathers cloudy); a grey authored sky is the artist's overcast, rain or fog.
		float SkySaturation(const RE::Sky& a_sky)
		{
			const auto& c = a_sky.skyColor[RE::TESWeather::kSkyUpper];
			const float high = (std::max)({ c.r, c.g, c.b });
			const float low = (std::min)({ c.r, c.g, c.b });
			return high > 1e-4f ? (high - low) / high : 0.0f;
		}

		// 1 for cloudy, rainy and snowy weathers (DATA flags 0x2, 0x4, 0x8): the clear-sky model cannot light a sky under
		// cloud cover or precipitation until volumetric clouds and fog exist, so those keep their authored sky. NAC
		// flags its clear weathers pleasant (0x1); its rain sky is teal, which the saturation test alone passes.
		float CoveredWeather(const RE::TESWeather* a_weather)
		{
			if (!a_weather)
				return 0.0f;
			const auto flags = static_cast<std::uint8_t>(a_weather->weatherData[static_cast<int>(RE::TESWeather::WeatherData::kFlags)]);
			return (flags & (0x2 | 0x4 | 0x8)) ? 1.0f : 0.0f;
		}

		float SmoothStep(float a_from, float a_to, float a_x)
		{
			const float t = std::clamp((a_x - a_from) / (a_to - a_from), 0.0f, 1.0f);
			return t * t * (3.0f - 2.0f * t);
		}

		// 1 for weathers whose daytime sky or fog is tinted away from blue (radiation fog and storms: yellow-green): the
		// clear-sky model would paint them blue. Read from the record's day colors, so a sunset's orange never counts.
		float TintedWeather(const RE::TESWeather* a_weather)
		{
			if (!a_weather)
				return 0.0f;
			const auto tint = [](std::uint32_t a_rgba) {
				const float r = (a_rgba & 0xFF) / 255.0f, g = ((a_rgba >> 8) & 0xFF) / 255.0f, b = ((a_rgba >> 16) & 0xFF) / 255.0f;
				const float high = (std::max)({ r, g, b }), low = (std::min)({ r, g, b });
				if (high < 1e-3f || high - low < 1e-3f)
					return 0.0f;
				float hue = high == r ? (g - b) / (high - low) : high == g ? 2.0f + (b - r) / (high - low) :
				                                                             4.0f + (r - g) / (high - low);
				hue = std::fmod(hue * 60.0f + 360.0f, 360.0f);
				// Skies and their haze sit around 215 degrees (cyan to violet-blue).
				const float away = (std::max)(std::abs(hue - 215.0f) - 45.0f, 0.0f);
				return SmoothStep(0.15f, 0.3f, (high - low) / high) * SmoothStep(10.0f, 40.0f, away);
			};
			const auto day = static_cast<std::size_t>(RE::TESWeather::ColorTime::kDay);
			return (std::max)(tint(a_weather->colorData[RE::TESWeather::kSkyUpper][day]), tint(a_weather->colorData[RE::TESWeather::kFogNear][day]));
		}

		// The volumetric clouds' weather classes (plan v7 step 5); kKeep keeps the weather's own 2D layers (radiation storms,
		// dust and other tinted skies).
		enum CloudClass : std::uint32_t
		{
			kClear,
			kFair,
			kCloudy,
			kVeryCloudy,
			kBrightOvercast,
			kOvercast,
			kDarkOvercast,
			kRain,
			kSnow,
			kKeep,
			kCloudClassCount
		};
		constexpr std::array<const char*, kCloudClassCount> kCloudClassNames{ "clear", "fair", "cloudy", "very cloudy", "bright overcast", "overcast", "dark overcast", "rain", "snow", "2D layers" };

		struct WeatherClassEntry
		{
			std::string_view file;
			RE::TESFormID localID;
			CloudClass cloudClass;
		};
		// The Commonwealth's weathers by the look of their authored 2D skies (NAC's names first: NAC overrides most of the base
		// game's and adds its own; SkinTests runs/20261201-170952_weathers_map): NAC's clear sky has no clouds at all, its clear
		// a few small cumulus, cloudy and half clear cumulus with blue between, very cloudy a mostly covered sky, the overcasts
		// and fog a grey deck (the bright and sunny ones thinner, the dark ones and the dark sky thick and low; one class drew
		// NAC's thirteen overcasts as one deck), rain and snow a low deck. Weathers not listed fall back to their flags.
		constexpr WeatherClassEntry kWeatherClasses[]{
			{ "Fallout4.esm", 0x1D670E, kClear },         // NAC_ClearSky / CommonwealthClearestSkies
			{ "Fallout4.esm", 0x02B52A, kFair },          // NAC_Clear / CommonwealthClear
			{ "Fallout4.esm", 0x1CC186, kFair },          // NAC_Mist / CommonwealthMisty
			{ "Fallout4.esm", 0x1C8556, kOvercast },      // NAC_Overcast / CommonwealthOvercast
			{ "Fallout4.esm", 0x1C3473, kOvercast },      // NAC_Fog / CommonwealthFoggy
			{ "Fallout4.esm", 0x1E5E60, kDarkOvercast },  // CommonwealthDarkSkies
			{ "Fallout4.esm", 0x2385FB, kDarkOvercast },  // CommonwealthDarkSkies2
			{ "Fallout4.esm", 0x226448, kDarkOvercast },  // CommonwealthDarkSkies3
			{ "Fallout4.esm", 0x1CA7E4, kRain },          // NAC_Rain / CommonwealthRain
			{ "Fallout4.esm", 0x1CD096, kRain },          // NAC_MistyRainy / CommonwealthMistyRainy
			{ "Fallout4.esm", 0x1C3D5E, kKeep },          // NAC_Radstorm / CommonwealthGSRadstorm
			{ "Fallout4.esm", 0x0F1033, kKeep },          // NAC_RadFog / CommonwealthGSOvercast
			{ "Fallout4.esm", 0x1BD481, kKeep },          // CommonwealthGSFoggy
			{ "Fallout4.esm", 0x1EB2FF, kKeep },          // CommonwealthPolluted
			{ "Fallout4.esm", 0x1F61A1, kKeep },          // CommonwealthDusty
			{ "DLCCoast.esm", 0x009962, kFair },          // DLC03_ClearWeather
			{ "DLCCoast.esm", 0x045F6F, kFair },          // DLC03_ClearWeatherFast
			{ "DLCCoast.esm", 0x0074FA, kRain },          // DLC03_RainWeather
			{ "DLCCoast.esm", 0x0074F5, kKeep },          // DLC03_RadMistWeather
			{ "DLCCoast.esm", 0x05D0C4, kKeep },          // dlc03_radmistweatherFast
			{ "DLCCoast.esm", 0x007FBA, kKeep },          // DLC03_RadFogWeather
			{ "DLCCoast.esm", 0x0074C6, kKeep },          // DLC03_RadStorm
			{ "DLCNukaWorld.esm", 0x007E3B, kFair },      // DLC04NukaWorldClear
			{ "DLCNukaWorld.esm", 0x0367CA, kFair },      // DLC04NukaWorldClearDusty
			{ "DLCNukaWorld.esm", 0x030ACD, kRain },      // DLC04NukaWorldRain
			{ "DLCNukaWorld.esm", 0x030ACE, kKeep },      // DLC04NukaWorldDust
			{ "NAC.esp", 0x00B720, kDarkOvercast },       // NAC_DarkSky
			{ "NAC.esp", 0x01B9FD, kFair },               // NAC_SpringLitetFog
			{ "NAC.esp", 0x040CD2, kVeryCloudy },         // NAC_CloudyMist (a hazy blue sky with cloud masses: fair cumulus looked pasted on, a deck hid the blue)
			{ "NAC.esp", 0x040CD3, kFair },               // NAC_MistyLight
			{ "NAC.esp", 0x03746A, kFair },               // NAC_SunnyFog
			{ "NAC.esp", 0x0098B8, kFair },               // NAC_FoggyLight
			{ "NAC.esp", 0x040CB0, kCloudy },             // NAC_HalfClear
			{ "NAC.esp", 0x009111, kCloudy },             // NAC_Cloudy
			{ "NAC.esp", 0x00B721, kVeryCloudy },         // NAC_VeryCloudy
			{ "NAC.esp", 0x040CAE, kVeryCloudy },         // NAC_HalfOvercast
			{ "NAC.esp", 0x011A0E, kBrightOvercast },     // NAC_SunnyClearOvercast
			{ "NAC.esp", 0x0081CD, kBrightOvercast },     // NAC_SunnyOvercast
			{ "NAC.esp", 0x00DD24, kDarkOvercast },       // NAC_SunnyDarkOvercast
			{ "NAC.esp", 0x011A10, kBrightOvercast },     // NAC_BrightOvercast
			{ "NAC.esp", 0x00B71F, kDarkOvercast },       // NAC_DarkOvercast
			{ "NAC.esp", 0x01C198, kOvercast },           // NAC_LowSkyOvercast
			{ "NAC.esp", 0x02B597, kOvercast },           // NAC_MistyOvercast
			{ "NAC.esp", 0x0392DA, kRain },               // NAC_VeryDarkOvercast
			{ "NAC.esp", 0x014F4E, kRain },               // NAC_HeavyRain
			{ "NAC.esp", 0x040CB4, kRain },               // NAC_DarkRain
			{ "NAC.esp", 0x008976, kRain },               // NAC_ThunderRain
			{ "NAC.esp", 0x040CB5, kRain },               // NAC_Thunderstorm
			{ "NAC.esp", 0x040CB8, kRain },               // NAC_VeryCloudyRain
			{ "NAC.esp", 0x040CB3, kSnow },               // NAC_Snow
			{ "NAC.esp", 0x040CB2, kSnow },               // NAC_SnowStorm
			{ "NAC.esp", 0x040CB1, kSnow },               // NAC_SnowFog
			{ "NAC.esp", 0x0449AA, kSnow },               // NAC_SnowMist
			{ "NAC.esp", 0x03746E, kKeep },               // NAC_RadAcidRain
			{ "NAC.esp", 0x03FD6C, kKeep },               // NAC_RadRedStorm
			{ "NAC.esp", 0x040CA9, kKeep },               // NAC_RadFireStorm
			{ "NAC.esp", 0x040CAB, kKeep },               // NAC_RadUltraRadstorm
			{ "NAC.esp", 0x040CAD, kKeep },               // NAC_RadFallout
			{ "NAC.esp", 0x040CAF, kKeep },               // NAC_RadPolluted
			{ "NAC.esp", 0x040CB6, kKeep },               // NAC_RadSulfurStorm
			{ "NAC.esp", 0x040CB7, kKeep },               // NAC_RadWarp
		};

		CloudClass WeatherCloudClass(const RE::TESWeather* a_weather)
		{
			if (!a_weather)
				return kFair;
			static std::unordered_map<RE::TESFormID, CloudClass> table;
			static bool built = false;
			if (!built) {
				if (auto* handler = RE::TESDataHandler::GetSingleton()) {
					for (const auto& entry : kWeatherClasses) {
						if (const auto id = handler->LookupFormID(entry.localID, entry.file); id != 0)
							table.emplace(id, entry.cloudClass);
					}
					built = true;
				}
			}
			if (const auto it = table.find(a_weather->GetFormID()); it != table.end())
				return it->second;
			const auto flags = static_cast<std::uint8_t>(a_weather->weatherData[static_cast<int>(RE::TESWeather::WeatherData::kFlags)]);
			if (flags & 0x4)
				return kRain;
			if (flags & 0x8)
				return kSnow;
			if (flags & 0x2)
				return kCloudy;
			return kFair;
		}

		// Raises a direction's elevation by up to a_lift radians around the horizon (full from -10 to +2 degrees,
		// none below -20 or above +15).
		DirectX::XMFLOAT3 LiftNearHorizon(const DirectX::XMFLOAT3& a_dir, float a_lift)
		{
			const float elevation = std::asin(std::clamp(a_dir.z, -1.0f, 1.0f));
			constexpr float kDegree = 3.14159265f / 180.0f;
			const float weight = SmoothStep(-20.0f * kDegree, -10.0f * kDegree, elevation) * (1.0f - SmoothStep(2.0f * kDegree, 15.0f * kDegree, elevation));
			const float lifted = elevation + a_lift * weight;
			const float horizontal = std::sqrt(a_dir.x * a_dir.x + a_dir.y * a_dir.y);
			const float scale = horizontal > 1e-5f ? std::cos(lifted) / horizontal : 0.0f;
			return { a_dir.x * scale, a_dir.y * scale, std::sin(lifted) };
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

	namespace
	{
		// The first cloud provider: the game's 2D cloud layers, projected from Cloud Shadows' occlusion cube.
		class LayerCloudProvider final : public atmosphere::CloudProvider
		{
		public:
			bool Create()
			{
				_shader = Compile("Atmosphere/CloudShadowFromLayers.CS", "CS_CloudShadowFromLayers", kCloudsPath);
				_cb = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<CB>());
				_cb->SetName("Atmosphere/CloudMap.Buffer");
				return _shader != nullptr;
			}
			std::string_view Name() const override { return "Game cloud layers"; }
			bool Available() const override { return _shader && CloudShadows::GetSingleton()->GetOcclusionSRV(); }
			void RenderShadowSlice(ID3D11DeviceContext* a_context, const atmosphere::CloudMapView& a_view, UINT a_firstRow, UINT a_rows) override
			{
				const CB data{ .map = { a_view.originX, a_view.originY, a_view.extent, static_cast<float>(a_view.size) },
					.slice = { a_view.cameraX, a_view.cameraY, static_cast<float>(a_firstRow), static_cast<float>(a_rows) },
					// Cloud Shadows' opacity, so the air is shadowed as the ground is.
					.sun = { a_view.sunX, a_view.sunY, a_view.sunZ, CloudShadows::GetSingleton()->GetOpacity() } };
				_cb->Update(data);
				ID3D11Buffer* buffer = _cb->CB();
				a_context->CSSetConstantBuffers(0, 1, &buffer);
				ID3D11ShaderResourceView* cube = CloudShadows::GetSingleton()->GetOcclusionSRV();
				a_context->CSSetShaderResources(0, 1, &cube);
				ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
				a_context->CSSetSamplers(0, 1, &sampler);
				ID3D11UnorderedAccessView* uav = a_view.uav;
				a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
				a_context->CSSetShader(_shader.get(), nullptr, 0);
				a_context->Dispatch(Groups(a_view.size, 8), Groups(a_rows, 8), 1);
				uav = nullptr;
				a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
				cube = nullptr;
				a_context->CSSetShaderResources(0, 1, &cube);
			}

		private:
			using CB = atmosphere::CloudLayerShadowConstants;
			winrt::com_ptr<ID3D11ComputeShader> _shader;
			std::unique_ptr<buffer::ConstantBuffer> _cb;
		};
	}

	Atmosphere* Atmosphere::GetSingleton()
	{
		static Atmosphere instance;
		return &instance;
	}

	bool Atmosphere::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	void Atmosphere::Load()
	{
		if (!cs::engine::RegisterFeatureShaderBindings(*this, [this](cs::engine::ShaderReplacementRegistration& a_registration) {
				using Target = cs::engine::ShaderInjectionTarget;
				const auto target = a_registration.targetId;
				if (target == Target::kBsSky || target == Target::kBsdfComposite || target == Target::kEffect || target == Target::kDistantTree || target == Target::kBsWater) {
					a_registration.bind = [this](ID3D11DeviceContext* a_context) { BindConsumers(a_context); };
					// The sky keeps its ATMOSPHERE branch while the feature is off; the marker then holds it on the stock colors.
					a_registration.bindWhileDisabled = true;
				}
			})) {
			FailLoad(std::string(GetRegistrationFailureMessage()));
			return;
		}
		// The sky as drawn, for the sky-matched fog color (Fog.hlsli SkyMatch).
		_skyCubeConsumer = cs::engine::RegisterSkyReflectionCubeConsumer(*this, "Atmosphere", [this] {
			return IsEnabled() && (_settings.skyMatchedFog > 0.0f || _settings.skyMatchedHaze > 0.0f);
		});
		if (!_skyCubeConsumer)
			L->warn("Sky & Atmosphere: no sky reflection cube; the fog keeps its own colors.");
		// Before the sky reflection cube (default priority) draws the sky at the same hook.
		if (!cs::engine::RegisterPreWaterUpdate(*this, [this] { OnFrame(); }, cs::engine::HookPriority::Early)) {
			FailLoad("Sky & Atmosphere needs the water-update render hook.");
			return;
		}
		// Interiors run no water update; the prepass hook (before the shared data upload) covers them, once a frame.
		if (!cs::engine::RegisterPreDeferredPrePass(*this, [this] { OnFrame(); }, cs::engine::HookPriority::Early))
			L->warn("Sky & Atmosphere: no prepass hook; interiors keep the stock fog.");
		// Cloud providers that draw their own clouds composite them over the sky here (none does yet).
		cs::engine::RegisterPostForwardSky(*this, [this] {
			if (!CanRun() || !_produced.load(std::memory_order_acquire))
				return;
			auto* context = cs::engine::GetImmediateContext();
			if (!context)
				return;
			if (_volumetricClouds && _volumetricClouds->Traced())
				_volumetricClouds->Composite(context);
			if (_cloudProvider && _cloudProvider->RendersSky())
				_cloudProvider->RenderSky(context);
		});
		// Cloud Shadows fills its occlusion cube from the 2D layers with the sky (and clears the rest at the prepass); where
		// the volumetric clouds replace the layers, they write it before the lights, so every receiver takes their shadows.
		// The bright sources take the 2D layers' share from the cube first, while it still holds the layers as drawn.
		cs::engine::RegisterPostDeferredPrePass(
			*this, [this] {
				auto* context = cs::engine::GetImmediateContext();
				if (!CanRun() || _inputs.interior || !context)
					return;
				const auto* cloudShadows = CloudShadows::GetSingleton();
				if (_brightSources && _produced.load(std::memory_order_acquire))
					_brightSources->SampleLayers(context, _celestialSources, cloudShadows->GetOcclusionSRV());
				if (!_volumetricClouds || CloudLayersReplaced() <= 0.0f)
					return;
				const auto target = cloudShadows->GetOcclusionTarget();
				_volumetricClouds->WriteLayerShadows(context, target.uav, target.size);
			},
			cs::engine::HookPriority::Late);
		if (!cs::engine::RegisterPreDeferredComposite(*this, [this] { OnPreComposite(); }))
			L->warn("Sky & Atmosphere: no deferred-composite hook; the stock fog stays.");
		_registrationsReady.store(true, std::memory_order_release);
	}

	void Atmosphere::OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device)
	{
		if (!_registrationsReady || !a_device)
			return;
		try {
			_failed = !CreateResources(a_device);
		} catch (const std::exception& e) {
			L->error("Sky & Atmosphere: resource setup failed: {}", e.what());
			_failed = true;
		}
		if (_failed)
			L->error("Sky & Atmosphere is off: the stock sky stays.");
	}

	bool Atmosphere::CompilePasses()
	{
		const cs::util::ShaderDefines froxelDefines{ { "FO4CS_SUBSTRATE", "1" }, { "VOLUMETRIC_SHADOWS", "1" } };
		auto transmittance = Compile("Atmosphere/Transmittance.CS", "CS_Transmittance");
		auto multiScattering = Compile("Atmosphere/MultiScattering.CS", "CS_MultiScattering");
		auto skyView = Compile("Atmosphere/SkyView.CS", "CS_SkyView");
		auto ambient = Compile("Atmosphere/SkyAmbient.CS", "CS_SkyAmbient");
		auto aerial = Compile("Atmosphere/AerialPerspective.CS", "CS_AerialPerspective", kAerialPath, { { "FO4CS_SUBSTRATE", "1" } });
		auto inject = Compile("Atmosphere/FroxelInject.CS", "CS_FroxelInject", kFroxelPath, froxelDefines);
		auto integrate = Compile("Atmosphere/FroxelIntegrate.CS", "CS_FroxelIntegrate", kFroxelPath, froxelDefines);
		auto skyFog = Compile("Atmosphere/SkyFogCube.CS", "CS_SkyFogCube", kSkyFogPath);
		// At startup a missing pass turns its consumer off; a reload keeps the previous set unless all compile.
		const bool complete = transmittance && multiScattering && skyView && ambient && aerial && inject && integrate && skyFog;
		if (!complete && _transmittanceCS)
			return false;
		_transmittanceCS = std::move(transmittance);
		_multiScatteringCS = std::move(multiScattering);
		_skyViewCS = std::move(skyView);
		_ambientCS = std::move(ambient);
		_aerialCS = std::move(aerial);
		_injectCS = std::move(inject);
		_integrateCS = std::move(integrate);
		_skyFogCS = std::move(skyFog);
		return complete;
	}

	bool Atmosphere::ReloadShaders(std::string& a_error)
	{
		if (_failed || !_transmittanceCS) {
			a_error = "the feature's resources are not set up";
			return false;
		}
		if (!CompilePasses()) {
			a_error = "an atmosphere pass did not compile (see the log); the previous shaders stay";
			return false;
		}
		if (_volumetricClouds && !_volumetricClouds->ReloadShaders()) {
			a_error = "a volumetric cloud shader did not compile (see the log); the previous shaders stay";
			return false;
		}
		if (_brightSources && !_brightSources->ReloadShaders()) {
			a_error = "a bright source shader did not compile (see the log); the previous shaders stay";
			return false;
		}
		at::FrameScheduler::Invalidate(_mediumTask);
		at::FrameScheduler::Invalidate(_skyViewTask);
		at::FrameScheduler::Invalidate(_cloudTask);
		L->info("Sky & Atmosphere: shaders reloaded");
		return true;
	}

	bool Atmosphere::CreateResources(ID3D11Device* a_device)
	{
		_lutCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<LutCB>());
		_lutCB->SetName("Atmosphere/Lut.Buffer");
		_transmittance = cs::render::CreateComputeTexture(kTransmittanceWidth, kTransmittanceHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, "Atmosphere/Transmittance");
		_multiScattering = cs::render::CreateComputeTexture(kMultiScatteringSize, kMultiScatteringSize, DXGI_FORMAT_R16G16B16A16_FLOAT, "Atmosphere/MultiScattering");
		if (!_transmittance || !_multiScattering)
			return false;

		const D3D11_TEXTURE2D_DESC skyView{
			.Width = kSkyViewWidth,
			.Height = kSkyViewHeight,
			.MipLevels = 1,
			.ArraySize = kSkyViewSlices,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		const D3D11_SHADER_RESOURCE_VIEW_DESC srv{
			.Format = skyView.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY,
			.Texture2DArray = { .MostDetailedMip = 0, .MipLevels = 1, .FirstArraySlice = 0, .ArraySize = kSkyViewSlices }
		};
		const D3D11_UNORDERED_ACCESS_VIEW_DESC uav{
			.Format = skyView.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY,
			.Texture2DArray = { .MipSlice = 0, .FirstArraySlice = 0, .ArraySize = kSkyViewSlices }
		};
		if (FAILED(a_device->CreateTexture2D(&skyView, nullptr, _skyView.put())) ||
			FAILED(a_device->CreateShaderResourceView(_skyView.get(), &srv, _skyViewSRV.put())) ||
			FAILED(a_device->CreateUnorderedAccessView(_skyView.get(), &uav, _skyViewUAV.put())))
			return false;
		cs::render::annotation::SetName(_skyView.get(), "Atmosphere/SkyView");
		_skyViewMoonFilled = false;

		CompilePasses();

		// Texel 0 the mean radiance over the sphere, 1-3 its first moment per axis (L1 harmonics: the clouds' sky light by direction).
		_ambient = cs::render::CreateComputeTexture(4, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, "Atmosphere/Ambient");
		const D3D11_TEXTURE3D_DESC aerial{
			.Width = kAerialSize,
			.Height = kAerialSize,
			.Depth = kAerialSize,
			.MipLevels = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		if (!_ambient || FAILED(a_device->CreateTexture3D(&aerial, nullptr, _aerial.put())) ||
			FAILED(a_device->CreateShaderResourceView(_aerial.get(), nullptr, _aerialSRV.put())) ||
			FAILED(a_device->CreateUnorderedAccessView(_aerial.get(), nullptr, _aerialUAV.put())))
			return false;
		cs::render::annotation::SetName(_aerial.get(), "Atmosphere/AerialPerspective");
		if (!_ambientCS || !_aerialCS)
			L->warn("Sky & Atmosphere: the fog passes did not compile; the stock fog stays.");
		_cloudMap = cs::render::CreateComputeTexture(kCloudMapSize, kCloudMapSize, DXGI_FORMAT_R16_FLOAT, "Atmosphere/CloudShadowMap");
		{
			const D3D11_TEXTURE2D_DESC skyFog{
				.Width = kSkyFogSize,
				.Height = kSkyFogSize,
				.MipLevels = kSkyFogMips,
				.ArraySize = 6,
				.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
				.SampleDesc = { 1, 0 },
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS,
				.CPUAccessFlags = 0,
				.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE | D3D11_RESOURCE_MISC_GENERATE_MIPS
			};
			D3D11_SHADER_RESOURCE_VIEW_DESC skyFogSRV{ .Format = skyFog.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE };
			skyFogSRV.TextureCube = { .MostDetailedMip = 0, .MipLevels = kSkyFogMips };
			const D3D11_UNORDERED_ACCESS_VIEW_DESC skyFogUAV{
				.Format = skyFog.Format,
				.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY,
				.Texture2DArray = { .MipSlice = 0, .FirstArraySlice = 0, .ArraySize = 6 }
			};
			_skyFogCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<SkyFogCB>());
			_skyFogCB->SetName("Atmosphere/SkyFog.Buffer");
			if (!_skyFogCS || FAILED(a_device->CreateTexture2D(&skyFog, nullptr, _skyFog.put())) ||
				FAILED(a_device->CreateShaderResourceView(_skyFog.get(), &skyFogSRV, _skyFogSRV.put())) ||
				FAILED(a_device->CreateUnorderedAccessView(_skyFog.get(), &skyFogUAV, _skyFogUAV.put()))) {
				_skyFogSRV = nullptr;
				_skyFogUAV = nullptr;
				L->warn("Sky & Atmosphere: the sky-matched fog cube is unavailable; the fog keeps its own colors.");
			} else {
				cs::render::annotation::SetName(_skyFog.get(), "Atmosphere/SkyFogCube");
			}
		}
		if (auto clouds = std::make_unique<atmosphere::VolumetricClouds>(); clouds->Create(a_device))
			_volumetricClouds = std::move(clouds);
		if (auto sources = std::make_unique<atmosphere::celestial::BrightSources>(); sources->Create(a_device))
			_brightSources = std::move(sources);
		if (auto provider = std::make_unique<LayerCloudProvider>(); provider->Create())
			_cloudProvider = std::move(provider);
		_froxelCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<FroxelCB>());
		_froxelCB->SetName("Atmosphere/Froxel.Buffer");
		if (!_injectCS || !_integrateCS)
			L->warn("Sky & Atmosphere: the volumetric light did not compile; the analytic fog stays.");
		return _transmittanceCS && _multiScatteringCS && _skyViewCS;
	}

	void Atmosphere::OnEnabledChanged(bool) noexcept
	{
		at::FrameScheduler::Invalidate(_mediumTask);
		at::FrameScheduler::Invalidate(_skyViewTask);
		_produced.store(false, std::memory_order_release);
		cs::engine::SuppressSunLensFlare(false);
	}

	// The callbacks stop but WriteSharedData still runs for an enabled feature: stop publishing the last parameters and
	// give the engine its own godrays back.
	void Atmosphere::OnRuntimeQuarantined(std::string_view, std::string_view) noexcept
	{
		_produced.store(false, std::memory_order_release);
		_froxelValid.store(false, std::memory_order_release);
		SkySync::GetSingleton()->RequestGodrayScale(1.0f);
		cs::engine::SuppressSunLensFlare(false);
	}

	void Atmosphere::ResetHistory() noexcept
	{
		_historyValid = false;
		_snapFrames = 3;
		_skyFogValid.store(false, std::memory_order_release);
		if (_volumetricClouds)
			_volumetricClouds->Invalidate();
		if (_brightSources)
			_brightSources->Reset();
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
			// Haze from the weather's fog distance, blended through weather transitions.
			const float day = std::clamp((_inputs.sunDir.z + 0.1f) / 0.2f, 0.0f, 1.0f);
			const float current = FogHalfDistance(sky->currentWeather, day);
			const float last = FogHalfDistance(sky->lastWeather, day);
			const float pct = std::clamp(sky->currentWeatherPct, 0.0f, 1.0f);
			_inputs.fogFar = sky->lastWeather && last > 0.0f ? std::lerp(last, current, pct) : current;
			_inputs.weatherHaze = _inputs.fogFar > 0.0f ? std::clamp(kReferenceFogHalf / _inputs.fogFar, 0.75f, 8.0f) : 1.0f;
			const FogShape currentFog = WeatherFog(sky->currentWeather, day);
			_inputs.weatherID = sky->currentWeather ? sky->currentWeather->GetFormID() : 0;
			const FogShape fog = sky->lastWeather ? Lerp(WeatherFog(sky->lastWeather, day), currentFog, pct) : currentFog;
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
			if (const auto* weather = sky->currentWeather) {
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
				_inputs.weatherSkyBlend = 1.0f;
			}
			_inputs.ambientSkyLuminance = kPi * kAmbientSkyShare * _ambientUp.load(std::memory_order_relaxed);
			_inputs.skySaturation = SkySaturation(*sky);
			const auto authoredWeather = [](const RE::TESWeather* a_weather) { return (std::max)(CoveredWeather(a_weather), TintedWeather(a_weather)); };
			// The volumetric clouds by the weather's class (WeatherCloudClass: a table of the Commonwealth's weathers, else the
			// flags), each class's coverage, kind, high layers, layer and extinction from the settings, blended through the
			// transition.
			const auto currentClass = WeatherCloudClass(sky->currentWeather);
			const auto lastClass = sky->lastWeather ? WeatherCloudClass(sky->lastWeather) : currentClass;
			const auto classValues = [this](CloudClass a_class) -> std::array<float, 7> {
				switch (a_class) {
				case kClear:
					return { _settings.cloudClearCoverage, _settings.cloudClearType, _settings.cloudClearAltocumulus, _settings.cloudClearCirrus, _settings.cloudClearBase, _settings.cloudClearThickness, _settings.cloudClearDensity };
				case kFair:
					return { _settings.cloudFairCoverage, _settings.cloudFairType, _settings.cloudFairAltocumulus, _settings.cloudFairCirrus, _settings.cloudFairBase, _settings.cloudFairThickness, _settings.cloudFairDensity };
				case kCloudy:
					return { _settings.cloudCloudyCoverage, _settings.cloudCloudyType, _settings.cloudCloudyAltocumulus, _settings.cloudCloudyCirrus, _settings.cloudCloudyBase, _settings.cloudCloudyThickness, _settings.cloudCloudyDensity };
				case kVeryCloudy:
					return { _settings.cloudVeryCloudyCoverage, _settings.cloudVeryCloudyType, _settings.cloudVeryCloudyAltocumulus, _settings.cloudVeryCloudyCirrus, _settings.cloudVeryCloudyBase, _settings.cloudVeryCloudyThickness, _settings.cloudVeryCloudyDensity };
				case kBrightOvercast:
					return { _settings.cloudBrightOvercastCoverage, _settings.cloudBrightOvercastType, _settings.cloudBrightOvercastAltocumulus, _settings.cloudBrightOvercastCirrus, _settings.cloudBrightOvercastBase, _settings.cloudBrightOvercastThickness, _settings.cloudBrightOvercastDensity };
				case kDarkOvercast:
					return { _settings.cloudDarkOvercastCoverage, _settings.cloudDarkOvercastType, _settings.cloudDarkOvercastAltocumulus, _settings.cloudDarkOvercastCirrus, _settings.cloudDarkOvercastBase, _settings.cloudDarkOvercastThickness, _settings.cloudDarkOvercastDensity };
				case kOvercast:
					return { _settings.cloudOvercastCoverage, _settings.cloudOvercastType, _settings.cloudOvercastAltocumulus, _settings.cloudOvercastCirrus, _settings.cloudOvercastBase, _settings.cloudOvercastThickness, _settings.cloudOvercastDensity };
				case kRain:
					return { _settings.cloudRainCoverage, _settings.cloudRainType, _settings.cloudRainAltocumulus, _settings.cloudRainCirrus, _settings.cloudRainBase, _settings.cloudRainThickness, _settings.cloudRainDensity };
				case kSnow:
					return { _settings.cloudSnowCoverage, _settings.cloudSnowType, _settings.cloudSnowAltocumulus, _settings.cloudSnowCirrus, _settings.cloudSnowBase, _settings.cloudSnowThickness, _settings.cloudSnowDensity };
				default:
					return { _settings.cloudOvercastCoverage, _settings.cloudOvercastType, 0.0f, 0.0f, _settings.cloudOvercastBase, _settings.cloudOvercastThickness, _settings.cloudOvercastDensity };
				}
			};
			// Tinted weathers (radiation fog and storms, dust) and the table's kKeep keep their authored skies and 2D layers;
			// rain and snow do too unless the clouds draw in them (CloudPrecipitation).
			const auto cloudSuppress = [this](const RE::TESWeather* a_weather) {
				if (!a_weather)
					return 0.0f;
				if (WeatherCloudClass(a_weather) == kKeep)
					return 1.0f;
				const auto flags = static_cast<std::uint8_t>(a_weather->weatherData[static_cast<int>(RE::TESWeather::WeatherData::kFlags)]);
				const bool precipitation = (flags & (0x4 | 0x8)) != 0;
				return (std::max)(precipitation && !_settings.cloudPrecipitation ? 1.0f : 0.0f, TintedWeather(a_weather));
			};
			_inputs.cloudSuppress = sky->lastWeather ? std::lerp(cloudSuppress(sky->lastWeather), cloudSuppress(sky->currentWeather), pct) : cloudSuppress(sky->currentWeather);
			{
				const auto from = classValues(lastClass), to = classValues(currentClass);
				std::array<float, 7> blend{};
				for (std::size_t i = 0; i < blend.size(); ++i)
					blend[i] = std::lerp(from[i], to[i], pct);
				_inputs.cloudCoverage = blend[0];
				_inputs.cloudType = blend[1];
				_inputs.cloudAltocumulus = blend[2];
				_inputs.cloudCirrus = blend[3];
				_inputs.cloudBase = blend[4];
				_inputs.cloudThickness = blend[5];
				_inputs.cloudDensity = blend[6];
				_inputs.cloudClass = currentClass;
				_inputs.cloudLastClass = lastClass;
			}
			const float covered = sky->lastWeather ? std::lerp(authoredWeather(sky->lastWeather), authoredWeather(sky->currentWeather), pct) : authoredWeather(sky->currentWeather);
			_inputs.weatherSkyBlend = (std::max)(covered, 1.0f - SmoothStep(0.15f, 0.35f, _inputs.skySaturation));
			// Interiors take their cell's fog color whatever the weather outside.
			if (_inputs.interior)
				_inputs.weatherSkyBlend = 1.0f;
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
			// Before the window the target keeps falling at the same rate, reaching -18 degrees (night) a window early.
			const float target = -kSix + 2.0f * kSix * std::clamp(progress, -1.0f, 1.0f);
			const float elevation = std::asin(std::clamp(_inputs.sunDir.z, -1.0f, 1.0f));
			_inputs.twilightLift = (std::max)(target - elevation, 0.0f);
			// The W0.3 review: the sky's sun no higher than the disc while it is up, and than the horizon while it is down. The
			// engine puts the disc on the horizon before the sunrise window's middle and after the sunset window's (half
			// fSunAlphaTransTime, Sky Sync's GetSunHorizonHours), where the target crosses 0, so this binds only where a
			// short window's target climbs faster than the disc.
			if (_settings.fixTwilightLift)
				_inputs.twilightLift = (std::min)(_inputs.twilightLift, (std::max)(-elevation, 0.0f));
		}

		// Calibration: the game's directional light divided by this model's transmittance gives the illuminance above
		// the atmosphere, so the sky's brightness follows the weather's sunlight and moonlight.
		DirectX::XMFLOAT3 color{};
		if (haveLight && cs::engine::TryGetSunLightColor(color)) {
			const float luminance = Luminance(color.x, color.y, color.z);
			const float haze = _settings.haze * (_settings.weatherHaze ? _inputs.weatherHaze : 1.0f);
			const Medium medium = MakeMedium(haze, _settings.ozone, _settings.groundAlbedo);
			const float blend = _inputs.sunIlluminance > 0.0f && _snapFrames == 0 ? 1.0f - std::exp(-delta / 1.0f) : 1.0f;
			if (Dot(toLight, _inputs.sunDir) > 0.995f && _inputs.sunDir.z > 0.08f) {
				const float transmittance = TransmittanceLuminance(_inputs.cameraAltitudeKm, _inputs.sunDir.z, medium);
				const float measured = luminance / (std::max)(transmittance, 0.05f);
				_inputs.sunIlluminance = std::lerp(_inputs.sunIlluminance, measured, _inputs.sunIlluminance > 0.0f ? blend : 1.0f);
			} else if (_inputs.moonVisible && Dot(toLight, _inputs.moonDir) > 0.995f && _inputs.moonDir.z > 0.08f) {
				const float transmittance = TransmittanceLuminance(_inputs.cameraAltitudeKm, _inputs.moonDir.z, medium);
				const float measured = luminance / (std::max)(transmittance, 0.05f);
				const float moonBlend = _inputs.moonIlluminance > 0.0f && _snapFrames == 0 ? 1.0f - std::exp(-delta / 1.0f) : 1.0f;
				_inputs.moonIlluminance = std::lerp(_inputs.moonIlluminance, measured, moonBlend);
			}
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
		const auto skySun = LiftNearHorizon(_inputs.sunDir, (std::min)(_inputs.twilightLift, _settings.twilightLift * kPi / 180.0f));
		// Overall brightness: the physical mean (single scattering plus about 40 percent from higher orders) against the
		// sky the game's ambient implies, followed by the chosen share of their log ratio and smoothed over half a second.
		{
			const float multiple = 1.0f + 0.4f * _settings.multipleScattering;
			// Render thread only (BuildParams); the moon's term only while it shines (W0.4).
			static MeanSkyCache sunMean, moonMean;
			const float physical = (sun * sunMean.Get(_inputs.cameraAltitudeKm, skySun, medium) +
									   (moon > 0.0f ? moon * moonMean.Get(_inputs.cameraAltitudeKm, _inputs.moonDir, medium) : 0.0f)) *
			                           multiple * kPi * _settings.skyBrightness +
			                       Luminance(glow * 0.5f, glow * 0.65f, glow);
			_inputs.physicalLuminance = physical;
			float target = 1.0f;
			if (_settings.authoredBrightness > 0.0f && physical > 1e-6f && _inputs.ambientSkyLuminance > 1e-6f)
				target = std::clamp(std::pow(_inputs.ambientSkyLuminance / physical, _settings.authoredBrightness), 1.0f / 16.0f, 16.0f);
			const auto* timer = RE::BSTimer::GetSingleton();
			const float delta = timer ? (std::max)(timer->realTimeDelta, 0.0f) : 0.0f;
			const float blend = _frames <= 1 || _snapFrames > 0 ? 1.0f : 1.0f - std::exp(-delta / 0.5f);
			_inputs.brightnessScale = std::exp(std::lerp(std::log(_inputs.brightnessScale), std::log(target), blend));
		}
		p[ATMOSPHERE_ROW_SKY_SUN] = { skySun.x, skySun.y, skySun.z, std::cos(atmosphere::celestial::SunRadius(_settings)) };
		const float sunLight = _inputs.interior ? 0.0f : sun;
		p[ATMOSPHERE_ROW_SUN_LIGHT] = { sunLight, sunLight, sunLight, _settings.multipleScattering };
		p[ATMOSPHERE_ROW_MOON] = { _inputs.moonDir.x, _inputs.moonDir.y, _inputs.moonDir.z, kProducedMarker };
		// FO4's lights carry no 1/pi (DFLight: diffuse = color * NdotL), so radiance is pi times the physical value.
		const float moonLight = _inputs.interior ? 0.0f : moon;
		p[ATMOSPHERE_ROW_MOON_LIGHT] = { moonLight, moonLight, moonLight, kPi * _settings.skyBrightness * _inputs.brightnessScale };
		const float authored = (std::max)(_settings.authoredBlend, _inputs.weatherSkyBlend * _settings.weatherSkyBlend);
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
		p[ATMOSPHERE_ROW_LAYERS] = { 1.0f - replaced, _settings.fixCloudJitter ? 1.0f : 0.0f, 0.0f, 0.0f };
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
		p[ATMOSPHERE_ROW_FOG_REVIEW] = { _settings.fixSkyFogLoop ? 1.0f : 0.0f, _settings.fixFogBaseCap ? 1.0f : 0.0f, 0.0f, 0.0f };
		return p;
	}

	void Atmosphere::OnFrame()
	{
		const auto frame = cs::engine::GetFrameCount();
		if (frame == _lastFrame)
			return;
		_lastFrame = frame;
		_inputs.interior = cs::engine::IsInterior();
		if (!CanRun() || (_inputs.interior && !(_settings.volumetricInteriors && _settings.fog)) || (!_inputs.interior && cs::engine::IsSkyHidden())) {
			_produced.store(false, std::memory_order_release);
			SkySync::GetSingleton()->RequestGodrayScale(1.0f);
			cs::engine::SuppressSunLensFlare(false);
			return;
		}
		auto* context = cs::engine::GetImmediateContext();
		if (!context)
			return;
		_scheduler.BeginFrame(++_frames);
		if (cs::render::GetFrameState().HasReset(cs::render::kWorldAnchoredResets))
			ResetHistory();
		UpdateInputs();
		// Waiting, sleeping or setting the hour jumps the sky: a cut like a teleport.
		if (_lastGameHour >= 0.0f) {
			const float jump = std::abs(_inputs.gameHour - _lastGameHour);
			if ((std::min)(jump, 24.0f - jump) > 0.25f)
				ResetHistory();
		}
		_lastGameHour = _inputs.gameHour;
		_params = BuildParams();
		// The sky's own sun takes the camera's glare instead of the weather's painted lens flare.
		cs::engine::SuppressSunLensFlare(_params[ATMOSPHERE_ROW_CELESTIAL].z > 0.5f);
		if (_snapFrames > 0)
			--_snapFrames;
		CS_LOG_EVERY_MS(L, 3000, spdlog::level::info,
			"Sky & Atmosphere: hour {:.2f}, sun ({:.3f}, {:.3f}, {:.3f}) illuminance {:.3f}, light z {:.3f}, moon z {:.3f} illuminance {:.4f} ({}), camera {:.3f} km, fog half {:.0f}, haze {:.2f}, sky saturation {:.2f}, weather sky {:.2f}, climate {:.2f}-{:.2f} / {:.2f}-{:.2f}, lift {:.1f} deg, sky luminance physical {:.4f} ambient {:.4f} scale {:.2f}",
			_inputs.gameHour, _inputs.sunDir.x, _inputs.sunDir.y, _inputs.sunDir.z, _inputs.sunIlluminance, _inputs.lightZ, _inputs.moonDir.z,
			_inputs.moonIlluminance, _inputs.moonVisible ? "visible" : "hidden", _inputs.cameraAltitudeKm, _inputs.fogFar, _inputs.weatherHaze,
			_inputs.skySaturation, _inputs.weatherSkyBlend, _inputs.sunriseBegin, _inputs.sunriseEnd, _inputs.sunsetBegin, _inputs.sunsetEnd, _inputs.twilightLift * 180.0f / kPi,
			_inputs.physicalLuminance, _inputs.ambientSkyLuminance, _inputs.brightnessScale);
		CS_LOG_EVERY_MS(L, 3000, spdlog::level::info, "Sky & Atmosphere: weather {:08X}, interior {}, fog sigma {:.3f}/km, veil {:.2f}, max {:.2f}, authored fog ({:.3f}, {:.3f}, {:.3f}), scales near day {:.2f} night {:.2f} far day {:.2f} night {:.2f}, cloud class {} (from {}) coverage {:.2f} type {:.2f} base {:.2f} km thickness {:.2f} km density {:.0f} suppressed {:.2f}",
			_inputs.weatherID, _inputs.interior, _inputs.fogSigma, _inputs.fogVeil, _inputs.fogMaxOpacity, _inputs.authoredFog.x, _inputs.authoredFog.y, _inputs.authoredFog.z, _fogScaleLog[0], _fogScaleLog[1], _fogScaleLog[2], _fogScaleLog[3],
			_inputs.cloudClass, _inputs.cloudLastClass, _inputs.cloudCoverage, _inputs.cloudType, _inputs.cloudBase, _inputs.cloudThickness, _inputs.cloudDensity, _inputs.cloudSuppress);
		try {
			RenderLuts(context, _params);
		} catch (const std::exception& e) {
			CS_LOG_EVERY_MS(L, 5000, spdlog::level::err, "Sky & Atmosphere: frame skipped: {}", e.what());
			_produced.store(false, std::memory_order_release);
			return;
		}
		_produced.store(_mediumValid, std::memory_order_release);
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

	Atmosphere::ConsumerViews Atmosphere::GetConsumerViews(bool a_cubeCapture) const
	{
		const bool ready = _produced.load(std::memory_order_acquire) && _transmittance && _skyViewSRV;
		const bool fog = ready && _aerialValid.load(std::memory_order_acquire) && _ambient;
		ConsumerViews views;
		views.sky = { ready ? _transmittance->srv.get() : nullptr, ready ? _skyViewSRV.get() : nullptr, fog ? _aerialSRV.get() : nullptr,
			fog ? _ambient->srv.get() : nullptr };
		views.froxel = { fog && _froxelValid.load(std::memory_order_acquire) ? _integratedSRV.get() : nullptr,
			fog && _skyFogWeight.load(std::memory_order_relaxed) > 0.0f ? _skyFogSRV.get() : nullptr };
		// The clouds for the reflection cube, only while the host renders it (the main view takes PostForwardSky's
		// composite), and their opacity over the main view for the stars, moon and sun behind them.
		const bool clouds = ready && _volumetricClouds && CloudLayersReplaced() > 0.0f;
		views.clouds = { clouds && a_cubeCapture ? _volumetricClouds->CloudCube() : nullptr, clouds && !a_cubeCapture ? _volumetricClouds->CloudMask() : nullptr };
		return views;
	}

	void Atmosphere::BindConsumers(ID3D11DeviceContext* a_context)
	{
		if (!a_context)
			return;
		auto views = GetConsumerViews(cs::engine::GetSkyReflectionCubeCapture().has_value());
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kAtmosphereSkySlot.first, 4, views.sky.data());
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kAtmosphereFroxelSlot.first, 2, views.froxel.data());
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kAtmosphereCloudSlot.first, 2, views.clouds.data());
	}

	void Atmosphere::OnPreComposite()
	{
		RenderClouds();
		RenderFog();
		UpdateBrightSources();
	}

	void Atmosphere::RenderFog()
	{
		if (!_produced.load(std::memory_order_acquire) || !_settings.fog || !_aerialCS || !_aerialUAV) {
			// Without the volume this frame: the native godrays back at full scale, and no stale history on resume.
			SkySync::GetSingleton()->RequestGodrayScale(1.0f);
			_historyValid = false;
			return;
		}
		auto* context = cs::engine::GetImmediateContext();
		if (!context)
			return;
		UpdateCloudMap(context);
		UpdateSkyFog(context);
		cs::engine::ComputeOMScope scope(context, 3, 1, 1, 0);
		cs::render::ScopedComputeSharedDataBinding substrate(context);
		cs::render::annotation::ScopedEvent event("Atmosphere::Aerial");
		// Bound while it exists: row 16 w (from the frame's start) decides its use, and a null map would read as full shadow.
		ID3D11ShaderResourceView* srvs[3]{ _transmittance->srv.get(), _multiScattering->srv.get(), _cloudMap ? _cloudMap->srv.get() : nullptr };
		context->CSSetShaderResources(0, 3, srvs);
		ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
		context->CSSetSamplers(0, 1, &sampler);
		ID3D11UnorderedAccessView* uav = _aerialUAV.get();
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(_aerialCS.get(), nullptr, 0);
		context->Dispatch(Groups(kAerialSize, 8), Groups(kAerialSize, 8), 1);
		uav = nullptr;
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		ID3D11ShaderResourceView* noSRVs[3]{};
		context->CSSetShaderResources(0, 3, noSRVs);
		_aerialValid.store(true, std::memory_order_release);

		const bool volumetric = _settings.volumetric && _injectCS && _integrateCS && _ambient;
		// The froxels carry the sun's and moon's scattering for the physical share only; the authored share (covered
		// weathers) keeps the weather's authored godrays, part of its look like its fog color.
		const float authoredShare = std::clamp(_params[ATMOSPHERE_ROW_AUTHORED].w, 0.0f, 1.0f);
		SkySync::GetSingleton()->RequestGodrayScale(volumetric && _froxelValid.load(std::memory_order_acquire) ? std::lerp(_settings.nativeGodrays, 1.0f, authoredShare) : 1.0f);
		if (!volumetric) {
			_froxelValid.store(false, std::memory_order_release);
			_historyValid = false;
			return;
		}
		auto* texture = cs::engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kMain);
		if (!texture)
			return;
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		RenderFroxels(context, desc.Width, desc.Height);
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

	// The volumetric clouds' frame: the weather's coverage and type, the layer from the settings, the wind's drift.
	void Atmosphere::RenderClouds()
	{
		if (!_volumetricClouds)
			return;
		auto* context = cs::engine::GetImmediateContext();
		auto* texture = cs::engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kMain);
		const auto camera = cs::engine::GetCapturedWorldCameraRecord();
		if (!_settings.volumetricClouds || !_produced.load(std::memory_order_acquire) || _inputs.interior || !_transmittance || !_ambient || !context || !texture || !camera) {
			_volumetricClouds->Invalidate();
			_cloudLayersReplaced.store(0.0f, std::memory_order_relaxed);
			return;
		}
		const auto* timer = RE::BSTimer::GetSingleton();
		const float delta = timer ? (std::max)(timer->realTimeDelta, 0.0f) : 0.0f;
		if (const auto* sky = RE::Sky::GetSingleton(); sky && sky->currentWeather) {
			const auto* data = sky->currentWeather->weatherData;
			const float speed = 0.004f + 0.016f * (static_cast<std::uint8_t>(data[0]) / 255.0f);  // km/s
			const float angle = static_cast<std::uint8_t>(data[static_cast<int>(RE::TESWeather::WeatherData::kWindDir)]) / 256.0f * 2.0f * kPi;
			// The map shifts against the wind, so the clouds drift with it; wrapped to the map's tile.
			_cloudWindX = std::fmod(_cloudWindX - std::sin(angle) * speed * delta, 32.0f);
			_cloudWindY = std::fmod(_cloudWindY - std::cos(angle) * speed * delta, 32.0f);
			// Frozen for comparisons: the same clouds in every capture.
			if (_settings.cloudFreeze) {
				_cloudWindX = 0.0f;
				_cloudWindY = 0.0f;
			}
		}
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		const auto origin = cs::engine::CameraWorldOrigin(*camera);
		atmosphere::CloudFrameInputs inputs;
		inputs.coverage = std::clamp(_inputs.cloudCoverage * _settings.cloudCoverage, 0.0f, 1.0f);
		inputs.type = _inputs.cloudType;
		inputs.extinction = _inputs.cloudDensity;
		// Rain, snow and tinted weathers keep their authored layers; fog hides the sky (the weather's fog half distance).
		const float fogLike = 1.0f - SmoothStep(8000.0f, 20000.0f, _inputs.fogFar);
		inputs.opacity = (1.0f - _inputs.cloudSuppress) * (1.0f - fogLike);
		inputs.bottom = _inputs.cloudBase;
		inputs.top = _inputs.cloudBase + _inputs.cloudThickness;
		inputs.planetRadius = kBottomRadius;
		inputs.maxDistance = _settings.cloudDistance;
		inputs.cameraX = origin.x * kUnitsToKm;
		inputs.cameraY = origin.y * kUnitsToKm;
		inputs.cameraZ = origin.z * kUnitsToKm;
		inputs.windX = _cloudWindX;
		inputs.windY = _cloudWindY;
		inputs.shapePeriod = _settings.cloudShapeSize;
		inputs.detailPeriod = _settings.cloudDetailSize;
		inputs.detailErosion = _settings.cloudDetail;
		inputs.steps = static_cast<float>(_settings.cloudSteps);
		inputs.ambient = _settings.cloudAmbient;
		inputs.multipleScattering = _settings.cloudMultipleScattering;
		inputs.noiseBlur = _settings.cloudNoiseBlur;
		inputs.bodies = _settings.cloudBodies;
		inputs.bodyFill = _settings.cloudBodyFill;
		inputs.bodyTop = _settings.cloudBodyTop;
		inputs.fragments = _settings.cloudFragments;
		inputs.typeProfiles = _settings.cloudTypeProfiles;
		// The high layers go with the cloud bodies (reviewed with them; the smooth field's default look keeps none).
		const bool highLayers = _settings.cloudBodies > 0.5f;
		inputs.midLayer = highLayers ? _inputs.cloudAltocumulus : 0.0f;
		inputs.midTexture = static_cast<float>((std::min)(_settings.cloudMidTexture, 3u));
		inputs.cirrus = highLayers ? _inputs.cloudCirrus : 0.0f;
		inputs.highShading = _settings.cloudHighShading;
		inputs.accumulation = std::clamp(_settings.cloudAccumulation, 0.0f, 0.95f);
		inputs.jitter = static_cast<float>((std::min)(_settings.cloudJitter, 1u));
		inputs.fullResolution = _settings.cloudResolution != 0;
		inputs.curl = _settings.cloudCurl;
		inputs.penetration = _settings.cloudPenetration;
		inputs.forwardFade = _settings.cloudForwardFade;
		inputs.forwardScattering = _settings.cloudForwardScattering;
		inputs.skyOcclusion = _settings.cloudSkyOcclusion;
		inputs.groundBounce = _settings.cloudGroundBounce;
		inputs.multipleFalloff = _settings.cloudMultipleFalloff;
		inputs.powder = _settings.cloudPowder;
		inputs.detailFine = _settings.cloudDetailFine;
		inputs.lightErosion = _settings.cloudLightErosion;
		inputs.skyDirection = _settings.cloudSkyDirection;
		inputs.edgeSharpness = _settings.cloudEdgeSharpness;
		inputs.deepTint = _settings.cloudDeepTint;
		inputs.singleOcclusion = _settings.fixCloudOcclusion;
		inputs.unjitteredRays = _settings.fixCloudJitter;
		inputs.cloudCellSize = _settings.fixCloudCellSize;
		inputs.cloudPillars = _settings.fixCloudPillars;
		inputs.lightSamples = static_cast<float>(std::clamp(_settings.cloudLightSamples, 3u, 12u));
		inputs.lightStep = std::clamp(_settings.cloudLightStep, 0.01f, 0.2f);
		inputs.debugView = static_cast<float>((std::min)(_settings.cloudDebugView, 4u));
		{
			// Fair-weather convection over the day: cumulus grow from late morning, peak in the afternoon and flatten
			// toward evening (0.35 at night, about 0.5 at 9:00, 1 from 14:00 to 16:00, about 0.55 at 18:45).
			const float hour = _inputs.gameHour;
			const float rise = SmoothStep(7.0f, 14.0f, hour);
			const float fall = 1.0f - SmoothStep(16.0f, 20.5f, hour);
			inputs.convection = 0.35f + 0.65f * rise * fall;
		}
		// The 2D layers' coverage only while they stay: replaced, Cloud Shadows' cube holds the volumetric layer's own
		// occlusion, and following it fed the coverage back on itself.
		inputs.layerPull = _settings.cloudReplaceLayers ? 0.0f : _settings.cloudLayerPull;
		// Jendersie and d'Eon 2023 for 20 um droplets; the diffraction lobe's g (0.995) is held to 0.9: its spike lies
		// inside the sun's disc, which a point light would turn into fireflies.
		inputs.phase[0] = 0.9f;
		inputs.phase[1] = 0.5938f;
		inputs.phase[2] = 27.11f;
		inputs.phase[3] = 0.4982f;
		// The clouds' own counter: the froxels' only advances while the volumetric light runs.
		inputs.frame = _cloudFrame++;
		const atmosphere::CloudAtmosphereViews views{ .transmittance = _transmittance->srv.get(), .ambient = _ambient->srv.get(), .layerOcclusion = CloudShadows::GetSingleton()->GetOcclusionSRV() };
		const bool traced = _volumetricClouds->Trace(context, inputs, views, desc.Width, desc.Height);
		_cloudLayersReplaced.store(traced && _settings.cloudReplaceLayers ? inputs.opacity : 0.0f, std::memory_order_relaxed);
	}

	// The sky reflection cube renders at the water update (this frame's faces); its blurred copy is rebuilt every other
	// frame (0.01 ms) and its mips by the hardware.
	void Atmosphere::UpdateSkyFog(ID3D11DeviceContext* a_context)
	{
		const bool wanted = _skyCubeConsumer && !_inputs.interior && _skyFogUAV && (_settings.skyMatchedFog > 0.0f || _settings.skyMatchedHaze > 0.0f);
		ID3D11ShaderResourceView* source = wanted ? cs::engine::GetSkyReflectionCubeSRV() : nullptr;
		if (!source) {
			// A short dropout keeps the last cube; indoors, or a long one, lets the fog fade back to its own colors.
			if (!wanted || ++_skyFogMissing > kSkyFogGraceFrames)
				_skyFogValid.store(false, std::memory_order_release);
			return;
		}
		_skyFogMissing = 0;
		if (_skyFogValid.load(std::memory_order_acquire) && !_scheduler.Due(_skyFogTask))
			return;
		// The sun disc and the moon would dominate a blurred texel; the fog's own term scatters them.
		const float brightest = 8.0f * (std::max)(_inputs.ambientSkyLuminance, 1e-3f);
		_skyFogCB->Update(SkyFogCB{ { brightest, kSkyCubeSign, static_cast<float>(kSkyFogSize), 0.0f } });
		cs::engine::ComputeOMScope scope(a_context, 1, 1, 1, 1);
		cs::render::annotation::ScopedEvent event("Atmosphere::SkyFogCube");
		ID3D11Buffer* buffer = _skyFogCB->CB();
		a_context->CSSetConstantBuffers(0, 1, &buffer);
		a_context->CSSetShaderResources(0, 1, &source);
		ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
		a_context->CSSetSamplers(0, 1, &sampler);
		ID3D11UnorderedAccessView* uav = _skyFogUAV.get();
		a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		a_context->CSSetShader(_skyFogCS.get(), nullptr, 0);
		a_context->Dispatch(Groups(kSkyFogSize, 8), Groups(kSkyFogSize, 8), 6);
		uav = nullptr;
		a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		ID3D11ShaderResourceView* none = nullptr;
		a_context->CSSetShaderResources(0, 1, &none);
		buffer = nullptr;
		a_context->CSSetConstantBuffers(0, 1, &buffer);
		a_context->GenerateMips(_skyFogSRV.get());
		_skyFogValid.store(true, std::memory_order_release);
	}

	// The map follows the camera on a grid of 1/16 of its extent; a move redraws it whole, otherwise the provider
	// refreshes one slice a frame (the clouds drift and the sun moves slowly).
	void Atmosphere::UpdateCloudMap(ID3D11DeviceContext* a_context)
	{
		// The volumetric clouds write the map when they traced this frame; the 2D layers' provider otherwise.
		const bool volumetric = _volumetricClouds && _volumetricClouds->Traced();
		if (volumetric != _cloudMapVolumetric) {
			_cloudMapVolumetric = volumetric;
			_cloudMapValid = false;
		}
		if (!_settings.cloudShadows || _inputs.interior || !_cloudMap || (!volumetric && (!_cloudProvider || !_cloudProvider->Available()))) {
			_cloudMapReady.store(false, std::memory_order_release);
			_cloudMapValid = false;
			return;
		}
		const auto camera = cs::engine::GetCapturedWorldCameraRecord();
		if (!camera)
			return;
		const auto origin = cs::engine::CameraWorldOrigin(*camera);
		const float snap = kCloudMapExtent / 16.0f;
		const float originX = std::round(origin.x / snap) * snap;
		const float originY = std::round(origin.y / snap) * snap;
		const bool moved = !_cloudMapValid || originX != _cloudOriginX || originY != _cloudOriginY;
		_cloudTask.slices = volumetric ? 4u : (std::max)(_cloudProvider->ShadowSlices(), 1u);
		if (moved)
			at::FrameScheduler::Invalidate(_cloudTask);
		if (!_scheduler.Due(_cloudTask))
			return;
		const atmosphere::CloudMapView view{ .uav = _cloudMap->uav.get(), .size = kCloudMapSize, .originX = originX, .originY = originY, .extent = kCloudMapExtent, .cameraX = origin.x, .cameraY = origin.y, .sunX = _params[ATMOSPHERE_ROW_SKY_SUN].x, .sunY = _params[ATMOSPHERE_ROW_SKY_SUN].y, .sunZ = _params[ATMOSPHERE_ROW_SKY_SUN].z };
		cs::engine::ComputeOMScope scope(a_context, 1, 1, 1, 1);
		cs::render::annotation::ScopedEvent event("Atmosphere::CloudShadowMap");
		const UINT rowsPerSlice = Groups(kCloudMapSize, _cloudTask.slices);
		if (moved) {
			if (volumetric)
				_volumetricClouds->RenderShadowSlice(a_context, view, 0, kCloudMapSize);
			else
				_cloudProvider->RenderShadowSlice(a_context, view, 0, kCloudMapSize);
		} else {
			const UINT slice = _scheduler.Slice(_cloudTask);
			const UINT first = slice * rowsPerSlice;
			if (first < kCloudMapSize) {
				if (volumetric)
					_volumetricClouds->RenderShadowSlice(a_context, view, first, (std::min)(rowsPerSlice, kCloudMapSize - first));
				else
					_cloudProvider->RenderShadowSlice(a_context, view, first, (std::min)(rowsPerSlice, kCloudMapSize - first));
			}
		}
		_cloudOriginX = originX;
		_cloudOriginY = originY;
		_cloudMapValid = true;
		_cloudMapReady.store(true, std::memory_order_release);
	}

	bool Atmosphere::EnsureFroxels(UINT a_width, UINT a_height)
	{
		const auto preset = kFroxelPresets[(std::min)(_settings.volumetricQuality, 2u)];
		const UINT tile = preset.first + (_settings.volumetricAdaptive ? _adaptiveExtra : 0u);
		const std::array<UINT, 3> dims{ Groups(a_width, tile), Groups(a_height, tile), preset.second };
		if (_integrated && dims == _froxelDims)
			return true;
		auto* device = cs::engine::GetDevice();
		if (!device)
			return false;
		_scattering = {};
		_scatteringSRV = {};
		_scatteringUAV = {};
		_integrated = nullptr;
		_integratedSRV = nullptr;
		_integratedUAV = nullptr;
		_froxelValid.store(false, std::memory_order_release);
		_historyValid = false;
		const D3D11_TEXTURE3D_DESC volume{
			.Width = dims[0],
			.Height = dims[1],
			.Depth = dims[2],
			.MipLevels = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		for (std::size_t i = 0; i < 2; ++i) {
			if (FAILED(device->CreateTexture3D(&volume, nullptr, _scattering[i].put())) ||
				FAILED(device->CreateShaderResourceView(_scattering[i].get(), nullptr, _scatteringSRV[i].put())) ||
				FAILED(device->CreateUnorderedAccessView(_scattering[i].get(), nullptr, _scatteringUAV[i].put())))
				return false;
			cs::render::annotation::SetName(_scattering[i].get(), i ? "Atmosphere/FroxelScatteringB" : "Atmosphere/FroxelScatteringA");
		}
		if (FAILED(device->CreateTexture3D(&volume, nullptr, _integrated.put())) ||
			FAILED(device->CreateShaderResourceView(_integrated.get(), nullptr, _integratedSRV.put())) ||
			FAILED(device->CreateUnorderedAccessView(_integrated.get(), nullptr, _integratedUAV.put())))
			return false;
		cs::render::annotation::SetName(_integrated.get(), "Atmosphere/FroxelIntegrated");
		_froxelDims = dims;
		_froxelTile = tile;
		L->info("Sky & Atmosphere: froxel volume {}x{}x{} ({}-pixel tiles) for {}x{}", dims[0], dims[1], dims[2], tile, a_width, a_height);
		return true;
	}

	void Atmosphere::RenderFroxels(ID3D11DeviceContext* a_context, UINT a_width, UINT a_height)
	{
		AdaptFroxels();
		if (!EnsureFroxels(a_width, a_height))
			return;
		const auto* timer = RE::BSTimer::GetSingleton();
		const float delta = timer ? (std::max)(timer->realTimeDelta, 0.0f) : 0.0f;
		// Wind drifts the fog's noise: the weather's wind direction and speed, a few metres a second.
		if (const auto* sky = RE::Sky::GetSingleton(); sky && sky->currentWeather) {
			const auto* data = sky->currentWeather->weatherData;
			const float speed = 0.002f + 0.006f * (static_cast<std::uint8_t>(data[0]) / 255.0f);  // km/s
			const float angle = static_cast<std::uint8_t>(data[static_cast<int>(RE::TESWeather::WeatherData::kWindDir)]) / 256.0f * 2.0f * kPi;
			const float frequency = 1000.0f / (std::max)(_settings.volumetricNoiseSize, 1.0f);
			_windOffset.x -= std::sin(angle) * speed * delta * frequency;
			_windOffset.y -= std::cos(angle) * speed * delta * frequency;
			_windOffset.z -= 0.0005f * delta * frequency;
		}
		++_froxelFrame;
		auto* shadowMap = VolumetricShadows::GetSingleton()->GetShadowMapSRV();
		ID3D11ShaderResourceView* clusterViews[4]{};
		ID3D11ShaderResourceView* localShadowViews[2]{};
		ID3D11Buffer* strictLights = nullptr;
		const bool localLights = _settings.volumetricLocalLights && LightLimitFix::GetSingleton()->IsActive() &&
		                         LightLimitFix::GetSingleton()->GetClusterViews(clusterViews, localShadowViews, strictLights);
		ID3D11ShaderResourceView* shadowLights = shadowMap ? cs::engine::GetSunShadowLightsSRV<2>() : nullptr;
		const FroxelCB data{
			.dims = { _froxelDims[0], _froxelDims[1], _froxelDims[2], _froxelFrame },
			.placement = { _settings.volumetricRange / 1000.0f, Halton(_froxelFrame % 64 + 1, 2), Halton(_froxelFrame % 64 + 1, 3) - 0.5f,
				Halton(_froxelFrame % 64 + 1, 5) - 0.5f },
			.temporal = { _historyValid ? _settings.volumetricHistory : 0.0f, _settings.volumetricNoise, 1000.0f / (std::max)(_settings.volumetricNoiseSize, 1.0f),
				_settings.volumetricCheckerboard && _historyValid ? 1.0f : 0.0f },
			.wind = { _windOffset.x, _windOffset.y, _windOffset.z, shadowMap && shadowLights ? 1.0f : 0.0f },
			.localLights = { localLights ? 1.0f : 0.0f, _settings.localLightScattering, _settings.localLightPhase, static_cast<float>(_froxelTile) }
		};
		_froxelCB->Update(data);

		const std::uint32_t current = _scatteringIndex ^ 1u;
		// The scope clears the low slots; the cascades (t18, t98), clusters (t34-t37, t102-t103) and b3 are unbound below.
		cs::engine::ComputeOMScope scope(a_context, 4, 1, 2, 4);
		cs::render::ScopedComputeSharedDataBinding substrate(a_context);
		ID3D11Buffer* buffer = _froxelCB->CB();
		a_context->CSSetConstantBuffers(0, 1, &buffer);
		ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
		a_context->CSSetSamplers(0, 1, &sampler);
		a_context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &sampler);
		{
			cs::render::annotation::ScopedEvent event("Atmosphere::FroxelInject");
			ID3D11ShaderResourceView* srvs[6]{ _transmittance->srv.get(), _ambient->srv.get(), _scatteringSRV[_scatteringIndex].get(), nullptr,
				_cloudMap ? _cloudMap->srv.get() : nullptr,
				_skyFogWeight.load(std::memory_order_relaxed) > 0.0f ? _skyFogSRV.get() : nullptr };
			a_context->CSSetShaderResources(0, 6, srvs);
			a_context->CSSetShaderResources(cs::render::kVolumetricShadowsMapSlot.first, 1, &shadowMap);
			a_context->CSSetShaderResources(cs::render::kVolumetricShadowsLightsSlot.first, 1, &shadowLights);
			if (localLights) {
				a_context->CSSetShaderResources(cs::render::kLlfForwardSlot.first, 4, clusterViews);
				a_context->CSSetShaderResources(cs::render::kLlfLocalShadowSlot.first, 2, localShadowViews);
				a_context->CSSetConstantBuffers(cs::render::kLlfStrictSlot.first, 1, &strictLights);
			}
			ID3D11UnorderedAccessView* uav = _scatteringUAV[current].get();
			a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			a_context->CSSetShader(_injectCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(_froxelDims[0], 8), Groups(_froxelDims[1], 8), _froxelDims[2]);
			uav = nullptr;
			a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			ID3D11ShaderResourceView* none[6]{};
			a_context->CSSetShaderResources(0, 6, none);
			a_context->CSSetShaderResources(cs::render::kVolumetricShadowsMapSlot.first, 1, none);
			a_context->CSSetShaderResources(cs::render::kVolumetricShadowsLightsSlot.first, 1, none);
			if (localLights) {
				ID3D11ShaderResourceView* noViews[4]{};
				ID3D11Buffer* noBuffer = nullptr;
				a_context->CSSetShaderResources(cs::render::kLlfForwardSlot.first, 4, noViews);
				a_context->CSSetShaderResources(cs::render::kLlfLocalShadowSlot.first, 2, noViews);
				a_context->CSSetConstantBuffers(cs::render::kLlfStrictSlot.first, 1, &noBuffer);
			}
		}
		{
			cs::render::annotation::ScopedEvent event("Atmosphere::FroxelIntegrate");
			ID3D11ShaderResourceView* scattering = _scatteringSRV[current].get();
			a_context->CSSetShaderResources(3, 1, &scattering);
			ID3D11UnorderedAccessView* uav = _integratedUAV.get();
			a_context->CSSetUnorderedAccessViews(1, 1, &uav, nullptr);
			a_context->CSSetShader(_integrateCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(_froxelDims[0], 8), Groups(_froxelDims[1], 8), 1);
			uav = nullptr;
			a_context->CSSetUnorderedAccessViews(1, 1, &uav, nullptr);
			scattering = nullptr;
			a_context->CSSetShaderResources(3, 1, &scattering);
		}
		ID3D11SamplerState* noSampler = nullptr;
		a_context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &noSampler);
		_scatteringIndex = current;
		_historyValid = true;
		_froxelValid.store(true, std::memory_order_release);
	}

	// Coarsens the tiles by 4 pixels while the volume runs over budget and refines them with room to spare, deciding
	// every two seconds (a change rebuilds the volumes and drops the history). The GPU timings are kept on for the last
	// kWindow frames of each interval only, so the profiler's queries do not run every frame for every user.
	void Atmosphere::AdaptFroxels()
	{
		if (!_settings.volumetricAdaptive) {
			_adaptiveExtra = 0;
			return;
		}
		constexpr std::uint32_t kInterval = 120, kWindow = 24;
		if (++_adaptFrames < kInterval - kWindow)
			return;
		cs::render::profiling::KeepActive();
		float total = 0.0f;
		bool found = false;
		for (const auto& result : cs::render::profiling::GetProfiler().GetResults()) {
			if (result.valid && result.name.starts_with("Atmosphere::Froxel")) {
				total += result.gpuTimeMs;
				found = true;
			}
		}
		if (found)
			_froxelMs = _froxelMs > 0.0f ? std::lerp(_froxelMs, total, 0.2f) : total;
		if (_adaptFrames < kInterval)
			return;
		_adaptFrames = 0;
		if (_froxelMs > _settings.volumetricBudget * 1.15f && _adaptiveExtra < kMaxAdaptiveExtra) {
			_adaptiveExtra += 4;
			_froxelMs = 0.0f;
		} else if (_froxelMs > 0.0f && _froxelMs < _settings.volumetricBudget * 0.5f && _adaptiveExtra > 0) {
			_adaptiveExtra -= 4;
			_froxelMs = 0.0f;
		}
	}

	void Atmosphere::WriteSharedData(cs::render::SharedFeatureDataCB&, cs::render::FO4SharedDataCB& a_fo4)
	{
		// The host has filled the engine's DALC rows (gamma 2.2 coefficients); an up-facing normal reads z + w.
		const auto& rows = a_fo4.DirectionalAmbient;
		const auto up = [](const DirectX::XMFLOAT4& a_row) { return std::pow((std::max)(a_row.z + a_row.w, 0.0f), 2.2f); };
		_ambientUp.store(Luminance(up(rows[0]), up(rows[1]), up(rows[2])), std::memory_order_relaxed);
		// A light color A lights a surface as albedo * A: the mean over the six axes is the FO4 radiance of the uniform
		// environment the scene's ambient stands for.
		for (int channel = 0; channel < 3; ++channel) {
			const auto& row = rows[channel];
			const auto read = [&row](float a_x, float a_y, float a_z) { return std::pow((std::max)(row.x * a_x + row.y * a_y + row.z * a_z + row.w, 0.0f), 2.2f); };
			_ambientMean[channel].store((read(1, 0, 0) + read(-1, 0, 0) + read(0, 1, 0) + read(0, -1, 0) + read(0, 0, 1) + read(0, 0, -1)) / 6.0f, std::memory_order_relaxed);
		}

		if (!_produced.load(std::memory_order_acquire))
			return;
		static_assert(sizeof(Params) == sizeof(a_fo4.AtmosphereData), "FO4SharedDataCB::AtmosphereData holds ATMOSPHERE_ROW_COUNT rows");
		std::memcpy(a_fo4.AtmosphereData, _params.data(), sizeof(a_fo4.AtmosphereData));
	}

	void Atmosphere::CollectTelemetry(cs::telemetry::Sink& a_sink) const
	{
		a_sink.Field("produced", _produced.load(std::memory_order_acquire));
		a_sink.Field("sun_dir_z", static_cast<double>(_inputs.sunDir.z));
		a_sink.Field("moon_dir_z", static_cast<double>(_inputs.moonDir.z));
		a_sink.Field("moon_visible", _inputs.moonVisible);
		a_sink.Field("camera_altitude_km", static_cast<double>(_inputs.cameraAltitudeKm));
		a_sink.Field("sun_illuminance", static_cast<double>(_inputs.sunIlluminance));
		a_sink.Field("moon_illuminance", static_cast<double>(_inputs.moonIlluminance));
		a_sink.Field("fog_far", static_cast<double>(_inputs.fogFar));
		a_sink.Field("weather_haze", static_cast<double>(_inputs.weatherHaze));
		a_sink.Field("medium_rebuilds", static_cast<std::int64_t>(_mediumTask.runs));
		cs::render::profiling::CollectPassTimings(a_sink, *this);
	}

	void Atmosphere::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		if (_failed)
			dmui::ui::TextDisabled("Shaders or resources failed; the stock sky is in use.");
		if (const ui::Section section{ "atmosphere-sky", "Sky" }; section) {
			field(&Settings::skyBrightness, { .format = "%.2f" });
			field(&Settings::authoredBlend, { .format = "%.2f" });
			field(&Settings::weatherSkyBlend, { .format = "%.2f" });
			field(&Settings::twilightLift, { .format = "%.1f deg" });
			field(&Settings::authoredBrightness, { .format = "%.2f" });
			field(&Settings::cloudRelight, { .format = "%.2f" });
			field(&Settings::sunGlare, { .format = "%.2f" });
			field(&Settings::starBrightness, { .format = "%.2f" });
			field(&Settings::sunDiameter, { .format = "%.2f deg" });
			field(&Settings::sunDiscBrightness, { .format = "%.0f", .flags = dmui::ui::SliderFlags::kLogarithmic });
		}
		if (const ui::Section section{ "atmosphere-medium", "Atmosphere" }; section) {
			field(&Settings::haze, { .format = "%.2f" });
			field(&Settings::weatherHaze);
			field(&Settings::ozone, { .format = "%.2f" });
			field(&Settings::groundAlbedo, { .format = "%.2f" });
			field(&Settings::multipleScattering, { .format = "%.2f" });
		}
		if (const ui::Section section{ "atmosphere-fog", "Fog" }; section) {
			field(&Settings::fog);
			field(&Settings::fogDensity, { .format = "%.2f" });
			field(&Settings::fogPhase, { .format = "%.2f" });
			field(&Settings::fogAlbedo, { .format = "%.2f" });
			field(&Settings::fogGameAmbient, { .format = "%.2f" });
			field(&Settings::coveredStockFog, { .format = "%.2f" });
			field(&Settings::skyMatchedFog, { .format = "%.2f" });
			field(&Settings::skyMatchedHaze, { .format = "%.2f" });
		}
		if (const ui::Section section{ "atmosphere-volumetric", "Volumetric Light" }; section) {
			field(&Settings::volumetric);
			field(&Settings::volumetricRange, { .format = "%.0f m" });
			field(&Settings::volumetricQuality);
			field(&Settings::volumetricHistory, { .format = "%.2f" });
			field(&Settings::volumetricNoise, { .format = "%.2f" });
			field(&Settings::volumetricNoiseSize, { .format = "%.0f m" });
			field(&Settings::volumetricCheckerboard);
			field(&Settings::volumetricAdaptive);
			field(&Settings::volumetricBudget, { .format = "%.2f ms" });
			field(&Settings::nativeGodrays, { .format = "%.2f" });
			if (!SkySync::GetSingleton()->AppliesGodrayScale())
				dmui::ui::TextDisabled("Native godrays: Sky Sync is not loaded, so the game's godrays stay at full strength.");
			field(&Settings::volumetricLocalLights);
			field(&Settings::localLightScattering, { .format = "%.2f" });
			field(&Settings::localLightPhase, { .format = "%.2f" });
			field(&Settings::volumetricInteriors);
			field(&Settings::cloudShadows);
			field(&Settings::cloudShadowStrength, { .format = "%.2f" });
			dmui::ui::TextDisabled("%s", std::format("Cloud provider: {}", _cloudProvider ? _cloudProvider->Name() : std::string_view{ "none" }).c_str());
			field(&Settings::interiorFogDensity, { .format = "%.2f" });
			dmui::ui::TextDisabled("%s", std::format("Froxels {}x{}x{} ({}-pixel tiles), {:.2f} ms", _froxelDims[0], _froxelDims[1], _froxelDims[2], _froxelTile, _froxelMs).c_str());
		}
		if (const ui::Section section{ "atmosphere-clouds", "Volumetric Clouds" }; section) {
			field(&Settings::volumetricClouds);
			field(&Settings::cloudCoverage, { .format = "%.2f" });
			field(&Settings::cloudShapeSize, { .format = "%.1f" });
			field(&Settings::cloudDetailSize, { .format = "%.2f" });
			field(&Settings::cloudDetail, { .format = "%.2f" });
			field(&Settings::cloudSteps);
			field(&Settings::cloudAmbient, { .format = "%.2f" });
			field(&Settings::cloudMultipleScattering, { .format = "%.2f" });
			field(&Settings::cloudNoiseBlur, { .format = "%.2f" });
			field(&Settings::cloudBodies, { .format = "%.2f" });
			field(&Settings::cloudBodyFill, { .format = "%.2f" });
			field(&Settings::cloudBodyTop, { .format = "%.2f" });
			field(&Settings::cloudFragments, { .format = "%.2f" });
			field(&Settings::cloudTypeProfiles, { .format = "%.2f" });
			field(&Settings::cloudMidTexture);
			field(&Settings::cloudHighShading, { .format = "%.2f" });
			field(&Settings::cloudAccumulation, { .format = "%.2f" });
			field(&Settings::cloudJitter);
			field(&Settings::cloudResolution);
			field(&Settings::cloudCurl, { .format = "%.2f" });
			field(&Settings::cloudPenetration, { .format = "%.2f" });
			field(&Settings::cloudForwardFade, { .format = "%.1f" });
			field(&Settings::cloudForwardScattering, { .format = "%.2f" });
			field(&Settings::cloudSkyOcclusion, { .format = "%.2f" });
			field(&Settings::cloudGroundBounce, { .format = "%.2f" });
			field(&Settings::cloudMultipleFalloff, { .format = "%.2f" });
			field(&Settings::cloudPowder, { .format = "%.2f" });
			field(&Settings::cloudDetailFine, { .format = "%.2f" });
			field(&Settings::cloudLightErosion, { .format = "%.2f" });
			field(&Settings::cloudLightSamples);
			field(&Settings::cloudLightStep, { .format = "%.3f" });
			field(&Settings::cloudSkyDirection, { .format = "%.2f" });
			field(&Settings::cloudEdgeSharpness, { .format = "%.2f" });
			field(&Settings::cloudDeepTint, { .format = "%.2f" });
			field(&Settings::cloudDebugView);
			// Only while the 2D layers stay (CloudReplaceLayers off); otherwise the pull is 0 and the slider does nothing.
			if (!_settings.cloudReplaceLayers)
				field(&Settings::cloudLayerPull, { .format = "%.2f" });
			field(&Settings::cloudDistance, { .format = "%.0f" });
			dmui::ui::TextDisabled("%s", std::format("Weather class {} (from {}), coverage {:.2f}, type {:.2f}, base {:.2f} km, thickness {:.2f} km", kCloudClassNames[_inputs.cloudClass % kCloudClassCount], kCloudClassNames[_inputs.cloudLastClass % kCloudClassCount], _inputs.cloudCoverage, _inputs.cloudType, _inputs.cloudBase, _inputs.cloudThickness).c_str());
		}
		if (const ui::Section section{ "atmosphere-cloud-weathers", "Clouds by Weather" }; section) {
			field(&Settings::cloudPrecipitation);
			dmui::ui::TextDisabled("Clear");
			field(&Settings::cloudClearCoverage, { .format = "%.2f" });
			field(&Settings::cloudClearType, { .format = "%.2f" });
			field(&Settings::cloudClearAltocumulus, { .format = "%.2f" });
			field(&Settings::cloudClearCirrus, { .format = "%.2f" });
			field(&Settings::cloudClearBase, { .format = "%.2f km" });
			field(&Settings::cloudClearThickness, { .format = "%.2f km" });
			field(&Settings::cloudClearDensity, { .format = "%.0f" });
			dmui::ui::TextDisabled("Fair");
			field(&Settings::cloudFairCoverage, { .format = "%.2f" });
			field(&Settings::cloudFairType, { .format = "%.2f" });
			field(&Settings::cloudFairAltocumulus, { .format = "%.2f" });
			field(&Settings::cloudFairCirrus, { .format = "%.2f" });
			field(&Settings::cloudFairBase, { .format = "%.2f km" });
			field(&Settings::cloudFairThickness, { .format = "%.2f km" });
			field(&Settings::cloudFairDensity, { .format = "%.0f" });
			dmui::ui::TextDisabled("Cloudy");
			field(&Settings::cloudCloudyCoverage, { .format = "%.2f" });
			field(&Settings::cloudCloudyType, { .format = "%.2f" });
			field(&Settings::cloudCloudyAltocumulus, { .format = "%.2f" });
			field(&Settings::cloudCloudyCirrus, { .format = "%.2f" });
			field(&Settings::cloudCloudyBase, { .format = "%.2f km" });
			field(&Settings::cloudCloudyThickness, { .format = "%.2f km" });
			field(&Settings::cloudCloudyDensity, { .format = "%.0f" });
			dmui::ui::TextDisabled("Very cloudy");
			field(&Settings::cloudVeryCloudyCoverage, { .format = "%.2f" });
			field(&Settings::cloudVeryCloudyType, { .format = "%.2f" });
			field(&Settings::cloudVeryCloudyAltocumulus, { .format = "%.2f" });
			field(&Settings::cloudVeryCloudyCirrus, { .format = "%.2f" });
			field(&Settings::cloudVeryCloudyBase, { .format = "%.2f km" });
			field(&Settings::cloudVeryCloudyThickness, { .format = "%.2f km" });
			field(&Settings::cloudVeryCloudyDensity, { .format = "%.0f" });
			dmui::ui::TextDisabled("Bright overcast");
			field(&Settings::cloudBrightOvercastCoverage, { .format = "%.2f" });
			field(&Settings::cloudBrightOvercastType, { .format = "%.2f" });
			field(&Settings::cloudBrightOvercastAltocumulus, { .format = "%.2f" });
			field(&Settings::cloudBrightOvercastCirrus, { .format = "%.2f" });
			field(&Settings::cloudBrightOvercastBase, { .format = "%.2f km" });
			field(&Settings::cloudBrightOvercastThickness, { .format = "%.2f km" });
			field(&Settings::cloudBrightOvercastDensity, { .format = "%.0f" });
			dmui::ui::TextDisabled("Overcast");
			field(&Settings::cloudOvercastCoverage, { .format = "%.2f" });
			field(&Settings::cloudOvercastType, { .format = "%.2f" });
			field(&Settings::cloudOvercastAltocumulus, { .format = "%.2f" });
			field(&Settings::cloudOvercastCirrus, { .format = "%.2f" });
			field(&Settings::cloudOvercastBase, { .format = "%.2f km" });
			field(&Settings::cloudOvercastThickness, { .format = "%.2f km" });
			field(&Settings::cloudOvercastDensity, { .format = "%.0f" });
			dmui::ui::TextDisabled("Dark overcast");
			field(&Settings::cloudDarkOvercastCoverage, { .format = "%.2f" });
			field(&Settings::cloudDarkOvercastType, { .format = "%.2f" });
			field(&Settings::cloudDarkOvercastAltocumulus, { .format = "%.2f" });
			field(&Settings::cloudDarkOvercastCirrus, { .format = "%.2f" });
			field(&Settings::cloudDarkOvercastBase, { .format = "%.2f km" });
			field(&Settings::cloudDarkOvercastThickness, { .format = "%.2f km" });
			field(&Settings::cloudDarkOvercastDensity, { .format = "%.0f" });
			dmui::ui::TextDisabled("Rain");
			field(&Settings::cloudRainCoverage, { .format = "%.2f" });
			field(&Settings::cloudRainType, { .format = "%.2f" });
			field(&Settings::cloudRainAltocumulus, { .format = "%.2f" });
			field(&Settings::cloudRainCirrus, { .format = "%.2f" });
			field(&Settings::cloudRainBase, { .format = "%.2f km" });
			field(&Settings::cloudRainThickness, { .format = "%.2f km" });
			field(&Settings::cloudRainDensity, { .format = "%.0f" });
			dmui::ui::TextDisabled("Snow");
			field(&Settings::cloudSnowCoverage, { .format = "%.2f" });
			field(&Settings::cloudSnowType, { .format = "%.2f" });
			field(&Settings::cloudSnowAltocumulus, { .format = "%.2f" });
			field(&Settings::cloudSnowCirrus, { .format = "%.2f" });
			field(&Settings::cloudSnowBase, { .format = "%.2f km" });
			field(&Settings::cloudSnowThickness, { .format = "%.2f km" });
			field(&Settings::cloudSnowDensity, { .format = "%.0f" });
		}
		if (const ui::Section section{ "atmosphere-night", "Night" }; section) {
			field(&Settings::moonBrightness, { .format = "%.2f" });
			field(&Settings::moonDiscBrightness, { .format = "%.1f", .flags = dmui::ui::SliderFlags::kLogarithmic });
			field(&Settings::nightAirglow, { .format = "%.4f" });
			field(&Settings::sunIlluminance, { .format = "%.2f" });
		}
		// The W0.3 review: each baseline fix of the architecture audit behind its own toggle, off until signed off.
		if (const ui::Section section{ "atmosphere-review", "Baseline fixes (review)" }; section) {
			field(&Settings::fixCloudOcclusion);
			field(&Settings::fixCloudJitter);
			field(&Settings::fixCelestialBodies);
			field(&Settings::fixTwilightLift);
			field(&Settings::fixSkyFogLoop);
			field(&Settings::fixFogBaseCap);
			field(&Settings::fixCloudCellSize);
			field(&Settings::fixCloudPillars);
		}
		if (const ui::Section section{ "atmosphere-performance", "Performance" }; section) {
			field(&Settings::skyViewSteps);
			cs::render::profiling::KeepActive();
			float total = 0.0f;
			for (const auto& result : cs::render::profiling::GetProfiler().GetResults()) {
				if (!result.valid || !result.name.starts_with("Atmosphere::"))
					continue;
				total += result.gpuTimeMs;
				dmui::ui::TextDisabled("%s", std::format("{}: {:.3f} ms", result.name.substr(12), result.gpuTimeMs).c_str());
			}
			dmui::ui::TextDisabled("%s", std::format("Total: {:.3f} ms (medium LUTs rebuilt {} times)", total, _mediumTask.runs).c_str());
		}
	}

	void Atmosphere::DrawDebug()
	{
		dmui::ui::TextDisabled("%s", std::format("Produced {}, sun z {:.3f}, moon z {:.3f} ({}), camera {:.3f} km",
										 _produced.load(), _inputs.sunDir.z, _inputs.moonDir.z, _inputs.moonVisible ? "visible" : "hidden", _inputs.cameraAltitudeKm)
										 .c_str());
		dmui::ui::TextDisabled("%s", std::format("Sun illuminance {:.3f}, moon {:.4f}, fog far {:.0f}, weather haze {:.2f}",
										 _inputs.sunIlluminance, _inputs.moonIlluminance, _inputs.fogFar, _inputs.weatherHaze)
										 .c_str());
	}

	namespace
	{
		struct AutoRegister
		{
			AutoRegister() { FeatureManager::Get().Register(Atmosphere::GetSingleton()); }
		};
		static AutoRegister _autoRegister;
	}
}
