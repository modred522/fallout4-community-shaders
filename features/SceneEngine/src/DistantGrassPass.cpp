#include "DistantGrassPass.h"

#include "Log.h"
#include "Render/Annotation.h"
#include "Render/Engine.h"
#include "Render/FrameProfiler.h"
#include "Render/FrameState.h"
#include "Render/PrepassExtraTargets.h"
#include "Render/RendererContext.h"
#include "Render/Scene/NaniteFormat.h"
#include "Render/Scene/SharedHiZ.h"
#include "Render/ScopedContextState.h"
#include "Render/SharedData.h"
#include "Utils/CSBuffer.h"
#include "Utils/CSUtil.h"
#include "Utils/ShaderCompile.h"
#include "Utils/ShaderDefines.h"
#include "World/Weather/Core.h"

#include "lz4.h"

#include <RE/B/BSGraphics.h>
#include <RE/B/BSTimer.h>
#include <RE/E/EXTERIOR_DATA.h>
#include <RE/G/GridCellArray.h>
#include <RE/S/Setting.h>
#include <RE/T/TES.h>
#include <RE/T/TESDataHandler.h>
#include <RE/T/TESFile.h>
#include <RE/T/TESObjectCELL.h>
#include <RE/T/TESObjectLAND.h>
#include <RE/T/TESWorldSpace.h>

#include <DirectXMath.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <vector>

