#include "BuildIdentity.h"
#include "Compat/Compat.h"
#include "Feature.h"
#include "Log.h"
#include "Menu/Menu.h"
#include "Render/CameraCutWatch.h"
#include "Render/D3D12/D3D12Backend.h"
#include "Render/ForwardDraw.h"
#include "Render/FrameAnnotations.h"
#include "Render/FrameBoundary.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameProfiler.h"
#include "Render/RenderTargetFormats.h"
#include "Render/ShaderCompileGate.h"
#include "Render/ShaderInjection.h"
#include "Render/ShaderSubclassHooks.h"
#include "Render/SwapChainHook.h"
#include "Render/TemporalPipeline.h"
#include "Settings/FeatureConfig.h"
#include "Settings/SettingsRegistry.h"
#include "Telemetry/Telemetry.h"
#include "World/EditorIDs.h"
#include "World/GameTime.h"
#include "World/Weather/Core.h"
#include "World/WeatherControl.h"
#include "World/WeatherProfiles.h"

namespace
{
	auto* L = cs::log::Get("cs");
}

extern "C" DLLEXPORT bool F4SEAPI F4SEPlugin_Query(const F4SE::QueryInterface* a_f4se, F4SE::PluginInfo* a_info)
{
	if (!a_info)
		return false;
	a_info->infoVersion = F4SE::PluginInfo::kVersion;
	a_info->name = Plugin::NAME.data();
	a_info->version = Plugin::VERSION.pack();
	if (a_f4se && (a_f4se->IsEditor() || a_f4se->RuntimeVersion() != F4SE::RUNTIME_1_10_163))
		return false;
	return true;
}

extern "C" DLLEXPORT constinit auto F4SEPlugin_Version = []() noexcept {
	F4SE::PluginVersionData data{};

	data.PluginVersion(Plugin::VERSION);
	data.PluginName(Plugin::NAME.data());
	data.AuthorName("Commonwealth Shaders");
	data.UsesAddressLibrary(true);
	// NG F4SE checks the 1.10.980 bits; AE F4SE checks 1.11.137.
	data.UsesAddressLibraryNG(true);
	data.UsesSigScanning(false);
	data.IsLayoutDependent(true);
	data.IsLayoutDependentNG(true);
	data.HasNoStructUse(false);
	data.CompatibleVersions({ F4SE::RUNTIME_LATEST });

	return data;
}();

static void OnMessage(F4SE::MessagingInterface::Message* a_msg)
{
	switch (a_msg->type) {
	case F4SE::MessagingInterface::kPostPostLoad:
		cs::FeatureManager::Get().OnPostPostLoadAll();
		cs::render::TemporalPipeline::Get().FreezeRequest();
		break;
	case F4SE::MessagingInterface::kGameDataReady:
		cs::engine::LogWeatherEditorIDs();
		// The weather packs before the features, whose data-loaded work may read a weather's template.
		cs::weather::LoadPacks();
		cs::FeatureManager::Get().OnDataLoadedAll();
		cs::render::frame_annotations::OnDataLoaded();
		cs::render::TemporalPipeline::Get().OnDataLoaded();
		break;
	default:
		break;
	}
}

