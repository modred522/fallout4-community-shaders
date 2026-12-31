#include "MaterialBucketPool.h"

#include "Log.h"
#include "PbrMaterialRegistry.h"
#include "Render/Annotation.h"
#include "Render/Engine.h"
#include "Render/Occlusion/OccluderBatch.h"
#include "Render/Occlusion/OccluderWalk.h"
#include "Render/Scene/ClusterGeometryPool.h"
#include "Utils/CSBuffer.h"

#include <RE/B/BSGeometry.h>
#include <RE/B/BSLightingShaderMaterialBase.h>
#include <RE/B/BSLightingShaderMaterialEnvmap.h>
#include <RE/B/BSLightingShaderMaterialGlowmap.h>
#include <RE/B/BSLightingShaderProperty.h>
#include <RE/B/BSMergeInstancedTriShape.h>
#include <RE/N/NiAlphaProperty.h>
#include <RE/N/NiRTTI.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <memory>
#include <unordered_map>

namespace cs::features::scene_engine
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.sceneengine.buckets");

		constexpr std::uint32_t kMinSlotCapacity = 4096u;
		constexpr std::uint32_t kMaxArraySlicesSmall = 64u;  // <= 512 px (5.3-10.7 MiB)
		constexpr std::uint32_t kMaxArraySlices1K = 32u;     // 1024 px (21.3 MiB BC1 / 42.7 MiB BC3/BC5/BC7)
		constexpr std::uint32_t kMaxL2TexDim = 1024u;        // Keep >= 2K textures in zero-copy L1 so 1-2 giant arrays never starve 1K/512 hot pools
		constexpr std::uint32_t kLazyPromoteFrameInterval = 4u;
		constexpr std::uint32_t kLazyPromoteSlotsPerTick = 4096u;
		constexpr std::uint64_t kAutoDisableVramBudgetBytes = 8704ull * 1024ull * 1024ull;  // 8.5 GiB -> disables L2 on 8 GB GPUs
		constexpr std::uint64_t kVramSafetyHeadroomBytes = 1280ull * 1024ull * 1024ull;     // Keep >= 1.25 GiB free to avoid WDDM paging
		// Phase V1-3: Dynamic DXGI VRAM pressure eviction for L2 Texture2DArray copies (~251 MiB):
		// freeze new promotions >= 85%, actively demote all L2 slots back to zero-copy L1 >= 88% (or < 768 MiB headroom),
		// and only re-enable after usage drops < 78% with 15s hysteresis to prevent thrashing.
		constexpr double kL2FreezeUsageRatio = 0.85;
		constexpr double kL2EvictUsageRatio = 0.88;
		constexpr double kL2ResumeUsageRatio = 0.78;
		constexpr std::uint64_t kL2EvictMinHeadroomBytes = 768ull * 1024ull * 1024ull;
		constexpr std::int64_t kL2EvictCooldownSec = 15;

		[[nodiscard]] std::uint32_t SlicesForSpec(std::uint16_t a_w, std::uint16_t a_h) noexcept
		{
			const std::uint16_t m = (std::max)(a_w, a_h);
			if (m > 512u)
				return kMaxArraySlices1K;
			return kMaxArraySlicesSmall;
		}

		// Matches OccluderBatch.cpp alpha-ref conversion.
		constexpr float kRefScale = std::bit_cast<float>(0x3B808081u);
		constexpr float kRefBias = std::bit_cast<float>(0x3B80802Cu);

		[[nodiscard]] bool HasAlphaChannelFormat(DXGI_FORMAT a_fmt) noexcept
		{
			switch (a_fmt) {
			case DXGI_FORMAT_BC2_UNORM:
			case DXGI_FORMAT_BC2_UNORM_SRGB:
			case DXGI_FORMAT_BC3_UNORM:
			case DXGI_FORMAT_BC3_UNORM_SRGB:
			case DXGI_FORMAT_BC7_UNORM:
			case DXGI_FORMAT_BC7_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
				return true;
			default:
				return false;
			}
		}

		[[nodiscard]] bool IsArrayCopyableFormat(DXGI_FORMAT a_fmt) noexcept
		{
			switch (a_fmt) {
			case DXGI_FORMAT_BC1_UNORM:
			case DXGI_FORMAT_BC1_UNORM_SRGB:
			case DXGI_FORMAT_BC2_UNORM:
			case DXGI_FORMAT_BC2_UNORM_SRGB:
			case DXGI_FORMAT_BC3_UNORM:
			case DXGI_FORMAT_BC3_UNORM_SRGB:
			case DXGI_FORMAT_BC5_UNORM:
			case DXGI_FORMAT_BC5_SNORM:
			case DXGI_FORMAT_BC7_UNORM:
			case DXGI_FORMAT_BC7_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
				return true;
			default:
				return false;
			}
		}

		[[nodiscard]] std::uint64_t ComputeMipChainBytes(std::uint32_t a_w, std::uint32_t a_h, std::uint32_t a_mips, DXGI_FORMAT a_fmt) noexcept
		{
			std::uint32_t blockBytes = 0u;
			bool blockCompressed = false;
			switch (a_fmt) {
			case DXGI_FORMAT_BC1_UNORM:
			case DXGI_FORMAT_BC1_UNORM_SRGB:
				blockCompressed = true;
				blockBytes = 8u;
				break;
			case DXGI_FORMAT_BC2_UNORM:
			case DXGI_FORMAT_BC2_UNORM_SRGB:
			case DXGI_FORMAT_BC3_UNORM:
			case DXGI_FORMAT_BC3_UNORM_SRGB:
			case DXGI_FORMAT_BC5_UNORM:
			case DXGI_FORMAT_BC5_SNORM:
			case DXGI_FORMAT_BC7_UNORM:
			case DXGI_FORMAT_BC7_UNORM_SRGB:
				blockCompressed = true;
				blockBytes = 16u;
				break;
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
				blockCompressed = false;
				blockBytes = 4u;
				break;
			default:
				return 0u;
			}
			std::uint64_t total = 0u;
			std::uint32_t w = a_w;
			std::uint32_t h = a_h;
			const std::uint32_t mips = std::max(1u, a_mips);
			for (std::uint32_t m = 0u; m < mips; ++m) {
				if (blockCompressed) {
					const std::uint64_t bw = (w + 3u) / 4u;
					const std::uint64_t bh = (h + 3u) / 4u;
					total += bw * bh * blockBytes;
				} else {
					total += static_cast<std::uint64_t>(w) * h * blockBytes;
				}
				w = std::max(1u, w >> 1u);
				h = std::max(1u, h >> 1u);
			}
			return total;
		}

		[[nodiscard]] std::size_t HashCombine(std::size_t a_seed, std::size_t a_val) noexcept
		{
			return a_seed ^ (a_val + 0x9e3779b97f4a7c15ull + (a_seed << 6) + (a_seed >> 2));
		}

		struct L1BucketKey
		{
			const RE::NiTexture* albedo = nullptr;
			const RE::NiTexture* normal = nullptr;
			const RE::NiTexture* material = nullptr;
			const RE::NiTexture* glow = nullptr;
			const RE::NiTexture* gradient = nullptr;
			RE::BSGraphics::TextureAddressMode address = RE::BSGraphics::TextureAddressMode::kWrap_S_Wrap_T;
			bool merge = false;
			bool alphaTest = false;
			bool twoSided = false;

			[[nodiscard]] bool operator==(const L1BucketKey&) const noexcept = default;
		};

		struct L1BucketKeyHash
		{
			[[nodiscard]] std::size_t operator()(const L1BucketKey& a_k) const noexcept
			{
				std::size_t h = std::hash<const void*>{}(a_k.albedo);
				h = HashCombine(h, std::hash<const void*>{}(a_k.normal));
				h = HashCombine(h, std::hash<const void*>{}(a_k.material));
				h = HashCombine(h, std::hash<const void*>{}(a_k.glow));
				h = HashCombine(h, std::hash<const void*>{}(a_k.gradient));
				const std::size_t bits =
					(static_cast<std::size_t>(std::to_underlying(a_k.address)) << 3) |
					(static_cast<std::size_t>(a_k.merge) << 2) |
					(static_cast<std::size_t>(a_k.alphaTest) << 1) |
					static_cast<std::size_t>(a_k.twoSided);
				return HashCombine(h, bits);
			}
		};

		struct TexSpec
		{
			std::uint16_t width = 0;
			std::uint16_t height = 0;
			std::uint8_t mips = 0;
			std::uint8_t format = 0;

			[[nodiscard]] bool operator==(const TexSpec&) const noexcept = default;
		};

		struct TexSpecHash
		{
			[[nodiscard]] std::size_t operator()(const TexSpec& a_s) const noexcept
			{
				const std::uint64_t packed =
					static_cast<std::uint64_t>(a_s.width) |
					(static_cast<std::uint64_t>(a_s.height) << 16) |
					(static_cast<std::uint64_t>(a_s.mips) << 32) |
					(static_cast<std::uint64_t>(a_s.format) << 40);
				return std::hash<std::uint64_t>{}(packed);
			}
		};

		struct L2MegaKey
		{
			TexSpec albedo{};
			TexSpec normal{};
			TexSpec material{};
			bool merge = false;
			bool alphaTest = false;
			bool twoSided = false;

			[[nodiscard]] bool operator==(const L2MegaKey&) const noexcept = default;
		};

		struct L2MegaKeyHash
		{
			[[nodiscard]] std::size_t operator()(const L2MegaKey& a_k) const noexcept
			{
				TexSpecHash sh{};
				std::size_t h = sh(a_k.albedo);
				h = HashCombine(h, sh(a_k.normal));
				h = HashCombine(h, sh(a_k.material));
				const std::size_t bits =
					(static_cast<std::size_t>(a_k.merge) << 2) |
					(static_cast<std::size_t>(a_k.alphaTest) << 1) |
					static_cast<std::size_t>(a_k.twoSided);
				return HashCombine(h, bits);
			}
		};

		struct SharedTextureArray
		{
			TexSpec spec{};
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			std::uint32_t capacitySlices = 0;
			std::uint64_t bytesAllocated = 0;
			// Deduplicates identical source textures within this array; holding com_ptr prevents ABA reuse while refCount > 0.
			std::unordered_map<ID3D11Texture2D*, std::uint32_t> texToSlice;
			std::vector<winrt::com_ptr<ID3D11Texture2D>> sliceOwner;
			std::vector<std::uint32_t> sliceRefs;
			std::vector<std::uint32_t> freeSlices;
		};

		struct PendingSliceCopy
		{
			winrt::com_ptr<ID3D11Texture2D> dstArray;
			std::uint32_t dstSlice = 0;
			std::uint32_t mipCount = 0;
			winrt::com_ptr<ID3D11Texture2D> srcTex;
		};

		struct BucketEntry
		{
			bool active = false;
			bool isL2 = false;
			L1BucketKey l1Key{};
			L2MegaKey l2Key{};
			// Live NiPointer<NiTexture> handles keep rendererTexture alive so L1 reads fresh BSTextureStreamer
			// srView/minLOD updates at draw time, with COM-owned fallback SRVs preventing UAF on unload.
			RE::NiPointer<RE::NiTexture> l1AlbedoTex;
			RE::NiPointer<RE::NiTexture> l1NormalTex;
			RE::NiPointer<RE::NiTexture> l1MatTex;
			RE::NiPointer<RE::NiTexture> l1GlowTex;
			RE::NiPointer<RE::NiTexture> l1GradientTex;
			winrt::com_ptr<ID3D11ShaderResourceView> l1AlbedoSRV;
			winrt::com_ptr<ID3D11ShaderResourceView> l1NormalSRV;
			winrt::com_ptr<ID3D11ShaderResourceView> l1MatSRV;
			winrt::com_ptr<ID3D11ShaderResourceView> l1GlowSRV;
			winrt::com_ptr<ID3D11ShaderResourceView> l1GradientSRV;
			std::uint8_t l1AlbedoMinLOD = 0;
			std::uint8_t l1NormalMinLOD = 0;
			std::uint8_t l1MatMinLOD = 0;
			std::uint8_t l1GlowMinLOD = 0;
			std::uint8_t l1GradientMinLOD = 0;
			SharedTextureArray* l2AlbedoArr = nullptr;
			SharedTextureArray* l2NormalArr = nullptr;
			SharedTextureArray* l2MatArr = nullptr;
			std::uint32_t slotRefs = 0;
			std::uint32_t clusterCount = 0;
			// Phase G6-2: Per-L1-bucket lazy-promotion cache avoids repeated D3D11 GetDesc() calls across shared slots.
			bool l2IneligiblePermanent = false;
			std::uint32_t l2LastFailTick = 0;
		};

		struct L1RestoreInfo
		{
			L1BucketKey key{};
			RE::NiPointer<RE::NiTexture> albedoTex;
			RE::NiPointer<RE::NiTexture> normalTex;
			RE::NiPointer<RE::NiTexture> matTex;
			winrt::com_ptr<ID3D11ShaderResourceView> albedoSRV;
			winrt::com_ptr<ID3D11ShaderResourceView> normalSRV;
			winrt::com_ptr<ID3D11ShaderResourceView> matSRV;
			std::uint8_t albedoMinLOD = 0;
			std::uint8_t normalMinLOD = 0;
			std::uint8_t matMinLOD = 0;
		};

		struct SlotState
		{
			bool active = false;
			bool isL2 = false;
			bool l2Candidate = false;
			bool hasMaterialTex = false;
			std::uint32_t bucketId = MaterialBucketPool::kInvalidBucket;
			std::uint32_t clusterCount = 0;
			std::uint32_t leafBoundIdx = UINT32_MAX;
			std::uint32_t l2Slices[3]{ UINT32_MAX, UINT32_MAX, UINT32_MAX };
			GBufferSlotRecord record{};
		};
	}

	struct MaterialBucketPool::Impl
	{
		winrt::com_ptr<IDXGIAdapter3> adapter3;
		ID3D11Device* device = nullptr;

		bool texArrayEnabled = true;
		std::uint32_t texArrayBudgetMiB = 256u;
		bool l2AutoDisabledForVram = false;
		bool l2VramPressureFrozen = false;
		bool l2NeedsEvict = false;
		std::uint64_t vramBudgetBytes = 0;
		std::uint64_t vramUsageBytes = 0;
		std::chrono::steady_clock::time_point lastVramPoll{};
		std::chrono::steady_clock::time_point lastL2EvictTime{};

		std::vector<SlotState> slots;
		std::vector<GBufferSlotRecord> cpuRecords;
		std::vector<std::uint32_t> cpuSlotToBucket;
		std::vector<GBufferLeafBound> leafBounds;

		std::vector<BucketEntry> buckets;
		std::vector<std::uint32_t> freeBuckets;
		std::unordered_map<L1BucketKey, std::uint32_t, L1BucketKeyHash> l1Map;
		std::unordered_map<L2MegaKey, std::uint32_t, L2MegaKeyHash> l2Map;
		std::unordered_map<std::uint32_t, L1RestoreInfo> l2RestoreMap;
		std::unordered_map<TexSpec, std::unique_ptr<SharedTextureArray>, TexSpecHash> texArrays;
		std::unique_ptr<SharedTextureArray> fallbackWhiteMatArray;
		std::vector<PendingSliceCopy> pendingCopies;
		std::uint64_t l2BytesUsed = 0;
		std::uint32_t activeSlotCount = 0;
		std::uint32_t l2PromotedSlots = 0;
		std::uint32_t l2CandidateSlots = 0;
		std::uint32_t lazyPromoteCursor = 0;
		std::uint32_t flushFrameCounter = 0;

		std::vector<GBufferBucketDrawDesc> activeBucketDescs;
		std::vector<RE::NiBound> groupedLeafBounds;
		bool bucketsDirty = true;
		bool recordsDirty = false;
		bool lutDirty = false;

		std::unique_ptr<buffer::StructuredBuffer> gpuRecords;
		std::uint32_t gpuRecordCap = 0;
		std::unique_ptr<buffer::StructuredBuffer> gpuSlotToBucket;
		std::uint32_t gpuLutCap = 0;

		void PollVramBudget(bool a_force) noexcept
		{
			if (!adapter3)
				return;
			const auto now = std::chrono::steady_clock::now();
			if (!a_force && (now - lastVramPoll) < std::chrono::seconds(1))
				return;
			lastVramPoll = now;
			DXGI_QUERY_VIDEO_MEMORY_INFO info{};
			if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0u, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
				vramBudgetBytes = info.Budget;
				vramUsageBytes = info.CurrentUsage;
				const bool lowTotalBudget = (info.Budget > 0 && info.Budget <= kAutoDisableVramBudgetBytes);
				if (info.Budget > 0) {
					const double ratio = static_cast<double>(info.CurrentUsage) / static_cast<double>(info.Budget);
					const std::uint64_t headroom = (info.Budget > info.CurrentUsage) ? (info.Budget - info.CurrentUsage) : 0ull;
					if (ratio >= kL2EvictUsageRatio || headroom < kL2EvictMinHeadroomBytes) {
						l2VramPressureFrozen = true;
						if (l2BytesUsed > 0u) {
							l2NeedsEvict = true;
						}
					} else if (ratio >= kL2FreezeUsageRatio) {
						l2VramPressureFrozen = true;
					} else if (l2VramPressureFrozen && ratio < kL2ResumeUsageRatio) {
						const auto sinceEvict = std::chrono::duration_cast<std::chrono::seconds>(now - lastL2EvictTime).count();
						if (lastL2EvictTime.time_since_epoch().count() == 0 || sinceEvict >= kL2EvictCooldownSec) {
							l2VramPressureFrozen = false;
						}
					}
				}
				l2AutoDisabledForVram = lowTotalBudget || l2VramPressureFrozen;
			}
		}

		void DemoteAllL2ToL1()
		{
			l2NeedsEvict = false;
			if (l2BytesUsed == 0u && l2PromotedSlots == 0u && texArrays.empty())
				return;

			const double freedMiB = static_cast<double>(l2BytesUsed) / (1024.0 * 1024.0);
			std::uint32_t demoted = 0u;
			pendingCopies.clear();

			for (std::uint32_t slot = 0u; slot < static_cast<std::uint32_t>(slots.size()); ++slot) {
				auto& st = slots[slot];
				if (!st.active || !st.isL2)
					continue;
				auto rIt = l2RestoreMap.find(slot);
				if (rIt == l2RestoreMap.end()) {
					// Should never happen; drop slot cleanly rather than leaving dangling L2 bucket.
					ReleaseSlotLocked(slot);
					continue;
				}
				const L1RestoreInfo restore = rIt->second;
				std::uint32_t newBucketId = MaterialBucketPool::kInvalidBucket;
				if (auto l1It = l1Map.find(restore.key); l1It != l1Map.end()) {
					newBucketId = l1It->second;
				} else {
					newBucketId = AllocateBucketId();
					if (newBucketId != MaterialBucketPool::kInvalidBucket) {
						auto& nb = buckets[newBucketId];
						nb.active = true;
						nb.isL2 = false;
						nb.l1Key = restore.key;
						nb.l1AlbedoTex = restore.albedoTex;
						nb.l1NormalTex = restore.normalTex;
						nb.l1MatTex = restore.matTex;
						nb.l1AlbedoSRV = restore.albedoSRV;
						nb.l1NormalSRV = restore.normalSRV;
						nb.l1MatSRV = restore.matSRV;
						nb.l1AlbedoMinLOD = restore.albedoMinLOD;
						nb.l1NormalMinLOD = restore.normalMinLOD;
						nb.l1MatMinLOD = restore.matMinLOD;
						l1Map.emplace(restore.key, newBucketId);
					}
				}
				if (newBucketId == MaterialBucketPool::kInvalidBucket) {
					ReleaseSlotLocked(slot);
					continue;
				}

				auto& nb = buckets[newBucketId];
				++nb.slotRefs;
				nb.clusterCount += st.clusterCount;

				st.isL2 = false;
				if (!st.l2Candidate) {
					st.l2Candidate = true;
					++l2CandidateSlots;
				}
				st.bucketId = newBucketId;
				st.l2Slices[0] = UINT32_MAX;
				st.l2Slices[1] = UINT32_MAX;
				st.l2Slices[2] = UINT32_MAX;
				st.record.slicesAndFlags[0] = 0u;
				st.record.slicesAndFlags[1] = 0u;
				st.record.slicesAndFlags[2] = 0u;
				st.record.slicesAndFlags[3] &= ~kMatFlagUseTexArray;
				cpuRecords[slot] = st.record;
				cpuSlotToBucket[slot] = newBucketId;
				if (st.leafBoundIdx < leafBounds.size())
					leafBounds[st.leafBoundIdx].bucketId = newBucketId;
				++demoted;
			}

			for (std::uint32_t bid = 0u; bid < static_cast<std::uint32_t>(buckets.size()); ++bid) {
				if (buckets[bid].active && buckets[bid].isL2) {
					buckets[bid] = {};
					freeBuckets.push_back(bid);
				}
			}
			l2Map.clear();
			l2RestoreMap.clear();
			texArrays.clear();
			fallbackWhiteMatArray.reset();
			l2BytesUsed = 0u;
			l2PromotedSlots = 0u;
			bucketsDirty = true;
			recordsDirty = true;
			lutDirty = true;
			lastL2EvictTime = std::chrono::steady_clock::now();

			L->info("MaterialBucketPool: evicted {:.1f} MiB L2 Texture2DArrays back to zero-copy L1 ({} slots demoted; DXGI VRAM {}/{} MiB).",
				freedMiB, demoted, vramUsageBytes >> 20, vramBudgetBytes >> 20);
		}

		[[nodiscard]] bool CanAllocateL2Bytes(std::uint64_t a_addBytes) const noexcept
		{
			if (!texArrayEnabled || l2AutoDisabledForVram || texArrayBudgetMiB == 0u || !device)
				return false;
			const std::uint64_t capBytes = static_cast<std::uint64_t>(std::min(texArrayBudgetMiB, 512u)) * 1024ull * 1024ull;
			if (l2BytesUsed + a_addBytes > capBytes)
				return false;
			if (vramBudgetBytes > kVramSafetyHeadroomBytes &&
				vramUsageBytes + a_addBytes + kVramSafetyHeadroomBytes > vramBudgetBytes) {
				return false;
			}
			return true;
		}

		[[nodiscard]] SharedTextureArray* GetOrCreateFallbackMatArray()
		{
			if (fallbackWhiteMatArray)
				return fallbackWhiteMatArray.get();
			if (!device)
				return nullptr;
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = 4u;
			desc.Height = 4u;
			desc.MipLevels = 1u;
			desc.ArraySize = 1u;
			desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			desc.SampleDesc.Count = 1u;
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			constexpr std::array<std::uint32_t, 16> whitePixels{
				0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
				0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
				0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
				0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu
			};
			D3D11_SUBRESOURCE_DATA initData{ whitePixels.data(), 4u * 4u, 0u };
			auto arr = std::make_unique<SharedTextureArray>();
			arr->spec = { 0u, 0u, 0u, 0u };
			if (FAILED(device->CreateTexture2D(&desc, &initData, arr->texture.put())))
				return nullptr;
			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = desc.Format;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			srvDesc.Texture2DArray.MostDetailedMip = 0u;
			srvDesc.Texture2DArray.MipLevels = 1u;
			srvDesc.Texture2DArray.FirstArraySlice = 0u;
			srvDesc.Texture2DArray.ArraySize = 1u;
			if (FAILED(device->CreateShaderResourceView(arr->texture.get(), &srvDesc, arr->srv.put())))
				return nullptr;
			render::annotation::SetName(arr->texture.get(), "SceneEngine/TexArray_FallbackWhiteMat");
			arr->capacitySlices = 1u;
			arr->bytesAllocated = 64u;
			fallbackWhiteMatArray = std::move(arr);
			return fallbackWhiteMatArray.get();
		}

		[[nodiscard]] SharedTextureArray* GetOrCreateTextureArray(const TexSpec& a_spec)
		{
			if (auto it = texArrays.find(a_spec); it != texArrays.end())
				return it->second.get();
			if (!device)
				return nullptr;
			const auto fmt = static_cast<DXGI_FORMAT>(a_spec.format);
			const std::uint64_t sliceBytes = ComputeMipChainBytes(a_spec.width, a_spec.height, a_spec.mips, fmt);
			if (sliceBytes == 0u)
				return nullptr;
			const std::uint32_t capSlices = SlicesForSpec(a_spec.width, a_spec.height);
			const std::uint64_t arrayBytes = sliceBytes * capSlices;
			if (!CanAllocateL2Bytes(arrayBytes))
				return nullptr;

			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = a_spec.width;
			desc.Height = a_spec.height;
			desc.MipLevels = a_spec.mips;
			desc.ArraySize = capSlices;
			desc.Format = fmt;
			desc.SampleDesc.Count = 1u;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

			auto arr = std::make_unique<SharedTextureArray>();
			arr->spec = a_spec;
			if (FAILED(device->CreateTexture2D(&desc, nullptr, arr->texture.put())))
				return nullptr;

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = fmt;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			srvDesc.Texture2DArray.MostDetailedMip = 0u;
			srvDesc.Texture2DArray.MipLevels = a_spec.mips;
			srvDesc.Texture2DArray.FirstArraySlice = 0u;
			srvDesc.Texture2DArray.ArraySize = capSlices;
			if (FAILED(device->CreateShaderResourceView(arr->texture.get(), &srvDesc, arr->srv.put())))
				return nullptr;

			render::annotation::SetName(arr->texture.get(), std::format("SceneEngine/TexArray_{}x{}_f{}", a_spec.width, a_spec.height, a_spec.format));
			arr->capacitySlices = capSlices;
			arr->bytesAllocated = arrayBytes;
			arr->sliceOwner.resize(capSlices);
			arr->sliceRefs.resize(capSlices, 0u);
			arr->freeSlices.reserve(capSlices);
			for (std::uint32_t s = capSlices; s-- > 0u;)
				arr->freeSlices.push_back(s);

			l2BytesUsed += arrayBytes;
			auto* ptr = arr.get();
			texArrays.emplace(a_spec, std::move(arr));
			L->info("MaterialBucketPool: allocated L2 Texture2DArray {}x{} mips={} fmt={} ({} slices, {:.1f} MiB; total L2 {:.1f} MiB)",
				a_spec.width, a_spec.height, a_spec.mips, a_spec.format, capSlices,
				static_cast<double>(arrayBytes) / (1024.0 * 1024.0),
				static_cast<double>(l2BytesUsed) / (1024.0 * 1024.0));
			return ptr;
		}

		[[nodiscard]] std::uint32_t AcquireSlice(SharedTextureArray& a_arr, ID3D11Texture2D* a_srcTex)
		{
			if (!a_srcTex)
				return UINT32_MAX;
			if (auto it = a_arr.texToSlice.find(a_srcTex); it != a_arr.texToSlice.end()) {
				++a_arr.sliceRefs[it->second];
				return it->second;
			}
			if (a_arr.freeSlices.empty())
				return UINT32_MAX;
			const std::uint32_t slice = a_arr.freeSlices.back();
			a_arr.freeSlices.pop_back();
			a_arr.texToSlice.emplace(a_srcTex, slice);
			a_arr.sliceOwner[slice].copy_from(a_srcTex);
			a_arr.sliceRefs[slice] = 1u;

			PendingSliceCopy copy{};
			copy.dstArray = a_arr.texture;
			copy.dstSlice = slice;
			copy.mipCount = a_arr.spec.mips;
			copy.srcTex.copy_from(a_srcTex);
			pendingCopies.push_back(std::move(copy));
			return slice;
		}

		void ReleaseSlice(SharedTextureArray* a_arr, std::uint32_t a_slice) noexcept
		{
			if (!a_arr || a_arr == fallbackWhiteMatArray.get() || a_slice >= a_arr->capacitySlices || a_arr->sliceRefs[a_slice] == 0u)
				return;
			if (--a_arr->sliceRefs[a_slice] == 0u) {
				if (auto* owner = a_arr->sliceOwner[a_slice].get()) {
					a_arr->texToSlice.erase(owner);
					a_arr->sliceOwner[a_slice] = nullptr;
				}
				a_arr->freeSlices.push_back(a_slice);
			}
		}

		[[nodiscard]] std::uint32_t AllocateBucketId()
		{
			if (!freeBuckets.empty()) {
				const auto id = freeBuckets.back();
				freeBuckets.pop_back();
				return id;
			}
			if (buckets.size() >= MaterialBucketPool::kMaxBuckets)
				return MaterialBucketPool::kInvalidBucket;
			const auto id = static_cast<std::uint32_t>(buckets.size());
			buckets.emplace_back();
			return id;
		}

		void RemoveLeafBound(SlotState& a_st) noexcept
		{
			const std::uint32_t idx = a_st.leafBoundIdx;
			if (idx == UINT32_MAX || idx >= leafBounds.size()) {
				a_st.leafBoundIdx = UINT32_MAX;
				return;
			}
			const std::uint32_t lastIdx = static_cast<std::uint32_t>(leafBounds.size() - 1u);
			if (idx != lastIdx) {
				const auto moved = leafBounds[lastIdx];
				leafBounds[idx] = moved;
				if (moved.slot < slots.size())
					slots[moved.slot].leafBoundIdx = idx;
			}
			leafBounds.pop_back();
			a_st.leafBoundIdx = UINT32_MAX;
		}

		void ReleaseSlotLocked(std::uint32_t a_slot)
		{
			if (a_slot >= slots.size() || !slots[a_slot].active)
				return;
			auto& st = slots[a_slot];
			RemoveLeafBound(st);
			if (st.bucketId < buckets.size() && buckets[st.bucketId].active) {
				auto& b = buckets[st.bucketId];
				if (st.isL2) {
					ReleaseSlice(b.l2AlbedoArr, st.l2Slices[0]);
					ReleaseSlice(b.l2NormalArr, st.l2Slices[1]);
					ReleaseSlice(b.l2MatArr, st.l2Slices[2]);
					if (l2PromotedSlots > 0u)
						--l2PromotedSlots;
				} else if (st.l2Candidate && l2CandidateSlots > 0u) {
					--l2CandidateSlots;
				}
				b.clusterCount = (b.clusterCount >= st.clusterCount) ? (b.clusterCount - st.clusterCount) : 0u;
				if (b.slotRefs > 0u && --b.slotRefs == 0u) {
					if (b.isL2)
						l2Map.erase(b.l2Key);
					else
						l1Map.erase(b.l1Key);
					b = {};
					freeBuckets.push_back(st.bucketId);
				}
				bucketsDirty = true;
			}
			st = {};
			l2RestoreMap.erase(a_slot);
			if (a_slot < cpuSlotToBucket.size()) {
				cpuSlotToBucket[a_slot] = MaterialBucketPool::kInvalidBucket;
				lutDirty = true;
			}
			if (activeSlotCount > 0u)
				--activeSlotCount;
		}

		[[nodiscard]] static bool ExtractTexSpec(const RE::BSGraphics::Texture* a_tex, TexSpec& a_out) noexcept
		{
			if (!a_tex || !a_tex->texture || !a_tex->srView || a_tex->minLOD != 0u)
				return false;
			const auto& h = a_tex->header;
			if (h.width < 128u || h.height < 128u || h.width > kMaxL2TexDim || h.height > kMaxL2TexDim || h.mipCount == 0u)
				return false;

			// Never trust BSGraphics::Texture::header alone: BSTextureStreamer allocates smaller partially-streamed
			// D3D11 textures while leaving header at full resolution, which would cause CopySubresourceRegion to
			// copy a half/quarter-res source into the top-left corner and leave the remaining quadrants black.
			D3D11_TEXTURE2D_DESC d3dDesc{};
			reinterpret_cast<ID3D11Texture2D*>(a_tex->texture)->GetDesc(&d3dDesc);
			if (d3dDesc.ArraySize != 1u || d3dDesc.SampleDesc.Count != 1u ||
				d3dDesc.Width != h.width || d3dDesc.Height != h.height || d3dDesc.MipLevels != h.mipCount) {
				return false;
			}

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			reinterpret_cast<ID3D11ShaderResourceView*>(a_tex->srView)->GetDesc(&srvDesc);
			if (srvDesc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
				srvDesc.Texture2D.MostDetailedMip != 0u ||
				(srvDesc.Texture2D.MipLevels != UINT32_MAX && srvDesc.Texture2D.MipLevels != d3dDesc.MipLevels)) {
				return false;
			}

			const auto fmt = srvDesc.Format;
			if (!IsArrayCopyableFormat(fmt) || static_cast<std::uint32_t>(fmt) > 255u)
				return false;
			a_out = { static_cast<std::uint16_t>(d3dDesc.Width), static_cast<std::uint16_t>(d3dDesc.Height),
				static_cast<std::uint8_t>(d3dDesc.MipLevels), static_cast<std::uint8_t>(fmt) };
			return true;
		}
	};

	void MaterialBucketPool::Initialize(IDXGIAdapter* a_adapter, ID3D11Device* a_device)
	{
		if (!_impl)
			_impl = new Impl();
		_impl->device = a_device;
		_impl->adapter3 = nullptr;
		if (a_adapter) {
			a_adapter->QueryInterface(IID_PPV_ARGS(_impl->adapter3.put()));
		}
		_impl->PollVramBudget(/*a_force=*/true);
	}

	void MaterialBucketPool::ReleaseGpuResources() noexcept
	{
		if (!_impl)
			return;
		_impl->gpuRecords.reset();
		_impl->gpuRecordCap = 0;
		_impl->gpuSlotToBucket.reset();
		_impl->gpuLutCap = 0;
		_impl->pendingCopies.clear();
		_impl->texArrays.clear();
		_impl->fallbackWhiteMatArray.reset();
		_impl->l2BytesUsed = 0;
		_impl->l2PromotedSlots = 0;
		_impl->l2CandidateSlots = 0;
		_impl->lazyPromoteCursor = 0;
		_impl->l2Map.clear();
		_impl->l2RestoreMap.clear();
		_impl->l1Map.clear();
		_impl->buckets.clear();
		_impl->freeBuckets.clear();
		_impl->slots.clear();
		_impl->cpuRecords.clear();
		_impl->cpuSlotToBucket.clear();
		_impl->leafBounds.clear();
		_impl->groupedLeafBounds.clear();
		_impl->activeBucketDescs.clear();
		_impl->activeSlotCount = 0;
		_impl->bucketsDirty = true;
		_impl->recordsDirty = false;
		_impl->lutDirty = false;
	}

	void MaterialBucketPool::SetTextureArrayConfig(bool a_enabled, std::uint32_t a_budgetMiB) noexcept
	{
		if (!_impl)
			return;
		const std::uint32_t clamped = std::clamp(a_budgetMiB, 0u, 512u);
		const bool wasEnabled = _impl->texArrayEnabled;
		_impl->texArrayEnabled = a_enabled;
		_impl->texArrayBudgetMiB = clamped;
		if (wasEnabled && (!a_enabled || clamped == 0u) && _impl->l2BytesUsed > 0u) {
			_impl->DemoteAllL2ToL1();
		}
	}

	bool MaterialBucketPool::OnSlotUpsert(const engine::StaticSlotNotification& a_info)
	{
		if (!_impl || !a_info.geometry || a_info.indexCount == 0u)
			return false;

		auto& impl = *_impl;
		impl.ReleaseSlotLocked(a_info.slot);

		const auto* geom = a_info.geometry;
		const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(engine::walk::ShaderOf(*geom));
		if (!lighting || !lighting->material)
			return false;
		auto* mat = static_cast<RE::BSLightingShaderMaterialBase*>(lighting->material);
		auto* diffNiTex = mat->diffuseTexture.get();
		auto* normNiTex = mat->normalTexture.get();
		const auto* diffTex = diffNiTex ? diffNiTex->rendererTexture : nullptr;
		const auto* normTex = normNiTex ? normNiTex->rendererTexture : nullptr;
		if (!diffTex || !diffTex->srView || !normTex || !normTex->srView)
			return false;

		auto* specNiTex = mat->smoothnessSpecMaskTexture.get();
		const auto* specTex = specNiTex ? specNiTex->rendererTexture : nullptr;
		if (specTex && !specTex->srView)
			specTex = nullptr;
		// Fall back to engine default white/neutral texture if no material map is bound.
		RE::NiTexture* boundMatNiTex = specTex ? specNiTex : nullptr;
		const RE::BSGraphics::Texture* boundMatTex = specTex;
		if (!boundMatTex) {
			if (const auto* gs = engine::GetGraphicsState(); gs && gs->defaultTextureWhite && gs->defaultTextureWhite->rendererTexture) {
				boundMatNiTex = gs->defaultTextureWhite.get();
				boundMatTex = gs->defaultTextureWhite->rendererTexture;
			} else {
				boundMatNiTex = diffNiTex;
				boundMatTex = diffTex;
			}
		}

		using SF = RE::BSShaderProperty::EShaderPropertyFlag;
		const auto feat = mat->GetFeature();
		const bool isGlow = (feat == RE::BSShaderMaterial::Feature::kGlowmap) && lighting->flags.any(SF::kGlowMap);
		RE::NiTexture* glowNiTex = nullptr;
		const RE::BSGraphics::Texture* glowTex = nullptr;
		if (isGlow) {
			const auto* glowMat = static_cast<const RE::BSLightingShaderMaterialGlowmap*>(mat);
			glowNiTex = glowMat->glowTexture.get();
			glowTex = (glowNiTex && glowNiTex->rendererTexture) ? glowNiTex->rendererTexture : nullptr;
			if (!glowTex || !glowTex->srView)
				return false;
		}
		const bool isGradient = lighting->flags.any(SF::kGrayscaleToPaletteColor) && lighting->flags.none(SF::kGrayscaleToPaletteAlpha);
		RE::NiTexture* gradientNiTex = nullptr;
		const RE::BSGraphics::Texture* gradientTex = nullptr;
		if (isGradient) {
			gradientNiTex = mat->lookupTexture.get();
			gradientTex = (gradientNiTex && gradientNiTex->rendererTexture) ? gradientNiTex->rendererTexture : nullptr;
			if (!gradientTex || !gradientTex->srView)
				return false;
		}

		const bool isMerge = (a_info.flags & engine::kStaticFlagMergeInstanced) != 0u;
		const bool isAlphaTest = (a_info.flags & engine::kStaticFlagAlphaTest) != 0u;
		const bool isTwoSided = (a_info.flags & engine::kStaticFlagTwoSided) != 0u;

		// Vertex attribute offsets (plain BSTriShape vs BSMergeInstancedTriShape).
		std::uint32_t normOff = 0u, binormOff = 0u, uvOff = 0u, colOff = 0u;
		bool hasVC = false;
		bool hasVAlpha = false;
		using V = RE::BSGraphics::Vertex;
		if (isMerge) {
			const auto* merged = const_cast<RE::BSGeometry*>(geom)->IsBSMergeInstancedTriShape();
			if (!merged)
				return false;
			normOff = merged->vsAttributeOffsets[0];
			binormOff = merged->vsAttributeOffsets[1];
			uvOff = merged->vsAttributeOffsets[2];
			colOff = merged->vsAttributeOffsets[3];
			hasVC = geom->vertexDesc.HasFlag(V::VF_COLORS) && lighting->flags.any(SF::kVertexColors) && (colOff < merged->vertexStride);
			hasVAlpha = hasVC && lighting->flags.any(SF::kVertexAlpha);
		} else {
			const auto* tri = static_cast<const RE::BSGraphics::TriShape*>(geom->rendererData);
			if (!tri)
				return false;
			const auto& vd = tri->vertexDesc;
			normOff = vd.GetAttributeOffset(V::VA_NORMAL);
			binormOff = vd.GetAttributeOffset(V::VA_BINORMAL);
			uvOff = vd.GetAttributeOffset(V::VA_TEXCOORD0);
			colOff = vd.GetAttributeOffset(V::VA_COLOR);
			hasVC = vd.HasFlag(V::VF_COLORS) && lighting->flags.any(SF::kVertexColors);
			hasVAlpha = hasVC && lighting->flags.any(SF::kVertexAlpha);
		}

		// Unified PBR lane code via shared PbrMaterialRegistry::ClassifyProperty (single source of truth).
		const float pbrLaneCode = vanilla_pbr::PbrMaterialRegistry::ClassifyProperty(*lighting);
		const bool parallaxEligible = (specNiTex != nullptr) && HasAlphaChannelFormat(engine::GetTextureFormat(specNiTex));
		bool hasEnv = (feat == RE::BSShaderMaterial::Feature::kEnvmap) && lighting->flags.any(SF::kEnvMap);
		float envScale = 0.0f;
		if (hasEnv) {
			const auto* envMat = static_cast<const RE::BSLightingShaderMaterialEnvmap*>(mat);
			if (envMat->envTexture) {
				envScale = (std::max)(envMat->envMapScale, 0.0f);
			} else {
				hasEnv = false;
			}
		}

		// Alpha test reference matching OccluderBatch / DFPrepass.
		float alphaRef = 0.5f;
		if (isAlphaTest) {
			if (const auto* ap = geom->GetAlphaProperty()) {
				const auto thresh = static_cast<std::uint8_t>(ap->alphaTestRef);
				alphaRef = static_cast<float>(thresh) * kRefScale + kRefBias;
				if (thresh == 4u)
					alphaRef += kRefScale;
			}
		}

		// Emissive RGB * scale.
		const bool hasOwnEmit = lighting->flags.any(SF::kOwnEmit);
		float emitR = 0.0f, emitG = 0.0f, emitB = 0.0f;
		if (isGlow || hasOwnEmit) {
			const float scale = (std::max)(lighting->emitColorScale, 0.0f);
			if (lighting->emitColor) {
				emitR = lighting->emitColor->r * scale;
				emitG = lighting->emitColor->g * scale;
				emitB = lighting->emitColor->b * scale;
			} else {
				emitR = emitG = emitB = scale;
			}
		}

		std::uint32_t matFlags = kMatFlagNone;
		if (hasVC)
			matFlags |= kMatFlagHasVertexColor;
		if (isAlphaTest)
			matFlags |= kMatFlagAlphaTest;
		if (hasVAlpha)
			matFlags |= kMatFlagVertexAlpha;
		if (hasEnv)
			matFlags |= kMatFlagHasEnvmap;
		if (isGlow)
			matFlags |= kMatFlagHasGlowMap;
		if (specTex != nullptr)
			matFlags |= kMatFlagHasMaterialTex;
		if (parallaxEligible)
			matFlags |= kMatFlagParallaxEligible;
		if (isTwoSided)
			matFlags |= kMatFlagTwoSided;
		if (isMerge)
			matFlags |= kMatFlagMergeInstanced;
		if (hasOwnEmit)
			matFlags |= kMatFlagHasOwnEmit;
		if (isGradient)
			matFlags |= kMatFlagGradientRemap;

		// Phase FL2-1: Match Foliage.cpp ClassifyFoliageDraw for static non-TREE_ANIM two-sided alpha-tested
		// foliage (hedges, shrubs, vines) so they receive unified kMaterialClassFoliage (253) optics & transmission.
		const bool isStaticFoliage =
			isAlphaTest && isTwoSided && !isGlow && !isGradient &&
			(mat->subSurfaceLightRolloff > 0.01f || mat->backLightPower > 0.01f);
		if (isStaticFoliage) {
			matFlags |= kMatFlagFoliage;
			if (specNiTex != nullptr) {
				const DXGI_FORMAT sFmt = engine::GetTextureFormat(specNiTex);
				if (sFmt == DXGI_FORMAT_BC7_UNORM || sFmt == DXGI_FORMAT_BC7_UNORM_SRGB ||
					sFmt == DXGI_FORMAT_R8G8B8A8_UNORM || sFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
					sFmt == DXGI_FORMAT_B8G8R8A8_UNORM || sFmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
					matFlags |= kMatFlagFoliageLeafMask;
				}
			}
		}

		const std::uint32_t clusterCount =
			(a_info.indexCount + engine::ClusterGeometryPool::kIndicesPerCluster - 1u) /
			engine::ClusterGeometryPool::kIndicesPerCluster;

		// Try L2 Texture2DArray Hot-Pool promotion for non-glow, non-gradient, non-parallax, WRAP-addressed fully streamed textures.
		std::uint32_t bucketId = kInvalidBucket;
		bool promotedL2 = false;
		std::uint32_t l2Slices[3]{ UINT32_MAX, UINT32_MAX, UINT32_MAX };

		const bool l2Eligible =
			impl.texArrayEnabled && !impl.l2AutoDisabledForVram && impl.texArrayBudgetMiB > 0u &&
			!isGlow && !isGradient && !parallaxEligible &&
			mat->textureClampMode == RE::BSGraphics::TextureAddressMode::kWrap_S_Wrap_T;

		if (l2Eligible) {
			TexSpec dSpec{}, nSpec{}, mSpec{};
			const bool hasRealMatTex = (specTex != nullptr);
			const bool specsOk =
				Impl::ExtractTexSpec(diffTex, dSpec) &&
				Impl::ExtractTexSpec(normTex, nSpec) &&
				(!hasRealMatTex || Impl::ExtractTexSpec(specTex, mSpec));
			if (specsOk) {
				auto* dArr = impl.GetOrCreateTextureArray(dSpec);
				auto* nArr = dArr ? impl.GetOrCreateTextureArray(nSpec) : nullptr;
				auto* mArr = nArr ? (hasRealMatTex ? impl.GetOrCreateTextureArray(mSpec) : impl.GetOrCreateFallbackMatArray()) : nullptr;
				if (dArr && nArr && mArr) {
					const auto ds = impl.AcquireSlice(*dArr, reinterpret_cast<ID3D11Texture2D*>(diffTex->texture));
					const auto ns = (ds != UINT32_MAX) ? impl.AcquireSlice(*nArr, reinterpret_cast<ID3D11Texture2D*>(normTex->texture)) : UINT32_MAX;
					const auto ms = (ns != UINT32_MAX) ? (hasRealMatTex ? impl.AcquireSlice(*mArr, reinterpret_cast<ID3D11Texture2D*>(specTex->texture)) : 0u) : UINT32_MAX;
					if (ds != UINT32_MAX && ns != UINT32_MAX && ms != UINT32_MAX) {
						const L2MegaKey mkey{ dSpec, nSpec, mSpec, isMerge, isAlphaTest, isTwoSided };
						if (auto it = impl.l2Map.find(mkey); it != impl.l2Map.end()) {
							bucketId = it->second;
						} else {
							bucketId = impl.AllocateBucketId();
							if (bucketId != kInvalidBucket) {
								auto& b = impl.buckets[bucketId];
								b.active = true;
								b.isL2 = true;
								b.l2Key = mkey;
								b.l2AlbedoArr = dArr;
								b.l2NormalArr = nArr;
								b.l2MatArr = mArr;
								impl.l2Map.emplace(mkey, bucketId);
							}
						}
						if (bucketId != kInvalidBucket) {
							promotedL2 = true;
							l2Slices[0] = ds;
							l2Slices[1] = ns;
							l2Slices[2] = ms;
							matFlags |= kMatFlagUseTexArray;
							++impl.l2PromotedSlots;
						} else {
							impl.ReleaseSlice(dArr, ds);
							impl.ReleaseSlice(nArr, ns);
							impl.ReleaseSlice(mArr, ms);
						}
					} else {
						if (ds != UINT32_MAX)
							impl.ReleaseSlice(dArr, ds);
						if (ns != UINT32_MAX)
							impl.ReleaseSlice(nArr, ns);
						if (ms != UINT32_MAX)
							impl.ReleaseSlice(mArr, ms);
					}
				}
			}
		}

		// L1 Zero-Copy MaterialKey bucket fallback (0 MiB texture copy; handles POM, glow, clamp, unusual dims, full L2).
		if (bucketId == kInvalidBucket) {
			auto* diffSrv = reinterpret_cast<ID3D11ShaderResourceView*>(diffTex->srView);
			auto* normSrv = reinterpret_cast<ID3D11ShaderResourceView*>(normTex->srView);
			auto* matSrv = boundMatTex ? reinterpret_cast<ID3D11ShaderResourceView*>(boundMatTex->srView) : nullptr;
			auto* glowSrv = glowTex ? reinterpret_cast<ID3D11ShaderResourceView*>(glowTex->srView) : nullptr;
			auto* gradSrv = gradientTex ? reinterpret_cast<ID3D11ShaderResourceView*>(gradientTex->srView) : nullptr;
			if (!diffSrv || !normSrv || !matSrv)
				return false;
			const L1BucketKey key{
				.albedo = diffNiTex,
				.normal = normNiTex,
				.material = boundMatNiTex,
				.glow = glowNiTex,
				.gradient = gradientNiTex,
				.address = mat->textureClampMode,
				.merge = isMerge,
				.alphaTest = isAlphaTest,
				.twoSided = isTwoSided
			};
			if (auto it = impl.l1Map.find(key); it != impl.l1Map.end()) {
				bucketId = it->second;
			} else {
				bucketId = impl.AllocateBucketId();
				if (bucketId == kInvalidBucket)
					return false;
				auto& b = impl.buckets[bucketId];
				b.active = true;
				b.isL2 = false;
				b.l1Key = key;
				b.l1AlbedoTex.reset(diffNiTex);
				b.l1NormalTex.reset(normNiTex);
				b.l1MatTex.reset(boundMatNiTex);
				b.l1GlowTex.reset(glowNiTex);
				b.l1GradientTex.reset(gradientNiTex);
				b.l1AlbedoSRV.copy_from(diffSrv);
				b.l1NormalSRV.copy_from(normSrv);
				b.l1MatSRV.copy_from(matSrv);
				b.l1GlowSRV.copy_from(glowSrv);
				b.l1GradientSRV.copy_from(gradSrv);
				b.l1AlbedoMinLOD = diffTex->minLOD;
				b.l1NormalMinLOD = normTex->minLOD;
				b.l1MatMinLOD = boundMatTex->minLOD;
				b.l1GlowMinLOD = glowTex ? glowTex->minLOD : static_cast<std::uint8_t>(0u);
				b.l1GradientMinLOD = gradientTex ? gradientTex->minLOD : static_cast<std::uint8_t>(0u);
				impl.l1Map.emplace(key, bucketId);
			}
		}

		auto& bucket = impl.buckets[bucketId];
		++bucket.slotRefs;
		bucket.clusterCount += clusterCount;
		impl.bucketsDirty = true;

		GBufferSlotRecord rec{};
		rec.uvTransform[0] = mat->texCoordOffset[0].x;
		rec.uvTransform[1] = mat->texCoordOffset[0].y;
		rec.uvTransform[2] = mat->texCoordScale[0].x;
		rec.uvTransform[3] = mat->texCoordScale[0].y;
		rec.specParams[0] = mat->smoothness;
		rec.specParams[1] = lighting->flags.any(SF::kSpecular) ? mat->specularColorScale : 0.0f;
		rec.specParams[2] = mat->subSurfaceLightRolloff;
		rec.specParams[3] = envScale;
		rec.emitAndAlpha[0] = emitR;
		rec.emitAndAlpha[1] = emitG;
		rec.emitAndAlpha[2] = emitB;
		rec.emitAndAlpha[3] = alphaRef;
		rec.wetnessAndPbr[0] = mat->wetnessControl_SpecScale;
		rec.wetnessAndPbr[1] = mat->wetnessControl_SpecPowerScale;
		rec.wetnessAndPbr[2] = pbrLaneCode;
		rec.wetnessAndPbr[3] = mat->wetnessControl_SpecMin;
		rec.paletteParams[0] = mat->lookupScale;
		rec.attrOffsets[0] = normOff;
		rec.attrOffsets[1] = binormOff;
		rec.attrOffsets[2] = uvOff;
		rec.attrOffsets[3] = colOff;
		rec.slicesAndFlags[0] = promotedL2 ? l2Slices[0] : 0u;
		rec.slicesAndFlags[1] = promotedL2 ? l2Slices[1] : 0u;
		rec.slicesAndFlags[2] = promotedL2 ? l2Slices[2] : 0u;
		rec.slicesAndFlags[3] = matFlags;

		if (a_info.slot >= impl.slots.size()) {
			const std::size_t newSize = static_cast<std::size_t>(a_info.slot) + 1u;
			impl.slots.resize(newSize);
			impl.cpuRecords.resize(newSize);
			impl.cpuSlotToBucket.resize(newSize, kInvalidBucket);
		}
		auto& slotSt = impl.slots[a_info.slot];
		slotSt.active = true;
		slotSt.isL2 = promotedL2;
		slotSt.l2Candidate = l2Eligible && !promotedL2;
		slotSt.hasMaterialTex = (specTex != nullptr);
		if (promotedL2) {
			L1RestoreInfo restore{};
			restore.key = {
				.albedo = diffNiTex,
				.normal = normNiTex,
				.material = boundMatNiTex,
				.glow = nullptr,
				.gradient = nullptr,
				.address = mat->textureClampMode,
				.merge = isMerge,
				.alphaTest = isAlphaTest,
				.twoSided = isTwoSided
			};
			restore.albedoTex.reset(diffNiTex);
			restore.normalTex.reset(normNiTex);
			restore.matTex.reset(boundMatNiTex);
			restore.albedoSRV.copy_from(reinterpret_cast<ID3D11ShaderResourceView*>(diffTex->srView));
			restore.normalSRV.copy_from(reinterpret_cast<ID3D11ShaderResourceView*>(normTex->srView));
			restore.matSRV.copy_from(reinterpret_cast<ID3D11ShaderResourceView*>(boundMatTex->srView));
			restore.albedoMinLOD = diffTex->minLOD;
			restore.normalMinLOD = normTex->minLOD;
			restore.matMinLOD = boundMatTex->minLOD;
			impl.l2RestoreMap[a_info.slot] = std::move(restore);
		}
		if (slotSt.l2Candidate)
			++impl.l2CandidateSlots;
		slotSt.bucketId = bucketId;
		slotSt.clusterCount = clusterCount;
		slotSt.l2Slices[0] = l2Slices[0];
		slotSt.l2Slices[1] = l2Slices[1];
		slotSt.l2Slices[2] = l2Slices[2];
		slotSt.record = rec;
		slotSt.leafBoundIdx = static_cast<std::uint32_t>(impl.leafBounds.size());
		impl.leafBounds.push_back({ a_info.slot, bucketId, a_info.worldBound });

		impl.cpuRecords[a_info.slot] = rec;
		impl.cpuSlotToBucket[a_info.slot] = bucketId;
		impl.recordsDirty = true;
		impl.lutDirty = true;
		++impl.activeSlotCount;
		return true;
	}

	void MaterialBucketPool::OnSlotRelease(std::uint32_t a_slot)
	{
		if (_impl)
			_impl->ReleaseSlotLocked(a_slot);
	}

	void MaterialBucketPool::OnSceneClear()
	{
		if (!_impl)
			return;
		auto& impl = *_impl;
		for (auto& [spec, arr] : impl.texArrays) {
			arr->texToSlice.clear();
			for (auto& o : arr->sliceOwner)
				o = nullptr;
			std::ranges::fill(arr->sliceRefs, 0u);
			arr->freeSlices.clear();
			for (std::uint32_t s = arr->capacitySlices; s-- > 0u;)
				arr->freeSlices.push_back(s);
		}
		impl.pendingCopies.clear();
		impl.slots.clear();
		impl.cpuRecords.clear();
		impl.cpuSlotToBucket.clear();
		impl.leafBounds.clear();
		impl.groupedLeafBounds.clear();
		impl.buckets.clear();
		impl.freeBuckets.clear();
		impl.l1Map.clear();
		impl.l2Map.clear();
		impl.l2RestoreMap.clear();
		impl.activeBucketDescs.clear();
		impl.activeSlotCount = 0;
		impl.l2PromotedSlots = 0;
		impl.l2CandidateSlots = 0;
		impl.lazyPromoteCursor = 0;
		impl.bucketsDirty = true;
		impl.recordsDirty = false;
		impl.lutDirty = false;
	}

	bool MaterialBucketPool::Flush(ID3D11DeviceContext* a_context)
	{
		if (!_impl || !a_context || _impl->activeSlotCount == 0u)
			return false;

		auto& impl = *_impl;
		impl.PollVramBudget(/*a_force=*/false);
		if (impl.l2NeedsEvict) {
			impl.DemoteAllL2ToL1();
		}

		// Phase G6-1: Lazy post-streaming L1 -> L2 promotion. Textures initially registered while
		// BSTextureStreamer had minLOD > 0 or partial mips automatically promote into L2 Texture2DArray
		// buckets once full mip-0 finishes streaming, collapsing hundreds of L1 draws into a handful of L2 draws.
		if (impl.l2CandidateSlots > 0u && impl.texArrayEnabled && !impl.l2AutoDisabledForVram &&
			impl.texArrayBudgetMiB > 0u && (++impl.flushFrameCounter % kLazyPromoteFrameInterval) == 0u &&
			!impl.slots.empty()) {
			const std::size_t nSlots = impl.slots.size();
			std::uint32_t scanned = 0u;
			while (scanned < kLazyPromoteSlotsPerTick && scanned < nSlots && impl.l2CandidateSlots > 0u) {
				const std::uint32_t slot = impl.lazyPromoteCursor % static_cast<std::uint32_t>(nSlots);
				++impl.lazyPromoteCursor;
				++scanned;

				auto& st = impl.slots[slot];
				if (!st.active || st.isL2 || !st.l2Candidate || st.bucketId >= impl.buckets.size())
					continue;
				auto& oldBucket = impl.buckets[st.bucketId];
				if (!oldBucket.active || oldBucket.isL2 || oldBucket.l2IneligiblePermanent) {
					st.l2Candidate = false;
					if (impl.l2CandidateSlots > 0u)
						--impl.l2CandidateSlots;
					continue;
				}
				if (oldBucket.l2LastFailTick == impl.flushFrameCounter)
					continue;
				const auto* diffTex = oldBucket.l1AlbedoTex ? oldBucket.l1AlbedoTex->rendererTexture : nullptr;
				const auto* normTex = oldBucket.l1NormalTex ? oldBucket.l1NormalTex->rendererTexture : nullptr;
				const auto* specTex = (st.hasMaterialTex && oldBucket.l1MatTex) ? oldBucket.l1MatTex->rendererTexture : nullptr;
				if (!diffTex || !normTex || (st.hasMaterialTex && !specTex)) {
					oldBucket.l2LastFailTick = impl.flushFrameCounter;
					continue;
				}

				// Permanently drop > 1024px from candidate sweep so steady-state overhead is 0.
				if (diffTex->header.width > kMaxL2TexDim || diffTex->header.height > kMaxL2TexDim ||
					normTex->header.width > kMaxL2TexDim || normTex->header.height > kMaxL2TexDim ||
					(specTex && (specTex->header.width > kMaxL2TexDim || specTex->header.height > kMaxL2TexDim))) {
					oldBucket.l2IneligiblePermanent = true;
					st.l2Candidate = false;
					if (impl.l2CandidateSlots > 0u)
						--impl.l2CandidateSlots;
					continue;
				}

				TexSpec dSpec{}, nSpec{}, mSpec{};
				if (!Impl::ExtractTexSpec(diffTex, dSpec) || !Impl::ExtractTexSpec(normTex, nSpec) ||
					(st.hasMaterialTex && !Impl::ExtractTexSpec(specTex, mSpec))) {
					oldBucket.l2LastFailTick = impl.flushFrameCounter;
					continue;
				}

				auto* dArr = impl.GetOrCreateTextureArray(dSpec);
				auto* nArr = dArr ? impl.GetOrCreateTextureArray(nSpec) : nullptr;
				auto* mArr = nArr ? (st.hasMaterialTex ? impl.GetOrCreateTextureArray(mSpec) : impl.GetOrCreateFallbackMatArray()) : nullptr;
				if (!dArr || !nArr || !mArr) {
					oldBucket.l2LastFailTick = impl.flushFrameCounter;
					continue;
				}

				const auto ds = impl.AcquireSlice(*dArr, reinterpret_cast<ID3D11Texture2D*>(diffTex->texture));
				const auto ns = (ds != UINT32_MAX) ? impl.AcquireSlice(*nArr, reinterpret_cast<ID3D11Texture2D*>(normTex->texture)) : UINT32_MAX;
				const auto ms = (ns != UINT32_MAX) ? (st.hasMaterialTex ? impl.AcquireSlice(*mArr, reinterpret_cast<ID3D11Texture2D*>(specTex->texture)) : 0u) : UINT32_MAX;
				if (ds == UINT32_MAX || ns == UINT32_MAX || ms == UINT32_MAX) {
					if (ds != UINT32_MAX)
						impl.ReleaseSlice(dArr, ds);
					if (ns != UINT32_MAX)
						impl.ReleaseSlice(nArr, ns);
					if (ms != UINT32_MAX)
						impl.ReleaseSlice(mArr, ms);
					oldBucket.l2LastFailTick = impl.flushFrameCounter;
					continue;
				}

				const L2MegaKey mkey{ dSpec, nSpec, mSpec, oldBucket.l1Key.merge, oldBucket.l1Key.alphaTest, oldBucket.l1Key.twoSided };
				std::uint32_t newBucketId = kInvalidBucket;
				if (auto it = impl.l2Map.find(mkey); it != impl.l2Map.end()) {
					newBucketId = it->second;
				} else {
					newBucketId = impl.AllocateBucketId();
					if (newBucketId != kInvalidBucket) {
						auto& nb = impl.buckets[newBucketId];
						nb.active = true;
						nb.isL2 = true;
						nb.l2Key = mkey;
						nb.l2AlbedoArr = dArr;
						nb.l2NormalArr = nArr;
						nb.l2MatArr = mArr;
						impl.l2Map.emplace(mkey, newBucketId);
					}
				}
				if (newBucketId == kInvalidBucket) {
					impl.ReleaseSlice(dArr, ds);
					impl.ReleaseSlice(nArr, ns);
					impl.ReleaseSlice(mArr, ms);
					continue;
				}

				// Save L1 restore info before potentially releasing oldBucket so DemoteAllL2ToL1 can cleanly restore L1.
				const std::uint32_t oldBucketId = st.bucketId;
				auto& ob = impl.buckets[oldBucketId];
				{
					L1RestoreInfo restore{};
					restore.key = ob.l1Key;
					restore.albedoTex = ob.l1AlbedoTex;
					restore.normalTex = ob.l1NormalTex;
					restore.matTex = ob.l1MatTex;
					restore.albedoSRV = ob.l1AlbedoSRV;
					restore.normalSRV = ob.l1NormalSRV;
					restore.matSRV = ob.l1MatSRV;
					restore.albedoMinLOD = ob.l1AlbedoMinLOD;
					restore.normalMinLOD = ob.l1NormalMinLOD;
					restore.matMinLOD = ob.l1MatMinLOD;
					impl.l2RestoreMap[slot] = std::move(restore);
				}
				ob.clusterCount = (ob.clusterCount >= st.clusterCount) ? (ob.clusterCount - st.clusterCount) : 0u;
				if (ob.slotRefs > 0u && --ob.slotRefs == 0u) {
					impl.l1Map.erase(ob.l1Key);
					ob = {};
					impl.freeBuckets.push_back(oldBucketId);
				}

				auto& nb = impl.buckets[newBucketId];
				++nb.slotRefs;
				nb.clusterCount += st.clusterCount;

				st.isL2 = true;
				st.l2Candidate = false;
				if (impl.l2CandidateSlots > 0u)
					--impl.l2CandidateSlots;
				++impl.l2PromotedSlots;
				st.bucketId = newBucketId;
				st.l2Slices[0] = ds;
				st.l2Slices[1] = ns;
				st.l2Slices[2] = ms;
				st.record.slicesAndFlags[0] = ds;
				st.record.slicesAndFlags[1] = ns;
				st.record.slicesAndFlags[2] = ms;
				st.record.slicesAndFlags[3] |= kMatFlagUseTexArray;
				impl.cpuRecords[slot] = st.record;
				impl.cpuSlotToBucket[slot] = newBucketId;
				if (st.leafBoundIdx < impl.leafBounds.size())
					impl.leafBounds[st.leafBoundIdx].bucketId = newBucketId;

				impl.bucketsDirty = true;
				impl.recordsDirty = true;
				impl.lutDirty = true;
			}
		}

		// Flush pending L2 GPU-to-GPU mip copies via CopySubresourceRegion (zero CPU texture RAM).
		if (!impl.pendingCopies.empty()) {
			const render::annotation::ScopedEvent ev("SceneEngine::FlushTexArrays");
			for (const auto& cp : impl.pendingCopies) {
				if (!cp.dstArray || !cp.srcTex)
					continue;
				D3D11_TEXTURE2D_DESC dstD{}, srcD{};
				cp.dstArray->GetDesc(&dstD);
				cp.srcTex->GetDesc(&srcD);
				if (srcD.Width != dstD.Width || srcD.Height != dstD.Height || srcD.MipLevels < cp.mipCount)
					continue;
				for (std::uint32_t m = 0u; m < cp.mipCount; ++m) {
					const UINT dstSub = D3D11CalcSubresource(m, cp.dstSlice, cp.mipCount);
					a_context->CopySubresourceRegion(cp.dstArray.get(), dstSub, 0u, 0u, 0u, cp.srcTex.get(), m, nullptr);
				}
			}
			impl.pendingCopies.clear();
		}

		const auto slotCount = static_cast<std::uint32_t>(impl.cpuRecords.size());
		if (slotCount == 0u)
			return false;

		if (!impl.gpuRecords || impl.gpuRecordCap < slotCount) {
			const std::uint32_t cap = (std::max)(kMinSlotCapacity, std::bit_ceil(slotCount));
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = cap * sizeof(GBufferSlotRecord);
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = sizeof(GBufferSlotRecord);
			impl.gpuRecords = std::make_unique<buffer::StructuredBuffer>(desc, cap);
			impl.gpuRecords->CreateSRV();
			impl.gpuRecords->SetName("SceneEngine/GBufferSlotRecords");
			impl.gpuRecordCap = cap;
			impl.recordsDirty = true;
		}
		if (impl.recordsDirty) {
			const D3D11_BOX box{ 0u, 0u, 0u, slotCount * static_cast<UINT>(sizeof(GBufferSlotRecord)), 1u, 1u };
			a_context->UpdateSubresource(impl.gpuRecords->Resource(), 0u, &box, impl.cpuRecords.data(), 0u, 0u);
			impl.recordsDirty = false;
		}

		if (!impl.gpuSlotToBucket || impl.gpuLutCap < slotCount) {
			const std::uint32_t cap = (std::max)(kMinSlotCapacity, std::bit_ceil(slotCount));
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = cap * sizeof(std::uint32_t);
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = sizeof(std::uint32_t);
			impl.gpuSlotToBucket = std::make_unique<buffer::StructuredBuffer>(desc, cap);
			impl.gpuSlotToBucket->CreateSRV();
			impl.gpuSlotToBucket->SetName("SceneEngine/SlotToGBufferBucket");
			impl.gpuLutCap = cap;
			impl.lutDirty = true;
		}
		if (impl.lutDirty) {
			const D3D11_BOX box{ 0u, 0u, 0u, slotCount * static_cast<UINT>(sizeof(std::uint32_t)), 1u, 1u };
			a_context->UpdateSubresource(impl.gpuSlotToBucket->Resource(), 0u, &box, impl.cpuSlotToBucket.data(), 0u, 0u);
			impl.lutDirty = false;
		}

		if (impl.bucketsDirty) {
			// Compute per-bucket union AABB (fast coarse reject) AND group leaf bounds contiguously per bucket
			// so GBufferBatchPass rejects out-of-frustum buckets in 1 AABB test while testing exact leaf spheres
			// only for overlapping buckets (0 false-positive GPU draws, early-break on 1st visible leaf).
			struct BucketAabb
			{
				float minX = 1e30f, minY = 1e30f, minZ = 1e30f;
				float maxX = -1e30f, maxY = -1e30f, maxZ = -1e30f;
				std::uint32_t leafStart = 0u;
				std::uint32_t leafCount = 0u;
				bool valid = false;
			};
			const std::size_t bucketCount = impl.buckets.size();
			std::vector<BucketAabb> bucketAabbs(bucketCount);
			for (const auto& leaf : impl.leafBounds) {
				if (leaf.bucketId >= bucketCount)
					continue;
				const float r = (std::max)(leaf.bound.fRadius, 0.0f) * 1.02f + 4.0f;
				const float cx = leaf.bound.center.x;
				const float cy = leaf.bound.center.y;
				const float cz = leaf.bound.center.z;
				auto& a = bucketAabbs[leaf.bucketId];
				++a.leafCount;
				if (!a.valid) {
					a.minX = cx - r;
					a.minY = cy - r;
					a.minZ = cz - r;
					a.maxX = cx + r;
					a.maxY = cy + r;
					a.maxZ = cz + r;
					a.valid = true;
				} else {
					a.minX = (std::min)(a.minX, cx - r);
					a.minY = (std::min)(a.minY, cy - r);
					a.minZ = (std::min)(a.minZ, cz - r);
					a.maxX = (std::max)(a.maxX, cx + r);
					a.maxY = (std::max)(a.maxY, cy + r);
					a.maxZ = (std::max)(a.maxZ, cz + r);
				}
			}

			std::uint32_t totalGrouped = 0u;
			std::vector<std::uint32_t> writeCursor(bucketCount, 0u);
			for (std::size_t id = 0u; id < bucketCount; ++id) {
				bucketAabbs[id].leafStart = totalGrouped;
				writeCursor[id] = totalGrouped;
				totalGrouped += bucketAabbs[id].leafCount;
			}
			impl.groupedLeafBounds.resize(totalGrouped);
			for (const auto& leaf : impl.leafBounds) {
				if (leaf.bucketId < bucketCount) {
					impl.groupedLeafBounds[writeCursor[leaf.bucketId]++] = leaf.bound;
				}
			}

			impl.activeBucketDescs.clear();
			impl.activeBucketDescs.reserve(bucketCount);
			for (std::uint32_t id = 0u; id < static_cast<std::uint32_t>(bucketCount); ++id) {
				const auto& b = impl.buckets[id];
				if (!b.active || b.slotRefs == 0u || b.clusterCount == 0u)
					continue;
				GBufferBucketDrawDesc d{};
				d.bucketId = id;
				d.clusterCapacity = b.clusterCount;
				d.useTexArray = b.isL2;
				if (b.isL2) {
					d.mergeInstanced = b.l2Key.merge;
					d.alphaTest = b.l2Key.alphaTest;
					d.twoSided = b.l2Key.twoSided;
					d.hasGlowMap = false;
					d.hasGradientRemap = false;
					d.addressMode = RE::BSGraphics::TextureAddressMode::kWrap_S_Wrap_T;
					d.albedoSRV = b.l2AlbedoArr ? b.l2AlbedoArr->srv : nullptr;
					d.normalSRV = b.l2NormalArr ? b.l2NormalArr->srv : nullptr;
					d.materialSRV = b.l2MatArr ? b.l2MatArr->srv : nullptr;
				} else {
					d.mergeInstanced = b.l1Key.merge;
					d.alphaTest = b.l1Key.alphaTest;
					d.twoSided = b.l1Key.twoSided;
					d.hasGlowMap = (b.l1GlowSRV != nullptr);
					d.hasGradientRemap = (b.l1GradientSRV != nullptr);
					d.addressMode = b.l1Key.address;
					d.albedoTex = b.l1AlbedoTex;
					d.normalTex = b.l1NormalTex;
					d.materialTex = b.l1MatTex;
					d.glowTex = b.l1GlowTex;
					d.gradientTex = b.l1GradientTex;
					d.albedoSRV = b.l1AlbedoSRV;
					d.normalSRV = b.l1NormalSRV;
					d.materialSRV = b.l1MatSRV;
					d.glowSRV = b.l1GlowSRV;
					d.gradientSRV = b.l1GradientSRV;
					d.albedoMinLOD = b.l1AlbedoMinLOD;
					d.normalMinLOD = b.l1NormalMinLOD;
					d.materialMinLOD = b.l1MatMinLOD;
					d.glowMinLOD = b.l1GlowMinLOD;
					d.gradientMinLOD = b.l1GradientMinLOD;
				}
				if (const auto& a = bucketAabbs[id]; a.valid) {
					d.aabbMin[0] = a.minX;
					d.aabbMin[1] = a.minY;
					d.aabbMin[2] = a.minZ;
					d.aabbMax[0] = a.maxX;
					d.aabbMax[1] = a.maxY;
					d.aabbMax[2] = a.maxZ;
					d.leafStart = a.leafStart;
					d.leafCount = a.leafCount;
					d.hasBounds = true;
				}
				if (d.albedoSRV && d.normalSRV && d.materialSRV)
					impl.activeBucketDescs.push_back(std::move(d));
			}
			// Sort by pipeline state (L2 vs L1, merge, alpha, glow, gradient, twoSided) to minimize VS/PS/RS changes.
			std::ranges::sort(impl.activeBucketDescs, [](const GBufferBucketDrawDesc& a_l, const GBufferBucketDrawDesc& a_r) {
				const auto key = [](const GBufferBucketDrawDesc& x) {
					return (static_cast<std::uint32_t>(x.useTexArray) << 5) |
					       (static_cast<std::uint32_t>(x.mergeInstanced) << 4) |
					       (static_cast<std::uint32_t>(x.alphaTest) << 3) |
					       (static_cast<std::uint32_t>(x.hasGlowMap) << 2) |
					       (static_cast<std::uint32_t>(x.hasGradientRemap) << 1) |
					       static_cast<std::uint32_t>(x.twoSided);
				};
				return key(a_l) > key(a_r);
			});
			impl.bucketsDirty = false;
		}

		return !impl.activeBucketDescs.empty();
	}

	ID3D11ShaderResourceView* MaterialBucketPool::GetSlotRecordsSRV() const noexcept
	{
		return (_impl && _impl->gpuRecords) ? _impl->gpuRecords->SRV() : nullptr;
	}

	ID3D11ShaderResourceView* MaterialBucketPool::GetSlotToBucketSRV() const noexcept
	{
		return (_impl && _impl->gpuSlotToBucket) ? _impl->gpuSlotToBucket->SRV() : nullptr;
	}

	std::uint32_t MaterialBucketPool::GetBucketHighWater() const noexcept
	{
		return _impl ? static_cast<std::uint32_t>(_impl->buckets.size()) : 0u;
	}

	const std::vector<GBufferBucketDrawDesc>& MaterialBucketPool::GetActiveBuckets() const noexcept
	{
		static const std::vector<GBufferBucketDrawDesc> kEmpty;
		return _impl ? _impl->activeBucketDescs : kEmpty;
	}

	const std::vector<GBufferLeafBound>& MaterialBucketPool::GetLeafBounds() const noexcept
	{
		static const std::vector<GBufferLeafBound> kEmpty;
		return _impl ? _impl->leafBounds : kEmpty;
	}

	const std::vector<RE::NiBound>& MaterialBucketPool::GetGroupedLeafBounds() const noexcept
	{
		static const std::vector<RE::NiBound> kEmpty;
		return _impl ? _impl->groupedLeafBounds : kEmpty;
	}

	MaterialBucketStats MaterialBucketPool::GetStats() const noexcept
	{
		if (!_impl)
			return {};
		std::uint32_t l1Count = 0u;
		std::uint32_t l2Count = 0u;
		for (const auto& d : _impl->activeBucketDescs) {
			if (d.useTexArray)
				++l2Count;
			else
				++l1Count;
		}
		return {
			.activeSlots = _impl->activeSlotCount,
			.l1BucketCount = l1Count,
			.l2ArrayBucketCount = l2Count,
			.l2PromotedSlots = _impl->l2PromotedSlots,
			.l2BytesUsed = _impl->l2BytesUsed,
			.vramBudgetMiB = _impl->vramBudgetBytes >> 20,
			.vramUsageMiB = _impl->vramUsageBytes >> 20,
			.l2AutoDisabledForVram = _impl->l2AutoDisabledForVram
		};
	}
}
