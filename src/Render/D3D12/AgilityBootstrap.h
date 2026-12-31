#pragma once

#include <cstdint>
#include <filesystem>
#include <string_view>

#include <d3d12.h>
#include <dxgi.h>
#include <winrt/base.h>

#include "Render/D3D12/D3D12Capabilities.h"

namespace cs::render::d3d12
{
	inline constexpr UINT kPrivateD3D12SdkVersion = 620;

	enum class AgilityBootstrapStatus : std::uint8_t
	{
		kNotAttempted,
		kActivated,
		kSdkDirectoryInvalid,
		kRuntimeMissing,
		kD3D12LoaderUnavailable,
		kInterfaceUnavailable,
		kConfigurationUnavailable,
		kFactoryCreationFailed,
		kFactoryDeviceCreationFailed
	};

	struct AgilityBootstrapOptions
	{
		bool enableDebugLayer = false;
		bool enableGpuBasedValidation = false;
		bool enableDred = false;
	};

	struct AgilityBootstrapDiagnostics
	{
		AgilityBootstrapStatus status = AgilityBootstrapStatus::kNotAttempted;
		HRESULT activationResult = S_OK;
		HRESULT finalResult = E_FAIL;
		std::filesystem::path sdkDirectory;
		std::filesystem::path loadedD3D12Core;
		D3D12CoreVersion packagedVersion{};
		D3D12CoreVersion loadedVersion{};
		bool debugLayerEnabled = false;
		bool gpuBasedValidationEnabled = false;
		bool dredEnabled = false;

		[[nodiscard]] bool UsedSdkFactory() const noexcept
		{
			return status == AgilityBootstrapStatus::kActivated;
		}

		[[nodiscard]] bool LoadedPackagedCore() const noexcept;
	};

	[[nodiscard]] std::string_view AgilityBootstrapStatusName(AgilityBootstrapStatus a_status) noexcept;

	// Creates a private D3D12 device: activates packaged Agility SDK when present,
	// and transparently falls back to the OS system d3d12.dll when absent (pure GPL-3.0 main pack).
	[[nodiscard]] HRESULT CreatePrivateD3D12Device(
		IDXGIAdapter* a_adapter,
		const std::filesystem::path& a_sdkDirectory,
		winrt::com_ptr<ID3D12DeviceFactory>& a_factory,
		ID3D12Device** a_device,
		AgilityBootstrapDiagnostics* a_diagnostics = nullptr,
		const AgilityBootstrapOptions& a_options = {}) noexcept;
}  // namespace cs::render::d3d12
