#include "World/EditorIDs.h"

#include "Log.h"

#include "RE/T/TESDataHandler.h"
#include "RE/T/TESWeather.h"

#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>

namespace cs::engine
{
	namespace
	{
		auto* L = log::Get("cs.weather");

		struct Cache
		{
			std::shared_mutex mutex;
			std::unordered_map<const RE::TESForm*, std::string> ids;
		};

		Cache& GetCache()
		{
			static Cache cache;
			return cache;
		}

		template <class Form>
		struct SetFormEditorID
		{
			static bool thunk(Form* a_this, const char* a_editorID)
			{
				if (a_editorID && *a_editorID) {
					auto& cache = GetCache();
					const std::unique_lock lock(cache.mutex);
					cache.ids.insert_or_assign(a_this, a_editorID);
				}
				return func(a_this, a_editorID);
			}
			static inline REL::Relocation<decltype(thunk)> func;
			static constexpr std::size_t size = 0x3B;
		};
	}

	void InstallEditorIDCache()
	{
		// A second write would chain the thunk to itself.
		static bool installed = false;
		if (std::exchange(installed, true))
			return;
		stl::write_vfunc<RE::TESWeather, SetFormEditorID<RE::TESWeather>>();
	}

	void LogWeatherEditorIDs()
	{
		auto* dataHandler = RE::TESDataHandler::GetSingleton();
		if (!dataHandler)
			return;
		std::size_t total = 0;
		std::size_t named = 0;
		for (const auto* weather : dataHandler->GetFormArray<RE::TESWeather>()) {
			if (!weather)
				continue;
			++total;
			if (!GetEditorID(weather).empty())
				++named;
		}
		if (total > 0 && named == 0)
			L->warn("No weather editor IDs were recorded; weathers show by their form keys");
		else
			L->info("Weather editor IDs: {} of {} weathers named", named, total);
	}

	std::string_view GetEditorID(const RE::TESForm* a_form) noexcept
	{
		if (!a_form)
			return {};
		auto& cache = GetCache();
		const std::shared_lock lock(cache.mutex);
		const auto found = cache.ids.find(a_form);
		// Entries are written only during data load, so the view outlives the lock.
		return found != cache.ids.end() ? std::string_view(found->second) : std::string_view{};
	}
}
