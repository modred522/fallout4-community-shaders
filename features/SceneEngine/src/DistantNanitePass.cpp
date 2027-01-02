#include "DistantNanitePass.h"

#include "DistantNaniteD3D12.h"
#include "Log.h"
#include "Render/Annotation.h"
#include "Render/D3D12/D3D12Backend.h"
#include "Render/Engine.h"
#include "Render/PrepassExtraTargets.h"
#include "Render/Scene/NaniteFormat.h"
#include "Render/Scene/SharedHiZ.h"
#include "Render/ScopedContextState.h"
#include "Render/SharedData.h"
#include "Render/SubstrateSlots.h"
#include "Utils/CSBuffer.h"
#include "Utils/CSUtil.h"
#include "Utils/ShaderCompile.h"
#include "Utils/ShaderDefines.h"
#include "World/Sky.h"

#include "BakeRunner.h"
#include "lz4.h"

#include <RE/B/BGSTerrainManager.h>
#include <RE/E/EXTERIOR_DATA.h>
#include <RE/G/GridCellArray.h>
#include <RE/N/NiNode.h>
#include <RE/P/PlayerCharacter.h>
#include <RE/T/TES.h>
#include <RE/T/TESDataHandler.h>
#include <RE/T/TESFile.h>
#include <RE/T/TESObjectCELL.h>
#include <RE/T/TESWorldSpace.h>

