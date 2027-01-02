#include "Render/D3D12/RayTracingScene.h"

#include "Log.h"
#include "Render/CanonicalDepth.h"
#include "Render/D3D12/D3D12Backend.h"
#include "Render/Occlusion/OccluderBatch.h"
#include "Render/Occlusion/OccluderRecordTable.h"
#include "Render/Occlusion/OccluderScene.h"

#include "lz4.h"

#include <RE/A/Actor.h>
#include <RE/B/BSDynamicTriShape.h>
#include <RE/B/BSGeometry.h>
#include <RE/B/BSGeometrySegmentData.h>
#include <RE/B/BSMergeInstancedTriShape.h>
#include <RE/B/BSSkinInstance.h>
#include <RE/B/BSTriShape.h>
#include <RE/N/NiNode.h>
#include <RE/N/NiSwitchNode.h>
#include <RE/P/PlayerCamera.h>
#include <RE/P/PlayerCharacter.h>
#include <RE/P/ProcessLists.h>
#include <RE/T/TES.h>
#include <RE/T/TESBoundObject.h>
#include <RE/T/TESObjectCELL.h>
#include <RE/T/TESObjectLAND.h>
#include <RE/T/TESObjectREFR.h>
#include <RE/T/TESWorldSpace.h>

#include <DirectXPackedVector.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>

namespace cs::render::d3d12
{
	namespace
	{
		auto* L = cs::log::Get("cs.render.d3d12.rtscene");

		constexpr std::uint64_t kAlignAs = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;
		constexpr std::uint32_t kDefaultBonePaletteRows = 8192u;  // 2730 bones/frame (8192 * 16 B = 128 KiB; fits actors + skinned Power Armor frames)
		constexpr float kMaxDynamicCellObjDistUnits = 2800.0f;    // 40 m radius for uncovered dynamic furniture, containers, doors & props
		constexpr std::uint32_t kMaxDynamicCellObjects = 384u;    // High cap (post-dedup, deduplicated compacted BLASes) prevents close door/cabinet shadow pop-in
		constexpr float kDynamicObjRescanMoveUnits = 140.0f;      // 2 m camera move triggers nearby cell dynamic object rescan
		constexpr float kMaxSnanInstanceDistUnits = 150000.0f;    // ~2.14 km skyline horizon
		constexpr float kMinSnanSkylineRadiusUnits = 260.0f;      // ~3.7 m+ landmarks/buildings/towers
		constexpr float kMinSnanAngularSize = 0.010f;             // radius / dist >= 0.010 rad (~0.57 deg)
		constexpr std::uint32_t kMaxSnanTlasInstances = 2500u;    // Keeps TLAS < ~6k instances & < 0.25 ms
		constexpr float kFastTravelResetDistUnits = 24576.0f;     // 6 exterior cells (~350 m jump -> clean VRAM reset)
		constexpr float kNearPromoteRadiusUnits = 9800.0f;        // ~140 m (full 3x3 cells + margin): 100% geometry admitted!
		constexpr float kOuterMinArchRadiusUnits = 180.0f;        // ~2.57 m: outer-ring (>140 m) admits buildings/trees, defers tiny clutter
		constexpr float kPromoteMoveStepUnits = 1050.0f;          // ~15 m camera walk triggers deferred-slot promotion scan
		constexpr std::uint64_t kStaleAssetEvictFrames = 180ull;  // ~3 s grace window before reclaiming refCount==0 BLAS
		constexpr std::uint64_t kPoolCompactThresholdBytes = 512ull * 1024ull * 1024ull;
		constexpr std::uint64_t kVramSafetyHeadroomBytes = 1024ull * 1024ull * 1024ull;

		struct DebugRootConstants
		{
			std::uint32_t debugMode = 0;
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			std::uint32_t instanceMetaSrv = kInvalidDescriptorIndex;
			std::uint32_t materialSrv = kInvalidDescriptorIndex;
			std::uint32_t alphaAtlasSrv = kInvalidDescriptorIndex;
			std::uint32_t canonicalDepthSrv = kInvalidDescriptorIndex;
			std::uint32_t outUav = kInvalidDescriptorIndex;
			std::uint32_t renderActiveW = 0;
			std::uint32_t renderActiveH = 0;
			std::uint32_t canonicalAllocW = 0;
			std::uint32_t canonicalAllocH = 0;
			std::uint32_t flags = 0;
			std::uint32_t pad0 = 0;
			std::uint32_t pad1 = 0;
			std::uint32_t pad2 = 0;
		};
		static_assert(sizeof(DebugRootConstants) == 64);

		struct alignas(16) DebugCameraCB
		{
			DirectX::XMFLOAT4 viewToWorld[3]{};
			DirectX::XMFLOAT4 posAdjust{};
			DirectX::XMFLOAT4 projMulAdd{};
			DirectX::XMFLOAT4 depthParams{};
		};
		static_assert(sizeof(DebugCameraCB) == 96);

		[[nodiscard]] std::uint64_t AlignUp(std::uint64_t a_val, std::uint64_t a_align) noexcept
		{
			return (a_val + a_align - 1ull) & ~(a_align - 1ull);
		}

		[[nodiscard]] winrt::com_ptr<ID3D12Resource> CreateAsBuffer(
			ID3D12Device* a_device,
			std::uint64_t a_bytes,
			D3D12_RESOURCE_STATES a_state,
			std::string_view a_name) noexcept
		{
			D3D12_HEAP_PROPERTIES heap{};
			heap.Type = D3D12_HEAP_TYPE_DEFAULT;
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			desc.Width = AlignUp((std::max<std::uint64_t>)(a_bytes, kAlignAs), kAlignAs);
			desc.Height = 1;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

			winrt::com_ptr<ID3D12Resource> res;
			if (FAILED(a_device->CreateCommittedResource(
					&heap, D3D12_HEAP_FLAG_NONE, &desc, a_state, nullptr, IID_PPV_ARGS(res.put())))) {
				return nullptr;
			}
			SetD3D12ObjectName(res.get(), a_name);
			return res;
		}

		void EmitGlobalUavBarrier(ID3D12GraphicsCommandList* a_list) noexcept
		{
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			b.UAV.pResource = nullptr;
			a_list->ResourceBarrier(1, &b);
		}

		void FillTransform3x4FromNiTransform(float (&a_out)[3][4], const RE::NiTransform& a_world) noexcept
		{
			const float s = a_world.scale;
			const auto& r = a_world.rotate;
			// Exact match with OccluderBatch.cpp FillWorld() (column-basis NiMatrix3 -> row-major 3x4 affine).
			for (int col = 0; col < 3; ++col) {
				a_out[0][col] = r.entry[col].x * s;
				a_out[1][col] = r.entry[col].y * s;
				a_out[2][col] = r.entry[col].z * s;
			}
			a_out[0][3] = a_world.translate.x;
			a_out[1][3] = a_world.translate.y;
			a_out[2][3] = a_world.translate.z;
		}

		void FillIdentity3x4(float (&a_out)[3][4]) noexcept
		{
			std::memset(a_out, 0, sizeof(a_out));
			a_out[0][0] = 1.0f;
			a_out[1][1] = 1.0f;
			a_out[2][2] = 1.0f;
		}

		[[nodiscard]] std::uint64_t HashStaticAssetKey(
			std::uint32_t a_heaps,
			std::uint32_t a_vOff,
			std::uint32_t a_iOff,
			std::uint32_t a_vCount,
			std::uint32_t a_iCount,
			std::uint32_t a_stride,
			bool a_isMerge,
			std::uint32_t a_slotIfMerge,
			bool a_isAlpha,
			bool a_isSkinned,
			std::uint64_t a_uniqueSalt = 0ull) noexcept
		{
			std::uint64_t h = 14695981039346656037ull;
			auto mix = [&](std::uint64_t v) {
				h ^= v;
				h *= 1099511628211ull;
			};
			mix(a_heaps);
			mix(a_vOff);
			mix(a_iOff);
			mix(a_vCount);
			mix(a_iCount);
			mix(a_stride);
			mix((static_cast<std::uint64_t>(a_isMerge) << 0) |
				(static_cast<std::uint64_t>(a_isAlpha) << 1) |
				(static_cast<std::uint64_t>(a_isSkinned) << 2));
			if (a_isMerge) {
				mix(a_slotIfMerge);
			}
			if (a_uniqueSalt != 0ull) {
				mix(a_uniqueSalt);
			}
			return h != 0ull ? h : 1ull;
		}

		[[nodiscard]] std::uint32_t ExtractVertexAttrPackFlags(
			const RE::BSGeometry& a_geom,
			bool a_isMerge,
			bool a_isSkinned,
			bool a_isDirect) noexcept
		{
			using V = RE::BSGraphics::Vertex;
			std::uint32_t normOff = 0;
			std::uint32_t uvOff = 0;
			std::uint32_t skinOff = 0;
			bool hasNorm = false;
			bool hasUv = false;

			if (a_isMerge) {
				const auto* merged = const_cast<RE::BSGeometry&>(a_geom).IsBSMergeInstancedTriShape();
				if (merged) {
					normOff = merged->vsAttributeOffsets[0] & 0xFFu;
					uvOff = merged->vsAttributeOffsets[2] & 0xFFu;
					hasNorm = a_geom.vertexDesc.HasFlag(V::VF_NORMAL) && normOff < merged->vertexStride;
					hasUv = a_geom.vertexDesc.HasFlag(V::VF_UV) && uvOff < merged->vertexStride;
				}
			} else {
				const auto& desc = a_geom.vertexDesc;
				if (desc.HasFlag(V::VF_NORMAL)) {
					normOff = desc.GetAttributeOffset(V::VA_NORMAL) & 0xFFu;
					hasNorm = true;
				}
				if (desc.HasFlag(V::VF_UV)) {
					uvOff = desc.GetAttributeOffset(V::VA_TEXCOORD0) & 0xFFu;
					hasUv = true;
				}
				if (a_isSkinned && desc.HasFlag(V::VF_SKINNED)) {
					skinOff = desc.GetAttributeOffset(V::VA_SKINNING) & 0xFFu;
				}
			}

			std::uint32_t packed = (normOff & 0xFFu) | ((uvOff & 0xFFu) << 8u) | ((skinOff & 0xFFu) << 16u);
			if (a_isMerge)
				packed |= kPackFlagMerge;
			if (hasNorm)
				packed |= kPackFlagHasNormal;
			if (hasUv)
				packed |= kPackFlagHasUv;
			if (a_isSkinned)
				packed |= kPackFlagSkinned;
			if (a_isDirect)
				packed |= kPackFlagDirect;
			return packed;
		}

		[[nodiscard]] std::uint32_t ResolvePlainVertexCount(
			const RE::BSGeometry& a_geom,
			std::uint32_t a_stride) noexcept
		{
			if (a_stride == 0u) {
				return 0u;
			}
			std::uint32_t bufMax = 0u;
			if (const auto* tri = static_cast<const RE::BSGraphics::TriShape*>(a_geom.rendererData)) {
				if (tri->vertexBuffer && tri->vertexBuffer->dataSize >= a_stride) {
					bufMax = tri->vertexBuffer->dataSize / a_stride;
				}
			}
			std::uint32_t shapeVerts = 0u;
			if (const auto* triShape = const_cast<RE::BSGeometry&>(a_geom).IsTriShape()) {
				shapeVerts = triShape->numVertices;
			}
			std::uint32_t count = (shapeVerts > 0u && bufMax > 0u) ? (std::min)(shapeVerts, bufMax) : (std::max)(shapeVerts, bufMax);
			return (std::min)(count, 65536u);
		}

		[[nodiscard]] bool ReadSnanSection(
			std::ifstream& a_ifs,
			const cs::nanite::SnanSection& a_sec,
			std::vector<std::uint8_t>& a_out)
		{
			a_out.clear();
			if (a_sec.uncompressedBytes == 0) {
				return true;
			}
			if (a_sec.compressedBytes == 0 || a_sec.uncompressedBytes > 256ull * 1024ull * 1024ull) {
				return false;
			}
			std::vector<std::uint8_t> comp(static_cast<std::size_t>(a_sec.compressedBytes));
			a_ifs.seekg(static_cast<std::streamoff>(a_sec.fileOffset), std::ios::beg);
			if (!a_ifs.read(reinterpret_cast<char*>(comp.data()), static_cast<std::streamsize>(comp.size()))) {
				return false;
			}
			a_out.resize(static_cast<std::size_t>(a_sec.uncompressedBytes));
			const int decoded = LZ4_decompress_safe(
				reinterpret_cast<const char*>(comp.data()),
				reinterpret_cast<char*>(a_out.data()),
				static_cast<int>(comp.size()),
				static_cast<int>(a_out.size()));
			return decoded == static_cast<int>(a_out.size());
		}

		[[nodiscard]] std::uint32_t PackOctNormal16x2Cpu(float a_nx, float a_ny, float a_nz) noexcept
		{
			const float len = std::sqrt(a_nx * a_nx + a_ny * a_ny + a_nz * a_nz);
			if (len > 1e-6f) {
				a_nx /= len;
				a_ny /= len;
				a_nz /= len;
			} else {
				a_nx = 0.0f;
				a_ny = 0.0f;
				a_nz = 1.0f;
			}
			const float sum = std::fabs(a_nx) + std::fabs(a_ny) + std::fabs(a_nz);
			if (sum > 1e-6f) {
				a_nx /= sum;
				a_ny /= sum;
				a_nz /= sum;
			}
			if (a_nz < 0.0f) {
				const float ox = (1.0f - std::fabs(a_ny)) * (a_nx >= 0.0f ? 1.0f : -1.0f);
				const float oy = (1.0f - std::fabs(a_nx)) * (a_ny >= 0.0f ? 1.0f : -1.0f);
				a_nx = ox;
				a_ny = oy;
			}
			const auto ix = static_cast<std::int16_t>(std::clamp(std::round(a_nx * 32767.0f), -32767.0f, 32767.0f));
			const auto iy = static_cast<std::int16_t>(std::clamp(std::round(a_ny * 32767.0f), -32767.0f, 32767.0f));
			return static_cast<std::uint32_t>(static_cast<std::uint16_t>(ix)) |
			       (static_cast<std::uint32_t>(static_cast<std::uint16_t>(iy)) << 16u);
		}

		[[nodiscard]] std::uint32_t ExpandOct8x2To16x2Cpu(std::uint32_t a_packed16) noexcept
		{
			const auto sx = static_cast<std::int8_t>(a_packed16 & 0xFFu);
			const auto sy = static_cast<std::int8_t>((a_packed16 >> 8u) & 0xFFu);
			float ex = std::clamp(static_cast<float>(sx) / 127.0f, -1.0f, 1.0f);
			float ey = std::clamp(static_cast<float>(sy) / 127.0f, -1.0f, 1.0f);
			float ez = 1.0f - std::fabs(ex) - std::fabs(ey);
			if (ez < 0.0f) {
				const float ox = (1.0f - std::fabs(ey)) * (ex >= 0.0f ? 1.0f : -1.0f);
				const float oy = (1.0f - std::fabs(ex)) * (ey >= 0.0f ? 1.0f : -1.0f);
				ex = ox;
				ey = oy;
			}
			return PackOctNormal16x2Cpu(ex, ey, ez);
		}

		[[nodiscard]] std::uint64_t MakeTerrainCellKey(std::uint32_t a_worldId, std::int32_t a_cx, std::int32_t a_cy) noexcept
		{
			const std::uint64_t ux = static_cast<std::uint16_t>(a_cx & 0xFFFF);
			const std::uint64_t uy = static_cast<std::uint16_t>(a_cy & 0xFFFF);
			return (static_cast<std::uint64_t>(a_worldId) << 32ull) | (uy << 16ull) | ux;
		}

		void FillTerrainCellMesh(
			const RE::TESObjectLAND::LoadedLandData& a_land,
			std::vector<float>& a_outPos3,
			std::vector<std::uint32_t>& a_outAttr2,
			std::vector<std::uint16_t>& a_outIdx)
		{
			constexpr int kGrid = 33;
			constexpr float kStep = 128.0f;  // 4096 FO4 units / 32 quads

			auto heightAt = [&](int a_ix, int a_iy) noexcept -> float {
				const int q = (a_ix >= 16 ? 1 : 0) + (a_iy >= 16 ? 2 : 0);
				const int lx = a_ix >= 16 ? (a_ix - 16) : a_ix;
				const int ly = a_iy >= 16 ? (a_iy - 16) : a_iy;
				return a_land.heights[q * 289 + ly * 17 + lx] + a_land.baseHeight;
			};

			a_outPos3.clear();
			a_outAttr2.clear();
			a_outIdx.clear();
			a_outPos3.reserve(static_cast<std::size_t>(kGrid * kGrid) * 3u);
			a_outAttr2.reserve(static_cast<std::size_t>(kGrid * kGrid) * 2u);
			a_outIdx.reserve(32u * 32u * 6u);

			for (int iy = 0; iy < kGrid; ++iy) {
				const int iy0 = (std::max)(0, iy - 1);
				const int iy1 = (std::min)(kGrid - 1, iy + 1);
				const float dyDist = static_cast<float>(iy1 - iy0) * kStep;
				for (int ix = 0; ix < kGrid; ++ix) {
					const int ix0 = (std::max)(0, ix - 1);
					const int ix1 = (std::min)(kGrid - 1, ix + 1);
					const float dxDist = static_cast<float>(ix1 - ix0) * kStep;

					const float z = heightAt(ix, iy);
					a_outPos3.push_back(static_cast<float>(ix) * kStep);
					a_outPos3.push_back(static_cast<float>(iy) * kStep);
					a_outPos3.push_back(z);

					const float dzdx = (heightAt(ix1, iy) - heightAt(ix0, iy)) / dxDist;
					const float dzdy = (heightAt(ix, iy1) - heightAt(ix, iy0)) / dyDist;
					a_outAttr2.push_back(PackOctNormal16x2Cpu(-dzdx, -dzdy, 1.0f));
					a_outAttr2.push_back(0u);
				}
			}

			for (int iy = 0; iy < kGrid - 1; ++iy) {
				for (int ix = 0; ix < kGrid - 1; ++ix) {
					const auto v00 = static_cast<std::uint16_t>(iy * kGrid + ix);
					const auto v10 = static_cast<std::uint16_t>(v00 + 1);
					const auto v01 = static_cast<std::uint16_t>(v00 + kGrid);
					const auto v11 = static_cast<std::uint16_t>(v01 + 1);
					// Exact FO4 alternating quad diagonal verified in f4_decomp TESObjectLAND::GetCoordData (0x1403a2390):
					//   even (ix + iy) % 2 == 0 -> diagonal v00--v11
					//   odd  (ix + iy) % 2 == 1 -> opposite diagonal v10--v01
					// Prevents 5-10 cm terrain-tent self-shadowing across all odd-parity quads (50% of Commonwealth terrain!).
					if (((ix + iy) & 1) == 0) {
						a_outIdx.push_back(v00);
						a_outIdx.push_back(v10);
						a_outIdx.push_back(v11);
						a_outIdx.push_back(v00);
						a_outIdx.push_back(v11);
						a_outIdx.push_back(v01);
					} else {
						a_outIdx.push_back(v00);
						a_outIdx.push_back(v10);
						a_outIdx.push_back(v01);
						a_outIdx.push_back(v10);
						a_outIdx.push_back(v11);
						a_outIdx.push_back(v01);
					}
				}
			}
		}

		[[nodiscard]] bool IsAncestorAppCulled(const RE::NiAVObject& a_obj) noexcept
		{
			for (const RE::NiAVObject* n = &a_obj; n; n = n->parent) {
				if (n->GetAppCulled()) {
					return true;
				}
			}
			return false;
		}

		// Exclude transparent overlays, ground leaf/debris decals, refraction/falloff glass, stencil portals,
		// and non-Z-writing sheets that FO4 draws without writing opaque G-Buffer depth (matches OccluderScene.cpp:872).
		// Without this filter, invisible/translucent helper planes become opaque ghost slabs in the TLAS!
		[[nodiscard]] bool IsGeometryEligibleForRayTracing(const RE::BSGeometry& a_geom, bool a_isActorContext = false) noexcept
		{
			if (IsAncestorAppCulled(a_geom)) {
				return false;
			}
			// Match FO4 BSSubIndexTriShape::GetDrawCount() (f4_decomp f4g_1401ea3c0.cpp:71):
			// Intact dismemberable creatures/NPCs keep hidden gore stump caps (e.g. DeathclawCrippleCaps,
			// DeathclawBodyCap) un-culled in the scene graph with all segments disabled (numDraws == 0).
			// Skip any segmented geometry with zero active draw segments so invisible internal gore caps
			// never leak into the DXR TLAS or emit ghost bounce radiance!
			if (const auto* seg = const_cast<RE::BSGeometry&>(a_geom).GetSegmentData()) {
				if ((!seg->singleSegment && seg->numDraws == 0u) || seg->totalNumPrimitives == 0u) {
					return false;
				}
			}
			const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(a_geom.properties[1].get());
			if (!lighting || !lighting->material) {
				return false;
			}
			using SF = RE::BSShaderProperty::EShaderPropertyFlag;
			// Note: Do NOT reject on BSLightingShaderProperty::stencilRef — CommonLibF4 places stencilRef at +0xE4
			// (uninitialized tail padding instead of the real uint16_t at +0xE2), and even a real stencil tag only
			// affects D3D11 G-Buffer stencil output, never solid geometry opacity/occlusion in the DXR TLAS.
			if (!lighting->flags.all(SF::kZBufferWrite, SF::kZBufferTest) ||
				lighting->alpha < 0.999f ||
				lighting->effectData != nullptr) {
				return false;
			}
			if (lighting->flags.any(
					SF::kDecal, SF::kDynamicDecal,
					SF::kRefraction, SF::kTempRefraction, SF::kRefractionFalloff,
					SF::kRefractionClamp, SF::kRefractionWritesDepth,
					SF::kSoftEffect, SF::kEffectLighting, SF::kBillboard,
					SF::kFalloff, SF::kRGBFalloff, SF::kScreendoorAlphaFade,
					SF::kGrayscaleToPaletteAlpha, SF::kUIMaskRects,
					SF::kMenuScreen, SF::kPipboyScreen,
					SF::kMultiTextureLandscape, SF::kLODLandscape, SF::kLODObjects, SF::kLODLandBlend,
					SF::kPremultAlpha)) {
				return false;
			}
			if (const auto* alphaProp = a_geom.GetAlphaProperty()) {
				if (alphaProp->GetAlphaBlending()) {
					// Fallout 4 vanilla & modded hair (LooksMenu / KS Hairdos / CustomHeadManager) commonly
					// combines AlphaBlending + AlphaTesting (NiAlphaProperty flags 4845) with kZBufferWrite=true.
					// Admit depth-writing alpha-tested actor hair/head attachments into the alpha-cutout TLAS
					// while continuing to reject transparent world glass/effects and non-depth-writing wisps.
					const bool allowActorHairAlpha =
						a_isActorContext &&
						(alphaProp->GetAlphaTesting() ||
							lighting->flags.any(SF::kAlphaTest, SF::kHairTint));
					if (!allowActorHairAlpha) {
						return false;
					}
				}
			}
			return true;
		}