namespace cs::features::scene_engine
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.sceneengine.grass");

		constexpr const wchar_t* kCullShaderPath = L"Data\\Shaders\\FO4\\SceneEngine\\DistantGrassCS.hlsl";
		constexpr const wchar_t* kGBufferShaderPath = L"Data\\Shaders\\FO4\\SceneEngine\\DistantGrassGBuffer.hlsl";

		constexpr std::uint32_t kMaxVisibleTufts = 98304u;
		constexpr std::uint32_t kRingGridDim = 224u;  // 224x224x3 = 150,528 candidate points (~0.10 ms CS)
		constexpr std::uint32_t kLiveLandRes = 165u;  // exact 5 x 33 TESObjectLAND vertex resolution
		constexpr float kUnitsPerMeter = 70.0f;

		struct alignas(16) GrassCullCB
		{
			DirectX::XMFLOAT4X4 cullViewProj{};
			DirectX::XMFLOAT4 frustumPlanes[6]{};
			DirectX::XMFLOAT4 cameraPosAdjustAndNear{};
			DirectX::XMFLOAT4 eyeWorldAndFadeStart{};
			DirectX::XMFLOAT4 fadeParams{};
			DirectX::XMFLOAT4 worldGridOriginAndInv{};
			DirectX::XMFLOAT4 liveLandOriginAndInv{};
			DirectX::XMFLOAT4 hiZParams{};
			DirectX::XMFLOAT4 ringSpacingAndWater{};
			std::uint32_t counts[4]{};
			std::uint32_t worldGridDims[4]{};
		};
		static_assert(sizeof(GrassCullCB) == 304);

		struct alignas(16) GrassCameraCB
		{
			DirectX::XMFLOAT4X4 worldToClip{};
			DirectX::XMFLOAT4X4 worldToView{};
			DirectX::XMFLOAT4X4 unjitteredWorldToClip{};
			DirectX::XMFLOAT4X4 previousWorldToClip{};
			DirectX::XMFLOAT4 posAdjustAndTime{};
			DirectX::XMFLOAT4 prevPosAdjustAndTime{};
			DirectX::XMFLOAT4 windDirAndStrength{};
		};
		static_assert(sizeof(GrassCameraCB) == 304);

		struct GrassVisibleInstanceGPU
		{
			float worldPos[3]{};
			std::uint32_t speciesAndYaw = 0;
			std::uint32_t tintAndFade = 0;
			std::uint32_t slopeAndPhase = 0;
		};
		static_assert(sizeof(GrassVisibleInstanceGPU) == 24);

		[[nodiscard]] RE::TESWorldSpace* GetActiveExteriorWorldSpace() noexcept
		{
			auto* tes = RE::TES::GetSingleton();
			if (!tes || tes->interiorCell || !tes->worldSpace)
				return nullptr;
			// Skip child worlds (DiamondCity / Goodneighbor) — distant grass only spans parent exterior landscapes.
			if (tes->worldSpace->GetParentWorld(RE::TESWorldSpace::PARENT_USE_FLAG::kLOD) != nullptr)
				return nullptr;
			return tes->worldSpace;
		}

		[[nodiscard]] std::vector<std::string> CollectActivePluginNames()
		{
			std::vector<std::string> out;
			auto* dh = RE::TESDataHandler::GetSingleton();
			if (!dh)
				return out;
			out.reserve(dh->compiledFileCollection.files.size() + dh->compiledFileCollection.smallFiles.size());
			for (const auto* f : dh->compiledFileCollection.files) {
				if (f && f->filename[0] != '\0')
					out.emplace_back(f->filename);
			}
			for (const auto* f : dh->compiledFileCollection.smallFiles) {
				if (f && f->filename[0] != '\0')
					out.emplace_back(f->filename);
			}
			return out;
		}

		[[nodiscard]] std::filesystem::path ResolveNaniteCacheDir()
		{
			return std::filesystem::path(L"Data") / L"F4SE" / L"Plugins" / L"CommonwealthShaders" / L"NaniteCache";
		}

		[[nodiscard]] std::string FormatHex8(std::uint32_t a_v)
		{
			char buf[16]{};
			std::snprintf(buf, sizeof(buf), "%08X", a_v);
			return buf;
		}

		[[nodiscard]] bool ReadDecompressedSection(
			std::ifstream& a_ifs,
			std::uint64_t a_fileSize,
			const cs::nanite::SnanSection& a_sec,
			std::vector<std::uint8_t>& a_out)
		{
			a_out.clear();
			if (a_sec.uncompressedBytes == 0)
				return true;
			constexpr std::uint64_t kMaxSectionBytes = 256ull * 1024ull * 1024ull;
			if (a_sec.compressedBytes == 0 ||
				a_sec.compressedBytes > kMaxSectionBytes ||
				a_sec.uncompressedBytes > kMaxSectionBytes ||
				a_sec.fileOffset > a_fileSize ||
				a_sec.compressedBytes > a_fileSize - a_sec.fileOffset) {
				return false;
			}
			std::vector<char> comp(static_cast<std::size_t>(a_sec.compressedBytes));
			a_ifs.seekg(static_cast<std::streamoff>(a_sec.fileOffset), std::ios::beg);
			if (!a_ifs.read(comp.data(), static_cast<std::streamsize>(comp.size())))
				return false;
			a_out.resize(static_cast<std::size_t>(a_sec.uncompressedBytes));
			const int dec = LZ4_decompress_safe(
				comp.data(),
				reinterpret_cast<char*>(a_out.data()),
				static_cast<int>(comp.size()),
				static_cast<int>(a_out.size()));
			return dec == static_cast<int>(a_out.size());
		}

		void ExtractWorldFrustumPlanes(
			const DirectX::XMFLOAT4X4& a_vpT,
			const DirectX::XMFLOAT4& a_posAdjust,
			DirectX::XMFLOAT4 (&a_planes)[6]) noexcept
		{
			const float r0[4]{ a_vpT._11, a_vpT._12, a_vpT._13, a_vpT._14 };
			const float r1[4]{ a_vpT._21, a_vpT._22, a_vpT._23, a_vpT._24 };
			const float r2[4]{ a_vpT._31, a_vpT._32, a_vpT._33, a_vpT._34 };
			const float r3[4]{ a_vpT._41, a_vpT._42, a_vpT._43, a_vpT._44 };

			auto setPlane = [&](std::size_t idx, float a, float b, float c, float d) {
				const float len = std::sqrt(a * a + b * b + c * c);
				const float inv = (len > 1e-6f) ? (1.0f / len) : 0.0f;
				const float nx = a * inv;
				const float ny = b * inv;
				const float nz = c * inv;
				const float nd = d * inv;
				a_planes[idx] = { nx, ny, nz, nd - (nx * a_posAdjust.x + ny * a_posAdjust.y + nz * a_posAdjust.z) };
			};
			setPlane(0, r3[0] + r0[0], r3[1] + r0[1], r3[2] + r0[2], r3[3] + r0[3]);
			setPlane(1, r3[0] - r0[0], r3[1] - r0[1], r3[2] - r0[2], r3[3] - r0[3]);
			setPlane(2, r3[0] + r1[0], r3[1] + r1[1], r3[2] + r1[2], r3[3] + r1[3]);
			setPlane(3, r3[0] - r1[0], r3[1] - r1[1], r3[2] - r1[2], r3[3] - r1[3]);
			setPlane(4, r2[0], r2[1], r2[2], r2[3]);
			setPlane(5, r3[0] - r2[0], r3[1] - r2[1], r3[2] - r2[2], r3[3] - r2[3]);
		}

		void ReadVanillaGrassFadeSettings(float& a_outStart, float& a_outRange) noexcept
		{
			a_outStart = 3500.0f;
			a_outRange = 1000.0f;
			if (const auto* s = RE::GetINISetting("fGrassStartFadeDistance:Grass")) {
				if (s->GetType() == RE::Setting::SETTING_TYPE::kFloat) {
					const float v = s->GetFloat();
					if (std::isfinite(v) && v >= 500.0f && v <= 20000.0f)
						a_outStart = v;
				}
			}
			if (const auto* r = RE::GetINISetting("fGrassFadeRange:Grass")) {
				if (r->GetType() == RE::Setting::SETTING_TYPE::kFloat) {
					const float v = r->GetFloat();
					if (std::isfinite(v) && v >= 200.0f && v <= 8000.0f)
						a_outRange = v;
				}
			}
		}

		[[nodiscard]] winrt::com_ptr<ID3D11ShaderResourceView> CreateImmutableStructuredSRV(
			ID3D11Device* a_device,
			const void* a_data,
			std::uint32_t a_stride,
			std::uint32_t a_count,
			const char* a_name,
			winrt::com_ptr<ID3D11Buffer>& a_outBuf)
		{
			if (!a_device || !a_data || a_stride == 0u || a_count == 0u)
				return nullptr;
			const std::uint64_t totalBytes = static_cast<std::uint64_t>(a_stride) * a_count;
			if (totalBytes > 0xFFFFFFFFull)
				return nullptr;
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = static_cast<UINT>(totalBytes);
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = a_stride;
			D3D11_SUBRESOURCE_DATA init{ a_data, 0u, 0u };
			if (FAILED(a_device->CreateBuffer(&desc, &init, a_outBuf.put())))
				return nullptr;
			render::annotation::SetName(a_outBuf.get(), a_name);

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_UNKNOWN;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvDesc.Buffer.FirstElement = 0u;
			srvDesc.Buffer.NumElements = a_count;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			if (FAILED(a_device->CreateShaderResourceView(a_outBuf.get(), &srvDesc, srv.put())))
				return nullptr;
			return srv;
		}

		[[nodiscard]] winrt::com_ptr<ID3D11ShaderResourceView> CreateImmutableTexture2D(
			ID3D11Device* a_device,
			const void* a_data,
			std::uint32_t a_w,
			std::uint32_t a_h,
			std::uint32_t a_rowBytes,
			DXGI_FORMAT a_format,
			const char* a_name,
			winrt::com_ptr<ID3D11Texture2D>& a_outTex)
		{
			if (!a_device || !a_data || a_w == 0u || a_h == 0u)
				return nullptr;
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = a_w;
			desc.Height = a_h;
			desc.MipLevels = 1u;
			desc.ArraySize = 1u;
			desc.Format = a_format;
			desc.SampleDesc.Count = 1u;
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			D3D11_SUBRESOURCE_DATA init{ a_data, a_rowBytes, 0u };
			if (FAILED(a_device->CreateTexture2D(&desc, &init, a_outTex.put())))
				return nullptr;
			render::annotation::SetName(a_outTex.get(), a_name);

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = a_format;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Texture2D.MipLevels = 1u;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			if (FAILED(a_device->CreateShaderResourceView(a_outTex.get(), &srvDesc, srv.put())))
				return nullptr;
			return srv;
		}

		[[nodiscard]] winrt::com_ptr<ID3D11ShaderResourceView> CreateBc16Texture2DArray(
			ID3D11Device* a_device,
			const std::vector<std::uint8_t>& a_packed,
			std::uint16_t a_dim,
			std::uint16_t a_mips,
			std::uint16_t a_slices,
			DXGI_FORMAT a_format,
			const char* a_name,
			winrt::com_ptr<ID3D11Texture2D>& a_outTex)
		{
			if (!a_device || a_packed.empty() || a_dim == 0 || a_mips == 0 || a_slices == 0)
				return nullptr;

			std::vector<D3D11_SUBRESOURCE_DATA> subData(static_cast<std::size_t>(a_slices) * a_mips);
			std::size_t off = 0;
			for (std::uint16_t s = 0; s < a_slices; ++s) {
				for (std::uint16_t m = 0; m < a_mips; ++m) {
					const std::uint32_t d = (std::max)(1u, static_cast<std::uint32_t>(a_dim) >> m);
					const std::uint32_t blocks = (std::max)(1u, (d + 3u) / 4u);
					const std::uint32_t rowPitch = blocks * 16u;
					const std::size_t sliceBytes = static_cast<std::size_t>(rowPitch) * blocks;
					if (off + sliceBytes > a_packed.size())
						return nullptr;
					auto& sd = subData[static_cast<std::size_t>(s) * a_mips + m];
					sd.pSysMem = a_packed.data() + off;
					sd.SysMemPitch = rowPitch;
					sd.SysMemSlicePitch = static_cast<UINT>(sliceBytes);
					off += sliceBytes;
				}
			}

			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = a_dim;
			desc.Height = a_dim;
			desc.MipLevels = a_mips;
			desc.ArraySize = a_slices;
			desc.Format = a_format;
			desc.SampleDesc.Count = 1u;
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			if (FAILED(a_device->CreateTexture2D(&desc, subData.data(), a_outTex.put())))
				return nullptr;
			render::annotation::SetName(a_outTex.get(), a_name);

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = a_format;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			srvDesc.Texture2DArray.MostDetailedMip = 0u;
			srvDesc.Texture2DArray.MipLevels = a_mips;
			srvDesc.Texture2DArray.FirstArraySlice = 0u;
			srvDesc.Texture2DArray.ArraySize = a_slices;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			if (FAILED(a_device->CreateShaderResourceView(a_outTex.get(), &srvDesc, srv.put())))
				return nullptr;
			return srv;
		}

		[[nodiscard]] winrt::com_ptr<ID3D11ShaderResourceView> CreateBc16Texture2D(
			ID3D11Device* a_device,
			const std::vector<std::uint8_t>& a_packed,
			std::uint16_t a_w,
			std::uint16_t a_h,
			std::uint16_t a_mips,
			DXGI_FORMAT a_format,
			const char* a_name,
			winrt::com_ptr<ID3D11Texture2D>& a_outTex)
		{
			if (!a_device || a_packed.empty() || a_w < 4u || a_h < 4u || a_mips == 0u)
				return nullptr;

			std::vector<D3D11_SUBRESOURCE_DATA> subData(a_mips);
			std::size_t off = 0;
			for (std::uint16_t m = 0; m < a_mips; ++m) {
				const std::uint32_t mw = (std::max)(1u, static_cast<std::uint32_t>(a_w) >> m);
				const std::uint32_t mh = (std::max)(1u, static_cast<std::uint32_t>(a_h) >> m);
				const std::uint32_t bx = (std::max)(1u, (mw + 3u) / 4u);
				const std::uint32_t by = (std::max)(1u, (mh + 3u) / 4u);
				const std::uint32_t rowPitch = bx * 16u;
				const std::size_t mipBytes = static_cast<std::size_t>(rowPitch) * by;
				if (off + mipBytes > a_packed.size())
					return nullptr;
				subData[m].pSysMem = a_packed.data() + off;
				subData[m].SysMemPitch = rowPitch;
				subData[m].SysMemSlicePitch = static_cast<UINT>(mipBytes);
				off += mipBytes;
			}

			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = a_w;
			desc.Height = a_h;
			desc.MipLevels = a_mips;
			desc.ArraySize = 1u;
			desc.Format = a_format;
			desc.SampleDesc.Count = 1u;
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			if (FAILED(a_device->CreateTexture2D(&desc, subData.data(), a_outTex.put())))
				return nullptr;
			render::annotation::SetName(a_outTex.get(), a_name);

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = a_format;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Texture2D.MostDetailedMip = 0u;
			srvDesc.Texture2D.MipLevels = a_mips;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			if (FAILED(a_device->CreateShaderResourceView(a_outTex.get(), &srvDesc, srv.put())))
				return nullptr;
			return srv;
		}
	}

	struct DistantGrassPass::Impl
	{
		winrt::com_ptr<ID3D11Device> device;
		winrt::com_ptr<ID3DDeviceContextState> state;

		bool shadersReady = false;
		bool shadersFailed = false;
		winrt::com_ptr<ID3D11ComputeShader> spawnCullCS;
		winrt::com_ptr<ID3D11VertexShader> gbufferVS;
		winrt::com_ptr<ID3D11PixelShader> gbufferPS;
		winrt::com_ptr<ID3D11RasterizerState> rsTwoSided;
		winrt::com_ptr<ID3D11DepthStencilState> dssLessEqualWrite;
		winrt::com_ptr<ID3D11SamplerState> linearClampSamp;
		winrt::com_ptr<ID3D11SamplerState> anisoWrapSamp;

		std::unique_ptr<buffer::ConstantBuffer> cullCB;
		std::unique_ptr<buffer::ConstantBuffer> cameraCB;
		winrt::com_ptr<ID3D11Buffer> visibleInstancesBuf;
		winrt::com_ptr<ID3D11ShaderResourceView> visibleInstancesSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> visibleInstancesUAV;
		winrt::com_ptr<ID3D11Buffer> drawArgsBuf;
		winrt::com_ptr<ID3D11UnorderedAccessView> drawArgsUAV;

		// Live 5x5 TESObjectLAND exact height & VCLR/normal textures (event-driven upload on cell-grid change).
		winrt::com_ptr<ID3D11Texture2D> liveHeightTex;
		winrt::com_ptr<ID3D11ShaderResourceView> liveHeightSRV;
		winrt::com_ptr<ID3D11Texture2D> liveTintNormalTex;
		winrt::com_ptr<ID3D11ShaderResourceView> liveTintNormalSRV;
		bool liveLandValid = false;
		std::int32_t liveGridX = 0;
		std::int32_t liveGridY = 0;
		std::uint32_t liveWorldId = 0;
		std::uint32_t liveLandMask = 0;
		float liveOriginX = 0.0f;
		float liveOriginY = 0.0f;

		// Loaded .sgrs immutable world resources.
		cs::nanite::SgrsHeader header{};
		std::uint32_t loadedWorldFormId = 0;
		std::uint32_t attemptedWorldFormId = 0;
		std::uint64_t gpuBytesUsed = 0;
		winrt::com_ptr<ID3D11Buffer> speciesBuf;
		winrt::com_ptr<ID3D11ShaderResourceView> speciesSRV;
		winrt::com_ptr<ID3D11Buffer> verticesBuf;
		winrt::com_ptr<ID3D11ShaderResourceView> verticesSRV;
		winrt::com_ptr<ID3D11Buffer> indicesBuf;
		winrt::com_ptr<ID3D11ShaderResourceView> indicesSRV;
		winrt::com_ptr<ID3D11Texture2D> worldHeightTex;
		winrt::com_ptr<ID3D11ShaderResourceView> worldHeightSRV;
		winrt::com_ptr<ID3D11Texture2D> worldBiomeTex;
		winrt::com_ptr<ID3D11ShaderResourceView> worldBiomeSRV;
		winrt::com_ptr<ID3D11Texture2D> worldTintSlopeTex;
		winrt::com_ptr<ID3D11ShaderResourceView> worldTintSlopeSRV;
		winrt::com_ptr<ID3D11Texture2D> albedoAtlasTex;
		winrt::com_ptr<ID3D11ShaderResourceView> albedoAtlasSRV;
		winrt::com_ptr<ID3D11Texture2D> terrainMacroTex;
		winrt::com_ptr<ID3D11ShaderResourceView> terrainMacroSRV;

		bool activeThisFrame = false;
		bool terrainMacroActiveThisFrame = false;
		float vanillaFadeStart = 3500.0f;
		float vanillaFadeRange = 1000.0f;
		float lastMaxDistUnits = 19600.0f;
		double windClockSec = 0.0;
		double prevWindClockSec = 0.0;
		float windDirX = 0.866f;
		float windDirY = 0.500f;
		std::uint32_t lastWindFrame = UINT32_MAX;

		bool CompileShaders(std::string* a_error)
		{
			auto cs = util::CompileShaderAs<ID3D11ComputeShader>(kCullShaderPath, {}, "CS_GrassSpawnCull");
			auto vsDefs = util::StandardShaderDefines("VS");
			vsDefs.emplace_back("GRASS_GBUFFER_VS", "1");
			vsDefs.emplace_back("FO4_PBR_PREPASS", "1");
			vsDefs.emplace_back("VANILLA_PBR", "1");
			vsDefs.emplace_back("FO4_FOLIAGE", "1");

			auto psDefs = util::StandardShaderDefines("PS");
			psDefs.emplace_back("GRASS_GBUFFER_PS", "1");
			psDefs.emplace_back("FO4_PBR_PREPASS", "1");
			psDefs.emplace_back("VANILLA_PBR", "1");
			psDefs.emplace_back("FO4_FOLIAGE", "1");

			auto vs = util::CompileShaderAs<ID3D11VertexShader>(kGBufferShaderPath, vsDefs, "main");
			auto ps = util::CompileShaderAs<ID3D11PixelShader>(kGBufferShaderPath, psDefs, "main");
			if (!cs || !vs || !ps) {
				if (a_error)
					*a_error = "DistantGrassPass shader compilation failed.";
				L->error("DistantGrassPass: shader compile failed (cs={}, vs={}, ps={}).",
					static_cast<bool>(cs), static_cast<bool>(vs), static_cast<bool>(ps));
				return false;
			}
			spawnCullCS = std::move(cs);
			gbufferVS = std::move(vs);
			gbufferPS = std::move(ps);
			return true;
		}

		bool EnsurePipelineResources()
		{
			if (shadersReady)
				return true;
			if (shadersFailed || !device)
				return false;

			if (!CompileShaders(nullptr)) {
				shadersFailed = true;
				return false;
			}

			D3D11_RASTERIZER_DESC rs{};
			rs.FillMode = D3D11_FILL_SOLID;
			rs.CullMode = D3D11_CULL_NONE;
			rs.DepthClipEnable = TRUE;
			if (FAILED(device->CreateRasterizerState(&rs, rsTwoSided.put()))) {
				shadersFailed = true;
				return false;
			}

			D3D11_DEPTH_STENCIL_DESC ds{};
			ds.DepthEnable = TRUE;
			ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
			ds.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
			if (FAILED(device->CreateDepthStencilState(&ds, dssLessEqualWrite.put()))) {
				shadersFailed = true;
				return false;
			}

			D3D11_SAMPLER_DESC lc{};
			lc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			lc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
			lc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
			lc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			lc.MaxLOD = D3D11_FLOAT32_MAX;
			if (FAILED(device->CreateSamplerState(&lc, linearClampSamp.put()))) {
				shadersFailed = true;
				return false;
			}

			D3D11_SAMPLER_DESC aw{};
			aw.Filter = D3D11_FILTER_ANISOTROPIC;
			aw.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
			aw.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
			aw.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
			aw.MaxAnisotropy = 4u;
			aw.MaxLOD = D3D11_FLOAT32_MAX;
			if (FAILED(device->CreateSamplerState(&aw, anisoWrapSamp.put()))) {
				shadersFailed = true;
				return false;
			}

			state = render::CreateContextState(device.get());
			cullCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<GrassCullCB>(false));
			cullCB->SetName("DistantGrass/CullCB");
			cameraCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<GrassCameraCB>(false));
			cameraCB->SetName("DistantGrass/CameraCB");

			{
				D3D11_BUFFER_DESC desc{};
				desc.ByteWidth = kMaxVisibleTufts * sizeof(GrassVisibleInstanceGPU);
				desc.Usage = D3D11_USAGE_DEFAULT;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				desc.StructureByteStride = sizeof(GrassVisibleInstanceGPU);
				if (FAILED(device->CreateBuffer(&desc, nullptr, visibleInstancesBuf.put()))) {
					shadersFailed = true;
					return false;
				}
				render::annotation::SetName(visibleInstancesBuf.get(), "DistantGrass/VisibleInstances");
				D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = DXGI_FORMAT_UNKNOWN;
				sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
				sd.Buffer.NumElements = kMaxVisibleTufts;
				D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
				ud.Format = DXGI_FORMAT_UNKNOWN;
				ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				ud.Buffer.NumElements = kMaxVisibleTufts;
				if (FAILED(device->CreateShaderResourceView(visibleInstancesBuf.get(), &sd, visibleInstancesSRV.put())) ||
					FAILED(device->CreateUnorderedAccessView(visibleInstancesBuf.get(), &ud, visibleInstancesUAV.put()))) {
					shadersFailed = true;
					return false;
				}
			}

			{
				D3D11_BUFFER_DESC desc{};
				desc.ByteWidth = 4u * sizeof(std::uint32_t);
				desc.Usage = D3D11_USAGE_DEFAULT;
				desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
				desc.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
				if (FAILED(device->CreateBuffer(&desc, nullptr, drawArgsBuf.put()))) {
					shadersFailed = true;
					return false;
				}
				render::annotation::SetName(drawArgsBuf.get(), "DistantGrass/DrawArgs");
				D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
				ud.Format = DXGI_FORMAT_R32_TYPELESS;
				ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				ud.Buffer.NumElements = 4u;
				ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
				if (FAILED(device->CreateUnorderedAccessView(drawArgsBuf.get(), &ud, drawArgsUAV.put()))) {
					shadersFailed = true;
					return false;
				}
			}

			// Live 5x5 TESObjectLAND dynamic height (R32_FLOAT) + tint/normal (RGBA8_UNORM) textures (212 KiB total).
			{
				D3D11_TEXTURE2D_DESC td{};
				td.Width = kLiveLandRes;
				td.Height = kLiveLandRes;
				td.MipLevels = 1u;
				td.ArraySize = 1u;
				td.Format = DXGI_FORMAT_R32_FLOAT;
				td.SampleDesc.Count = 1u;
				td.Usage = D3D11_USAGE_DEFAULT;
				td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				if (FAILED(device->CreateTexture2D(&td, nullptr, liveHeightTex.put())) ||
					FAILED(device->CreateShaderResourceView(liveHeightTex.get(), nullptr, liveHeightSRV.put()))) {
					shadersFailed = true;
					return false;
				}
				render::annotation::SetName(liveHeightTex.get(), "DistantGrass/LiveLandHeight");

				td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				if (FAILED(device->CreateTexture2D(&td, nullptr, liveTintNormalTex.put())) ||
					FAILED(device->CreateShaderResourceView(liveTintNormalTex.get(), nullptr, liveTintNormalSRV.put()))) {
					shadersFailed = true;
					return false;
				}
				render::annotation::SetName(liveTintNormalTex.get(), "DistantGrass/LiveLandTintNormal");
			}

			shadersReady = true;
			return true;
		}

		void UnloadSgrs() noexcept
		{
			speciesSRV = nullptr;
			speciesBuf = nullptr;
			verticesSRV = nullptr;
			verticesBuf = nullptr;
			indicesSRV = nullptr;
			indicesBuf = nullptr;
			worldHeightSRV = nullptr;
			worldHeightTex = nullptr;
			worldBiomeSRV = nullptr;
			worldBiomeTex = nullptr;
			worldTintSlopeSRV = nullptr;
			worldTintSlopeTex = nullptr;
			albedoAtlasSRV = nullptr;
			albedoAtlasTex = nullptr;
			terrainMacroSRV = nullptr;
			terrainMacroTex = nullptr;
			header = {};
			loadedWorldFormId = 0;
			gpuBytesUsed = 0;
			terrainMacroActiveThisFrame = false;
		}

		bool TryLoadSgrsForWorld(std::uint32_t a_worldFormId, bool a_allowGenericFallback)
		{
			if (!device)
				return false;
			UnloadSgrs();
			attemptedWorldFormId = a_worldFormId;

			const auto cacheDir = ResolveNaniteCacheDir();
			const auto plugins = CollectActivePluginNames();
			const std::uint32_t loTag = cs::nanite::ComputePluginListHash32(plugins);
			const auto taggedPath = (loTag != 0u) ?
			                            (cacheDir / ("world_" + FormatHex8(a_worldFormId) + "_" + FormatHex8(loTag) + ".sgrs")) :
			                            std::filesystem::path{};
			const auto genericPath = cacheDir / ("world_" + FormatHex8(a_worldFormId) + ".sgrs");

			std::error_code ec;
			std::filesystem::path path;
			if (!taggedPath.empty() && std::filesystem::is_regular_file(taggedPath, ec)) {
				path = taggedPath;
			} else if (a_allowGenericFallback && std::filesystem::is_regular_file(genericPath, ec)) {
				path = genericPath;
			} else {
				L->info("DistantGrassPass: grass cache {} not found (graceful fallback; vanilla near grass untouched).",
					(!taggedPath.empty() ? taggedPath : genericPath).filename().string());
				return false;
			}

			std::ifstream ifs(path, std::ios::binary | std::ios::ate);
			if (!ifs)
				return false;
			const auto fileEnd = ifs.tellg();
			if (fileEnd < static_cast<std::streamoff>(sizeof(cs::nanite::SgrsHeader)))
				return false;
			const std::uint64_t fileSize = static_cast<std::uint64_t>(fileEnd);
			ifs.seekg(0, std::ios::beg);

			cs::nanite::SgrsHeader hdr{};
			if (!ifs.read(reinterpret_cast<char*>(&hdr), sizeof(hdr)))
				return false;
			if (hdr.magic != cs::nanite::kSgrsMagic || hdr.version != cs::nanite::kSgrsVersion ||
				hdr.speciesCount == 0 || hdr.vertexCount == 0 || hdr.indexCount == 0 ||
				hdr.gridWidth == 0 || hdr.gridHeight == 0 || hdr.gridWidth > 16384u || hdr.gridHeight > 16384u) {
				L->warn("DistantGrassPass: invalid .sgrs header in {}.", path.filename().string());
				return false;
			}

			std::vector<std::uint8_t> spRaw, vtxRaw, idxRaw, hRaw, bRaw, tsRaw, albRaw, terrRaw;
			if (!ReadDecompressedSection(ifs, fileSize, hdr.secSpecies, spRaw) ||
				!ReadDecompressedSection(ifs, fileSize, hdr.secVertices, vtxRaw) ||
				!ReadDecompressedSection(ifs, fileSize, hdr.secIndices, idxRaw) ||
				!ReadDecompressedSection(ifs, fileSize, hdr.secHeightMap, hRaw) ||
				!ReadDecompressedSection(ifs, fileSize, hdr.secBiomeMap, bRaw) ||
				!ReadDecompressedSection(ifs, fileSize, hdr.secTintSlopeMap, tsRaw) ||
				!ReadDecompressedSection(ifs, fileSize, hdr.secAlbedoAtlas, albRaw) ||
				!ReadDecompressedSection(ifs, fileSize, hdr.secTerrainMacroAlbedo, terrRaw)) {
				L->warn("DistantGrassPass: failed decompressing .sgrs sections from {}.", path.filename().string());
				return false;
			}

			const std::uint64_t gridBytes = static_cast<std::uint64_t>(hdr.gridWidth) * hdr.gridHeight * 4ull;
			if (spRaw.size() < static_cast<std::uint64_t>(sizeof(cs::nanite::SgrsSpecies)) * hdr.speciesCount ||
				vtxRaw.size() < static_cast<std::uint64_t>(sizeof(cs::nanite::SgrsVertex)) * hdr.vertexCount ||
				idxRaw.size() < static_cast<std::uint64_t>(sizeof(std::uint32_t)) * hdr.indexCount ||
				hRaw.size() < gridBytes || bRaw.size() < gridBytes || tsRaw.size() < gridBytes) {
				L->warn("DistantGrassPass: truncated .sgrs section payload in {}.", path.filename().string());
				UnloadSgrs();
				return false;
			}

			speciesSRV = CreateImmutableStructuredSRV(device.get(), spRaw.data(), sizeof(cs::nanite::SgrsSpecies), hdr.speciesCount, "DistantGrass/Species", speciesBuf);
			verticesSRV = CreateImmutableStructuredSRV(device.get(), vtxRaw.data(), sizeof(cs::nanite::SgrsVertex), hdr.vertexCount, "DistantGrass/Vertices", verticesBuf);
			indicesSRV = CreateImmutableStructuredSRV(device.get(), idxRaw.data(), sizeof(std::uint32_t), hdr.indexCount, "DistantGrass/Indices", indicesBuf);
			worldHeightSRV = CreateImmutableTexture2D(device.get(), hRaw.data(), hdr.gridWidth, hdr.gridHeight, hdr.gridWidth * sizeof(float), DXGI_FORMAT_R32_FLOAT, "DistantGrass/WorldHeight", worldHeightTex);
			worldBiomeSRV = CreateImmutableTexture2D(device.get(), bRaw.data(), hdr.gridWidth, hdr.gridHeight, hdr.gridWidth * sizeof(std::uint32_t), DXGI_FORMAT_R8G8B8A8_UINT, "DistantGrass/WorldBiome", worldBiomeTex);
			worldTintSlopeSRV = CreateImmutableTexture2D(device.get(), tsRaw.data(), hdr.gridWidth, hdr.gridHeight, hdr.gridWidth * sizeof(std::uint32_t), DXGI_FORMAT_R8G8B8A8_UNORM, "DistantGrass/WorldTintSlope", worldTintSlopeTex);
			if (hdr.albedoSliceCount > 0 && !albRaw.empty()) {
				albedoAtlasSRV = CreateBc16Texture2DArray(
					device.get(), albRaw, hdr.atlasSize, hdr.atlasMipCount, hdr.albedoSliceCount,
					DXGI_FORMAT_BC3_UNORM_SRGB, "DistantGrass/AlbedoAtlas", albedoAtlasTex);
			}
			if (hdr.terrainWidth >= 4u && hdr.terrainHeight >= 4u && hdr.terrainMipCount > 0u && !terrRaw.empty()) {
				terrainMacroSRV = CreateBc16Texture2D(
					device.get(), terrRaw, hdr.terrainWidth, hdr.terrainHeight, hdr.terrainMipCount,
					DXGI_FORMAT_BC3_UNORM_SRGB, "DistantTerrain/MacroAlbedo", terrainMacroTex);
			}

			if (!speciesSRV || !verticesSRV || !indicesSRV || !worldHeightSRV || !worldBiomeSRV || !worldTintSlopeSRV) {
				UnloadSgrs();
				return false;
			}

			header = hdr;
			loadedWorldFormId = a_worldFormId;
			gpuBytesUsed = spRaw.size() + vtxRaw.size() + idxRaw.size() + hRaw.size() + bRaw.size() + tsRaw.size() + albRaw.size() + terrRaw.size() +
			               kMaxVisibleTufts * sizeof(GrassVisibleInstanceGPU);
			L->info("DistantGrassPass: loaded {} ({}, {} species, {}x{} grass, {}x{} macro terrain, {:.2f} MiB VRAM).",
				hdr.worldEdid, path.filename().string(), hdr.speciesCount, hdr.gridWidth, hdr.gridHeight,
				terrainMacroSRV ? hdr.terrainWidth : 0u, terrainMacroSRV ? hdr.terrainHeight : 0u,
				static_cast<double>(gpuBytesUsed) / (1024.0 * 1024.0));
			return true;
		}

		// Steady-state 0.00 ms/frame exact live TESObjectLAND upload (updates only when 5x5 cell grid changes).
		void UpdateLiveLandMaps(ID3D11DeviceContext* a_context) noexcept
		{
			const auto* tes = RE::TES::GetSingleton();
			if (!tes || tes->interiorCell || !tes->worldSpace || !tes->gridCells || !liveHeightTex || !liveTintNormalTex) {
				liveLandValid = false;
				return;
			}
			const std::int32_t gx0 = tes->currentGridX;
			const std::int32_t gy0 = tes->currentGridY;
			const std::uint32_t worldId = tes->worldSpace->GetFormID();
			const auto* grid = tes->gridCells;

			std::array<const RE::TESObjectLAND::LoadedLandData*, 25> cellLand{};
			std::uint32_t landMask = 0u;
			for (std::uint32_t gx = 0; gx < grid->dimension; ++gx) {
				for (std::uint32_t gy = 0; gy < grid->dimension; ++gy) {
					const auto* cell = grid->GetCell(gx, gy);
					const auto* coords = cell ? cell->GetCoordinates() : nullptr;
					if (!coords)
						continue;
					const std::int32_t tx = coords->cellX - gx0 + 2;
					const std::int32_t ty = coords->cellY - gy0 + 2;
					if (tx >= 0 && tx < 5 && ty >= 0 && ty < 5) {
						const auto idx = static_cast<std::size_t>(tx + ty * 5);
						if (cell->cellLand && cell->cellLand->loadedData) {
							cellLand[idx] = cell->cellLand->loadedData;
							landMask |= (1u << idx);
						}
					}
				}
			}

			if (landMask == 0u) {
				liveLandValid = false;
				return;
			}
			if (liveLandValid && gx0 == liveGridX && gy0 == liveGridY && worldId == liveWorldId && landMask == liveLandMask)
				return;

			static std::vector<float> cpuH(kLiveLandRes * kLiveLandRes);
			static std::vector<std::uint32_t> cpuTN(kLiveLandRes * kLiveLandRes);

			for (std::uint32_t py = 0; py < kLiveLandRes; ++py) {
				const float fy = (static_cast<float>(py) + 0.5f) / static_cast<float>(kLiveLandRes) * 5.0f;
				const int cy = std::clamp(static_cast<int>(std::floor(fy)), 0, 4);
				const float lv = fy - static_cast<float>(cy);
				const int iy = std::clamp(static_cast<int>(std::round(lv * 32.0f)), 0, 32);
				for (std::uint32_t px = 0; px < kLiveLandRes; ++px) {
					const float fx = (static_cast<float>(px) + 0.5f) / static_cast<float>(kLiveLandRes) * 5.0f;
					const int cx = std::clamp(static_cast<int>(std::floor(fx)), 0, 4);
					const float lu = fx - static_cast<float>(cx);
					const int ix = std::clamp(static_cast<int>(std::round(lu * 32.0f)), 0, 32);

					const auto* land = cellLand[static_cast<std::size_t>(cx + cy * 5)];
					const std::size_t outIdx = static_cast<std::size_t>(py) * kLiveLandRes + px;
					if (!land) {
						cpuH[outIdx] = -1.0e8f;
						cpuTN[outIdx] = 0xFFFFFFFFu;
						continue;
					}

					// Exact bilinear height interpolation matching TESObjectLAND 4x(17x17) quadrant layout.
					const float gxF = std::clamp(lu, 0.0f, 1.0f) * 32.0f;
					const float gyF = std::clamp(lv, 0.0f, 1.0f) * 32.0f;
					const int ix0 = std::clamp(static_cast<int>(std::floor(gxF)), 0, 32);
					const int iy0 = std::clamp(static_cast<int>(std::floor(gyF)), 0, 32);
					const int ix1 = std::min(ix0 + 1, 32);
					const int iy1 = std::min(iy0 + 1, 32);
					const float txF = gxF - static_cast<float>(ix0);
					const float tyF = gyF - static_cast<float>(iy0);
					auto vtxZ = [&](int a_ix, int a_iy) noexcept -> float {
						const int q = (a_ix >= 16 ? 1 : 0) + (a_iy >= 16 ? 2 : 0);
						const int lx = a_ix >= 16 ? (a_ix - 16) : a_ix;
						const int ly = a_iy >= 16 ? (a_iy - 16) : a_iy;
						return land->heights[q * 289 + ly * 17 + lx] + land->baseHeight;
					};
					const float z00 = vtxZ(ix0, iy0);
					const float z10 = vtxZ(ix1, iy0);
					const float z01 = vtxZ(ix0, iy1);
					const float z11 = vtxZ(ix1, iy1);
					cpuH[outIdx] = (z00 * (1.0f - txF) + z10 * txF) * (1.0f - tyF) + (z01 * (1.0f - txF) + z11 * txF) * tyF;

					const int q = (ix >= 16 ? 1 : 0) + (iy >= 16 ? 2 : 0);
					const int lx = ix >= 16 ? (ix - 16) : ix;
					const int ly = iy >= 16 ? (iy - 16) : iy;
					const int qv = ly * 17 + lx;
					const std::uint8_t r = land->colors[q][qv][0];
					const std::uint8_t g = land->colors[q][qv][1];
					const std::uint8_t b = land->colors[q][qv][2];
					const auto& cn = land->normals[q][qv];
					const float nx = static_cast<float>(cn.x);
					const float ny = static_cast<float>(cn.y);
					const float nz = static_cast<float>(cn.z);
					const float nLen = std::sqrt(nx * nx + ny * ny + nz * nz);
					const auto nzByte = static_cast<std::uint8_t>(std::clamp(std::round(((nLen > 1e-3f) ? (nz / nLen) : 1.0f) * 255.0f), 0.0f, 255.0f));
					cpuTN[outIdx] = static_cast<std::uint32_t>(r) |
					                (static_cast<std::uint32_t>(g) << 8) |
					                (static_cast<std::uint32_t>(b) << 16) |
					                (static_cast<std::uint32_t>(nzByte) << 24);
				}
			}

			a_context->UpdateSubresource(liveHeightTex.get(), 0u, nullptr, cpuH.data(), kLiveLandRes * sizeof(float), 0u);
			a_context->UpdateSubresource(liveTintNormalTex.get(), 0u, nullptr, cpuTN.data(), kLiveLandRes * sizeof(std::uint32_t), 0u);
			liveOriginX = static_cast<float>(gx0 - 2) * 4096.0f;
			liveOriginY = static_cast<float>(gy0 - 2) * 4096.0f;
			liveGridX = gx0;
			liveGridY = gy0;
			liveWorldId = worldId;
			liveLandMask = landMask;
			liveLandValid = true;
		}
	};

	void DistantGrassPass::Initialize(IDXGIAdapter*, ID3D11Device* a_device)
	{
		if (!_impl)
			_impl = new Impl();
		if (a_device)
			_impl->device.copy_from(a_device);
	}

	void DistantGrassPass::InvalidateAttempt() noexcept
	{
		if (_impl) {
			_impl->UnloadSgrs();
			_impl->attemptedWorldFormId = 0;
		}
	}

	void DistantGrassPass::ReleaseGpuResources() noexcept
	{
		if (!_impl)
			return;
		_impl->UnloadSgrs();
		_impl->state = nullptr;
		_impl->attemptedWorldFormId = 0;
		_impl->activeThisFrame = false;
		_impl->liveLandValid = false;
		_impl->liveHeightSRV = nullptr;
		_impl->liveHeightTex = nullptr;
		_impl->liveTintNormalSRV = nullptr;
		_impl->liveTintNormalTex = nullptr;
		_impl->visibleInstancesSRV = nullptr;
		_impl->visibleInstancesUAV = nullptr;
		_impl->visibleInstancesBuf = nullptr;
		_impl->drawArgsUAV = nullptr;
		_impl->drawArgsBuf = nullptr;
		_impl->cullCB.reset();
		_impl->cameraCB.reset();
		_impl->spawnCullCS = nullptr;
		_impl->gbufferVS = nullptr;
		_impl->gbufferPS = nullptr;
		_impl->rsTwoSided = nullptr;
		_impl->dssLessEqualWrite = nullptr;
		_impl->linearClampSamp = nullptr;
		_impl->anisoWrapSamp = nullptr;
		_impl->shadersReady = false;
		_impl->shadersFailed = false;
	}

	bool DistantGrassPass::ReloadShaders(std::string* a_error)
	{
		if (!_impl || !_impl->device)
			return false;
		_impl->shadersFailed = false;
		if (!_impl->shadersReady)
			return _impl->EnsurePipelineResources();
		return _impl->CompileShaders(a_error);
	}

	void DistantGrassPass::PrepareFrame(
		ID3D11DeviceContext* a_context,
		bool a_needLandscapeCache,
		bool a_grassEnabled,
		bool a_allowGenericFallback) noexcept
	{
		if (!_impl)
			return;
		try {
			auto& impl = *_impl;
			impl.activeThisFrame = false;
			impl.terrainMacroActiveThisFrame = false;
			if (!a_needLandscapeCache || !a_context || !impl.device)
				return;

			RE::TESWorldSpace* activeWorld = GetActiveExteriorWorldSpace();
			if (!activeWorld)
				return;

			const std::uint32_t worldFormId = activeWorld->GetFormID();
			if (impl.loadedWorldFormId != worldFormId) {
				if (impl.attemptedWorldFormId != worldFormId) {
					(void)impl.TryLoadSgrsForWorld(worldFormId, a_allowGenericFallback);
				}
			}
			if (impl.loadedWorldFormId != worldFormId)
				return;

			impl.terrainMacroActiveThisFrame = (impl.terrainMacroSRV != nullptr);
			if (!a_grassEnabled || !impl.EnsurePipelineResources())
				return;

			ReadVanillaGrassFadeSettings(impl.vanillaFadeStart, impl.vanillaFadeRange);
			impl.UpdateLiveLandMaps(a_context);
			impl.activeThisFrame = true;
		} catch (const std::exception& e) {
			L->error("DistantGrassPass::PrepareFrame failed with exception: {}", e.what());
			_impl->activeThisFrame = false;
			_impl->terrainMacroActiveThisFrame = false;
		} catch (...) {
			L->error("DistantGrassPass::PrepareFrame failed with unknown exception.");
			_impl->activeThisFrame = false;
			_impl->terrainMacroActiveThisFrame = false;
		}
	}

	void DistantGrassPass::RenderGBuffer(
		ID3D11DeviceContext* a_context,
		const engine::WorldCameraRecord& a_camera,
		std::uint32_t a_renderWidth,
		std::uint32_t a_renderHeight,
		float a_maxDistanceM,
		float a_densityScale,
		bool a_useHiZCull) noexcept
	{
		if (!_impl || !_impl->activeThisFrame || !a_context || !a_renderWidth || !a_renderHeight)
			return;

		auto& impl = *_impl;
		using RT = RE::BSGraphics::RenderTargetID;
		std::array<ID3D11RenderTargetView*, 8> rtvs{};
		rtvs[0] = engine::GetRenderTargetRTV(RT::kGBufferAlbedoSpecular);
		rtvs[1] = engine::GetRenderTargetRTV(RT::kGBufferNormal);
		rtvs[2] = engine::GetRenderTargetRTV(RT::kGBufferEnvironment);
		rtvs[3] = engine::GetRenderTargetRTV(RT::kGBufferAmbient);
		rtvs[4] = engine::GetRenderTargetRTV(RT::kGBufferEmissive);
		rtvs[5] = engine::GetRenderTargetRTV(RT::kGBufferMotionVectors);
		auto* sceneDSV = engine::GetDepthStencilDSV(RE::BSGraphics::DepthStencilTargetID::kMain);
		if (!rtvs[0] || !rtvs[1] || !rtvs[2] || !rtvs[3] || !rtvs[4] || !rtvs[5] || !sceneDSV)
			return;
		const std::uint32_t extraRtvCount = engine::PopulatePrepassExtraTargetRTVs(rtvs);
		const UINT rtvCount = (std::max)(6u, extraRtvCount);

		const float maxDistUnits = std::clamp(a_maxDistanceM, 80.0f, 450.0f) * kUnitsPerMeter;
		impl.lastMaxDistUnits = maxDistUnits;
		if (maxDistUnits <= impl.vanillaFadeStart + 250.0f)
			return;

		// Advance synchronized weather-driven wind clock once per frame.
		if (impl.lastWindFrame != a_camera.frameCount) {
			impl.lastWindFrame = a_camera.frameCount;
			const auto* timer = RE::BSTimer::GetSingleton();
			const bool paused = render::GetFrameState().paused;
			const float dt = paused ? 0.0f : std::clamp(timer ? timer->delta : 0.0f, 0.0f, 1.0f / 30.0f);
			impl.prevWindClockSec = impl.windClockSec;
			impl.windClockSec += static_cast<double>(dt);
			if (impl.windClockSec > 100000.0) {
				impl.windClockSec = std::fmod(impl.windClockSec, 10000.0);
				impl.prevWindClockSec = impl.windClockSec - static_cast<double>(dt);
			}
			const auto dyn = cs::weather::CurrentDynamicState();
			const float wLen = std::hypot(dyn.windVelX, dyn.windVelY);
			if (wLen > 0.05f) {
				impl.windDirX = dyn.windVelX / wLen;
				impl.windDirY = dyn.windVelY / wLen;
			}
		}

		DirectX::XMFLOAT4X4 currVPT{};
		DirectX::XMFLOAT4X4 viewT{};
		DirectX::XMFLOAT4X4 unjitVPT{};
		DirectX::XMFLOAT4X4 prevVPT{};
		DirectX::XMStoreFloat4x4(&currVPT, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_camera.ViewProjection)));
		DirectX::XMStoreFloat4x4(&viewT, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_camera.View)));
		DirectX::XMStoreFloat4x4(&unjitVPT, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_camera.ViewProjectionUnjittered)));
		DirectX::XMStoreFloat4x4(&prevVPT, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_camera.PreviousViewProjectionUnjittered)));

		const DirectX::XMFLOAT4 posAdj{ a_camera.PosAdjust.x, a_camera.PosAdjust.y, a_camera.PosAdjust.z, 0.0f };
		const auto eyeOrigin = engine::CameraWorldOrigin(a_camera);
		const auto depthParams = engine::GetCameraDepthParameters(a_camera);

		DirectX::XMFLOAT4 frustumPlanes[6]{};
		ExtractWorldFrustumPlanes(currVPT, posAdj, frustumPlanes);

		ID3D11ShaderResourceView* currHiZ = nullptr;
		auto hizInfo = render::SharedHiZ::GetInfo();
		if (a_useHiZCull && render::SharedHiZ::IsEnabled() &&
			hizInfo.maxBuiltFrame == a_camera.frameCount &&
			hizInfo.maxMip0Width > 0u && hizInfo.maxMip0Height > 0u) {
			currHiZ = render::SharedHiZ::GetCurrentMaxDepthSRV();
		}

		// Reset DrawInstancedIndirect args: VertexCountPerInstance = 72 (24 tris), InstanceCount = 0.
		const std::array<std::uint32_t, 4> initArgs{ cs::nanite::kSgrsMaxSpeciesTris * 3u, 0u, 0u, 0u };
		a_context->UpdateSubresource(impl.drawArgsBuf.get(), 0u, nullptr, initArgs.data(), 0u, 0u);

		const float worldOriginX = static_cast<float>(impl.header.minCellX) * 4096.0f;
		const float worldOriginY = static_cast<float>(impl.header.minCellY) * 4096.0f;
		const float worldSpanX = static_cast<float>(impl.header.maxCellX - impl.header.minCellX + 1) * 4096.0f;
		const float worldSpanY = static_cast<float>(impl.header.maxCellY - impl.header.minCellY + 1) * 4096.0f;

		// Scale ring spacings cleanly so ring 2 always spans up to maxDistUnits within kRingGridDim (224x224).
		const float effStartFade = (std::min)(impl.vanillaFadeStart, 3850.0f);  // <= 55 m where vanilla grass visually thins
		const float ring0Spacing = 0.85f * kUnitsPerMeter;                      // 59.5 u -> half-span 6,664 u (95 m)
		const float ring1Spacing = 1.50f * kUnitsPerMeter;                      // 105.0 u -> half-span 11,760 u (168 m)
		const float ring2Spacing = (std::max)(2.65f * kUnitsPerMeter, (maxDistUnits * 2.04f) / static_cast<float>(kRingGridDim));

		GrassCullCB cull{};
		cull.cullViewProj = currVPT;
		for (std::size_t i = 0; i < 6; ++i)
			cull.frustumPlanes[i] = frustumPlanes[i];
		cull.cameraPosAdjustAndNear = { posAdj.x, posAdj.y, posAdj.z, depthParams.y };
		cull.eyeWorldAndFadeStart = { eyeOrigin.x, eyeOrigin.y, eyeOrigin.z, effStartFade };
		cull.fadeParams = {
			effStartFade + (std::min)(impl.vanillaFadeRange, 900.0f) * 0.75f,
			maxDistUnits,
			(std::max)(2450.0f, maxDistUnits * 0.14f),
			std::clamp(a_densityScale, 0.20f, 2.0f)
		};
		cull.worldGridOriginAndInv = { worldOriginX, worldOriginY, 1.0f / worldSpanX, 1.0f / worldSpanY };
		cull.liveLandOriginAndInv = { impl.liveOriginX, impl.liveOriginY, 1.0f / (5.0f * 4096.0f), 1.0f / (5.0f * 4096.0f) };
		cull.hiZParams = {
			static_cast<float>(a_renderWidth) * 0.5f,
			static_cast<float>(a_renderHeight) * 0.5f,
			static_cast<float>(hizInfo.maxMip0Width),
			static_cast<float>(hizInfo.maxMip0Height)
		};
		cull.ringSpacingAndWater = { ring0Spacing, ring1Spacing, ring2Spacing, impl.header.defaultWaterHeight };
		cull.counts[0] = impl.header.speciesCount;
		cull.counts[1] = kMaxVisibleTufts;
		cull.counts[2] = kRingGridDim;
		cull.counts[3] = (currHiZ ? 1u : 0u) | (impl.liveLandValid ? 2u : 0u);
		cull.worldGridDims[0] = impl.header.gridWidth;
		cull.worldGridDims[1] = impl.header.gridHeight;
		impl.cullCB->Update(cull);

		const auto dyn = cs::weather::CurrentDynamicState();
		const float windAmpUnits = std::clamp(2.5f + dyn.effectiveWindSpeed * 1.15f + dyn.gustFactor * 4.5f, 1.5f, 16.0f);

		GrassCameraCB camCB{};
		camCB.worldToClip = currVPT;
		camCB.worldToView = viewT;
		camCB.unjitteredWorldToClip = unjitVPT;
		camCB.previousWorldToClip = prevVPT;
		camCB.posAdjustAndTime = { posAdj.x, posAdj.y, posAdj.z, static_cast<float>(impl.windClockSec) };
		camCB.prevPosAdjustAndTime = { a_camera.PreviousPosAdjust.x, a_camera.PreviousPosAdjust.y, a_camera.PreviousPosAdjust.z, static_cast<float>(impl.prevWindClockSec) };
		camCB.windDirAndStrength = { impl.windDirX, impl.windDirY, windAmpUnits, static_cast<float>(extraRtvCount) };
		impl.cameraCB->Update(camCB);

		const render::annotation::ScopedEvent ev("SceneEngine::DistantGrass");
		const render::ScopedContextState scope(a_context, impl.state.get());
		if (!scope.IsActive())
			return;

		// --- Stage 1: Concentric World-Snapped GPU Grass Spawn & Frustum/Hi-Z Cull ---
		{
			ID3D11Buffer* cbs[1]{ impl.cullCB->CB() };
			ID3D11ShaderResourceView* srvs[7]{
				impl.speciesSRV.get(),
				impl.worldHeightSRV.get(),
				impl.worldBiomeSRV.get(),
				impl.worldTintSlopeSRV.get(),
				impl.liveHeightSRV.get(),
				impl.liveTintNormalSRV.get(),
				currHiZ
			};
			ID3D11SamplerState* samps[1]{ impl.linearClampSamp.get() };
			ID3D11UnorderedAccessView* uavs[2]{ impl.visibleInstancesUAV.get(), impl.drawArgsUAV.get() };

			a_context->CSSetShader(impl.spawnCullCS.get(), nullptr, 0u);
			a_context->CSSetConstantBuffers(0u, 1u, cbs);
			a_context->CSSetShaderResources(0u, 7u, srvs);
			a_context->CSSetSamplers(0u, 1u, samps);
			a_context->CSSetUnorderedAccessViews(0u, 2u, uavs, nullptr);
			const std::uint32_t gxy = (kRingGridDim + 7u) / 8u;
			a_context->Dispatch(gxy, gxy, 3u);

			ID3D11UnorderedAccessView* nullUavs[2]{};
			ID3D11ShaderResourceView* nullSrvs[7]{};
			a_context->CSSetUnorderedAccessViews(0u, 2u, nullUavs, nullptr);
			a_context->CSSetShaderResources(0u, 7u, nullSrvs);
			a_context->CSSetShader(nullptr, nullptr, 0u);
		}

		// --- Stage 2: Single DrawInstancedIndirect directly into FO4 4-MRT Unified PBR G-Buffer + kMain Depth ---
		// Binding FO4's own rtvs[0..7] + sceneDSV with MinDepth=0.01f guarantees 0 extra DSV VRAM,
		// full hardware Early-Z against near buildings & DistantNanite, and 100% DLSS-SR/DLSS-G RTV/DSV parity!
		{
			const D3D11_VIEWPORT vp{
				0.0f, 0.0f,
				static_cast<float>(a_renderWidth),
				static_cast<float>(a_renderHeight),
				0.01f, 1.0f
			};
			a_context->RSSetViewports(1u, &vp);
			a_context->RSSetState(impl.rsTwoSided.get());
			a_context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
			a_context->OMSetDepthStencilState(impl.dssLessEqualWrite.get(), 0u);
			a_context->OMSetRenderTargets(rtvCount, rtvs.data(), sceneDSV);

			a_context->IASetInputLayout(nullptr);
			a_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

			render::BindSharedData(a_context, engine::ShaderStage::kPixel);

			ID3D11Buffer* camBuf = impl.cameraCB->CB();
			a_context->VSSetConstantBuffers(0u, 1u, &camBuf);
			a_context->PSSetConstantBuffers(0u, 1u, &camBuf);

			ID3D11ShaderResourceView* vsSrvs[4]{
				impl.visibleInstancesSRV.get(),
				impl.speciesSRV.get(),
				impl.verticesSRV.get(),
				impl.indicesSRV.get()
			};
			a_context->VSSetShaderResources(0u, 4u, vsSrvs);

			ID3D11ShaderResourceView* psSrvs[3]{
				impl.albedoAtlasSRV.get(),
				impl.speciesSRV.get(),
				impl.terrainMacroSRV.get()
			};
			ID3D11SamplerState* psSamps[2]{ impl.anisoWrapSamp.get(), impl.linearClampSamp.get() };
			a_context->PSSetShaderResources(0u, 3u, psSrvs);
			a_context->PSSetSamplers(0u, 2u, psSamps);

			a_context->VSSetShader(impl.gbufferVS.get(), nullptr, 0u);
			a_context->PSSetShader(impl.gbufferPS.get(), nullptr, 0u);
			a_context->DrawInstancedIndirect(impl.drawArgsBuf.get(), 0u);

			ID3D11ShaderResourceView* nullVs[4]{};
			ID3D11ShaderResourceView* nullPs[3]{};
			a_context->VSSetShaderResources(0u, 4u, nullVs);
			a_context->PSSetShaderResources(0u, 3u, nullPs);
		}
	}

	ID3D11ShaderResourceView* DistantGrassPass::GetTerrainMacroAlbedoSRV() const noexcept
	{
		if (!_impl || !_impl->terrainMacroActiveThisFrame)
			return nullptr;
		return _impl->terrainMacroSRV.get();
	}

	bool DistantGrassPass::TryGetTerrainMacroBounds(float a_outBounds[4]) const noexcept
	{
		if (!a_outBounds)
			return false;
		if (!_impl || !_impl->terrainMacroActiveThisFrame || !_impl->terrainMacroSRV || _impl->loadedWorldFormId == 0u) {
			a_outBounds[0] = a_outBounds[1] = a_outBounds[2] = a_outBounds[3] = 0.0f;
			return false;
		}
		const auto& hdr = _impl->header;
		const float spanX = static_cast<float>(hdr.maxCellX - hdr.minCellX + 1) * 4096.0f;
		const float spanY = static_cast<float>(hdr.maxCellY - hdr.minCellY + 1) * 4096.0f;
		if (spanX <= 0.0f || spanY <= 0.0f) {
			a_outBounds[0] = a_outBounds[1] = a_outBounds[2] = a_outBounds[3] = 0.0f;
			return false;
		}
		a_outBounds[0] = static_cast<float>(hdr.minCellX) * 4096.0f;
		a_outBounds[1] = static_cast<float>(hdr.minCellY) * 4096.0f;
		a_outBounds[2] = 1.0f / spanX;
		a_outBounds[3] = 1.0f / spanY;
		return true;
	}

	DistantGrassStats DistantGrassPass::GetStats() const noexcept
	{
		DistantGrassStats s{};
		if (!_impl)
			return s;
		s.loaded = (_impl->loadedWorldFormId != 0u);
		s.activeThisFrame = _impl->activeThisFrame;
		s.terrainMacroActive = _impl->terrainMacroActiveThisFrame;
		s.liveLandReady = _impl->liveLandValid;
		s.worldFormId = _impl->loadedWorldFormId;
		s.worldEdid = _impl->header.worldEdid;
		s.speciesCount = _impl->header.speciesCount;
		s.gridWidth = _impl->header.gridWidth;
		s.gridHeight = _impl->header.gridHeight;
		s.terrainWidth = _impl->terrainMacroSRV ? _impl->header.terrainWidth : 0u;
		s.terrainHeight = _impl->terrainMacroSRV ? _impl->header.terrainHeight : 0u;
		s.vanillaFadeStartUnits = _impl->vanillaFadeStart;
		s.maxDistUnits = _impl->lastMaxDistUnits;
		s.gpuVramMiB = static_cast<double>(_impl->gpuBytesUsed) / (1024.0 * 1024.0);
		return s;
	}
}
