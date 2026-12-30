#include "Render/D3D12/D3D12Device.h"

#include <array>
#include <format>
#include <utility>

#include <windows.h>

namespace cs::render::d3d12
{
	namespace
	{
		std::string WideToUtf8(const wchar_t* a_wide)
		{
			if (!a_wide || !*a_wide) {
				return {};
			}
			const int size = WideCharToMultiByte(CP_UTF8, 0, a_wide, -1, nullptr, 0, nullptr, nullptr);
			if (size <= 1) {
				return {};
			}
			std::string out(static_cast<std::size_t>(size - 1), '\0');
			(void)WideCharToMultiByte(CP_UTF8, 0, a_wide, -1, out.data(), size, nullptr, nullptr);
			return out;
		}

		std::string_view ShaderModelName(D3D_SHADER_MODEL a_model) noexcept
		{
			switch (static_cast<std::uint32_t>(a_model)) {
			case 0x69:
				return "6.9";
			case 0x68:
				return "6.8";
			case D3D_SHADER_MODEL_6_7:
				return "6.7";
			case D3D_SHADER_MODEL_6_6:
				return "6.6";
			case D3D_SHADER_MODEL_6_5:
				return "6.5";
			case D3D_SHADER_MODEL_6_4:
				return "6.4";
			case D3D_SHADER_MODEL_6_3:
				return "6.3";
			case D3D_SHADER_MODEL_6_2:
				return "6.2";
			case D3D_SHADER_MODEL_6_1:
				return "6.1";
			case D3D_SHADER_MODEL_6_0:
				return "6.0";
			default:
				return "5.1";
			}
		}

		std::string_view RaytracingTierName(D3D12_RAYTRACING_TIER a_tier) noexcept
		{
			if (static_cast<std::uint32_t>(a_tier) >= 12u) {
				return "1.2";
			}
			switch (a_tier) {
			case D3D12_RAYTRACING_TIER_1_1:
				return "1.1";
			case D3D12_RAYTRACING_TIER_1_0:
				return "1.0";
			default:
				return "none";
			}
		}

		std::string_view MeshShaderTierName(D3D12_MESH_SHADER_TIER a_tier) noexcept
		{
			switch (a_tier) {
			case D3D12_MESH_SHADER_TIER_1:
				return "1.0";
			default:
				return "none";
			}
		}
	}  // namespace

	D3D12Device::~D3D12Device()
	{
		Shutdown(false);
	}

	void D3D12Device::EmitLog(LogLevel a_level, std::string_view a_message) const noexcept
	{
		if (_log) {
			_log(a_level, a_message);
		}
	}