		void CollectActorGeometries(
			RE::NiAVObject* a_node,
			std::vector<RE::BSGeometry*>& a_out,
			bool a_isActorContext) noexcept
		{
			if (!a_node || a_node->GetAppCulled()) {
				return;
			}
			if (auto* geom = a_node->IsGeometry()) {
				if (geom->rendererData && IsGeometryEligibleForRayTracing(*geom, a_isActorContext)) {
					a_out.push_back(geom);
				}
				return;
			}
			if (const auto* switchNode = a_node->IsSwitchNode()) {
				if (auto* active = switchNode->GetActiveChild()) {
					CollectActorGeometries(active, a_out, a_isActorContext);
				}
				return;
			}
			if (auto* node = a_node->IsNode()) {
				for (auto& child : node->children) {
					if (child) {
						CollectActorGeometries(child.get(), a_out, a_isActorContext);
					}
				}
			}
		}
	}  // namespace

	RayTracingScene::~RayTracingScene()
	{
		Shutdown(false);
	}

	bool RayTracingScene::Initialize(D3D12Backend& a_backend) noexcept
	{
		if (_initialized) {
			return true;
		}
		if (!a_backend.IsReady() || !a_backend.Capabilities().HasDxr11() ||
			!a_backend.GetD3D12Device5() || !a_backend.ShaderPipeline().HasBindlessRootSignature()) {
			L->info("RayTracingScene skipped: DXR 1.1 or Bindless Tier 3 unavailable.");
			return false;
		}
		_backend = &a_backend;

		if (!_ring.Initialize(a_backend)) {
			L->error("RayTracingScene failed to initialize SharedGeometryRing.");
			return false;
		}
		if (!_materials.Initialize(a_backend)) {
			L->error("RayTracingScene failed to initialize RayTracingMaterialTable.");
			_ring.Shutdown(false);
			return false;
		}

		_debugPso = _backend->ShaderPipeline().LoadComputePSO("RayTracingDebugCS");
		if (!_debugPso) {
			L->error("RayTracingScene failed to load RayTracingDebugCS.dxil PSO.");
			Shutdown(false);
			return false;
		}

		// Create postbuild compaction size UAV + READBACK ring buffers (128 x uint64 = 1 KiB).
		auto* dev12 = _backend->GetD3D12Device();
		D3D12_HEAP_PROPERTIES defHeap{};
		defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC szDesc{};
		szDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		szDesc.Width = kCompactionSlots * sizeof(std::uint64_t);
		szDesc.Height = 1;
		szDesc.DepthOrArraySize = 1;
		szDesc.MipLevels = 1;
		szDesc.SampleDesc.Count = 1;
		szDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		szDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		if (FAILED(dev12->CreateCommittedResource(
				&defHeap, D3D12_HEAP_FLAG_NONE, &szDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(_compactSizeUavBuf.put())))) {
			Shutdown(false);
			return false;
		}
		SetD3D12ObjectName(_compactSizeUavBuf.get(), "RT/BlasCompactionSizesUAV");

		D3D12_HEAP_PROPERTIES rbHeap{};
		rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
		szDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
		if (FAILED(dev12->CreateCommittedResource(
				&rbHeap, D3D12_HEAP_FLAG_NONE, &szDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(_compactSizeReadbackBuf.put())))) {
			Shutdown(false);
			return false;
		}
		SetD3D12ObjectName(_compactSizeReadbackBuf.get(), "RT/BlasCompactionSizesReadback");

		// Create 3-frame persistent upload buffers for actor bone palettes (64 KiB each).
		_bonePaletteCapacityRows = kDefaultBonePaletteRows;
		D3D12_HEAP_PROPERTIES upHeap{};
		upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
		D3D12_RESOURCE_DESC boneDesc{};
		boneDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		boneDesc.Width = static_cast<std::uint64_t>(_bonePaletteCapacityRows) * 16ull;
		boneDesc.Height = 1;
		boneDesc.DepthOrArraySize = 1;
		boneDesc.MipLevels = 1;
		boneDesc.SampleDesc.Count = 1;
		boneDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		auto& desc = _backend->Descriptors();
		for (std::uint32_t f = 0; f < kFramesInFlight; ++f) {
			if (FAILED(dev12->CreateCommittedResource(
					&upHeap, D3D12_HEAP_FLAG_NONE, &boneDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(_bonePaletteUpload[f].put())))) {
				Shutdown(false);
				return false;
			}
			SetD3D12ObjectName(_bonePaletteUpload[f].get(), "RT/BonePaletteUpload");
			void* mapped = nullptr;
			if (FAILED(_bonePaletteUpload[f]->Map(0, nullptr, &mapped)) || !mapped) {
				Shutdown(false);
				return false;
			}
			_bonePaletteMapped[f] = static_cast<std::uint8_t*>(mapped);
			const auto srvAlloc = desc.AllocatePersistent();
			if (!srvAlloc.Valid()) {
				Shutdown(false);
				return false;
			}
			D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = DXGI_FORMAT_UNKNOWN;
			srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv.Buffer.NumElements = _bonePaletteCapacityRows;
			srv.Buffer.StructureByteStride = 16;
			dev12->CreateShaderResourceView(_bonePaletteUpload[f].get(), &srv, srvAlloc.cpu);
			_bonePaletteSrv[f] = srvAlloc.index;
		}

		_initialized = true;
		L->info("RayTracingScene initialized (DXR 1.1 layered BLAS/TLAS + COMPACT + actor refit + .snan proxy ready).");
		return true;
	}

	void RayTracingScene::Shutdown(bool a_abandonOnFault) noexcept
	{
		const bool abandon = a_abandonOnFault || !_backend || !_backend->IsReady() || _backend->IsFaulted();
		const std::uint64_t retire = (!abandon && _backend) ? _backend->NextRetireFenceValue() : 0ull;
		auto retireOrAbandon = [&](winrt::com_ptr<ID3D12Resource>& a_res) {
			if (!a_res) {
				return;
			}
			if (abandon) {
				a_res.detach();
			} else if (_backend) {
				_backend->DeferredRelease().EnqueueObject(a_res.get(), retire);
				a_res = nullptr;
			} else {
				a_res = nullptr;
			}
		};

		for (auto& [k, a] : _assets) {
			retireOrAbandon(a.blasBuffer);
		}
		_assets.clear();
		_staticSlots.clear();
		_staticGeomRefCount.clear();
		_extraLeaves.clear();
		_nearbyDynamicObjects.clear();
		_lastDynamicObjScanFrame = 0;
		_hasLastDynamicObjScanPos = false;

		for (auto& [k, tc] : _terrainCells) {
			retireOrAbandon(tc.blasBuffer);
		}
		_terrainCells.clear();
		_activeTerrainKeys.clear();
		_terrainMaterialId = 0;
		_terrainWorldId = 0;
		_terrainGridX = INT32_MIN;
		_terrainGridY = INT32_MIN;
		_terrainLandMask = 0;
		_terrainHasData = false;
		_hasLastDomain = false;
		_lastInInterior = false;
		_lastInteriorCellId = 0;
		_lastWorldId = 0;
		_hasLastCameraPos = false;
		_lastCameraPos = { 0.0f, 0.0f, 0.0f };

		for (auto& [g, s] : _actorShapes) {
			retireOrAbandon(s.blasBuffer);
		}
		_actorShapes.clear();

		for (auto& m : _snanMeshes) {
			retireOrAbandon(m.blasBuffer);
		}
		_snanMeshes.clear();
		_snanInstances.clear();
		_cachedSnanVisibleIndices.clear();
		_snanSkylineCacheValid = false;
		_snanBuiltCount = 0;
		_snanSkylineCacheBuiltCount = 0;
		_loadedSnanWorldId = 0;
		_loadedSnanPath.clear();
		_pendingCompactions.clear();
		_deferredCompactions.clear();
		_compactSlotInUse.fill(0u);
		_compactCursor = 0;
		_pendingPackKeys.clear();
		_pendingBlasKeys.clear();
		_pendingRemainingKeys.clear();
		_newCompactionsScratch.clear();
		_refitWorkList.clear();
		_tlasDescs.clear();
		_tlasMetas.clear();
		_hasLastAdmissionPos = false;
		_extraSyncEpoch = 0;

		retireOrAbandon(_compactSizeUavBuf);
		retireOrAbandon(_compactSizeReadbackBuf);
		retireOrAbandon(_blasScratch);
		retireOrAbandon(_tlasScratch);
		retireOrAbandon(_tlasBuffer);

		for (std::uint32_t f = 0; f < kFramesInFlight; ++f) {
			if (_bonePaletteUpload[f] && !abandon) {
				_bonePaletteUpload[f]->Unmap(0, nullptr);
			}
			_bonePaletteMapped[f] = nullptr;
			retireOrAbandon(_bonePaletteUpload[f]);
			if (_bonePaletteSrv[f] != kInvalidDescriptorIndex && _backend && !abandon) {
				_backend->Descriptors().FreePersistentDeferred(_bonePaletteSrv[f], _backend->DeferredRelease(), retire);
			}
			_bonePaletteSrv[f] = kInvalidDescriptorIndex;

			if (_instanceDescsUpload[f] && !abandon) {
				_instanceDescsUpload[f]->Unmap(0, nullptr);
			}
			_instanceDescsMapped[f] = nullptr;
			retireOrAbandon(_instanceDescsUpload[f]);

			if (_instanceMetaUpload[f] && !abandon) {
				_instanceMetaUpload[f]->Unmap(0, nullptr);
			}
			_instanceMetaMapped[f] = nullptr;
			retireOrAbandon(_instanceMetaUpload[f]);
			if (_instanceMetaSrv[f] != kInvalidDescriptorIndex && _backend && !abandon) {
				_backend->Descriptors().FreePersistentDeferred(_instanceMetaSrv[f], _backend->DeferredRelease(), retire);
			}
			_instanceMetaSrv[f] = kInvalidDescriptorIndex;
		}

		if (_canonDepthSrv != kInvalidDescriptorIndex && _backend && !abandon) {
			_backend->Descriptors().FreePersistentDeferred(_canonDepthSrv, _backend->DeferredRelease(), retire);
		}
		_canonDepthSrv = kInvalidDescriptorIndex;
		retireOrAbandon(_cachedCanonDepthRes);

		if (_debugOutTex) {
			if (abandon) {
				_debugOutTex->AbandonOnFault();
			} else if (_backend) {
				_debugOutTex->RetireDeferred(_backend->DeferredRelease(), &_backend->Descriptors(), retire);
			}
			_debugOutTex.reset();
		}
		_debugBlitTempUAV = nullptr;
		_debugBlitTempTex = nullptr;

		_materials.Shutdown(abandon);
		_ring.Shutdown(abandon);

		_blasScratchBytes = 0;
		_tlasScratchBytes = 0;
		_tlasBufferBytes = 0;
		_tlasCapacityInstances = 0;
		_tlasValid = false;
		_activeInstanceMetaSrv = kInvalidDescriptorIndex;
		_lastInstanceCount = 0;
		_uncompactedBlasBytesTotal = 0;
		_compactedBlasBytesTotal = 0;
		_compactedBlasCount = 0;
		_debugPso = nullptr;
		_initialized = false;
	}

	bool RayTracingScene::ReloadShaders(std::string* a_error) noexcept
	{
		if (!_initialized || !_backend) {
			return false;
		}
		if (!_ring.ReloadShaders(a_error)) {
			return false;
		}
		auto* pso = _backend->ShaderPipeline().LoadComputePSO("RayTracingDebugCS", /*a_preferRuntimeDxc=*/true);
		if (!pso) {
			if (a_error) {
				*a_error = "Failed to hot-reload RayTracingDebugCS.hlsl";
			}
			return false;
		}
		_debugPso = pso;
		return true;
	}

	bool RayTracingScene::ShouldAdmitBound(const RE::NiBound& a_bound) const noexcept
	{
		if (!_hasLastCameraPos || a_bound.fRadius <= 0.0f || a_bound.fRadius >= kOuterMinArchRadiusUnits) {
			return true;
		}
		const float dx = a_bound.center.x - _lastCameraPos.x;
		const float dy = a_bound.center.y - _lastCameraPos.y;
		const float dz = a_bound.center.z - _lastCameraPos.z;
		const float rMax = kNearPromoteRadiusUnits + a_bound.fRadius;
		return (dx * dx + dy * dy + dz * dz) <= (rMax * rMax);
	}

	void RayTracingScene::PromoteDeferredSlots() noexcept
	{
		if (!_initialized || !_hasLastCameraPos) {
			return;
		}
		for (std::uint32_t slot = 0; slot < static_cast<std::uint32_t>(_staticSlots.size()); ++slot) {
			auto& s = _staticSlots[slot];
			if (!s.deferred || !s.geometry) {
				continue;
			}
			if (ShouldAdmitBound(s.bound)) {
				const auto* geom = s.geometry;
				const std::uint32_t idxCnt = s.savedIndexCount;
				const std::uint8_t flags = s.savedFlags;
				const RE::NiBound bnd = s.bound;
				s.deferred = false;
				OnStaticSlotUpsert(engine::StaticSlotNotification{
					.geometry = geom,
					.slot = slot,
					.indexCount = idxCnt,
					.flags = flags,
					.worldBound = bnd });
			}
		}
		_lastAdmissionPos = _lastCameraPos;
		_hasLastAdmissionPos = true;
	}