extern "C" DLLEXPORT bool F4SEAPI F4SEPlugin_Load(const F4SE::LoadInterface* a_f4se)
{
	F4SE::InitInfo initInfo{};
	initInfo.trampoline = true;
	initInfo.trampolineSize = 1 << 10;
	F4SE::Init(a_f4se, initInfo);

	cs::log::AttachToDefaultLogger();
	auto registry = cs::settings::BuildCoreRegistry();
	for (auto* feature : cs::FeatureManager::Get().GetRegisteredFeatures()) {
		const auto* weather = feature->GetWeatherProfiles();
		cs::settings::AddFeatureSections(
			registry, feature->GetConfigKey(), feature->GetSettingsSchema(),
			weather ? weather->Entry() : cs::settings::SchemaView{},
			feature->SupportsEnableToggle() ? std::optional{ feature->DefaultEnabled() } : std::nullopt,
			feature->DefaultLoad());
	}
	const auto config = cs::feature_config::Initialize(std::move(registry));
	if (!config.error.empty())
		L->error("Settings initialization: {}", config.error);
	for (const auto& warning : config.warnings)
		L->warn("{}", warning);
	cs::log::ApplyConfigFromToml(config.root);
	cs::FeatureManager::Get().ApplyShaderOwnership(cs::feature_config::ParseShaderOwnership(config.root).config);
	cs::engine::SetShaderInjectionRuntime(
		REX::FModule::IsRuntimeOG() ? cs::engine::GameRuntime::kOG :
		REX::FModule::IsRuntimeNG() ? cs::engine::GameRuntime::kNG :
									  cs::engine::GameRuntime::kAE);
	cs::compat::Detect();
	if (cs::compat::AllFeaturesDisabled()) {
		L->warn("CommonwealthShaders v{}.{}.{} disabled by an incompatible plugin/overlay (see warnings above); skipping render, shader, swap-chain, and D3D12 hooks.",
			Plugin::VERSION[0], Plugin::VERSION[1], Plugin::VERSION[2]);
		return true;
	}
	cs::compat::LoadLegacyModuleMarker();

	L->info("CommonwealthShaders v{}.{}.{} loaded (build {}, commit {})",
		Plugin::VERSION[0], Plugin::VERSION[1], Plugin::VERSION[2],
		CS_BUILD_DESCRIBE, CS_BUILD_GIT_SHA);
	const char* const runtimeTag =
		REX::FModule::IsRuntimeOG() ? "OG" :
		REX::FModule::IsRuntimeNG() ? "NG" :
									  "AE";
	L->info("Runtime: Fallout 4 {} v{} (F4SE v{}), shader runtime={}, log level={}, telemetry={} ({}s)",
		runtimeTag,
		F4SE::GetRuntimeVersion().string("."),
		F4SE::GetF4SEVersion().string("."),
		runtimeTag,
		cs::log::LevelToString(cs::log::GlobalLevel()),
		cs::telemetry::pump::Enabled() ? "on" : "off",
		cs::telemetry::pump::IntervalSeconds());

	cs::engine::InstallShaderSubclassHooks();
	cs::engine::InstallShaderCompileLoadGate();
	cs::render::TemporalPipeline::Get().RegisterCreationRouter();

	// The weather tools (the Weather page, the remote tool) are always there, so their engine hooks install here. Editor
	// IDs are recorded as forms load, so that cache precedes game data. With nothing locked or paused the lock detours
	// forward, the upkeep returns at once and the menu guard does nothing.
	cs::engine::InstallEditorIDCache();
	cs::engine::InstallWeatherLockHooks();
	cs::engine::InstallGameTimeMenuGuard();
	cs::weather::InstallSkyColorCapture();
	// Your edits of the weather description; the data packs load with the game data.
	cs::weather::ConfigureDescription(config.root);

	auto& featureManager = cs::FeatureManager::Get();
	featureManager.PrepareAll();
	featureManager.ActivateAll();
	cs::Menu::Get().Load();
	cs::engine::InstallFrameBuffer();
	if (!cs::render::RegisterCameraCutWatch())
		L->error("Camera cut watch registration failed");
	cs::telemetry::Install();
	if (!cs::render::profiling::InstallDeferredCompositePass())
		L->error("DeferredComposite profiler pass registration failed");
	cs::render::forward_draw::Install();
	cs::render::frame_annotations::Install();
	// Arm selective SHARED_NTHANDLE zero-copy probe on FO4's 4 color G-Buffer MRTs before renderer creation.
	cs::engine::RequestSharedGBufferColorTargets();

	// Registration closes once the boundary installs.
	cs::render::RegisterPostSwap(&cs::engine::StopShaderCompileOnQuit);
	if (!cs::render::RegisterPostSwap(&cs::engine::MaintainWeatherLock))
		L->error("Weather lock upkeep registration failed; a lock is not re-applied each frame");
	if (!cs::render::RegisterPostSwap([] { cs::render::D3D12Backend::Get().OnFrameEnd(); }))
		L->error("D3D12Backend deferred-release pump registration failed");
	cs::render::InstallFrameBoundary();
	if (!cs::render::InstallSwapChainHook()) {
		L->error("D3D11 swap-chain hook installation failed");
	}

	const auto messaging = F4SE::GetMessagingInterface();
	messaging->RegisterListener(OnMessage);

	return true;
}