	HRESULT D3D12Device::Initialize(const D3D12DeviceCreateParams& a_params) noexcept
	{
		Shutdown(false);
		if (!a_params.adapter) {
			return E_INVALIDARG;
		}
		_log = a_params.log;
		_runtimeHook = a_params.runtimeHook;
		_adapter.copy_from(a_params.adapter);

		const std::filesystem::path sdkDir =
			!a_params.sdkDirectory.empty() ? a_params.sdkDirectory :
											 (_runtimeHook ? _runtimeHook->D3D12SdkDirectory() : std::filesystem::path{});

		const HRESULT createResult = CreatePrivateD3D12Device(
			_adapter.get(),
			sdkDir,
			_factory,
			_device.put(),
			&_bootstrap,
			a_params.bootstrapOptions);

		if (FAILED(createResult) || !_device) {
			EmitLog(LogLevel::kError, std::format(
										  "D3D12 device creation failed (hr={:#010x}, agilityStatus={})",
										  static_cast<std::uint32_t>(createResult),
										  AgilityBootstrapStatusName(_bootstrap.status)));
			Shutdown(false);
			return FAILED(createResult) ? createResult : E_FAIL;
		}

		if (_bootstrap.UsedSdkFactory()) {
			const auto& v = _bootstrap.loadedVersion;
			EmitLog(LogLevel::kInfo, std::format(
										 "D3D12Device created via Agility SDK {} ({}, {} {}.{}.{}.{}, debug={}, dred={})",
										 kPrivateD3D12SdkVersion,
										 _bootstrap.LoadedPackagedCore() ? "packaged" : "system/other",
										 _bootstrap.loadedD3D12Core.filename().string(),
										 v.major, v.minor, v.patch, v.revision,
										 _bootstrap.debugLayerEnabled, _bootstrap.dredEnabled));
		} else {
			const auto level = _bootstrap.status == AgilityBootstrapStatus::kRuntimeMissing ?
			                       LogLevel::kInfo :
			                       LogLevel::kWarn;
			EmitLog(level, std::format(
							   "D3D12Device created via OS system d3d12.dll (agilityStatus={}, activation={:#010x}, debug={}, dred={})",
							   AgilityBootstrapStatusName(_bootstrap.status),
							   static_cast<std::uint32_t>(_bootstrap.activationResult),
							   _bootstrap.debugLayerEnabled, _bootstrap.dredEnabled));
		}

		ID3D12Device* rawBeforeUpgrade = _device.get();
		if (_runtimeHook) {
			try {
				_runtimeHook->UpgradeDevice(_device, *_adapter);
				(void)_runtimeHook->NativeDevice(_device.get(), _nativeDevice.put());
			} catch (const std::exception& e) {
				EmitLog(LogLevel::kError, std::format("D3D12 runtime hook UpgradeDevice threw: {}", e.what()));
			} catch (...) {
				EmitLog(LogLevel::kError, "D3D12 runtime hook UpgradeDevice threw unknown exception");
			}
		}

		_caps.streamlinedDevice = (_runtimeHook != nullptr) && (_device.get() != rawBeforeUpgrade);
		if (!_nativeDevice && !_caps.streamlinedDevice) {
			_nativeDevice.copy_from(_device.get());
		}
		_caps.nativeDeviceUnwrapped = (_nativeDevice != nullptr);

		(void)_device->QueryInterface(IID_PPV_ARGS(_device5.put()));
		if (_nativeDevice) {
			(void)_nativeDevice->QueryInterface(IID_PPV_ARGS(_nativeDevice5.put()));
		}

		SetD3D12ObjectName(_device.get(), "CommonwealthShaders/D3D12Device");
		ProbeCapabilities();

		if (_runtimeHook) {
			std::string hookError;
			const HRESULT hookHr = _runtimeHook->OnDeviceInitialized(hookError);
			if (FAILED(hookHr)) {
				EmitLog(LogLevel::kError, std::format(
											  "D3D12 runtime hook OnDeviceInitialized failed (hr={:#010x}): {}",
											  static_cast<std::uint32_t>(hookHr), hookError));
				Shutdown(false);
				return hookHr;
			}
		}

		EmitLog(LogLevel::kInfo, FormatCapabilitiesSummary());
		return S_OK;
	}

	void D3D12Device::Shutdown(bool a_abandonOnFault) noexcept
	{
		if (a_abandonOnFault) {
			(void)_nativeDevice5.detach();
			(void)_nativeDevice.detach();
			(void)_device5.detach();
			(void)_device.detach();
			(void)_factory.detach();
			(void)_adapter.detach();
		} else {
			_nativeDevice5 = nullptr;
			_nativeDevice = nullptr;
			_device5 = nullptr;
			_device = nullptr;
			_factory = nullptr;
			_adapter = nullptr;
		}
		_runtimeHook = nullptr;
		_bootstrap = {};
		_caps = {};
	}

	void D3D12Device::ProbeCapabilities() noexcept
	{
		_caps.d3d12Available = (_device != nullptr);
		_caps.device5Available = (_device5 != nullptr);
		_caps.nativeDevice5Available = (_nativeDevice5 != nullptr);
		_caps.usedAgilitySdk = _bootstrap.UsedSdkFactory();
		_caps.loadedPackagedAgilityCore = _bootstrap.LoadedPackagedCore();
		_caps.agilityVersion = _bootstrap.loadedVersion;
		_caps.debugLayerEnabled = _bootstrap.debugLayerEnabled;
		_caps.gpuBasedValidationEnabled = _bootstrap.gpuBasedValidationEnabled;
		_caps.dredEnabled = _bootstrap.dredEnabled;

		if (_adapter) {
			DXGI_ADAPTER_DESC desc{};
			if (SUCCEEDED(_adapter->GetDesc(&desc))) {
				_caps.adapterName = WideToUtf8(desc.Description);
				_caps.vendorId = desc.VendorId;
				_caps.deviceId = desc.DeviceId;
			}
		}

		ID3D12Device* probeDev = Native();
		if (!probeDev) {
			return;
		}

		// Feature levels
		constexpr std::array<D3D_FEATURE_LEVEL, 4> kFeatureLevels{
			D3D_FEATURE_LEVEL_12_0,
			D3D_FEATURE_LEVEL_12_1,
			D3D_FEATURE_LEVEL_12_2,
			D3D_FEATURE_LEVEL_11_0
		};
		D3D12_FEATURE_DATA_FEATURE_LEVELS flData{
			.NumFeatureLevels = static_cast<UINT>(kFeatureLevels.size()),
			.pFeatureLevelsRequested = kFeatureLevels.data(),
			.MaxSupportedFeatureLevel = D3D_FEATURE_LEVEL_12_0
		};
		if (SUCCEEDED(probeDev->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &flData, sizeof(flData)))) {
			_caps.maxFeatureLevel = flData.MaxSupportedFeatureLevel;
		}

