#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <d3d12.h>
#include <winrt/base.h>

#include "Render/D3D12/D3D12Capabilities.h"

namespace cs::render::d3d12
{
	// Loads offline-precompiled SM6.6 .dxil bytecode (with optional dev-time dxcompiler.dll
	// hot-reload), provides the standard Bindless Compute Root Signature, and caches PSOs
	// across launches via ID3D12PipelineLibrary1.
	class D3D12ShaderPipeline
	{
	public:
		static constexpr std::uint32_t kRootConstantCount = 16;

		enum StandardRootParam : std::uint32_t
		{
			kRootConstants = 0,  // b0, space0: 16 x uint32 (bindless indices + params)
			kFrameCbv = 1,       // b1, space0: per-frame constants
			kPassCbv = 2,        // b2, space0: per-pass constants
			kSceneTlasSrv = 3    // t0, space0: DXR 1.1 top-level acceleration structure root SRV
		};

		D3D12ShaderPipeline() = default;
		~D3D12ShaderPipeline();

		D3D12ShaderPipeline(const D3D12ShaderPipeline&) = delete;
		D3D12ShaderPipeline& operator=(const D3D12ShaderPipeline&) = delete;

		[[nodiscard]] HRESULT Initialize(
			ID3D12Device* a_device,
			const D3D12Capabilities& a_caps,
			std::filesystem::path a_shaderRoot,
			std::filesystem::path a_psoCacheFile,
			LogSink a_log = nullptr) noexcept;

		void Shutdown(bool a_abandonOnFault = false) noexcept;

		[[nodiscard]] bool IsReady() const noexcept { return _device != nullptr && _bindlessRootSig != nullptr; }
		[[nodiscard]] ID3D12RootSignature* BindlessComputeRootSignature() const noexcept { return _bindlessRootSig.get(); }
		[[nodiscard]] bool HasBindlessRootSignature() const noexcept { return _bindlessEnabled; }

		// Loads precompiled <shaderRoot>/<a_relativeBaseName>.dxil, or compiles <a_relativeBaseName>.hlsl
		// via optional local dxcompiler.dll when a_preferRuntimeDxc is true (dev hot-reload).
		[[nodiscard]] bool LoadShaderBytecode(
			std::string_view a_relativeBaseName,
			std::vector<std::uint8_t>& a_outBytecode,
			bool a_preferRuntimeDxc = false,
			std::string_view a_entryPoint = "main",
			std::string_view a_targetProfile = "cs_6_6") const noexcept;

		// Retrieves or creates a compute PSO cached in memory and in ID3D12PipelineLibrary1.
		[[nodiscard]] ID3D12PipelineState* GetOrCreateComputePSO(
			std::string_view a_cacheKey,
			std::span<const std::uint8_t> a_dxilBytecode,
			ID3D12RootSignature* a_rootSignature = nullptr) noexcept;

		// Convenience: loads .dxil (or dev DXC) and creates/caches the PSO in one step.
		[[nodiscard]] ID3D12PipelineState* LoadComputePSO(
			std::string_view a_relativeBaseName,
			bool a_preferRuntimeDxc = false,
			std::string_view a_entryPoint = "main",
			std::string_view a_targetProfile = "cs_6_6") noexcept;

		void ClearCachedPipelines() noexcept;
		[[nodiscard]] bool IsPipelineCacheDirty() const noexcept { return _psoLibraryDirty.load(std::memory_order_acquire); }
		bool SavePipelineCache() noexcept;
		bool SavePipelineCacheIfDirty() noexcept;

	private:
		[[nodiscard]] HRESULT CreateStandardRootSignature(bool a_bindlessTier3) noexcept;
		void LoadPipelineCache() noexcept;
		[[nodiscard]] bool TryCompileWithRuntimeDxc(
			const std::filesystem::path& a_hlslPath,
			std::string_view a_entryPoint,
			std::string_view a_targetProfile,
			std::vector<std::uint8_t>& a_outBytecode) const noexcept;
		void EmitLog(LogLevel a_level, std::string_view a_msg) const noexcept;

		winrt::com_ptr<ID3D12Device> _device;
		winrt::com_ptr<ID3D12Device1> _device1;
		winrt::com_ptr<ID3D12RootSignature> _bindlessRootSig;
		winrt::com_ptr<ID3D12PipelineLibrary1> _psoLibrary;
		std::vector<std::uint8_t> _psoLibraryBacking;

		D3D12Capabilities _caps{};
		bool _bindlessEnabled = false;
		bool _psoLibraryLoadedFromDisk = false;
		std::atomic<bool> _psoLibraryDirty{ false };
		std::filesystem::path _shaderRoot;
		std::filesystem::path _psoCacheFile;
		LogSink _log = nullptr;

		mutable std::mutex _mutex;
		std::unordered_map<std::string, winrt::com_ptr<ID3D12PipelineState>> _psos;
	};
}  // namespace cs::render::d3d12
