#include "Compat/Rules.h"

#include "DynamicCubemaps.h"
#include "Feature.h"
#include "FrameGeneration.h"
#include "HDRDisplay.h"
#include "HighFpsPhysicsFix.h"
#include "ImageBasedLighting.h"
#include "MotionVectorFixes.h"
#include "RenderDoc.h"
#include "SceneEngine.h"
#include "Upscaling.h"

#include <algorithm>
#include <array>
#include <string>

namespace cs::compat
{
	namespace
	{
		using namespace cs::features;

		// Isotope 1.4.0+ hosted mode leaves device creation and present to CS.
		bool IsotopeHostedPresentation(const ScannedPlugin& a_plugin)
		{
			if (a_plugin.version < REL::Version{ 1, 4, 0 })
				return false;
			std::error_code ec;
			const auto ini = std::filesystem::absolute(a_plugin.file.parent_path() / "FO4Isotope.ini", ec);
			if (ec)
				return false;
			wchar_t value[16]{};
			::GetPrivateProfileStringW(L"General", L"HostedPresentation", L"", value, static_cast<DWORD>(std::size(value)), ini.c_str());
			std::wstring token{ value };
			token.erase(0, token.find_first_not_of(L" \t"));
			token.erase(token.find_last_not_of(L" \t") + 1);
			constexpr std::array kTrue{ L"1", L"true", L"yes", L"on" };
			return std::ranges::any_of(kTrue, [&](const wchar_t* a_true) {
				return ::_wcsicmp(token.c_str(), a_true) == 0;
			});
		}

		template <class T>
		Feature* Ref() noexcept
		{
			return T::GetSingleton();
		}

		constexpr std::array<FeatureRef, 1> kMotionVectorFixes{ Ref<MotionVectorFixes> };
		// Image Based Lighting needs Dynamic Cubemaps.
		constexpr std::array<FeatureRef, 2> kDynamicCubemaps{ Ref<DynamicCubemaps>, Ref<ImageBasedLighting> };
		constexpr std::array<FeatureRef, 1> kHdrDisplay{ Ref<HDRDisplay> };
		constexpr std::array<FeatureRef, 1> kHighFpsPhysicsFix{ Ref<HighFpsPhysicsFix> };
		constexpr std::array<FeatureRef, 1> kSceneEngine{ Ref<SceneEngine> };
		// These replace the game's device creation.
		constexpr std::array<FeatureRef, 4> kDeviceCreation{ Ref<HDRDisplay>, Ref<Upscaling>, Ref<FrameGeneration>, Ref<RenderDoc> };

		constexpr std::array kRules{
			Rule{ "Motion Vector Fixes", { Source::kF4SEPlugin, "MotionVectorFixes" }, kMotionVectorFixes,
				"Turned off Motion Vector Fixes to avoid conflicting with the standalone Motion Vector Fixes mod. Remove that mod to use it." },
			Rule{ "Dynamic Cubemaps F4", { Source::kF4SEPlugin, "DynamicCubemapF4" }, kDynamicCubemaps,
				"Turned off Dynamic Cubemaps and Image Based Lighting to avoid conflicting with the standalone Dynamic Cubemaps mod. Remove that mod to use them." },
			// doodlum's Upscaling and jarari's Upscaling Custom share this plugin name.
			Rule{ "Upscaling", { Source::kF4SEPlugin, "Upscaling" }, kDeviceCreation,
				"Turned off HDR Display, Upscaling, Frame Generation and RenderDoc to avoid conflicting with the standalone Upscaling mod. Remove that mod to use them." },
			// Standalone OG 1.10.163 Fallout4Upscaler (PureDark / doodlum) uses this plugin name and DLL stem.
			Rule{ "Fallout 4 Upscaler (OG)", { Source::kF4SEPlugin, "Fallout4Upscaler" }, kDeviceCreation,
				"Turned off HDR Display, Upscaling, Frame Generation and RenderDoc to avoid conflicting with the standalone Fallout4Upscaler mod. Remove that mod to use them." },
			Rule{ "Frame Generation", { Source::kF4SEPlugin, "AAAFrameGeneration" }, kDeviceCreation,
				"Turned off HDR Display, Upscaling, Frame Generation and RenderDoc to avoid conflicting with the standalone Frame Generation mod. Remove that mod to use them." },
			// It patches stock shader bytecode, so no CS shader replacement can coexist.
			Rule{ "Cloud Shadows (Asciim0v)", { Source::kF4SEPlugin, "FO4CloudShadows" }, {},
				"Turned off all features because the standalone Cloud Shadows mod is not supported. Remove it to use them." },
			Rule{ "Isotope", { Source::kF4SEPlugin, "FO4Isotope" }, kDeviceCreation,
				"Turned off HDR Display, Upscaling, Frame Generation and RenderDoc to avoid conflicting with Isotope. Remove Isotope, or turn on Hosted Presentation in Isotope 1.4.0 or later, to use them.",
				&IsotopeHostedPresentation },
			Rule{ "RenoDX", { Source::kGameFile, "renodx-fallout4.addon64" }, kHdrDisplay,
				"Turned off HDR Display to avoid conflicting with RenoDX's HDR. Remove RenoDX to use it." },
			Rule{ "Draw Calls Reducer", { Source::kF4SEPlugin, "DrawCallsReducer" }, kSceneEngine,
				"Turned off Scene Engine to avoid conflicting with Draw Calls Reducer's native draw-call hooks. Remove Draw Calls Reducer to use CS Scene Engine." },
			Rule{ "CBRO (Confidence-Based Runtime Occlusion)", { Source::kF4SEPlugin, "CBRO" }, kSceneEngine,
				"Turned off Scene Engine to avoid conflicting with CBRO's real-time occlusion culling hooks (BSCullingGroup::Add). Remove CBRO to use CS Scene Engine." },
			Rule{ "High FPS Physics Fix", { Source::kF4SEPlugin, "HighFPSPhysicsFix" }, kHighFpsPhysicsFix,
				"Turned off built-in High FPS Physics Fix to avoid conflicting with the standalone High FPS Physics Fix plugin. Remove that mod to use CS's built-in version." },
			Rule{ "High FPS Physics Fix", { Source::kF4SEPlugin, "High FPS Physics Fix" }, kHighFpsPhysicsFix,
				"Turned off built-in High FPS Physics Fix to avoid conflicting with the standalone High FPS Physics Fix plugin. Remove that mod to use CS's built-in version." },
			// Official Fallout 4 Community Shaders hooks the same render/shader sites and cannot coexist.
			Rule{ "Fallout 4 Community Shaders", { Source::kF4SEPlugin, "FO4CommunityShaders" }, {},
				"Turned off all features because Fallout 4 Community Shaders (FO4CommunityShaders.dll) is also installed. Remove one of the two mods to avoid conflicts." },
			Rule{ "ENB", { Source::kENB }, {},
				"ENB detected. All features are off and your execution has been scheduled. Remove ENB to use them." },
		};
	}

	std::span<const Rule> Rules() noexcept
	{
		return kRules;
	}
}
