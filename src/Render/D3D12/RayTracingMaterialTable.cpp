#include "Render/D3D12/RayTracingMaterialTable.h"

#include "Log.h"
#include "PbrMaterialRegistry.h"
#include "Render/D3D12/D3D12Backend.h"
#include "Render/D3D12/SharedGeometryRing.h"

#include <RE/B/BSGeometry.h>
#include <RE/B/BSLightingShaderMaterialBase.h>
#include <RE/B/BSLightingShaderMaterialEnvmap.h>
#include <RE/B/BSLightingShaderMaterialGlowmap.h>
#include <RE/B/BSLightingShaderProperty.h>
#include <RE/N/NiAlphaProperty.h>
#include <RE/N/NiRTTI.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace cs::render::d3d12
{
	namespace
	{
		auto* L = cs::log::Get("cs.render.d3d12.rtmat");

		[[nodiscard]] float HalfToFloat(std::uint16_t a_h) noexcept
		{
			const std::uint32_t sign = (static_cast<std::uint32_t>(a_h & 0x8000u)) << 16u;
			const std::uint32_t exp = (a_h >> 10u) & 0x1Fu;
			const std::uint32_t mant = a_h & 0x03FFu;
			if (exp == 0u) {
				if (mant == 0u) {
					return std::bit_cast<float>(sign);
				}
				float v = static_cast<float>(mant) / 1024.0f * (1.0f / 16384.0f);
				return (sign != 0u) ? -v : v;
			}
			if (exp == 31u) {
				return 0.0f;
			}
			const std::uint32_t fBits = sign | ((exp + 112u) << 23u) | (mant << 13u);
			return std::bit_cast<float>(fBits);
		}

		[[nodiscard]] bool IsSrgbFormat(DXGI_FORMAT a_fmt) noexcept
		{
			switch (a_fmt) {
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
			case DXGI_FORMAT_BC1_UNORM_SRGB:
			case DXGI_FORMAT_BC2_UNORM_SRGB:
			case DXGI_FORMAT_BC3_UNORM_SRGB:
			case DXGI_FORMAT_BC7_UNORM_SRGB:
				return true;
			default:
				return false;
			}
		}

		[[nodiscard]] bool FormatHasAlphaChannel(DXGI_FORMAT a_fmt) noexcept
		{
			switch (a_fmt) {
			case DXGI_FORMAT_BC4_UNORM:
			case DXGI_FORMAT_BC4_SNORM:
			case DXGI_FORMAT_BC5_UNORM:
			case DXGI_FORMAT_BC5_SNORM:
			case DXGI_FORMAT_BC6H_UF16:
			case DXGI_FORMAT_BC6H_SF16:
			case DXGI_FORMAT_R8_UNORM:
			case DXGI_FORMAT_R8G8_UNORM:
			case DXGI_FORMAT_B8G8R8X8_UNORM:
			case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
			case DXGI_FORMAT_R11G11B10_FLOAT:
				return false;
			default:
				return true;
			}
		}

		[[nodiscard]] std::uint64_t HashMaterialKey(
			const void* a_diffuse,
			const void* a_glow,
			float a_alphaRef,
			std::uint32_t a_flags,
			float a_uvOffX,
			float a_uvOffY,
			float a_uvSclX,
			float a_uvSclY,
			float a_emitR = 0.0f,
			float a_emitG = 0.0f,
			float a_emitB = 0.0f) noexcept
		{
			std::uint64_t h = 14695981039346656037ull;
			auto mix = [&](std::uint64_t v) {
				h ^= v;
				h *= 1099511628211ull;
			};
			mix(reinterpret_cast<std::uintptr_t>(a_diffuse));
			mix(reinterpret_cast<std::uintptr_t>(a_glow));
			mix(std::bit_cast<std::uint32_t>(a_alphaRef));
			mix(a_flags);
			mix(std::bit_cast<std::uint32_t>(a_uvOffX));
			mix(std::bit_cast<std::uint32_t>(a_uvOffY));
			mix(std::bit_cast<std::uint32_t>(a_uvSclX));
			mix(std::bit_cast<std::uint32_t>(a_uvSclY));
			mix(std::bit_cast<std::uint32_t>(a_emitR));
			mix(std::bit_cast<std::uint32_t>(a_emitG));
			mix(std::bit_cast<std::uint32_t>(a_emitB));
			return h;
		}
	}  // namespace

	RayTracingMaterialTable::~RayTracingMaterialTable()
	{
		Shutdown(false);
	}

	bool RayTracingMaterialTable::Initialize(D3D12Backend& a_backend) noexcept
	{
		if (_initialized) {
			return true;
		}
		if (!a_backend.IsReady() || !a_backend.GetD3D11Device() || !a_backend.GetD3D12Device()) {
			return false;
		}
		_backend = &a_backend;
		auto* dev11 = _backend->GetD3D11Device();
		auto* dev12 = _backend->GetD3D12Device();
		auto& desc = _backend->Descriptors();

		// 1. D3D12 DEFAULT material summary buffer (8192 * 64 B = 512 KiB)
		D3D12_HEAP_PROPERTIES defHeap{};
		defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC matDesc{};
		matDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		matDesc.Width = static_cast<std::uint64_t>(kMaxMaterials) * sizeof(RtMaterialSummary);
		matDesc.Height = 1;
		matDesc.DepthOrArraySize = 1;
		matDesc.MipLevels = 1;
		matDesc.SampleDesc.Count = 1;
		matDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		if (FAILED(dev12->CreateCommittedResource(
				&defHeap, D3D12_HEAP_FLAG_NONE, &matDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(_materialBuffer.put())))) {
			L->error("RayTracingMaterialTable failed to create material buffer");
			return false;
		}
		SetD3D12ObjectName(_materialBuffer.get(), "RT/MaterialSummaryBuffer");

		const auto matSrvAlloc = desc.AllocatePersistent();
		if (!matSrvAlloc.Valid()) {
			Shutdown(false);
			return false;
		}
		D3D12_SHADER_RESOURCE_VIEW_DESC matSrv{};
		matSrv.Format = DXGI_FORMAT_UNKNOWN;
		matSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		matSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		matSrv.Buffer.NumElements = kMaxMaterials;
		matSrv.Buffer.StructureByteStride = sizeof(RtMaterialSummary);
		dev12->CreateShaderResourceView(_materialBuffer.get(), &matSrv, matSrvAlloc.cpu);
		_materialSrv = matSrvAlloc.index;

		// 2. D3D12 128x128x256 R8_UNORM alpha cutout atlas (4.0 MiB)
		D3D12_RESOURCE_DESC atlasDesc{};
		atlasDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		atlasDesc.Width = kAlphaTileSize;
		atlasDesc.Height = kAlphaTileSize;
		atlasDesc.DepthOrArraySize = kMaxAlphaSlices;
		atlasDesc.MipLevels = 1;
		atlasDesc.Format = DXGI_FORMAT_R8_UNORM;
		atlasDesc.SampleDesc.Count = 1;
		if (SUCCEEDED(dev12->CreateCommittedResource(
				&defHeap, D3D12_HEAP_FLAG_NONE, &atlasDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(_alphaAtlas.put())))) {
			SetD3D12ObjectName(_alphaAtlas.get(), "RT/AlphaCutoutAtlas");
			const auto atlasSrvAlloc = desc.AllocatePersistent();
			if (atlasSrvAlloc.Valid()) {
				D3D12_SHADER_RESOURCE_VIEW_DESC aSrv{};
				aSrv.Format = DXGI_FORMAT_R8_UNORM;
				aSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
				aSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				aSrv.Texture2DArray.MipLevels = 1;
				aSrv.Texture2DArray.ArraySize = kMaxAlphaSlices;
				dev12->CreateShaderResourceView(_alphaAtlas.get(), &aSrv, atlasSrvAlloc.cpu);
				_alphaAtlasSrv = atlasSrvAlloc.index;
			}
		}

		// 3. Shared 128x128x16 R8_UNORM multi-tile staging array (256 KiB) for batched alpha cutout extraction
		D3D11_TEXTURE2D_DESC tileDesc{};
		tileDesc.Width = kAlphaTileSize;
		tileDesc.Height = kAlphaTileSize;
		tileDesc.MipLevels = 1;
		tileDesc.ArraySize = kAlphaStagingSlices;
		tileDesc.Format = DXGI_FORMAT_R8_UNORM;
		tileDesc.SampleDesc.Count = 1;
		tileDesc.Usage = D3D11_USAGE_DEFAULT;
		tileDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		_alphaTileStaging = _backend->CreateSharedChannelTexture(tileDesc, "RT/AlphaTileStaging", SharedOrigin::kD3D11, false);

		// 4. Double-buffered 1024x1 R16G16B16A16_FLOAT D3D11 texture + CPU staging for zero-stall async diffuse albedo extraction
		for (auto& slot : _albedoSlots) {
			D3D11_TEXTURE2D_DESC rowDesc{};
			rowDesc.Width = 1024;
			rowDesc.Height = 1;
			rowDesc.MipLevels = 1;
			rowDesc.ArraySize = 1;
			rowDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			rowDesc.SampleDesc.Count = 1;
			rowDesc.Usage = D3D11_USAGE_DEFAULT;
			rowDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			if (SUCCEEDED(dev11->CreateTexture2D(&rowDesc, nullptr, slot.tex.put()))) {
				(void)dev11->CreateUnorderedAccessView(slot.tex.get(), nullptr, slot.uav.put());
			}
			rowDesc.Usage = D3D11_USAGE_STAGING;
			rowDesc.BindFlags = 0;
			rowDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			(void)dev11->CreateTexture2D(&rowDesc, nullptr, slot.staging.put());
			slot.entries.clear();
			slot.pending = false;
		}
		_alphaSliceReady.fill(0u);
		_alphaSliceLastUsed.fill(0ull);
		_alphaSliceOwnerTex.fill(nullptr);
		_frameCounter = 0;

		// Reserve slot 0 as neutral default fallback material.
		_materials.clear();
		_materials.emplace_back();
		_materialsDirty = true;
		_initialized = true;
		L->info("RayTracingMaterialTable initialized (maxMats={}, alphaAtlas={}x{}x{}, matSrv={}, alphaSrv={})",
			kMaxMaterials, kAlphaTileSize, kAlphaTileSize, kMaxAlphaSlices, _materialSrv, _alphaAtlasSrv);
		return true;
	}

	void RayTracingMaterialTable::Shutdown(bool a_abandonOnFault) noexcept
	{
		const bool abandon = a_abandonOnFault || !_backend || !_backend->IsReady() || _backend->IsFaulted();
		if (abandon) {
			if (_materialBuffer)
				_materialBuffer.detach();
			if (_alphaAtlas)
				_alphaAtlas.detach();
			if (_alphaTileStaging) {
				_alphaTileStaging->AbandonOnFault();
				_alphaTileStaging.reset();
			}
		} else {
			const std::uint64_t retireFence = _backend->NextRetireFenceValue();
			auto& def = _backend->DeferredRelease();
			auto& desc = _backend->Descriptors();
			def.EnqueueObject(_materialBuffer.get(), retireFence);
			def.EnqueueObject(_alphaAtlas.get(), retireFence);
			_materialBuffer = nullptr;
			_alphaAtlas = nullptr;
			if (_materialSrv != kInvalidDescriptorIndex) {
				desc.FreePersistentDeferred(_materialSrv, def, retireFence);
				_materialSrv = kInvalidDescriptorIndex;
			}
			if (_alphaAtlasSrv != kInvalidDescriptorIndex) {
				desc.FreePersistentDeferred(_alphaAtlasSrv, def, retireFence);
				_alphaAtlasSrv = kInvalidDescriptorIndex;
			}
			if (_alphaTileStaging) {
				_alphaTileStaging->RetireDeferred(def, &desc, retireFence);
				_alphaTileStaging.reset();
			}
		}
		for (auto& slot : _albedoSlots) {
			slot.tex = nullptr;
			slot.uav = nullptr;
			slot.staging = nullptr;
			slot.entries.clear();
			slot.pending = false;
		}
		_materials.clear();
		_matKeyToId.clear();
		_alphaTexToSlice.clear();
		_alphaSliceReady.fill(0u);
		_alphaSliceLastUsed.fill(0ull);
		_alphaSliceOwnerTex.fill(nullptr);
		_pendingThumbs.clear();
		_pendingAlphaCopies12.clear();
		_nextAlphaSlice = 0;
		_materialsDirty = false;
		_initialized = false;
	}

	void RayTracingMaterialTable::Clear(std::uint64_t) noexcept
	{
		_materials.clear();
		_materials.emplace_back();
		_matKeyToId.clear();
		_alphaTexToSlice.clear();
		_alphaSliceReady.fill(0u);
		_alphaSliceLastUsed.fill(0ull);
		_alphaSliceOwnerTex.fill(nullptr);
		_pendingThumbs.clear();
		_pendingAlphaCopies12.clear();
		for (auto& slot : _albedoSlots) {
			slot.entries.clear();
			slot.pending = false;
		}
		_nextAlphaSlice = 0;
		_materialsDirty = true;
	}

	void RayTracingMaterialTable::TouchAlphaSlice(std::uint32_t a_materialId) noexcept
	{
		if (a_materialId >= _materials.size()) {
			return;
		}
		const std::uint32_t slice = _materials[a_materialId].flagsAndSlice[0];
		if (slice < kMaxAlphaSlices) {
			_alphaSliceLastUsed[slice] = _frameCounter;
		}
	}

	std::uint32_t RayTracingMaterialTable::AllocateOrEvictAlphaSlice(
		const void* a_diffTex,
		bool& a_outNeedExtract) noexcept
	{
		a_outNeedExtract = false;
		if (!a_diffTex || !_alphaAtlas) {
			return 0xFFFFu;
		}
		if (const auto ait = _alphaTexToSlice.find(a_diffTex); ait != _alphaTexToSlice.end()) {
			_alphaSliceLastUsed[ait->second] = _frameCounter;
			return ait->second;
		}
		if (_nextAlphaSlice < kMaxAlphaSlices) {
			const std::uint32_t slice = _nextAlphaSlice++;
			_alphaTexToSlice.emplace(a_diffTex, slice);
			_alphaSliceOwnerTex[slice] = a_diffTex;
			_alphaSliceLastUsed[slice] = _frameCounter;
			_alphaSliceReady[slice] = 0u;
			a_outNeedExtract = true;
			return slice;
		}
		// Full 256-slice atlas: LRU-evict the coldest slice not currently queued for upload this frame.
		std::uint32_t victim = 0xFFFFu;
		std::uint64_t oldestFrame = UINT64_MAX;
		for (std::uint32_t s = 0; s < kMaxAlphaSlices; ++s) {
			if (_frameCounter <= _alphaSliceLastUsed[s] + 4ull) {
				continue;
			}
			bool busy = false;
			for (const auto& cp : _pendingAlphaCopies12) {
				if (cp.dstSlice == s) {
					busy = true;
					break;
				}
			}
			if (!busy) {
				for (const auto& job : _pendingThumbs) {
					if (job.alphaSlice == s) {
						busy = true;
						break;
					}
				}
			}
			if (busy) {
				continue;
			}
			if (_alphaSliceLastUsed[s] < oldestFrame) {
				oldestFrame = _alphaSliceLastUsed[s];
				victim = s;
			}
		}
		if (victim == 0xFFFFu) {
			return 0xFFFFu;
		}
		if (_alphaSliceOwnerTex[victim]) {
			_alphaTexToSlice.erase(_alphaSliceOwnerTex[victim]);
		}
		for (auto& m : _materials) {
			if (m.flagsAndSlice[0] == victim) {
				m.flagsAndSlice[0] = 0xFFFFu;
				_materialsDirty = true;
			}
		}
		_alphaSliceReady[victim] = 0u;
		_alphaSliceOwnerTex[victim] = a_diffTex;
		_alphaSliceLastUsed[victim] = _frameCounter;
		_alphaTexToSlice.emplace(a_diffTex, victim);
		a_outNeedExtract = true;
		return victim;
	}

	bool RayTracingMaterialTable::HasValidAlphaSlice(std::uint32_t a_materialId) const noexcept
	{
		if (a_materialId >= _materials.size()) {
			return false;
		}
		const std::uint32_t slice = _materials[a_materialId].flagsAndSlice[0];
		return slice < kMaxAlphaSlices && _alphaSliceReady[slice] != 0u;
	}

	std::uint32_t RayTracingMaterialTable::AcquireFromGeometry(
		const RE::BSGeometry& a_geometry,
		bool a_isAlphaTest,
		bool a_isTwoSided) noexcept
	{
		if (!_initialized) {
			return 0u;
		}
		const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(a_geometry.properties[1].get());
		if (!lighting || !lighting->material) {
			return 0u;
		}
		auto* mat = static_cast<RE::BSLightingShaderMaterialBase*>(lighting->material);
		const auto* diffTex = mat->diffuseTexture.get();
		ID3D11ShaderResourceView* diffSrv = (diffTex && diffTex->rendererTexture) ?
		                                        reinterpret_cast<ID3D11ShaderResourceView*>(diffTex->rendererTexture->srView) :
		                                        nullptr;

		float alphaRef = 0.5f;
		if (const auto* alphaProp = a_geometry.GetAlphaProperty()) {
			const auto rawRef = static_cast<std::uint8_t>(alphaProp->alphaTestRef);
			alphaRef = std::clamp(static_cast<float>(rawRef) / 255.0f, 0.05f, 0.95f);
		}
		std::uint32_t rtFlags = kRtMatNone;
		if (a_isTwoSided || lighting->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided)) {
			rtFlags |= kRtMatTwoSided;
		}
		if (a_isAlphaTest) {
			rtFlags |= kRtMatAlphaTest;
		}
		if (lighting->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTreeAnim) ||
			(a_isAlphaTest && a_isTwoSided && (mat->subSurfaceLightRolloff > 0.01f || mat->backLightPower > 0.01f))) {
			rtFlags |= kRtMatFoliage;
		}
		// Match FO4 f4_decomp (f4g_142863c20.cpp:1661-1664) & DFPrepass.hlsl emissive contract strictly:
		// 1) Require kOwnEmit or kExternalEmittance with valid emitColor & scale > 0.01.
		// 2) Linearize via pow(max(0, emitColor * emitColorScale), 2.2f) just like FO4's native prepass
		//    (without pow(2.2), dim BGSMs like ExplodedMeatTile emitMult=0.05 became 36x too bright!).
		// 3) When kGlowMap / Feature::kGlowmap is set (e.g. creature eyes/veins where _g.dds is 99% black),
		//    attenuate linear emit by the async mip-tail average linear RGB of glowTexture instead of
		//    turning the entire mesh into a solid neon light bulb in RTGI.
		const bool hasOwnEmit =
			lighting->flags.any(
				RE::BSShaderProperty::EShaderPropertyFlag::kOwnEmit,
				RE::BSShaderProperty::EShaderPropertyFlag::kExternalEmittance) &&
			lighting->emitColor != nullptr &&
			std::isfinite(lighting->emitColorScale) &&
			lighting->emitColorScale > 0.01f;
		const bool hasGlowMap =
			lighting->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kGlowMap) ||
			(mat->GetFeature() == RE::BSShaderMaterial::Feature::kGlowmap);
		const RE::NiTexture* glowTex = nullptr;
		ID3D11ShaderResourceView* glowSrv = nullptr;
		if (hasGlowMap && mat->GetFeature() == RE::BSShaderMaterial::Feature::kGlowmap) {
			const auto* glowMat = static_cast<const RE::BSLightingShaderMaterialGlowmap*>(mat);
			glowTex = glowMat->glowTexture.get();
			if (glowTex && glowTex->rendererTexture) {
				glowSrv = reinterpret_cast<ID3D11ShaderResourceView*>(glowTex->rendererTexture->srView);
			}
		}
		auto linearizeEmit = [&](float a_ch) noexcept -> float {
			if (!hasOwnEmit || !std::isfinite(a_ch) || a_ch <= 0.0f) {
				return 0.0f;
			}
			const float scaled = std::clamp(a_ch * lighting->emitColorScale, 0.0f, 16.0f);
			return std::clamp(std::pow(scaled, 2.2f), 0.0f, 32.0f);
		};
		const float emitR = hasOwnEmit ? linearizeEmit(lighting->emitColor->r) : 0.0f;
		const float emitG = hasOwnEmit ? linearizeEmit(lighting->emitColor->g) : 0.0f;
		const float emitB = hasOwnEmit ? linearizeEmit(lighting->emitColor->b) : 0.0f;
		const bool hasSignificantEmit = (std::max)({ emitR, emitG, emitB }) > 0.002f;
		if (hasSignificantEmit && !hasGlowMap) {
			rtFlags |= kRtMatEmissive;
		}

		const float uvOffX = mat->texCoordOffset[0].x;
		const float uvOffY = mat->texCoordOffset[0].y;
		const float uvSclX = mat->texCoordScale[0].x != 0.0f ? mat->texCoordScale[0].x : 1.0f;
		const float uvSclY = mat->texCoordScale[0].y != 0.0f ? mat->texCoordScale[0].y : 1.0f;

		const std::uint64_t key = HashMaterialKey(
			diffTex, glowTex, alphaRef, rtFlags | (hasGlowMap ? (1u << 30) : 0u),
			uvOffX, uvOffY, uvSclX, uvSclY, emitR, emitG, emitB);
		if (const auto it = _matKeyToId.find(key); it != _matKeyToId.end()) {
			const std::uint32_t existingId = it->second;
			if (existingId < _materials.size()) {
				const std::uint32_t existingSlice = _materials[existingId].flagsAndSlice[0];
				if (existingSlice < kMaxAlphaSlices) {
					_alphaSliceLastUsed[existingSlice] = _frameCounter;
				} else if (a_isAlphaTest && diffTex && diffSrv && _alphaAtlas) {
					D3D11_SHADER_RESOURCE_VIEW_DESC sDesc{};
					diffSrv->GetDesc(&sDesc);
					if (FormatHasAlphaChannel(sDesc.Format)) {
						bool needExtract = false;
						const std::uint32_t restoredSlice = AllocateOrEvictAlphaSlice(diffTex, needExtract);
						if (restoredSlice < kMaxAlphaSlices) {
							_materials[existingId].flagsAndSlice[0] = restoredSlice;
							_materialsDirty = true;
							if (needExtract) {
								PendingThumbJob job{};
								job.materialId = existingId;
								job.alphaSlice = restoredSlice;
								job.decodeSrgb = !IsSrgbFormat(sDesc.Format);
								job.diffuseSRV.copy_from(diffSrv);
								_pendingThumbs.push_back(std::move(job));
							}
						}
					}
				}
			}
			return existingId;
		}
		if (_materials.size() >= kMaxMaterials) {
			return 0u;
		}

		// Derive roughness/metallic from FO4 BGSM + Unified PBR classification (matches FO4/PBR.hlsli VanillaPBR contract).
		const float smoothness = std::clamp(mat->smoothness, 0.0f, 1.0f);
		const float roughness = std::clamp(1.0f - smoothness * 0.85f, 0.08f, 0.96f);
		const float pbrLane = features::vanilla_pbr::PbrMaterialRegistry::ClassifyProperty(*lighting);
		float metallic = 0.0f;
		if (mat->GetFeature() == RE::BSShaderMaterial::Feature::kEnvmap &&
			pbrLane != features::vanilla_pbr::kPbrLaneCodeVanillaDielectric) {
			metallic = std::clamp(mat->specularColorScale * 0.5f, 0.0f, 0.85f);
			if (metallic > 0.35f) {
				rtFlags |= kRtMatMetallic;
			}
		}

		bool decodeSrgb = true;
		bool srvHasAlpha = true;
		if (diffSrv) {
			D3D11_SHADER_RESOURCE_VIEW_DESC sDesc{};
			diffSrv->GetDesc(&sDesc);
			decodeSrgb = !IsSrgbFormat(sDesc.Format);
			srvHasAlpha = FormatHasAlphaChannel(sDesc.Format);
		}

		std::uint32_t alphaSlice = 0xFFFFu;
		bool needAlphaExtract = false;
		if (a_isAlphaTest && srvHasAlpha && diffTex && diffSrv && _alphaAtlas) {
			alphaSlice = AllocateOrEvictAlphaSlice(diffTex, needAlphaExtract);
		}

		RtMaterialSummary summary{};
		// Seed physically plausible Kodak 18% linear fallback before async GPU mip-tail sample completes (~2 frames).
		if ((rtFlags & kRtMatFoliage) != 0u) {
			summary.albedoRoughness[0] = 0.08f;
			summary.albedoRoughness[1] = 0.14f;
			summary.albedoRoughness[2] = 0.05f;
		} else {
			summary.albedoRoughness[0] = 0.18f;
			summary.albedoRoughness[1] = 0.18f;
			summary.albedoRoughness[2] = 0.18f;
		}
		summary.albedoRoughness[3] = roughness;

		if (hasSignificantEmit && !hasGlowMap) {
			summary.emissiveMetallic[0] = emitR;
			summary.emissiveMetallic[1] = emitG;
			summary.emissiveMetallic[2] = emitB;
		}
		summary.emissiveMetallic[3] = metallic;
		summary.uvTransform[0] = uvOffX;
		summary.uvTransform[1] = uvOffY;
		summary.uvTransform[2] = uvSclX;
		summary.uvTransform[3] = uvSclY;
		summary.flagsAndSlice[0] = alphaSlice;
		summary.flagsAndSlice[1] = std::bit_cast<std::uint32_t>(alphaRef);
		summary.flagsAndSlice[2] = rtFlags;
		summary.flagsAndSlice[3] = 0u;

		const std::uint32_t id = static_cast<std::uint32_t>(_materials.size());
		_materials.push_back(summary);
		_matKeyToId.emplace(key, id);
		_materialsDirty = true;

		if (diffSrv) {
			PendingThumbJob job{};
			job.materialId = id;
			job.alphaSlice = needAlphaExtract ? alphaSlice : 0xFFFFu;
			job.decodeSrgb = decodeSrgb;
			job.diffuseSRV.copy_from(diffSrv);
			_pendingThumbs.push_back(std::move(job));
		}
		if (hasSignificantEmit && hasGlowMap && glowSrv) {
			D3D11_SHADER_RESOURCE_VIEW_DESC gDesc{};
			glowSrv->GetDesc(&gDesc);
			PendingThumbJob glowJob{};
			glowJob.materialId = id;
			glowJob.alphaSlice = 0xFFFFu;
			glowJob.decodeSrgb = !IsSrgbFormat(gDesc.Format);
			glowJob.isGlowMap = true;
			glowJob.emitBase[0] = emitR;
			glowJob.emitBase[1] = emitG;
			glowJob.emitBase[2] = emitB;
			glowJob.diffuseSRV.copy_from(glowSrv);
			_pendingThumbs.push_back(std::move(glowJob));
		}
		return id;
	}

	std::uint32_t RayTracingMaterialTable::AcquireFromSnan(const cs::nanite::SnanMaterial& a_mat) noexcept
	{
		if (!_initialized || _materials.size() >= kMaxMaterials) {
			return 0u;
		}
		RtMaterialSummary summary{};
		summary.albedoRoughness[0] = std::clamp(a_mat.baseColor[0], 0.01f, 1.0f);
		summary.albedoRoughness[1] = std::clamp(a_mat.baseColor[1], 0.01f, 1.0f);
		summary.albedoRoughness[2] = std::clamp(a_mat.baseColor[2], 0.01f, 1.0f);
		summary.albedoRoughness[3] = std::clamp(a_mat.roughness, 0.08f, 0.98f);
		summary.emissiveMetallic[3] = std::clamp(a_mat.metallic, 0.0f, 1.0f);
		summary.uvTransform[2] = a_mat.uvScale[0] != 0.0f ? a_mat.uvScale[0] : 1.0f;
		summary.uvTransform[3] = a_mat.uvScale[1] != 0.0f ? a_mat.uvScale[1] : 1.0f;

		std::uint32_t rtFlags = kRtMatNone;
		if (a_mat.flags & cs::nanite::kMatTwoSided)
			rtFlags |= kRtMatTwoSided;
		if (a_mat.flags & cs::nanite::kMatAlphaTest)
			rtFlags |= kRtMatAlphaTest;
		if (a_mat.flags & cs::nanite::kMatFoliage)
			rtFlags |= kRtMatFoliage;
		if (a_mat.flags & cs::nanite::kMatEmissive)
			rtFlags |= kRtMatEmissive;

		summary.flagsAndSlice[0] = 0xFFFFu;
		summary.flagsAndSlice[1] = std::bit_cast<std::uint32_t>(std::clamp(a_mat.baseColor[3], 0.05f, 0.95f));
		summary.flagsAndSlice[2] = rtFlags;
		summary.flagsAndSlice[3] = 0u;

		const std::uint32_t id = static_cast<std::uint32_t>(_materials.size());
		_materials.push_back(summary);
		_materialsDirty = true;
		return id;
	}

	std::uint32_t RayTracingMaterialTable::AcquireSolidMaterial(
		float a_r,
		float a_g,
		float a_b,
		float a_roughness,
		std::uint32_t a_flags) noexcept
	{
		if (!_initialized) {
			return 0u;
		}
		const float r = std::clamp(a_r, 0.01f, 1.0f);
		const float g = std::clamp(a_g, 0.01f, 1.0f);
		const float b = std::clamp(a_b, 0.01f, 1.0f);
		const float rough = std::clamp(a_roughness, 0.08f, 0.98f);
		const std::uint64_t key = HashMaterialKey(
			reinterpret_cast<const void*>(static_cast<std::uintptr_t>(0x5011D000ull)),
			nullptr, rough, a_flags, r, g, b, 1.0f);
		if (const auto it = _matKeyToId.find(key); it != _matKeyToId.end()) {
			return it->second;
		}
		if (_materials.size() >= kMaxMaterials) {
			return 0u;
		}
		RtMaterialSummary summary{};
		summary.albedoRoughness[0] = r;
		summary.albedoRoughness[1] = g;
		summary.albedoRoughness[2] = b;
		summary.albedoRoughness[3] = rough;
		summary.flagsAndSlice[0] = 0xFFFFu;
		summary.flagsAndSlice[1] = std::bit_cast<std::uint32_t>(0.5f);
		summary.flagsAndSlice[2] = a_flags;
		summary.flagsAndSlice[3] = 0u;
		const std::uint32_t id = static_cast<std::uint32_t>(_materials.size());
		_materials.push_back(summary);
		_matKeyToId.emplace(key, id);
		_materialsDirty = true;
		return id;
	}

	void RayTracingMaterialTable::FlushPendingThumbsD3D11(
		ID3D11DeviceContext* a_context11,
		SharedGeometryRing& a_ring) noexcept
	{
		if (!_initialized || !a_context11) {
			return;
		}

		// 1. Harvest all ready async mip-tail linear albedo readback slots (non-blocking DO_NOT_WAIT -> zero GPU stall!).
		AlbedoReadbackSlot* freeSlot = nullptr;
		for (auto& slot : _albedoSlots) {
			if (!slot.uav || !slot.staging) {
				continue;
			}
			if (slot.pending && !slot.entries.empty()) {
				D3D11_MAPPED_SUBRESOURCE mapped{};
				if (SUCCEEDED(a_context11->Map(slot.staging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) {
					const auto* row = static_cast<const std::uint16_t*>(mapped.pData);
					for (std::uint32_t i = 0; i < slot.entries.size() && i < 1024u; ++i) {
						const auto& entry = slot.entries[i];
						if (entry.materialId >= _materials.size()) {
							continue;
						}
						const float rawR = HalfToFloat(row[i * 4u + 0u]);
						const float rawG = HalfToFloat(row[i * 4u + 1u]);
						const float rawB = HalfToFloat(row[i * 4u + 2u]);
						if (!std::isfinite(rawR) || !std::isfinite(rawG) || !std::isfinite(rawB)) {
							continue;
						}
						if (entry.isGlowMap) {
							const float er = (std::max)(0.0f, rawR) * entry.emitBase[0];
							const float eg = (std::max)(0.0f, rawG) * entry.emitBase[1];
							const float eb = (std::max)(0.0f, rawB) * entry.emitBase[2];
							_materials[entry.materialId].emissiveMetallic[0] = er;
							_materials[entry.materialId].emissiveMetallic[1] = eg;
							_materials[entry.materialId].emissiveMetallic[2] = eb;
							if ((std::max)({ er, eg, eb }) > 0.01f) {
								_materials[entry.materialId].flagsAndSlice[2] |= kRtMatEmissive;
							} else {
								_materials[entry.materialId].flagsAndSlice[2] &= ~kRtMatEmissive;
							}
							_materialsDirty = true;
						} else {
							_materials[entry.materialId].albedoRoughness[0] = std::clamp(rawR, 0.01f, 0.90f);
							_materials[entry.materialId].albedoRoughness[1] = std::clamp(rawG, 0.01f, 0.90f);
							_materials[entry.materialId].albedoRoughness[2] = std::clamp(rawB, 0.01f, 0.90f);
							_materialsDirty = true;
						}
					}
					a_context11->Unmap(slot.staging.get(), 0);
					slot.entries.clear();
					slot.pending = false;
				}
			}
			if (!slot.pending && !freeSlot) {
				freeSlot = &slot;
			}
		}

		if (_pendingThumbs.empty() || !freeSlot) {
			return;
		}

		// 2. Process up to 256 diffuse/glow linear averages + 16 alpha cutout tiles per frame (~0.1s convergence in Boston!).
		constexpr std::uint32_t kMaxPerFrame = 256u;
		std::uint32_t processed = 0;
		std::uint32_t alphaStagingUsed = 0;
		std::vector<PendingThumbJob> deferred;

		for (auto& job : _pendingThumbs) {
			const bool wantsAlpha = (job.alphaSlice != 0xFFFFu);
			if (processed >= kMaxPerFrame || (wantsAlpha && alphaStagingUsed >= kAlphaStagingSlices)) {
				deferred.push_back(std::move(job));
				continue;
			}
			const std::uint32_t rowSlot = static_cast<std::uint32_t>(freeSlot->entries.size());
			if (rowSlot >= 1024u) {
				deferred.push_back(std::move(job));
				continue;
			}
			const std::uint32_t stagingSlice = wantsAlpha ? alphaStagingUsed : 0u;
			a_ring.SampleMaterialThumbD3D11(
				a_context11,
				job.diffuseSRV.get(),
				freeSlot->uav.get(),
				(wantsAlpha && _alphaTileStaging) ? _alphaTileStaging->uav11.get() : nullptr,
				rowSlot,
				wantsAlpha,
				stagingSlice,
				job.decodeSrgb);
			freeSlot->entries.push_back({
				.materialId = job.materialId,
				.isGlowMap = job.isGlowMap,
				.emitBase = { job.emitBase[0], job.emitBase[1], job.emitBase[2] },
			});
			if (wantsAlpha && _alphaTileStaging) {
				_pendingAlphaCopies12.push_back({ .srcSlice = stagingSlice, .dstSlice = job.alphaSlice });
				++alphaStagingUsed;
			}
			++processed;
		}
		_pendingThumbs.swap(deferred);

		if (!freeSlot->entries.empty()) {
			a_context11->CopyResource(freeSlot->staging.get(), freeSlot->tex.get());
			freeSlot->pending = true;
		}
	}

	void RayTracingMaterialTable::FlushD3D12(
		ID3D12GraphicsCommandList* a_list,
		std::uint32_t,
		InteropBatchScope& a_batch) noexcept
	{
		if (!_initialized || !a_list) {
			return;
		}

		// 1. Copy newly extracted 128x128 alpha cutout tiles into D3D12 alpha atlas slices.
		if (!_pendingAlphaCopies12.empty() && _alphaTileStaging && _alphaTileStaging->resource12 && _alphaAtlas) {
			a_batch.Use(*_alphaTileStaging, D3D12_RESOURCE_STATE_COPY_SOURCE);
			if (_alphaAtlasState != D3D12_RESOURCE_STATE_COPY_DEST) {
				D3D12_RESOURCE_BARRIER b{};
				b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				b.Transition.pResource = _alphaAtlas.get();
				b.Transition.StateBefore = _alphaAtlasState;
				b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
				b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
				a_list->ResourceBarrier(1, &b);
				_alphaAtlasState = D3D12_RESOURCE_STATE_COPY_DEST;
			}
			for (const auto& cp : _pendingAlphaCopies12) {
				D3D12_TEXTURE_COPY_LOCATION src{};
				src.pResource = _alphaTileStaging->resource12.get();
				src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
				src.SubresourceIndex = cp.srcSlice;

				D3D12_TEXTURE_COPY_LOCATION dst{};
				dst.pResource = _alphaAtlas.get();
				dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
				dst.SubresourceIndex = cp.dstSlice;

				a_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
				if (cp.dstSlice < kMaxAlphaSlices) {
					_alphaSliceReady[cp.dstSlice] = 1u;
				}
			}
			_pendingAlphaCopies12.clear();
		}

		if (_alphaAtlas && _alphaAtlasState != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition.pResource = _alphaAtlas.get();
			b.Transition.StateBefore = _alphaAtlasState;
			b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			a_list->ResourceBarrier(1, &b);
			_alphaAtlasState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		}

		// 2. Upload dirty material summary entries to D3D12 DEFAULT buffer (zero cost when steady-state!).
		if (_materialsDirty && !_materials.empty()) {
			const std::uint64_t copyBytes = static_cast<std::uint64_t>(_materials.size()) * sizeof(RtMaterialSummary);
			auto* dev12 = _backend->GetD3D12Device();
			D3D12_HEAP_PROPERTIES upHeap{};
			upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
			D3D12_RESOURCE_DESC upDesc{};
			upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			upDesc.Width = (std::max<std::uint64_t>)(copyBytes, 256u);
			upDesc.Height = 1;
			upDesc.DepthOrArraySize = 1;
			upDesc.MipLevels = 1;
			upDesc.SampleDesc.Count = 1;
			upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

			winrt::com_ptr<ID3D12Resource> staging;
			if (SUCCEEDED(dev12->CreateCommittedResource(
					&upHeap, D3D12_HEAP_FLAG_NONE, &upDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(staging.put())))) {
				void* mapped = nullptr;
				if (SUCCEEDED(staging->Map(0, nullptr, &mapped)) && mapped) {
					std::memcpy(mapped, _materials.data(), static_cast<std::size_t>(copyBytes));
					staging->Unmap(0, nullptr);
					if (_materialBufferState != D3D12_RESOURCE_STATE_COPY_DEST) {
						D3D12_RESOURCE_BARRIER b{};
						b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
						b.Transition.pResource = _materialBuffer.get();
						b.Transition.StateBefore = _materialBufferState;
						b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
						b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
						a_list->ResourceBarrier(1, &b);
						_materialBufferState = D3D12_RESOURCE_STATE_COPY_DEST;
					}
					a_list->CopyBufferRegion(_materialBuffer.get(), 0, staging.get(), 0, copyBytes);
					_backend->DeferredRelease().EnqueueObject(staging.get(), _backend->NextRetireFenceValue());
					_materialsDirty = false;
				}
			}
		}

		if (_materialBuffer && _materialBufferState != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition.pResource = _materialBuffer.get();
			b.Transition.StateBefore = _materialBufferState;
			b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			a_list->ResourceBarrier(1, &b);
			_materialBufferState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		}
	}

	std::uint64_t RayTracingMaterialTable::VramBytes() const noexcept
	{
		std::uint64_t bytes = 0;
		if (_materialBuffer) {
			bytes += static_cast<std::uint64_t>(kMaxMaterials) * sizeof(RtMaterialSummary);
		}
		if (_alphaAtlas) {
			bytes += static_cast<std::uint64_t>(kAlphaTileSize) * kAlphaTileSize * kMaxAlphaSlices;
		}
		if (_alphaTileStaging) {
			bytes += static_cast<std::uint64_t>(kAlphaTileSize) * kAlphaTileSize * kAlphaStagingSlices;
		}
		return bytes;
	}
}  // namespace cs::render::d3d12
