#pragma once

#include "Render/Scene/StaticSceneRegistry.h"

#include <RE/B/BSGraphics.h>
#include <RE/N/NiBound.h>
#include <RE/N/NiPointer.h>
#include <RE/N/NiTexture.h>

#include <cstdint>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <vector>
#include <winrt/base.h>

namespace cs::features::scene_engine
{
	// Mirrors ClusterGBuffer.hlsl kMatFlag*.
	enum GBufferMaterialFlags : std::uint32_t
	{
		kMatFlagNone = 0u,
		kMatFlagHasVertexColor = 1u << 0,
		kMatFlagAlphaTest = 1u << 1,
		kMatFlagVertexAlpha = 1u << 2,
		kMatFlagHasEnvmap = 1u << 3,
		kMatFlagHasGlowMap = 1u << 4,
		kMatFlagHasMaterialTex = 1u << 5,
		kMatFlagParallaxEligible = 1u << 6,
		kMatFlagTwoSided = 1u << 7,
		kMatFlagMergeInstanced = 1u << 8,
		kMatFlagHasOwnEmit = 1u << 9,
		kMatFlagUseTexArray = 1u << 10,
		kMatFlagGradientRemap = 1u << 11,
		kMatFlagFoliage = 1u << 12,          // Phase FL2-1: static two-sided backlit/subsurface alpha-tested foliage (hedges/shrubs/vines)
		kMatFlagFoliageLeafMask = 1u << 13,  // BC7/RGBA _s.dds carrying pixel-exact _s.B LeafTranslucencyMask
	};

	// Mirrors ClusterGBuffer.hlsl GBufferSlotRecord (112 bytes).
	struct alignas(16) GBufferSlotRecord
	{
		float uvTransform[4]{};             // offset.xy, scale.zw
		float specParams[4]{};              // x=smoothness, y=specColorScale, z=subsurfaceRolloff, w=envMapScale
		float emitAndAlpha[4]{};            // xyz=linear emissive RGB * scale, w=alphaRef
		float wetnessAndPbr[4]{};           // x=wetnessSpecScale, y=wetnessSpecPowerScale, z=pbrLaneCode, w=wetnessSpecMin
		float paletteParams[4]{};           // x=lookupScale (gradient remap V offset), yzw=0
		std::uint32_t attrOffsets[4]{};     // x=normalOffset, y=binormalOffset, z=uvOffset, w=colorOffset
		std::uint32_t slicesAndFlags[4]{};  // x=albedoSlice, y=normalSlice, z=materialSlice, w=materialFlagsBitmask
	};
	static_assert(sizeof(GBufferSlotRecord) == 112);

	struct GBufferBucketDrawDesc
	{
		std::uint32_t bucketId = 0;
		std::uint32_t clusterCapacity = 0;
		bool useTexArray = false;
		bool mergeInstanced = false;
		bool alphaTest = false;
		bool twoSided = false;
		bool hasGlowMap = false;
		bool hasGradientRemap = false;
		RE::BSGraphics::TextureAddressMode addressMode = RE::BSGraphics::TextureAddressMode::kWrap_S_Wrap_T;

		// COM-owned SRVs (L2 Texture2DArray or L1 zero-copy Texture2D fallback) + live NiTexture handles
		// (when !useTexArray) so BSTextureStreamer mip-0 upgrades take effect immediately without UAF on cell unload.
		RE::NiPointer<RE::NiTexture> albedoTex;
		RE::NiPointer<RE::NiTexture> normalTex;
		RE::NiPointer<RE::NiTexture> materialTex;
		RE::NiPointer<RE::NiTexture> glowTex;
		RE::NiPointer<RE::NiTexture> gradientTex;
		winrt::com_ptr<ID3D11ShaderResourceView> albedoSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> normalSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> materialSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> glowSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> gradientSRV;
		std::uint8_t albedoMinLOD = 0;
		std::uint8_t normalMinLOD = 0;
		std::uint8_t materialMinLOD = 0;
		std::uint8_t glowMinLOD = 0;
		std::uint8_t gradientMinLOD = 0;
		// Cached union world-space AABB + contiguous slice into GetGroupedLeafBounds() (rebuilt only on bucketsDirty).
		float aabbMin[3]{ 0.0f, 0.0f, 0.0f };
		float aabbMax[3]{ 0.0f, 0.0f, 0.0f };
		std::uint32_t leafStart = 0;
		std::uint32_t leafCount = 0;
		bool hasBounds = false;
	};

	struct GBufferLeafBound
	{
		std::uint32_t slot = 0;
		std::uint32_t bucketId = 0;
		RE::NiBound bound{};
	};

	struct MaterialBucketStats
	{
		std::uint32_t activeSlots = 0;
		std::uint32_t l1BucketCount = 0;
		std::uint32_t l2ArrayBucketCount = 0;
		std::uint32_t l2PromotedSlots = 0;
		std::uint64_t l2BytesUsed = 0;
		std::uint64_t vramBudgetMiB = 0;
		std::uint64_t vramUsageMiB = 0;
		bool l2AutoDisabledForVram = false;
	};

	// Manages Phase G2 Unified PBR G-Buffer material bucketing:
	//   - L1 Zero-Copy MaterialKey Buckets (0 MiB texture copies, full POM/glow/clamp support)
	//   - L2 Optional DXGI-monitored Texture2DArray Hot-Pool (hardware WRAP + full mips, strict VRAM cap,
	//     auto-disabled on <= 8 GB GPUs and shrinks cleanly before WDDM paging).
	class MaterialBucketPool
	{
	public:
		static constexpr std::uint32_t kMaxBuckets = 2048u;
		static constexpr std::uint32_t kInvalidBucket = UINT32_MAX;

		void Initialize(IDXGIAdapter* a_adapter, ID3D11Device* a_device);
		void ReleaseGpuResources() noexcept;

		void SetTextureArrayConfig(bool a_enabled, std::uint32_t a_budgetMiB) noexcept;

		// StaticSceneRegistry callbacks (render thread).
		[[nodiscard]] bool OnSlotUpsert(const engine::StaticSlotNotification& a_info);
		void OnSlotRelease(std::uint32_t a_slot);
		void OnSceneClear();

		// Flushes dirty slot records, SlotToBucket LUT, pending L2 array copies, and DXGI VRAM checks.
		bool Flush(ID3D11DeviceContext* a_context);

		[[nodiscard]] ID3D11ShaderResourceView* GetSlotRecordsSRV() const noexcept;
		[[nodiscard]] ID3D11ShaderResourceView* GetSlotToBucketSRV() const noexcept;
		[[nodiscard]] std::uint32_t GetBucketHighWater() const noexcept;
		[[nodiscard]] const std::vector<GBufferBucketDrawDesc>& GetActiveBuckets() const noexcept;
		[[nodiscard]] const std::vector<GBufferLeafBound>& GetLeafBounds() const noexcept;
		[[nodiscard]] const std::vector<RE::NiBound>& GetGroupedLeafBounds() const noexcept;
		[[nodiscard]] MaterialBucketStats GetStats() const noexcept;

	private:
		struct Impl;
		Impl* _impl = nullptr;
	};
}
