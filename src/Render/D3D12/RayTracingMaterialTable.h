#pragma once

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include <d3d11_4.h>
#include <d3d12.h>
#include <winrt/base.h>

#include "Render/D3D12/D3D12Capabilities.h"
#include "Render/D3D12/D3D12Channel.h"
#include "Render/Scene/NaniteFormat.h"

namespace RE
{
	class BSGeometry;
	class BSLightingShaderProperty;
}

namespace cs::render
{
	class D3D12Backend;
}

namespace cs::render::d3d12
{
	class SharedGeometryRing;

	enum RtMaterialFlags : std::uint32_t
	{
		kRtMatNone = 0u,
		kRtMatTwoSided = 1u << 0,
		kRtMatAlphaTest = 1u << 1,
		kRtMatFoliage = 1u << 2,
		kRtMatEmissive = 1u << 3,
		kRtMatMetallic = 1u << 4,
	};

	// Mirrors RayTracingDebugCS.hlsl RtMaterialSummary (64 bytes).
	struct alignas(16) RtMaterialSummary
	{
		float albedoRoughness[4]{ 0.45f, 0.45f, 0.45f, 0.75f };  // rgb = linear albedo, a = roughness
		float emissiveMetallic[4]{ 0.0f, 0.0f, 0.0f, 0.0f };     // rgb = linear emissive, a = metallic
		float uvTransform[4]{ 0.0f, 0.0f, 1.0f, 1.0f };          // xy = offset, zw = scale
		std::uint32_t flagsAndSlice[4]{ 0xFFFFu, 0x3F000000u, 0u, 0u };
		// x = alphaSlice (0xFFFF = none), y = asuint(alphaRef), z = RtMaterialFlags, w = shadingModel
	};
	static_assert(sizeof(RtMaterialSummary) == 64);

	// Compact DXR material summary table (64 B/entry) + on-demand 128x128 R8_UNORM alpha cutout atlas
	// (256 slices max = 4 MiB total; NEVER hooks or copies opaque IMMUTABLE DDS textures).
	class RayTracingMaterialTable
	{
	public:
		static constexpr std::uint32_t kMaxMaterials = 8192u;
		static constexpr std::uint32_t kAlphaTileSize = 128u;
		static constexpr std::uint32_t kMaxAlphaSlices = 256u;

		RayTracingMaterialTable() = default;
		~RayTracingMaterialTable();

		RayTracingMaterialTable(const RayTracingMaterialTable&) = delete;
		RayTracingMaterialTable& operator=(const RayTracingMaterialTable&) = delete;

		[[nodiscard]] bool Initialize(D3D12Backend& a_backend) noexcept;
		void Shutdown(bool a_abandonOnFault = false) noexcept;
		void Clear(std::uint64_t a_retireFence) noexcept;

		[[nodiscard]] bool IsReady() const noexcept { return _initialized && _materialBuffer != nullptr; }

		// Registers (or deduplicates) a FO4 BSGeometry material and queues async mip-tail albedo + optional alpha cutout extraction.
		[[nodiscard]] std::uint32_t AcquireFromGeometry(
			const RE::BSGeometry& a_geometry,
			bool a_isAlphaTest,
			bool a_isTwoSided) noexcept;

		// Registers a distant .snan baked material directly (already carries exact linear baseColor!).
		[[nodiscard]] std::uint32_t AcquireFromSnan(const cs::nanite::SnanMaterial& a_mat) noexcept;

		// Registers (or deduplicates) a procedural solid linear material (e.g. exterior TESObjectLAND terrain).
		[[nodiscard]] std::uint32_t AcquireSolidMaterial(
			float a_r,
			float a_g,
			float a_b,
			float a_roughness,
			std::uint32_t a_flags = kRtMatNone) noexcept;

		// D3D11 side (before JoinD3D11): processes up to kMaxThumbsPerFrame newly registered textures on GPU (0 ms steady-state).
		void FlushPendingThumbsD3D11(ID3D11DeviceContext* a_context11, SharedGeometryRing& a_ring) noexcept;

		// D3D12 side (inside InteropBatchScope): copies any newly baked 128x128 alpha tiles into D3D12 alpha atlas
		// and uploads dirty RtMaterialSummary entries to the DEFAULT buffer.
		void FlushD3D12(
			ID3D12GraphicsCommandList* a_list,
			std::uint32_t a_frameSlot,
			InteropBatchScope& a_batch) noexcept;

		[[nodiscard]] std::uint32_t MaterialBufferSrv() const noexcept { return _materialSrv; }
		[[nodiscard]] std::uint32_t AlphaAtlasSrv() const noexcept { return _alphaAtlasSrv; }
		[[nodiscard]] bool HasAlphaAtlas() const noexcept { return _alphaAtlas != nullptr && _alphaAtlasSrv != kInvalidDescriptorIndex; }
		[[nodiscard]] std::uint32_t MaterialCount() const noexcept { return static_cast<std::uint32_t>(_materials.size()); }
		[[nodiscard]] std::uint32_t AlphaSliceCount() const noexcept { return _nextAlphaSlice; }
		[[nodiscard]] std::uint64_t VramBytes() const noexcept;

	private:
		struct PendingThumbJob
		{
			std::uint32_t materialId = 0;
			std::uint32_t alphaSlice = 0xFFFFu;
			winrt::com_ptr<ID3D11ShaderResourceView> diffuseSRV;
		};

		struct PendingAlphaCopy12
		{
			std::uint32_t dstSlice = 0;
		};

		D3D12Backend* _backend = nullptr;
		bool _initialized = false;

		std::vector<RtMaterialSummary> _materials;
		std::unordered_map<std::uint64_t, std::uint32_t> _matKeyToId;
		std::unordered_map<const void*, std::uint32_t> _alphaTexToSlice;
		std::uint32_t _nextAlphaSlice = 0;
		bool _materialsDirty = true;

		// D3D11->CPU async mip-tail average albedo sampler (1024x1 R16G16B16A16_FLOAT)
		winrt::com_ptr<ID3D11Texture2D> _albedoRowTex;
		winrt::com_ptr<ID3D11UnorderedAccessView> _albedoRowUAV;
		winrt::com_ptr<ID3D11Texture2D> _albedoRowStaging;
		std::vector<std::uint32_t> _inFlightAlbedoMatIds;
		bool _albedoReadbackPending = false;

		// Shared 128x128 R8_UNORM single-tile staging for copying new alpha cutouts D3D11 -> D3D12 alpha atlas
		std::unique_ptr<SharedChannelTexture> _alphaTileStaging;
		std::vector<PendingThumbJob> _pendingThumbs;
		std::vector<PendingAlphaCopy12> _pendingAlphaCopies12;

		// D3D12 DEFAULT material buffer + 128x128x256 R8_UNORM alpha cutout atlas
		winrt::com_ptr<ID3D12Resource> _materialBuffer;
		D3D12_RESOURCE_STATES _materialBufferState = D3D12_RESOURCE_STATE_COMMON;
		std::uint32_t _materialSrv = kInvalidDescriptorIndex;

		winrt::com_ptr<ID3D12Resource> _alphaAtlas;
		D3D12_RESOURCE_STATES _alphaAtlasState = D3D12_RESOURCE_STATE_COMMON;
		std::uint32_t _alphaAtlasSrv = kInvalidDescriptorIndex;
	};
}  // namespace cs::render::d3d12
