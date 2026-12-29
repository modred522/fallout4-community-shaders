#include "RemoteControl.h"

#include "RemoteControlTools.h"

#include "Log.h"
#include "Menu/I18n.h"
#include "Render/Annotation.h"
#include "Render/FrameBoundary.h"
#include "UI/NativeWidgetsBridge.h"

#include <DevBenchAPI.h>

#ifdef NVPERF_ENABLED
#	include "Features/RemoteControl/NvPerf.h"
#endif

#include <filesystem>
#include <format>
#include <fstream>

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.remotecontrol");

		std::filesystem::path RuntimeJsonPath()
		{
			wchar_t base[MAX_PATH];
			const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
			if (length == 0 || length >= MAX_PATH)
				return {};
			return std::filesystem::path(base) / L"devbench" / L"fo4" / L"runtime.json";
		}
	}

	RemoteControl* RemoteControl::GetSingleton()
	{
		static RemoteControl singleton;
		return &singleton;
	}

	void RemoteControl::Load()
	{
		remote_control::InstallTestIsolation();
		if (!render::RegisterPostSwap(*this, [] { remote_control::EnforceInputIsolation(); }))
			L->warn("Input isolation frame callback was not registered");
#ifdef NVPERF_ENABLED
		// Main::Swap renders and presents, so both Present edges sit after it.
		if (!render::RegisterPostSwap(*this, [] {
				NvPerf::OnPresentBegin();
				NvPerf::OnPresentEnd();
			}))
			L->warn("Nsight Perf frame boundary callback was not registered");
		render::annotation::SetRangeSink({ &NvPerf::RangesActive, &NvPerf::PushRange, &NvPerf::PopRange });
#endif
	}

	void RemoteControl::OnPostPostLoad()
	{
		auto* host = DevBenchAPI::GetDevBenchInterface001();
		if (!host) {
			L->info("DevBench host not present; Remote Control tools are not registered");
			return;
		}
		_hostBuild = host->GetBuildNumber();
		_registeredTools = remote_control::RegisterTools(*host);
		SubscribeToEvents();
		_host.store(host, std::memory_order_release);
		L->info("DevBench build {} present; registered {} tools", _hostBuild, _registeredTools.size());
	}

	void RemoteControl::SubscribeToEvents()
	{
		remote_control::SubscribeShaderCacheEvents();
		remote_control::SubscribeCaptureEvents();
		remote_control::SubscribeNvPerfEvents();
	}

	void RemoteControl::EmitEvent(const char* a_topic, const nlohmann::json& a_payload, bool a_bypassMute) const
	{
		auto* host = _host.load(std::memory_order_acquire);
		if (!host || (!a_bypassMute && !IsEnabled()))
			return;
		const auto text = a_payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
		host->EmitEvent(a_topic, text.c_str());
	}

	int RemoteControl::ReadHostPort()
	{
		const auto now = std::chrono::steady_clock::now();
		// DevBench may bind after the page first opens.
		if (_cachedPort >= 0 && now - _portReadAt < std::chrono::seconds(2))
			return _cachedPort;
		_portReadAt = now;
		_cachedPort = 0;
		if (const auto path = RuntimeJsonPath(); !path.empty()) {
			std::ifstream input(path);
			const auto runtime = nlohmann::json::parse(input, nullptr, false);
			if (runtime.is_object())
				_cachedPort = runtime.value("port", 0);
		}
		return _cachedPort;
	}

	void RemoteControl::DrawSettings()
	{
		DrawHostStatus();
	}

	void RemoteControl::DrawHostStatus()
	{
		if (!IsEnabled())
			ui::native::DrawNote("Remote Control is disabled; every tool answers with an error.");
		if (!_host.load(std::memory_order_acquire)) {
			ui::native::DrawNote("DevBench host not detected. Install the DevBench plugin and restart; the tools register automatically.");
			return;
		}
		ui::native::DrawNote(std::vformat(i18n::Tr("DevBench is running (build {}).", "已连接 DevBench（版本 {}）。"), std::make_format_args(_hostBuild)));
		if (const auto port = ReadHostPort(); port > 0)
			ui::native::DrawNote(std::vformat(i18n::Tr("It listens on port {}.", "监听端口 {}。"), std::make_format_args(port)));
		else
			ui::native::DrawNote("Port unknown; DevBench writes it to %LOCALAPPDATA%\\devbench\\fo4\\runtime.json once it binds.");
	}

	namespace
	{
		struct AutoRegister
		{
			AutoRegister()
			{
				cs::FeatureManager::Get().Register(RemoteControl::GetSingleton());
			}
		};
		static AutoRegister autoRegister;
	}
}
