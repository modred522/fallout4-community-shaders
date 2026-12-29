#include "Render/EffectRenderPasses.h"

#include "Log.h"
#include "Render/HookRegistry.h"
#include "Render/RuntimeCallback.h"

#include "RE/B/BSEffectShaderProperty.h"

#include <vector>

namespace
{
	auto* L = cs::log::Get("cs.hooks");
}

namespace cs::engine
{
	namespace
	{
		struct FilterEntry
		{
			HookPriority priority;
			EffectRenderPassFilterCallback callback;
			Feature* owner;
		};

		std::vector<FilterEntry> g_filters;
		bool g_installed = false;
		// Empty non-null RenderPassArray returned when a filter suppresses an effect pass:
		// avoids mutating or leaking the property's cached renderPassList so toggling the
		// feature off immediately restores stock rendering on the next frame.
		RE::BSShaderProperty::RenderPassArray g_emptyPassArray{};

		struct BSEffectShaderProperty_GetRenderPasses
		{
			static RE::BSShaderProperty::RenderPassArray* thunk(
				RE::BSEffectShaderProperty* a_property,
				RE::BSGeometry* a_geometry,
				std::uint32_t a_renderMode,
				RE::BSShaderAccumulator* a_accumulator)
			{
				if (!g_filters.empty()) {
					const EffectRenderPassesCall call{ a_property, a_geometry, a_renderMode, a_accumulator };
					bool suppress = false;
					for (const auto& entry : g_filters) {
						render::RunRenderCallback(entry.owner, "EffectRenderPassFilter", [&] {
							if (entry.callback(call))
								suppress = true;
						});
						if (suppress)
							return &g_emptyPassArray;
					}
				}
				return func(a_property, a_geometry, a_renderMode, a_accumulator);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		bool EnsureInstalled()
		{
			if (g_installed)
				return true;
			constexpr std::size_t kGetRenderPassesVtableSlot = 43;
			stl::write_vfunc<kGetRenderPassesVtableSlot, BSEffectShaderProperty_GetRenderPasses>(
				RE::VTABLE::BSEffectShaderProperty[0]);
			if (BSEffectShaderProperty_GetRenderPasses::func.address() == 0) {
				L->error("Hook failed on BSEffectShaderProperty::GetRenderPasses");
				return false;
			}
			g_installed = true;
			L->info("Hook installed on BSEffectShaderProperty::GetRenderPasses (vtable slot {})", kGetRenderPassesVtableSlot);
			return true;
		}
	}

	bool RegisterEffectRenderPassFilter(
		Feature& a_owner,
		EffectRenderPassFilterCallback a_callback,
		HookPriority a_priority)
	{
		if (!RenderHookRegistrationAllowed("EffectRenderPassFilter") || !EnsureInstalled())
			return false;
		InsertByPriority(g_filters, FilterEntry{ a_priority, a_callback, &a_owner });
		return true;
	}
}
