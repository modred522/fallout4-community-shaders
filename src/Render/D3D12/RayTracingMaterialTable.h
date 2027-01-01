#pragma once

#include <array>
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
		float albedoRoughness[4]{ 0.18f, 0.18f, 0.18f, 0.75f };  // rgb = linear albedo (Kodak 18% neutral fallback), a = roughness
		float emissiveMetallic[4]{ 0.0f, 0.0f, 0.0f, 0.0f };     // rgb = linear emissive, a = metallic
		float uvTransform[4]{ 0.0f, 0.0f, 1.0f, 1.0f };          // xy = offset, zw = scale
		std::uint32_t flagsAndSlice[4]{ 0xFFFFu, 0x3F000000u, 0u, 0u };
		// x = alphaSlice (0xFFFF = none), y = asuint(alphaRef), z = RtMaterialFlags, w = shadingModel
	};
	static_assert(sizeof(RtMaterialSummary) == 64);

	// Compact DXR material summary table (64 B/entry) + on-demand 128x128 R8_UNORM mip-filtered alpha cutout atlas
	// (256 slices max = 4 MiB total — L2-cache friendly while 4x denser than 64x64; batched 256 diffuse thumbs + 16 alpha tiles/frame).
	class RayTracingMaterialTable
	{
	public:
		static constexpr std::uint32_t kMaxMaterials = 8192u;
		static constexpr std::uint32_t kAlphaTileSize = 128u;
		static constexpr std::uint32_t kMaxAlphaSlices = 256u;
		static constexpr std::uint32_t kAlphaStagingSlices = 16u;
		static constexpr std::uint32_t kAlbedoReadbackSlots = 2u;

		RayTracingMaterialTable() = default;
		~RayTracingMaterialTable();

		RayTracingMaterialTable(const RayTracingMaterialTable&) = delete;
		RayTracingMaterialTable& operator=(const RayTracingMaterialTable&) = delete;

		[[nodiscard]] bool Initialize(D3D12Backend& a_backend) noexcept;
		void Shutdown(bool a_abandonOnFault = false) noexcept;
		void Clear(std::uint64_t a_retireFence) noexcept;

		[[nodiscard]] bool IsReady() const noexcept { return _initialized && _materialBuffer != nullptr; }

		// Registers (or deduplicates) a FO4 BSGeometry material and queues async mip-tail linear albedo + optional alpha cutout extraction.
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

		// D3D11 side (before JoinD3D11): processes up to 256 diffuse thumbs + 16 alpha cutouts per frame (0 ms steady-state).
		void FlushPendingThumbsD3D11(ID3D11DeviceContext* a_context11, SharedGeometryRing& a_ring) noexcept;

		// D3D12 side (inside InteropBatchScope): copies newly baked 128x128 alpha tiles into D3D12 alpha atlas
		// and uploads dirty RtMaterialSummary entries to the DEFAULT buffer.
		void FlushD3D12(
			ID3D12GraphicsCommandList* a_list,
			std::uint32_t a_frameSlot,
			InteropBatchScope& a_batch) noexcept;

		// Tracks active frame counter for 256-slice alpha cutout atlas LRU eviction.
		void BeginFrame(std::uint64_t a_frameCounter) noexcept { _frameCounter = a_frameCounter; }
		void TouchAlphaSlice(std::uint32_t a_materialId) noexcept;

		// Returns true ONLY when a_materialId has an alpha slice already baked & copied into _alphaAtlas.
		// Allows TLAS pushInstance() to set FORCE_OPAQUE on all non-alpha / overflow / pending slices (zero RT-core stalls!).
		[[nodiscard]] bool HasValidAlphaSlice(std::uint32_t a_materialId) const noexcept;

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
			bool decodeSrgb = true;
			bool isGlowMap = false;
			float emitBase[3]{ 0.0f, 0.0f, 0.0f };
			winrt::com_ptr<ID3D11ShaderResourceView> diffuseSRV;
		};

		struct PendingAlphaCopy12
		{
			std::uint32_t srcSlice = 0;
			std::uint32_t dstSlice = 0;
		};

		struct AlbedoReadbackEntry
		{
			std::uint32_t materialId = 0;
			bool isGlowMap = false;
			float emitBase[3]{ 0.0f, 0.0f, 0.0f };
		};

		struct AlbedoReadbackSlot
		{
			winrt::com_ptr<ID3D11Texture2D> tex;
			winrt::com_ptr<ID3D11UnorderedAccessView> uav;
			winrt::com_ptr<ID3D11Texture2D> staging;
			std::vector<AlbedoReadbackEntry> entries;
			bool pending = false;
		};

		D3D12Backend* _backend = nullptr;
		bool _initialized = false;

		[[nodiscard]] std::uint32_t AllocateOrEvictAlphaSlice(const void* a_diffTex, bool& a_outNeedExtract) noexcept;

		std::vector<RtMaterialSummary> _materials;
		std::unordered_map<std::uint64_t, std::uint32_t> _matKeyToId;
		std::unordered_map<const void*, std::uint32_t> _alphaTexToSlice;
		std::array<std::uint8_t, kMaxAlphaSlices> _alphaSliceReady{};
		std::array<std::uint64_t, kMaxAlphaSlices> _alphaSliceLastUsed{};
		std::array<const void*, kMaxAlphaSlices> _alphaSliceOwnerTex{};
		std::uint64_t _frameCounter = 0;
		std::uint32_t _nextAlphaSlice = 0;
		bool _materialsDirty = true;

		// Double-buffered D3D11->CPU async mip-tail linear albedo sampler (2x 1024x1 RGBA16F = 16 KiB total)
		std::array<AlbedoReadbackSlot, kAlbedoReadbackSlots> _albedoSlots;

		// Shared 128x128x16 R8_UNORM multi-tile staging array (256 KiB) for copying up to 16 alpha cutouts/frame D3D11 -> D3D12
		std::unique_ptr<SharedChannelTexture> _alphaTileStaging;
		std::vector<PendingThumbJob> _pendingThumbs;
		std::vector<PendingAlphaCopy12> _pendingAlphaCopies12;

		// D3D12 DEFAULT material buffer + 128x128x512 R8_UNORM alpha cutout atlas (8.0 MiB)
		winrt::com_ptr<ID3D12Resource> _materialBuffer;
		D3D12_RESOURCE_STATES _materialBufferState = D3D12_RESOURCE_STATE_COMMON;
		std::uint32_t _materialSrv = kInvalidDescriptorIndex;

		winrt::com_ptr<ID3D12Resource> _alphaAtlas;
		D3D12_RESOURCE_STATES _alphaAtlasState = D3D12_RESOURCE_STATE_COMMON;
		std::uint32_t _alphaAtlasSrv = kInvalidDescriptorIndex;
	};
}  // namespace cs::render::d3d12
