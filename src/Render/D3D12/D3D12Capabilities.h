#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include <d3d12.h>

namespace cs::render::d3d12
{
	inline constexpr std::uint32_t kFramesInFlight = 3;
	inline constexpr std::uint32_t kDefaultGpuWaitTimeoutMs = 4000;
	inline constexpr std::uint32_t kInvalidDescriptorIndex = UINT32_MAX;

	enum class LogLevel : std::uint8_t
	{
		kDebug,
		kInfo,
		kWarn,
		kError,
		kCritical
	};

	using LogSink = void (*)(LogLevel a_level, std::string_view a_message) noexcept;

	struct D3D12CoreVersion
	{
		std::uint32_t major = 0;
		std::uint32_t minor = 0;
		std::uint32_t patch = 0;
		std::uint32_t revision = 0;
	};

	struct D3D12Capabilities
	{
		bool d3d12Available = false;
		bool device5Available = false;
		bool nativeDevice5Available = false;
		bool commandList4Available = false;
		bool usedAgilitySdk = false;
		bool loadedPackagedAgilityCore = false;
		bool streamlinedDevice = false;
		bool nativeDeviceUnwrapped = false;
		bool debugLayerEnabled = false;
		bool gpuBasedValidationEnabled = false;
		bool dredEnabled = false;

		D3D12CoreVersion agilityVersion{};
		D3D_FEATURE_LEVEL maxFeatureLevel = D3D_FEATURE_LEVEL_12_0;
		D3D_SHADER_MODEL maxShaderModel = D3D_SHADER_MODEL_5_1;
		D3D12_RAYTRACING_TIER raytracingTier = D3D12_RAYTRACING_TIER_NOT_SUPPORTED;
		D3D12_MESH_SHADER_TIER meshShaderTier = D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
		D3D12_RESOURCE_BINDING_TIER resourceBindingTier = D3D12_RESOURCE_BINDING_TIER_1;
		D3D12_RESOURCE_HEAP_TIER resourceHeapTier = D3D12_RESOURCE_HEAP_TIER_1;

		bool native16BitOps = false;
		bool int64Ops = false;
		bool waveOps = false;
		std::uint32_t waveLaneCountMin = 0;
		std::uint32_t waveLaneCountMax = 0;

		bool sm66Available = false;
		bool dxr11Available = false;
		bool meshShaderAvailable = false;
		bool bindlessTier3 = false;

		[[nodiscard]] bool HasDxr11() const noexcept
		{
			return dxr11Available && device5Available && commandList4Available;
		}

		[[nodiscard]] bool HasSm66Compute() const noexcept
		{
			return sm66Available && bindlessTier3 && waveOps;
		}

		[[nodiscard]] bool HasSm66Int64Atomics() const noexcept
		{
			return HasSm66Compute() && int64Ops;
		}

		[[nodiscard]] bool HasMeshShaders() const noexcept
		{
			return meshShaderAvailable && HasSm66Compute() && device5Available;
		}

		std::string adapterName;
		std::uint32_t vendorId = 0;
		std::uint32_t deviceId = 0;
	};

	struct D3D12ChannelBenchmarks
	{
		bool executed = false;
		bool smokeVerified = false;
		double fenceRoundTripCpuMs = 0.0;
		double smokeComputeGpuMs = 0.0;
		double d3d11CreatedCopyGpuMs = 0.0;
		double d3d12CreatedCopyGpuMs = 0.0;
		bool d3d12OriginSupported = false;
		bool canonicalDepthShared = false;
		std::uint32_t zeroCopyGbufferRtMask = 0;
		std::uint32_t zeroCopyGbufferRtCount = 0;
		bool streamlineDevice5Verified = false;
		std::string summary;
	};

	// Lightweight D3D12 object naming helper usable without F4SE/Annotation dependencies.
	inline void SetD3D12ObjectName(ID3D12Object* a_object, std::string_view a_name) noexcept
	{
		if (!a_object || a_name.empty()) {
			return;
		}
		wchar_t wide[256]{};
		const std::size_t count = a_name.size() < (std::size(wide) - 1) ? a_name.size() : (std::size(wide) - 1);
		for (std::size_t i = 0; i < count; ++i) {
			wide[i] = static_cast<wchar_t>(static_cast<unsigned char>(a_name[i]));
		}
		wide[count] = L'\0';
		(void)a_object->SetName(wide);
	}
}  // namespace cs::render::d3d12