		// Shader model (step down cleanly for older OS/driver/WARP)
		constexpr std::array<D3D_SHADER_MODEL, 7> kModels{
			static_cast<D3D_SHADER_MODEL>(0x68),
			D3D_SHADER_MODEL_6_7,
			D3D_SHADER_MODEL_6_6,
			D3D_SHADER_MODEL_6_5,
			D3D_SHADER_MODEL_6_2,
			D3D_SHADER_MODEL_6_0,
			D3D_SHADER_MODEL_5_1
		};
		for (const auto candidate : kModels) {
			D3D12_FEATURE_DATA_SHADER_MODEL sm{ .HighestShaderModel = candidate };
			if (SUCCEEDED(probeDev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)))) {
				_caps.maxShaderModel = sm.HighestShaderModel;
				break;
			}
		}

		D3D12_FEATURE_DATA_D3D12_OPTIONS opts0{};
		if (SUCCEEDED(probeDev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts0, sizeof(opts0)))) {
			_caps.resourceBindingTier = opts0.ResourceBindingTier;
			_caps.resourceHeapTier = opts0.ResourceHeapTier;
		}

		D3D12_FEATURE_DATA_D3D12_OPTIONS1 opts1{};
		if (SUCCEEDED(probeDev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &opts1, sizeof(opts1)))) {
			_caps.waveOps = opts1.WaveOps != FALSE;
			_caps.waveLaneCountMin = opts1.WaveLaneCountMin;
			_caps.waveLaneCountMax = opts1.WaveLaneCountMax;
			_caps.int64Ops = opts1.Int64ShaderOps != FALSE;
		}

		D3D12_FEATURE_DATA_D3D12_OPTIONS4 opts4{};
		if (SUCCEEDED(probeDev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4, &opts4, sizeof(opts4)))) {
			_caps.native16BitOps = opts4.Native16BitShaderOpsSupported != FALSE;
		}

		D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
		if (SUCCEEDED(probeDev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5)))) {
			_caps.raytracingTier = opts5.RaytracingTier;
		}

		D3D12_FEATURE_DATA_D3D12_OPTIONS7 opts7{};
		if (SUCCEEDED(probeDev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &opts7, sizeof(opts7)))) {
			_caps.meshShaderTier = opts7.MeshShaderTier;
		}

		// Verify actual ID3D12GraphicsCommandList4 creation on the active device (important under Streamline proxy).
		winrt::com_ptr<ID3D12CommandAllocator> probeAlloc;
		winrt::com_ptr<ID3D12GraphicsCommandList4> probeList4;
		if (SUCCEEDED(_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(probeAlloc.put()))) &&
			SUCCEEDED(_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, probeAlloc.get(), nullptr, IID_PPV_ARGS(probeList4.put()))) &&
			probeList4) {
			(void)probeList4->Close();
			_caps.commandList4Available = true;
		}

		_caps.sm66Available = _caps.maxShaderModel >= D3D_SHADER_MODEL_6_6;
		_caps.dxr11Available =
			(_caps.device5Available || _caps.nativeDevice5Available) &&
			_caps.commandList4Available &&
			_caps.raytracingTier >= D3D12_RAYTRACING_TIER_1_1;
		_caps.meshShaderAvailable = _caps.meshShaderTier >= D3D12_MESH_SHADER_TIER_1;
		_caps.bindlessTier3 = _caps.resourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_3 && _caps.sm66Available;
	}

	HRESULT D3D12Device::CheckDeviceRemovedReason() const noexcept
	{
		if (!_device) {
			return DXGI_ERROR_DEVICE_REMOVED;
		}
		return _device->GetDeviceRemovedReason();
	}

	void D3D12Device::LogDeviceRemovedDiagnostics(std::string_view a_context) const noexcept
	{
		const HRESULT reason = CheckDeviceRemovedReason();
		EmitLog(LogLevel::kCritical, std::format(
										 "D3D12 fault at '{}': GetDeviceRemovedReason={:#010x}",
										 a_context, static_cast<std::uint32_t>(reason)));

		ID3D12Device* dev = Native();
		if (!dev) {
			return;
		}

		winrt::com_ptr<ID3D12DeviceRemovedExtendedData1> dred;
		if (FAILED(dev->QueryInterface(IID_PPV_ARGS(dred.put()))) || !dred) {
			EmitLog(LogLevel::kWarn, "DRED1 interface unavailable on device");
			return;
		}

		D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 breadcrumbs{};
		if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput1(&breadcrumbs))) {
			std::uint32_t nodeIndex = 0;
			for (const auto* node = breadcrumbs.pHeadAutoBreadcrumbNode; node && nodeIndex < 8; node = node->pNext, ++nodeIndex) {
				const std::uint32_t lastCompleted = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;
				const std::string listName = node->pCommandListDebugNameA ?
				                                 std::string(node->pCommandListDebugNameA) :
				                                 WideToUtf8(node->pCommandListDebugNameW);
				const std::string queueName = node->pCommandQueueDebugNameA ?
				                                  std::string(node->pCommandQueueDebugNameA) :
				                                  WideToUtf8(node->pCommandQueueDebugNameW);
				const int lastOp = (node->pCommandHistory && lastCompleted > 0 && lastCompleted <= node->BreadcrumbCount) ?
				                       static_cast<int>(node->pCommandHistory[lastCompleted - 1]) :
				                       -1;
				const int nextOp = (node->pCommandHistory && lastCompleted < node->BreadcrumbCount) ?
				                       static_cast<int>(node->pCommandHistory[lastCompleted]) :
				                       -1;
				EmitLog(LogLevel::kError, std::format(
											  "DRED breadcrumb[{}]: queue='{}' list='{}' completed={}/{} lastOp={} nextOp={}",
											  nodeIndex, queueName, listName, lastCompleted, node->BreadcrumbCount, lastOp, nextOp));
			}
		}

		D3D12_DRED_PAGE_FAULT_OUTPUT1 pageFault{};
		if (SUCCEEDED(dred->GetPageFaultAllocationOutput1(&pageFault)) && pageFault.PageFaultVA != 0) {
			EmitLog(LogLevel::kError, std::format(
										  "DRED page fault VA={:#018x}", pageFault.PageFaultVA));
			std::uint32_t shown = 0;
			for (const auto* alloc = pageFault.pHeadExistingAllocationNode; alloc && shown < 4; alloc = alloc->pNext, ++shown) {
				const std::string name = alloc->ObjectNameA ? std::string(alloc->ObjectNameA) : WideToUtf8(alloc->ObjectNameW);
				EmitLog(LogLevel::kError, std::format(
											  "  DRED existing alloc[{}]: type={} name='{}'", shown, static_cast<int>(alloc->AllocationType), name));
			}
			shown = 0;
			for (const auto* alloc = pageFault.pHeadRecentFreedAllocationNode; alloc && shown < 4; alloc = alloc->pNext, ++shown) {
				const std::string name = alloc->ObjectNameA ? std::string(alloc->ObjectNameA) : WideToUtf8(alloc->ObjectNameW);
				EmitLog(LogLevel::kError, std::format(
											  "  DRED recently-freed alloc[{}]: type={} name='{}'", shown, static_cast<int>(alloc->AllocationType), name));
			}
		}
	}

	std::string D3D12Device::FormatCapabilitiesSummary() const
	{
		return std::format(
			"D3D12 capabilities: adapter='{}' ({:04X}:{:04X}) SM={} DXR={} Mesh={} BindTier={} HeapTier={} "
			"FP16={} Int64={} Wave={}({}-{}) Dev5={}/native={} CL4={} Streamline={}",
			_caps.adapterName,
			_caps.vendorId,
			_caps.deviceId,
			ShaderModelName(_caps.maxShaderModel),
			RaytracingTierName(_caps.raytracingTier),
			MeshShaderTierName(_caps.meshShaderTier),
			static_cast<int>(_caps.resourceBindingTier),
			static_cast<int>(_caps.resourceHeapTier),
			_caps.native16BitOps,
			_caps.int64Ops,
			_caps.waveOps,
			_caps.waveLaneCountMin,
			_caps.waveLaneCountMax,
			_caps.device5Available,
			_caps.nativeDevice5Available,
			_caps.commandList4Available,
			_caps.streamlinedDevice);
	}
}  // namespace cs::render::d3d12
