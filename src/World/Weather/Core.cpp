#include "World/Weather/Core.h"

#include "Log.h"
#include "Render/Engine.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameState.h"
#include "World/EditorIDs.h"
#include "World/GameTime.h"
#include "World/Sky.h"
#include "World/Weather.h"
#include "World/Weather/Classify.h"
#include "World/Weather/FogFit.h"
#include "World/Weather/Transition.h"
#include "World/WeatherControl.h"

#include "RE/B/BSTimer.h"
#include "RE/P/Precipitation.h"
#include "RE/S/Sky.h"
#include "RE/T/TESClimate.h"
#include "RE/T/TESDataHandler.h"
#include "RE/T/TESImageSpace.h"
#include "RE/T/TESRegion.h"
#include "RE/T/TESRegionData.h"
#include "RE/T/TESWeather.h"
#include "RE/W/WeatherEntry.h"

#include <array>
#include <atomic>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <intrin.h>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace cs::weather
{
	namespace
	{
		constexpr auto kPackDirectory = "Data\\F4SE\\Plugins\\CommonwealthShaders\\Weather";

		spdlog::logger* Logger()
		{
			static auto* logger = cs::log::Get("cs.weather");
			return logger;
		}

		struct PackValidator
		{
			std::string name;
			std::function<std::vector<std::string>(const Catalog&)> validate;
		};

		struct State
		{
			std::mutex mutex;
			std::shared_ptr<const Catalog> catalog = std::make_shared<Catalog>();
			std::vector<PackValidator> validators;
			std::vector<std::string> packWarnings;
			std::unordered_map<std::uint32_t, TraitsPtr> traits;
			TransitionTracker<const RE::TESWeather*> tracker;
			std::uint32_t frame = UINT32_MAX;
			Moment moment;
		};

		State& GetState()
		{
			static State state;
			return state;
		}

		std::uint8_t Flags(const RE::TESWeather& a_weather)
		{
			return static_cast<std::uint8_t>(a_weather.weatherData[static_cast<int>(RE::TESWeather::WeatherData::kFlags)]);
		}

		// The engine's last color update as the Sky::SetColor detour saw it: each color type's blend from the latest frame
		// that wrote it, and the sunlight that came out.
		struct ColorCapture
		{
			std::mutex mutex;
			std::array<ColorBlendCall, kColorTypes> calls{};
			// The frame (GetFrameCount() + 1) each type was last written in; 0 never.
			std::array<std::uint32_t, kColorTypes> frames{};
			RE::NiColor sunlight{};
		};

		ColorCapture& GetColorCapture()
		{
			static ColorCapture capture;
			return capture;
		}

		bool CalledByGame(const void* a_return)
		{
			static const auto range = [] {
				const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
				const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
				const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
				return std::pair{ base, base + nt->OptionalHeader.SizeOfImage };
			}();
			const auto address = reinterpret_cast<std::uintptr_t>(a_return);
			return address >= range.first && address < range.second;
		}

		void Capture(const RE::Sky& a_sky, const RE::NiColor& a_out, const RE::Sky::COLOR_BLEND& a_blend)
		{
			const auto offset = reinterpret_cast<std::uintptr_t>(&a_out) - reinterpret_cast<std::uintptr_t>(&a_sky.skyColor[0]);
			if (offset % sizeof(RE::NiColor) != 0 || offset / sizeof(RE::NiColor) >= kColorTypes)
				return;
			const auto index = offset / sizeof(RE::NiColor);
			auto& capture = GetColorCapture();
			const std::scoped_lock lock(capture.mutex);
			auto& call = capture.calls[index];
			call.type = static_cast<std::uint8_t>(index);
			std::ranges::copy(a_blend.colors, call.colors.begin());
			std::ranges::copy(a_blend.weights, call.weights.begin());
			capture.frames[index] = engine::GetFrameCount() + 1;
			if (index == RE::TESWeather::kSunlight)
				capture.sunlight = a_out;
		}

		// Only the game's own calls count: Sky Sync and other plugins re-blend some colors after the engine's update.
		struct Sky_SetColor
		{
			static void thunk(RE::Sky* a_sky, RE::NiColor& a_out, const RE::Sky::COLOR_BLEND* a_blend, float a_flash)
			{
				func(a_sky, a_out, a_blend, a_flash);
				if (a_sky && a_blend && CalledByGame(_ReturnAddress()))
					Capture(*a_sky, a_out, *a_blend);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		std::atomic_bool g_colorCapture{ false };

		float Luminance(const RE::NiColor& a_color)
		{
			return 0.2126f * a_color.r + 0.7152f * a_color.g + 0.0722f * a_color.b;
		}

		const ColorTable& TableOf(const RE::TESWeather& a_weather)
		{
			static_assert(sizeof(ColorTable) == sizeof(a_weather.colorData));
			return *reinterpret_cast<const ColorTable*>(&a_weather.colorData);
		}

		// A blend through the original Sky::SetColor.
		RE::NiColor Blend(RE::Sky& a_sky, const RE::Sky::COLOR_BLEND& a_blend)
		{
			RE::NiColor color{};
			if (g_colorCapture.load(std::memory_order_acquire))
				Sky_SetColor::func(&a_sky, color, &a_blend, 0.0f);
			else
				a_sky.SetColor(color, a_blend, 0.0f);
			return color;
		}

		// The engine's blend of one color type of a weather at a phase.
		RE::NiColor BlendAt(RE::Sky& a_sky, const RE::TESWeather& a_weather, std::size_t a_type, const DayPhase& a_phase)
		{
			RE::Sky::COLOR_BLEND blend{};
			for (std::size_t k = 0; k < 2; ++k) {
				if (a_phase.times[k] >= kColorTimes)
					continue;
				blend.colors[k] = a_weather.colorData[a_type][a_phase.times[k]];
				blend.weights[k] = a_phase.weights[k];
			}
			return Blend(a_sky, blend);
		}

		struct ClearReferenceCache
		{
			std::mutex mutex;
			const RE::TESClimate* climate = nullptr;
			std::size_t generation = SIZE_MAX;
			const RE::TESWeather* weather = nullptr;
			bool fromPacks = false;
		};

		ClearReferenceCache& GetClearReferenceCache()
		{
			static ClearReferenceCache cache;
			return cache;
		}

		// The clear sky the inferrer reads a record against (Infer): the packs' reference, else the base game's clearest skies
		// (CommonwealthClearestSkies) as the load order defines them, else as Fallout4.esm ships them (kBaseClearSky). Not
		// the first weather on the "clear" template: the catalog keys its weathers by form ID, so that would be whichever ID
		// sorts first (a Nuka-World clear once a pack put it there), and one weather's template would move every weather's
		// inference. Per catalog generation, so a weather's inference does not depend on where it is shown. There are two
		// clear-sky references on purpose: this one is the same everywhere, PickClearReference's (the daylight calibration's)
		// is the climate's own; both take the packs' reference first, so where a pack names one they are the same weather.
		// Only weather records call this, so the data is loaded and a reference not found now is not found later: the
		// generation is the only key.
		Record InferenceReference(const Catalog& a_catalog)
		{
			static std::mutex mutex;
			static std::size_t generation = SIZE_MAX;
			static Record reference = kBaseClearSky;
			const std::scoped_lock lock(mutex);
			if (generation != a_catalog.Generation()) {
				generation = a_catalog.Generation();
				const RE::TESWeather* weather = nullptr;
				for (const auto& key : a_catalog.ClearReferences()) {
					if ((weather = FindWeather(key)))
						break;
				}
				if (!weather)
					weather = FindWeather(kBaseClearSkyKey);
				reference = weather ? ReadRecord(*weather) : kBaseClearSky;
			}
			return reference;
		}

		// The clear-sky reference for a climate, cached per climate and catalog generation (see ClearReference).
		const RE::TESWeather* PickClearReference(const Catalog& a_catalog, const RE::TESClimate* a_climate, bool* a_fromPacks)
		{
			const auto* catalog = &a_catalog;
			auto& cache = GetClearReferenceCache();
			const std::scoped_lock lock(cache.mutex);
			if (cache.climate != a_climate || cache.generation != catalog->Generation()) {
				cache.climate = a_climate;
				cache.generation = catalog->Generation();
				cache.weather = nullptr;
				cache.fromPacks = false;
				// The packs' choice, the first that is loaded.
				for (const auto& key : catalog->ClearReferences()) {
					if (auto* weather = FindWeather(key)) {
						cache.weather = weather;
						cache.fromPacks = true;
						break;
					}
				}
				// Else the climate's weather on the "clear" template (the brightest daytime sunlight), then the pleasant
				// untinted one with the clearest air: the farthest daytime fog, the clear sky's own definition (classify::
				// Visibility is 1 for the reference and lower for every foggier weather), the sunlight breaking ties; then any
				// pleasant one (the brightest sunlight). The clearest air needs no game's fog scale: the absolute 14000 units
				// that stood here were NAC's (classify::Foggy, gone in W3's closing audit) and pushed Far Harbor's clear
				// weather (7763) to the last tier. On the records the picks are the same for NAC, the base game and Nuka-World.
				if (!cache.weather && a_climate) {
					float best = -1.0f;
					float bestFog = -1.0f;
					int bestTier = 3;
					// CommonLibF4's const BSSimpleList::begin() lacks its return, so the list is read through a mutable view.
					for (const auto* entry : const_cast<RE::TESWeatherList&>(a_climate->weatherList)) {
						const auto* weather = entry ? entry->weather : nullptr;
						if (!weather)
							continue;
						const auto weatherFlags = Flags(*weather);
						const auto key = engine::WeatherKey(weather);
						const auto day = static_cast<std::size_t>(RE::TESWeather::ColorTime::kDay);
						const bool clear = !key.empty() && catalog->Resolve(key, weatherFlags).templateName == "clear";
						const bool pleasant = (weatherFlags & flags::kPleasant) != 0;
						const bool plain = pleasant && classify::Tinted(weather->colorData[RE::TESWeather::kSkyUpper][day], weather->colorData[RE::TESWeather::kFogNear][day]) < 0.5f;
						const int tier = clear ? 0 : plain ? 1 :
						                         pleasant  ? 2 :
						                                     3;
						const float sun = DaySunlight(*weather);
						// FNAM: day near, day far, night near, night far, day power, night power.
						const float fog = tier == 1 ? classify::FogHalfDistance(weather->fogData[0], weather->fogData[1], weather->fogData[4]) : 0.0f;
						if (tier < 3 && (tier < bestTier || (tier == bestTier && (fog > bestFog || (fog == bestFog && sun > best))))) {
							bestTier = tier;
							best = sun;
							bestFog = fog;
							cache.weather = weather;
						}
					}
				}
			}
			if (a_fromPacks)
				*a_fromPacks = cache.fromPacks;
			return cache.weather;
		}

		// The engine's time of day from its latest color update, the sunlight that came out, and the clear sky's at the same
		// time. a_previous breaks ties between times with the same colors.
		Daylight ReadDaylight(RE::Sky& a_sky, const Moment& a_moment, const DayPhase& a_previous, const Catalog& a_catalog)
		{
			Daylight daylight;
			if (!g_colorCapture.load(std::memory_order_acquire) || !a_moment.current)
				return daylight;
			std::vector<ColorBlendCall> calls;
			RE::NiColor sunlight{};
			{
				auto& capture = GetColorCapture();
				const std::scoped_lock lock(capture.mutex);
				const auto latest = *std::ranges::max_element(capture.frames);
				// Nothing from the last couple of frames: the sky has not been updating its colors (a menu, a load).
				if (latest == 0 || engine::GetFrameCount() + 1 - latest > 2)
					return daylight;
				for (std::size_t type = 0; type < kColorTypes; ++type) {
					if (capture.frames[type] == latest)
						calls.push_back(capture.calls[type]);
				}
				sunlight = capture.sunlight;
			}
			daylight.phase = ResolveDayPhase(calls, &TableOf(*a_moment.current), a_moment.last ? &TableOf(*a_moment.last) : nullptr, a_previous);
			if (!daylight.phase.Valid())
				return daylight;
			daylight.sunlight = Luminance(sunlight);
			daylight.sunlightColor = sunlight;
			daylight.clear = PickClearReference(a_catalog, a_sky.currentClimate, &daylight.clearFromPacks);
			if (daylight.clear) {
				daylight.clearSunlightColor = BlendAt(a_sky, *daylight.clear, RE::TESWeather::kSunlight, daylight.phase);
				daylight.clearSunlight = Luminance(daylight.clearSunlightColor);
			}
			// A color time's sunlight as light, from the records (see Daylight::daySunlight).
			const auto sunlightOf = [&a_sky](const RE::TESWeather& a_weather, RE::TESWeather::ColorTime a_time) {
				const auto time = static_cast<std::size_t>(a_time);
				RE::Sky::COLOR_BLEND blend{};
				blend.colors[0] = a_weather.colorData[RE::TESWeather::kSunlight][time];
				blend.weights[0] = 1.0f;
				const auto* space = a_weather.imageSpace[time];
				const float scale = space && space->data.hdrData.sunlightScale > 0.0f ? space->data.hdrData.sunlightScale : 1.0f;
				return Daylight::LinearLuminance(Blend(a_sky, blend)) * scale;
			};
			constexpr auto kDay = RE::TESWeather::ColorTime::kDay;
			const float current = sunlightOf(*a_moment.current, kDay);
			const auto* last = a_moment.last != a_moment.current ? a_moment.last : nullptr;
			daylight.daySunlight = last ? std::lerp(sunlightOf(*last, kDay), current, std::clamp(a_moment.pct, 0.0f, 1.0f)) : current;
			if (daylight.clear) {
				daylight.clearDaySunlight = sunlightOf(*daylight.clear, kDay);
				daylight.clearNightSunlight = sunlightOf(*daylight.clear, RE::TESWeather::ColorTime::kNight);
			}
			return daylight;
		}

		// A weather record's air (Analyzer.h Air): its fog's half distances by day and night (FNAM: day near, day far, night
		// near, night far, day power, night power), its wind (DATA) and its fog as the description's air: the curve's fit
		// (FogFit.h), its near distances, greatest opacities and the height ranges' tops (FNAM 8-11: day height near and
		// range, night height near and range).
		Air ReadAir(const RE::TESWeather& a_weather)
		{
			const auto* fog = a_weather.fogData;
			const auto* data = a_weather.weatherData;
			const auto day = fog::CurveOf(fog, false), night = fog::CurveOf(fog, true);
			const auto dayFit = fog::CachedFit(day), nightFit = fog::CachedFit(night);
			return { classify::FogHalfDistance(fog[0], fog[1], fog[4]), classify::FogHalfDistance(fog[2], fog[3], fog[5]),
				static_cast<std::uint8_t>(data[static_cast<int>(RE::TESWeather::WeatherData::kWindSpeed)]),
				static_cast<std::uint8_t>(data[static_cast<int>(RE::TESWeather::WeatherData::kWindDir)]), dayFit.sigma, nightFit.sigma, dayFit.veil, nightFit.veil,
				day.maxOpacity, night.maxOpacity, day.nearDistance, night.nearDistance, fog[8] + fog[9], fog[10] + fog[11], day.farDistance, night.farDistance };
		}

		// The description's record level (W3.1): the air a weather's record gives as physical parameters, its visibility
		// against the clear-sky reference of the climate it is shown in (the one the sun calibration reads; the packs' where
		// they name one).
		std::vector<std::string_view> RecordLevel(std::string_view a_identity, Description& a_values)
		{
			const auto* weather = FindWeather(a_identity);
			if (!weather)
				return {};
			const auto* sky = RE::Sky::GetSingleton();
			const auto* reference = PickClearReference(*GetCatalog(), sky ? sky->currentClimate : nullptr, nullptr);
			const Air clear = reference ? ReadAir(*reference) : Air{};
			const auto air = ReadAirParameters(ReadAir(*weather), reference ? &clear : nullptr, true);
			a_values.visibility = air.visibility;
			a_values.visibilityNight = air.visibilityNight;
			a_values.windSpeed = air.windSpeed;
			a_values.windDirection = air.windDirection;
			a_values.fogMist = air.mist;
			a_values.fogMistNight = air.mistNight;
			a_values.fogMaxOpacity = air.maxOpacity;
			a_values.fogMaxOpacityNight = air.maxOpacityNight;
			a_values.fogMistStart = air.mistStart;
			a_values.fogMistStartNight = air.mistStartNight;
			a_values.hazeTop = air.hazeTop;
			a_values.hazeTopNight = air.hazeTopNight;
			a_values.fogReach = air.reach;
			a_values.fogReachNight = air.reachNight;
			return { "Visibility", "VisibilityNight", "WindSpeed", "WindDirection", "FogMist", "FogMistNight", "FogMistStart", "FogMistStartNight", "FogMaxOpacity", "FogMaxOpacityNight", "FogReach", "FogReachNight", "HazeTop",
				"HazeTopNight" };
		}

		// The frame's description, so the block's transition state advances once per frame whoever reads it.
		struct DescriptionFrame
		{
			std::mutex mutex;
			std::uint32_t frame = UINT32_MAX;
			Description value{};
		};

		DescriptionFrame& GetDescriptionFrame()
		{
			static DescriptionFrame frame;
			return frame;
		}

		// Per-frame dynamic weather simulation state (W6.1: thunderstorm lightning, wind gusts, rain wetness/puddles).
		struct DynamicFrame
		{
			std::mutex mutex;
			std::uint32_t frame = UINT32_MAX;
			Simulation simulation;
			DynamicState value{};
		};

		DynamicFrame& GetDynamicFrame()
		{
			static DynamicFrame frame;
			return frame;
		}

		// Cached exterior weather state for ExteriorBridge() (Phase 3).
		struct BridgeCache
		{
			std::mutex mutex;
			std::uint32_t frame = UINT32_MAX;
			ExteriorBridgeState value{};
			const RE::TESClimate* lastExteriorClimate = nullptr;
			const RE::TESWeather* lastExteriorCurrent = nullptr;
			const RE::TESWeather* lastExteriorPrevious = nullptr;
			float lastExteriorPct = 1.0f;
			float lastExteriorRain = 0.0f;
			float lastExteriorThunder = 0.0f;
			Daylight lastExteriorDaylight{};
			Description lastExteriorDescription{};
			ClearAir lastExteriorClearAir{};
			float lastSunriseBegin = 5.0f, lastSunriseEnd = 7.0f, lastSunsetBegin = 18.0f, lastSunsetEnd = 20.0f;
			bool hasExterior = false;
			const RE::TESWeather* testOverride = nullptr;
		};

		// Creation Engine TESRegionDataList & TESRegionDataWeather layouts (unwrapped in CommonLibF4).
		struct RegionDataListLayout
		{
			RE::BSSimpleList<RE::TESRegionData*> regionDataList;  // 00
			bool ownsDataMemory;                                  // 10
		};

		struct RegionDataWeatherLayout : public RE::TESRegionData
		{
			RE::BSSimpleList<RE::WeatherEntry*> weatherTypes;  // 10
		};

		const RE::TESWeather* FirstWeatherOfRegion(const RE::TESRegion& a_region) noexcept
		{
			if (a_region.currentWeather)
				return a_region.currentWeather;
			const auto* list = reinterpret_cast<const RegionDataListLayout*>(a_region.dataList);
			if (!list)
				return nullptr;
			for (auto* data : const_cast<RE::BSSimpleList<RE::TESRegionData*>&>(list->regionDataList)) {
				if (!data)
					continue;
				if (data->GetID() != RE::REGION_DATA_ID::kWeatherID)
					continue;
				auto* weatherData = static_cast<RegionDataWeatherLayout*>(data);
				for (const auto* entry : weatherData->weatherTypes) {
					if (entry && entry->weather)
						return entry->weather;
				}
			}
			return nullptr;
		}

		BridgeCache& GetBridgeCache()
		{
			static BridgeCache cache;
			return cache;
		}

		std::atomic_bool g_indoorLightningSync{ false };
		std::atomic_bool g_continuityEnabled{ true };

		// Unpacks a TESWeather RGBA color slot into linear RGB (pow 2.2), matching Fallout 4's deferred light conversion.
		RE::NiColor UnpackWeatherColorLinear(const RE::TESWeather& a_weather, std::size_t a_type, RE::TESWeather::ColorTime a_time) noexcept
		{
			const auto packed = a_weather.colorData[a_type][static_cast<std::size_t>(a_time)];
			const auto toLin = [](std::uint32_t a_byte) {
				return std::pow(static_cast<float>(a_byte) / 255.0f, 2.2f);
			};
			return { toLin(packed & 0xFFu), toLin((packed >> 8) & 0xFFu), toLin((packed >> 16) & 0xFFu) };
		}

		float ReadWeatherSunlightHdrScale(const RE::TESWeather& a_weather, RE::TESWeather::ColorTime a_time) noexcept
		{
			const auto* space = a_weather.imageSpace[static_cast<std::size_t>(a_time)];
			return space && space->data.hdrData.sunlightScale > 0.0f ? space->data.hdrData.sunlightScale : 1.0f;
		}

		// Evaluates a weather record's linear color at an arbitrary game hour against the climate sunrise/sunset windows
		// (used strictly inside Layer 1 for keep_layers weathers such as radstorms/dust when indoors).
		RE::NiColor EvaluateWeatherLinearAtHour(const RE::TESWeather& a_weather, std::size_t a_type, bool a_applySunHdr,
			float a_hour, float a_srBegin, float a_srEnd, float a_ssBegin, float a_ssEnd) noexcept
		{
			const float srMid = 0.5f * (a_srBegin + a_srEnd);
			const float ssMid = 0.5f * (a_ssBegin + a_ssEnd);
			using CT = RE::TESWeather::ColorTime;
			CT t0 = CT::kNight, t1 = CT::kNight;
			float w = 0.0f;
			if (a_hour >= a_srBegin && a_hour < srMid) {
				t0 = CT::kNight;
				t1 = CT::kSunrise;
				w = (a_hour - a_srBegin) / (std::max)(srMid - a_srBegin, 1e-3f);
			} else if (a_hour >= srMid && a_hour < a_srEnd) {
				t0 = CT::kSunrise;
				t1 = CT::kDay;
				w = (a_hour - srMid) / (std::max)(a_srEnd - srMid, 1e-3f);
			} else if (a_hour >= a_srEnd && a_hour < a_ssBegin) {
				t0 = CT::kDay;
				t1 = CT::kDay;
				w = 0.0f;
			} else if (a_hour >= a_ssBegin && a_hour < ssMid) {
				t0 = CT::kDay;
				t1 = CT::kSunset;
				w = (a_hour - a_ssBegin) / (std::max)(ssMid - a_ssBegin, 1e-3f);
			} else if (a_hour >= ssMid && a_hour < a_ssEnd) {
				t0 = CT::kSunset;
				t1 = CT::kNight;
				w = (a_hour - ssMid) / (std::max)(a_ssEnd - ssMid, 1e-3f);
			}
			w = std::clamp(w, 0.0f, 1.0f);
			const auto c0 = UnpackWeatherColorLinear(a_weather, a_type, t0);
			const auto c1 = UnpackWeatherColorLinear(a_weather, a_type, t1);
			const float s0 = a_applySunHdr ? ReadWeatherSunlightHdrScale(a_weather, t0) : 1.0f;
			const float s1 = a_applySunHdr ? ReadWeatherSunlightHdrScale(a_weather, t1) : 1.0f;
			return {
				std::lerp(c0.r * s0, c1.r * s1, w),
				std::lerp(c0.g * s0, c1.g * s1, w),
				std::lerp(c0.b * s0, c1.b * s1, w)
			};
		}

		float ReadWeatherThunderFreq(const RE::TESWeather* a_weather) noexcept
		{
			if (!a_weather)
				return 0.0f;
			return static_cast<float>(static_cast<std::uint8_t>(
					   a_weather->weatherData[static_cast<int>(RE::TESWeather::WeatherData::kThunderFreq)])) /
			       255.0f;
		}

		float ReadWeatherRecordDaySunlight(const RE::TESWeather& a_weather, RE::TESWeather::ColorTime a_time) noexcept
		{
			const auto lin = UnpackWeatherColorLinear(a_weather, RE::TESWeather::kSunlight, a_time);
			const float luma = 0.2126f * lin.r + 0.7152f * lin.g + 0.0722f * lin.b;
			return luma * ReadWeatherSunlightHdrScale(a_weather, a_time);
		}

		const RE::TESClimate* FindFallbackExteriorClimate(const RE::Sky* a_sky) noexcept
		{
			if (a_sky && a_sky->currentClimate && !a_sky->currentClimate->weatherList.empty())
				return a_sky->currentClimate;
			auto* handler = RE::TESDataHandler::GetSingleton();
			if (!handler)
				return nullptr;
			// Prefer Fallout4.esm DefaultClimate (0x0000015F) if loaded, else the first climate with weathers.
			if (auto* def = handler->LookupForm<RE::TESClimate>(0x0000015Fu, "Fallout4.esm"); def && !def->weatherList.empty())
				return def;
			for (const auto* climate : handler->GetFormArray<RE::TESClimate>()) {
				if (climate && !climate->weatherList.empty())
					return climate;
			}
			return nullptr;
		}

		bool IsRainWeather(const RE::TESWeather* a_weather) noexcept
		{
			if (!a_weather)
				return false;
			const auto f = Flags(*a_weather);
			// Rain only (kRainy = 0x4); snow (kSnow = 0x8) is intentionally excluded.
			return (f & flags::kRainy) != 0 && (f & flags::kSnow) == 0;
		}

		float ReadRainIntensity(const RE::Sky& a_sky, float a_pct, bool a_interior) noexcept
		{
			if (a_interior)
				return 0.0f;
			float weight = 0.0f;
			if (IsRainWeather(a_sky.currentWeather)) {
				const float begin = static_cast<float>(static_cast<std::uint8_t>(
										a_sky.currentWeather->weatherData[static_cast<int>(RE::TESWeather::WeatherData::kBeginPrecip)])) /
				                    255.0f;
				if (!a_sky.lastWeather || a_pct >= 1.0f)
					weight += 1.0f;
				else if (begin < 1.0f)
					weight += std::clamp((a_pct - begin) / (1.0f - begin), 0.0f, 1.0f);
			}
			if (a_sky.lastWeather && a_pct < 1.0f && IsRainWeather(a_sky.lastWeather)) {
				const float end = static_cast<float>(static_cast<std::uint8_t>(
									  a_sky.lastWeather->weatherData[static_cast<int>(RE::TESWeather::WeatherData::kEndPrecip)])) /
				                  255.0f;
				if (end > 0.0f)
					weight += std::clamp(1.0f - a_pct / end, 0.0f, 1.0f);
			}
			weight = std::clamp(weight, 0.0f, 1.0f);
			if (a_sky.precip && a_sky.precip->precipParticleGeometry)
				weight *= std::clamp(a_sky.precip->precipFadeScale, 0.0f, 1.0f);
			return weight;
		}

		float ReadWeatherByteBlended(const RE::Sky& a_sky, RE::TESWeather::WeatherData a_field, float a_pct) noexcept
		{
			const auto read = [a_field](const RE::TESWeather* a_weather) noexcept {
				return a_weather ? static_cast<float>(static_cast<std::uint8_t>(a_weather->weatherData[static_cast<int>(a_field)])) / 255.0f : 0.0f;
			};
			const float current = read(a_sky.currentWeather);
			return a_sky.lastWeather ? std::lerp(read(a_sky.lastWeather), current, a_pct) : current;
		}
	}

	DescriptionBlock& GetDescriptionBlock()
	{
		static DescriptionBlock block{ "description", kDescriptionSchema, kDescriptionVariables, { .art = kDescriptionArtVariables } };
		static const bool attached = [] {
			Attach(block, std::function<Description()>([] { return Description{}; }));
			block.SetRecordLevel(RecordLevel);
			return true;
		}();
		static_cast<void>(attached);
		return block;
	}

	void ConfigureDescription(const toml::table& a_root)
	{
		const auto* weather = a_root["weather"].as_table();
		const toml::node* edits = weather ? weather->get("description") : nullptr;
		auto& block = GetDescriptionBlock();
		std::string error;
		block.Configure(edits, error);
		for (const auto& warning : block.Warnings())
			Logger()->warn("Weather description: {}", warning);
	}

	feature_config::WriteResult SaveDescription()
	{
		const std::array path{ std::string_view("weather"), std::string_view("description") };
		return feature_config::UpdateOwnedSettings(path, GetDescriptionBlock().Serialize());
	}

	Description CurrentDescription()
	{
		const auto* graphics = engine::GetGraphicsState();
		const auto frame = graphics ? graphics->frameCount : UINT32_MAX;
		auto& state = GetDescriptionFrame();
		const std::scoped_lock lock(state.mutex);
		if (frame != UINT32_MAX && frame == state.frame)
			return state.value;
		state.value = Evaluate(GetDescriptionBlock(), Description{});
		state.frame = frame;
		return state.value;
	}

	Description DescriptionOf(const Traits& a_traits)
	{
		return GetDescriptionBlock().Layer(Description{}, a_traits.resolved, a_traits.key, a_traits.generation);
	}

	DynamicState CurrentDynamicState()
	{
		const auto* graphics = engine::GetGraphicsState();
		const auto frame = graphics ? graphics->frameCount : UINT32_MAX;
		{
			auto& dyn = GetDynamicFrame();
			const std::scoped_lock lock(dyn.mutex);
			if (frame != UINT32_MAX && frame == dyn.frame)
				return dyn.value;
		}
		// Read moment and description outside dyn.mutex to avoid lock-ordering cycles.
		const auto moment = Current();
		const auto description = CurrentDescription();
		const bool indoorLightning = moment.interior && g_indoorLightningSync.load(std::memory_order_relaxed);
		const auto bridge = indoorLightning ? ExteriorBridge() : ExteriorBridgeState{};
		const auto* timer = RE::BSTimer::GetSingleton();
		const auto frameState = cs::render::GetFrameState();
		const auto camera = engine::GetCapturedWorldCameraRecord();

		SimulationInput input{};
		input.realDeltaSec = timer && !frameState.paused ? (std::max)(timer->realTimeDelta, 0.0f) : 0.0f;
		input.gameHour = moment.hour;
		input.hasGameHour = moment.current != nullptr || moment.interior;
		input.interior = moment.interior;
		input.allowIndoorLightning = indoorLightning;
		input.indoorThunderFreq = indoorLightning && bridge.valid ? bridge.thunderFreq : 0.0f;
		input.reset = frameState.HasReset(cs::render::kWorldAnchoredResets);
		input.engineFlash = moment.flash;
		input.engineFlashTime = moment.flashTime;
		input.engineWetness = moment.engineWetness;
		input.rainIntensity = moment.rainIntensity;
		input.meanWindSpeed = description.windSpeed;
		input.meanWindDirection = description.windDirection;
		input.windTurbulence = moment.windTurbulence;
		input.windDirRangeDeg = moment.windDirRangeDeg;
		input.cloudBaseKm = indoorLightning && bridge.valid ? bridge.description.lowBase : description.lowBase;
		input.cloudThicknessKm = indoorLightning && bridge.valid ? bridge.description.lowThickness : description.lowThickness;
		input.cloudCoverage = indoorLightning && bridge.valid ? bridge.description.lowCoverage : description.lowCoverage;
		const auto& lightningRgb = indoorLightning && bridge.valid ? bridge.description.lightningColor : description.lightningColor;
		input.lightningColor[0] = lightningRgb[0];
		input.lightningColor[1] = lightningRgb[1];
		input.lightningColor[2] = lightningRgb[2];
		if (camera) {
			constexpr float kUnitsToKm = 1.0f / 70000.0f;
			const auto origin = engine::CameraWorldOrigin(*camera);
			input.cameraZKm = origin.z * kUnitsToKm;
			const auto basis = engine::GetCameraWorldBasis(*camera);
			const float lenXY = std::sqrt(basis.forward.x * basis.forward.x + basis.forward.y * basis.forward.y);
			if (lenXY > 1e-4f) {
				input.cameraForwardXY[0] = basis.forward.x / lenXY;
				input.cameraForwardXY[1] = basis.forward.y / lenXY;
				input.hasCameraForward = true;
			}
		}
		float sunX = 0.0f, sunY = 0.0f, sunZ = 0.0f;
		if (engine::TryGetSunDiscDirectionWS(sunX, sunY, sunZ))
			input.sunElevationSin = sunZ;
		else if (engine::TryGetSunDirectionWS(sunX, sunY, sunZ))
			input.sunElevationSin = -sunZ;

		auto& dyn = GetDynamicFrame();
		const std::scoped_lock lock(dyn.mutex);
		if (frame != UINT32_MAX && frame == dyn.frame)
			return dyn.value;
		dyn.value = dyn.simulation.Step(input);
		dyn.frame = frame;
		return dyn.value;
	}

	void TriggerTestLightning(float a_azimuthDeg, float a_distanceKm, float a_heightFrac, float a_holdPulse, float a_radiusKm, bool a_relativeToCamera,
		lightning::BoltKind a_boltKind, std::uint32_t a_seed)
	{
		auto& dyn = GetDynamicFrame();
		const std::scoped_lock lock(dyn.mutex);
		dyn.simulation.TriggerLightning(a_azimuthDeg, a_distanceKm, a_heightFrac, a_holdPulse, a_radiusKm, a_relativeToCamera, a_boltKind, a_seed);
		dyn.frame = UINT32_MAX;
	}

	void ClearTestLightning()
	{
		auto& dyn = GetDynamicFrame();
		const std::scoped_lock lock(dyn.mutex);
		dyn.simulation.ClearLightningOverride();
		dyn.value = dyn.simulation.Current();
		dyn.frame = UINT32_MAX;
	}

	void SetWetnessOverride(float a_wetness, float a_puddleWetness, float a_rainRippleRate)
	{
		auto& dyn = GetDynamicFrame();
		const std::scoped_lock lock(dyn.mutex);
		dyn.simulation.SetWetnessOverride(a_wetness, a_puddleWetness, a_rainRippleRate);
		dyn.frame = UINT32_MAX;
	}

	void ClearWetnessOverride()
	{
		auto& dyn = GetDynamicFrame();
		const std::scoped_lock lock(dyn.mutex);
		dyn.simulation.ClearWetnessOverride();
		dyn.frame = UINT32_MAX;
	}

	void SetIndoorLightningSync(bool a_enabled) noexcept
	{
		g_indoorLightningSync.store(a_enabled, std::memory_order_relaxed);
	}

	void SetExteriorBridgeOverride(const RE::TESWeather* a_weather)
	{
		auto& cache = GetBridgeCache();
		const std::scoped_lock lock(cache.mutex);
		cache.testOverride = a_weather;
		cache.frame = UINT32_MAX;
	}

	void ClearExteriorBridgeOverride()
	{
		auto& cache = GetBridgeCache();
		const std::scoped_lock lock(cache.mutex);
		cache.testOverride = nullptr;
		cache.frame = UINT32_MAX;
	}

	ExteriorBridgeState ExteriorBridge()
	{
		const auto* graphics = engine::GetGraphicsState();
		const auto frame = graphics ? graphics->frameCount : UINT32_MAX;
		{
			auto& cache = GetBridgeCache();
			const std::scoped_lock lock(cache.mutex);
			if (frame != UINT32_MAX && frame == cache.frame)
				return cache.value;
		}
		// Read Current(), CurrentDescription() and sky outside cache.mutex to prevent lock-order inversion.
		const auto moment = Current();
		const auto* sky = RE::Sky::GetSingleton();
		const auto description = !moment.interior ? CurrentDescription() : Description{};
		const auto catalog = GetCatalog();

		auto& cache = GetBridgeCache();
		const std::scoped_lock lock(cache.mutex);
		if (frame != UINT32_MAX && frame == cache.frame)
			return cache.value;

		if (!moment.interior && sky && sky->currentClimate && moment.current) {
			cache.hasExterior = true;
			cache.lastExteriorClimate = sky->currentClimate;
			cache.lastExteriorCurrent = moment.current;
			cache.lastExteriorPrevious = moment.previous;
			cache.lastExteriorPct = moment.pct;
			cache.lastExteriorRain = moment.rainIntensity;
			const float curThunder = ReadWeatherThunderFreq(moment.current);
			const float prevThunder = ReadWeatherThunderFreq(moment.previous);
			cache.lastExteriorThunder = moment.previous ? std::lerp(prevThunder, curThunder, moment.pct) : curThunder;
			if (moment.daylight.clear && moment.daylight.clearDaySunlight > 0.0f)
				cache.lastExteriorDaylight = moment.daylight;
			else if (!cache.lastExteriorDaylight.clear || cache.lastExteriorDaylight.clearDaySunlight <= 0.0f) {
				if (const auto* clear = PickClearReference(*catalog, sky->currentClimate, nullptr)) {
					cache.lastExteriorDaylight.clear = clear;
					cache.lastExteriorDaylight.clearDaySunlight = ReadWeatherRecordDaySunlight(*clear, RE::TESWeather::ColorTime::kDay);
					cache.lastExteriorDaylight.clearNightSunlight = ReadWeatherRecordDaySunlight(*clear, RE::TESWeather::ColorTime::kNight);
				}
			}
			cache.lastExteriorDescription = description;
			cache.lastExteriorClearAir = ClearAirOf(sky->currentClimate);
			cache.lastSunriseBegin = moment.climate ? moment.sunriseBegin : 5.0f;
			cache.lastSunriseEnd = moment.climate ? (std::max)(moment.sunriseEnd, cache.lastSunriseBegin + 0.25f) : 7.0f;
			cache.lastSunsetBegin = moment.climate ? moment.sunsetBegin : 18.0f;
			cache.lastSunsetEnd = moment.climate ? (std::max)(moment.sunsetEnd, cache.lastSunsetBegin + 0.25f) : 20.0f;
		}

		ExteriorBridgeState out{};
		const float liveHour = sky ? sky->currentGameHour : 12.0f;
		if (cache.testOverride) {
			const auto* climate = cache.lastExteriorClimate ? cache.lastExteriorClimate : FindFallbackExteriorClimate(sky);
			if (climate) {
				out.valid = true;
				out.fromExterior = true;
				out.climate = climate;
				out.current = cache.testOverride;
				out.previous = nullptr;
				out.pct = 1.0f;
				out.hour = liveHour;
				out.sunriseBegin = climate->sunriseBegin / 6.0f;
				out.sunriseEnd = (std::max)(climate->sunriseEnd / 6.0f, out.sunriseBegin + 0.25f);
				out.sunsetBegin = climate->sunsetBegin / 6.0f;
				out.sunsetEnd = (std::max)(climate->sunsetEnd / 6.0f, out.sunsetBegin + 0.25f);
				if (cache.lastExteriorDaylight.clear && cache.lastExteriorDaylight.clearDaySunlight > 0.0f) {
					out.daylight = cache.lastExteriorDaylight;
				} else if (const auto* clear = PickClearReference(*catalog, climate, nullptr)) {
					out.daylight.clear = clear;
					out.daylight.clearDaySunlight = ReadWeatherRecordDaySunlight(*clear, RE::TESWeather::ColorTime::kDay);
					out.daylight.clearNightSunlight = ReadWeatherRecordDaySunlight(*clear, RE::TESWeather::ColorTime::kNight);
				}
				if (const auto traits = TraitsOf(cache.testOverride))
					out.description = DescriptionOf(*traits);
				out.clearAir = ClearAirOf(climate);
				out.thunderFreq = ReadWeatherThunderFreq(cache.testOverride);
				out.rainIntensity = IsRainWeather(cache.testOverride) ? 1.0f : 0.0f;
			}
		} else if (cache.hasExterior && cache.lastExteriorClimate && cache.lastExteriorCurrent) {
			out.valid = true;
			out.fromExterior = true;
			out.climate = cache.lastExteriorClimate;
			out.current = cache.lastExteriorCurrent;
			out.previous = cache.lastExteriorPrevious;
			out.pct = cache.lastExteriorPct;
			out.hour = liveHour;
			out.sunriseBegin = cache.lastSunriseBegin;
			out.sunriseEnd = cache.lastSunriseEnd;
			out.sunsetBegin = cache.lastSunsetBegin;
			out.sunsetEnd = cache.lastSunsetEnd;
			out.daylight = cache.lastExteriorDaylight;
			out.description = cache.lastExteriorDescription;
			out.clearAir = cache.lastExteriorClearAir;
			out.thunderFreq = cache.lastExteriorThunder;
			out.rainIntensity = cache.lastExteriorRain;
		} else if (const auto* fallbackClimate = FindFallbackExteriorClimate(sky)) {
			if (const auto* clear = PickClearReference(*catalog, fallbackClimate, nullptr)) {
				out.valid = true;
				out.fromExterior = false;
				out.climate = fallbackClimate;
				out.current = clear;
				out.previous = nullptr;
				out.pct = 1.0f;
				out.hour = liveHour;
				out.sunriseBegin = fallbackClimate->sunriseBegin / 6.0f;
				out.sunriseEnd = (std::max)(fallbackClimate->sunriseEnd / 6.0f, out.sunriseBegin + 0.25f);
				out.sunsetBegin = fallbackClimate->sunsetBegin / 6.0f;
				out.sunsetEnd = (std::max)(fallbackClimate->sunsetEnd / 6.0f, out.sunsetBegin + 0.25f);
				out.daylight.clear = clear;
				out.daylight.clearDaySunlight = ReadWeatherRecordDaySunlight(*clear, RE::TESWeather::ColorTime::kDay);
				out.daylight.clearNightSunlight = ReadWeatherRecordDaySunlight(*clear, RE::TESWeather::ColorTime::kNight);
				if (const auto traits = TraitsOf(clear))
					out.description = DescriptionOf(*traits);
				out.clearAir = ClearAirOf(fallbackClimate);
				out.thunderFreq = 0.0f;
				out.rainIntensity = 0.0f;
			}
		}

		// Evaluate keep_layers authored sky/sunlight colors at live game hour (strictly inside Layer 1) so radstorms
		// and dust storms tint interior skylights and daylight windows accurately as time advances indoors.
		if (out.valid && out.current) {
			const float keepShare = std::clamp(out.description.authoredSky, 0.0f, 1.0f);
			out.keepLayersShare = keepShare;
			if (keepShare > 1e-4f) {
				const auto evalBlended = [&](std::size_t a_type, bool a_hdr) {
					const auto cur = EvaluateWeatherLinearAtHour(*out.current, a_type, a_hdr, out.hour,
						out.sunriseBegin, out.sunriseEnd, out.sunsetBegin, out.sunsetEnd);
					if (!out.previous || out.pct >= 0.999f)
						return cur;
					const auto prev = EvaluateWeatherLinearAtHour(*out.previous, a_type, a_hdr, out.hour,
						out.sunriseBegin, out.sunriseEnd, out.sunsetBegin, out.sunsetEnd);
					return RE::NiColor{
						std::lerp(prev.r, cur.r, out.pct),
						std::lerp(prev.g, cur.g, out.pct),
						std::lerp(prev.b, cur.b, out.pct)
					};
				};
				out.keptSunRgb = evalBlended(RE::TESWeather::kSunlight, true);
				// Blend kSkyUpper + kHorizon + kEffectLighting for window radiance so eerie radstorm sky greens and
				// warm dust-storm horizons carry their true chromaticity through interior windows.
				const auto skyUpper = evalBlended(RE::TESWeather::kSkyUpper, false);
				const auto horizon = evalBlended(RE::TESWeather::kHorizon, false);
				const auto effect = evalBlended(RE::TESWeather::kEffectLighting, false);
				out.keptEffectRgb = {
					0.45f * horizon.r + 0.35f * skyUpper.r + 0.20f * effect.r,
					0.45f * horizon.g + 0.35f * skyUpper.g + 0.20f * effect.g,
					0.45f * horizon.b + 0.35f * skyUpper.b + 0.20f * effect.b
				};
			}
		}

		cache.value = out;
		cache.frame = frame;
		return out;
	}

	DaylightRegionInfo ClassifyEmittanceRegion(const RE::TESRegion* a_region) noexcept
	{
		DaylightRegionInfo info{};
		if (!a_region)
			return info;
		const auto* weather = FirstWeatherOfRegion(*a_region);
		if (!weather)
			return info;
		const auto& w = *weather;
		const auto readRgb = [&](std::size_t a_time, float (&a_rgb)[3]) {
			const auto packed = w.colorData[RE::TESWeather::kEffectLighting][a_time];
			a_rgb[0] = static_cast<float>(packed & 0xFFu) / 255.0f;
			a_rgb[1] = static_cast<float>((packed >> 8) & 0xFFu) / 255.0f;
			a_rgb[2] = static_cast<float>((packed >> 16) & 0xFFu) / 255.0f;
			return 0.2126f * a_rgb[0] + 0.7152f * a_rgb[1] + 0.0722f * a_rgb[2];
		};
		float dayRgb[3]{}, nightRgb[3]{};
		const float dayLuma = readRgb(static_cast<std::size_t>(RE::TESWeather::ColorTime::kDay), dayRgb);
		const float nightLuma = readRgb(static_cast<std::size_t>(RE::TESWeather::ColorTime::kNight), nightRgb);
		// Captures 100% of daylight window/bounce regions (FXLightRegionSunlight*, FXConcordSky: day >= 0.77,
		// night/day <= 0.35) while excluding inverted night lamps (day=0, night=1), underground Institute fake sky
		// (ratio=0.62), and Glowing Sea audio regions (day=0.25).
		if (dayLuma >= 0.55f && nightLuma <= dayLuma * 0.42f) {
			info.isDaylight = true;
			info.dayLuma = dayLuma;
			info.nightRatio = nightLuma / dayLuma;
			for (int c = 0; c < 3; ++c)
				info.dayChroma[c] = std::clamp(dayRgb[c] / dayLuma, 0.5f, 1.5f);
		}
		return info;
	}

	bool IsContinuityEnabled() noexcept
	{
		return g_continuityEnabled.load(std::memory_order_relaxed);
	}

	void SetContinuityEnabled(bool a_enabled) noexcept
	{
		g_continuityEnabled.store(a_enabled, std::memory_order_relaxed);
	}

	std::vector<RegionalWeatherCandidate> ActiveRegionWeatherCandidates(const RE::Sky& a_sky)
	{
		std::vector<RegionalWeatherCandidate> result;
		const auto appendList = [&](RE::BSSimpleList<RE::WeatherEntry*>& a_list) {
			for (const auto* entry : a_list) {
				if (!entry || !entry->weather || entry->chance == 0u)
					continue;
				if (entry->chanceVar && entry->chanceVar->value <= 0.0f)
					continue;
				result.push_back({ entry->weather, static_cast<float>(entry->chance) });
			}
		};
		if (const auto* region = a_sky.currentRegion) {
			if (const auto* list = reinterpret_cast<const RegionDataListLayout*>(region->dataList)) {
				for (auto* data : const_cast<RE::BSSimpleList<RE::TESRegionData*>&>(list->regionDataList)) {
					if (!data || data->GetID() != RE::REGION_DATA_ID::kWeatherID)
						continue;
					auto* weatherData = static_cast<RegionDataWeatherLayout*>(data);
					appendList(weatherData->weatherTypes);
				}
			}
		}
		if (result.empty() && a_sky.currentClimate)
			appendList(const_cast<RE::TESWeatherList&>(a_sky.currentClimate->weatherList));
		return result;
	}

	Moment ReadEngine(const RE::Sky& a_sky)
	{
		Moment moment;
		moment.current = a_sky.currentWeather;
		moment.last = a_sky.lastWeather;
		moment.previous = a_sky.lastWeather;
		moment.pct = std::clamp(a_sky.currentWeatherPct, 0.0f, 1.0f);
		moment.hour = a_sky.currentGameHour;
		if (const auto* climate = a_sky.currentClimate) {
			moment.climate = true;
			moment.sunriseBegin = climate->sunriseBegin / 6.0f;
			moment.sunriseEnd = climate->sunriseEnd / 6.0f;
			moment.sunsetBegin = climate->sunsetBegin / 6.0f;
			moment.sunsetEnd = climate->sunsetEnd / 6.0f;
		}
		moment.fullSky = a_sky.mode.get() == RE::Sky::Mode::kFull;
		moment.interior = engine::IsInterior();
		moment.flash = a_sky.flash;
		moment.flashTime = a_sky.flashTime;
		const float recordTurb = ReadWeatherByteBlended(a_sky, RE::TESWeather::WeatherData::kWindTurbulence, moment.pct);
		moment.windTurbulence = std::clamp(a_sky.windTurbulence > 0.0f ? a_sky.windTurbulence : recordTurb, 0.0f, 1.0f);
		moment.windDirRangeDeg = ReadWeatherByteBlended(a_sky, RE::TESWeather::WeatherData::kWindDirRange, moment.pct) * 180.0f;
		moment.rainIntensity = ReadRainIntensity(a_sky, moment.pct, moment.interior);
		moment.engineWetness = std::clamp(a_sky.precip ? a_sky.precip->wetness : a_sky.lastExtWetness, 0.0f, 1.0f);
		const auto& upper = a_sky.skyColor[RE::TESWeather::kSkyUpper];
		moment.skySaturation = classify::Saturation(upper.r, upper.g, upper.b);
		return moment;
	}

	Moment Current()
	{
		auto& state = GetState();
		const auto* graphics = engine::GetGraphicsState();
		const auto frame = graphics ? graphics->frameCount : UINT32_MAX;
		const std::scoped_lock lock(state.mutex);
		if (frame != UINT32_MAX && frame == state.frame)
			return state.moment;
		auto* sky = RE::Sky::GetSingleton();
		if (!sky) {
			state.moment = {};
			return state.moment;
		}
		auto moment = ReadEngine(*sky);
		state.tracker.Step(moment.current, moment.last);
		moment.previous = state.tracker.previous;
		moment.daylight = ReadDaylight(*sky, moment, state.moment.daylight.phase, *state.catalog);
		state.moment = moment;
		state.frame = frame;
		return moment;
	}

	TraitsPtr TraitsOf(const RE::TESWeather* a_weather)
	{
		if (!a_weather)
			return {};
		auto& state = GetState();
		std::shared_ptr<const Catalog> catalog;
		{
			const std::scoped_lock lock(state.mutex);
			if (const auto found = state.traits.find(a_weather->GetFormID()); found != state.traits.end())
				return found->second;
			catalog = state.catalog;
		}
		auto traits = std::make_shared<Traits>();
		traits->key = engine::WeatherKey(a_weather);
		traits->description = engine::DescribeWeather(a_weather);
		traits->flags = Flags(*a_weather);
		traits->covered = classify::Covered(traits->flags);
		const auto day = static_cast<std::size_t>(RE::TESWeather::ColorTime::kDay);
		traits->tinted = classify::Tinted(a_weather->colorData[RE::TESWeather::kSkyUpper][day], a_weather->colorData[RE::TESWeather::kFogNear][day]);
		traits->inference = Infer(ReadRecord(*a_weather), InferenceReference(*catalog));
		traits->resolved = catalog->Resolve(traits->key, traits->flags, traits->inference.templateName);
		traits->generation = catalog->Generation();
		const std::scoped_lock lock(state.mutex);
		// A reload in between replaced the catalog: these traits are stale, so they are returned but not kept.
		if (state.catalog == catalog)
			state.traits.insert_or_assign(a_weather->GetFormID(), traits);
		return traits;
	}

	void LoadPacks()
	{
		std::vector<PackSource> packs;
		std::error_code error;
		for (const auto& entry : std::filesystem::directory_iterator(kPackDirectory, error)) {
			if (!entry.is_regular_file() || entry.path().extension() != ".toml")
				continue;
			std::ifstream file(entry.path(), std::ios::binary);
			std::stringstream text;
			text << file.rdbuf();
			packs.push_back({ entry.path().filename().string(), text.str() });
		}
		if (error)
			Logger()->warn("Weather: cannot read {}: {}", kPackDirectory, error.message());
		Catalog::SortPacks(packs);
		// Loaded into a copy of the current catalog so the generation goes on: blocks then drop the pack values they
		// cached from the old one.
		auto catalog = std::make_shared<Catalog>(*GetCatalog());
		// The load order for the packs that name plugins ([pack] requires): full plugins by their compile index, light ones
		// after all of them (their place among the full ones is not kept).
		PluginLookup place;
		if (auto* handler = RE::TESDataHandler::GetSingleton()) {
			place = [handler](std::string_view a_plugin) -> std::optional<std::uint32_t> {
				if (const auto* file = handler->LookupLoadedModByName(a_plugin))
					return file->GetCompileIndex();
				if (const auto* file = handler->LookupLoadedLightModByName(a_plugin))
					return 0x100u + file->GetSmallFileCompileIndex();
				return std::nullopt;
			};
		}
		catalog->Load(packs, place);
		// Ensure the weather core's own description block is attached before validating pack blocks.
		static_cast<void>(GetDescriptionBlock());
		std::vector<PackValidator> validators;
		{
			const std::scoped_lock lock(GetState().mutex);
			validators = GetState().validators;
		}
		std::vector<std::string> allWarnings(catalog->Warnings().begin(), catalog->Warnings().end());
		if (!validators.empty()) {
			std::vector<std::string_view> knownBlocks;
			knownBlocks.reserve(validators.size());
			for (const auto& entry : validators)
				knownBlocks.push_back(entry.name);
			auto blockNameWarnings = catalog->ValidateBlockNames(knownBlocks);
			allWarnings.insert(allWarnings.end(), std::make_move_iterator(blockNameWarnings.begin()), std::make_move_iterator(blockNameWarnings.end()));
			for (const auto& entry : validators) {
				auto blockWarnings = entry.validate(*catalog);
				allWarnings.insert(allWarnings.end(), std::make_move_iterator(blockWarnings.begin()), std::make_move_iterator(blockWarnings.end()));
			}
		}
		for (const auto& warning : allWarnings)
			Logger()->warn("Weather pack {}", warning);
		for (const auto& skipped : catalog->Skipped())
			Logger()->info("Weather: pack {} not used, {} not loaded", skipped.name, skipped.missing);
		std::string names;
		for (const auto& name : catalog->Packs())
			names += (names.empty() ? "" : ", ") + name;
		Logger()->info("Weather: {} pack(s) ({}), {} template(s), {} weather(s)", catalog->Packs().size(), names, catalog->TemplateNames().size(), catalog->Weathers().size());
		auto& state = GetState();
		const std::scoped_lock lock(state.mutex);
		state.catalog = std::move(catalog);
		state.packWarnings = std::move(allWarnings);
		state.traits.clear();
	}

	std::shared_ptr<const Catalog> GetCatalog()
	{
		auto& state = GetState();
		const std::scoped_lock lock(state.mutex);
		return state.catalog;
	}

	std::vector<std::string> PackWarnings()
	{
		auto& state = GetState();
		const std::scoped_lock lock(state.mutex);
		return state.packWarnings;
	}

	void RegisterPackValidator(std::string_view a_blockName, std::function<std::vector<std::string>(const Catalog&)> a_validator)
	{
		if (a_blockName.empty() || !a_validator)
			return;
		auto& state = GetState();
		const std::scoped_lock lock(state.mutex);
		for (auto& existing : state.validators) {
			if (existing.name == a_blockName) {
				existing.validate = std::move(a_validator);
				return;
			}
		}
		state.validators.push_back({ std::string(a_blockName), std::move(a_validator) });
	}

	std::optional<std::pair<Resolved, std::size_t>> ResolveIdentity(std::string_view a_identity)
	{
		const auto catalog = GetCatalog();
		if (a_identity.starts_with('@'))
			return std::pair{ catalog->ResolveTemplate(a_identity.substr(1)), catalog->Generation() };
		// "0x<id>~<plugin>": the record's flags pick the template when no pack lists it.
		const auto traits = TraitsOf(FindWeather(a_identity));
		if (!traits)
			return std::nullopt;
		return std::pair{ traits->resolved, traits->generation };
	}

	void InstallSkyColorCapture()
	{
		// A second detour would chain the thunk to itself.
		static bool attempted = false;
		if (std::exchange(attempted, true))
			return;
		stl::detour_thunk<Sky_SetColor>(RE::ID::Sky::SetColor);
		if (Sky_SetColor::func.address() == 0) {
			Logger()->warn("Weather: Sky::SetColor detour failed; the daylight reading stays empty");
			return;
		}
		g_colorCapture.store(true, std::memory_order_release);
	}

	std::optional<ColorBlendCall> LastColorBlend(std::size_t a_type)
	{
		auto& capture = GetColorCapture();
		const std::scoped_lock lock(capture.mutex);
		if (a_type >= kColorTypes || capture.frames[a_type] == 0)
			return std::nullopt;
		return capture.calls[a_type];
	}

	Record ReadRecord(const RE::TESWeather& a_weather)
	{
		constexpr auto day = static_cast<std::size_t>(RE::TESWeather::ColorTime::kDay);
		Record record;
		record.flags = Flags(a_weather);
		record.precipitation = a_weather.precipitationData != nullptr;
		// FNAM: day near, day far, night near, night far, day power.
		record.fogNear = a_weather.fogData[0];
		record.fogFar = a_weather.fogData[1];
		record.fogPower = a_weather.fogData[4];
		record.skyUpper = a_weather.colorData[RE::TESWeather::kSkyUpper][day];
		record.skyLower = a_weather.colorData[RE::TESWeather::kSkyLower][day];
		record.horizon = a_weather.colorData[RE::TESWeather::kHorizon][day];
		record.fogNearColor = a_weather.colorData[RE::TESWeather::kFogNear][day];
		record.sunlight = a_weather.colorData[RE::TESWeather::kSunlight][day];
		for (std::size_t layer = 0; layer < std::size(a_weather.cloudTexture); ++layer) {
			if (a_weather.cloudTexture[layer].textureName.empty() || (a_weather.cloudLayerDisabledBits & (1u << layer)))
				continue;
			record.cloudAlpha += a_weather.cloudAlpha[layer][day];
		}
		return record;
	}

	float DaySunlight(const RE::TESWeather& a_weather)
	{
		const auto packed = a_weather.colorData[RE::TESWeather::kSunlight][static_cast<std::size_t>(RE::TESWeather::ColorTime::kDay)];
		const RE::NiColor color{ static_cast<float>(packed & 0xFF) / 255.0f, static_cast<float>((packed >> 8) & 0xFF) / 255.0f, static_cast<float>((packed >> 16) & 0xFF) / 255.0f };
		return Luminance(color);
	}

	const RE::TESWeather* ClearReference(const RE::TESClimate* a_climate, bool* a_fromPacks)
	{
		return PickClearReference(*GetCatalog(), a_climate, a_fromPacks);
	}

	ClearAir ClearAirOf(const RE::TESClimate* a_climate)
	{
		const auto* reference = PickClearReference(*GetCatalog(), a_climate, nullptr);
		if (!reference)
			return {};
		const Air air = ReadAir(*reference);
		return { air.extinctionDay, air.extinctionNight };
	}

	void ShowForReview(RE::TESWeather* a_weather, float a_hour)
	{
		if (a_weather) {
			engine::ApplyWeather(a_weather, true);
			engine::LockWeather(a_weather);
		}
		if (!engine::IsGameTimePaused())
			engine::PauseGameTime();
		engine::SetGameHour(a_hour);
	}

	RE::TESWeather* FindWeather(std::string_view a_key)
	{
		const auto key = Catalog::NormalizeWeatherKey(a_key);
		const auto separator = key.find('~');
		auto* handler = RE::TESDataHandler::GetSingleton();
		if (key.empty() || !handler)
			return nullptr;
		std::uint32_t local = 0;
		const auto id = std::string_view(key).substr(2, separator - 2);
		if (std::from_chars(id.data(), id.data() + id.size(), local, 16).ec != std::errc{})
			return nullptr;
		return handler->LookupForm<RE::TESWeather>(local, std::string_view(key).substr(separator + 1));
	}
}
