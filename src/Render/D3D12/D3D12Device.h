#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <winrt/base.h>

#include "Render/D3D12/AgilityBootstrap.h"
#include "Render/D3D12/D3D12Capabilities.h"

namespace cs::render::d3d12
{
	// Optional external runtime hook (e.g. Streamline) plugged into D3D12Device.
	// Keeps src/Render/D3D12 strictly decoupled from features/Upscaling.
	class ID3D12RuntimeHook
	{
	public:
		virtual ~ID3D12RuntimeHook() = default;

		[[nodiscard]] virtual std::filesystem::path D3D12SdkDirectory() const = 0;
		virtual void UpgradeDevice(winrt::com_ptr<ID3D12Device>& a_device, IDXGIAdapter& a_adapter) = 0;
		[[nodiscard]] virtual bool NativeDevice(ID3D12Device* a_device, ID3D12Device** a_native) const = 0;
		[[nodiscard]] virtual HRESULT OnDeviceInitialized(std::string& a_errorOut) = 0;
		[[nodiscard]] virtual bool SharpensSuperResolution() const noexcept = 0;
		virtual void OnHostFramePresented(std::uint32_t a_presentFlags) noexcept = 0;
		virtual void OnHostResize() noexcept = 0;
	};

	struct D3D12DeviceCreateParams
	{
		IDXGIAdapter* adapter = nullptr;
		std::filesystem::path sdkDirectory;
		ID3D12RuntimeHook* runtimeHook = nullptr;
		AgilityBootstrapOptions bootstrapOptions{};
		LogSink log = nullptr;
	};

	// Owns the single process-wide ID3D12Device / ID3D12Device5, capability matrix,
	// optional Streamline proxy unwrap, and DRED fault diagnostics.
	class D3D12Device
	{
	public:
		D3D12Device() = default;
		~D3D12Device();

		D3D12Device(const D3D12Device&) = delete;
		D3D12Device& operator=(const D3D12Device&) = delete;

		[[nodiscard]] HRESULT Initialize(const D3D12DeviceCreateParams& a_params) noexcept;
		void Shutdown(bool a_abandonOnFault = false) noexcept;

		[[nodiscard]] bool IsReady() const noexcept { return _device != nullptr; }
		[[nodiscard]] ID3D12Device* Get() const noexcept { return _device.get(); }
		[[nodiscard]] ID3D12Device5* Get5() const noexcept { return _device5.get(); }
		// Unwrapped native device (equals Get() when no vendor proxy is active).
		[[nodiscard]] ID3D12Device* Native() const noexcept { return _nativeDevice ? _nativeDevice.get() : _device.get(); }
		[[nodiscard]] ID3D12Device5* Native5() const noexcept { return _nativeDevice5 ? _nativeDevice5.get() : _device5.get(); }
		[[nodiscard]] ID3D12Device* ExplicitUnwrappedNative() const noexcept { return _nativeDevice.get(); }
		[[nodiscard]] IDXGIAdapter* Adapter() const noexcept { return _adapter.get(); }
		[[nodiscard]] const D3D12Capabilities& Capabilities() const noexcept { return _caps; }
		[[nodiscard]] const AgilityBootstrapDiagnostics& BootstrapDiagnostics() const noexcept { return _bootstrap; }
		[[nodiscard]] ID3D12RuntimeHook* RuntimeHook() const noexcept { return _runtimeHook; }

		[[nodiscard]] HRESULT CheckDeviceRemovedReason() const noexcept;
		void LogDeviceRemovedDiagnostics(std::string_view a_context) const noexcept;
		[[nodiscard]] std::string FormatCapabilitiesSummary() const;

	private:
		void ProbeCapabilities() noexcept;
		void EmitLog(LogLevel a_level, std::string_view a_message) const noexcept;

		winrt::com_ptr<IDXGIAdapter> _adapter;
		winrt::com_ptr<ID3D12DeviceFactory> _factory;
		winrt::com_ptr<ID3D12Device> _device;
		winrt::com_ptr<ID3D12Device5> _device5;
		winrt::com_ptr<ID3D12Device> _nativeDevice;
		winrt::com_ptr<ID3D12Device5> _nativeDevice5;
		ID3D12RuntimeHook* _runtimeHook = nullptr;
		AgilityBootstrapDiagnostics _bootstrap{};
		D3D12Capabilities _caps{};
		LogSink _log = nullptr;
	};
}  // namespace cs::render::d3d12