#include <DirectXMath.h>
#include <dxgi1_4.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace cs::features::scene_engine
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.sceneengine.nanite");

		constexpr const wchar_t* kCullCSPath = L"Data\\Shaders\\FO4\\SceneEngine\\NaniteDagCullCS.hlsl";
		constexpr const wchar_t* kGBufferShaderPath = L"Data\\Shaders\\FO4\\SceneEngine\\NaniteDagGBuffer.hlsl";
		constexpr const wchar_t* kGiInjectCSPath = L"Data\\Shaders\\FO4\\SceneEngine\\NaniteGiInjectCS.hlsl";
		constexpr const wchar_t* kCubemapProxyPath = L"Data\\Shaders\\FO4\\SceneEngine\\NaniteCubemapProxy.hlsl";
		constexpr const wchar_t* kCacheRelativeDir = L"Data\\F4SE\\Plugins\\CommonwealthShaders\\NaniteCache";

		constexpr std::uint32_t kArgsHeaderWords = 4u;
		constexpr std::uint32_t kBucketCount = 4u;
		constexpr std::uint32_t kArgsWords = kArgsHeaderWords + kBucketCount * 4u;
		constexpr std::uint32_t kMaxCandidates = 2097152u;
		constexpr std::uint32_t kMaxVisiblePerBucket = 524288u;
		constexpr std::uint32_t kCellMaskWords = (cs::nanite::kCellGridDim * cs::nanite::kCellGridDim) / 32u;
		constexpr std::uint32_t kCellTransitionTailWords = 16u;  // word0 = count (0..15), words1..15 = packed transitioning cells
		constexpr std::uint32_t kCellMaskGpuWords = kCellMaskWords + kCellTransitionTailWords;
		constexpr std::uint32_t kSharedVertTexWidth = 4096u;
		constexpr std::uint32_t kSharedTriTexWidth = 2048u;

		struct alignas(16) NaniteGiInjectCB
		{
			float regionMinAndVoxelSize[4]{};
			float regionMaxAndInvSize[4]{};
			std::int32_t regionMinVoxel[4]{};
			std::int32_t regionMaxVoxel[4]{};
			float worldOffsetAndCount[4]{};
		};
		static_assert(sizeof(NaniteGiInjectCB) == 80);

		struct alignas(16) NaniteCubemapFaceCB
		{
			DirectX::XMFLOAT4X4 faceViewProjRevZ{};
			float effectiveEyeWorld[4]{};
			float fogColorAndSigma[4]{};
			float ambientUpAndFlags[4]{};
			float ambientDownAndPad[4]{};
		};
		static_assert(sizeof(NaniteCubemapFaceCB) == 128);

		// Builds exact 90-degree Reverse-Z FaceViewProj matching DynamicCubemaps/CubemapCommon.hlsli GetCubemapSamplingVector
		// (transposed for HLSL mul(M, float4(relPos, 1.0)); near -> 1.0, infinite far -> 0.0).
		DirectX::XMFLOAT4X4 BuildCubemapFaceViewProjRevZ(std::uint32_t a_face, float a_nearClip) noexcept
		{
			// Exact face basis verified against CubemapCommon.hlsli:
			//   0 (+X): right=(0,0,-1), up=(0,1,0), fwd=(+1,0,0)
			//   1 (-X): right=(0,0,+1), up=(0,1,0), fwd=(-1,0,0)
			//   2 (+Y): right=(1,0,0),  up=(0,0,-1), fwd=(0,+1,0)
			//   3 (-Y): right=(1,0,0),  up=(0,0,+1), fwd=(0,-1,0)
			//   4 (+Z): right=(1,0,0),  up=(0,1,0),  fwd=(0,0,+1)
			//   5 (-Z): right=(-1,0,0), up=(0,1,0),  fwd=(0,0,-1)
			static constexpr float kRight[6][3]{
				{ 0.0f, 0.0f, -1.0f }, { 0.0f, 0.0f, 1.0f },
				{ 1.0f, 0.0f, 0.0f }, { 1.0f, 0.0f, 0.0f },
				{ 1.0f, 0.0f, 0.0f }, { -1.0f, 0.0f, 0.0f }
			};
			static constexpr float kUp[6][3]{
				{ 0.0f, 1.0f, 0.0f }, { 0.0f, 1.0f, 0.0f },
				{ 0.0f, 0.0f, -1.0f }, { 0.0f, 0.0f, 1.0f },
				{ 0.0f, 1.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }
			};
			static constexpr float kFwd[6][3]{
				{ 1.0f, 0.0f, 0.0f }, { -1.0f, 0.0f, 0.0f },
				{ 0.0f, 1.0f, 0.0f }, { 0.0f, -1.0f, 0.0f },
				{ 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, -1.0f }
			};
			const std::uint32_t f = a_face % 6u;
			DirectX::XMFLOAT4X4 m{};
			// Row 0 = X clip = dot(right, p)
			m._11 = kRight[f][0];
			m._12 = kRight[f][1];
			m._13 = kRight[f][2];
			m._14 = 0.0f;
			// Row 1 = Y clip = dot(up, p)
			m._21 = kUp[f][0];
			m._22 = kUp[f][1];
			m._23 = kUp[f][2];
			m._24 = 0.0f;
			// Row 2 = Z clip (reverse-Z infinite far: z_clip = nearClip, w_clip = dot(fwd, p) -> ndcZ = near/fwd in (0,1])
			m._31 = 0.0f;
			m._32 = 0.0f;
			m._33 = 0.0f;
			m._34 = a_nearClip;
			// Row 3 = W clip = dot(fwd, p)
			m._41 = kFwd[f][0];
			m._42 = kFwd[f][1];
			m._43 = kFwd[f][2];
			m._44 = 0.0f;
			return m;
		}

		struct alignas(16) NaniteCullCB
		{
			DirectX::XMFLOAT4X4 cullViewProj{};
			DirectX::XMFLOAT4 frustumPlanes[6]{};
			DirectX::XMFLOAT4 effectivePosAdjust{};
			DirectX::XMFLOAT4 effectiveEyeWorld{};
			DirectX::XMFLOAT4 worldOffsetAndError{};
			DirectX::XMFLOAT4 hiZParams{};
			std::uint32_t counts[4]{};
			float shadowParams[4]{};
		};
		static_assert(sizeof(NaniteCullCB) == 256);

		struct alignas(16) NaniteCameraCB
		{
			DirectX::XMFLOAT4X4 worldToClip{};
			DirectX::XMFLOAT4X4 worldToClipRevZ{};
			DirectX::XMFLOAT4X4 worldToView{};
			DirectX::XMFLOAT4X4 unjitteredWorldToClip{};
			DirectX::XMFLOAT4X4 previousWorldToClip{};
			DirectX::XMFLOAT4 effectivePosAdjust{};
			DirectX::XMFLOAT4 effectivePrevPosAdjust{};
			DirectX::XMFLOAT4 worldOffsetAndFlags{};
			DirectX::XMFLOAT4 renderDim{};
		};
		static_assert(sizeof(NaniteCameraCB) == 384);

		// Builds exact double-precision Reverse-Z WorldToClip (near->1.0, far->0.0) transposed for HLSL mul(M, v).
		// Gives ~0.06 mm depth precision at 500 m and ~0.25 mm at 2 km in D32_FLOAT (vs 5-80 m in FO4 D24_UNORM!).
		[[nodiscard]] DirectX::XMFLOAT4X4 BuildReverseZWorldToClipT(const engine::WorldCameraRecord& a_camera) noexcept
		{
			const auto dp = engine::GetCameraDepthParameters(a_camera);
			const double f = static_cast<double>(dp.x);
			const double n = static_cast<double>(dp.y);
			const double invSpan = 1.0 / (std::max)(f - n, 1e-4);

			double V[4][4]{};
			double P[4][4]{};
			for (int r = 0; r < 4; ++r) {
				for (int c = 0; c < 4; ++c) {
					V[r][c] = static_cast<double>(a_camera.View.m[r][c]);
					P[r][c] = static_cast<double>(a_camera.Projection.m[r][c]);
				}
			}
			// Replace row-vector Standard-Z column 2 (f/(f-n), -f*n/(f-n)) with exact Reverse-Z (-n/(f-n), +f*n/(f-n)).
			P[2][2] = -n * invSpan;
			P[3][2] = (f * n) * invSpan;

			DirectX::XMFLOAT4X4 out{};
			for (int r = 0; r < 4; ++r) {
				for (int c = 0; c < 4; ++c) {
					double sum = 0.0;
					for (int k = 0; k < 4; ++k)
						sum += V[r][k] * P[k][c];
					// Transpose into HLSL column-vector row-major layout.
					out.m[c][r] = static_cast<float>(sum);
				}
			}
			return out;
		}

		void ExtractWorldFrustumPlanes(
			const DirectX::XMFLOAT4X4& a_viewProjT,
			const DirectX::XMFLOAT4& a_origin,
			DirectX::XMFLOAT4 (&a_planes)[6]) noexcept
		{
			const auto& m = a_viewProjT.m;
			auto makePlane = [&](float a, float b, float c, float d) -> DirectX::XMFLOAT4 {
				const float len = std::sqrt(a * a + b * b + c * c);
				const float inv = len > 1e-8f ? (1.0f / len) : 1.0f;
				const float nx = a * inv;
				const float ny = b * inv;
				const float nz = c * inv;
				const float nw = d * inv - (nx * a_origin.x + ny * a_origin.y + nz * a_origin.z);
				return { nx, ny, nz, nw };
			};
			a_planes[0] = makePlane(m[3][0] + m[0][0], m[3][1] + m[0][1], m[3][2] + m[0][2], m[3][3] + m[0][3]);
			a_planes[1] = makePlane(m[3][0] - m[0][0], m[3][1] - m[0][1], m[3][2] - m[0][2], m[3][3] - m[0][3]);
			a_planes[2] = makePlane(m[3][0] + m[1][0], m[3][1] + m[1][1], m[3][2] + m[1][2], m[3][3] + m[1][3]);
			a_planes[3] = makePlane(m[3][0] - m[1][0], m[3][1] - m[1][1], m[3][2] - m[1][2], m[3][3] - m[1][3]);
			a_planes[4] = makePlane(m[2][0], m[2][1], m[2][2], m[2][3]);
			a_planes[5] = makePlane(m[3][0] - m[2][0], m[3][1] - m[2][1], m[3][2] - m[2][2], m[3][3] - m[2][3]);
		}

		[[nodiscard]] bool ReadAndDecompressSection(
			std::ifstream& a_ifs,
			std::uint64_t a_fileSize,
			const cs::nanite::SnanSection& a_sec,
			std::vector<std::uint8_t>& a_out)
		{
			a_out.clear();
			if (a_sec.uncompressedBytes == 0)
				return true;
			constexpr std::uint64_t kMaxSectionBytes = 512ull * 1024ull * 1024ull;
			if (a_sec.compressedBytes == 0 ||
				a_sec.compressedBytes > kMaxSectionBytes ||
				a_sec.uncompressedBytes > kMaxSectionBytes ||
				a_sec.fileOffset > a_fileSize ||
				a_sec.compressedBytes > a_fileSize - a_sec.fileOffset) {
				return false;
			}

			std::vector<std::uint8_t> comp(static_cast<std::size_t>(a_sec.compressedBytes));
			a_ifs.seekg(static_cast<std::streamoff>(a_sec.fileOffset), std::ios::beg);
			if (!a_ifs.read(reinterpret_cast<char*>(comp.data()), static_cast<std::streamsize>(comp.size())))
				return false;

			a_out.resize(static_cast<std::size_t>(a_sec.uncompressedBytes));
			const int decoded = LZ4_decompress_safe(
				reinterpret_cast<const char*>(comp.data()),
				reinterpret_cast<char*>(a_out.data()),
				static_cast<int>(comp.size()),
				static_cast<int>(a_out.size()));
			return decoded == static_cast<int>(a_out.size());
		}

		[[nodiscard]] winrt::com_ptr<ID3D11ShaderResourceView> CreateImmutableStructuredSRV(
			ID3D11Device* a_device,
			const void* a_data,
			std::uint32_t a_stride,
			std::uint32_t a_count,
			const char* a_name,
			winrt::com_ptr<ID3D11Buffer>& a_outBuf)
		{
			if (!a_device || !a_data || a_count == 0u || a_stride == 0u)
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

		[[nodiscard]] winrt::com_ptr<ID3D11ShaderResourceView> CreatePackedUint4Texture2D(
			ID3D11Device* a_device,
			ID3D11DeviceContext* a_context,
			std::vector<std::uint8_t>& a_data,
			std::uint32_t a_width,
			std::uint64_t a_trailingPadBytes,
			const char* a_name,
			winrt::com_ptr<ID3D11Texture2D>& a_outTex,
			std::unique_ptr<render::d3d12::SharedChannelTexture>& a_outShared)
		{
			if (!a_device || a_data.empty() || a_width == 0u)
				return nullptr;
			const std::uint64_t totalTexels = ((a_data.size() + a_trailingPadBytes) + 15ull) / 16ull;
			const std::uint32_t height = static_cast<std::uint32_t>((totalTexels + a_width - 1ull) / a_width);
			if (height == 0u || height > 16384u)
				return nullptr;

			const std::uint32_t rowPitch = a_width * 16u;
			const std::size_t paddedBytes = static_cast<std::size_t>(rowPitch) * height;
			if (a_data.size() < paddedBytes)
				a_data.resize(paddedBytes, 0u);

			// V1-2: Share immutable .snan geometry zero-copy D3D11<->D3D12 (saves ~118 MiB on Commonwealth).
			auto& backend = render::D3D12Backend::Get();
			if (a_context && backend.IsReady() && !backend.IsFaulted()) {
				D3D11_TEXTURE2D_DESC sharedDesc{};
				sharedDesc.Width = a_width;
				sharedDesc.Height = height;
				sharedDesc.MipLevels = 1u;
				sharedDesc.ArraySize = 1u;
				sharedDesc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
				sharedDesc.SampleDesc.Count = 1u;
				sharedDesc.Usage = D3D11_USAGE_DEFAULT;
				sharedDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				auto sharedTex = backend.CreateSharedChannelTexture(
					sharedDesc, a_name, render::d3d12::SharedOrigin::kD3D11, true);
				if (sharedTex && sharedTex->texture11 && sharedTex->srv11 && sharedTex->resource12 &&
					sharedTex->srvIndex12 != render::d3d12::kInvalidDescriptorIndex) {
					a_context->UpdateSubresource(sharedTex->texture11.get(), 0u, nullptr, a_data.data(), rowPitch, 0u);
					a_outShared = std::move(sharedTex);
					a_outTex = a_outShared->texture11;
					return a_outShared->srv11;
				}
				if (sharedTex) {
					sharedTex->RetireDeferred(backend.DeferredRelease(), &backend.Descriptors(), backend.NextRetireFenceValue());
				}
			}

			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = a_width;
			desc.Height = height;
			desc.MipLevels = 1u;
			desc.ArraySize = 1u;
			desc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
			desc.SampleDesc.Count = 1u;
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			D3D11_SUBRESOURCE_DATA init{ a_data.data(), rowPitch, 0u };
			if (FAILED(a_device->CreateTexture2D(&desc, &init, a_outTex.put())))
				return nullptr;
			render::annotation::SetName(a_outTex.get(), a_name);

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Texture2D.MostDetailedMip = 0u;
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

		[[nodiscard]] bool QueryViewTextureDims(ID3D11View* a_view, std::uint32_t& a_w, std::uint32_t& a_h) noexcept
		{
			if (!a_view)
				return false;
			winrt::com_ptr<ID3D11Resource> res;
			a_view->GetResource(res.put());
			winrt::com_ptr<ID3D11Texture2D> tex;
			if (!res || FAILED(res->QueryInterface(IID_PPV_ARGS(tex.put()))))
				return false;
			D3D11_TEXTURE2D_DESC desc{};
			tex->GetDesc(&desc);
			if (desc.Width == 0u || desc.Height == 0u)
				return false;
			a_w = desc.Width;
			a_h = desc.Height;
			return true;
		}

		[[nodiscard]] RE::TESWorldSpace* GetActiveExteriorWorldSpace() noexcept
		{
			auto* tes = RE::TES::GetSingleton();
			if (!tes || tes->interiorCell != nullptr)
				return nullptr;
			if (auto* grid = tes->gridCells; grid && grid->gridCell && grid->dimension > 0u) {
				const std::uint32_t dim = grid->dimension;
				const std::uint32_t centerIdx = (dim / 2u) * dim + (dim / 2u);
				if (auto* cell = grid->gridCell[centerIdx].cell; cell && cell->worldSpace)
					return cell->worldSpace;
				const std::uint32_t total = dim * dim;
				for (std::uint32_t i = 0; i < total; ++i) {
					if (auto* cell = grid->gridCell[i].cell; cell && cell->worldSpace)
						return cell->worldSpace;
				}
			}
			if (auto* pc = RE::PlayerCharacter::GetSingleton()) {
				if (auto* cell = pc->parentCell; cell && cell->worldSpace)
					return cell->worldSpace;
			}
			return nullptr;
		}
	}

	struct DistantNanitePass::Impl
	{
		IDXGIAdapter* adapter = nullptr;
		ID3D11Device* device = nullptr;
		bool shadersReady = false;
		bool shadersFailed = false;

		winrt::com_ptr<ID3DDeviceContextState> state;
		winrt::com_ptr<ID3D11ComputeShader> instanceCutCS;
		winrt::com_ptr<ID3D11ComputeShader> finalizeDispatchCS;
		winrt::com_ptr<ID3D11ComputeShader> clusterCullCS;
		winrt::com_ptr<ID3D11ComputeShader> shadowCullCS;
		winrt::com_ptr<ID3D11VertexShader> gbufferVS;
		winrt::com_ptr<ID3D11PixelShader> gbufferPSOpaque;
		winrt::com_ptr<ID3D11PixelShader> gbufferPSAlpha;
		winrt::com_ptr<ID3D11VertexShader> shadowVS;
		winrt::com_ptr<ID3D11PixelShader> shadowPSAlpha;
		winrt::com_ptr<ID3D11VertexShader> depthMergeVS;
		winrt::com_ptr<ID3D11PixelShader> depthSeedPS;
		winrt::com_ptr<ID3D11PixelShader> depthSeedColorPS;
		winrt::com_ptr<ID3D11PixelShader> depthMergePS;
		winrt::com_ptr<ID3D11PixelShader> visResolvePS;

		// Phase D3-A + v1.1: Lazy D3D12 SM6.6 Visibility Buffer path (async overlap eliminates cross-API fence bubble!).
		DistantNaniteD3D12 d3d12Vis;
		DistantNaniteD3D12::PendingAsyncVis asyncVisPending{};
		NaniteVisOutputs asyncVisOut{};
		std::uint64_t asyncVisFrame = 0;
		std::uint32_t asyncVisVpW = 0;
		std::uint32_t asyncVisVpH = 0;
		std::unique_ptr<render::d3d12::SharedChannelTexture> nearRevZShared;
		std::uint32_t nearRevZSharedW = 0;
		std::uint32_t nearRevZSharedH = 0;
		bool d3d12ActiveThisFrame = false;
		bool d3d12UploadFailed = false;
		// Phase G3b shaders & proxy cubemap targets (< 1 MiB VRAM).
		winrt::com_ptr<ID3D11ComputeShader> giInjectCS;
		winrt::com_ptr<ID3D11VertexShader> cubemapVS;
		winrt::com_ptr<ID3D11PixelShader> cubemapPSOpaque;
		winrt::com_ptr<ID3D11PixelShader> cubemapPSAlpha;
		winrt::com_ptr<ID3D11ComputeShader> mergeCubemapCS;
		std::unique_ptr<buffer::ConstantBuffer> giInjectCB;
		std::unique_ptr<buffer::ConstantBuffer> cubemapFaceCB;
		winrt::com_ptr<ID3D11Texture2D> proxyCubeTex;
		winrt::com_ptr<ID3D11ShaderResourceView> proxyCubeSRV;
		std::array<winrt::com_ptr<ID3D11RenderTargetView>, 6> proxyCubeFaceRTVs{};
		winrt::com_ptr<ID3D11Texture2D> proxyDepthTex;
		winrt::com_ptr<ID3D11DepthStencilView> proxyDepthDSV;
		std::uint32_t proxyCubeSize = 0;
		bool proxyCacheValid = false;
		std::uint32_t proxyCacheWorldId = 0;
		DirectX::XMFLOAT3 proxyCacheEye{ 0.0f, 0.0f, 0.0f };
		DirectX::XMFLOAT3 proxyCacheSunDir{ 0.0f, 0.0f, 1.0f };
		std::uint64_t giInjectionsTotal = 0;
		std::uint64_t cubemapProxyRendersTotal = 0;
		bool bakeFinishedPending = false;

		winrt::com_ptr<ID3D11RasterizerState> cullBackRS;
		winrt::com_ptr<ID3D11RasterizerState> cullNoneRS;
		winrt::com_ptr<ID3D11RasterizerState> shadowRS;
		winrt::com_ptr<ID3D11DepthStencilState> depthLessEqual;
		winrt::com_ptr<ID3D11DepthStencilState> depthAlwaysWrite;
		winrt::com_ptr<ID3D11DepthStencilState> depthReverseZGreater;
		winrt::com_ptr<ID3D11DepthStencilState> depthMergeLess;
		winrt::com_ptr<ID3D11SamplerState> anisoWrapSampler;

		// Private D32_FLOAT Reverse-Z depth target for mathematically zero distant Z-fighting.
		winrt::com_ptr<ID3D11Texture2D> revZTex;
		winrt::com_ptr<ID3D11DepthStencilView> revZDSV;
		winrt::com_ptr<ID3D11ShaderResourceView> revZSRV;
		std::uint32_t revZWidth = 0;
		std::uint32_t revZHeight = 0;

		std::unique_ptr<buffer::ConstantBuffer> cullCB;
		std::unique_ptr<buffer::ConstantBuffer> drawCB;
		std::unique_ptr<buffer::ConstantBuffer> cameraCB;
		std::unique_ptr<buffer::StructuredBuffer> loadedCellMaskBuf;
		std::unique_ptr<buffer::StructuredBuffer> candidateBuf;
		std::unique_ptr<buffer::StructuredBuffer> visibleBuf;

		winrt::com_ptr<ID3D11Buffer> drawArgs;
		winrt::com_ptr<ID3D11UnorderedAccessView> drawArgsUAV;
		winrt::com_ptr<ID3D11Buffer> dispatchArgs;
		winrt::com_ptr<ID3D11UnorderedAccessView> dispatchArgsUAV;

		// Loaded .snan GPU asset set (zero VRAM when unloaded).
		std::uint32_t loadedWorldFormId = 0;
		std::uint32_t attemptedWorldFormId = 0;
		std::string loadedWorldEdid;
		std::string loadedSnanFilePath;
		std::string loadedSnanFileName;
		bool usedGenericFallback = false;
		bool autoBakeAttemptedForWorld = false;
		bool reloadPendingAfterBake = false;
		cs::nanite::SnanHeader header{};
		winrt::com_ptr<ID3D11Buffer> meshesBuf;
		winrt::com_ptr<ID3D11ShaderResourceView> meshesSRV;
		winrt::com_ptr<ID3D11Buffer> groupsBuf;
		winrt::com_ptr<ID3D11ShaderResourceView> groupsSRV;
		winrt::com_ptr<ID3D11Buffer> clustersBuf;
		winrt::com_ptr<ID3D11ShaderResourceView> clustersSRV;
		winrt::com_ptr<ID3D11Texture2D> verticesTex;
		winrt::com_ptr<ID3D11ShaderResourceView> verticesSRV;
		std::unique_ptr<render::d3d12::SharedChannelTexture> verticesShared;  // V1-2: zero-copy D3D11<->D3D12 SnanVertex R32G32B32A32_UINT
		winrt::com_ptr<ID3D11Texture2D> triIndicesTex;
		winrt::com_ptr<ID3D11ShaderResourceView> triIndicesSRV;
		std::unique_ptr<render::d3d12::SharedChannelTexture> triIndicesShared;  // V1-2: zero-copy D3D11<->D3D12 TriIndices R32G32B32A32_UINT
		winrt::com_ptr<ID3D11Buffer> instancesBuf;
		winrt::com_ptr<ID3D11ShaderResourceView> instancesSRV;
		winrt::com_ptr<ID3D11Buffer> materialsBuf;
		winrt::com_ptr<ID3D11ShaderResourceView> materialsSRV;
		winrt::com_ptr<ID3D11Texture2D> albedoAtlasTex;
		winrt::com_ptr<ID3D11ShaderResourceView> albedoAtlasSRV;
		std::unique_ptr<render::d3d12::SharedChannelTexture> albedoAtlasShared;  // O2-4: zero-copy D3D11<->D3D12 shared BC3 Texture2DArray
		winrt::com_ptr<ID3D11Texture2D> normalAtlasTex;
		winrt::com_ptr<ID3D11ShaderResourceView> normalAtlasSRV;
		std::uint64_t residentVramBytes = 0;

		// Per-frame active state
		bool activeThisFrame = false;
		bool childSkylineActive = false;
		DirectX::XMFLOAT3 worldOffset{ 0.0f, 0.0f, 0.0f };
		std::array<std::uint32_t, kCellMaskWords> cellMask{};
		std::array<std::uint32_t, kCellMaskGpuWords> cellMaskGpu{};
		std::array<std::uint32_t, kCellMaskWords> prevCellMask{};
		bool hasPrevCellMask = false;
		std::uint32_t prevCellMaskWorldId = 0;
		std::chrono::steady_clock::time_point lastCellMaskTime{};
		struct CellTransitionState
		{
			float elapsed = 0.0f;
			float startFade = 1.0f;
			bool fadingOut = true;  // true = newly attached (1->0), false = newly detached (0->1)
		};
		std::unordered_map<std::uint32_t, CellTransitionState> cellTransitions;
		std::uint32_t transitionCellCount = 0;
		std::uint32_t maskedCellCount = 0;
		std::uint64_t cellMaskGeneration = 1;
		bool cellMaskUploadedD3D11 = false;
		ID3D11RenderTargetView* cachedTargetRtv0 = nullptr;
		std::uint32_t cachedTargetAllocW = 0;
		std::uint32_t cachedTargetAllocH = 0;
		std::uint32_t shadowDrawsFrame = 0;
		std::uint64_t totalShadowDraws = 0;

		// Surgical vanilla .bto/.btt suppression tracking (FormID-based so cross-world unload/reload never UAFs).
		bool vanillaSuppressed = false;
		std::uint32_t suppressedWorldFormId = 0;
		RE::BGSTerrainManager::CullState savedCullState{};
		bool savedObjectsCulled = false;
		bool savedTreesCulled = false;

		// Built-in low-priority in-process background baker state (detached thread holding shared_ptr so
		// ReleaseGpuResources/ExitProcess never blocks on join() under LdrpLoaderLock).
		struct BakerJobState
		{
			std::atomic<bool> finished{ false };
			std::atomic<bool> succeeded{ false };
			std::uint32_t worldFormId = 0;
			double elapsedSeconds = 0.0;
			std::string error;
		};
		std::shared_ptr<BakerJobState> activeBakeJob;
		std::uint32_t bakingWorldFormId = 0;

		bool IsBakerRunning() noexcept
		{
			if (!activeBakeJob)
				return false;
			if (activeBakeJob->finished.load(std::memory_order_acquire)) {
				const bool ok = activeBakeJob->succeeded.load(std::memory_order_relaxed);
				const std::uint32_t wid = activeBakeJob->worldFormId;
				const double sec = activeBakeJob->elapsedSeconds;
				const std::string err = activeBakeJob->error;
				activeBakeJob.reset();
				if (ok) {
					L->info("DistantNanitePass: built-in background baker finished for world 0x{:08X} in {:.2f}s.", wid, sec);
					// Force reload on next frame even when generic fallback was already loaded.
					attemptedWorldFormId = 0;
					reloadPendingAfterBake = true;
					bakeFinishedPending = true;
				} else {
					L->warn("DistantNanitePass: built-in background baker failed for world 0x{:08X}: {}", wid, err);
				}
				return false;
			}
			return true;
		}

		void ReleaseD3D12VisResources() noexcept
		{
			if (asyncVisPending.active) {
				(void)d3d12Vis.WaitAsync(asyncVisPending);
			}
			asyncVisOut = {};
			asyncVisFrame = 0;
			asyncVisVpW = 0;
			asyncVisVpH = 0;
			d3d12ActiveThisFrame = false;
			d3d12UploadFailed = false;
			d3d12Vis.ReleaseAll();
			if (nearRevZShared) {
				auto& backend = render::D3D12Backend::Get();
				if (backend.IsReady() && !backend.IsFaulted()) {
					nearRevZShared->RetireDeferred(backend.DeferredRelease(), &backend.Descriptors(), backend.NextRetireFenceValue());
				} else {
					nearRevZShared->AbandonOnFault();
				}
				nearRevZShared.reset();
			}
			nearRevZSharedW = 0;
			nearRevZSharedH = 0;
		}

		[[nodiscard]] bool EnsureNearRevZShared(std::uint32_t a_w, std::uint32_t a_h) noexcept
		{
			if (nearRevZShared && nearRevZSharedW == a_w && nearRevZSharedH == a_h)
				return true;
			auto& backend = render::D3D12Backend::Get();
			if (!backend.IsReady() || backend.IsFaulted() || a_w == 0 || a_h == 0)
				return false;
			if (nearRevZShared) {
				nearRevZShared->RetireDeferred(backend.DeferredRelease(), &backend.Descriptors(), backend.NextRetireFenceValue());
				nearRevZShared.reset();
			}
			nearRevZSharedW = 0;
			nearRevZSharedH = 0;

			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = a_w;
			desc.Height = a_h;
			desc.MipLevels = 1u;
			desc.ArraySize = 1u;
			desc.Format = DXGI_FORMAT_R32_FLOAT;
			desc.SampleDesc.Count = 1u;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
			nearRevZShared = backend.CreateSharedChannelTexture(
				desc, "NaniteVis/NearRevZ", render::d3d12::SharedOrigin::kD3D11, true);
			if (!nearRevZShared || !nearRevZShared->rtv11) {
				nearRevZShared.reset();
				return false;
			}
			nearRevZSharedW = a_w;
			nearRevZSharedH = a_h;
			return true;
		}

		[[nodiscard]] bool EnsureD3D12SnanUploaded() noexcept
		{
			try {
				if (d3d12Vis.HasAsset())
					return true;
				if (d3d12UploadFailed || loadedSnanFilePath.empty() || !DistantNaniteD3D12::IsSupported())
					return false;

				std::ifstream ifs(loadedSnanFilePath, std::ios::binary | std::ios::ate);
				if (!ifs) {
					d3d12UploadFailed = true;
					return false;
				}
				const auto fileEnd = ifs.tellg();
				if (fileEnd < static_cast<std::streamoff>(sizeof(cs::nanite::SnanHeader))) {
					d3d12UploadFailed = true;
					return false;
				}
				const std::uint64_t fileSize = static_cast<std::uint64_t>(fileEnd);
				ifs.seekg(0, std::ios::beg);

				cs::nanite::SnanHeader hdr{};
				if (!ifs.read(reinterpret_cast<char*>(&hdr), sizeof(hdr)) || hdr.magic != cs::nanite::kSnanMagic) {
					d3d12UploadFailed = true;
					return false;
				}
				const bool hasSharedVerts = verticesShared && verticesShared->resource12 &&
				                            verticesShared->srvIndex12 != render::d3d12::kInvalidDescriptorIndex;
				const bool hasSharedTris = triIndicesShared && triIndicesShared->resource12 &&
				                           triIndicesShared->srvIndex12 != render::d3d12::kInvalidDescriptorIndex;
				std::vector<std::uint8_t> meshes, groups, clusters, vertices, triIndices, instances, materials, albedoAtlas;
				if (!ReadAndDecompressSection(ifs, fileSize, hdr.secMeshes, meshes) ||
					!ReadAndDecompressSection(ifs, fileSize, hdr.secGroups, groups) ||
					!ReadAndDecompressSection(ifs, fileSize, hdr.secClusters, clusters) ||
					(!hasSharedVerts && !ReadAndDecompressSection(ifs, fileSize, hdr.secVertices, vertices)) ||
					(!hasSharedTris && !ReadAndDecompressSection(ifs, fileSize, hdr.secTriIndices, triIndices)) ||
					!ReadAndDecompressSection(ifs, fileSize, hdr.secInstances, instances) ||
					!ReadAndDecompressSection(ifs, fileSize, hdr.secMaterials, materials)) {
					d3d12UploadFailed = true;
					return false;
				}
				const bool hasSharedAlbedo = albedoAtlasShared && albedoAtlasShared->resource12 &&
				                             albedoAtlasShared->srvIndex12 != render::d3d12::kInvalidDescriptorIndex;
				if (!hasSharedAlbedo && hdr.albedoSliceCount > 0) {
					(void)ReadAndDecompressSection(ifs, fileSize, hdr.secAlbedoAtlas, albedoAtlas);
				}
				if (!d3d12Vis.UploadSnanAsset(
						hdr, meshes, groups, clusters, vertices, triIndices, instances, materials, albedoAtlas,
						hasSharedAlbedo ? albedoAtlasShared.get() : nullptr,
						hasSharedVerts ? verticesShared.get() : nullptr,
						hasSharedTris ? triIndicesShared.get() : nullptr)) {
					d3d12UploadFailed = true;
					return false;
				}
				return true;
			} catch (const std::exception& e) {
				L->error("DistantNanitePass::EnsureD3D12SnanUploaded failed with exception: {}", e.what());
				d3d12UploadFailed = true;
				return false;
			} catch (...) {
				L->error("DistantNanitePass::EnsureD3D12SnanUploaded failed with unknown exception.");
				d3d12UploadFailed = true;
				return false;
			}
		}

		void ReleaseSnanAsset() noexcept
		{
			d3d12Vis.ReleaseSnanAsset();
			d3d12UploadFailed = false;
			d3d12ActiveThisFrame = false;
			loadedWorldFormId = 0;
			loadedWorldEdid.clear();
			loadedSnanFilePath.clear();
			loadedSnanFileName.clear();
			usedGenericFallback = false;
			header = {};
			meshesSRV = nullptr;
			meshesBuf = nullptr;
			groupsSRV = nullptr;
			groupsBuf = nullptr;
			clustersSRV = nullptr;
			clustersBuf = nullptr;
			verticesSRV = nullptr;
			verticesTex = nullptr;
			triIndicesSRV = nullptr;
			triIndicesTex = nullptr;
			auto retireShared = [](std::unique_ptr<render::d3d12::SharedChannelTexture>& a_tex) {
				if (!a_tex)
					return;
				auto& backend = render::D3D12Backend::Get();
				if (backend.IsReady() && !backend.IsFaulted()) {
					a_tex->RetireDeferred(backend.DeferredRelease(), &backend.Descriptors(), backend.NextRetireFenceValue());
				} else {
					a_tex->AbandonOnFault();
				}
				a_tex.reset();
			};
			retireShared(verticesShared);
			retireShared(triIndicesShared);
			instancesSRV = nullptr;
			instancesBuf = nullptr;
			materialsSRV = nullptr;
			materialsBuf = nullptr;
			albedoAtlasSRV = nullptr;
			albedoAtlasTex = nullptr;
			retireShared(albedoAtlasShared);
			normalAtlasSRV = nullptr;
			normalAtlasTex = nullptr;
			residentVramBytes = 0;
		}

		void RestoreVanillaLodNow() noexcept
		{
			if (!vanillaSuppressed)
				return;
			if (auto* objNode = RE::BGSTerrainManager::GetObjectsNode())
				objNode->SetAppCulled(savedObjectsCulled);
			if (auto* treeNode = RE::BGSTerrainManager::GetTreesNode())
				treeNode->SetAppCulled(savedTreesCulled);
			if (suppressedWorldFormId != 0) {
				if (auto* world = RE::TESForm::GetFormByID<RE::TESWorldSpace>(suppressedWorldFormId);
					world && world->terrainManager) {
					world->terrainManager->activeCullState = savedCullState;
					world->terrainManager->needsImmediateUpdate = true;
				}
			}
			vanillaSuppressed = false;
			suppressedWorldFormId = 0;
			L->info("DistantNanitePass: restored vanilla .bto/.btt LOD nodes.");
		}

		void SuppressVanillaLod(RE::TESWorldSpace* a_targetWorld) noexcept
		{
			const std::uint32_t targetId = a_targetWorld ? a_targetWorld->GetFormID() : 0u;
			if (vanillaSuppressed && suppressedWorldFormId != 0 && suppressedWorldFormId != targetId) {
				RestoreVanillaLodNow();
			}

			auto* objNode = RE::BGSTerrainManager::GetObjectsNode();
			auto* treeNode = RE::BGSTerrainManager::GetTreesNode();
			auto* tm = a_targetWorld ? a_targetWorld->terrainManager : nullptr;

			if (!vanillaSuppressed) {
				savedObjectsCulled = objNode ? objNode->GetAppCulled() : false;
				savedTreesCulled = treeNode ? treeNode->GetAppCulled() : false;
				if (tm) {
					savedCullState = tm->activeCullState;
					suppressedWorldFormId = targetId;
				} else {
					suppressedWorldFormId = 0;
				}
				vanillaSuppressed = true;
				L->info("DistantNanitePass: suppressed vanilla .bto/.btt LOD (keeping GetLandNode & GetWaterNode intact).");
			}
			if (objNode)
				objNode->SetAppCulled(true);
			if (treeNode)
				treeNode->SetAppCulled(true);
			if (tm) {
				const bool changed = !tm->activeCullState.cullObjects || !tm->activeCullState.cullTrees || !tm->activeCullState.cullInstanced;
				tm->activeCullState.cullObjects = true;
				tm->activeCullState.cullTrees = true;
				tm->activeCullState.cullInstanced = true;
				if (changed)
					tm->needsImmediateUpdate = true;
			}
		}

		[[nodiscard]] bool CompileShaders(std::string* a_error)
		{
			auto instCS = util::CompileShaderAs<ID3D11ComputeShader>(kCullCSPath, {}, "CS_NaniteInstanceCut");
			auto finCS = util::CompileShaderAs<ID3D11ComputeShader>(kCullCSPath, {}, "CS_FinalizeClusterDispatch");
			auto clCS = util::CompileShaderAs<ID3D11ComputeShader>(kCullCSPath, {}, "CS_NaniteClusterCull");
			auto shCS = util::CompileShaderAs<ID3D11ComputeShader>(kCullCSPath, {}, "CS_NaniteShadowCull");
			if (!instCS || !finCS || !clCS || !shCS) {
				if (a_error)
					*a_error = "NaniteDagCullCS compilation failed";
				return false;
			}

			auto vsDefs = util::StandardShaderDefines("VS");
			vsDefs.emplace_back("FO4_PBR_PREPASS", "1");
			vsDefs.emplace_back("VANILLA_PBR", "1");
			auto gbVsDefs = vsDefs;
			gbVsDefs.emplace_back("NANITE_GBUFFER_VS", "1");
			auto gbVS = util::CompileShaderAs<ID3D11VertexShader>(kGBufferShaderPath, gbVsDefs, "main");

			auto shVsDefs = vsDefs;
			shVsDefs.emplace_back("NANITE_SHADOW_VS", "1");
			auto shVS = util::CompileShaderAs<ID3D11VertexShader>(kGBufferShaderPath, shVsDefs, "main");

			auto psDefs = util::StandardShaderDefines("PS");
			psDefs.emplace_back("FO4_PBR_PREPASS", "1");
			psDefs.emplace_back("VANILLA_PBR", "1");
			auto psOpaque = util::CompileShaderAs<ID3D11PixelShader>(kGBufferShaderPath, psDefs, "main");

			auto psAlphaDefs = psDefs;
			psAlphaDefs.emplace_back("ALPHA_TEST", "1");
			auto psAlpha = util::CompileShaderAs<ID3D11PixelShader>(kGBufferShaderPath, psAlphaDefs, "main");

			auto shPsDefs = psDefs;
			shPsDefs.emplace_back("NANITE_SHADOW_PS", "1");
			auto shPS = util::CompileShaderAs<ID3D11PixelShader>(kGBufferShaderPath, shPsDefs, "main");

			auto dmVsDefs = vsDefs;
			dmVsDefs.emplace_back("NANITE_DEPTH_MERGE_VS", "1");
			auto dmVS = util::CompileShaderAs<ID3D11VertexShader>(kGBufferShaderPath, dmVsDefs, "main");

			auto dsPsDefs = psDefs;
			dsPsDefs.emplace_back("NANITE_DEPTH_SEED_PS", "1");
			auto dsPS = util::CompileShaderAs<ID3D11PixelShader>(kGBufferShaderPath, dsPsDefs, "main");

			auto dscPsDefs = psDefs;
			dscPsDefs.emplace_back("NANITE_DEPTH_SEED_COLOR_PS", "1");
			auto dscPS = util::CompileShaderAs<ID3D11PixelShader>(kGBufferShaderPath, dscPsDefs, "main");

			auto dmPsDefs = psDefs;
			dmPsDefs.emplace_back("NANITE_DEPTH_MERGE_PS", "1");
			auto dmPS = util::CompileShaderAs<ID3D11PixelShader>(kGBufferShaderPath, dmPsDefs, "main");

			auto vrPsDefs = psDefs;
			vrPsDefs.emplace_back("NANITE_VIS_RESOLVE_PS", "1");
			auto vrPS = util::CompileShaderAs<ID3D11PixelShader>(kGBufferShaderPath, vrPsDefs, "main");

			auto giCS = util::CompileShaderAs<ID3D11ComputeShader>(kGiInjectCSPath, {}, "CS_NaniteGiInject");

			auto cmVsDefs = util::StandardShaderDefines("VS");
			cmVsDefs.emplace_back("NANITE_CUBEMAP_VS", "1");
			auto cmVS = util::CompileShaderAs<ID3D11VertexShader>(kCubemapProxyPath, cmVsDefs, "main");

			auto cmPsDefs = util::StandardShaderDefines("PS");
			cmPsDefs.emplace_back("NANITE_CUBEMAP_PS", "1");
			auto cmPSOp = util::CompileShaderAs<ID3D11PixelShader>(kCubemapProxyPath, cmPsDefs, "main");

			auto cmPsAlDefs = cmPsDefs;
			cmPsAlDefs.emplace_back("ALPHA_TEST", "1");
			auto cmPSAl = util::CompileShaderAs<ID3D11PixelShader>(kCubemapProxyPath, cmPsAlDefs, "main");

			auto cmMergeDefs = util::StandardShaderDefines("CS");
			cmMergeDefs.emplace_back("CS_MERGE_CUBEMAP_PROXY", "1");
			auto cmMergeCS = util::CompileShaderAs<ID3D11ComputeShader>(kCubemapProxyPath, cmMergeDefs, "CS_MergeCubemapProxy");

			if (!gbVS || !shVS || !psOpaque || !psAlpha || !shPS || !dmVS || !dsPS || !dscPS || !dmPS || !vrPS ||
				!giCS || !cmVS || !cmPSOp || !cmPSAl || !cmMergeCS) {
				if (a_error)
					*a_error = "NaniteDagGBuffer / Phase G3b shader compilation failed";
				return false;
			}

			instanceCutCS = std::move(instCS);
			finalizeDispatchCS = std::move(finCS);
			clusterCullCS = std::move(clCS);
			shadowCullCS = std::move(shCS);
			gbufferVS = std::move(gbVS);
			gbufferPSOpaque = std::move(psOpaque);
			gbufferPSAlpha = std::move(psAlpha);
			shadowVS = std::move(shVS);
			shadowPSAlpha = std::move(shPS);
			depthMergeVS = std::move(dmVS);
			depthSeedPS = std::move(dsPS);
			depthSeedColorPS = std::move(dscPS);
			depthMergePS = std::move(dmPS);
			visResolvePS = std::move(vrPS);
			giInjectCS = std::move(giCS);
			cubemapVS = std::move(cmVS);
			cubemapPSOpaque = std::move(cmPSOp);
			cubemapPSAlpha = std::move(cmPSAl);
			mergeCubemapCS = std::move(cmMergeCS);
			return true;
		}

		[[nodiscard]] bool EnsureProxyCubemapTargets(std::uint32_t a_size) noexcept
		{
			if (proxyCubeTex && proxyCubeSRV && proxyDepthDSV && proxyCubeSize == a_size)
				return true;
			proxyCubeTex = nullptr;
			proxyCubeSRV = nullptr;
			for (auto& rtv : proxyCubeFaceRTVs)
				rtv = nullptr;
			proxyDepthTex = nullptr;
			proxyDepthDSV = nullptr;
			proxyCubeSize = 0;
			proxyCacheValid = false;
			if (!device || a_size == 0u)
				return false;

			D3D11_TEXTURE2D_DESC td{};
			td.Width = a_size;
			td.Height = a_size;
			td.MipLevels = 1u;
			td.ArraySize = 6u;
			td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			td.SampleDesc.Count = 1u;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
			if (FAILED(device->CreateTexture2D(&td, nullptr, proxyCubeTex.put())))
				return false;
			render::annotation::SetName(proxyCubeTex.get(), "Nanite/ProxyCubemap");

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = td.Format;
			sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			sd.Texture2DArray.MipLevels = 1u;
			sd.Texture2DArray.ArraySize = 6u;
			if (FAILED(device->CreateShaderResourceView(proxyCubeTex.get(), &sd, proxyCubeSRV.put())))
				return false;

			for (std::uint32_t f = 0; f < 6u; ++f) {
				D3D11_RENDER_TARGET_VIEW_DESC rd{};
				rd.Format = td.Format;
				rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
				rd.Texture2DArray.MipSlice = 0u;
				rd.Texture2DArray.FirstArraySlice = f;
				rd.Texture2DArray.ArraySize = 1u;
				if (FAILED(device->CreateRenderTargetView(proxyCubeTex.get(), &rd, proxyCubeFaceRTVs[f].put())))
					return false;
			}

			D3D11_TEXTURE2D_DESC dd{};
			dd.Width = a_size;
			dd.Height = a_size;
			dd.MipLevels = 1u;
			dd.ArraySize = 1u;
			dd.Format = DXGI_FORMAT_D32_FLOAT;
			dd.SampleDesc.Count = 1u;
			dd.Usage = D3D11_USAGE_DEFAULT;
			dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
			if (FAILED(device->CreateTexture2D(&dd, nullptr, proxyDepthTex.put())) ||
				FAILED(device->CreateDepthStencilView(proxyDepthTex.get(), nullptr, proxyDepthDSV.put())))
				return false;
			render::annotation::SetName(proxyDepthTex.get(), "Nanite/ProxyCubemapDepth");

			proxyCubeSize = a_size;
			return true;
		}

		void ReleaseReverseZTarget() noexcept
		{
			revZTex = nullptr;
			revZDSV = nullptr;
			revZSRV = nullptr;
			revZWidth = 0;
			revZHeight = 0;
		}

		[[nodiscard]] bool EnsureD3D11CullBuffers(bool a_needCandidates) noexcept
		{
			try {
				if (a_needCandidates && !candidateBuf) {
					D3D11_BUFFER_DESC candDesc{};
					candDesc.ByteWidth = kMaxCandidates * sizeof(std::uint32_t) * 2u;
					candDesc.Usage = D3D11_USAGE_DEFAULT;
					candDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
					candDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
					candDesc.StructureByteStride = sizeof(std::uint32_t) * 2u;
					candidateBuf = std::make_unique<buffer::StructuredBuffer>(candDesc, kMaxCandidates);
					candidateBuf->CreateSRV();
					candidateBuf->CreateUAV();
				}
				if (!visibleBuf) {
					D3D11_BUFFER_DESC visDesc{};
					visDesc.ByteWidth = (kBucketCount * kMaxVisiblePerBucket) * sizeof(std::uint32_t) * 2u;
					visDesc.Usage = D3D11_USAGE_DEFAULT;
					visDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
					visDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
					visDesc.StructureByteStride = sizeof(std::uint32_t) * 2u;
					visibleBuf = std::make_unique<buffer::StructuredBuffer>(visDesc, kBucketCount * kMaxVisiblePerBucket);
					visibleBuf->CreateSRV();
					visibleBuf->CreateUAV();
				}
				return (!a_needCandidates || candidateBuf != nullptr) && visibleBuf != nullptr;
			} catch (const std::exception& e) {
				L->error("DistantNanitePass lazy cull buffer init failed: {}", e.what());
				return false;
			}
		}

		[[nodiscard]] bool EnsureReverseZTarget(std::uint32_t a_w, std::uint32_t a_h) noexcept
		{
			if (revZDSV && revZSRV && revZWidth == a_w && revZHeight == a_h)
				return true;
			revZTex = nullptr;
			revZDSV = nullptr;
			revZSRV = nullptr;
			revZWidth = 0;
			revZHeight = 0;
			if (!device || a_w == 0 || a_h == 0)
				return false;

			D3D11_TEXTURE2D_DESC td{};
			td.Width = a_w;
			td.Height = a_h;
			td.MipLevels = 1u;
			td.ArraySize = 1u;
			td.Format = DXGI_FORMAT_R32_TYPELESS;
			td.SampleDesc.Count = 1u;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
			if (FAILED(device->CreateTexture2D(&td, nullptr, revZTex.put())))
				return false;
			render::annotation::SetName(revZTex.get(), "Nanite/DistantReverseZ");

			D3D11_DEPTH_STENCIL_VIEW_DESC dsvd{};
			dsvd.Format = DXGI_FORMAT_D32_FLOAT;
			dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
			if (FAILED(device->CreateDepthStencilView(revZTex.get(), &dsvd, revZDSV.put())))
				return false;

			D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
			srvd.Format = DXGI_FORMAT_R32_FLOAT;
			srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvd.Texture2D.MipLevels = 1u;
			if (FAILED(device->CreateShaderResourceView(revZTex.get(), &srvd, revZSRV.put())))
				return false;

			revZWidth = a_w;
			revZHeight = a_h;
			return true;
		}

		[[nodiscard]] bool EnsurePipelineResources()
		{
			if (shadersReady)
				return true;
			if (shadersFailed || !device)
				return false;

			std::string err;
			if (!CompileShaders(&err)) {
				shadersFailed = true;
				L->error("DistantNanitePass shader init failed: {}", err);
				return false;
			}

			try {
				state = render::CreateContextState(device);

				D3D11_RASTERIZER_DESC rs{};
				rs.FillMode = D3D11_FILL_SOLID;
				rs.FrontCounterClockwise = TRUE;
				rs.DepthClipEnable = TRUE;
				rs.CullMode = D3D11_CULL_BACK;
				DX::ThrowIfFailed(device->CreateRasterizerState(&rs, cullBackRS.put()));
				rs.CullMode = D3D11_CULL_NONE;
				DX::ThrowIfFailed(device->CreateRasterizerState(&rs, cullNoneRS.put()));

				// Sun shadow rasterizer: scissor enabled, cull none, slope bias matching FO4 shadow cascades.
				rs.ScissorEnable = TRUE;
				rs.DepthBias = 64;
				rs.SlopeScaledDepthBias = 2.0f;
				rs.DepthBiasClamp = 0.0f;
				DX::ThrowIfFailed(device->CreateRasterizerState(&rs, shadowRS.put()));

				D3D11_DEPTH_STENCIL_DESC ds{};
				ds.DepthEnable = TRUE;
				ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
				ds.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
				ds.StencilEnable = FALSE;
				DX::ThrowIfFailed(device->CreateDepthStencilState(&ds, depthLessEqual.put()));
				ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
				DX::ThrowIfFailed(device->CreateDepthStencilState(&ds, depthAlwaysWrite.put()));
				ds.DepthFunc = D3D11_COMPARISON_GREATER;
				DX::ThrowIfFailed(device->CreateDepthStencilState(&ds, depthReverseZGreater.put()));
				ds.DepthFunc = D3D11_COMPARISON_LESS;
				DX::ThrowIfFailed(device->CreateDepthStencilState(&ds, depthMergeLess.put()));

				D3D11_SAMPLER_DESC samp{};
				samp.Filter = D3D11_FILTER_ANISOTROPIC;
				samp.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
				samp.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
				samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
				samp.MaxAnisotropy = 8u;
				samp.MinLOD = 0.0f;
				samp.MaxLOD = D3D11_FLOAT32_MAX;
				DX::ThrowIfFailed(device->CreateSamplerState(&samp, anisoWrapSampler.put()));

				cullCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<NaniteCullCB>(false));
				giInjectCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<NaniteGiInjectCB>(false));
				giInjectCB->SetName("Nanite/GiInjectCB");
				cubemapFaceCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<NaniteCubemapFaceCB>(false));
				cubemapFaceCB->SetName("Nanite/CubemapFaceCB");
				drawCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc(16, false));
				cameraCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<NaniteCameraCB>(false));

				D3D11_BUFFER_DESC maskDesc{};
				maskDesc.ByteWidth = kCellMaskGpuWords * sizeof(std::uint32_t);
				maskDesc.Usage = D3D11_USAGE_DEFAULT;
				maskDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				maskDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				maskDesc.StructureByteStride = sizeof(std::uint32_t);
				loadedCellMaskBuf = std::make_unique<buffer::StructuredBuffer>(maskDesc, kCellMaskGpuWords);
				loadedCellMaskBuf->CreateSRV();

				D3D11_BUFFER_DESC argsDesc{};
				argsDesc.ByteWidth = kArgsWords * sizeof(std::uint32_t);
				argsDesc.Usage = D3D11_USAGE_DEFAULT;
				argsDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
				argsDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
				DX::ThrowIfFailed(device->CreateBuffer(&argsDesc, nullptr, drawArgs.put()));
				D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
				uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
				uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				uavDesc.Buffer = { .FirstElement = 0u, .NumElements = kArgsWords, .Flags = D3D11_BUFFER_UAV_FLAG_RAW };
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(drawArgs.get(), &uavDesc, drawArgsUAV.put()));

				D3D11_BUFFER_DESC dispDesc{};
				dispDesc.ByteWidth = 12u;
				dispDesc.Usage = D3D11_USAGE_DEFAULT;
				dispDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
				dispDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
				DX::ThrowIfFailed(device->CreateBuffer(&dispDesc, nullptr, dispatchArgs.put()));
				uavDesc.Buffer.NumElements = 3u;
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(dispatchArgs.get(), &uavDesc, dispatchArgsUAV.put()));

				shadersReady = true;
				L->info("DistantNanitePass GPU pipeline initialized (SM5.0 DAG cull + Unified PBR G-Buffer + Sun Shadows).");
				return true;
			} catch (const std::exception& e) {
				L->error("DistantNanitePass GPU pipeline init failed: {}", e.what());
				return false;
			}
		}

		[[nodiscard]] bool TryLoadSnanForWorld(
			ID3D11DeviceContext* a_context,
			std::uint32_t a_worldFormId,
			std::uint32_t a_vramBudgetMiB,
			bool a_allowGenericFallback)
		{
			ReleaseSnanAsset();
			attemptedWorldFormId = a_worldFormId;

			const auto activePlugins = CollectActivePluginNames();
			const std::uint32_t loadOrderTag = cs::nanite::ComputePluginListHash32(activePlugins);

			std::error_code ec;
			std::filesystem::path snanPath;
			bool isGenericFallback = false;
			if (loadOrderTag != 0u) {
				const auto taggedPath = std::filesystem::path(kCacheRelativeDir) /
				                        std::format(L"world_{:08X}_{:08X}.snan", a_worldFormId, loadOrderTag);
				if (std::filesystem::is_regular_file(taggedPath, ec)) {
					snanPath = taggedPath;
				}
			}
			if (snanPath.empty()) {
				const auto genericPath = std::filesystem::path(kCacheRelativeDir) /
				                         std::format(L"world_{:08X}.snan", a_worldFormId);
				if (a_allowGenericFallback && std::filesystem::is_regular_file(genericPath, ec)) {
					snanPath = genericPath;
					isGenericFallback = true;
					L->warn("DistantNanitePass: load-order cache world_{:08X}_{:08X}.snan not found ({} active plugins); falling back to generic {} (enable DistantNaniteAutoBake or click Rebake in SceneEngine to include foliage/world mods).",
						a_worldFormId, loadOrderTag, activePlugins.size(), snanPath.filename().string());
				} else {
					L->info("DistantNanitePass: load-order cache world_{:08X}_{:08X}.snan not found ({} active plugins; vanilla LOD remains active until baked).",
						a_worldFormId, loadOrderTag, activePlugins.size());
					return false;
				}
			}

			std::ifstream ifs(snanPath, std::ios::binary | std::ios::ate);
			if (!ifs)
				return false;
			const auto fileEnd = ifs.tellg();
			if (fileEnd < static_cast<std::streamoff>(sizeof(cs::nanite::SnanHeader)))
				return false;
			const std::uint64_t fileSize = static_cast<std::uint64_t>(fileEnd);
			ifs.seekg(0, std::ios::beg);

			cs::nanite::SnanHeader hdr{};
			if (!ifs.read(reinterpret_cast<char*>(&hdr), sizeof(hdr)))
				return false;
			if (hdr.magic != cs::nanite::kSnanMagic || hdr.version != cs::nanite::kSnanVersion ||
				hdr.meshCount == 0 || hdr.groupCount == 0 || hdr.clusterCount == 0 ||
				hdr.instanceCount == 0 || hdr.materialCount == 0) {
				L->warn("DistantNanitePass: invalid or outdated .snan header in {}.", snanPath.string());
				return false;
			}

			const std::uint64_t totalUncomp =
				hdr.secMeshes.uncompressedBytes + hdr.secGroups.uncompressedBytes +
				hdr.secClusters.uncompressedBytes + hdr.secVertices.uncompressedBytes +
				hdr.secTriIndices.uncompressedBytes + hdr.secInstances.uncompressedBytes +
				hdr.secMaterials.uncompressedBytes + hdr.secAlbedoAtlas.uncompressedBytes +
				hdr.secNormalAtlas.uncompressedBytes;
			const std::uint64_t budgetBytes = static_cast<std::uint64_t>(std::clamp(a_vramBudgetMiB, 64u, 768u)) * 1024ull * 1024ull;

			// Also check live DXGI video memory headroom so we never trigger WDDM paging on 8 GB GPUs.
			bool allowNormalAtlas = true;
			if (totalUncomp > budgetBytes) {
				allowNormalAtlas = false;
				L->warn("DistantNanitePass: .snan ({:.1f} MiB) exceeds budget ({} MiB); omitting NormalAtlas to fit.",
					static_cast<double>(totalUncomp) / (1024.0 * 1024.0), a_vramBudgetMiB);
			}
			if (adapter) {
				winrt::com_ptr<IDXGIAdapter3> adapter3;
				if (SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(adapter3.put())))) {
					DXGI_QUERY_VIDEO_MEMORY_INFO memInfo{};
					if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0u, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memInfo))) {
						const std::uint64_t headroom = (memInfo.Budget > memInfo.CurrentUsage) ? (memInfo.Budget - memInfo.CurrentUsage) : 0ull;
						if (headroom < totalUncomp + 192ull * 1024ull * 1024ull) {
							allowNormalAtlas = false;
						}
					}
				}
			}

			auto failLoad = [&]() -> bool {
				ReleaseSnanAsset();
				return false;
			};
			auto hasEnoughBytes = [](const std::vector<std::uint8_t>& a_buf, std::uint64_t a_stride, std::uint32_t a_count) -> bool {
				return a_count > 0u && a_stride <= (UINT64_MAX / a_count) && a_buf.size() >= a_stride * a_count;
			};

			std::vector<std::uint8_t> secBuf;
			if (!ReadAndDecompressSection(ifs, fileSize, hdr.secMeshes, secBuf) ||
				!hasEnoughBytes(secBuf, sizeof(cs::nanite::SnanMesh), hdr.meshCount)) {
				L->warn("DistantNanitePass: corrupt Meshes section in {}.", snanPath.string());
				return failLoad();
			}
			meshesSRV = CreateImmutableStructuredSRV(device, secBuf.data(), sizeof(cs::nanite::SnanMesh), hdr.meshCount, "Nanite/Meshes", meshesBuf);

			if (!ReadAndDecompressSection(ifs, fileSize, hdr.secGroups, secBuf) ||
				!hasEnoughBytes(secBuf, sizeof(cs::nanite::SnanClusterGroup), hdr.groupCount)) {
				L->warn("DistantNanitePass: corrupt Groups section in {}.", snanPath.string());
				return failLoad();
			}
			groupsSRV = CreateImmutableStructuredSRV(device, secBuf.data(), sizeof(cs::nanite::SnanClusterGroup), hdr.groupCount, "Nanite/Groups", groupsBuf);

			if (!ReadAndDecompressSection(ifs, fileSize, hdr.secClusters, secBuf) ||
				!hasEnoughBytes(secBuf, sizeof(cs::nanite::SnanCluster), hdr.clusterCount)) {
				L->warn("DistantNanitePass: corrupt Clusters section in {}.", snanPath.string());
				return failLoad();
			}
			clustersSRV = CreateImmutableStructuredSRV(device, secBuf.data(), sizeof(cs::nanite::SnanCluster), hdr.clusterCount, "Nanite/Clusters", clustersBuf);

			if (!ReadAndDecompressSection(ifs, fileSize, hdr.secVertices, secBuf) || secBuf.empty()) {
				L->warn("DistantNanitePass: corrupt Vertices section in {}.", snanPath.string());
				return failLoad();
			}
			verticesSRV = CreatePackedUint4Texture2D(
				device, a_context, secBuf, kSharedVertTexWidth,
				static_cast<std::uint64_t>(cs::nanite::kMaxClusterVerts) * sizeof(cs::nanite::SnanVertex),
				"Nanite/SharedVertices", verticesTex, verticesShared);

			if (!ReadAndDecompressSection(ifs, fileSize, hdr.secTriIndices, secBuf) || secBuf.empty()) {
				L->warn("DistantNanitePass: corrupt TriIndices section in {}.", snanPath.string());
				return failLoad();
			}
			triIndicesSRV = CreatePackedUint4Texture2D(
				device, a_context, secBuf, kSharedTriTexWidth, 16ull,
				"Nanite/SharedTriIndices", triIndicesTex, triIndicesShared);
			if (verticesShared || triIndicesShared) {
				L->info("DistantNanitePass: .snan geometry shared zero-copy D3D11<->D3D12 (Vertices={:.1f} MiB, TriIndices={:.1f} MiB deduplicated).",
					verticesShared ? static_cast<double>(hdr.secVertices.uncompressedBytes) / (1024.0 * 1024.0) : 0.0,
					triIndicesShared ? static_cast<double>(hdr.secTriIndices.uncompressedBytes) / (1024.0 * 1024.0) : 0.0);
			}

			if (!ReadAndDecompressSection(ifs, fileSize, hdr.secInstances, secBuf) ||
				!hasEnoughBytes(secBuf, sizeof(cs::nanite::SnanInstance), hdr.instanceCount)) {
				L->warn("DistantNanitePass: corrupt Instances section in {}.", snanPath.string());
				return failLoad();
			}
			instancesSRV = CreateImmutableStructuredSRV(device, secBuf.data(), sizeof(cs::nanite::SnanInstance), hdr.instanceCount, "Nanite/Instances", instancesBuf);

			if (!ReadAndDecompressSection(ifs, fileSize, hdr.secMaterials, secBuf) ||
				!hasEnoughBytes(secBuf, sizeof(cs::nanite::SnanMaterial), hdr.materialCount)) {
				L->warn("DistantNanitePass: corrupt Materials section in {}.", snanPath.string());
				return failLoad();
			}
			materialsSRV = CreateImmutableStructuredSRV(device, secBuf.data(), sizeof(cs::nanite::SnanMaterial), hdr.materialCount, "Nanite/Materials", materialsBuf);

			std::uint64_t uploaded =
				hdr.secMeshes.uncompressedBytes + hdr.secGroups.uncompressedBytes +
				hdr.secClusters.uncompressedBytes + hdr.secVertices.uncompressedBytes +
				hdr.secTriIndices.uncompressedBytes + hdr.secInstances.uncompressedBytes +
				hdr.secMaterials.uncompressedBytes;

			if (hdr.albedoSliceCount > 0 && ReadAndDecompressSection(ifs, fileSize, hdr.secAlbedoAtlas, secBuf)) {
				// O2-4: Try zero-copy D3D11<->D3D12 shared BC3 Texture2DArray first so DistantNaniteD3D12
				// consumes the exact same GPU texture without duplicating 60-160 MiB of AlbedoAtlas VRAM.
				auto& backend = render::D3D12Backend::Get();
				if (a_context && backend.IsReady() && !backend.IsFaulted() && hdr.atlasSize > 0 && hdr.atlasMipCount > 0) {
					D3D11_TEXTURE2D_DESC sharedDesc{};
					sharedDesc.Width = hdr.atlasSize;
					sharedDesc.Height = hdr.atlasSize;
					sharedDesc.MipLevels = hdr.atlasMipCount;
					sharedDesc.ArraySize = hdr.albedoSliceCount;
					sharedDesc.Format = static_cast<DXGI_FORMAT>(hdr.albedoDxgiFormat);
					sharedDesc.SampleDesc.Count = 1u;
					sharedDesc.Usage = D3D11_USAGE_DEFAULT;
					sharedDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
					auto sharedTex = backend.CreateSharedChannelTexture(
						sharedDesc, "Nanite/SharedAlbedoAtlas", render::d3d12::SharedOrigin::kD3D11, true);
					if (sharedTex && sharedTex->texture11 && sharedTex->srv11 && sharedTex->resource12 &&
						sharedTex->srvIndex12 != render::d3d12::kInvalidDescriptorIndex) {
						bool copyOk = true;
						std::size_t off = 0;
						for (std::uint16_t s = 0; s < hdr.albedoSliceCount && copyOk; ++s) {
							for (std::uint16_t m = 0; m < hdr.atlasMipCount; ++m) {
								const std::uint32_t d = (std::max)(1u, static_cast<std::uint32_t>(hdr.atlasSize) >> m);
								const std::uint32_t blocks = (std::max)(1u, (d + 3u) / 4u);
								const std::uint32_t rowPitch = blocks * 16u;
								const std::size_t sliceBytes = static_cast<std::size_t>(rowPitch) * blocks;
								if (off + sliceBytes > secBuf.size()) {
									copyOk = false;
									break;
								}
								a_context->UpdateSubresource(
									sharedTex->texture11.get(),
									D3D11CalcSubresource(m, s, hdr.atlasMipCount),
									nullptr,
									secBuf.data() + off,
									rowPitch,
									static_cast<UINT>(sliceBytes));
								off += sliceBytes;
							}
						}
						if (copyOk) {
							albedoAtlasShared = std::move(sharedTex);
							albedoAtlasTex = albedoAtlasShared->texture11;
							albedoAtlasSRV = albedoAtlasShared->srv11;
							uploaded += hdr.secAlbedoAtlas.uncompressedBytes;
							L->info("DistantNanitePass: AlbedoAtlas shared zero-copy D3D11<->D3D12 ({:.1f} MiB deduplicated).",
								static_cast<double>(hdr.secAlbedoAtlas.uncompressedBytes) / (1024.0 * 1024.0));
						} else {
							sharedTex->RetireDeferred(backend.DeferredRelease(), &backend.Descriptors(), backend.NextRetireFenceValue());
						}
					}
				}
				if (!albedoAtlasSRV) {
					albedoAtlasSRV = CreateBc16Texture2DArray(
						device, secBuf, hdr.atlasSize, hdr.atlasMipCount, hdr.albedoSliceCount,
						static_cast<DXGI_FORMAT>(hdr.albedoDxgiFormat), "Nanite/AlbedoAtlas", albedoAtlasTex);
					if (albedoAtlasSRV)
						uploaded += hdr.secAlbedoAtlas.uncompressedBytes;
				}
			}
			if (allowNormalAtlas && hdr.normalSliceCount > 0 && ReadAndDecompressSection(ifs, fileSize, hdr.secNormalAtlas, secBuf)) {
				normalAtlasSRV = CreateBc16Texture2DArray(
					device, secBuf, hdr.atlasSize, hdr.atlasMipCount, hdr.normalSliceCount,
					static_cast<DXGI_FORMAT>(hdr.normalDxgiFormat), "Nanite/NormalAtlas", normalAtlasTex);
				if (normalAtlasSRV)
					uploaded += hdr.secNormalAtlas.uncompressedBytes;
			}

			if (!meshesSRV || !groupsSRV || !clustersSRV || !verticesSRV || !triIndicesSRV || !instancesSRV || !materialsSRV) {
				ReleaseSnanAsset();
				L->error("DistantNanitePass: GPU buffer creation failed for {}.", snanPath.string());
				return false;
			}

			header = hdr;
			loadedWorldFormId = a_worldFormId;
			loadedWorldEdid = std::string(hdr.worldEdid, strnlen(hdr.worldEdid, sizeof(hdr.worldEdid)));
			loadedSnanFilePath = snanPath.string();
			loadedSnanFileName = snanPath.filename().string();
			usedGenericFallback = isGenericFallback;
			residentVramBytes = uploaded;
			L->info("DistantNanitePass: loaded {} ({}, 0x{:08X}, {} meshes, {} clusters, {} instances, {:.1f} MiB VRAM).",
				loadedWorldEdid, snanPath.filename().string(), loadedWorldFormId, hdr.meshCount, hdr.clusterCount, hdr.instanceCount,
				static_cast<double>(residentVramBytes) / (1024.0 * 1024.0));
			return true;
		}

		bool LaunchBackgroundBaker(std::uint32_t a_worldFormId, bool a_force) noexcept
		{
			if (IsBakerRunning())
				return false;

			const auto activePlugins = CollectActivePluginNames();
			const std::uint32_t loadOrderTag = cs::nanite::ComputePluginListHash32(activePlugins);
			const std::filesystem::path cacheDir(kCacheRelativeDir);
			std::error_code ec;
			std::filesystem::create_directories(cacheDir, ec);

			cs::baker::WorldBakeRequest req{};
			req.dataDir = L"Data";
			req.outputDir = cacheDir;
			req.activePluginsOverride = activePlugins;
			req.worldFormId = a_worldFormId;
			req.explicitLoadOrderTag = loadOrderTag;
			req.useTaggedName = (loadOrderTag != 0u);
			req.incremental = !a_force;
			req.force = a_force;
			const std::uint32_t hwThreads = std::thread::hardware_concurrency();
			req.bakeOptions.threadCount = std::clamp(hwThreads / 2u, 2u, 6u);
			req.bakeOptions.lowPriorityWorkers = true;
			req.onLog = [](bool a_isError, std::string_view a_msg) {
				if (a_isError) {
					L->warn("{}", a_msg);
				} else {
					L->info("{}", a_msg);
				}
			};

			auto job = std::make_shared<BakerJobState>();
			job->worldFormId = a_worldFormId;
			activeBakeJob = job;
			bakingWorldFormId = a_worldFormId;

			try {
				std::thread worker([job, req = std::move(req)]() noexcept {
					::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
					cs::baker::WorldBakeResult res{};
					const bool ok = cs::baker::RunWorldBake(req, res);
					job->elapsedSeconds = res.totalSeconds;
					job->error = res.error;
					job->succeeded.store(ok, std::memory_order_relaxed);
					job->finished.store(true, std::memory_order_release);
				});
				worker.detach();
			} catch (...) {
				activeBakeJob.reset();
				L->warn("DistantNanitePass: failed to spawn built-in background baker thread for world 0x{:08X}.", a_worldFormId);
				return false;
			}

			L->info("DistantNanitePass: started built-in background baker for world 0x{:08X} (tag={:08X}, {} plugins, {} low-prio threads).",
				a_worldFormId, loadOrderTag, activePlugins.size(), req.bakeOptions.threadCount);
			return true;
		}
	};

	void DistantNanitePass::Initialize(IDXGIAdapter* a_adapter, ID3D11Device* a_device)
	{
		if (!_impl)
			_impl = new Impl();
		_impl->adapter = a_adapter;
		_impl->device = a_device;
	}

	void DistantNanitePass::ReleaseGpuResources() noexcept
	{
		if (!_impl)
			return;
		_impl->RestoreVanillaLodNow();
		_impl->ReleaseD3D12VisResources();
		_impl->ReleaseSnanAsset();
		_impl->attemptedWorldFormId = 0;
		_impl->activeThisFrame = false;
		_impl->shadersReady = false;
		_impl->shadersFailed = false;
		_impl->state = nullptr;
		_impl->instanceCutCS = nullptr;
		_impl->finalizeDispatchCS = nullptr;
		_impl->clusterCullCS = nullptr;
		_impl->shadowCullCS = nullptr;
		_impl->gbufferVS = nullptr;
		_impl->gbufferPSOpaque = nullptr;
		_impl->gbufferPSAlpha = nullptr;
		_impl->shadowVS = nullptr;
		_impl->shadowPSAlpha = nullptr;
		_impl->depthMergeVS = nullptr;
		_impl->depthSeedPS = nullptr;
		_impl->depthSeedColorPS = nullptr;
		_impl->depthMergePS = nullptr;
		_impl->visResolvePS = nullptr;
		_impl->giInjectCS = nullptr;
		_impl->cubemapVS = nullptr;
		_impl->cubemapPSOpaque = nullptr;
		_impl->cubemapPSAlpha = nullptr;
		_impl->mergeCubemapCS = nullptr;
		_impl->giInjectCB.reset();
		_impl->cubemapFaceCB.reset();
		_impl->proxyCubeSRV = nullptr;
		for (auto& rtv : _impl->proxyCubeFaceRTVs)
			rtv = nullptr;
		_impl->proxyCubeTex = nullptr;
		_impl->proxyDepthDSV = nullptr;
		_impl->proxyDepthTex = nullptr;
		_impl->proxyCubeSize = 0;
		_impl->proxyCacheValid = false;
		_impl->cullBackRS = nullptr;
		_impl->cullNoneRS = nullptr;
		_impl->shadowRS = nullptr;
		_impl->depthLessEqual = nullptr;
		_impl->depthAlwaysWrite = nullptr;
		_impl->depthReverseZGreater = nullptr;
		_impl->depthMergeLess = nullptr;
		_impl->anisoWrapSampler = nullptr;
		_impl->revZTex = nullptr;
		_impl->revZDSV = nullptr;
		_impl->revZSRV = nullptr;
		_impl->revZWidth = 0;
		_impl->revZHeight = 0;
		_impl->cullCB.reset();
		_impl->drawCB.reset();
		_impl->cameraCB.reset();
		_impl->loadedCellMaskBuf.reset();
		_impl->cellMaskUploadedD3D11 = false;
		_impl->cachedTargetRtv0 = nullptr;
		_impl->cachedTargetAllocW = 0;
		_impl->cachedTargetAllocH = 0;
		_impl->candidateBuf.reset();
		_impl->visibleBuf.reset();
		_impl->drawArgs = nullptr;
		_impl->drawArgsUAV = nullptr;
		_impl->dispatchArgs = nullptr;
		_impl->dispatchArgsUAV = nullptr;
		// Never join() background baker on shutdown/ReleaseGpuResources (avoids LdrpLoaderLock ExitProcess deadlock);
		// detached worker holds its own shared_ptr<BakerJobState> and writes .snan/.sgrs atomically via .tmp rename.
		_impl->activeBakeJob.reset();
	}

	bool DistantNanitePass::ReloadShaders(std::string* a_error)
	{
		if (!_impl)
			return false;
		_impl->shadersFailed = false;
		if (_impl->d3d12Vis.HasAsset()) {
			(void)_impl->d3d12Vis.ReloadShaders(a_error);
		}
		if (!_impl->shadersReady)
			return _impl->EnsurePipelineResources();
		return _impl->CompileShaders(a_error);
	}

	void DistantNanitePass::RestoreVanillaLod() noexcept
	{
		if (_impl)
			_impl->RestoreVanillaLodNow();
	}

	void DistantNanitePass::PrepareFrame(
		ID3D11DeviceContext* a_context,
		bool a_enabled,
		std::uint32_t a_vramBudgetMiB,
		bool a_autoBakeIfMissing) noexcept
	{
		if (!_impl)
			return;
		try {
			auto& impl = *_impl;
			impl.activeThisFrame = false;
			impl.shadowDrawsFrame = 0;
			(void)impl.IsBakerRunning();

			if (!a_enabled || !a_context || !impl.device) {
				impl.RestoreVanillaLodNow();
				return;
			}

			RE::TESWorldSpace* activeWorld = GetActiveExteriorWorldSpace();
			if (!activeWorld) {
				// Interior cell or main menu: zero overhead, keep vanilla state clean.
				impl.RestoreVanillaLodNow();
				return;
			}

			// Zero-hardcode child-world skyline resolution (DiamondCity, Goodneighbor, or any mod child worldspace):
			// Verified from f4_decomp BGSTerrainManager::Update (0x1407C1800:155-229).
			RE::TESWorldSpace* parentLodWorld = activeWorld->GetParentWorld(RE::TESWorldSpace::PARENT_USE_FLAG::kLOD);
			const bool isChildSkyline = (parentLodWorld != nullptr);
			RE::TESWorldSpace* targetWorld = isChildSkyline ? parentLodWorld : activeWorld;
			const std::uint32_t targetFormId = targetWorld->GetFormID();

			impl.childSkylineActive = isChildSkyline;
			if (isChildSkyline) {
				impl.worldOffset = {
					activeWorld->worldMapOffsetData.mapOffsetX,
					activeWorld->worldMapOffsetData.mapOffsetY,
					activeWorld->worldMapOffsetData.mapOffsetZ
				};
			} else {
				impl.worldOffset = { 0.0f, 0.0f, 0.0f };
			}

			if (impl.reloadPendingAfterBake) {
				impl.reloadPendingAfterBake = false;
				impl.autoBakeAttemptedForWorld = true;
				(void)impl.TryLoadSnanForWorld(a_context, targetFormId, a_vramBudgetMiB, /*a_allowGenericFallback=*/true);
			} else if (impl.loadedWorldFormId != targetFormId) {
				if (impl.attemptedWorldFormId != targetFormId) {
					impl.autoBakeAttemptedForWorld = false;
					if (!impl.TryLoadSnanForWorld(a_context, targetFormId, a_vramBudgetMiB, /*a_allowGenericFallback=*/true)) {
						if (a_autoBakeIfMissing) {
							impl.autoBakeAttemptedForWorld = true;
							(void)impl.LaunchBackgroundBaker(targetFormId, /*a_force=*/false);
						}
					}
				}
			}

			// When AutoBake is toggled on while a generic vanilla fallback is loaded, kick off a non-blocking
			// background bake for the active mod list while keeping the fallback rendering smoothly until swap-in.
			if (a_autoBakeIfMissing && impl.usedGenericFallback && !impl.activeBakeJob && !impl.autoBakeAttemptedForWorld) {
				impl.autoBakeAttemptedForWorld = true;
				(void)impl.LaunchBackgroundBaker(targetFormId, /*a_force=*/false);
			}

			if (impl.loadedWorldFormId != targetFormId || !impl.EnsurePipelineResources()) {
				// Graceful fallback: keep vanilla .bto/.btt active whenever .snan is absent or baking.
				impl.RestoreVanillaLodNow();
				return;
			}

			// Build exact 256x256 LoadedCellMask from TES::gridCells (skipping kDistantLODOnly cells in child worlds!).
			impl.cellMask.fill(0u);
			std::uint32_t maskedCount = 0u;
			if (auto* tes = RE::TES::GetSingleton(); tes && tes->gridCells && tes->gridCells->gridCell) {
				const auto* grid = tes->gridCells;
				const std::uint32_t total = grid->dimension * grid->dimension;
				for (std::uint32_t i = 0; i < total; ++i) {
					auto* cell = grid->gridCell[i].cell;
					if (!cell || cell->cellState != RE::TESObjectCELL::CELL_STATE::kAttached)
						continue;
					if (isChildSkyline && cell->cellFlags.all(RE::TESObjectCELL::Flag::kDistantLODOnly))
						continue;
					const auto* ext = cell->cellData.exterior;
					if (!ext)
						continue;
					const double cxWorld = static_cast<double>(ext->cellX) * 4096.0 + 2048.0 + static_cast<double>(impl.worldOffset.x);
					const double cyWorld = static_cast<double>(ext->cellY) * 4096.0 + 2048.0 + static_cast<double>(impl.worldOffset.y);
					const auto px = static_cast<std::int32_t>(std::floor(cxWorld / 4096.0)) + static_cast<std::int32_t>(cs::nanite::kCellGridOrigin);
					const auto py = static_cast<std::int32_t>(std::floor(cyWorld / 4096.0)) + static_cast<std::int32_t>(cs::nanite::kCellGridOrigin);
					if (px >= 0 && px < static_cast<std::int32_t>(cs::nanite::kCellGridDim) &&
						py >= 0 && py < static_cast<std::int32_t>(cs::nanite::kCellGridDim)) {
						const std::uint32_t bitIdx = (static_cast<std::uint32_t>(py) << 8u) | static_cast<std::uint32_t>(px);
						impl.cellMask[bitIdx >> 5u] |= (1u << (bitIdx & 31u));
						++maskedCount;
					}
				}
			}
			impl.maskedCellCount = maskedCount;

			// Phase FL1b: Smooth IGN screen-door cross-fade across 5x5 cell-loading boundaries during normal walking
			// (0.14s attach settlement hold + 0.42s fade-out on cell attach; 0.38s fade-in on cell detach).
			// Instantly clears on fast-travel / coc / worldspace switch (> 12 cells changed) for zero teleport ghosting!
			const auto nowTp = std::chrono::steady_clock::now();
			float dtSec = 0.016f;
			if (impl.hasPrevCellMask) {
				dtSec = std::clamp(std::chrono::duration<float>(nowTp - impl.lastCellMaskTime).count(), 0.001f, 0.10f);
			}
			impl.lastCellMaskTime = nowTp;

			constexpr float kAttachHoldSec = 0.14f;
			constexpr float kAttachFadeSec = 0.42f;
			constexpr float kDetachFadeSec = 0.38f;
			auto evalTransitionFade = [&](const Impl::CellTransitionState& s) noexcept -> float {
				if (s.fadingOut) {
					if (s.elapsed <= kAttachHoldSec)
						return s.startFade;
					const float u = std::clamp((s.elapsed - kAttachHoldSec) / kAttachFadeSec, 0.0f, 1.0f);
					return s.startFade * (1.0f - u);
				}
				const float u = std::clamp(s.elapsed / kDetachFadeSec, 0.0f, 1.0f);
				return s.startFade + (1.0f - s.startFade) * u;
			};

			bool cellMaskDirty = !impl.cellMaskUploadedD3D11;
			if (!impl.hasPrevCellMask || impl.prevCellMaskWorldId != targetFormId) {
				impl.cellTransitions.clear();
				impl.prevCellMask = impl.cellMask;
				impl.prevCellMaskWorldId = targetFormId;
				impl.hasPrevCellMask = true;
				cellMaskDirty = true;
			} else {
				std::uint32_t changedCount = 0u;
				for (std::uint32_t w = 0u; w < kCellMaskWords; ++w) {
					std::uint32_t diff = impl.cellMask[w] ^ impl.prevCellMask[w];
					while (diff != 0u) {
						diff &= (diff - 1u);
						++changedCount;
					}
				}
				if (changedCount > 0u) {
					cellMaskDirty = true;
				}
				if (changedCount > 12u) {
					impl.cellTransitions.clear();
				} else if (changedCount > 0u) {
					for (std::uint32_t w = 0u; w < kCellMaskWords; ++w) {
						std::uint32_t diff = impl.cellMask[w] ^ impl.prevCellMask[w];
						while (diff != 0u) {
							const unsigned long bit = static_cast<unsigned long>(std::countr_zero(diff));
							diff &= (diff - 1u);
							const std::uint32_t bitIdx = (w << 5u) | static_cast<std::uint32_t>(bit);
							const bool nowLoaded = ((impl.cellMask[w] >> bit) & 1u) != 0u;
							float curFade = nowLoaded ? 1.0f : 0.0f;
							if (auto it = impl.cellTransitions.find(bitIdx); it != impl.cellTransitions.end()) {
								curFade = evalTransitionFade(it->second);
							}
							impl.cellTransitions[bitIdx] = Impl::CellTransitionState{
								.elapsed = 0.0f,
								.startFade = curFade,
								.fadingOut = nowLoaded
							};
						}
					}
				}
				impl.prevCellMask = impl.cellMask;
			}

			if (!impl.cellTransitions.empty() || impl.transitionCellCount > 0u) {
				cellMaskDirty = true;
			}
			if (cellMaskDirty) {
				std::memcpy(impl.cellMaskGpu.data(), impl.cellMask.data(), kCellMaskWords * sizeof(std::uint32_t));
				std::fill(impl.cellMaskGpu.begin() + kCellMaskWords, impl.cellMaskGpu.end(), 0u);
				std::uint32_t activeTrans = 0u;
				for (auto it = impl.cellTransitions.begin(); it != impl.cellTransitions.end();) {
					it->second.elapsed += dtSec;
					const float fade = evalTransitionFade(it->second);
					const bool done = it->second.fadingOut ? (fade <= 0.004f) : (fade >= 0.996f);
					if (done) {
						it = impl.cellTransitions.erase(it);
						continue;
					}
					if (activeTrans < (kCellTransitionTailWords - 1u)) {
						const std::uint32_t bitIdx = it->first;
						const std::uint32_t px = bitIdx & 0xFFu;
						const std::uint32_t py = (bitIdx >> 8u) & 0xFFu;
						const std::uint32_t fadeCode = std::clamp(static_cast<std::uint32_t>(std::lround(fade * 128.0f)), 1u, 127u);
						impl.cellMaskGpu[kCellMaskWords + 1u + activeTrans] = px | (py << 8u) | (fadeCode << 16u);
						++activeTrans;
					}
					++it;
				}
				impl.cellMaskGpu[kCellMaskWords] = activeTrans;
				impl.transitionCellCount = activeTrans;
				++impl.cellMaskGeneration;
				a_context->UpdateSubresource(impl.loadedCellMaskBuf->Resource(), 0u, nullptr, impl.cellMaskGpu.data(), 0u, 0u);
				impl.cellMaskUploadedD3D11 = true;
			}

			// Surgically suppress vanilla .bto/.btt LOD roots while preserving distant terrain & distant water 100%.
			impl.SuppressVanillaLod(activeWorld);
			impl.activeThisFrame = true;
		} catch (const std::exception& e) {
			L->error("DistantNanitePass::PrepareFrame failed with exception: {}", e.what());
			_impl->RestoreVanillaLodNow();
		} catch (...) {
			L->error("DistantNanitePass::PrepareFrame failed with unknown exception.");
			_impl->RestoreVanillaLodNow();
		}
	}

	void DistantNanitePass::WaitD3D12VisAsync() noexcept
	{
		if (!_impl)
			return;
		auto& impl = *_impl;
		if (impl.asyncVisPending.active) {
			impl.asyncVisOut = impl.d3d12Vis.WaitAsync(impl.asyncVisPending);
		}
	}

	void DistantNanitePass::DrainPendingAsync() noexcept
	{
		if (!_impl)
			return;
		auto& impl = *_impl;
		if (impl.asyncVisPending.active) {
			(void)impl.d3d12Vis.WaitAsync(impl.asyncVisPending);
		}
		impl.asyncVisOut = {};
		impl.asyncVisFrame = 0;
		impl.asyncVisVpW = 0;
		impl.asyncVisVpH = 0;
	}

	void DistantNanitePass::KickD3D12VisAsync(
		ID3D11DeviceContext* a_context,
		const engine::WorldCameraRecord& a_camera,
		std::uint32_t a_renderWidth,
		std::uint32_t a_renderHeight,
		float a_pixelErrorThreshold,
		bool a_useHiZCull,
		bool a_useD3D12VisBuffer) noexcept
	{
		if (!_impl || !_impl->activeThisFrame || !a_context || !a_renderWidth || !a_renderHeight)
			return;
		DrainPendingAsync();
		if (!a_useD3D12VisBuffer || !DistantNaniteD3D12::IsSupported())
			return;

		auto& impl = *_impl;
		auto* sceneDepthSRV = engine::GetSceneDepthSRV();
		auto* rtv0 = engine::GetRenderTargetRTV(RE::BSGraphics::RenderTargetID::kGBufferAlbedoSpecular);
		auto* sceneDSV = engine::GetDepthStencilDSV(RE::BSGraphics::DepthStencilTargetID::kMain);
		if (!sceneDepthSRV || !impl.depthSeedColorPS || !impl.visResolvePS || (!rtv0 && !sceneDSV))
			return;

		std::uint32_t targetAllocW = a_renderWidth;
		std::uint32_t targetAllocH = a_renderHeight;
		if (rtv0 && impl.cachedTargetRtv0 == rtv0 && impl.cachedTargetAllocW > 0u && impl.cachedTargetAllocH > 0u &&
			a_renderWidth <= impl.cachedTargetAllocW && a_renderHeight <= impl.cachedTargetAllocH) {
			targetAllocW = impl.cachedTargetAllocW;
			targetAllocH = impl.cachedTargetAllocH;
		} else {
			std::uint32_t queriedW = 0u;
			std::uint32_t queriedH = 0u;
			if (rtv0 && QueryViewTextureDims(rtv0, queriedW, queriedH)) {
				targetAllocW = queriedW;
				targetAllocH = queriedH;
				impl.cachedTargetRtv0 = rtv0;
				impl.cachedTargetAllocW = queriedW;
				impl.cachedTargetAllocH = queriedH;
			} else if (sceneDSV && QueryViewTextureDims(sceneDSV, queriedW, queriedH)) {
				targetAllocW = queriedW;
				targetAllocH = queriedH;
			}
		}
		const std::uint32_t vpW = (std::min)(a_renderWidth, targetAllocW);
		const std::uint32_t vpH = (std::min)(a_renderHeight, targetAllocH);
		if (!impl.EnsureD3D12SnanUploaded() || !impl.EnsureNearRevZShared(vpW, vpH))
			return;

		// Ensure current-frame SharedHiZMax is built from World Z-Prepass BEFORE D3D12 reads it.
		ID3D11ShaderResourceView* currHiZ = nullptr;
		auto hizInfo = render::SharedHiZ::GetInfo();
		if (a_useHiZCull && render::SharedHiZ::IsEnabled()) {
			if (hizInfo.maxBuiltFrame != a_camera.frameCount) {
				render::SharedHiZ::BuildMidFrameMaxFromSceneDepth(a_context, sceneDepthSRV, a_renderWidth, a_renderHeight);
				hizInfo = render::SharedHiZ::GetInfo();
			}
			if (hizInfo.maxBuiltFrame == a_camera.frameCount && hizInfo.maxMip0Width > 0u && hizInfo.maxMip0Height > 0u)
				currHiZ = render::SharedHiZ::GetCurrentMaxDepthSRV();
		}

		const render::annotation::ScopedEvent ev("SceneEngine::DistantNaniteAsyncKick");
		const render::ScopedContextState scope(a_context, impl.state.get());
		if (!scope.IsActive())
			return;

		const D3D11_VIEWPORT vpRev{
			0.0f, 0.0f, static_cast<float>(vpW), static_cast<float>(vpH), 0.0f, 1.0f
		};
		// Stage 1 (D3D11): Seed shared R32_FLOAT NearRevZ color texture from post-ZPrePass kMain.
		ID3D11RenderTargetView* seedRtv[1]{ impl.nearRevZShared->rtv11.get() };
		a_context->OMSetRenderTargets(1u, seedRtv, nullptr);
		a_context->RSSetViewports(1u, &vpRev);
		a_context->RSSetState(impl.cullNoneRS.get());
		a_context->OMSetDepthStencilState(nullptr, 0u);
		a_context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
		a_context->IASetInputLayout(nullptr);
		a_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		a_context->VSSetShader(impl.depthMergeVS.get(), nullptr, 0);
		a_context->PSSetShader(impl.depthSeedColorPS.get(), nullptr, 0);
		ID3D11ShaderResourceView* seedSrv[1]{ sceneDepthSRV };
		a_context->PSSetShaderResources(0u, 1u, seedSrv);
		a_context->Draw(3u, 0u);
		a_context->OMSetRenderTargets(0u, nullptr, nullptr);
		ID3D11ShaderResourceView* const clearSeed[1]{};
		a_context->PSSetShaderResources(0u, 1u, clearSeed);

		DirectX::XMFLOAT4X4 currVPT{};
		DirectX::XMStoreFloat4x4(&currVPT, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_camera.ViewProjection)));
		const DirectX::XMFLOAT4 effPosAdjust{
			a_camera.PosAdjust.x + impl.worldOffset.x,
			a_camera.PosAdjust.y + impl.worldOffset.y,
			a_camera.PosAdjust.z + impl.worldOffset.z,
			0.0f
		};
		const auto eyeOrigin = engine::CameraWorldOrigin(a_camera);
		const auto depthParams = engine::GetCameraDepthParameters(a_camera);
		const float projY = std::clamp(std::fabs(a_camera.ProjectionUnjittered._22), 0.25f, 12.0f);
		const float projFactor = 0.5f * static_cast<float>(a_renderHeight) * projY;
		DirectX::XMFLOAT4 frustumPlanes[6]{};
		ExtractWorldFrustumPlanes(currVPT, effPosAdjust, frustumPlanes);

		NaniteVisDispatchParams vp{};
		vp.cullViewProj = currVPT;
		vp.worldToClipRevZ = BuildReverseZWorldToClipT(a_camera);
		for (std::size_t i = 0; i < 6; ++i)
			vp.frustumPlanes[i] = frustumPlanes[i];
		vp.effectivePosAdjust = { effPosAdjust.x, effPosAdjust.y, effPosAdjust.z, depthParams.y };
		vp.effectiveEyeWorld = {
			eyeOrigin.x + impl.worldOffset.x,
			eyeOrigin.y + impl.worldOffset.y,
			eyeOrigin.z + impl.worldOffset.z,
			projFactor
		};
		vp.worldOffsetAndError = {
			impl.worldOffset.x, impl.worldOffset.y, impl.worldOffset.z,
			std::clamp(a_pixelErrorThreshold, 0.5f, 8.0f)
		};
		vp.hiZParams = {
			static_cast<float>(a_renderWidth) * 0.5f,
			static_cast<float>(a_renderHeight) * 0.5f,
			static_cast<float>(hizInfo.maxMip0Width),
			static_cast<float>(hizInfo.maxMip0Height)
		};
		vp.renderWidth = vpW;
		vp.renderHeight = vpH;
		vp.hizDepthEps = 2e-4f;
		vp.maxDrawDistance = (std::max)(depthParams.x * 0.99f, 220000.0f);
		vp.spherePad = 16.0f;
		vp.mipBias = render::GetMainViewMipBias();
		vp.useHiZ = (currHiZ != nullptr);
		vp.coneCull = true;
		vp.disableCellMask = false;
		vp.hasCellTransitions = (impl.transitionCellCount > 0u);
		vp.cellMaskData = impl.cellMaskGpu.data();
		vp.cellMaskGeneration = impl.cellMaskGeneration;
		vp.nearRevZ = impl.nearRevZShared.get();
		vp.hiZMax = currHiZ ? render::SharedHiZ::GetCurrentMaxDepthChannel() : nullptr;
		vp.sharedAlbedoAtlas = impl.albedoAtlasShared.get();
		vp.sharedVertices = impl.verticesShared.get();
		vp.sharedTriIndices = impl.triIndicesShared.get();

		// Stage 2 (D3D12 Async Submit): returns immediately so D3D12 overlaps with vanilla 1stPerson + World->RenderBatches!
		if (impl.d3d12Vis.SubmitAsync(vp, impl.asyncVisPending)) {
			impl.asyncVisFrame = a_camera.frameCount;
			impl.asyncVisVpW = vpW;
			impl.asyncVisVpH = vpH;
		}
	}

	void DistantNanitePass::RenderGBuffer(
		ID3D11DeviceContext* a_context,
		const engine::WorldCameraRecord& a_camera,
		std::uint32_t a_renderWidth,
		std::uint32_t a_renderHeight,
		float a_pixelErrorThreshold,
		bool a_useHiZCull,
		bool a_useD3D12VisBuffer) noexcept
	{
		if (!_impl || !_impl->activeThisFrame || !a_context || !a_renderWidth || !a_renderHeight)
			return;

		auto& impl = *_impl;
		impl.d3d12ActiveThisFrame = false;
		if (!a_useD3D12VisBuffer && (impl.d3d12Vis.HasAsset() || impl.nearRevZShared)) {
			impl.ReleaseD3D12VisResources();
		}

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

		DirectX::XMFLOAT4X4 currVPT{};
		DirectX::XMFLOAT4X4 viewT{};
		DirectX::XMFLOAT4X4 unjitVPT{};
		DirectX::XMFLOAT4X4 prevVPT{};
		DirectX::XMStoreFloat4x4(&currVPT, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_camera.ViewProjection)));
		DirectX::XMStoreFloat4x4(&viewT, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_camera.View)));
		DirectX::XMStoreFloat4x4(&unjitVPT, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_camera.ViewProjectionUnjittered)));
		DirectX::XMStoreFloat4x4(&prevVPT, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_camera.PreviousViewProjectionUnjittered)));

		const DirectX::XMFLOAT4 effPosAdjust{
			a_camera.PosAdjust.x + impl.worldOffset.x,
			a_camera.PosAdjust.y + impl.worldOffset.y,
			a_camera.PosAdjust.z + impl.worldOffset.z,
			0.0f
		};
		const DirectX::XMFLOAT4 effPrevPosAdjust{
			a_camera.PreviousPosAdjust.x + impl.worldOffset.x,
			a_camera.PreviousPosAdjust.y + impl.worldOffset.y,
			a_camera.PreviousPosAdjust.z + impl.worldOffset.z,
			0.0f
		};
		const auto eyeOrigin = engine::CameraWorldOrigin(a_camera);
		const auto depthParams = engine::GetCameraDepthParameters(a_camera);
		const float projY = std::clamp(std::fabs(a_camera.ProjectionUnjittered._22), 0.25f, 12.0f);
		const float projFactor = 0.5f * static_cast<float>(a_renderHeight) * projY;

		DirectX::XMFLOAT4 frustumPlanes[6]{};
		ExtractWorldFrustumPlanes(currVPT, effPosAdjust, frustumPlanes);

		// Current-frame SharedHiZMax (built from near-field Z-prepass -> 0-latency occlusion behind near buildings/hills).
		ID3D11ShaderResourceView* currHiZ = nullptr;
		auto hizInfo = render::SharedHiZ::GetInfo();
		if (a_useHiZCull && render::SharedHiZ::IsEnabled()) {
			if (hizInfo.maxBuiltFrame != a_camera.frameCount) {
				if (auto* rawDepthSRV = engine::GetSceneDepthSRV()) {
					render::SharedHiZ::BuildMidFrameMaxFromSceneDepth(a_context, rawDepthSRV, a_renderWidth, a_renderHeight);
					hizInfo = render::SharedHiZ::GetInfo();
				}
			}
			if (hizInfo.maxBuiltFrame == a_camera.frameCount && hizInfo.maxMip0Width > 0u && hizInfo.maxMip0Height > 0u)
				currHiZ = render::SharedHiZ::GetCurrentMaxDepthSRV();
		}

		const render::annotation::ScopedEvent ev("SceneEngine::DistantNanite");
		const render::ScopedContextState scope(a_context, impl.state.get());
		if (!scope.IsActive())
			return;

		// =========================================================================
		// Phase D3-A: Optional D3D12 SM6.6 Hardware Visibility Buffer path
		// (default OFF -> 0.000 ms / 0 MiB; falls back transparently to D3D11 SM5.0)
		// =========================================================================
		const DirectX::XMFLOAT4 hiZParamsVec{
			static_cast<float>(a_renderWidth) * 0.5f,
			static_cast<float>(a_renderHeight) * 0.5f,
			static_cast<float>(hizInfo.maxMip0Width),
			static_cast<float>(hizInfo.maxMip0Height)
		};
		auto* sceneDepthSRV = engine::GetSceneDepthSRV();
		std::uint32_t targetAllocW = a_renderWidth;
		std::uint32_t targetAllocH = a_renderHeight;
		if (impl.cachedTargetRtv0 == rtvs[0] && impl.cachedTargetAllocW > 0u && impl.cachedTargetAllocH > 0u &&
			a_renderWidth <= impl.cachedTargetAllocW && a_renderHeight <= impl.cachedTargetAllocH) {
			targetAllocW = impl.cachedTargetAllocW;
			targetAllocH = impl.cachedTargetAllocH;
		} else {
			std::uint32_t queriedW = 0u;
			std::uint32_t queriedH = 0u;
			if (QueryViewTextureDims(rtvs[0], queriedW, queriedH)) {
				targetAllocW = queriedW;
				targetAllocH = queriedH;
				impl.cachedTargetRtv0 = rtvs[0];
				impl.cachedTargetAllocW = queriedW;
				impl.cachedTargetAllocH = queriedH;
			} else if (QueryViewTextureDims(sceneDSV, queriedW, queriedH)) {
				targetAllocW = queriedW;
				targetAllocH = queriedH;
			}
		}
		const std::uint32_t vpW = (std::min)(a_renderWidth, targetAllocW);
		const std::uint32_t vpH = (std::min)(a_renderHeight, targetAllocH);
		const D3D11_VIEWPORT vpRev{
			0.0f, 0.0f, static_cast<float>(vpW), static_cast<float>(vpH), 0.0f, 1.0f
		};

		if (a_useD3D12VisBuffer && sceneDepthSRV && DistantNaniteD3D12::IsSupported() &&
			impl.depthSeedColorPS && impl.visResolvePS &&
			impl.EnsureD3D12SnanUploaded() && impl.EnsureNearRevZShared(vpW, vpH)) {
			if (impl.asyncVisPending.active) {
				WaitD3D12VisAsync();
			}
			const auto revZVPT = BuildReverseZWorldToClipT(a_camera);
			NaniteVisOutputs visOut{};
			if (impl.asyncVisOut.valid && impl.asyncVisFrame == a_camera.frameCount &&
				impl.asyncVisVpW == vpW && impl.asyncVisVpH == vpH) {
				// Consume already-completed async D3D12 VisBuffer (overlapped with vanilla 1stPerson + World->RenderBatches!)
				visOut = impl.asyncVisOut;
				impl.asyncVisOut = {};
				impl.asyncVisFrame = 0;
			} else {
				impl.asyncVisOut = {};
				impl.asyncVisFrame = 0;
				// Synchronous fallback Stage 1 + Stage 2 when async kickoff did not run this frame.
				ID3D11RenderTargetView* seedRtv[1]{ impl.nearRevZShared->rtv11.get() };
				a_context->OMSetRenderTargets(1u, seedRtv, nullptr);
				a_context->RSSetViewports(1u, &vpRev);
				a_context->RSSetState(impl.cullNoneRS.get());
				a_context->OMSetDepthStencilState(nullptr, 0u);
				a_context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
				a_context->IASetInputLayout(nullptr);
				a_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
				a_context->VSSetShader(impl.depthMergeVS.get(), nullptr, 0);
				a_context->PSSetShader(impl.depthSeedColorPS.get(), nullptr, 0);
				ID3D11ShaderResourceView* seedSrv[1]{ sceneDepthSRV };
				a_context->PSSetShaderResources(0u, 1u, seedSrv);
				a_context->Draw(3u, 0u);

				a_context->OMSetRenderTargets(0u, nullptr, nullptr);
				ID3D11ShaderResourceView* const clearSeed[1]{};
				a_context->PSSetShaderResources(0u, 1u, clearSeed);

				NaniteVisDispatchParams vp{};
				vp.cullViewProj = currVPT;
				vp.worldToClipRevZ = revZVPT;
				for (std::size_t i = 0; i < 6; ++i)
					vp.frustumPlanes[i] = frustumPlanes[i];
				vp.effectivePosAdjust = { effPosAdjust.x, effPosAdjust.y, effPosAdjust.z, depthParams.y };
				vp.effectiveEyeWorld = {
					eyeOrigin.x + impl.worldOffset.x,
					eyeOrigin.y + impl.worldOffset.y,
					eyeOrigin.z + impl.worldOffset.z,
					projFactor
				};
				vp.worldOffsetAndError = {
					impl.worldOffset.x, impl.worldOffset.y, impl.worldOffset.z,
					std::clamp(a_pixelErrorThreshold, 0.5f, 8.0f)
				};
				vp.hiZParams = hiZParamsVec;
				vp.renderWidth = vpW;
				vp.renderHeight = vpH;
				vp.hizDepthEps = 2e-4f;
				vp.maxDrawDistance = (std::max)(depthParams.x * 0.99f, 220000.0f);
				vp.spherePad = 16.0f;
				vp.mipBias = render::GetMainViewMipBias();
				vp.useHiZ = (currHiZ != nullptr);
				vp.coneCull = true;
				vp.disableCellMask = false;
				vp.hasCellTransitions = (impl.transitionCellCount > 0u);
				vp.cellMaskData = impl.cellMaskGpu.data();
				vp.cellMaskGeneration = impl.cellMaskGeneration;
				vp.nearRevZ = impl.nearRevZShared.get();
				vp.hiZMax = currHiZ ? render::SharedHiZ::GetCurrentMaxDepthChannel() : nullptr;
				vp.sharedAlbedoAtlas = impl.albedoAtlasShared.get();
				vp.sharedVertices = impl.verticesShared.get();
				vp.sharedTriIndices = impl.triIndicesShared.get();

				visOut = impl.d3d12Vis.Execute(vp);
			}
			if (visOut.valid) {
				// O2-4: Release unused D3D11 private Reverse-Z target (~32 MiB at 4K) while D3D12 VisBuffer is active.
				if (impl.revZTex) {
					impl.ReleaseReverseZTarget();
				}
				// Stage 3 (D3D11 Single-Pass): Shade ONLY winning pixels into RT0..RT7 + kMain SV_Depth!
				const render::annotation::ScopedEvent resolveEv("SceneEngine::DistantNaniteResolve");
				NaniteCameraCB cam{};
				cam.worldToClip = currVPT;
				cam.worldToClipRevZ = revZVPT;
				cam.worldToView = viewT;
				cam.unjitteredWorldToClip = unjitVPT;
				cam.previousWorldToClip = prevVPT;
				cam.effectivePosAdjust = effPosAdjust;
				cam.effectivePrevPosAdjust = effPrevPosAdjust;
				cam.worldOffsetAndFlags = { impl.worldOffset.x, impl.worldOffset.y, impl.worldOffset.z, static_cast<float>(extraRtvCount) };
				cam.renderDim = {
					static_cast<float>(vpW),
					static_cast<float>(vpH),
					1.0f / static_cast<float>(vpW),
					1.0f / static_cast<float>(vpH)
				};
				impl.cameraCB->Update(cam);

				a_context->OMSetRenderTargets(rtvCount, rtvs.data(), sceneDSV);
				a_context->RSSetViewports(1u, &vpRev);
				a_context->RSSetState(impl.cullNoneRS.get());
				// Every non-discarded pixel already passed D32_FLOAT Reverse-Z GREATER against NearRevZ in D3D12;
				// LESS_EQUAL prevents 1-ULP D24_UNORM round-trip quantization rejection against distant .btr terrain.
				a_context->OMSetDepthStencilState(impl.depthLessEqual.get(), 0u);
				a_context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);

				render::BindSharedData(a_context, engine::ShaderStage::kPixel);
				ID3D11Buffer* psCb[1]{ impl.cameraCB->CB() };
				a_context->PSSetConstantBuffers(1u, 1u, psCb);
				a_context->VSSetShader(impl.depthMergeVS.get(), nullptr, 0);
				a_context->PSSetShader(impl.visResolvePS.get(), nullptr, 0);

				ID3D11ShaderResourceView* resolveSrvs[9]{
					impl.albedoAtlasSRV.get(),
					impl.normalAtlasSRV.get(),
					impl.materialsSRV.get(),
					visOut.visTexSRV,
					visOut.visibleClustersTexSRV,
					impl.instancesSRV.get(),
					impl.clustersSRV.get(),
					impl.verticesSRV.get(),
					impl.triIndicesSRV.get()
				};
				a_context->PSSetShaderResources(0u, 9u, resolveSrvs);
				ID3D11SamplerState* psSamp[1]{ impl.anisoWrapSampler.get() };
				a_context->PSSetSamplers(0u, 1u, psSamp);
				a_context->Draw(3u, 0u);

				a_context->OMSetRenderTargets(0u, nullptr, nullptr);
				ID3D11ShaderResourceView* const clearResolve[9]{};
				a_context->PSSetShaderResources(0u, 9u, clearResolve);
				impl.d3d12ActiveThisFrame = true;
				return;
			}
		}

		// D3D11 SM5.0 fallback path: allocate D3D11 cull buffers lazily only when D3D12 is inactive.
		if (!impl.EnsureD3D11CullBuffers(/*a_needCandidates=*/true))
			return;
		{
			std::array<std::uint32_t, kArgsWords> initArgs{};
			for (std::uint32_t b = 0u; b < kBucketCount; ++b)
				initArgs[kArgsHeaderWords + b * 4u] = cs::nanite::kMaxClusterTris * 3u;
			a_context->UpdateSubresource(impl.drawArgs.get(), 0u, nullptr, initArgs.data(), 0u, 0u);

			NaniteCullCB cull{};
			cull.cullViewProj = currVPT;
			for (std::size_t i = 0; i < 6; ++i)
				cull.frustumPlanes[i] = frustumPlanes[i];
			cull.effectivePosAdjust = { effPosAdjust.x, effPosAdjust.y, effPosAdjust.z, depthParams.y };
			cull.effectiveEyeWorld = {
				eyeOrigin.x + impl.worldOffset.x,
				eyeOrigin.y + impl.worldOffset.y,
				eyeOrigin.z + impl.worldOffset.z,
				projFactor
			};
			cull.worldOffsetAndError = {
				impl.worldOffset.x, impl.worldOffset.y, impl.worldOffset.z,
				std::clamp(a_pixelErrorThreshold, 0.5f, 8.0f)
			};
			cull.hiZParams = hiZParamsVec;
			cull.counts[0] = impl.header.instanceCount;
			cull.counts[1] = kMaxCandidates;
			cull.counts[2] = kMaxVisiblePerBucket;
			cull.counts[3] = (currHiZ ? 1u : 0u) | 2u | (impl.transitionCellCount > 0u ? 16u : 0u);  // bit 0=HiZ, bit 1=normal cone cull, bit 4=cell transitions
			cull.shadowParams[0] = 0.0f;
			cull.shadowParams[1] = 2e-4f;
			cull.shadowParams[2] = 16.0f;
			cull.shadowParams[3] = (std::max)(depthParams.x * 0.99f, 220000.0f);
			impl.cullCB->Update(cull);
		}

		// --- Stage 1: Instance LOD Cut -> CandidateClusters ---
		{
			ID3D11Buffer* cbs[1]{ impl.cullCB->CB() };
			ID3D11ShaderResourceView* srvs[6]{
				impl.instancesSRV.get(), impl.meshesSRV.get(), impl.groupsSRV.get(),
				impl.clustersSRV.get(), impl.loadedCellMaskBuf->SRV(), currHiZ
			};
			ID3D11UnorderedAccessView* uavs[2]{ impl.drawArgsUAV.get(), impl.candidateBuf->UAV() };
			a_context->CSSetShader(impl.instanceCutCS.get(), nullptr, 0);
			a_context->CSSetConstantBuffers(0, 1, cbs);
			a_context->CSSetShaderResources(0, 6, srvs);
			a_context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
			a_context->Dispatch((impl.header.instanceCount + 63u) / 64u, 1u, 1u);

			// Stage 1b: Finalize DispatchIndirect dimensions
			ID3D11UnorderedAccessView* finUavs[3]{ impl.drawArgsUAV.get(), nullptr, impl.dispatchArgsUAV.get() };
			a_context->CSSetUnorderedAccessViews(0, 3, finUavs, nullptr);
			a_context->CSSetShader(impl.finalizeDispatchCS.get(), nullptr, 0);
			a_context->Dispatch(1u, 1u, 1u);

			ID3D11UnorderedAccessView* const noneUav[3]{};
			a_context->CSSetUnorderedAccessViews(0, 3, noneUav, nullptr);
		}

		// --- Stage 2: Tight Cluster Frustum + Cone + Hi-Z Cull -> 4 Buckets ---
		{
			ID3D11ShaderResourceView* srvs[7]{
				impl.instancesSRV.get(), impl.meshesSRV.get(), impl.groupsSRV.get(),
				impl.clustersSRV.get(), impl.loadedCellMaskBuf->SRV(), currHiZ, impl.candidateBuf->SRV()
			};
			ID3D11UnorderedAccessView* uavs[4]{
				impl.drawArgsUAV.get(), nullptr, nullptr, impl.visibleBuf->UAV()
			};
			a_context->CSSetShader(impl.clusterCullCS.get(), nullptr, 0);
			a_context->CSSetShaderResources(0, 7, srvs);
			a_context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
			a_context->DispatchIndirect(impl.dispatchArgs.get(), 0u);

			ID3D11UnorderedAccessView* const noneUav[4]{};
			a_context->CSSetUnorderedAccessViews(0, 4, noneUav, nullptr);
			ID3D11ShaderResourceView* const noneSrv[7]{};
			a_context->CSSetShaderResources(0, 7, noneSrv);
		}

		// --- Stage 2.5: Seed private D32_FLOAT Reverse-Z DSV from kMain (near-field 5x5 + 1st-person + .btr terrain) ---
		// D3D11 contract: OMSetRenderTargets requires DSV dimensions >= RTV dimensions (exact match preferred).
		// Under dynamic resolution (DLSS-SR / FSR / XeSS, e.g. render=2560x1440 inside 3840x2160 G-Buffer RTVs),
		// revZTex MUST match the RTV/kMain texture allocation size (3840x2160) while the viewport stays at
		// active render size (2560x1440); otherwise D3D11 silently rejects Stage 3's OMSetRenderTargets as a no-op!
		if (!sceneDepthSRV || !impl.EnsureReverseZTarget(targetAllocW, targetAllocH))
			return;

		a_context->OMSetRenderTargets(0u, nullptr, nullptr);
		a_context->RSSetViewports(1u, &vpRev);
		a_context->RSSetState(impl.cullNoneRS.get());
		a_context->OMSetDepthStencilState(impl.depthAlwaysWrite.get(), 0u);
		a_context->OMSetRenderTargets(0u, nullptr, impl.revZDSV.get());
		a_context->IASetInputLayout(nullptr);
		a_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		a_context->VSSetShader(impl.depthMergeVS.get(), nullptr, 0);
		a_context->PSSetShader(impl.depthSeedPS.get(), nullptr, 0);
		ID3D11ShaderResourceView* seedSrv[1]{ sceneDepthSRV };
		a_context->PSSetShaderResources(0u, 1u, seedSrv);
		a_context->Draw(3u, 0u);

		// Unbind SceneDepthTex SRV immediately so kMain can be re-bound cleanly in Stage 4 with zero hazard.
		ID3D11ShaderResourceView* const clearSeed[1]{};
		a_context->PSSetShaderResources(0u, 1u, clearSeed);

		// --- Stage 3: 4 Indirect Draws into FO4 Unified PBR G-Buffer + pre-seeded D32_FLOAT Reverse-Z DSV ---
		NaniteCameraCB cam{};
		cam.worldToClip = currVPT;
		cam.worldToClipRevZ = BuildReverseZWorldToClipT(a_camera);
		cam.worldToView = viewT;
		cam.unjitteredWorldToClip = unjitVPT;
		cam.previousWorldToClip = prevVPT;
		cam.effectivePosAdjust = effPosAdjust;
		cam.effectivePrevPosAdjust = effPrevPosAdjust;
		cam.worldOffsetAndFlags = { impl.worldOffset.x, impl.worldOffset.y, impl.worldOffset.z, static_cast<float>(extraRtvCount) };
		impl.cameraCB->Update(cam);

		a_context->OMSetRenderTargets(rtvCount, rtvs.data(), impl.revZDSV.get());
		a_context->OMSetDepthStencilState(impl.depthReverseZGreater.get(), 0u);
		a_context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);

		// Bind host shared CBs (b4-b7: FrameBuffer/SharedData/FeatureData/FO4SharedData) for FO4PBR::UseUnifiedAtPixel & MipBias.
		render::BindSharedData(a_context, engine::ShaderStage::kPixel);

		a_context->VSSetShader(impl.gbufferVS.get(), nullptr, 0);

		ID3D11Buffer* vsCbs[2]{ impl.drawCB->CB(), impl.cameraCB->CB() };
		a_context->VSSetConstantBuffers(0u, 2u, vsCbs);
		a_context->PSSetConstantBuffers(1u, 1u, &vsCbs[1]);

		ID3D11ShaderResourceView* vsSrvs[5]{
			impl.visibleBuf->SRV(), impl.instancesSRV.get(), impl.clustersSRV.get(),
			impl.verticesSRV.get(), impl.triIndicesSRV.get()
		};
		a_context->VSSetShaderResources(0u, 5u, vsSrvs);

		ID3D11ShaderResourceView* psSrvs[3]{
			impl.albedoAtlasSRV.get(), impl.normalAtlasSRV.get(), impl.materialsSRV.get()
		};
		a_context->PSSetShaderResources(0u, 3u, psSrvs);
		ID3D11SamplerState* psSamp[1]{ impl.anisoWrapSampler.get() };
		a_context->PSSetSamplers(0u, 1u, psSamp);

		for (std::uint32_t b = 0u; b < kBucketCount; ++b) {
			const bool twoSided = (b & 1u) != 0u;
			const bool alphaTest = (b & 2u) != 0u;
			const std::uint32_t drawData[4]{ b * kMaxVisiblePerBucket, 0u, 0u, 0u };
			impl.drawCB->Update(drawData, sizeof(drawData));

			a_context->RSSetState(twoSided ? impl.cullNoneRS.get() : impl.cullBackRS.get());
			a_context->PSSetShader(alphaTest ? impl.gbufferPSAlpha.get() : impl.gbufferPSOpaque.get(), nullptr, 0);
			a_context->DrawInstancedIndirect(impl.drawArgs.get(), (kArgsHeaderWords + b * 4u) * sizeof(std::uint32_t));
		}

		// --- Stage 4: Merge winning Reverse-Z distant depths into kMain DSV (for Atmosphere/Fog/Clouds/SSR/DoF) ---
		a_context->OMSetRenderTargets(0u, nullptr, nullptr);
		ID3D11ShaderResourceView* const clearPs[3]{};
		a_context->PSSetShaderResources(0u, 3u, clearPs);

		a_context->RSSetState(impl.cullNoneRS.get());
		a_context->OMSetDepthStencilState(impl.depthMergeLess.get(), 0u);
		a_context->OMSetRenderTargets(0u, nullptr, sceneDSV);
		a_context->VSSetShader(impl.depthMergeVS.get(), nullptr, 0);
		a_context->PSSetShader(impl.depthMergePS.get(), nullptr, 0);
		ID3D11ShaderResourceView* mergeSrv[1]{ impl.revZSRV.get() };
		a_context->PSSetShaderResources(0u, 1u, mergeSrv);
		a_context->Draw(3u, 0u);

		a_context->OMSetRenderTargets(0u, nullptr, nullptr);
		ID3D11ShaderResourceView* const clearVs[5]{};
		a_context->VSSetShaderResources(0u, 5u, clearVs);
		ID3D11ShaderResourceView* const clearMerge[1]{};
		a_context->PSSetShaderResources(0u, 1u, clearMerge);
	}

	void DistantNanitePass::RenderSunShadowCascade(
		ID3D11DeviceContext* a_context,
		ID3D11DepthStencilView* a_dsv,
		std::uint32_t a_width,
		std::uint32_t a_height,
		const DirectX::XMFLOAT4X4& a_worldToShadow,
		const std::array<std::int32_t, 4>& a_viewport,
		float a_minRadius) noexcept
	{
		if (!_impl || !_impl->activeThisFrame || !a_context || !a_dsv || !a_width || !a_height)
			return;

		auto& impl = *_impl;
		if (!impl.EnsureD3D11CullBuffers(/*a_needCandidates=*/false))
			return;

		std::array<std::uint32_t, kArgsWords> initArgs{};
		for (std::uint32_t b = 0u; b < kBucketCount; ++b)
			initArgs[kArgsHeaderWords + b * 4u] = cs::nanite::kMaxClusterTris * 3u;
		a_context->UpdateSubresource(impl.drawArgs.get(), 0u, nullptr, initArgs.data(), 0u, 0u);

		NaniteCullCB cull{};
		cull.cullViewProj = a_worldToShadow;
		cull.worldOffsetAndError = { impl.worldOffset.x, impl.worldOffset.y, impl.worldOffset.z, 1.0f };
		cull.counts[0] = impl.header.instanceCount;
		cull.counts[1] = kMaxCandidates;
		cull.counts[2] = kMaxVisiblePerBucket;
		cull.counts[3] = 0u;
		cull.shadowParams[0] = (std::max)(a_minRadius, 140.0f);
		cull.shadowParams[1] = 0.0f;
		cull.shadowParams[2] = 32.0f;
		cull.shadowParams[3] = 0.0f;
		impl.cullCB->Update(cull);

		const render::annotation::ScopedEvent ev("SceneEngine::DistantNaniteShadow");
		const render::ScopedContextState scope(a_context, impl.state.get());
		if (!scope.IsActive())
			return;

		// Orthographic distant shadow cull -> bucket 0 (opaque) & bucket 2 (alpha-test)
		{
			ID3D11Buffer* cbs[1]{ impl.cullCB->CB() };
			ID3D11ShaderResourceView* srvs[5]{
				impl.instancesSRV.get(), impl.meshesSRV.get(), impl.groupsSRV.get(),
				impl.clustersSRV.get(), impl.loadedCellMaskBuf->SRV()
			};
			ID3D11UnorderedAccessView* uavs[4]{
				impl.drawArgsUAV.get(), nullptr, nullptr, impl.visibleBuf->UAV()
			};
			a_context->CSSetShader(impl.shadowCullCS.get(), nullptr, 0);
			a_context->CSSetConstantBuffers(0, 1, cbs);
			a_context->CSSetShaderResources(0, 5, srvs);
			a_context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
			a_context->Dispatch((impl.header.instanceCount + 63u) / 64u, 1u, 1u);

			ID3D11UnorderedAccessView* const noneUav[4]{};
			a_context->CSSetUnorderedAccessViews(0, 4, noneUav, nullptr);
			ID3D11ShaderResourceView* const noneSrv[5]{};
			a_context->CSSetShaderResources(0, 5, noneSrv);
		}

		NaniteCameraCB cam{};
		cam.worldToClip = a_worldToShadow;
		cam.worldOffsetAndFlags = { impl.worldOffset.x, impl.worldOffset.y, impl.worldOffset.z, 0.0f };
		impl.cameraCB->Update(cam);

		const D3D11_VIEWPORT vp{
			0.0f, 0.0f, static_cast<float>(a_width), static_cast<float>(a_height), 0.0f, 1.0f
		};
		const auto targetW = static_cast<LONG>(a_width);
		const auto targetH = static_cast<LONG>(a_height);
		D3D11_RECT scissor{ 0, 0, targetW, targetH };
		const auto [u0, u1] = std::minmax(a_viewport[0], a_viewport[1]);
		const auto [y0, y1] = std::minmax(a_viewport[2], a_viewport[3]);
		if (u1 > u0 && y1 > y0) {
			scissor.left = std::clamp<LONG>(u0, 0, targetW);
			scissor.right = std::clamp<LONG>(u1, scissor.left, targetW);
			scissor.top = std::clamp<LONG>(targetH - y1, 0, targetH);
			scissor.bottom = std::clamp<LONG>(targetH - y0, scissor.top, targetH);
		}

		a_context->IASetInputLayout(nullptr);
		a_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		a_context->VSSetShader(impl.shadowVS.get(), nullptr, 0);
		ID3D11Buffer* vsCbs[2]{ impl.drawCB->CB(), impl.cameraCB->CB() };
		a_context->VSSetConstantBuffers(0u, 2u, vsCbs);
		ID3D11ShaderResourceView* vsSrvs[5]{
			impl.visibleBuf->SRV(), impl.instancesSRV.get(), impl.clustersSRV.get(),
			impl.verticesSRV.get(), impl.triIndicesSRV.get()
		};
		a_context->VSSetShaderResources(0u, 5u, vsSrvs);

		a_context->RSSetState(impl.shadowRS.get());
		a_context->RSSetViewports(1u, &vp);
		a_context->RSSetScissorRects(1u, &scissor);
		a_context->OMSetDepthStencilState(impl.depthLessEqual.get(), 0u);
		a_context->OMSetRenderTargets(0u, nullptr, a_dsv);

		// Opaque distant shadow draw (bucket 0, null PS = pure hardware depth-only 2x rate!)
		{
			const std::uint32_t drawData[4]{ 0u, 0u, 0u, 0u };
			impl.drawCB->Update(drawData, sizeof(drawData));
			a_context->PSSetShader(nullptr, nullptr, 0);
			a_context->DrawInstancedIndirect(impl.drawArgs.get(), (kArgsHeaderWords + 0u) * sizeof(std::uint32_t));
		}

		// Alpha-tested distant shadow draw (bucket 2, foliage/fences)
		{
			const std::uint32_t drawData[4]{ 2u * kMaxVisiblePerBucket, 0u, 0u, 0u };
			impl.drawCB->Update(drawData, sizeof(drawData));
			ID3D11ShaderResourceView* psSrvs[3]{ impl.albedoAtlasSRV.get(), nullptr, impl.materialsSRV.get() };
			ID3D11SamplerState* psSamp[1]{ impl.anisoWrapSampler.get() };
			a_context->PSSetShader(impl.shadowPSAlpha.get(), nullptr, 0);
			a_context->PSSetShaderResources(0u, 3u, psSrvs);
			a_context->PSSetSamplers(0u, 1u, psSamp);
			a_context->DrawInstancedIndirect(impl.drawArgs.get(), (kArgsHeaderWords + 2u * 4u) * sizeof(std::uint32_t));
		}

		impl.shadowDrawsFrame += 2u;
		impl.totalShadowDraws += 2u;
		a_context->OMSetRenderTargets(0u, nullptr, nullptr);
		ID3D11ShaderResourceView* const clearVs[5]{};
		a_context->VSSetShaderResources(0u, 5u, clearVs);
		ID3D11ShaderResourceView* const clearPs[3]{};
		a_context->PSSetShaderResources(0u, 3u, clearPs);
	}

	void DistantNanitePass::InjectIntoGiBrickmap(
		ID3D11DeviceContext* a_context,
		const GiRegionInjectionDesc& a_desc,
		ID3D11UnorderedAccessView* a_solidBricksUAV,
		ID3D11UnorderedAccessView* a_foliageBricksUAV,
		ID3D11UnorderedAccessView* a_surfaceAlbedoUAV) noexcept
	{
		if (!_impl || !_impl->activeThisFrame || !a_context || !_impl->giInjectCS || !_impl->giInjectCB ||
			!a_solidBricksUAV || !a_foliageBricksUAV || !a_surfaceAlbedoUAV || _impl->header.instanceCount == 0u)
			return;

		auto& impl = *_impl;
		NaniteGiInjectCB cb{};
		cb.regionMinAndVoxelSize[0] = a_desc.boxMinWorld[0];
		cb.regionMinAndVoxelSize[1] = a_desc.boxMinWorld[1];
		cb.regionMinAndVoxelSize[2] = a_desc.boxMinWorld[2];
		cb.regionMinAndVoxelSize[3] = a_desc.voxelSizeUnits;
		cb.regionMaxAndInvSize[0] = a_desc.boxMaxWorld[0];
		cb.regionMaxAndInvSize[1] = a_desc.boxMaxWorld[1];
		cb.regionMaxAndInvSize[2] = a_desc.boxMaxWorld[2];
		cb.regionMaxAndInvSize[3] = 1.0f / (std::max)(a_desc.voxelSizeUnits, 1.0f);
		cb.regionMinVoxel[0] = a_desc.regionMinVoxel[0];
		cb.regionMinVoxel[1] = a_desc.regionMinVoxel[1];
		cb.regionMinVoxel[2] = a_desc.regionMinVoxel[2];
		cb.regionMinVoxel[3] = static_cast<std::int32_t>(a_desc.cascadeIndex);
		cb.regionMaxVoxel[0] = a_desc.regionMaxVoxel[0];
		cb.regionMaxVoxel[1] = a_desc.regionMaxVoxel[1];
		cb.regionMaxVoxel[2] = a_desc.regionMaxVoxel[2];
		std::uint32_t flags = 0u;
		if (impl.childSkylineActive)
			flags |= 1u;
		if (a_desc.writeOccupancy)
			flags |= 2u;
		if (a_desc.writeAlbedo)
			flags |= 4u;
		if (a_desc.includeFoliage)
			flags |= 8u;
		cb.regionMaxVoxel[3] = static_cast<std::int32_t>(flags);
		cb.worldOffsetAndCount[0] = impl.worldOffset.x;
		cb.worldOffsetAndCount[1] = impl.worldOffset.y;
		cb.worldOffsetAndCount[2] = impl.worldOffset.z;
		std::memcpy(&cb.worldOffsetAndCount[3], &impl.header.instanceCount, sizeof(std::uint32_t));
		impl.giInjectCB->Update(cb);

		const render::annotation::ScopedEvent ev("SceneEngine::DistantNaniteGiInject");
		engine::ComputeOMScope scope(a_context, 8, 1, 3, 0);
		ID3D11Buffer* cbs[1]{ impl.giInjectCB->CB() };
		ID3D11ShaderResourceView* srvs[8]{
			impl.instancesSRV.get(), impl.meshesSRV.get(), impl.groupsSRV.get(), impl.clustersSRV.get(),
			impl.verticesSRV.get(), impl.triIndicesSRV.get(), impl.materialsSRV.get(), impl.loadedCellMaskBuf->SRV()
		};
		ID3D11UnorderedAccessView* uavs[3]{ a_solidBricksUAV, a_foliageBricksUAV, a_surfaceAlbedoUAV };
		a_context->CSSetShader(impl.giInjectCS.get(), nullptr, 0u);
		a_context->CSSetConstantBuffers(0u, 1u, cbs);
		a_context->CSSetShaderResources(0u, 8u, srvs);
		a_context->CSSetUnorderedAccessViews(0u, 3u, uavs, nullptr);
		a_context->Dispatch((impl.header.instanceCount + 63u) / 64u, 1u, 1u);

		ID3D11UnorderedAccessView* nullUavs[3]{};
		ID3D11ShaderResourceView* nullSrvs[8]{};
		a_context->CSSetUnorderedAccessViews(0u, 3u, nullUavs, nullptr);
		a_context->CSSetShaderResources(0u, 8u, nullSrvs);
		++impl.giInjectionsTotal;
	}

	void DistantNanitePass::RenderGiSunShadow(
		ID3D11DeviceContext* a_context,
		ID3D11DepthStencilView* a_dsv,
		std::uint32_t a_resolution,
		const std::array<float, 3>& a_sunOrigin,
		const std::array<float, 3>& a_sunRight,
		const std::array<float, 3>& a_sunUp,
		const std::array<float, 3>& a_sunDepth,
		float a_halfExtent,
		float a_halfDepth) noexcept
	{
		if (!_impl || !_impl->activeThisFrame || !a_context || !a_dsv || a_resolution == 0u || a_halfExtent <= 1.0f || a_halfDepth <= 1.0f)
			return;
		// Build row-vector WorldToShadow mapping active world pos -> uvz in [0..1]^3 matching GISurfaceRelightCS.hlsl:135!
		//   u = 0.5 * dot(p - origin, right)/halfExtent + 0.5
		//   v = -0.5 * dot(p - origin, up)/halfExtent + 0.5
		//   z = dot(p - origin, depth)/(2*halfDepth) + 0.5
		const float sx = 0.5f / a_halfExtent;
		const float sy = -0.5f / a_halfExtent;
		const float sz = 0.5f / a_halfDepth;
		const float ox = a_sunOrigin[0];
		const float oy = a_sunOrigin[1];
		const float oz = a_sunOrigin[2];

		DirectX::XMFLOAT4X4 worldToShadow{};
		worldToShadow._11 = a_sunRight[0] * sx;
		worldToShadow._21 = a_sunRight[1] * sx;
		worldToShadow._31 = a_sunRight[2] * sx;
		worldToShadow._41 = -(ox * a_sunRight[0] + oy * a_sunRight[1] + oz * a_sunRight[2]) * sx + 0.5f;

		worldToShadow._12 = a_sunUp[0] * sy;
		worldToShadow._22 = a_sunUp[1] * sy;
		worldToShadow._32 = a_sunUp[2] * sy;
		worldToShadow._42 = -(ox * a_sunUp[0] + oy * a_sunUp[1] + oz * a_sunUp[2]) * sy + 0.5f;

		worldToShadow._13 = a_sunDepth[0] * sz;
		worldToShadow._23 = a_sunDepth[1] * sz;
		worldToShadow._33 = a_sunDepth[2] * sz;
		worldToShadow._43 = -(ox * a_sunDepth[0] + oy * a_sunDepth[1] + oz * a_sunDepth[2]) * sz + 0.5f;

		worldToShadow._14 = 0.0f;
		worldToShadow._24 = 0.0f;
		worldToShadow._34 = 0.0f;
		worldToShadow._44 = 1.0f;

		const std::array<std::int32_t, 4> fullVp{ 0, static_cast<std::int32_t>(a_resolution), 0, static_cast<std::int32_t>(a_resolution) };
		RenderSunShadowCascade(a_context, a_dsv, a_resolution, a_resolution, worldToShadow, fullVp, 320.0f);
	}

	void DistantNanitePass::RenderCubemapProxy(
		ID3D11DeviceContext* a_context,
		const engine::WorldCameraRecord& a_camera,
		std::uint32_t a_cubemapSize,
		bool a_forceRefresh,
		ID3D11UnorderedAccessView* a_capturePosUAV,
		ID3D11UnorderedAccessView* a_captureColUAV) noexcept
	{
		if (!_impl || !_impl->activeThisFrame || !a_context || !a_capturePosUAV || !a_captureColUAV ||
			!_impl->cubemapVS || !_impl->cubemapPSOpaque || !_impl->cubemapPSAlpha || !_impl->mergeCubemapCS ||
			a_cubemapSize == 0u || _impl->header.instanceCount == 0u)
			return;

		auto& impl = *_impl;
		if (!impl.EnsureProxyCubemapTargets(a_cubemapSize))
			return;

		const auto eyeOrigin = engine::CameraWorldOrigin(a_camera);
		const DirectX::XMFLOAT3 effEye{
			eyeOrigin.x + impl.worldOffset.x,
			eyeOrigin.y + impl.worldOffset.y,
			eyeOrigin.z + impl.worldOffset.z
		};

		float sunX = 0.0f, sunY = 0.0f, sunZ = -1.0f;
		(void)engine::TryGetSunDirectionWS(sunX, sunY, sunZ);
		const float sLen = std::sqrt(sunX * sunX + sunY * sunY + sunZ * sunZ);
		const DirectX::XMFLOAT3 curSun = (sLen > 1e-4f) ? DirectX::XMFLOAT3{ -sunX / sLen, -sunY / sLen, -sunZ / sLen } : DirectX::XMFLOAT3{ 0.0f, 0.0f, 1.0f };

		const float dx = effEye.x - impl.proxyCacheEye.x;
		const float dy = effEye.y - impl.proxyCacheEye.y;
		const float dz = effEye.z - impl.proxyCacheEye.z;
		const float moveSq = dx * dx + dy * dy + dz * dz;
		const float sunDot = curSun.x * impl.proxyCacheSunDir.x + curSun.y * impl.proxyCacheSunDir.y + curSun.z * impl.proxyCacheSunDir.z;
		constexpr float kRefreshMoveUnits = 210.0f;  // 3.0 m travel threshold

		const bool needRenderFaces = a_forceRefresh || !impl.proxyCacheValid ||
		                             impl.proxyCacheWorldId != impl.loadedWorldFormId ||
		                             moveSq >= (kRefreshMoveUnits * kRefreshMoveUnits) ||
		                             sunDot < 0.99985f;  // ~1 deg sun rotation

		const render::annotation::ScopedEvent ev("SceneEngine::DistantCubemapProxy");

		if (needRenderFaces) {
			if (!impl.EnsureD3D11CullBuffers(/*a_needCandidates=*/true))
				return;
			const render::ScopedContextState scope(a_context, impl.state.get());
			if (scope.IsActive()) {
				const D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(a_cubemapSize), static_cast<float>(a_cubemapSize), 0.0f, 1.0f };
				constexpr float kNearClip = 120.0f;
				const float projFactor = 0.5f * static_cast<float>(a_cubemapSize);
				const DirectX::XMFLOAT4 effEye4{ effEye.x, effEye.y, effEye.z, 0.0f };
				constexpr float kClearRgba[4]{ 0.0f, 0.0f, 0.0f, 0.0f };

				// Approximate sky/fog horizon tint for distance aerial blend in reflections.
				float fogR = 0.28f, fogG = 0.34f, fogB = 0.42f;
				DirectX::XMFLOAT3 sunCol{};
				if (engine::TryGetSunLightColor(sunCol)) {
					const float sunLum = (std::max)(0.05f, 0.2126f * sunCol.x + 0.7152f * sunCol.y + 0.0722f * sunCol.z);
					fogR = 0.16f * sunLum;
					fogG = 0.20f * sunLum;
					fogB = 0.26f * sunLum;
				}

				render::BindSharedData(a_context, engine::ShaderStage::kPixel);

				for (std::uint32_t face = 0u; face < 6u; ++face) {
					const auto faceVPT = BuildCubemapFaceViewProjRevZ(face, kNearClip);
					DirectX::XMFLOAT4 frustumPlanes[6]{};
					ExtractWorldFrustumPlanes(faceVPT, effEye4, frustumPlanes);

					std::array<std::uint32_t, kArgsWords> initArgs{};
					for (std::uint32_t b = 0u; b < kBucketCount; ++b)
						initArgs[kArgsHeaderWords + b * 4u] = cs::nanite::kMaxClusterTris * 3u;
					a_context->UpdateSubresource(impl.drawArgs.get(), 0u, nullptr, initArgs.data(), 0u, 0u);

					NaniteCullCB cull{};
					cull.cullViewProj = faceVPT;
					for (std::size_t i = 0; i < 6; ++i)
						cull.frustumPlanes[i] = frustumPlanes[i];
					cull.effectivePosAdjust = { effEye.x, effEye.y, effEye.z, kNearClip };
					cull.effectiveEyeWorld = { effEye.x, effEye.y, effEye.z, projFactor };
					cull.worldOffsetAndError = { impl.worldOffset.x, impl.worldOffset.y, impl.worldOffset.z, 10.0f };  // coarse proxy LOD
					cull.hiZParams = { 0.0f, 0.0f, 0.0f, 0.0f };
					cull.counts[0] = impl.header.instanceCount;
					cull.counts[1] = kMaxCandidates;
					cull.counts[2] = kMaxVisiblePerBucket;
					// bit 1 = normal cone cull, bit 2 = skip LoadedCellMask so behind-camera buildings in loaded cells reflect too!
					cull.counts[3] = 2u | 4u;
					cull.shadowParams[0] = 0.0f;
					cull.shadowParams[1] = 0.0f;
					cull.shadowParams[2] = 0.0f;
					cull.shadowParams[3] = 240000.0f;
					impl.cullCB->Update(cull);

					// Stage 1: Instance LOD Cut (match exact NaniteDagCullCS register slots t0..t5, u0..u1)
					{
						ID3D11Buffer* cbs[1]{ impl.cullCB->CB() };
						ID3D11ShaderResourceView* srvs[6]{
							impl.instancesSRV.get(), impl.meshesSRV.get(), impl.groupsSRV.get(),
							impl.clustersSRV.get(), impl.loadedCellMaskBuf->SRV(), nullptr
						};
						ID3D11UnorderedAccessView* uavs[2]{ impl.drawArgsUAV.get(), impl.candidateBuf->UAV() };
						a_context->CSSetShader(impl.instanceCutCS.get(), nullptr, 0u);
						a_context->CSSetConstantBuffers(0u, 1u, cbs);
						a_context->CSSetShaderResources(0u, 6u, srvs);
						a_context->CSSetUnorderedAccessViews(0u, 2u, uavs, nullptr);
						a_context->Dispatch((impl.header.instanceCount + 63u) / 64u, 1u, 1u);
						ID3D11UnorderedAccessView* noneU[2]{};
						a_context->CSSetUnorderedAccessViews(0u, 2u, noneU, nullptr);
					}
					// Stage 1.5: Finalize Dispatch (u0=DrawArgs, u2=DispatchArgsOut)
					{
						ID3D11UnorderedAccessView* uavs[3]{ impl.drawArgsUAV.get(), nullptr, impl.dispatchArgsUAV.get() };
						a_context->CSSetShader(impl.finalizeDispatchCS.get(), nullptr, 0u);
						a_context->CSSetUnorderedAccessViews(0u, 3u, uavs, nullptr);
						a_context->Dispatch(1u, 1u, 1u);
						ID3D11UnorderedAccessView* noneU[3]{};
						a_context->CSSetUnorderedAccessViews(0u, 3u, noneU, nullptr);
					}
					// Stage 2: Cluster Cull (t0..t6, u0=DrawArgs, u3=VisibleOut)
					{
						ID3D11Buffer* cbs[1]{ impl.cullCB->CB() };
						ID3D11ShaderResourceView* srvs[7]{
							impl.instancesSRV.get(), impl.meshesSRV.get(), impl.groupsSRV.get(),
							impl.clustersSRV.get(), impl.loadedCellMaskBuf->SRV(), nullptr, impl.candidateBuf->SRV()
						};
						ID3D11UnorderedAccessView* uavs[4]{ impl.drawArgsUAV.get(), nullptr, nullptr, impl.visibleBuf->UAV() };
						a_context->CSSetShader(impl.clusterCullCS.get(), nullptr, 0u);
						a_context->CSSetConstantBuffers(0u, 1u, cbs);
						a_context->CSSetShaderResources(0u, 7u, srvs);
						a_context->CSSetUnorderedAccessViews(0u, 4u, uavs, nullptr);
						a_context->DispatchIndirect(impl.dispatchArgs.get(), 0u);
						ID3D11UnorderedAccessView* noneU[4]{};
						ID3D11ShaderResourceView* noneS[7]{};
						a_context->CSSetUnorderedAccessViews(0u, 4u, noneU, nullptr);
						a_context->CSSetShaderResources(0u, 7u, noneS);
						a_context->CSSetShader(nullptr, nullptr, 0u);
					}

					// Stage 3: Rasterize face into 128x128 FP16 ProxyCube[face] + D32F Reverse-Z
					NaniteCubemapFaceCB fcb{};
					fcb.faceViewProjRevZ = faceVPT;
					fcb.effectiveEyeWorld[0] = effEye.x;
					fcb.effectiveEyeWorld[1] = effEye.y;
					fcb.effectiveEyeWorld[2] = effEye.z;
					fcb.effectiveEyeWorld[3] = 280.0f;  // >= 4 m clearance around camera eye
					fcb.fogColorAndSigma[0] = fogR;
					fcb.fogColorAndSigma[1] = fogG;
					fcb.fogColorAndSigma[2] = fogB;
					fcb.fogColorAndSigma[3] = 0.25f;
					fcb.ambientUpAndFlags[0] = fogR * 0.85f;
					fcb.ambientUpAndFlags[1] = fogG * 0.90f;
					fcb.ambientUpAndFlags[2] = fogB * 1.05f;
					fcb.ambientDownAndPad[0] = fogR * 0.45f;
					fcb.ambientDownAndPad[1] = fogG * 0.42f;
					fcb.ambientDownAndPad[2] = fogB * 0.38f;
					impl.cubemapFaceCB->Update(fcb);

					ID3D11RenderTargetView* rtv = impl.proxyCubeFaceRTVs[face].get();
					a_context->ClearRenderTargetView(rtv, kClearRgba);
					a_context->ClearDepthStencilView(impl.proxyDepthDSV.get(), D3D11_CLEAR_DEPTH, 0.0f, 0u);
					a_context->RSSetViewports(1u, &vp);
					a_context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
					a_context->OMSetDepthStencilState(impl.depthReverseZGreater.get(), 0u);
					a_context->OMSetRenderTargets(1u, &rtv, impl.proxyDepthDSV.get());
					a_context->IASetInputLayout(nullptr);
					a_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

					a_context->VSSetShader(impl.cubemapVS.get(), nullptr, 0u);
					ID3D11Buffer* vsCbs[2]{ impl.drawCB->CB(), impl.cubemapFaceCB->CB() };
					a_context->VSSetConstantBuffers(0u, 2u, vsCbs);
					ID3D11ShaderResourceView* vsSrvs[5]{
						impl.visibleBuf->SRV(), impl.instancesSRV.get(), impl.clustersSRV.get(),
						impl.verticesSRV.get(), impl.triIndicesSRV.get()
					};
					a_context->VSSetShaderResources(0u, 5u, vsSrvs);

					ID3D11Buffer* psCb = impl.cubemapFaceCB->CB();
					a_context->PSSetConstantBuffers(1u, 1u, &psCb);
					ID3D11ShaderResourceView* psSrvs[2]{ impl.albedoAtlasSRV.get(), impl.materialsSRV.get() };
					ID3D11SamplerState* psSamp[1]{ impl.anisoWrapSampler.get() };
					a_context->PSSetShaderResources(0u, 2u, psSrvs);
					a_context->PSSetSamplers(0u, 1u, psSamp);

					for (std::uint32_t b = 0u; b < kBucketCount; ++b) {
						const std::uint32_t drawData[4]{ b * kMaxVisiblePerBucket, 0u, 0u, 0u };
						impl.drawCB->Update(drawData, sizeof(drawData));
						a_context->RSSetState((b & 1u) ? impl.cullNoneRS.get() : impl.cullBackRS.get());
						a_context->PSSetShader((b >= 2u) ? impl.cubemapPSAlpha.get() : impl.cubemapPSOpaque.get(), nullptr, 0u);
						a_context->DrawInstancedIndirect(impl.drawArgs.get(), (kArgsHeaderWords + b * 4u) * sizeof(std::uint32_t));
					}

					ID3D11RenderTargetView* nullRtv = nullptr;
					a_context->OMSetRenderTargets(1u, &nullRtv, nullptr);
				}

				impl.proxyCacheValid = true;
				impl.proxyCacheWorldId = impl.loadedWorldFormId;
				impl.proxyCacheEye = effEye;
				impl.proxyCacheSunDir = curSun;
				++impl.cubemapProxyRendersTotal;
			}
		}

		// Stage 4: Merge cached 128x128x6 ProxyCube strictly into out-of-frustum CapturePosition/CaptureColor texels!
		if (impl.proxyCacheValid && impl.proxyCubeSRV) {
			engine::ComputeOMScope scope(a_context, 1, 0, 2, 0);
			ID3D11ShaderResourceView* src = impl.proxyCubeSRV.get();
			ID3D11UnorderedAccessView* uavs[2]{ a_capturePosUAV, a_captureColUAV };
			a_context->CSSetShader(impl.mergeCubemapCS.get(), nullptr, 0u);
			a_context->CSSetShaderResources(0u, 1u, &src);
			a_context->CSSetUnorderedAccessViews(0u, 2u, uavs, nullptr);
			const std::uint32_t gxy = (a_cubemapSize + 7u) / 8u;
			a_context->Dispatch(gxy, gxy, 6u);
			ID3D11UnorderedAccessView* nullU[2]{};
			ID3D11ShaderResourceView* nullS = nullptr;
			a_context->CSSetUnorderedAccessViews(0u, 2u, nullU, nullptr);
			a_context->CSSetShaderResources(0u, 1u, &nullS);
		}
	}

	bool DistantNanitePass::ConsumeBackgroundBakeFinished() noexcept
	{
		if (!_impl || !_impl->bakeFinishedPending)
			return false;
		_impl->bakeFinishedPending = false;
		return true;
	}

	bool DistantNanitePass::TriggerBackgroundBake(bool a_force) noexcept
	{
		if (!_impl)
			return false;
		auto* active = GetActiveExteriorWorldSpace();
		std::uint32_t targetId = 0x0000003Cu;  // Commonwealth default
		if (active) {
			auto* parent = active->GetParentWorld(RE::TESWorldSpace::PARENT_USE_FLAG::kLOD);
			targetId = (parent ? parent : active)->GetFormID();
		}
		return _impl->LaunchBackgroundBaker(targetId, a_force);
	}

	DistantNaniteStats DistantNanitePass::GetStats() const noexcept
	{
		DistantNaniteStats s{};
		if (!_impl)
			return s;
		s.loaded = (_impl->loadedWorldFormId != 0u);
		s.activeThisFrame = _impl->activeThisFrame;
		s.childSkylineActive = _impl->childSkylineActive;
		s.vanillaLodSuppressed = _impl->vanillaSuppressed;
		s.autoBakeRunning = (_impl->activeBakeJob && !_impl->activeBakeJob->finished.load(std::memory_order_acquire));
		s.usedGenericFallback = _impl->usedGenericFallback;
		s.bakerPresent = true;
		s.worldFormId = _impl->loadedWorldFormId;
		s.worldEdid = _impl->loadedWorldEdid;
		s.loadedFileName = _impl->loadedSnanFileName;
		s.meshCount = _impl->header.meshCount;
		s.clusterCount = _impl->header.clusterCount;
		s.instanceCount = _impl->header.instanceCount;
		s.loadedCellsMasked = _impl->maskedCellCount;
		s.shadowDraws = _impl->shadowDrawsFrame;
		s.totalShadowDraws = _impl->totalShadowDraws;
		s.giInjectionsTotal = _impl->giInjectionsTotal;
		s.cubemapProxyRendersTotal = _impl->cubemapProxyRendersTotal;
		s.gpuVramMiB = static_cast<double>(_impl->residentVramBytes) / (1024.0 * 1024.0);
		s.d3d12Active = _impl->d3d12ActiveThisFrame;
		const double nearRevZMiB = _impl->nearRevZShared ?
		                               (static_cast<double>(_impl->nearRevZSharedW) * _impl->nearRevZSharedH * 4.0) / (1024.0 * 1024.0) :
		                               0.0;
		s.d3d12ExtraVramMiB = _impl->d3d12Vis.GetExtraVramMiB() + nearRevZMiB;
		return s;
	}

	bool DistantNanitePass::TryGetLoadedSnanInfo(SnanRayTracingInfo& a_out) const noexcept
	{
		if (!_impl || _impl->loadedWorldFormId == 0u || _impl->loadedSnanFilePath.empty()) {
			return false;
		}
		a_out.snanFilePath = _impl->loadedSnanFilePath;
		a_out.worldFormId = _impl->loadedWorldFormId;
		a_out.activeThisFrame = _impl->activeThisFrame;
		a_out.worldOffset = _impl->worldOffset;
		a_out.loadedCellMask = _impl->cellMask;
		return true;
	}
}