	void RayTracingScene::OnStaticSlotUpsert(const engine::StaticSlotNotification& a_info) noexcept
	{
		if (!_initialized || !a_info.geometry || a_info.indexCount < 3u) {
			return;
		}
		if (!IsGeometryEligibleForRayTracing(*a_info.geometry)) {
			OnStaticSlotRelease(a_info.slot);
			return;
		}
		const auto* table = engine::GetOccluderSceneRecordTable();
		const auto* rec = table ? table->RecordAt(a_info.slot) : nullptr;
		if (!rec || rec->indexCount < 3u) {
			return;
		}

		if (a_info.slot >= _staticSlots.size()) {
			_staticSlots.resize(static_cast<std::size_t>(a_info.slot) + 1u);
		}
		auto& slotEntry = _staticSlots[a_info.slot];
		if (slotEntry.active && slotEntry.geometry) {
			if (const auto git = _staticGeomRefCount.find(slotEntry.geometry); git != _staticGeomRefCount.end()) {
				if (--git->second == 0u) {
					_staticGeomRefCount.erase(git);
				}
			}
		}
		if (slotEntry.active && slotEntry.assetKey != 0ull) {
			if (const auto it = _assets.find(slotEntry.assetKey); it != _assets.end() && it->second.refCount > 0u) {
				--it->second.refCount;
				if (it->second.refCount == 0u) {
					it->second.zeroRefSinceFrame = _frameCounter;
				}
			}
		}

		// Phase O4-2: Defer tiny (< 2.57 m) clutter/shrubs in outer cells (> 140 m) until camera approaches!
		// Keeps 100% of near 3x3 cell geometry + 100% of outer architectural/large shadow casters at zero visual loss.
		if (!ShouldAdmitBound(a_info.worldBound)) {
			slotEntry.geometry = a_info.geometry;
			slotEntry.assetKey = 0ull;
			slotEntry.cachedAsset = nullptr;
			slotEntry.savedIndexCount = a_info.indexCount;
			slotEntry.savedFlags = a_info.flags;
			slotEntry.bound = a_info.worldBound;
			slotEntry.active = false;
			slotEntry.deferred = true;
			return;
		}
		slotEntry.deferred = false;

		const auto* lightingProp = netimmerse_cast<const RE::BSLightingShaderProperty*>(a_info.geometry->properties[1].get());
		const auto* alphaProp = a_info.geometry->GetAlphaProperty();
		const bool isMerge = (a_info.flags & engine::kStaticFlagMergeInstanced) != 0u;
		const bool isAlpha = (a_info.flags & engine::kStaticFlagAlphaTest) != 0u ||
		                     (lightingProp && lightingProp->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kAlphaTest)) ||
		                     (alphaProp && alphaProp->GetAlphaTesting());
		const bool isTwoSided = (a_info.flags & engine::kStaticFlagTwoSided) != 0u ||
		                        (lightingProp && lightingProp->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided));
		const bool castsShadows = (a_info.flags & engine::kStaticFlagCastShadows) != 0u ||
		                          (lightingProp && lightingProp->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kCastShadows));

		const std::uint32_t vCount = isMerge ? ((rec->indexCount / 3u) * 3u) : ResolvePlainVertexCount(*a_info.geometry, rec->stride);
		const std::uint32_t iCount = isMerge ? 0u : rec->indexCount;
		if (vCount < 3u) {
			slotEntry.active = false;
			slotEntry.cachedAsset = nullptr;
			return;
		}

		const std::uint64_t assetKey = HashStaticAssetKey(
			rec->heaps, rec->vertexOffset, rec->indexOffset, vCount, iCount, rec->stride,
			isMerge, a_info.slot, isAlpha, /*a_isSkinned=*/false);

		auto [it, inserted] = _assets.try_emplace(assetKey);
		auto& asset = it->second;
		if (inserted) {
			asset.isAlphaTest = isAlpha;
			asset.isTwoSided = isTwoSided;
			asset.isIndexed = !isMerge;
			asset.layerKind = isAlpha ? RtLayerKind::kAlphaTest : RtLayerKind::kStatic;
			asset.pendingExtraTable = false;
			asset.pendingPackJob.recordSlot = a_info.slot;
			asset.pendingPackJob.vertexCount = vCount;
			asset.pendingPackJob.indexCount = iCount;
			asset.pendingPackJob.attrOffsetsAndFlags =
				ExtractVertexAttrPackFlags(*a_info.geometry, isMerge, /*a_isSkinned=*/false, /*a_isDirect=*/false);
			_pendingPackKeys.push_back(assetKey);
		} else if (asset.refCount == 0u && !asset.built) {
			if (!asset.packedInRing) {
				_pendingPackKeys.push_back(assetKey);
			} else {
				_pendingBlasKeys.push_back(assetKey);
			}
		}
		++asset.refCount;
		asset.zeroRefSinceFrame = 0;

		slotEntry.geometry = a_info.geometry;
		slotEntry.assetKey = assetKey;
		slotEntry.cachedAsset = &asset;
		slotEntry.materialId = _materials.AcquireFromGeometry(*a_info.geometry, isAlpha, isTwoSided);
		// Exact world 3x4 affine matrix from BatchRecord.world
		for (int r = 0; r < 3; ++r) {
			for (int c = 0; c < 4; ++c) {
				slotEntry.transform3x4[r][c] = rec->world[r][c];
			}
		}
		slotEntry.active = true;
		slotEntry.cachedCulled = false;
		slotEntry.culledChecked = false;
		++_staticGeomRefCount[a_info.geometry];
		slotEntry.isAlphaTest = isAlpha;
		slotEntry.isTwoSided = isTwoSided;
		slotEntry.castsShadows = castsShadows;
		slotEntry.bound = a_info.worldBound;
	}

	void RayTracingScene::OnStaticSlotRelease(std::uint32_t a_slot) noexcept
	{
		if (!_initialized || a_slot >= _staticSlots.size()) {
			return;
		}
		auto& slotEntry = _staticSlots[a_slot];
		slotEntry.deferred = false;
		if (!slotEntry.active) {
			slotEntry.geometry = nullptr;
			slotEntry.cachedAsset = nullptr;
			return;
		}
		if (slotEntry.geometry) {
			if (const auto git = _staticGeomRefCount.find(slotEntry.geometry); git != _staticGeomRefCount.end()) {
				if (--git->second == 0u) {
					_staticGeomRefCount.erase(git);
				}
			}
		}
		slotEntry.active = false;
		slotEntry.geometry = nullptr;
		slotEntry.cachedAsset = nullptr;
		if (slotEntry.assetKey != 0ull) {
			if (const auto it = _assets.find(slotEntry.assetKey); it != _assets.end() && it->second.refCount > 0u) {
				--it->second.refCount;
				if (it->second.refCount == 0u) {
					it->second.zeroRefSinceFrame = _frameCounter;
				}
			}
			slotEntry.assetKey = 0ull;
		}
	}

	void RayTracingScene::OnSceneClear() noexcept
	{
		if (!_initialized || !_backend) {
			return;
		}
		const std::uint64_t retire = _backend->NextRetireFenceValue();
		for (auto& [k, a] : _assets) {
			if (a.blasBuffer) {
				_backend->DeferredRelease().EnqueueObject(a.blasBuffer.get(), retire);
				a.blasBuffer = nullptr;
			}
		}
		_assets.clear();
		_staticSlots.clear();
		_staticGeomRefCount.clear();
		_extraLeaves.clear();
		_nearbyDynamicObjects.clear();
		_lastDynamicObjScanFrame = 0;
		_hasLastDynamicObjScanPos = false;
		for (auto& [k, tc] : _terrainCells) {
			if (tc.blasBuffer) {
				_backend->DeferredRelease().EnqueueObject(tc.blasBuffer.get(), retire);
				tc.blasBuffer = nullptr;
			}
		}
		_terrainCells.clear();
		_activeTerrainKeys.clear();
		_terrainMaterialId = 0;
		_terrainWorldId = 0;
		_terrainGridX = INT32_MIN;
		_terrainGridY = INT32_MIN;
		_terrainLandMask = 0;
		_terrainHasData = false;
		for (auto& [g, s] : _actorShapes) {
			if (s.blasBuffer) {
				_backend->DeferredRelease().EnqueueObject(s.blasBuffer.get(), retire);
				s.blasBuffer = nullptr;
			}
		}
		_actorShapes.clear();
		for (auto& m : _snanMeshes) {
			if (m.blasBuffer) {
				_backend->DeferredRelease().EnqueueObject(m.blasBuffer.get(), retire);
				m.blasBuffer = nullptr;
			}
		}
		_snanMeshes.clear();
		_snanInstances.clear();
		_cachedSnanVisibleIndices.clear();
		_snanSkylineCacheValid = false;
		_snanBuiltCount = 0;
		_snanSkylineCacheBuiltCount = 0;
		_loadedSnanWorldId = 0;
		_loadedSnanPath.clear();
		_pendingCompactions.clear();
		_deferredCompactions.clear();
		_compactSlotInUse.fill(0u);
		_compactCursor = 0;
		_pendingPackKeys.clear();
		_pendingBlasKeys.clear();
		_pendingRemainingKeys.clear();
		_newCompactionsScratch.clear();
		_refitWorkList.clear();
		_hasLastAdmissionPos = false;
		_extraSyncEpoch = 0;
		_ring.ResetAllChunks(retire);
		_materials.Clear(retire);
		_uncompactedBlasBytesTotal = 0;
		_compactedBlasBytesTotal = 0;
		_compactedBlasCount = 0;
		_tlasValid = false;
		_lastInstanceCount = 0;
	}

	void RayTracingScene::BootstrapFromResidentScene() noexcept
	{
		if (!_initialized) {
			return;
		}
		if (!_hasLastCameraPos) {
			if (const auto* pc = RE::PlayerCamera::GetSingleton(); pc && pc->cameraRoot) {
				_lastCameraPos = { pc->cameraRoot->world.translate.x, pc->cameraRoot->world.translate.y, pc->cameraRoot->world.translate.z };
				_hasLastCameraPos = true;
			} else if (const auto* player = RE::PlayerCharacter::GetSingleton()) {
				const auto pos = player->GetPosition();
				_lastCameraPos = { pos.x, pos.y, pos.z };
				_hasLastCameraPos = true;
			}
		}
		engine::StaticSceneRegistry::ForEachResidentSlot([this](const engine::StaticSlotNotification& a_info) {
			OnStaticSlotUpsert(a_info);
		});
		if (_hasLastCameraPos) {
			_lastAdmissionPos = _lastCameraPos;
			_hasLastAdmissionPos = true;
		}
	}

	void RayTracingScene::SyncExtraLeaves() noexcept
	{
		const auto* extraTable = engine::GetOccluderSceneExtraTable();
		if (!extraTable) {
			return;
		}
		const std::uint64_t epoch = ++_extraSyncEpoch;
		engine::ForEachOccluderSceneExtraLeaf([&](const engine::OccluderExtraLeafInfo& a_info) {
			if (!a_info.geometry || a_info.indexCount < 3u || !IsGeometryEligibleForRayTracing(*a_info.geometry)) {
				return;
			}
			// Always admit moving doors/elevators; for outer-ring (>140 m) non-moving foliage, defer tiny (<2.57 m) shrubs.
			if (!a_info.isMoving && !ShouldAdmitBound(a_info.bound)) {
				return;
			}
			const auto* rec = extraTable->RecordAt(a_info.extraSlot);
			if (!rec || rec->indexCount < 3u) {
				return;
			}
			auto& entry = _extraLeaves[a_info.geometry];
			entry.lastSeenEpoch = epoch;
			if (entry.assetKey != 0ull && entry.extraSlot == a_info.extraSlot && entry.cachedAsset != nullptr) {
				return;
			}

			const std::uint32_t vCount = a_info.isMergeInstanced ? ((rec->indexCount / 3u) * 3u) : ResolvePlainVertexCount(*a_info.geometry, rec->stride);
			const std::uint32_t iCount = a_info.isMergeInstanced ? 0u : rec->indexCount;
			if (vCount < 3u) {
				return;
			}

			const std::uint64_t assetKey = HashStaticAssetKey(
				rec->heaps, rec->vertexOffset, rec->indexOffset, vCount, iCount, rec->stride,
				a_info.isMergeInstanced, a_info.extraSlot | 0x80000000u, a_info.isAlphaTest, false);
			auto [it, inserted] = _assets.try_emplace(assetKey);
			auto& asset = it->second;
			if (inserted) {
				asset.isAlphaTest = a_info.isAlphaTest;
				asset.isTwoSided = a_info.isTwoSided;
				asset.isIndexed = !a_info.isMergeInstanced;
				asset.layerKind = a_info.isMoving ? RtLayerKind::kMoving : RtLayerKind::kAlphaTest;
				asset.pendingExtraTable = true;
				asset.pendingPackJob.recordSlot = a_info.extraSlot;
				asset.pendingPackJob.vertexCount = vCount;
				asset.pendingPackJob.indexCount = iCount;
				asset.pendingPackJob.attrOffsetsAndFlags =
					ExtractVertexAttrPackFlags(*a_info.geometry, a_info.isMergeInstanced, false, false);
				_pendingPackKeys.push_back(assetKey);
			} else if (asset.refCount == 0u && !asset.built) {
				if (!asset.packedInRing) {
					_pendingPackKeys.push_back(assetKey);
				} else {
					_pendingBlasKeys.push_back(assetKey);
				}
			}
			if (entry.assetKey != 0ull && entry.assetKey != assetKey) {
				if (const auto oldIt = _assets.find(entry.assetKey); oldIt != _assets.end() && oldIt->second.refCount > 0u) {
					--oldIt->second.refCount;
					if (oldIt->second.refCount == 0u) {
						oldIt->second.zeroRefSinceFrame = _frameCounter;
					}
				}
			}
			if (entry.assetKey != assetKey) {
				++asset.refCount;
				asset.zeroRefSinceFrame = 0;
			}

			entry.geometry.reset(const_cast<RE::BSGeometry*>(a_info.geometry));
			entry.assetKey = assetKey;
			entry.cachedAsset = &asset;
			entry.extraSlot = a_info.extraSlot;
			entry.isMoving = a_info.isMoving;
			entry.isTreeAnim = a_info.isTreeAnim;
			entry.isAlphaTest = a_info.isAlphaTest;
			entry.isTwoSided = a_info.isTwoSided;
			const auto* extraLighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(a_info.geometry->properties[1].get());
			entry.castsShadows = extraLighting && extraLighting->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kCastShadows);
			entry.materialId = _materials.AcquireFromGeometry(*a_info.geometry, a_info.isAlphaTest, a_info.isTwoSided);
		});

		// Drop stale extra leaves no longer present in attached cells or moved outside near radius.
		for (auto it = _extraLeaves.begin(); it != _extraLeaves.end();) {
			if (it->second.lastSeenEpoch != epoch) {
				if (const auto ait = _assets.find(it->second.assetKey); ait != _assets.end() && ait->second.refCount > 0u) {
					--ait->second.refCount;
					if (ait->second.refCount == 0u) {
						ait->second.zeroRefSinceFrame = _frameCounter;
					}
				}
				it = _extraLeaves.erase(it);
			} else {
				++it;
			}
		}
	}

	void RayTracingScene::SyncTerrainCells() noexcept
	{
		const auto* tes = RE::TES::GetSingleton();
		if (!tes || tes->interiorCell || !tes->worldSpace || !tes->gridCells) {
			_activeTerrainKeys.clear();
			_terrainHasData = false;
			return;
		}

		const std::uint32_t worldId = tes->worldSpace->GetFormID();
		const std::int32_t gridX = tes->currentGridX;
		const std::int32_t gridY = tes->currentGridY;
		const auto* grid = tes->gridCells;

		std::array<const RE::TESObjectCELL*, 25> cells{};
		std::uint32_t landMask = 0u;
		for (std::uint32_t gx = 0; gx < grid->dimension; ++gx) {
			for (std::uint32_t gy = 0; gy < grid->dimension; ++gy) {
				const auto* cell = grid->GetCell(gx, gy);
				const auto* coords = cell ? cell->GetCoordinates() : nullptr;
				if (!coords || !cell->cellLand || !cell->cellLand->loadedData) {
					continue;
				}
				const std::int32_t tx = coords->cellX - gridX + 2;
				const std::int32_t ty = coords->cellY - gridY + 2;
				if (tx >= 0 && tx < 5 && ty >= 0 && ty < 5) {
					const auto idx = static_cast<std::size_t>(tx + ty * 5);
					cells[idx] = cell;
					landMask |= (1u << idx);
				}
			}
		}

		if (landMask == 0u) {
			_activeTerrainKeys.clear();
			_terrainHasData = false;
			return;
		}

		// Steady-state 0.000 ms exit when grid center, worldspace, and loaded LAND mask are unchanged.
		if (_terrainHasData && worldId == _terrainWorldId && gridX == _terrainGridX &&
			gridY == _terrainGridY && landMask == _terrainLandMask) {
			return;
		}

		if (_terrainMaterialId == 0u) {
			_terrainMaterialId = _materials.AcquireSolidMaterial(0.24f, 0.22f, 0.17f, 0.88f, kRtMatNone);
		}

		const std::uint64_t retire = _backend->NextRetireFenceValue();
		auto retireTerrainBlas = [&](TerrainCellBlas& a_tc) {
			if (a_tc.blasBuffer) {
				_uncompactedBlasBytesTotal = (_uncompactedBlasBytesTotal >= a_tc.uncompactedBytes) ?
				                                 (_uncompactedBlasBytesTotal - a_tc.uncompactedBytes) :
				                                 0ull;
				_compactedBlasBytesTotal = (_compactedBlasBytesTotal >= a_tc.compactedBytes) ?
				                               (_compactedBlasBytesTotal - a_tc.compactedBytes) :
				                               0ull;
				if (a_tc.compacted && _compactedBlasCount > 0u) {
					--_compactedBlasCount;
				}
				_backend->DeferredRelease().EnqueueObject(a_tc.blasBuffer.get(), retire);
				a_tc.blasBuffer = nullptr;
			}
		};
		if (worldId != _terrainWorldId && !_terrainCells.empty()) {
			for (auto& [k, tc] : _terrainCells) {
				retireTerrainBlas(tc);
			}
			_terrainCells.clear();
		} else {
			for (auto it = _terrainCells.begin(); it != _terrainCells.end();) {
				if (std::abs(it->second.cellX - gridX) > 3 || std::abs(it->second.cellY - gridY) > 3) {
					retireTerrainBlas(it->second);
					it = _terrainCells.erase(it);
				} else {
					++it;
				}
			}
		}

		_activeTerrainKeys.clear();
		_activeTerrainKeys.reserve(25);
		for (const auto* cell : cells) {
			if (!cell || !cell->cellLand || !cell->cellLand->loadedData) {
				continue;
			}
			const auto* coords = cell->GetCoordinates();
			if (!coords) {
				continue;
			}
			const std::uint64_t key = MakeTerrainCellKey(worldId, coords->cellX, coords->cellY);
			_activeTerrainKeys.push_back(key);

			auto [it, inserted] = _terrainCells.try_emplace(key);
			if (inserted) {
				auto& tc = it->second;
				tc.worldId = worldId;
				tc.cellX = coords->cellX;
				tc.cellY = coords->cellY;
				FillTerrainCellMesh(*cell->cellLand->loadedData, tc.cpuPos3, tc.cpuAttr2, tc.cpuIdx);
			}
		}

		_terrainWorldId = worldId;
		_terrainGridX = gridX;
		_terrainGridY = gridY;
		_terrainLandMask = landMask;
		_terrainHasData = true;
	}

	void RayTracingScene::RefreshNearbyDynamicCellObjects(const DirectX::XMFLOAT3& a_camPos) noexcept
	{
		_nearbyDynamicObjects.clear();
		const auto* tes = RE::TES::GetSingleton();
		if (!tes) {
			return;
		}

		std::array<RE::TESObjectCELL*, 9> cells{};
		std::size_t cellCount = 0;
		if (tes->interiorCell) {
			cells[cellCount++] = tes->interiorCell;
		} else if (const auto* grid = tes->gridCells) {
			const std::int32_t cx0 = tes->currentGridX;
			const std::int32_t cy0 = tes->currentGridY;
			for (std::uint32_t gx = 0; gx < grid->dimension && cellCount < cells.size(); ++gx) {
				for (std::uint32_t gy = 0; gy < grid->dimension && cellCount < cells.size(); ++gy) {
					auto* cell = grid->GetCell(gx, gy);
					const auto* coords = cell ? cell->GetCoordinates() : nullptr;
					if (!coords || !cell->IsAttached()) {
						continue;
					}
					if (std::abs(coords->cellX - cx0) <= 1 && std::abs(coords->cellY - cy0) <= 1) {
						cells[cellCount++] = cell;
					}
				}
			}
		}
		if (cellCount == 0u) {
			return;
		}

		auto hasUncoveredGeometry = [&](auto&& a_self, const RE::NiAVObject* a_n, std::uint32_t a_d) -> bool {
			if (!a_n || a_d > 8u || a_n->GetAppCulled()) {
				return false;
			}
			if (const auto* geom = const_cast<RE::NiAVObject*>(a_n)->IsGeometry()) {
				if (!geom->rendererData) {
					return false;
				}
				if (_staticGeomRefCount.contains(geom) || _extraLeaves.contains(geom)) {
					return false;
				}
				return IsGeometryEligibleForRayTracing(*geom, /*a_isActorContext=*/false);
			}
			if (const auto* sw = const_cast<RE::NiAVObject*>(a_n)->IsSwitchNode()) {
				return a_self(a_self, sw->GetActiveChild(), a_d + 1u);
			}
			if (const auto* node = const_cast<RE::NiAVObject*>(a_n)->IsNode()) {
				for (const auto& ch : node->children) {
					if (ch && a_self(a_self, ch.get(), a_d + 1u)) {
						return true;
					}
				}
			}
			return false;
		};

		auto scanNode = [&](auto&& a_self, RE::NiAVObject* a_obj, std::uint32_t a_depth) -> void {
			if (!a_obj || a_depth > 16u || a_obj->GetAppCulled()) {
				return;
			}
			if (a_obj->userData) {
				const auto* ref = reinterpret_cast<const RE::TESObjectREFR*>(a_obj->userData);
				const auto* base = ref ? ref->GetObjectReference() : nullptr;
				if (!base) {
					return;
				}
				const auto ft = base->GetFormType();
				const bool isRefActor = (ref->GetFormType() == RE::ENUM_FORM_ID::kACHR);
				const bool isDynamicType =
					isRefActor ||
					ft == RE::ENUM_FORM_ID::kFURN ||
					ft == RE::ENUM_FORM_ID::kARMO ||
					ft == RE::ENUM_FORM_ID::kMSTT ||
					ft == RE::ENUM_FORM_ID::kCONT ||
					ft == RE::ENUM_FORM_ID::kACTI ||
					ft == RE::ENUM_FORM_ID::kDOOR ||
					ft == RE::ENUM_FORM_ID::kWEAP ||
					ft == RE::ENUM_FORM_ID::kMISC ||
					ft == RE::ENUM_FORM_ID::kSTAT ||
					ft == RE::ENUM_FORM_ID::kSCOL;
				if (!isDynamicType) {
					return;
				}
				const float r = (a_obj->worldBound.fRadius > 0.0f && std::isfinite(a_obj->worldBound.fRadius)) ? a_obj->worldBound.fRadius : 0.0f;
				const auto& pt = (r > 0.0f) ? a_obj->worldBound.center : a_obj->world.translate;
				const float dx = pt.x - a_camPos.x;
				const float dy = pt.y - a_camPos.y;
				const float dz = pt.z - a_camPos.z;
				const float d2 = dx * dx + dy * dy + dz * dz;
				const float maxD = kMaxDynamicCellObjDistUnits + r;
				if (d2 > maxD * maxD) {
					return;
				}
				const bool isSmallClutterType = (ft == RE::ENUM_FORM_ID::kMISC || ft == RE::ENUM_FORM_ID::kWEAP);
				// Skip tiny distant clutter (< 20 cm beyond 8 m) before touching its subtree.
				if (isSmallClutterType && r > 0.0f && r < 14.0f && d2 > (560.0f * 560.0f)) {
					return;
				}
				// Pre-dedup BEFORE ranking/truncating so static-covered objects never steal dynamic slots
				// from uncovered doors, filing cabinets, or animated/BSX furniture!
				if (!hasUncoveredGeometry(hasUncoveredGeometry, a_obj, 0u)) {
					return;
				}
				const float dist = std::sqrt(d2);
				const float effRadius = (r > 1.0f) ? r : 24.0f;
				const float effDist = (std::max)(dist - effRadius * 0.5f, 35.0f);
				const float classWeight = isSmallClutterType ? ((r > 0.0f && r < 14.0f) ? 0.08f : 0.25f) : 1.0f;
				const float sortScore = classWeight * (effRadius / effDist);
				const bool forceShadow =
					(ft == RE::ENUM_FORM_ID::kFURN ||
						ft == RE::ENUM_FORM_ID::kARMO ||
						ft == RE::ENUM_FORM_ID::kCONT ||
						ft == RE::ENUM_FORM_ID::kDOOR);
				_nearbyDynamicObjects.push_back({ RE::NiPointer<RE::NiAVObject>(a_obj), d2, sortScore, forceShadow });
				return;
			}
			if (const auto* switchNode = a_obj->IsSwitchNode()) {
				if (auto* active = switchNode->GetActiveChild()) {
					a_self(a_self, active, a_depth + 1u);
				}
				return;
			}
			if (auto* node = a_obj->IsNode()) {
				for (auto& child : node->children) {
					if (child) {
						a_self(a_self, child.get(), a_depth + 1u);
					}
				}
			}
		};

		for (std::size_t i = 0; i < cellCount; ++i) {
			if (auto* cellRoot = cells[i] ? cells[i]->Get3D() : nullptr) {
				for (auto& child : cellRoot->children) {
					if (child) {
						scanNode(scanNode, child.get(), 0u);
					}
				}
			}
		}

		if (_nearbyDynamicObjects.size() > kMaxDynamicCellObjects) {
			std::ranges::nth_element(_nearbyDynamicObjects,
				_nearbyDynamicObjects.begin() + static_cast<std::ptrdiff_t>(kMaxDynamicCellObjects),
				[](const DynamicCellObject& a, const DynamicCellObject& b) {
					return a.sortScore > b.sortScore;
				});
			_nearbyDynamicObjects.resize(kMaxDynamicCellObjects);
		}
		std::ranges::sort(_nearbyDynamicObjects, [](const DynamicCellObject& a, const DynamicCellObject& b) {
			return a.sortScore > b.sortScore;
		});
		_lastDynamicObjScanFrame = _frameCounter;
		_lastDynamicObjScanPos = a_camPos;
		_hasLastDynamicObjScanPos = true;
	}

	void RayTracingScene::SyncDynamicActors(const engine::WorldCameraRecord& a_camera) noexcept
	{
		_frameBonePaletteFloat4s.clear();
		const auto camPos = engine::CameraWorldOrigin(a_camera);

		// Periodically refresh nearby non-actor dynamic cell refs (Power Armor kFURN frames, mannequins,
		// armor racks, movable statics, doors/containers/props skipped by OccluderWalk due to Flag::kSkinned or BSX flags).
		// Phase P6-P1: Steady-state scan every 30 frames (~0.5 s); camera movement > 3 m still triggers immediately!
		bool needDynamicScan = !_hasLastDynamicObjScanPos || (_frameCounter >= _lastDynamicObjScanFrame + 30u);
		if (!needDynamicScan) {
			const float sdx = camPos.x - _lastDynamicObjScanPos.x;
			const float sdy = camPos.y - _lastDynamicObjScanPos.y;
			const float sdz = camPos.z - _lastDynamicObjScanPos.z;
			needDynamicScan = (sdx * sdx + sdy * sdy + sdz * sdz) >= (kDynamicObjRescanMoveUnits * kDynamicObjRescanMoveUnits);
		}
		if (needDynamicScan) {
			RefreshNearbyDynamicCellObjects({ camPos.x, camPos.y, camPos.z });
		}

		// Phase P6-P1: Reuse persistent scratch vectors (0 per-frame heap allocations in steady state).
		auto& candidates = _dynamicRootCandsScratch;
		candidates.clear();
		if (candidates.capacity() < 24u + _nearbyDynamicObjects.size()) {
			candidates.reserve(24u + _nearbyDynamicObjects.size());
		}
		auto& actorRoots = _actorRootsScratch;
		actorRoots.clear();
		if (actorRoots.capacity() < 24u) {
			actorRoots.reserve(24u);
		}

		if (auto* player = RE::PlayerCharacter::GetSingleton()) {
			if (auto* root = player->Get3D(false)) {
				candidates.push_back({ root, 0.0f, true, true, false, false });
				actorRoots.push_back(root);
			}
		}
		if (auto* lists = RE::ProcessLists::GetSingleton()) {
			const float maxDistSq = kMaxDynamicActorDistUnits * kMaxDynamicActorDistUnits;
			lists->ForEachHighActor([&](RE::Actor* a_actor) {
				if (!a_actor || a_actor->IsPlayerRef()) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				auto* root = a_actor->Get3D(false);
				if (!root || root->GetAppCulled()) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				const float dx = root->worldBound.center.x - camPos.x;
				const float dy = root->worldBound.center.y - camPos.y;
				const float dz = root->worldBound.center.z - camPos.z;
				const float d2 = dx * dx + dy * dy + dz * dz;
				if (d2 <= maxDistSq) {
					candidates.push_back({ root, d2, false, true, false, false });
					actorRoots.push_back(root);
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
		}

		std::ranges::sort(candidates, [](const DynamicRootCand& a, const DynamicRootCand& b) {
			if (a.isPlayer != b.isPlayer)
				return a.isPlayer;
			return a.distSq < b.distSq;
		});
		if (candidates.size() > kMaxDynamicActors + 1u) {
			candidates.resize(kMaxDynamicActors + 1u);
		}

		// Append nearby non-actor dynamic cell refs (e.g. Power Armor frames 0002079E, filing cabinets, doors, mannequins),
		// skipping any root already covered above by Player / HighActors.
		for (const auto& obj : _nearbyDynamicObjects) {
			if (!obj.root || obj.root->GetAppCulled()) {
				continue;
			}
			if (std::ranges::find(actorRoots, obj.root.get()) != actorRoots.end()) {
				continue;
			}
			candidates.push_back({ obj.root.get(), obj.distSq, false, false, /*skipIfStaticCovered=*/true, obj.forceShadowIfOpaque });
		}

		auto& geoms = _actorGeomsScratch;
		geoms.clear();
		if (geoms.capacity() < 32u) {
			geoms.reserve(32u);
		}

		for (const auto& cand : candidates) {
			auto* actorRoot = cand.root;
			if (!actorRoot) {
				continue;
			}
			const DirectX::XMFLOAT3 actorOrigin{
				actorRoot->world.translate.x,
				actorRoot->world.translate.y,
				actorRoot->world.translate.z
			};
			geoms.clear();
			CollectActorGeometries(actorRoot, geoms, cand.isActor);
			for (auto* geom : geoms) {
				if (!geom || !geom->rendererData) {
					continue;
				}
				if (cand.skipIfStaticCovered &&
					(_staticGeomRefCount.contains(geom) || _extraLeaves.contains(geom))) {
					continue;
				}
				// Verify Stream 0 vs Stream 1 POSITION layout (verified against f4_decomp f4g_141d2b8b0.cpp & f4g_141d2d580.cpp):
				// Regular BSTriShape has VF_VERTEX (bit 44) set -> positions live in Stream 0 (tri->vertexBuffer).
				// BSDynamicTriShape (FaceGen head/face/eyes/mouth/morphed hair) clears bit 44 and keeps morphed positions
				// in CPU Stream 1 (BSDynamicTriShape::dynamicData, stride = ((vd >> 4) & 0xF) * 4), while Stream 0 in
				// tri->vertexBuffer (BSGraphics::DynamicTriShape inherits BSGraphics::TriShape) still holds Normal/UV/Skinning!
				auto* dynShape = geom->IsDynamicTriShape();
				const std::uint64_t vdBits = geom->vertexDesc.desc;
				const bool hasStream0Pos = (vdBits & (1ull << 44)) != 0ull;
				const bool useDynamicPosStream = !hasStream0Pos;
				if (useDynamicPosStream && !dynShape) {
					continue;
				}
				const auto* tri = static_cast<const RE::BSGraphics::TriShape*>(geom->rendererData);
				if (!tri || !tri->vertexBuffer || !tri->indexBuffer ||
					!tri->vertexBuffer->buffer || !tri->indexBuffer->buffer ||
					!tri->vertexBuffer->heapAllocated || !tri->indexBuffer->heapAllocated ||
					tri->vertexBuffer->pendingCopy || tri->indexBuffer->pendingCopy) {
					continue;
				}
				const std::uint32_t stride = geom->vertexDesc.GetSize();
				const auto* triShape = geom->IsTriShape();
				if (!triShape || stride < 8u || triShape->numTriangles == 0u) {
					continue;
				}
				const std::uint32_t indexCount = triShape->numTriangles * 3u;
				const std::uint32_t vertexCount = ResolvePlainVertexCount(*geom, stride);
				if (vertexCount < 3u || indexCount < 3u || vertexCount > 32768u ||
					vertexCount * stride > tri->vertexBuffer->dataSize ||
					indexCount * 2u > tri->indexBuffer->dataSize) {
					continue;
				}

				// Stream 0 uses bit 54 (VF_FULLPREC) for float3 vs half4 positions.
				// For BSDynamicTriShape (bit 44 == 0), FO4 reuses bit 54 as the Stream 1 position flag (verified in
				// f4_decomp f4g_141d2d580.cpp ConvertBSDynamicTriShapeToBSTriShape & f4blk_141bc0000_3_o2.cpp
				// UpdateDynamicPositions): Stream 1 dynamicData ALWAYS stores 8-byte XMHALF4 positions at vertex offset 0
				// with stride ((vdBits >> 4) & 0xF) * 4 (extra bytes hold optional EyeData).
				const bool halfPos = useDynamicPosStream ? true : !geom->vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_FULLPREC);
				const std::uint32_t dynPosStride = static_cast<std::uint32_t>(((vdBits >> 4u) & 0xFu) << 2u);
				if (useDynamicPosStream) {
					if (dynPosStride < 8u ||
						dynShape->dynamicDataSize < static_cast<std::uint64_t>(vertexCount) * dynPosStride) {
						continue;
					}
				}

				const int vHeap = engine::ResolveOccluderHeapSlot(*tri->vertexBuffer);
				const int iHeap = engine::ResolveOccluderHeapSlot(*tri->indexBuffer);
				if (vHeap < 0 || iHeap < 0) {
					continue;
				}

				const auto* skinInst = geom->skinInstance.get();
				const std::uint32_t validBoneCount =
					skinInst ? ((skinInst->rawBones.size() > 0u) ? (std::min)(skinInst->boneMatrixCount, skinInst->rawBones.size()) : skinInst->boneMatrixCount) : 0u;
				const bool isSkinned =
					skinInst != nullptr &&
					skinInst->boneMatrices != nullptr &&
					validBoneCount > 0u &&
					validBoneCount <= 128u &&
					skinInst->boneMatrixRows == 3u &&
					skinInst->allocatedBoneMatrixBytes >= validBoneCount * 3u * 16u &&
					(vdBits & (1ull << 50)) != 0ull &&  // VA_SKINNING in Stream 0
					geom->vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED);

				// For BSDynamicTriShape, force halfPos=true in Stream 0 pack job so CS_PackPosNormal reads at most 8 B
				// (strictly <= stride >= 8 B) while real Stream 1 float3 positions overwrite posBuf via UploadCpuPositionsD3D12.
				const bool packHalfPos = useDynamicPosStream ? true : halfPos;
				const std::uint32_t heaps =
					(static_cast<std::uint32_t>(vHeap) & 0xFu) |
					((static_cast<std::uint32_t>(iHeap) & 0xFu) << 4u) |
					(packHalfPos ? 0x1000u : 0u);

				const auto* alphaProp = geom->GetAlphaProperty();
				const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(geom->properties[1].get());
				const bool isHairMat = lighting && lighting->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kHairTint);
				const bool isAlpha =
					(alphaProp != nullptr && alphaProp->GetAlphaTesting()) ||
					(lighting && lighting->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kAlphaTest)) ||
					(cand.isActor && isHairMat && alphaProp != nullptr && alphaProp->GetAlphaBlending());
				const bool isTwoSided = lighting && lighting->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided);
				// Vanilla Power Armor furniture frames (0002079E, PAFrame01:0), doors/containers, and third-party
				// actor hair/head ports sometimes omit sf1.kCastShadows in their NIF even though they are solid/alpha-tested
				// non-emissive hulls; keep them shadow-casting while preserving kRtMaskNonShadowCaster on emissive lamp globes.
				const bool isEmissiveProp = lighting && lighting->flags.any(
															RE::BSShaderProperty::EShaderPropertyFlag::kOwnEmit,
															RE::BSShaderProperty::EShaderPropertyFlag::kGlowMap);
				const bool castsShadows =
					(lighting && lighting->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kCastShadows)) ||
					(cand.isActor && !isEmissiveProp) ||
					(cand.forceShadowIfOpaque && !isAlpha && !isEmissiveProp);

				// Give each BSDynamicTriShape its own isolated rest allocation (uniqueSalt = dynShape pointer)
				// so different actors sharing a base head Stream 0 buffer never overwrite each other's facial morphs!
				const std::uint64_t uniqueSalt = useDynamicPosStream ? static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(dynShape)) : 0ull;
				const std::uint64_t restKey = HashStaticAssetKey(
					heaps, tri->vertexBuffer->dataOffset, tri->indexBuffer->dataOffset,
					vertexCount, indexCount, stride, false, 0u, isAlpha, isSkinned, uniqueSalt);

				auto [ait, aInserted] = _assets.try_emplace(restKey);
				auto& restAsset = ait->second;
				if (aInserted) {
					restAsset.isAlphaTest = isAlpha;
					restAsset.isTwoSided = isTwoSided;
					restAsset.isIndexed = true;
					restAsset.requiresCpuPositions = useDynamicPosStream;
					restAsset.layerKind = RtLayerKind::kDynamicActor;
					restAsset.pendingPackJob.recordSlot = 0xFFFFFFFFu;
					restAsset.pendingPackJob.vertexCount = vertexCount;
					restAsset.pendingPackJob.indexCount = indexCount;
					restAsset.pendingPackJob.attrOffsetsAndFlags =
						ExtractVertexAttrPackFlags(*geom, false, isSkinned, /*a_isDirect=*/true);
					restAsset.pendingPackJob.directVertexOffset = tri->vertexBuffer->dataOffset;
					restAsset.pendingPackJob.directIndexOffset = tri->indexBuffer->dataOffset;
					restAsset.pendingPackJob.directHeapsAndStride = (heaps & 0xFFFFu) | (stride << 16u);
					restAsset.pendingPackJob.directIndexCount = indexCount;
					_pendingPackKeys.push_back(restKey);
				} else if (restAsset.refCount == 0u && !restAsset.built) {
					if (!restAsset.packedInRing) {
						_pendingPackKeys.push_back(restKey);
					} else if (!isSkinned && !restAsset.requiresCpuPositions) {
						_pendingBlasKeys.push_back(restKey);
					}
				}

				auto [sit, sInserted] = _actorShapes.try_emplace(geom);
				auto& shape = sit->second;
				if (sInserted || shape.restAssetKey != restKey) {
					if (!sInserted && shape.restAssetKey != 0ull) {
						if (const auto oldIt = _assets.find(shape.restAssetKey); oldIt != _assets.end() && oldIt->second.refCount > 0u) {
							--oldIt->second.refCount;
							if (oldIt->second.refCount == 0u) {
								oldIt->second.zeroRefSinceFrame = _frameCounter;
							}
						}
						shape.dynAlloc = {};
						if (shape.blasBuffer) {
							const std::uint64_t retire = _backend->NextRetireFenceValue();
							_uncompactedBlasBytesTotal = (_uncompactedBlasBytesTotal >= shape.blasBytes) ?
							                                 (_uncompactedBlasBytesTotal - shape.blasBytes) :
							                                 0ull;
							_compactedBlasBytesTotal = (_compactedBlasBytesTotal >= shape.blasBytes) ?
							                               (_compactedBlasBytesTotal - shape.blasBytes) :
							                               0ull;
							_backend->DeferredRelease().EnqueueObject(shape.blasBuffer.get(), retire);
							shape.blasBuffer = nullptr;
							shape.blasBytes = 0;
						}
					}
					shape.geometry = geom;
					shape.restAssetKey = restKey;
					shape.isSkinned = isSkinned;
					shape.isDynamicTriShape = useDynamicPosStream;
					shape.dynPosUploaded = !useDynamicPosStream;
					shape.lastDynFrameCount = UINT32_MAX;
					shape.pendingDynPos3.clear();
					shape.isPlayer = cand.isPlayer;
					shape.isAlphaTest = isAlpha;
					shape.isTwoSided = isTwoSided;
					shape.castsShadows = castsShadows;
					shape.materialId = _materials.AcquireFromGeometry(*geom, isAlpha, isTwoSided);
					shape.blasBuiltOnce = false;
					++restAsset.refCount;
					restAsset.zeroRefSinceFrame = 0;
				}
				shape.lastSeenFrame = _frameCounter;
				shape.isPlayer = cand.isPlayer;

				// Extract Stream 1 morphed positions from BSDynamicTriShape only on initial load or facial morph update!
				if (useDynamicPosStream) {
					const std::uint32_t dynFrame = dynShape->unk174;
					if (!shape.dynPosUploaded || shape.lastDynFrameCount != dynFrame) {
						const void* rawDyn = dynShape->LockDynamicData();
						if (rawDyn && dynShape->dynamicDataSize >= static_cast<std::uint64_t>(vertexCount) * dynPosStride) {
							const auto* bytes = static_cast<const std::uint8_t*>(rawDyn);
							shape.pendingDynPos3.resize(static_cast<std::size_t>(vertexCount) * 3u);
							for (std::uint32_t vi = 0; vi < vertexCount; ++vi) {
								const std::uint8_t* vp = bytes + static_cast<std::size_t>(vi) * dynPosStride;
								// BSDynamicTriShape Stream 1 positions are always XMHALF4 (verified against f4_decomp 0x141d2d580 & 0x141bc3540).
								const auto* h = reinterpret_cast<const DirectX::PackedVector::HALF*>(vp);
								float px = DirectX::PackedVector::XMConvertHalfToFloat(h[0]);
								float py = DirectX::PackedVector::XMConvertHalfToFloat(h[1]);
								float pz = DirectX::PackedVector::XMConvertHalfToFloat(h[2]);
								if (!std::isfinite(px) || !std::isfinite(py) || !std::isfinite(pz) ||
									std::fabs(px) > 4096.0f || std::fabs(py) > 4096.0f || std::fabs(pz) > 4096.0f) {
									px = 0.0f;
									py = 0.0f;
									pz = 0.0f;
								}
								const std::size_t dstOff = static_cast<std::size_t>(vi) * 3u;
								shape.pendingDynPos3[dstOff + 0u] = px;
								shape.pendingDynPos3[dstOff + 1u] = py;
								shape.pendingDynPos3[dstOff + 2u] = pz;
							}
							shape.lastDynFrameCount = dynFrame;
						}
						dynShape->UnlockDynamicData();
					}
				}

				if (isSkinned) {
					const std::uint32_t boneRows = validBoneCount * 3u;
					const std::uint32_t curRows = static_cast<std::uint32_t>(_frameBonePaletteFloat4s.size() / 4u);
					if (curRows + boneRows <= _bonePaletteCapacityRows) {
						shape.boneCount = validBoneCount;
						shape.bonePaletteOffsetFloat4 = curRows;
						shape.skinOrigin = actorOrigin;
						const std::size_t oldSz = _frameBonePaletteFloat4s.size();
						_frameBonePaletteFloat4s.resize(oldSz + static_cast<std::size_t>(boneRows) * 4u);
						// Subtract actorOrigin from every bone translation BEFORE GPU blending, matching FO4's
						// DFPrepass.hlsl BoneMatrix(row, PosAdjust) and f4_decomp ApplySkinningToGeometry.
						// Keeps dynamic BLAS vertices in tight local actor space ([-150, +150]), eliminating
						// FP16 weight-sum * 100k world-offset spikes and keeping BLAS Refit rock-solid while moving!
						const float* srcFloats = reinterpret_cast<const float*>(skinInst->boneMatrices);
						float* dstFloats = _frameBonePaletteFloat4s.data() + oldSz;
						for (std::uint32_t b = 0; b < validBoneCount; ++b) {
							const float* sb = srcFloats + static_cast<std::size_t>(b) * 12u;
							float* db = dstFloats + static_cast<std::size_t>(b) * 12u;
							std::memcpy(db, sb, 48u);
							db[3] -= actorOrigin.x;
							db[7] -= actorOrigin.y;
							db[11] -= actorOrigin.z;
						}
					} else {
						shape.boneCount = 0;
					}
				} else {
					FillTransform3x4FromNiTransform(shape.rigidTransform3x4, geom->world);
				}
			}
		}

		// Reclaim actors that moved far away or unloaded (> 120 frames stale).
		const std::uint64_t retire = _backend->NextRetireFenceValue();
		for (auto it = _actorShapes.begin(); it != _actorShapes.end();) {
			if (_frameCounter > it->second.lastSeenFrame + 120u) {
				if (const auto ait = _assets.find(it->second.restAssetKey); ait != _assets.end() && ait->second.refCount > 0u) {
					--ait->second.refCount;
					if (ait->second.refCount == 0u) {
						ait->second.zeroRefSinceFrame = _frameCounter;
					}
				}
				if (it->second.blasBuffer) {
					_uncompactedBlasBytesTotal = (_uncompactedBlasBytesTotal >= it->second.blasBytes) ?
					                                 (_uncompactedBlasBytesTotal - it->second.blasBytes) :
					                                 0ull;
					_compactedBlasBytesTotal = (_compactedBlasBytesTotal >= it->second.blasBytes) ?
					                               (_compactedBlasBytesTotal - it->second.blasBytes) :
					                               0ull;
					_backend->DeferredRelease().EnqueueObject(it->second.blasBuffer.get(), retire);
				}
				it = _actorShapes.erase(it);
			} else {
				++it;
			}
		}
	}

	void RayTracingScene::SyncSnanWorld(const SnanSceneDescriptor* a_snanInfo) noexcept
	{
		const auto* tes = RE::TES::GetSingleton();
		if ((tes && tes->interiorCell != nullptr) ||
			!a_snanInfo || !a_snanInfo->activeThisFrame || a_snanInfo->worldFormId == 0u || a_snanInfo->filePath.empty()) {
			return;
		}
		if (_loadedSnanWorldId == a_snanInfo->worldFormId && _loadedSnanPath == a_snanInfo->filePath) {
			return;
		}

		// Clear previous .snan BLAS set cleanly via DeferredRelease and reconcile VRAM ledger counters.
		const std::uint64_t retire = _backend->NextRetireFenceValue();
		for (auto& m : _snanMeshes) {
			if (m.blasBuffer) {
				_uncompactedBlasBytesTotal = (_uncompactedBlasBytesTotal >= m.uncompactedBytes) ?
				                                 (_uncompactedBlasBytesTotal - m.uncompactedBytes) :
				                                 0ull;
				_compactedBlasBytesTotal = (_compactedBlasBytesTotal >= m.compactedBytes) ?
				                               (_compactedBlasBytesTotal - m.compactedBytes) :
				                               0ull;
				if (m.compacted && _compactedBlasCount > 0u) {
					--_compactedBlasCount;
				}
				_backend->DeferredRelease().EnqueueObject(m.blasBuffer.get(), retire);
				m.blasBuffer = nullptr;
			}
		}
		_snanMeshes.clear();
		_snanInstances.clear();
		_cachedSnanVisibleIndices.clear();
		_snanSkylineCacheValid = false;
		_snanBuiltCount = 0;
		_snanSkylineCacheBuiltCount = 0;
		_loadedSnanWorldId = a_snanInfo->worldFormId;
		_loadedSnanPath = a_snanInfo->filePath;

		std::ifstream ifs(a_snanInfo->filePath, std::ios::binary);
		if (!ifs) {
			return;
		}
		cs::nanite::SnanHeader hdr{};
		if (!ifs.read(reinterpret_cast<char*>(&hdr), sizeof(hdr)) ||
			hdr.magic != cs::nanite::kSnanMagic || hdr.version != cs::nanite::kSnanVersion ||
			hdr.meshCount == 0u || hdr.clusterCount == 0u || hdr.instanceCount == 0u) {
			return;
		}

		std::vector<std::uint8_t> bufMeshes, bufGroups, bufClusters, bufVerts, bufTriIdx, bufInsts, bufMats;
		if (!ReadSnanSection(ifs, hdr.secMeshes, bufMeshes) ||
			!ReadSnanSection(ifs, hdr.secGroups, bufGroups) ||
			!ReadSnanSection(ifs, hdr.secClusters, bufClusters) ||
			!ReadSnanSection(ifs, hdr.secVertices, bufVerts) ||
			!ReadSnanSection(ifs, hdr.secTriIndices, bufTriIdx) ||
			!ReadSnanSection(ifs, hdr.secInstances, bufInsts) ||
			!ReadSnanSection(ifs, hdr.secMaterials, bufMats)) {
			return;
		}

		const auto* meshes = reinterpret_cast<const cs::nanite::SnanMesh*>(bufMeshes.data());
		const auto* groups = reinterpret_cast<const cs::nanite::SnanClusterGroup*>(bufGroups.data());
		const auto* clusters = reinterpret_cast<const cs::nanite::SnanCluster*>(bufClusters.data());
		const auto* verts = reinterpret_cast<const cs::nanite::SnanVertex*>(bufVerts.data());
		const auto* insts = reinterpret_cast<const cs::nanite::SnanInstance*>(bufInsts.data());
		const auto* mats = reinterpret_cast<const cs::nanite::SnanMaterial*>(bufMats.data());

		// Identify only skyline-scale instances first so we never waste BLAS/pool VRAM on tiny distant clutter!
		std::vector<std::uint8_t> meshNeeded(hdr.meshCount, 0u);
		std::uint32_t skylineMeshCount = 0;
		for (std::uint32_t i = 0; i < hdr.instanceCount; ++i) {
			const auto& si = insts[i];
			const bool isSkyline =
				(si.worldSphere[3] >= kMinSnanSkylineRadiusUnits) ||
				((si.flags & cs::nanite::kInstSkylinePriority) != 0u);
			if (isSkyline && si.meshId < hdr.meshCount && !meshNeeded[si.meshId]) {
				meshNeeded[si.meshId] = 1u;
				++skylineMeshCount;
			}
		}

		std::vector<std::uint32_t> snanMatMap(hdr.materialCount, 0u);
		for (std::uint32_t i = 0; i < hdr.materialCount; ++i) {
			snanMatMap[i] = _materials.AcquireFromSnan(mats[i]);
		}

		_snanMeshes.resize(hdr.meshCount);
		std::uint64_t totalCoarseTris = 0;

		for (std::uint32_t mIdx = 0; mIdx < hdr.meshCount; ++mIdx) {
			if (!meshNeeded[mIdx]) {
				continue;
			}
			const auto& sm = meshes[mIdx];
			auto& dst = _snanMeshes[mIdx];

			// Pick coarsest root LOD groups (parentError >= 1e20f) so 200 m - 2 km skyline stays compact & blazing fast!
			std::vector<std::uint32_t> chosenGroups;
			for (std::uint32_t g = 0; g < sm.groupCount; ++g) {
				const std::uint32_t gIdx = sm.firstGroup + g;
				if (gIdx < hdr.groupCount && groups[gIdx].parentError >= 1e20f) {
					chosenGroups.push_back(gIdx);
				}
			}
			if (chosenGroups.empty() && sm.groupCount > 0u && sm.firstGroup < hdr.groupCount) {
				chosenGroups.push_back(sm.firstGroup);
			}

			for (const std::uint32_t gIdx : chosenGroups) {
				const auto& grp = groups[gIdx];
				for (std::uint32_t c = 0; c < grp.clusterCount; ++c) {
					const std::uint32_t cIdx = grp.firstCluster + c;
					if (cIdx >= hdr.clusterCount) {
						continue;
					}
					const auto& cl = clusters[cIdx];
					const std::uint32_t triCount = cl.triCountMatFlags & 0xFFu;
					const std::uint32_t clFlags = (cl.triCountMatFlags >> 8u) & 0xFFu;
					const std::uint32_t matIdx = (cl.triCountMatFlags >> 16u) & 0xFFFFu;
					if (triCount == 0u || cl.firstTriByte + triCount * 3u > bufTriIdx.size()) {
						continue;
					}
					if (dst.materialId == 0u && matIdx < snanMatMap.size()) {
						dst.materialId = snanMatMap[matIdx];
					}
					if (clFlags & cs::nanite::kClusterAlphaTest)
						dst.isAlphaTest = true;
					if (clFlags & cs::nanite::kClusterTwoSided)
						dst.isTwoSided = true;

					// Find max local vertex referenced in this cluster (<= 64).
					std::uint8_t maxLocalV = 0;
					for (std::uint32_t ti = 0; ti < triCount * 3u; ++ti) {
						maxLocalV = (std::max)(maxLocalV, bufTriIdx[cl.firstTriByte + ti]);
					}
					const std::uint32_t localVertCount = static_cast<std::uint32_t>(maxLocalV) + 1u;
					if (cl.firstVertex + localVertCount > hdr.vertexCount) {
						continue;
					}
					const std::uint32_t baseOutV = static_cast<std::uint32_t>(dst.cpuPos3.size() / 3u);
					if (baseOutV + localVertCount > 65535u) {
						break;
					}

					const float cx = cl.boundSphere[0];
					const float cy = cl.boundSphere[1];
					const float cz = cl.boundSphere[2];
					const float r = cl.boundSphere[3];
					for (std::uint32_t lv = 0; lv < localVertCount; ++lv) {
						const auto& sv = verts[cl.firstVertex + lv];
						const float qx = static_cast<float>(sv.posXY & 0xFFFFu) * (1.0f / 65535.0f);
						const float qy = static_cast<float>(sv.posXY >> 16u) * (1.0f / 65535.0f);
						const float qz = static_cast<float>(sv.posZAndNormal & 0xFFFFu) * (1.0f / 65535.0f);
						dst.cpuPos3.push_back(cx + (qx * 2.0f - 1.0f) * r);
						dst.cpuPos3.push_back(cy + (qy * 2.0f - 1.0f) * r);
						dst.cpuPos3.push_back(cz + (qz * 2.0f - 1.0f) * r);
						dst.cpuAttr2.push_back(ExpandOct8x2To16x2Cpu(sv.posZAndNormal >> 16u));
						dst.cpuAttr2.push_back(sv.packedUV);
					}
					for (std::uint32_t ti = 0; ti < triCount * 3u; ++ti) {
						dst.cpuIdx.push_back(static_cast<std::uint16_t>(baseOutV + bufTriIdx[cl.firstTriByte + ti]));
					}
					totalCoarseTris += triCount;
				}
			}
		}

		_snanInstances.reserve(hdr.instanceCount / 4u);
		for (std::uint32_t i = 0; i < hdr.instanceCount; ++i) {
			const auto& si = insts[i];
			const bool isSkyline =
				(si.worldSphere[3] >= kMinSnanSkylineRadiusUnits) ||
				((si.flags & cs::nanite::kInstSkylinePriority) != 0u);
			if (!isSkyline || si.meshId >= _snanMeshes.size() || _snanMeshes[si.meshId].cpuIdx.size() < 3u) {
				continue;
			}
			SnanProxyInstance out{};
			std::memcpy(out.transform3x4[0], si.row0, 16);
			std::memcpy(out.transform3x4[1], si.row1, 16);
			std::memcpy(out.transform3x4[2], si.row2, 16);
			std::memcpy(out.sphere, si.worldSphere, 16);
			out.meshId = si.meshId;
			out.cellPacked = si.cellPacked;
			_snanInstances.push_back(out);
		}

		L->info("RayTracingScene staged .snan skyline proxy: world=0x{:08X}, {}/{} skyline meshes, {} coarse tris, {} instances.",
			_loadedSnanWorldId, skylineMeshCount, _snanMeshes.size(), totalCoarseTris, _snanInstances.size());
	}

	bool RayTracingScene::EnsureScratchBuffer(
		winrt::com_ptr<ID3D12Resource>& a_buf,
		std::uint64_t& a_capacity,
		std::uint64_t a_needed,
		std::string_view a_name) noexcept
	{
		const std::uint64_t aligned = AlignUp((std::max<std::uint64_t>)(a_needed, 65536ull), kAlignAs);
		if (a_buf && a_capacity >= aligned) {
			return true;
		}
		if (a_buf) {
			_backend->DeferredRelease().EnqueueObject(a_buf.get(), _backend->NextRetireFenceValue());
			a_buf = nullptr;
		}
		const std::uint64_t growTo = (std::max)(aligned, a_capacity * 2ull);
		a_buf = CreateAsBuffer(_backend->GetD3D12Device(), growTo, D3D12_RESOURCE_STATE_COMMON, a_name);
		if (!a_buf) {
			a_capacity = 0;
			return false;
		}
		a_capacity = growTo;
		return true;
	}

	bool RayTracingScene::EnsureTlasResources(std::uint32_t a_instanceCount) noexcept
	{
		const std::uint32_t needed = (std::max)(512u, (std::min)(kMaxTlasInstances, a_instanceCount));
		if (_tlasCapacityInstances >= needed && _instanceDescsUpload[0] && _instanceMetaUpload[0]) {
			return true;
		}
		const std::uint32_t newCap = (std::min)(kMaxTlasInstances, std::bit_ceil(needed));
		const std::uint64_t retire = _backend->NextRetireFenceValue();
		auto* dev12 = _backend->GetD3D12Device();
		auto& desc = _backend->Descriptors();

		D3D12_HEAP_PROPERTIES upHeap{};
		upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
		D3D12_RESOURCE_DESC dDesc{};
		dDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		dDesc.Height = 1;
		dDesc.DepthOrArraySize = 1;
		dDesc.MipLevels = 1;
		dDesc.SampleDesc.Count = 1;
		dDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

		for (std::uint32_t f = 0; f < kFramesInFlight; ++f) {
			if (_instanceDescsUpload[f]) {
				_instanceDescsUpload[f]->Unmap(0, nullptr);
				_backend->DeferredRelease().EnqueueObject(_instanceDescsUpload[f].get(), retire);
				_instanceDescsUpload[f] = nullptr;
				_instanceDescsMapped[f] = nullptr;
			}
			if (_instanceMetaUpload[f]) {
				_instanceMetaUpload[f]->Unmap(0, nullptr);
				_backend->DeferredRelease().EnqueueObject(_instanceMetaUpload[f].get(), retire);
				_instanceMetaUpload[f] = nullptr;
				_instanceMetaMapped[f] = nullptr;
			}
			if (_instanceMetaSrv[f] != kInvalidDescriptorIndex) {
				desc.FreePersistentDeferred(_instanceMetaSrv[f], _backend->DeferredRelease(), retire);
				_instanceMetaSrv[f] = kInvalidDescriptorIndex;
			}

			dDesc.Width = static_cast<std::uint64_t>(newCap) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
			if (FAILED(dev12->CreateCommittedResource(
					&upHeap, D3D12_HEAP_FLAG_NONE, &dDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(_instanceDescsUpload[f].put())))) {
				return false;
			}
			SetD3D12ObjectName(_instanceDescsUpload[f].get(), "RT/TlasInstanceDescs");
			void* mappedDesc = nullptr;
			if (FAILED(_instanceDescsUpload[f]->Map(0, nullptr, &mappedDesc)) || !mappedDesc) {
				return false;
			}
			_instanceDescsMapped[f] = static_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(mappedDesc);

			dDesc.Width = static_cast<std::uint64_t>(newCap) * sizeof(RtInstanceMeta);
			if (FAILED(dev12->CreateCommittedResource(
					&upHeap, D3D12_HEAP_FLAG_NONE, &dDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(_instanceMetaUpload[f].put())))) {
				return false;
			}
			SetD3D12ObjectName(_instanceMetaUpload[f].get(), "RT/TlasInstanceMeta");
			void* mappedMeta = nullptr;
			if (FAILED(_instanceMetaUpload[f]->Map(0, nullptr, &mappedMeta)) || !mappedMeta) {
				return false;
			}
			_instanceMetaMapped[f] = static_cast<RtInstanceMeta*>(mappedMeta);

			const auto srvAlloc = desc.AllocatePersistent();
			if (!srvAlloc.Valid()) {
				return false;
			}
			D3D12_SHADER_RESOURCE_VIEW_DESC mSrv{};
			mSrv.Format = DXGI_FORMAT_UNKNOWN;
			mSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			mSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			mSrv.Buffer.NumElements = newCap;
			mSrv.Buffer.StructureByteStride = sizeof(RtInstanceMeta);
			dev12->CreateShaderResourceView(_instanceMetaUpload[f].get(), &mSrv, srvAlloc.cpu);
			_instanceMetaSrv[f] = srvAlloc.index;
		}
		_tlasCapacityInstances = newCap;
		return true;
	}

	bool RayTracingScene::EnsureDebugTarget(std::uint32_t a_width, std::uint32_t a_height) noexcept
	{
		if (a_width == 0u || a_height == 0u) {
			return false;
		}
		if (_debugOutTex && _debugOutTex->desc11.Width == a_width && _debugOutTex->desc11.Height == a_height) {
			return true;
		}
		if (_debugOutTex) {
			_debugOutTex->RetireDeferred(_backend->DeferredRelease(), &_backend->Descriptors(), _backend->NextRetireFenceValue());
			_debugOutTex.reset();
		}
		D3D11_TEXTURE2D_DESC td{};
		td.Width = a_width;
		td.Height = a_height;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		_debugOutTex = _backend->CreateSharedChannelTexture(td, "RT/DebugViewOut", SharedOrigin::kD3D11, true);
		return _debugOutTex != nullptr && _debugOutTex->uavIndex12 != kInvalidDescriptorIndex && _debugOutTex->srv11 != nullptr;
	}

	void RayTracingScene::RefreshCanonicalDepthSrv12() noexcept
	{
		ID3D12Resource* res12 = GetCanonicalSceneDepthResource12();
		if (res12 == _cachedCanonDepthRes.get()) {
			return;
		}
		const std::uint64_t retire = _backend->NextRetireFenceValue();
		if (_cachedCanonDepthRes) {
			_backend->DeferredRelease().EnqueueObject(_cachedCanonDepthRes.get(), retire);
			_cachedCanonDepthRes = nullptr;
		}
		if (_canonDepthSrv != kInvalidDescriptorIndex) {
			_backend->Descriptors().FreePersistentDeferred(
				_canonDepthSrv, _backend->DeferredRelease(), retire);
			_canonDepthSrv = kInvalidDescriptorIndex;
		}
		if (!res12) {
			return;
		}
		const auto srvAlloc = _backend->Descriptors().AllocatePersistent();
		if (!srvAlloc.Valid()) {
			return;
		}
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_R32_FLOAT;
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Texture2D.MipLevels = 1;
		_backend->GetD3D12Device()->CreateShaderResourceView(res12, &srv, srvAlloc.cpu);
		_cachedCanonDepthRes.copy_from(res12);
		_canonDepthSrv = srvAlloc.index;
	}

	void RayTracingScene::ProcessCompactionsD3D12(ID3D12GraphicsCommandList4* a_list4) noexcept
	{
		if (_pendingCompactions.empty() || !_compactSizeReadbackBuf) {
			return;
		}
		const std::uint64_t completed = _backend->Queues().CompletedInternalFence();
		std::uint64_t* mapped = nullptr;
		bool mappedOk = false;
		bool anyCompacted = false;

		auto* dev12 = _backend->GetD3D12Device();
		const std::uint64_t retire = _backend->NextRetireFenceValue();
		std::vector<PendingCompaction> remaining;

		for (const auto& pc : _pendingCompactions) {
			if (completed < pc.readyFence) {
				remaining.push_back(pc);
				continue;
			}
			if (!mappedOk) {
				if (FAILED(_compactSizeReadbackBuf->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) || !mapped) {
					remaining.push_back(pc);
					continue;
				}
				mappedOk = true;
			}
			const std::uint64_t compactedSize = AlignUp(mapped[pc.readbackSlot], kAlignAs);
			if (pc.readbackSlot < kCompactionSlots) {
				_compactSlotInUse[pc.readbackSlot] = 0u;
			}
			if (compactedSize == 0u) {
				continue;
			}

			winrt::com_ptr<ID3D12Resource>* targetBuf = nullptr;
			std::uint64_t* uncompBytes = nullptr;
			std::uint64_t* compBytes = nullptr;
			bool* compactedFlag = nullptr;

			if (pc.target == CompactionTarget::kSnan) {
				if (pc.snanMeshIdx < _snanMeshes.size()) {
					auto& m = _snanMeshes[pc.snanMeshIdx];
					if (m.built && !m.compacted && m.blasBuffer) {
						targetBuf = &m.blasBuffer;
						uncompBytes = &m.uncompactedBytes;
						compBytes = &m.compactedBytes;
						compactedFlag = &m.compacted;
					}
				}
			} else if (pc.target == CompactionTarget::kTerrain) {
				if (const auto it = _terrainCells.find(pc.key); it != _terrainCells.end()) {
					auto& tc = it->second;
					if (tc.built && !tc.compacted && tc.blasBuffer) {
						targetBuf = &tc.blasBuffer;
						uncompBytes = &tc.uncompactedBytes;
						compBytes = &tc.compactedBytes;
						compactedFlag = &tc.compacted;
					}
				}
			} else {
				if (const auto it = _assets.find(pc.key); it != _assets.end()) {
					auto& a = it->second;
					if (a.built && !a.compacted && a.blasBuffer) {
						targetBuf = &a.blasBuffer;
						uncompBytes = &a.uncompactedBytes;
						compBytes = &a.compactedBytes;
						compactedFlag = &a.compacted;
					}
				}
			}

			if (!targetBuf || compactedSize >= *uncompBytes) {
				if (compactedFlag) {
					*compactedFlag = true;
				}
				continue;
			}

			auto compactBuf = CreateAsBuffer(dev12, compactedSize, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, "RT/BlasCompact");
			if (!compactBuf) {
				continue;
			}
			a_list4->CopyRaytracingAccelerationStructure(
				compactBuf->GetGPUVirtualAddress(),
				(*targetBuf)->GetGPUVirtualAddress(),
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);

			const std::uint64_t saved = *uncompBytes - compactedSize;
			_compactedBlasBytesTotal = (_compactedBlasBytesTotal >= saved) ? (_compactedBlasBytesTotal - saved) : 0ull;
			*compBytes = compactedSize;
			*compactedFlag = true;
			++_compactedBlasCount;

			_backend->DeferredRelease().EnqueueObject((*targetBuf).get(), retire);
			*targetBuf = std::move(compactBuf);
			anyCompacted = true;
		}

		if (anyCompacted) {
			EmitGlobalUavBarrier(a_list4);
		}
		if (mappedOk) {
			D3D12_RANGE emptyRange{ 0, 0 };
			_compactSizeReadbackBuf->Unmap(0, &emptyRange);
		}
		_pendingCompactions.swap(remaining);
	}

	void RayTracingScene::UploadDynamicShapePositionsD3D12(
		ID3D12GraphicsCommandList4* a_list4,
		std::uint32_t a_frameSlot) noexcept
	{
		if (_actorShapes.empty()) {
			return;
		}
		std::vector<std::uint32_t> touchedChunks;
		for (auto& [geom, shape] : _actorShapes) {
			if (shape.lastSeenFrame != _frameCounter || !shape.isDynamicTriShape || shape.pendingDynPos3.empty()) {
				continue;
			}
			const auto ait = _assets.find(shape.restAssetKey);
			if (ait == _assets.end() || !ait->second.packedInRing || !ait->second.geoAlloc.Valid()) {
				continue;
			}
			auto& restAsset = ait->second;
			if (shape.pendingDynPos3.size() != static_cast<std::size_t>(restAsset.geoAlloc.vertexCount) * 3u) {
				shape.pendingDynPos3.clear();
				continue;
			}
			if (!_ring.UploadCpuPositionsD3D12(
					a_list4, a_frameSlot, restAsset.geoAlloc, shape.pendingDynPos3.data(), /*a_deferFinalTransition=*/true)) {
				continue;
			}
			shape.pendingDynPos3.clear();
			shape.dynPosUploaded = true;
			const std::uint32_t chunkIdx = restAsset.geoAlloc.chunkIndex;
			if (std::ranges::find(touchedChunks, chunkIdx) == touchedChunks.end()) {
				touchedChunks.push_back(chunkIdx);
			}
			if (!shape.isSkinned) {
				if (restAsset.blasBuffer) {
					const std::uint64_t retire = _backend->NextRetireFenceValue();
					_uncompactedBlasBytesTotal = (_uncompactedBlasBytesTotal >= restAsset.uncompactedBytes) ?
					                                 (_uncompactedBlasBytesTotal - restAsset.uncompactedBytes) :
					                                 0ull;
					_compactedBlasBytesTotal = (_compactedBlasBytesTotal >= restAsset.compactedBytes) ?
					                               (_compactedBlasBytesTotal - restAsset.compactedBytes) :
					                               0ull;
					if (restAsset.compacted && _compactedBlasCount > 0u) {
						--_compactedBlasCount;
					}
					_backend->DeferredRelease().EnqueueObject(restAsset.blasBuffer.get(), retire);
					restAsset.blasBuffer = nullptr;
				}
				restAsset.built = false;
				restAsset.compacted = false;
				restAsset.compactRequested = false;
				_pendingBlasKeys.push_back(shape.restAssetKey);
			}
		}
		for (const std::uint32_t chunkIdx : touchedChunks) {
			_ring.TransitionChunk(
				a_list4, chunkIdx,
				D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
				D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}
	}

	void RayTracingScene::BuildPendingBlasD3D12(
		ID3D12GraphicsCommandList4* a_list4,
		std::uint32_t a_frameSlot) noexcept
	{
		auto* dev5 = _backend->GetD3D12Device5();
		std::uint32_t builtThisFrame = 0;
		auto& newPending = _newCompactionsScratch;
		newPending.clear();
		constexpr std::uint64_t kParallelScratchArenaBytes = 8ull * 1024ull * 1024ull;
		std::uint64_t scratchCursor = 0ull;

		auto acquireCompactionSlot = [&]() noexcept -> std::uint32_t {
			for (std::uint32_t probe = 0; probe < kCompactionSlots; ++probe) {
				const std::uint32_t slot = (_compactCursor + probe) % kCompactionSlots;
				if (_compactSlotInUse[slot] == 0u) {
					_compactSlotInUse[slot] = 1u;
					_compactCursor = (slot + 1u) % kCompactionSlots;
					return slot;
				}
			}
			return UINT32_MAX;
		};

		// Drain any previously deferred compaction requests (from >128 BLAS build bursts) now that slots freed up.
		bool emittedDeferredPostbuild = false;
		if (!_deferredCompactions.empty() && _compactSizeUavBuf) {
			std::vector<DeferredCompactionRequest> stillDeferred;
			for (const auto& req : _deferredCompactions) {
				ID3D12Resource* blasRes = nullptr;
				bool* reqFlag = nullptr;
				if (req.target == CompactionTarget::kSnan) {
					if (req.snanMeshIdx < _snanMeshes.size()) {
						auto& m = _snanMeshes[req.snanMeshIdx];
						if (m.built && !m.compacted && !m.compactRequested && m.blasBuffer) {
							blasRes = m.blasBuffer.get();
							reqFlag = &m.compactRequested;
						}
					}
				} else if (req.target == CompactionTarget::kTerrain) {
					if (const auto it = _terrainCells.find(req.key); it != _terrainCells.end()) {
						auto& tc = it->second;
						if (tc.built && !tc.compacted && !tc.compactRequested && tc.blasBuffer) {
							blasRes = tc.blasBuffer.get();
							reqFlag = &tc.compactRequested;
						}
					}
				} else {
					if (const auto it = _assets.find(req.key); it != _assets.end()) {
						auto& a = it->second;
						if (a.built && !a.compacted && !a.compactRequested && a.blasBuffer) {
							blasRes = a.blasBuffer.get();
							reqFlag = &a.compactRequested;
						}
					}
				}
				if (!blasRes) {
					continue;
				}
				const std::uint32_t slot = acquireCompactionSlot();
				if (slot == UINT32_MAX) {
					stillDeferred.push_back(req);
					continue;
				}
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC postInfo{};
				postInfo.InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE;
				postInfo.DestBuffer = _compactSizeUavBuf->GetGPUVirtualAddress() + static_cast<std::uint64_t>(slot) * sizeof(std::uint64_t);
				const D3D12_GPU_VIRTUAL_ADDRESS va = blasRes->GetGPUVirtualAddress();
				a_list4->EmitRaytracingAccelerationStructurePostbuildInfo(&postInfo, 1u, &va);
				*reqFlag = true;
				emittedDeferredPostbuild = true;
				newPending.push_back(PendingCompaction{
					.key = req.key,
					.target = req.target,
					.snanMeshIdx = req.snanMeshIdx,
					.readbackSlot = slot,
					.readyFence = _backend->Queues().LatestInternalFence() + 1ull });
			}
			_deferredCompactions.swap(stillDeferred);
		}

		auto buildOneStaticBlas = [&](
									  const GeometryPoolAllocation& a_geo,
									  bool a_isAlpha,
									  bool a_isIndexed,
									  winrt::com_ptr<ID3D12Resource>& a_outBlas,
									  std::uint64_t& a_outUncomp,
									  std::uint64_t& a_outComp,
									  bool& a_outBuilt,
									  bool& a_outCompactReq,
									  std::uint64_t a_key,
									  CompactionTarget a_target,
									  std::uint32_t a_snanIdx) {
			const auto* chunk = _ring.GetChunk(a_geo.chunkIndex);
			if (!chunk || !chunk->posBuf) {
				return;
			}
			D3D12_RAYTRACING_GEOMETRY_DESC geomDesc{};
			geomDesc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
			geomDesc.Flags = a_isAlpha ? D3D12_RAYTRACING_GEOMETRY_FLAG_NONE : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
			geomDesc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
			geomDesc.Triangles.VertexCount = a_geo.vertexCount;
			geomDesc.Triangles.VertexBuffer.StartAddress =
				chunk->posBuf->GetGPUVirtualAddress() + static_cast<std::uint64_t>(a_geo.vertexBase) * 12ull;
			geomDesc.Triangles.VertexBuffer.StrideInBytes = 12;
			if (a_isIndexed && a_geo.indexBase != 0xFFFFFFFFu && a_geo.indexCount >= 3u && chunk->idxBuf) {
				geomDesc.Triangles.IndexFormat = DXGI_FORMAT_R16_UINT;
				geomDesc.Triangles.IndexCount = a_geo.indexCount;
				geomDesc.Triangles.IndexBuffer =
					chunk->idxBuf->GetGPUVirtualAddress() + static_cast<std::uint64_t>(a_geo.indexBase) * 2ull;
			} else {
				geomDesc.Triangles.IndexFormat = DXGI_FORMAT_UNKNOWN;
				geomDesc.Triangles.IndexCount = 0;
				geomDesc.Triangles.IndexBuffer = 0;
			}

			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
			inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
			inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE |
			               D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
			inputs.NumDescs = 1;
			inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			inputs.pGeometryDescs = &geomDesc;

			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
			dev5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);
			if (prebuild.ResultDataMaxSizeInBytes == 0u) {
				return;
			}
			const std::uint64_t alignedNeed = AlignUp((std::max<std::uint64_t>)(prebuild.ScratchDataSizeInBytes, kAlignAs), kAlignAs);
			if (!_blasScratch || (scratchCursor + alignedNeed) > _blasScratchBytes) {
				if (scratchCursor > 0ull) {
					EmitGlobalUavBarrier(a_list4);
					scratchCursor = 0ull;
				}
				const std::uint64_t wantCap = (std::max<std::uint64_t>)(alignedNeed, kParallelScratchArenaBytes);
				if (!EnsureScratchBuffer(_blasScratch, _blasScratchBytes, wantCap, "RT/BlasScratch")) {
					return;
				}
			}
			const char* blasName = a_target == CompactionTarget::kSnan    ? "RT/SnanBlas" :
			                       a_target == CompactionTarget::kTerrain ? "RT/TerrainBlas" :
			                                                                "RT/StaticBlas";
			a_outBlas = CreateAsBuffer(
				dev5, prebuild.ResultDataMaxSizeInBytes,
				D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, blasName);
			if (!a_outBlas) {
				return;
			}

			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDesc{};
			buildDesc.DestAccelerationStructureData = a_outBlas->GetGPUVirtualAddress();
			buildDesc.Inputs = inputs;
			buildDesc.ScratchAccelerationStructureData = _blasScratch->GetGPUVirtualAddress() + scratchCursor;
			scratchCursor += alignedNeed;

			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC postInfo{};
			const std::uint32_t postSlot = _compactSizeUavBuf ? acquireCompactionSlot() : UINT32_MAX;
			if (postSlot != UINT32_MAX) {
				postInfo.InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE;
				postInfo.DestBuffer = _compactSizeUavBuf->GetGPUVirtualAddress() + static_cast<std::uint64_t>(postSlot) * sizeof(std::uint64_t);
			}

			a_list4->BuildRaytracingAccelerationStructure(&buildDesc, postSlot != UINT32_MAX ? 1u : 0u, postSlot != UINT32_MAX ? &postInfo : nullptr);

			const std::uint64_t allocBytes = AlignUp(prebuild.ResultDataMaxSizeInBytes, kAlignAs);
			a_outUncomp = allocBytes;
			a_outComp = allocBytes;
			a_outBuilt = true;
			if (a_target == CompactionTarget::kSnan) {
				++_snanBuiltCount;
			}
			_uncompactedBlasBytesTotal += allocBytes;
			_compactedBlasBytesTotal += allocBytes;

			if (postSlot != UINT32_MAX) {
				a_outCompactReq = true;
				newPending.push_back(PendingCompaction{
					.key = a_key,
					.target = a_target,
					.snanMeshIdx = a_snanIdx,
					.readbackSlot = postSlot,
					.readyFence = _backend->Queues().LatestInternalFence() + 1ull });
			} else if (_compactSizeUavBuf) {
				_deferredCompactions.push_back(DeferredCompactionRequest{
					.key = a_key,
					.target = a_target,
					.snanMeshIdx = a_snanIdx });
			}
			++builtThisFrame;
		};

		// 1. Build newly unpacked static / alpha / moving BLAS from zero-scan _pendingBlasKeys queue!
		if (!_pendingBlasKeys.empty()) {
			auto& remaining = _pendingRemainingKeys;
			remaining.clear();
			for (std::size_t idx = 0; idx < _pendingBlasKeys.size(); ++idx) {
				const std::uint64_t key = _pendingBlasKeys[idx];
				const auto it = _assets.find(key);
				if (it == _assets.end()) {
					continue;
				}
				auto& asset = it->second;
				if (asset.built || asset.refCount == 0u ||
					(asset.pendingPackJob.attrOffsetsAndFlags & kPackFlagSkinned) != 0u) {
					continue;
				}
				if (!asset.packedInRing || !asset.geoAlloc.Valid() || builtThisFrame >= kMaxStaticBuildsPerFrame) {
					remaining.push_back(key);
					continue;
				}
				buildOneStaticBlas(
					asset.geoAlloc, asset.isAlphaTest, asset.isIndexed,
					asset.blasBuffer, asset.uncompactedBytes, asset.compactedBytes,
					asset.built, asset.compactRequested, key, CompactionTarget::kAsset, 0);
			}
			_pendingBlasKeys.swap(remaining);
		}

		// 1b & 2: Batch ALL CPU geometry uploads (near 5x5 terrain + visible .snan skyline) FIRST while chunks
		// stay in COPY_DEST, then emit ONE single TransitionChunk per touched chunk, and build all BLASes in parallel!
		// Eliminates up to 178 serializing COPY_DEST <-> NON_PIXEL_SHADER_RESOURCE barriers during cell streaming.
		std::vector<std::uint64_t> uploadedTerrainKeys;
		std::vector<std::uint32_t> uploadedSnanIndices;
		std::vector<std::uint32_t> touchedChunks;
		auto markChunkTouched = [&](std::uint32_t a_chunkIdx) {
			if (std::ranges::find(touchedChunks, a_chunkIdx) == touchedChunks.end()) {
				touchedChunks.push_back(a_chunkIdx);
			}
		};

		for (const std::uint64_t key : _activeTerrainKeys) {
			const auto it = _terrainCells.find(key);
			if (it == _terrainCells.end()) {
				continue;
			}
			auto& tc = it->second;
			if (tc.built || tc.cpuIdx.size() < 3u || tc.cpuPos3.size() < 9u) {
				continue;
			}
			const std::uint32_t vCnt = static_cast<std::uint32_t>(tc.cpuPos3.size() / 3u);
			const std::uint32_t iCnt = static_cast<std::uint32_t>(tc.cpuIdx.size());
			tc.geoAlloc = _ring.AllocateChunkSpace(vCnt, iCnt, /*a_skinned=*/false);
			if (!tc.geoAlloc.Valid()) {
				break;
			}
			if (!_ring.UploadCpuGeometryD3D12(
					a_list4, a_frameSlot, tc.geoAlloc,
					tc.cpuPos3.data(), tc.cpuAttr2.data(), tc.cpuIdx.data(), /*a_deferFinalTransition=*/true)) {
				break;
			}
			tc.cpuPos3.clear();
			tc.cpuPos3.shrink_to_fit();
			tc.cpuAttr2.clear();
			tc.cpuAttr2.shrink_to_fit();
			tc.cpuIdx.clear();
			tc.cpuIdx.shrink_to_fit();
			markChunkTouched(tc.geoAlloc.chunkIndex);
			uploadedTerrainKeys.push_back(key);
		}

		if (!_vramBudgetTight) {
			std::uint32_t snanQueued = 0;
			for (std::uint32_t i = 0; i < _snanMeshes.size() && snanQueued < kMaxSnanBuildsPerFrame; ++i) {
				auto& sm = _snanMeshes[i];
				if (!sm.requested || sm.built || sm.cpuIdx.size() < 3u || sm.cpuPos3.size() < 9u) {
					continue;
				}
				const std::uint32_t vCnt = static_cast<std::uint32_t>(sm.cpuPos3.size() / 3u);
				const std::uint32_t iCnt = static_cast<std::uint32_t>(sm.cpuIdx.size());
				sm.geoAlloc = _ring.AllocateChunkSpace(vCnt, iCnt, /*a_skinned=*/false);
				if (!sm.geoAlloc.Valid()) {
					break;
				}
				if (!_ring.UploadCpuGeometryD3D12(
						a_list4, a_frameSlot, sm.geoAlloc,
						sm.cpuPos3.data(), sm.cpuAttr2.data(), sm.cpuIdx.data(), /*a_deferFinalTransition=*/true)) {
					break;
				}
				sm.cpuPos3.clear();
				sm.cpuPos3.shrink_to_fit();
				sm.cpuAttr2.clear();
				sm.cpuAttr2.shrink_to_fit();
				sm.cpuIdx.clear();
				sm.cpuIdx.shrink_to_fit();
				sm.uploaded = true;
				markChunkTouched(sm.geoAlloc.chunkIndex);
				uploadedSnanIndices.push_back(i);
				++snanQueued;
			}
		}

		for (const std::uint32_t chunkIdx : touchedChunks) {
			_ring.TransitionChunk(
				a_list4, chunkIdx,
				D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
				D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}

		for (const std::uint64_t key : uploadedTerrainKeys) {
			if (const auto it = _terrainCells.find(key); it != _terrainCells.end()) {
				auto& tc = it->second;
				buildOneStaticBlas(
					tc.geoAlloc, /*a_isAlpha=*/false, /*a_isIndexed=*/true,
					tc.blasBuffer, tc.uncompactedBytes, tc.compactedBytes,
					tc.built, tc.compactRequested, key, CompactionTarget::kTerrain, 0);
			}
		}
		for (const std::uint32_t i : uploadedSnanIndices) {
			auto& sm = _snanMeshes[i];
			// Distant .snan proxies carry no alpha cutout slice (0xFFFF), so always build OPAQUE
			// to keep hardware RayQuery traversal 100% inline with zero any-hit shader breakouts.
			buildOneStaticBlas(
				sm.geoAlloc, /*a_isAlpha=*/false, /*a_isIndexed=*/true,
				sm.blasBuffer, sm.uncompactedBytes, sm.compactedBytes,
				sm.built, sm.compactRequested, 0ull, CompactionTarget::kSnan, i);
		}

		// Flush all parallel BLAS builds + postbuild compaction writes with ONE single UAV barrier!
		if (scratchCursor > 0ull || emittedDeferredPostbuild) {
			EmitGlobalUavBarrier(a_list4);
		}

		// Copy ONLY newly written postbuild compacted size slots from UAV -> READBACK (never overwrites unread in-flight slots!).
		if (!newPending.empty()) {
			D3D12_RESOURCE_BARRIER toCopy{};
			toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			toCopy.Transition.pResource = _compactSizeUavBuf.get();
			toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
			toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			a_list4->ResourceBarrier(1, &toCopy);

			for (const auto& np : newPending) {
				const std::uint64_t byteOff = static_cast<std::uint64_t>(np.readbackSlot) * sizeof(std::uint64_t);
				a_list4->CopyBufferRegion(
					_compactSizeReadbackBuf.get(), byteOff,
					_compactSizeUavBuf.get(), byteOff, sizeof(std::uint64_t));
			}

			D3D12_RESOURCE_BARRIER toUav = toCopy;
			toUav.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
			toUav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			a_list4->ResourceBarrier(1, &toUav);

			for (const auto& np : newPending) {
				_pendingCompactions.push_back(np);
			}
		}
	}

	void RayTracingScene::UpdateDynamicActorsD3D12(
		ID3D12GraphicsCommandList4* a_list4,
		std::uint32_t a_frameSlot) noexcept
	{
		if (_actorShapes.empty() || _frameBonePaletteFloat4s.empty() || !_bonePaletteMapped[a_frameSlot]) {
			return;
		}
		const std::size_t copyBytes = (std::min<std::size_t>)(_frameBonePaletteFloat4s.size() * sizeof(float),
			static_cast<std::size_t>(_bonePaletteCapacityRows) * 16u);
		std::memcpy(_bonePaletteMapped[a_frameSlot], _frameBonePaletteFloat4s.data(), copyBytes);

		auto* dev5 = _backend->GetD3D12Device5();
		auto& toRefit = _refitWorkList;
		toRefit.clear();
		if (toRefit.capacity() < _actorShapes.size()) {
			toRefit.reserve(_actorShapes.size());
		}

		// 1. Dispatch SM6.6 GPU skinning for all active skinned actor shapes whose rest geometry has arrived.
		for (auto& [geom, shape] : _actorShapes) {
			if (shape.lastSeenFrame != _frameCounter || !shape.isSkinned || shape.boneCount == 0u) {
				continue;
			}
			if (shape.isDynamicTriShape && !shape.dynPosUploaded) {
				continue;
			}
			const auto ait = _assets.find(shape.restAssetKey);
			if (ait == _assets.end() || !ait->second.packedInRing || !ait->second.geoAlloc.Valid()) {
				continue;
			}
			const auto& restAlloc = ait->second.geoAlloc;
			if (!shape.dynAlloc.Valid()) {
				// Allocate dynamic Pos/Attr slice (index buffer is shared directly from restAlloc!).
				shape.dynAlloc = _ring.AllocateChunkSpace(restAlloc.vertexCount, 0u, /*a_skinned=*/false);
				if (!shape.dynAlloc.Valid()) {
					continue;
				}
			}
			_ring.DispatchSkinActorD3D12(
				a_list4, restAlloc, shape.dynAlloc,
				_bonePaletteSrv[a_frameSlot], shape.bonePaletteOffsetFloat4, shape.boneCount);
			toRefit.push_back(&shape);
		}

		if (toRefit.empty()) {
			return;
		}

		// 2. Transition dynamic chunks UAV -> NON_PIXEL_SHADER_RESOURCE before BLAS build/refit.
		for (auto* shape : toRefit) {
			_ring.TransitionChunk(
				a_list4, shape->dynAlloc.chunkIndex,
				D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
				D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}
		EmitGlobalUavBarrier(a_list4);

		// 3. Parallel Build / PERFORM_UPDATE Refit for all active actor shapes using disjoint scratch offsets (1 barrier total!).
		constexpr std::uint64_t kParallelRefitArenaBytes = 8ull * 1024ull * 1024ull;
		std::uint64_t refitScratchCursor = 0ull;
		for (auto* shape : toRefit) {
			const auto ait = _assets.find(shape->restAssetKey);
			if (ait == _assets.end()) {
				continue;
			}
			const auto& restAlloc = ait->second.geoAlloc;
			const auto* dynChunk = _ring.GetChunk(shape->dynAlloc.chunkIndex);
			const auto* restChunk = _ring.GetChunk(restAlloc.chunkIndex);
			if (!dynChunk || !restChunk || !dynChunk->posBuf || !restChunk->idxBuf) {
				continue;
			}

			D3D12_RAYTRACING_GEOMETRY_DESC geomDesc{};
			geomDesc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
			geomDesc.Flags = shape->isAlphaTest ? D3D12_RAYTRACING_GEOMETRY_FLAG_NONE : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
			geomDesc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
			geomDesc.Triangles.VertexCount = shape->dynAlloc.vertexCount;
			geomDesc.Triangles.VertexBuffer.StartAddress =
				dynChunk->posBuf->GetGPUVirtualAddress() + static_cast<std::uint64_t>(shape->dynAlloc.vertexBase) * 12ull;
			geomDesc.Triangles.VertexBuffer.StrideInBytes = 12;
			geomDesc.Triangles.IndexFormat = DXGI_FORMAT_R16_UINT;
			geomDesc.Triangles.IndexCount = restAlloc.indexCount;
			geomDesc.Triangles.IndexBuffer =
				restChunk->idxBuf->GetGPUVirtualAddress() + static_cast<std::uint64_t>(restAlloc.indexBase) * 2ull;

			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
			inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
			inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
			               D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
			if (shape->blasBuiltOnce && shape->blasBuffer) {
				inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
			}
			inputs.NumDescs = 1;
			inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			inputs.pGeometryDescs = &geomDesc;

			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
			dev5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);
			const std::uint64_t neededResultBytes = AlignUp(prebuild.ResultDataMaxSizeInBytes, kAlignAs);
			const bool needRealloc = !shape->blasBuffer || shape->blasBytes < neededResultBytes;
			if (needRealloc && shape->blasBuiltOnce) {
				shape->blasBuiltOnce = false;
				inputs.Flags &= ~D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
				dev5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);
			}
			const std::uint64_t neededScratch = shape->blasBuiltOnce ?
			                                        prebuild.UpdateScratchDataSizeInBytes :
			                                        prebuild.ScratchDataSizeInBytes;
			const std::uint64_t alignedNeed = AlignUp((std::max<std::uint64_t>)(neededScratch, kAlignAs), kAlignAs);
			if (!_blasScratch || (refitScratchCursor + alignedNeed) > _blasScratchBytes) {
				if (refitScratchCursor > 0ull) {
					EmitGlobalUavBarrier(a_list4);
					refitScratchCursor = 0ull;
				}
				const std::uint64_t wantCap = (std::max<std::uint64_t>)(alignedNeed, kParallelRefitArenaBytes);
				if (!EnsureScratchBuffer(_blasScratch, _blasScratchBytes, wantCap, "RT/BlasScratch")) {
					continue;
				}
			}
			if (needRealloc) {
				if (shape->blasBuffer) {
					const std::uint64_t retire = _backend->NextRetireFenceValue();
					_uncompactedBlasBytesTotal = (_uncompactedBlasBytesTotal >= shape->blasBytes) ?
					                                 (_uncompactedBlasBytesTotal - shape->blasBytes) :
					                                 0ull;
					_compactedBlasBytesTotal = (_compactedBlasBytesTotal >= shape->blasBytes) ?
					                               (_compactedBlasBytesTotal - shape->blasBytes) :
					                               0ull;
					_backend->DeferredRelease().EnqueueObject(shape->blasBuffer.get(), retire);
					shape->blasBuffer = nullptr;
					shape->blasBytes = 0;
				}
				shape->blasBuffer = CreateAsBuffer(
					dev5, prebuild.ResultDataMaxSizeInBytes,
					D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, "RT/DynamicActorBlas");
				if (!shape->blasBuffer) {
					continue;
				}
				shape->blasBytes = AlignUp(prebuild.ResultDataMaxSizeInBytes, kAlignAs);
				_uncompactedBlasBytesTotal += shape->blasBytes;
				_compactedBlasBytesTotal += shape->blasBytes;
			}

			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDesc{};
			buildDesc.DestAccelerationStructureData = shape->blasBuffer->GetGPUVirtualAddress();
			if (shape->blasBuiltOnce) {
				buildDesc.SourceAccelerationStructureData = shape->blasBuffer->GetGPUVirtualAddress();
			}
			buildDesc.Inputs = inputs;
			buildDesc.ScratchAccelerationStructureData = _blasScratch->GetGPUVirtualAddress() + refitScratchCursor;
			refitScratchCursor += alignedNeed;
			a_list4->BuildRaytracingAccelerationStructure(&buildDesc, 0, nullptr);
			shape->blasBuiltOnce = true;
		}
		if (refitScratchCursor > 0ull) {
			EmitGlobalUavBarrier(a_list4);
		}
	}

	void RayTracingScene::BuildTlasD3D12(
		ID3D12GraphicsCommandList4* a_list4,
		std::uint32_t a_frameSlot,
		const engine::WorldCameraRecord& a_camera,
		const SnanSceneDescriptor* a_snanInfo) noexcept
	{
		const auto camPos = engine::CameraWorldOrigin(a_camera);
		const auto* pcam = RE::PlayerCamera::GetSingleton();
		const bool isFirstPerson = pcam && pcam->currentState && pcam->currentState->id == RE::CameraState::kFirstPerson;

		auto& descs = _tlasDescs;
		auto& metas = _tlasMetas;
		descs.clear();
		metas.clear();
		const std::size_t wantCap = (std::min<std::size_t>)(kMaxTlasInstances, _staticSlots.size() + _extraLeaves.size() + _actorShapes.size() + 2048u);
		if (descs.capacity() < wantCap) {
			descs.reserve(wantCap);
			metas.reserve(wantCap);
		}

		auto pushInstance = [&](
								const float (&a_xform)[3][4],
								D3D12_GPU_VIRTUAL_ADDRESS a_blasVA,
								std::uint8_t a_mask,
								RtLayerKind a_kind,
								bool a_isTwoSided,
								bool a_isAlpha,
								bool a_isIndexed,
								bool a_worldSpaceVerts,
								std::uint32_t a_materialId,
								const GeometryPoolAllocation& a_posAttrGeo,
								const GeometryPoolAllocation& a_idxGeo) {
			if (descs.size() >= kMaxTlasInstances || a_blasVA == 0) {
				return;
			}
			const auto* posChunk = _ring.GetChunk(a_posAttrGeo.chunkIndex);
			const auto* idxChunk = _ring.GetChunk(a_idxGeo.chunkIndex);
			if (!posChunk) {
				return;
			}
			const std::uint32_t instId = static_cast<std::uint32_t>(descs.size());
			D3D12_RAYTRACING_INSTANCE_DESC d{};
			std::memcpy(d.Transform, a_xform, sizeof(d.Transform));
			d.InstanceID = instId & 0x00FFFFFFu;
			d.InstanceMask = a_mask;
			d.InstanceContributionToHitGroupIndex = 0;
			d.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
			if (a_isTwoSided) {
				d.Flags |= D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
			}
			// Keep hardware RayQuery 100% inline on RT cores whenever an instance has no baked alpha-cutout slice
			// (opaque meshes, atlas-overflow meshes, or slices still pending extraction), preventing thousands of
			// useless software TestAlphaCutoutHit() breakouts in dense Boston scenes!
			const bool activeAlphaCutout = a_isAlpha && _materials.HasValidAlphaSlice(a_materialId);
			if (activeAlphaCutout) {
				_materials.TouchAlphaSlice(a_materialId);
			} else {
				d.Flags |= D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OPAQUE;
			}
			// FO4 maps right-handed world space (East, North, Up) to left-handed view space via a reflection
			// (det(View) = -1). Consequently, FO4 meshes and TESObjectLAND triangles with outward normal
			// cross_RH(v1-v0, v2-v0) facing the camera satisfy dot(Ng, rayDir) < 0 in world space, which
			// matches D3D12 DXR default front-face winding (NO TRIANGLE_FRONT_COUNTERCLOCKWISE flag).
			d.AccelerationStructure = a_blasVA;
			descs.push_back(d);

			RtInstanceMeta m{};
			m.vertexBase = a_posAttrGeo.vertexBase;
			m.indexBase = a_isIndexed ? a_idxGeo.indexBase : 0xFFFFFFFFu;
			m.materialId = a_materialId;
			m.flagsAndKind =
				(static_cast<std::uint32_t>(a_kind) & 0xFu) |
				(a_isTwoSided ? (1u << 4) : 0u) |
				(activeAlphaCutout ? (1u << 5) : 0u) |
				(a_isIndexed ? (1u << 6) : 0u) |
				(a_worldSpaceVerts ? (1u << 7) : 0u);
			m.posBufSrv = posChunk->posSrv;
			m.attrBufSrv = posChunk->attrSrv;
			m.idxBufSrv = idxChunk ? idxChunk->idxSrv : kInvalidDescriptorIndex;
			m.triCount = a_isIndexed ? (a_idxGeo.indexCount / 3u) : (a_posAttrGeo.vertexCount / 3u);
			metas.push_back(m);
		};

		// Layer 0 & 1: Static World + Core Alpha-Test (O4-2: direct cachedAsset* -> 0 hash lookups/frame;
		// v1.1: amortized 1/8-slice IsAncestorAppCulled walk cuts 3000+ parent-chain pointer chases/frame by 8x!)
		const std::uint32_t cullSlice = static_cast<std::uint32_t>(_frameCounter & 7u);
		for (std::size_t slotIdx = 0; slotIdx < _staticSlots.size(); ++slotIdx) {
			auto& s = _staticSlots[slotIdx];
			if (!s.active || !s.cachedAsset) {
				continue;
			}
			const auto& a = *s.cachedAsset;
			if (!a.built || !a.blasBuffer) {
				continue;
			}
			if (s.geometry) {
				if (!s.culledChecked || ((slotIdx & 7u) == cullSlice)) {
					s.cachedCulled = IsAncestorAppCulled(*s.geometry);
					s.culledChecked = true;
				}
				if (s.cachedCulled) {
					continue;
				}
			}
			const std::uint8_t instMask = s.castsShadows ?
			                                  (s.isAlphaTest ? kRtMaskAlphaTest : kRtMaskStatic) :
			                                  kRtMaskNonShadowCaster;
			pushInstance(
				s.transform3x4,
				a.blasBuffer->GetGPUVirtualAddress(),
				instMask,
				s.isAlphaTest ? RtLayerKind::kAlphaTest : RtLayerKind::kStatic,
				s.isTwoSided, s.isAlphaTest, a.isIndexed, false,
				s.materialId, a.geoAlloc, a.geoAlloc);
		}

		// Layer 1b & 2: Extra kTreeAnim foliage & kMoving doors/elevators (live 3x4 transform every frame!)
		for (const auto& [geom, leaf] : _extraLeaves) {
			if (!leaf.geometry || !leaf.cachedAsset) {
				continue;
			}
			const auto& a = *leaf.cachedAsset;
			if (!a.built || !a.blasBuffer) {
				continue;
			}
			if (IsAncestorAppCulled(*leaf.geometry)) {
				continue;
			}
			float liveXform[3][4]{};
			FillTransform3x4FromNiTransform(liveXform, leaf.geometry->world);
			const std::uint8_t instMask = leaf.castsShadows ?
			                                  (leaf.isMoving ? kRtMaskMoving : kRtMaskAlphaTest) :
			                                  kRtMaskNonShadowCaster;
			pushInstance(
				liveXform,
				a.blasBuffer->GetGPUVirtualAddress(),
				instMask,
				leaf.isMoving ? RtLayerKind::kMoving : RtLayerKind::kAlphaTest,
				leaf.isTwoSided, leaf.isAlphaTest, a.isIndexed, false,
				leaf.materialId, a.geoAlloc, a.geoAlloc);
		}

		// Layer 3: Player & nearby visible NPCs (actor-origin-relative dynamic refit BLAS + rigid attachments)
		for (const auto& [geom, shape] : _actorShapes) {
			if (shape.lastSeenFrame != _frameCounter) {
				continue;
			}
			const auto ait = _assets.find(shape.restAssetKey);
			if (ait == _assets.end()) {
				continue;
			}
			const std::uint8_t mask = (shape.isPlayer && isFirstPerson) ? kRtMaskFirstPersonPlayer :
			                          shape.castsShadows                ? kRtMaskDynamicActor :
			                                                              kRtMaskNonShadowCaster;
			if (shape.isSkinned) {
				if (!shape.blasBuiltOnce || !shape.blasBuffer || !shape.dynAlloc.Valid() || shape.boneCount == 0u) {
					continue;
				}
				float actorXform[3][4]{};
				FillIdentity3x4(actorXform);
				actorXform[0][3] = shape.skinOrigin.x;
				actorXform[1][3] = shape.skinOrigin.y;
				actorXform[2][3] = shape.skinOrigin.z;
				pushInstance(
					actorXform,
					shape.blasBuffer->GetGPUVirtualAddress(),
					mask, RtLayerKind::kDynamicActor,
					shape.isTwoSided, shape.isAlphaTest, /*a_isIndexed=*/true, /*a_worldSpaceVerts=*/false,
					shape.materialId, shape.dynAlloc, ait->second.geoAlloc);
			} else {
				const auto& a = ait->second;
				if (!a.built || !a.blasBuffer) {
					continue;
				}
				pushInstance(
					shape.rigidTransform3x4,
					a.blasBuffer->GetGPUVirtualAddress(),
					mask, RtLayerKind::kDynamicActor,
					shape.isTwoSided, shape.isAlphaTest, a.isIndexed, false,
					shape.materialId, a.geoAlloc, a.geoAlloc);
			}
		}

		// Layer 0b: Near 5x5 Exterior TESObjectLAND Terrain BLAS (strictly skipped in interiors to prevent outdoor leakage!)
		const auto* tes = RE::TES::GetSingleton();
		const bool inInterior = tes != nullptr && tes->interiorCell != nullptr;
		if (!inInterior && !_activeTerrainKeys.empty()) {
			for (const std::uint64_t key : _activeTerrainKeys) {
				const auto it = _terrainCells.find(key);
				if (it == _terrainCells.end() || !it->second.built || !it->second.blasBuffer) {
					continue;
				}
				const auto& tc = it->second;
				float xform[3][4]{};
				FillIdentity3x4(xform);
				xform[0][3] = static_cast<float>(tc.cellX) * 4096.0f;
				xform[1][3] = static_cast<float>(tc.cellY) * 4096.0f;
				pushInstance(
					xform,
					tc.blasBuffer->GetGPUVirtualAddress(),
					kRtMaskStatic, RtLayerKind::kStatic,
					/*a_isTwoSided=*/false, /*a_isAlpha=*/false, /*a_isIndexed=*/true, /*a_worldSpaceVerts=*/false,
					_terrainMaterialId, tc.geoAlloc, tc.geoAlloc);
			}
		}

		// Layer 4: Distant .snan skyline proxy (v1.1 cached visible list: avoids scanning tens of thousands of
		// instances on CPU every frame; refreshes on >12 m camera move, cellMask change, offset change, or new .snan BLAS!)
		if (!inInterior && a_snanInfo && a_snanInfo->activeThisFrame && !_snanInstances.empty()) {
			const float ox = a_snanInfo->worldOffset.x;
			const float oy = a_snanInfo->worldOffset.y;
			const float oz = a_snanInfo->worldOffset.z;

			std::uint64_t maskHash = 0xCBF29CE484222325ull;
			if (a_snanInfo->loadedCellMask) {
				const auto* words64 = reinterpret_cast<const std::uint64_t*>(a_snanInfo->loadedCellMask->data());
				for (std::size_t wi = 0; wi < (a_snanInfo->loadedCellMask->size() / 2u); ++wi) {
					if (words64[wi] != 0ull) {
						maskHash ^= words64[wi] + (wi * 0x9E3779B97F4A7C15ull);
						maskHash *= 0x100000001B3ull;
					}
				}
			}

			const float cdx = camPos.x - _snanSkylineCacheCam.x;
			const float cdy = camPos.y - _snanSkylineCacheCam.y;
			const float cdz = camPos.z - _snanSkylineCacheCam.z;
			constexpr float kCacheMoveThreshSq = 840.0f * 840.0f;  // 12 m
			const bool offsetChanged =
				(ox != _snanSkylineCacheOffset.x) || (oy != _snanSkylineCacheOffset.y) || (oz != _snanSkylineCacheOffset.z);
			const bool needRebuildCache =
				!_snanSkylineCacheValid ||
				offsetChanged ||
				(maskHash != _snanSkylineCacheMaskHash) ||
				(_snanBuiltCount != _snanSkylineCacheBuiltCount) ||
				((cdx * cdx + cdy * cdy + cdz * cdz) > kCacheMoveThreshSq);

			if (needRebuildCache) {
				_cachedSnanVisibleIndices.clear();
				const float maxD2 = kMaxSnanInstanceDistUnits * kMaxSnanInstanceDistUnits;
				const float minAngSq = kMinSnanAngularSize * kMinSnanAngularSize;
				for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(_snanInstances.size()); ++i) {
					if (_cachedSnanVisibleIndices.size() >= kMaxSnanTlasInstances) {
						break;
					}
					const auto& si = _snanInstances[i];
					if (a_snanInfo->loadedCellMask) {
						const std::uint32_t cx = si.cellPacked & 0xFFFFu;
						const std::uint32_t cy = (si.cellPacked >> 16u) & 0xFFFFu;
						if (cx < cs::nanite::kCellGridDim && cy < cs::nanite::kCellGridDim) {
							const std::uint32_t bitIdx = cy * cs::nanite::kCellGridDim + cx;
							if (((*a_snanInfo->loadedCellMask)[bitIdx >> 5u] & (1u << (bitIdx & 31u))) != 0u) {
								continue;
							}
						}
					}
					const float wx = si.sphere[0] - ox;
					const float wy = si.sphere[1] - oy;
					const float wz = si.sphere[2] - oz;
					const float dx = wx - camPos.x;
					const float dy = wy - camPos.y;
					const float dz = wz - camPos.z;
					const float d2 = dx * dx + dy * dy + dz * dz;
					const float rad = si.sphere[3];
					if (d2 > maxD2 || (rad * rad) < d2 * minAngSq) {
						continue;
					}
					auto& sm = _snanMeshes[si.meshId];
					if (!sm.built || !sm.blasBuffer) {
						sm.requested = true;
						continue;
					}
					_cachedSnanVisibleIndices.push_back(i);
				}
				_snanSkylineCacheValid = true;
				_snanSkylineCacheCam = { camPos.x, camPos.y, camPos.z };
				_snanSkylineCacheOffset = { ox, oy, oz };
				_snanSkylineCacheMaskHash = maskHash;
				_snanSkylineCacheBuiltCount = _snanBuiltCount;
			}

			for (const std::uint32_t idx : _cachedSnanVisibleIndices) {
				if (descs.size() >= kMaxTlasInstances || idx >= _snanInstances.size()) {
					break;
				}
				const auto& si = _snanInstances[idx];
				const auto& sm = _snanMeshes[si.meshId];
				if (!sm.built || !sm.blasBuffer) {
					continue;
				}
				float xform[3][4]{};
				std::memcpy(xform, si.transform3x4, sizeof(xform));
				xform[0][3] -= ox;
				xform[1][3] -= oy;
				xform[2][3] -= oz;
				pushInstance(
					xform,
					sm.blasBuffer->GetGPUVirtualAddress(),
					kRtMaskDistantSnan, RtLayerKind::kDistantSnan,
					sm.isTwoSided, /*a_isAlpha=*/false, /*a_isIndexed=*/true, false,
					sm.materialId, sm.geoAlloc, sm.geoAlloc);
			}
		}

		const auto instCount = static_cast<std::uint32_t>(descs.size());
		_lastInstanceCount = instCount;
		if (instCount == 0u) {
			_tlasValid = false;
			return;
		}
		if (!EnsureTlasResources(instCount)) {
			_tlasValid = false;
			return;
		}

		std::memcpy(_instanceDescsMapped[a_frameSlot], descs.data(), static_cast<std::size_t>(instCount) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
		std::memcpy(_instanceMetaMapped[a_frameSlot], metas.data(), static_cast<std::size_t>(instCount) * sizeof(RtInstanceMeta));
		_activeInstanceMetaSrv = _instanceMetaSrv[a_frameSlot];

		auto* dev5 = _backend->GetD3D12Device5();
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
		inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
		inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
		inputs.NumDescs = instCount;
		inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
		inputs.InstanceDescs = _instanceDescsUpload[a_frameSlot]->GetGPUVirtualAddress();

		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
		dev5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);
		if (prebuild.ResultDataMaxSizeInBytes == 0u ||
			!EnsureScratchBuffer(_tlasScratch, _tlasScratchBytes, prebuild.ScratchDataSizeInBytes, "RT/TlasScratch")) {
			_tlasValid = false;
			return;
		}

		const std::uint64_t neededTlas = AlignUp(prebuild.ResultDataMaxSizeInBytes, kAlignAs);
		if (!_tlasBuffer || _tlasBufferBytes < neededTlas) {
			if (_tlasBuffer) {
				_backend->DeferredRelease().EnqueueObject(_tlasBuffer.get(), _backend->NextRetireFenceValue());
				_tlasBuffer = nullptr;
			}
			const std::uint64_t growTo = (std::max)(neededTlas, _tlasBufferBytes * 2ull);
			_tlasBuffer = CreateAsBuffer(dev5, growTo, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, "RT/SceneTLAS");
			if (!_tlasBuffer) {
				_tlasBufferBytes = 0;
				_tlasValid = false;
				return;
			}
			_tlasBufferBytes = growTo;
		}

		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDesc{};
		buildDesc.DestAccelerationStructureData = _tlasBuffer->GetGPUVirtualAddress();
		buildDesc.Inputs = inputs;
		buildDesc.ScratchAccelerationStructureData = _tlasScratch->GetGPUVirtualAddress();
		a_list4->BuildRaytracingAccelerationStructure(&buildDesc, 0, nullptr);
		EmitGlobalUavBarrier(a_list4);
		_tlasValid = true;
	}

	void RayTracingScene::EvictStaleAssets() noexcept
	{
		if (!_initialized || !_backend) {
			return;
		}
		const std::uint64_t retire = _backend->NextRetireFenceValue();
		std::uint32_t evicted = 0;
		for (auto it = _assets.begin(); it != _assets.end();) {
			auto& a = it->second;
			if (a.refCount == 0u && a.zeroRefSinceFrame != 0ull &&
				_frameCounter > a.zeroRefSinceFrame + kStaleAssetEvictFrames) {
				if (a.blasBuffer) {
					_uncompactedBlasBytesTotal = (_uncompactedBlasBytesTotal >= a.uncompactedBytes) ?
					                                 (_uncompactedBlasBytesTotal - a.uncompactedBytes) :
					                                 0ull;
					_compactedBlasBytesTotal = (_compactedBlasBytesTotal >= a.compactedBytes) ?
					                               (_compactedBlasBytesTotal - a.compactedBytes) :
					                               0ull;
					if (a.compacted && _compactedBlasCount > 0u) {
						--_compactedBlasCount;
					}
					_backend->DeferredRelease().EnqueueObject(a.blasBuffer.get(), retire);
					a.blasBuffer = nullptr;
				}
				it = _assets.erase(it);
				++evicted;
			} else {
				++it;
			}
		}

		// If sustained long-distance walking fragmented bump-allocated geometry chunks (>512 MiB with <40% live verts),
		// perform a clean reset & re-bootstrap from resident StaticSceneRegistry slots.
		if (_ring.TotalPoolBytes() > kPoolCompactThresholdBytes) {
			std::uint64_t allocVerts = 0;
			for (std::uint32_t c = 0; c < _ring.ChunkCount(); ++c) {
				if (const auto* ch = _ring.GetChunk(c)) {
					allocVerts += ch->usedVertices;
				}
			}
			std::uint64_t liveVerts = 0;
			for (const auto& [k, a] : _assets) {
				if (a.refCount > 0u && a.geoAlloc.Valid()) {
					liveVerts += a.geoAlloc.vertexCount;
				}
			}
			for (const auto& [k, tc] : _terrainCells) {
				if (tc.geoAlloc.Valid()) {
					liveVerts += tc.geoAlloc.vertexCount;
				}
			}
			for (const auto& [g, sh] : _actorShapes) {
				if (sh.dynAlloc.Valid()) {
					liveVerts += sh.dynAlloc.vertexCount;
				}
			}
			for (const auto& sm : _snanMeshes) {
				if (sm.built && sm.geoAlloc.Valid()) {
					liveVerts += sm.geoAlloc.vertexCount;
				}
			}
			if (allocVerts > 0ull && liveVerts * 100ull < allocVerts * 40ull) {
				L->info("RayTracingScene compacting fragmented geometry pool ({:.1f} MiB, live={}/{} verts).",
					static_cast<double>(_ring.TotalPoolBytes()) / (1024.0 * 1024.0), liveVerts, allocVerts);
				OnSceneClear();
				BootstrapFromResidentScene();
			}
		} else if (evicted > 0u) {
			L->debug("RayTracingScene LRU evicted {} stale unreferenced BLAS assets.", evicted);
		}
	}

	void RayTracingScene::PrepareD3D11Sync(
		ID3D11DeviceContext* a_context11,
		const engine::WorldCameraRecord& a_camera,
		const SnanSceneDescriptor* a_snanInfo) noexcept
	{
		if (!_initialized || !_backend || !_backend->IsReady() || !a_context11) {
			return;
		}
		++_frameCounter;
		_materials.BeginFrame(_frameCounter);

		// Periodic VRAM headroom guard (every 30 frames via DXGI_QUERY_VIDEO_MEMORY_INFO).
		if ((_frameCounter % 30u) == 1u && _backend->Adapter()) {
			winrt::com_ptr<IDXGIAdapter3> adapter3;
			if (SUCCEEDED(_backend->Adapter()->QueryInterface(IID_PPV_ARGS(adapter3.put())))) {
				DXGI_QUERY_VIDEO_MEMORY_INFO memInfo{};
				if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0u, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memInfo))) {
					const std::uint64_t freeBytes = (memInfo.Budget > memInfo.CurrentUsage) ? (memInfo.Budget - memInfo.CurrentUsage) : 0ull;
					_vramBudgetTight = (freeBytes < kVramSafetyHeadroomBytes);
				}
			}
		}

		// 0. Guard interior <-> exterior / worldspace transitions & fast-travel jumps (>6 cells).
		const auto camPos = engine::CameraWorldOrigin(a_camera);
		bool needFullReset = false;
		if (const auto* tes = RE::TES::GetSingleton()) {
			const bool inInterior = tes->interiorCell != nullptr;
			const std::uint32_t interiorId = inInterior ? tes->interiorCell->GetFormID() : 0u;
			const std::uint32_t worldId = (!inInterior && tes->worldSpace) ? tes->worldSpace->GetFormID() : 0u;
			if (_hasLastDomain) {
				const bool domainChanged =
					(inInterior != _lastInInterior) ||
					(inInterior && interiorId != _lastInteriorCellId) ||
					(!inInterior && worldId != _lastWorldId);
				if (domainChanged) {
					needFullReset = true;
				}
			}
			_hasLastDomain = true;
			_lastInInterior = inInterior;
			_lastInteriorCellId = interiorId;
			_lastWorldId = worldId;
		}
		if (!needFullReset && _hasLastCameraPos) {
			const float dx = camPos.x - _lastCameraPos.x;
			const float dy = camPos.y - _lastCameraPos.y;
			const float dz = camPos.z - _lastCameraPos.z;
			if ((dx * dx + dy * dy + dz * dz) > (kFastTravelResetDistUnits * kFastTravelResetDistUnits)) {
				needFullReset = true;
			}
		}
		_hasLastCameraPos = true;
		_lastCameraPos = { camPos.x, camPos.y, camPos.z };

		if (needFullReset) {
			L->info("RayTracingScene domain/fast-travel transition detected -> reclaiming stale cell VRAM & re-bootstrapping.");
			OnSceneClear();
			BootstrapFromResidentScene();
		} else if ((_frameCounter % 60u) == 0u) {
			EvictStaleAssets();
		}

		// 1. CPU sync of extra moving/tree leaves (throttled every 4th frame or on walk/reset),
		//    5x5 exterior terrain, nearby dynamic actors, and distant .snan proxy metadata.
		bool movedPastPromoteStep = !_hasLastAdmissionPos;
		if (!movedPastPromoteStep) {
			const float adx = camPos.x - _lastAdmissionPos.x;
			const float ady = camPos.y - _lastAdmissionPos.y;
			const float adz = camPos.z - _lastAdmissionPos.z;
			movedPastPromoteStep = (adx * adx + ady * ady + adz * adz) >= (kPromoteMoveStepUnits * kPromoteMoveStepUnits);
		}
		if (movedPastPromoteStep || (_frameCounter % 60u) == 0u) {
			PromoteDeferredSlots();
		}
		if (needFullReset || movedPastPromoteStep || _frameCounter <= 4u || (_frameCounter & 3u) == 0u) {
			SyncExtraLeaves();
		}
		SyncTerrainCells();
		SyncDynamicActors(a_camera);
		SyncSnanWorld(a_snanInfo);

		// 2. Stage ONLY newly inserted geometry assets from _pendingPackKeys (0.000 ms steady-state!).
		_ring.BeginTransferBatch();
		std::vector<std::pair<std::uint64_t, BlasAsset*>> newlyStaged;
		if (!_pendingPackKeys.empty()) {
			std::vector<std::uint64_t> remaining;
			bool ringFull = false;
			for (const std::uint64_t key : _pendingPackKeys) {
				const auto it = _assets.find(key);
				if (it == _assets.end()) {
					continue;
				}
				auto& asset = it->second;
				if (asset.packedInRing || asset.refCount == 0u || asset.pendingPackJob.vertexCount == 0u) {
					continue;
				}
				if (ringFull) {
					remaining.push_back(key);
					continue;
				}
				const bool isSkinned = (asset.pendingPackJob.attrOffsetsAndFlags & kPackFlagSkinned) != 0u;
				if (!asset.geoAlloc.Valid()) {
					asset.geoAlloc = _ring.AllocateChunkSpace(
						asset.pendingPackJob.vertexCount, asset.pendingPackJob.indexCount, isSkinned);
					if (!asset.geoAlloc.Valid()) {
						ringFull = true;
						remaining.push_back(key);
						continue;
					}
				}
				if (!_ring.StageTransfer(asset.pendingPackJob, asset.geoAlloc, asset.pendingExtraTable)) {
					ringFull = true;
					remaining.push_back(key);
					continue;
				}
				newlyStaged.emplace_back(key, &asset);
			}
			_pendingPackKeys.swap(remaining);
		}

		// 3. D3D11 phase (BEFORE single JoinD3D11): pack dirty geometry + sample new material thumbnails.
		if (_ring.HasPendingTransfers()) {
			auto* coreTable = engine::GetOccluderSceneRecordTable();
			auto* extraTable = engine::GetOccluderSceneExtraTable();
			if (coreTable) {
				coreTable->Flush(a_context11);
			}
			if (extraTable) {
				extraTable->Flush(a_context11);
			}
			engine::FlushOccluderInstancePool(a_context11);
			_ring.ExecutePackD3D11(
				a_context11,
				coreTable ? coreTable->RecordView() : nullptr,
				extraTable ? extraTable->RecordView() : nullptr);
			for (auto& [key, a] : newlyStaged) {
				a->packedInRing = true;
				if ((a->pendingPackJob.attrOffsetsAndFlags & kPackFlagSkinned) == 0u && !a->requiresCpuPositions) {
					_pendingBlasKeys.push_back(key);
				}
			}
		}
		_materials.FlushPendingThumbsD3D11(a_context11, _ring);
	}

	void RayTracingScene::RecordD3D12SceneUpdate(
		ID3D12GraphicsCommandList4* a_list4,
		std::uint32_t a_frameSlot,
		const engine::WorldCameraRecord& a_camera,
		const SnanSceneDescriptor* a_snanInfo,
		InteropBatchScope& a_batch,
		D3D12MultiQueueTimer& a_timer,
		D3D12MultiQueueTimer::Record& a_timing) noexcept
	{
		if (!_initialized || !a_list4) {
			return;
		}
		if (_ring.HasPendingTransfers()) {
			a_timer.BeginScope(a_list4, a_timing, "D3D12::RT/GeometrySync");
			_ring.ExecuteUnpackD3D12(a_list4, a_batch);
			a_timer.EndScope(a_list4, a_timing, "D3D12::RT/GeometrySync");
		}
		_materials.FlushD3D12(a_list4, a_frameSlot, a_batch);
		ProcessCompactionsD3D12(a_list4);

		a_timer.BeginScope(a_list4, a_timing, "D3D12::RT/BlasAndSkin");
		UploadDynamicShapePositionsD3D12(a_list4, a_frameSlot);
		BuildPendingBlasD3D12(a_list4, a_frameSlot);
		UpdateDynamicActorsD3D12(a_list4, a_frameSlot);
		a_timer.EndScope(a_list4, a_timing, "D3D12::RT/BlasAndSkin");

		a_timer.BeginScope(a_list4, a_timing, "D3D12::RT/TlasBuild");
		BuildTlasD3D12(a_list4, a_frameSlot, a_camera, a_snanInfo);
		a_timer.EndScope(a_list4, a_timing, "D3D12::RT/TlasBuild");
	}

	void RayTracingScene::RecordD3D12DebugTrace(
		ID3D12GraphicsCommandList4* a_list4,
		std::uint32_t a_frameSlot,
		const engine::WorldCameraRecord& a_camera,
		std::uint32_t a_renderWidth,
		std::uint32_t a_renderHeight,
		RtDebugViewMode a_debugMode,
		InteropBatchScope& a_batch,
		D3D12MultiQueueTimer& a_timer,
		D3D12MultiQueueTimer::Record& a_timing) noexcept
	{
		if (a_debugMode == RtDebugViewMode::kOff || !HasValidTlas() || !_debugPso ||
			!EnsureDebugTarget(a_renderWidth, a_renderHeight)) {
			return;
		}
		a_timer.BeginScope(a_list4, a_timing, "D3D12::RT/DebugTrace");

		RefreshCanonicalDepthSrv12();
		const bool useCanonDepth =
			(a_debugMode == RtDebugViewMode::kDepthDiff) &&
			(_cachedCanonDepthRes != nullptr) &&
			(_canonDepthSrv != kInvalidDescriptorIndex);

		if (useCanonDepth) {
			D3D12_RESOURCE_BARRIER toSrv{};
			toSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			toSrv.Transition.pResource = _cachedCanonDepthRes.get();
			toSrv.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
			toSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			toSrv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			a_list4->ResourceBarrier(1, &toSrv);
		}

		a_batch.Use(*_debugOutTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

		DirectX::XMFLOAT4X4 proj{}, projInv{};
		DirectX::XMFLOAT4 projMul{}, projAdd{};
		engine::GetWorldSceneProjection(a_camera, proj, projInv, projMul, projAdd);

		DebugCameraCB camCb{};
		camCb.viewToWorld[0] = a_camera.ViewToWorld[0];
		camCb.viewToWorld[1] = a_camera.ViewToWorld[1];
		camCb.viewToWorld[2] = a_camera.ViewToWorld[2];
		camCb.posAdjust = a_camera.PosAdjust;
		camCb.projMulAdd = { projMul.x, projMul.y, projAdd.x, projAdd.y };
		camCb.depthParams = engine::GetCameraDepthParameters(a_camera);

		const auto upCam = _backend->Descriptors().AllocateUpload(a_frameSlot, sizeof(DebugCameraCB), 256);
		if (upCam.Valid()) {
			std::memcpy(upCam.cpuPtr, &camCb, sizeof(DebugCameraCB));

			_backend->Descriptors().BindGlobalHeaps(a_list4);
			a_list4->SetComputeRootSignature(_backend->ShaderPipeline().BindlessComputeRootSignature());
			a_list4->SetPipelineState(_debugPso);

			DebugRootConstants rc{};
			rc.debugMode = static_cast<std::uint32_t>(a_debugMode);
			rc.width = a_renderWidth;
			rc.height = a_renderHeight;
			rc.instanceMetaSrv = _activeInstanceMetaSrv;
			rc.materialSrv = _materials.MaterialBufferSrv();
			rc.alphaAtlasSrv = _materials.AlphaAtlasSrv();
			rc.canonicalDepthSrv = _canonDepthSrv;
			rc.outUav = _debugOutTex->uavIndex12;
			rc.renderActiveW = a_renderWidth;
			rc.renderActiveH = a_renderHeight;
			rc.canonicalAllocW = a_renderWidth;
			rc.canonicalAllocH = a_renderHeight;
			const auto* pcam = RE::PlayerCamera::GetSingleton();
			const bool isFirstPerson = pcam && pcam->currentState && pcam->currentState->id == RE::CameraState::kFirstPerson;
			rc.flags = (_materials.HasAlphaAtlas() ? 1u : 0u) | (useCanonDepth ? 2u : 0u);
			rc.pad0 = isFirstPerson ? 0xDFu : 0xFFu;

			a_list4->SetComputeRoot32BitConstants(D3D12ShaderPipeline::kRootConstants, 16, &rc, 0);
			a_list4->SetComputeRootConstantBufferView(D3D12ShaderPipeline::kFrameCbv, upCam.gpuAddress);
			a_list4->SetComputeRootShaderResourceView(D3D12ShaderPipeline::kSceneTlasSrv, TlasGpuAddress());
			a_list4->Dispatch((a_renderWidth + 7u) / 8u, (a_renderHeight + 7u) / 8u, 1);
		}

		if (useCanonDepth) {
			D3D12_RESOURCE_BARRIER toCommon{};
			toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			toCommon.Transition.pResource = _cachedCanonDepthRes.get();
			toCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			toCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
			toCommon.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			a_list4->ResourceBarrier(1, &toCommon);
		}

		a_timer.EndScope(a_list4, a_timing, "D3D12::RT/DebugTrace");
	}

	void RayTracingScene::HarvestTimings(const std::vector<GpuTimingSample>& a_samples) noexcept
	{
		for (const auto& s : a_samples) {
			if (s.name == "D3D12::RT/TlasBuild") {
				_lastTlasMs = s.milliseconds;
			} else if (s.name == "D3D12::RT/BlasAndSkin") {
				_lastSkinRefitMs = s.milliseconds;
			} else if (s.name == "D3D12::RT/DebugTrace") {
				_lastDebugTraceMs = s.milliseconds;
			}
		}
	}

	void RayTracingScene::UpdateAndTraceDebug(
		ID3D11DeviceContext* a_context11,
		const engine::WorldCameraRecord& a_camera,
		std::uint32_t a_renderWidth,
		std::uint32_t a_renderHeight,
		const SnanSceneDescriptor* a_snanInfo,
		RtDebugViewMode a_debugMode) noexcept
	{
		if (!_initialized || !_backend || !_backend->IsReady() || !a_context11) {
			return;
		}
		PrepareD3D11Sync(a_context11, a_camera, a_snanInfo);

		// 4. Single D3D12 command list batch: Unpack -> Materials -> Compaction -> BLAS Build -> Actor Refit -> TLAS -> Optional Debug Trace.
		FrameCommandContext* frame = nullptr;
		std::vector<GpuTimingSample> completedSamples;
		if (FAILED(_backend->Queues().BeginFrameSlot(frame, kDefaultGpuWaitTimeoutMs, &completedSamples)) || !frame || !frame->directList4) {
			return;
		}
		if (!completedSamples.empty()) {
			HarvestTimings(completedSamples);
		}
		_backend->Descriptors().BeginFrameSlot(frame->slot);

		if (FAILED(_backend->JoinD3D11(QueueType::kDirect)) ||
			FAILED(frame->directAllocator->Reset()) ||
			FAILED(frame->directList->Reset(frame->directAllocator.get(), nullptr))) {
			return;
		}

		auto* list4 = frame->directList4.get();
		auto& timer = _backend->GetGpuTimer();
		timer.Begin(frame->directTiming, true);
		timer.BeginScope(list4, frame->directTiming, "D3D12::RT/Frame");

		{
			InteropBatchScope batch(list4);
			RecordD3D12SceneUpdate(list4, frame->slot, a_camera, a_snanInfo, batch, timer, frame->directTiming);
			RecordD3D12DebugTrace(list4, frame->slot, a_camera, a_renderWidth, a_renderHeight, a_debugMode, batch, timer, frame->directTiming);
			batch.End();
		}

		timer.EndScope(list4, frame->directTiming, "D3D12::RT/Frame");
		timer.Resolve(list4, frame->directTiming);

		if (FAILED(list4->Close())) {
			return;
		}
		ID3D12CommandList* lists[]{ list4 };
		_backend->GetCommandQueue()->ExecuteCommandLists(1, lists);

		std::uint64_t internalFence = 0;
		std::uint64_t fence12To11 = 0;
		if (FAILED(_backend->TrySignalQueue12To11(fence12To11, &internalFence))) {
			// Ensure allocator slot still records an internal retirement fence if ExecuteCommandLists already ran.
			if (SUCCEEDED(_backend->Queues().SignalInternal(QueueType::kDirect, internalFence))) {
				frame->completionInternalFence = internalFence;
			}
			return;
		}
		frame->completionInternalFence = internalFence;
		timer.Commit(frame->directTiming);

		// D3D11 only needs to GPU-wait on D3D12 when it will consume the shared debug texture (or next frame's ring).
		if (a_debugMode != RtDebugViewMode::kOff || _ring.HasPendingTransfers()) {
			(void)_backend->D3D11WaitsForQueue(fence12To11);
		}
	}

	void RayTracingScene::BlitDebugOverlayToCurrentTarget(
		ID3D11DeviceContext* a_context11,
		ID3D11RenderTargetView* a_activeRtv,
		RtDebugViewMode a_debugMode) noexcept
	{
		if (!_initialized || a_debugMode == RtDebugViewMode::kOff || !a_context11 || !a_activeRtv ||
			!_debugOutTex || !_debugOutTex->srv11) {
			return;
		}
		winrt::com_ptr<ID3D11Resource> res;
		a_activeRtv->GetResource(res.put());
		auto dstTex = res.try_as<ID3D11Texture2D>();
		if (!dstTex) {
			return;
		}
		D3D11_TEXTURE2D_DESC dstDesc{};
		dstTex->GetDesc(&dstDesc);
		if (dstDesc.SampleDesc.Count != 1 || dstDesc.Width == 0u || dstDesc.Height == 0u) {
			return;
		}
		UINT dstW = dstDesc.Width;
		UINT dstH = dstDesc.Height;
		D3D11_VIEWPORT vp{};
		UINT numVp = 1u;
		a_context11->RSGetViewports(&numVp, &vp);
		if (numVp > 0u && vp.Width >= 64.0f && vp.Height >= 64.0f) {
			dstW = (std::min)(dstDesc.Width, static_cast<UINT>(vp.Width));
			dstH = (std::min)(dstDesc.Height, static_cast<UINT>(vp.Height));
		}

		auto* dev11 = _backend->GetD3D11Device();
		if ((dstDesc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0u) {
			winrt::com_ptr<ID3D11UnorderedAccessView> uav;
			if (SUCCEEDED(dev11->CreateUnorderedAccessView(dstTex.get(), nullptr, uav.put()))) {
				_ring.BlitDebugOverlayD3D11(
					a_context11, _debugOutTex->srv11.get(), uav.get(),
					dstW, dstH, _debugOutTex->desc11.Width, _debugOutTex->desc11.Height);
			}
			return;
		}

		// RTV-only target: blit into matching cached UAV staging texture, then GPU CopySubresourceRegion.
		bool needTemp = !_debugBlitTempTex || !_debugBlitTempUAV;
		if (!needTemp) {
			D3D11_TEXTURE2D_DESC curDesc{};
			_debugBlitTempTex->GetDesc(&curDesc);
			needTemp = (curDesc.Width != dstDesc.Width || curDesc.Height != dstDesc.Height || curDesc.Format != dstDesc.Format);
		}
		if (needTemp) {
			_debugBlitTempUAV = nullptr;
			_debugBlitTempTex = nullptr;
			D3D11_TEXTURE2D_DESC td = dstDesc;
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			td.MiscFlags = 0;
			if (FAILED(dev11->CreateTexture2D(&td, nullptr, _debugBlitTempTex.put())) ||
				FAILED(dev11->CreateUnorderedAccessView(_debugBlitTempTex.get(), nullptr, _debugBlitTempUAV.put()))) {
				return;
			}
		}
		_ring.BlitDebugOverlayD3D11(
			a_context11, _debugOutTex->srv11.get(), _debugBlitTempUAV.get(),
			dstW, dstH, _debugOutTex->desc11.Width, _debugOutTex->desc11.Height);
		const D3D11_BOX copyBox{ 0u, 0u, 0u, dstW, dstH, 1u };
		a_context11->CopySubresourceRegion(dstTex.get(), 0u, 0u, 0u, 0u, _debugBlitTempTex.get(), 0u, &copyBox);
	}

	RayTracingSceneStats RayTracingScene::GetStats() const noexcept
	{
		RayTracingSceneStats s{};
		s.ready = _initialized;
		s.active = _initialized && _tlasValid;
		for (const auto& [k, a] : _assets) {
			if (!a.built)
				continue;
			if (a.layerKind == RtLayerKind::kStatic)
				++s.staticBlasCount;
			else if (a.layerKind == RtLayerKind::kAlphaTest)
				++s.alphaBlasCount;
			else if (a.layerKind == RtLayerKind::kMoving)
				++s.movingBlasCount;
		}
		for (const auto& [k, tc] : _terrainCells) {
			if (tc.built)
				++s.staticBlasCount;
		}
		for (const auto& [g, sh] : _actorShapes) {
			if (sh.blasBuiltOnce)
				++s.actorBlasCount;
		}
		for (const auto& sm : _snanMeshes) {
			if (sm.built)
				++s.snanBlasCount;
		}
		s.compactedBlasCount = _compactedBlasCount;
		s.tlasInstanceCount = _lastInstanceCount;
		s.materialCount = _materials.MaterialCount();
		s.alphaSliceCount = _materials.AlphaSliceCount();
		s.ringBytesLastFrame = _ring.LastBatchBytes();
		constexpr double kInvMiB = 1.0 / (1024.0 * 1024.0);
		s.blasUncompactedMiB = static_cast<double>(_uncompactedBlasBytesTotal) * kInvMiB;
		s.blasCompactedMiB = static_cast<double>(_compactedBlasBytesTotal) * kInvMiB;
		s.geometryPoolMiB = static_cast<double>(_ring.TotalPoolBytes()) * kInvMiB;
		const std::uint64_t totalBytes =
			_compactedBlasBytesTotal + _ring.TotalPoolBytes() + _materials.VramBytes() +
			_blasScratchBytes + _tlasScratchBytes + _tlasBufferBytes;
		s.totalVramMiB = static_cast<double>(totalBytes) * kInvMiB;
		s.lastTlasGpuMs = _lastTlasMs;
		s.lastSkinRefitGpuMs = _lastSkinRefitMs;
		s.lastDebugTraceGpuMs = _lastDebugTraceMs;
		return s;
	}
}  // namespace cs::render::d3d12
