#include "Check.h"
#include "Render/D3D12/AgilityBootstrap.h"

#include <cstring>
#include <filesystem>
#include <iostream>

#include <dxgi1_6.h>
#include <winrt/base.h>

// Verifies BOTH packaged Agility SDK activation AND pure OS system d3d12.dll fallback
// (required for the standalone GPL-3.0 main release package without UpscalingRuntimes).
int main(int a_argc, char** a_argv)
{
	if (a_argc != 3 || std::strcmp(a_argv[1], "--agility") != 0) {
		std::cerr << "usage: AgilityBootstrapTests --agility <sdk-directory>\n";
		return 2;
	}

	winrt::com_ptr<IDXGIFactory4> dxgi;
	CHECK_HR(CreateDXGIFactory2(0, IID_PPV_ARGS(dxgi.put())));
	winrt::com_ptr<IDXGIAdapter1> warp;
	if (dxgi)
		CHECK_HR(dxgi->EnumWarpAdapter(IID_PPV_ARGS(warp.put())));

	if (warp) {
		// 1. Packaged Agility SDK path
		{
			winrt::com_ptr<ID3D12DeviceFactory> factory;
			winrt::com_ptr<ID3D12Device> device;
			cs::render::d3d12::AgilityBootstrapDiagnostics agility;
			CHECK_HR(cs::render::d3d12::CreatePrivateD3D12Device(
				warp.get(), std::filesystem::path(a_argv[2]), factory, device.put(), &agility));
			CHECK(agility.UsedSdkFactory());
			CHECK(factory && device);
			CHECK(agility.sdkDirectory.is_absolute());
			CHECK(!agility.loadedD3D12Core.empty());
			CHECK(agility.packagedVersion.major == 1);
			CHECK(agility.packagedVersion.minor == cs::render::d3d12::kPrivateD3D12SdkVersion);
			CHECK(agility.loadedVersion.major != 0);
		}

		// 2. Standalone OS system d3d12.dll fallback path (empty SDK dir -> pure GPL-3.0 main pack)
		{
			winrt::com_ptr<ID3D12DeviceFactory> factory;
			winrt::com_ptr<ID3D12Device> device;
			cs::render::d3d12::AgilityBootstrapDiagnostics agility;
			CHECK_HR(cs::render::d3d12::CreatePrivateD3D12Device(
				warp.get(), std::filesystem::path{}, factory, device.put(), &agility));
			CHECK(!agility.UsedSdkFactory());
			CHECK(agility.status == cs::render::d3d12::AgilityBootstrapStatus::kRuntimeMissing);
			CHECK(!factory && device);
		}
	}

	if (cs::tests::failures) {
		std::cerr << cs::tests::failures << " check(s) failed\n";
		return 1;
	}
	std::cout << "Agility bootstrap tests passed (packaged + system fallback)\n";
	return 0;
}
