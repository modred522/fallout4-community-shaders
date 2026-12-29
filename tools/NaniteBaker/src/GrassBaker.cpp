#include "GrassBaker.h"
#include "NifBgsmLoader.h"
#include "Render/Scene/NaniteFormat.h"

#include "lz4.h"
#include "meshoptimizer.h"

#include <DirectXPackedVector.h>
#include <DirectXTex.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <unordered_map>
#include <vector>

namespace cs::baker
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		std::string ToLowerAscii(std::string_view a_s)
		{
			std::string out(a_s);
			for (char& c : out) {
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			}
			return out;
		}

		float SrgbToLinear(float a_c)
		{
			const float c = std::clamp(a_c, 0.0f, 1.0f);
			return (c <= 0.04045f) ? (c / 12.92f) : std::pow((c + 0.055f) / 1.055f, 2.4f);
		}

		bool IsNonFoliageGroundClutter(const GrassFormRecord& a_gr)
		{
			if (a_gr.density == 0u || a_gr.modelPath.empty()) {
				return true;
			}
			// Exclude strictly underwater kelp/seaweed (GRASS_WATER_STATE >= 2).
			if (a_gr.underwaterState >= 2) {
				return true;
			}
			const std::string p = ToLowerAscii(a_gr.modelPath) + " " + ToLowerAscii(a_gr.edid);
			static constexpr std::array<const char*, 21> kSkip = {
				"rubble",
				"debris",
				"trash",
				"paper",
				"brick",
				"kelp",
				"barnacle",
				"coral",
				"shell",
				"stone",
				"rockgrass",
				"pebble",
				"gravel",
				"asphalt",
				"cracked",
				"mud",
				"bark",
				"twig",
				"branch",
				"bone",
				"skull",
			};
			for (const char* kw : kSkip) {
				if (p.find(kw) != std::string::npos) {
					return true;
				}
			}
			return false;
		}

		std::uint32_t PackHalf2(float a_u, float a_v)
		{
			const auto hu = DirectX::PackedVector::XMConvertFloatToHalf(std::clamp(a_u, -64.0f, 64.0f));
			const auto hv = DirectX::PackedVector::XMConvertFloatToHalf(std::clamp(a_v, -64.0f, 64.0f));
			return static_cast<std::uint32_t>(hu) | (static_cast<std::uint32_t>(hv) << 16);
		}

		std::uint32_t PackNormalAndTip(const float a_n[3], float a_tipWeight, float a_ao)
		{
			float nx = a_n[0], ny = a_n[1], nz = a_n[2];
			const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
			if (len > 1e-5f) {
				nx /= len;
				ny /= len;
				nz /= len;
			} else {
				nx = 0.0f;
				ny = 0.0f;
				nz = 1.0f;
			}
			const float l1 = std::abs(nx) + std::abs(ny) + std::abs(nz);
			float ox = nx / std::max(l1, 1e-5f);
			float oy = ny / std::max(l1, 1e-5f);
			if (nz < 0.0f) {
				const float tx = (1.0f - std::abs(oy)) * (ox >= 0.0f ? 1.0f : -1.0f);
				const float ty = (1.0f - std::abs(ox)) * (oy >= 0.0f ? 1.0f : -1.0f);
				ox = tx;
				oy = ty;
			}
			const auto ix = static_cast<std::uint8_t>(static_cast<std::int8_t>(std::clamp(std::round(ox * 127.0f), -127.0f, 127.0f)));
			const auto iy = static_cast<std::uint8_t>(static_cast<std::int8_t>(std::clamp(std::round(oy * 127.0f), -127.0f, 127.0f)));
			const auto tip = static_cast<std::uint8_t>(std::clamp(std::round(a_tipWeight * 255.0f), 0.0f, 255.0f));
			const auto ao = static_cast<std::uint8_t>(std::clamp(std::round(a_ao * 255.0f), 0.0f, 255.0f));
			return static_cast<std::uint32_t>(ix) |
			       (static_cast<std::uint32_t>(iy) << 8) |
			       (static_cast<std::uint32_t>(tip) << 16) |
			       (static_cast<std::uint32_t>(ao) << 24);
		}

		float LinearToSrgb(float a_lin)
		{
			const float c = std::clamp(a_lin, 0.0f, 1.0f);
			return (c <= 0.0031308f) ? (c * 12.92f) : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
		}

		std::size_t CalcBc16RectBytes(std::uint32_t a_w, std::uint32_t a_h, std::uint32_t& a_outMips)
		{
			std::size_t total = 0;
			std::uint32_t w = a_w;
			std::uint32_t h = a_h;
			std::uint32_t mips = 0;
			while (true) {
				const std::uint32_t bx = std::max(1u, (w + 3u) / 4u);
				const std::uint32_t by = std::max(1u, (h + 3u) / 4u);
				total += static_cast<std::size_t>(bx) * by * 16u;
				++mips;
				if (w <= 1u && h <= 1u) {
					break;
				}
				w = std::max(1u, w >> 1u);
				h = std::max(1u, h >> 1u);
			}
			a_outMips = mips;
			return total;
		}

		std::size_t CalcBc16SliceBytes(std::uint32_t a_size, std::uint32_t& a_outMips)
		{
			return CalcBc16RectBytes(a_size, a_size, a_outMips);
		}

		bool ExtractDiffuseFromBgsm(const VirtualFileSystem& a_vfs, const std::string& a_bgsmPath, std::string& a_outDiff)
		{
			a_outDiff.clear();
			std::vector<std::uint8_t> raw;
			if (!a_vfs.ReadFile(a_bgsmPath, raw) || raw.size() < 72 || std::memcmp(raw.data(), "BGSM", 4) != 0) {
				return false;
			}
			// Exact BGSM v2 header before diffuse string: 4+4+4+8+8+4+1+4+4+1+1+1+1+1+1+1+1+1+1+1+1+4+1+4+1 = 63 bytes.
			constexpr std::size_t kDiffStrOffset = 63u;
			if (kDiffStrOffset + 4u > raw.size()) {
				return false;
			}
			std::uint32_t len = 0;
			std::memcpy(&len, raw.data() + kDiffStrOffset, 4);
			if (len == 0 || len > 1024u || kDiffStrOffset + 4u + len > raw.size()) {
				return false;
			}
			std::string s(reinterpret_cast<const char*>(raw.data() + kDiffStrOffset + 4u), len);
			while (!s.empty() && s.back() == '\0') {
				s.pop_back();
			}
			if (s.empty()) {
				return false;
			}
			a_outDiff = VirtualFileSystem::NormalizeAssetPath(s, "textures");
			return !a_outDiff.empty();
		}

		struct LtexPbrMean
		{
			float rgb[3]{ 0.14f, 0.13f, 0.10f };  // linear RGB matching DFPrepass
			float roughness = 0.88f;
			bool valid = false;
		};

		bool SampleTextureLinearMean(const VirtualFileSystem& a_vfs, const std::string& a_texPath, float a_outRgb[3])
		{
			if (a_texPath.empty()) {
				return false;
			}
			DecodedTextureMipChain chain;
			if (!a_vfs.ReadTextureDDS(a_texPath, 128u, chain) || chain.ddsBytes.empty()) {
				return false;
			}
			DirectX::TexMetadata meta{};
			DirectX::ScratchImage img;
			if (FAILED(DirectX::LoadFromDDSMemory(
					chain.ddsBytes.data(), chain.ddsBytes.size(), DirectX::DDS_FLAGS_NONE, &meta, img))) {
				return false;
			}
			img.OverrideFormat(DirectX::MakeSRGB(meta.format));
			const std::size_t pickMip = (meta.mipLevels > 1) ? (meta.mipLevels - 1) : 0;
			const DirectX::Image* im = img.GetImage(pickMip, 0, 0);
			if (!im) {
				im = img.GetImage(0, 0, 0);
			}
			if (!im) {
				return false;
			}
			DirectX::ScratchImage one;
			if (FAILED(one.InitializeFromImage(*im))) {
				return false;
			}
			DirectX::ScratchImage rgba;
			HRESULT hr = DirectX::IsCompressed(im->format) ?
			                 DirectX::Decompress(one.GetImages(), 1, one.GetMetadata(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, rgba) :
			                 DirectX::Convert(one.GetImages(), 1, one.GetMetadata(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DirectX::TEX_FILTER_DEFAULT, 0.5f, rgba);
			if (FAILED(hr) || !rgba.GetImage(0, 0, 0)) {
				return false;
			}
			const DirectX::Image* rim = rgba.GetImage(0, 0, 0);
			double sr = 0, sg = 0, sb = 0;
			std::size_t cnt = 0;
			for (std::size_t y = 0; y < rim->height; ++y) {
				const std::uint8_t* row = rim->pixels + y * rim->rowPitch;
				for (std::size_t x = 0; x < rim->width; ++x) {
					sr += SrgbToLinear(row[x * 4 + 0] / 255.0f);
					sg += SrgbToLinear(row[x * 4 + 1] / 255.0f);
					sb += SrgbToLinear(row[x * 4 + 2] / 255.0f);
					++cnt;
				}
			}
			if (cnt == 0) {
				return false;
			}
			a_outRgb[0] = static_cast<float>(sr / cnt);
			a_outRgb[1] = static_cast<float>(sg / cnt);
			a_outRgb[2] = static_cast<float>(sb / cnt);
			return true;
		}

		void PreserveGrassAlphaMipCoverage(DirectX::ScratchImage& a_mipped, float a_alphaRef)
		{
			const std::size_t mipCount = a_mipped.GetMetadata().mipLevels;
			const DirectX::Image* mip0 = a_mipped.GetImage(0, 0, 0);
			if (!mip0 || mipCount <= 1) {
				return;
			}
			const float refByte = std::clamp(a_alphaRef, 0.05f, 0.90f) * 255.0f;
			auto measureCov = [&](const DirectX::Image* a_im, float a_scale) -> float {
				std::size_t pass = 0;
				const std::size_t total = a_im->width * a_im->height;
				if (total == 0) {
					return 0.0f;
				}
				for (std::size_t y = 0; y < a_im->height; ++y) {
					const std::uint8_t* row = a_im->pixels + y * a_im->rowPitch;
					for (std::size_t x = 0; x < a_im->width; ++x) {
						if (static_cast<float>(row[x * 4 + 3]) * a_scale >= refByte) {
							++pass;
						}
					}
				}
				return static_cast<float>(pass) / static_cast<float>(total);
			};

			const float targetCov = measureCov(mip0, 1.0f);
			if (targetCov <= 0.01f || targetCov >= 0.99f) {
				return;
			}
			for (std::size_t m = 1; m < mipCount; ++m) {
				const DirectX::Image* im = a_mipped.GetImage(m, 0, 0);
				if (!im) {
					continue;
				}
				float lo = 0.5f;
				float hi = 4.0f;
				for (int iter = 0; iter < 8; ++iter) {
					const float mid = 0.5f * (lo + hi);
					if (measureCov(im, mid) < targetCov) {
						lo = mid;
					} else {
						hi = mid;
					}
				}
				const float scale = 0.5f * (lo + hi);
				for (std::size_t y = 0; y < im->height; ++y) {
					std::uint8_t* row = im->pixels + y * im->rowPitch;
					for (std::size_t x = 0; x < im->width; ++x) {
						const float a = std::clamp(std::round(static_cast<float>(row[x * 4 + 3]) * scale), 0.0f, 255.0f);
						row[x * 4 + 3] = static_cast<std::uint8_t>(a);
					}
				}
			}
		}

		bool SampleOrmRoughnessMean(const VirtualFileSystem& a_vfs, const std::string& a_diffPath, float& a_outRoughness)
		{
			if (a_diffPath.size() < 7) {
				return false;
			}
			std::string ormPath = a_diffPath;
			const std::string low = ToLowerAscii(ormPath);
			if (low.ends_with("_d.dds")) {
				ormPath.resize(ormPath.size() - 6);
				ormPath += "_orm.dds";
			} else {
				return false;
			}
			// Match CS PBR.hlsli contract: default L1/L2 "orm" packing is R=Roughness, G=Metallic, B=AO.
			// Only "gltf_orm" or "mro" sidecar JSON overrides move Roughness to G.
			int roughChannel = 0;
			if (ormPath.size() > 13 && ToLowerAscii(ormPath).starts_with("textures\\")) {
				std::string jsonPath = "pbrmaterials\\" + ormPath.substr(9, ormPath.size() - 13) + ".json";
				std::vector<std::uint8_t> jraw;
				if (a_vfs.ReadFile(jsonPath, jraw) && !jraw.empty()) {
					const std::string js = ToLowerAscii(std::string_view(reinterpret_cast<const char*>(jraw.data()), jraw.size()));
					if (js.find("gltf_orm") != std::string::npos || js.find("\"mro\"") != std::string::npos) {
						roughChannel = 1;
					}
				}
			}
			DecodedTextureMipChain chain;
			if (!a_vfs.ReadTextureDDS(ormPath, 128u, chain) || chain.ddsBytes.empty()) {
				return false;
			}
			DirectX::TexMetadata meta{};
			DirectX::ScratchImage img;
			if (FAILED(DirectX::LoadFromDDSMemory(
					chain.ddsBytes.data(), chain.ddsBytes.size(), DirectX::DDS_FLAGS_NONE, &meta, img))) {
				return false;
			}
			const std::size_t pickMip = (meta.mipLevels > 1) ? (meta.mipLevels - 1) : 0;
			const DirectX::Image* im = img.GetImage(pickMip, 0, 0);
			if (!im) {
				im = img.GetImage(0, 0, 0);
			}
			if (!im) {
				return false;
			}
			DirectX::ScratchImage one;
			if (FAILED(one.InitializeFromImage(*im))) {
				return false;
			}
			DirectX::ScratchImage rgba;
			HRESULT hr = DirectX::IsCompressed(im->format) ?
			                 DirectX::Decompress(one.GetImages(), 1, one.GetMetadata(), DXGI_FORMAT_R8G8B8A8_UNORM, rgba) :
			                 DirectX::Convert(one.GetImages(), 1, one.GetMetadata(), DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, 0.5f, rgba);
			if (FAILED(hr) || !rgba.GetImage(0, 0, 0)) {
				return false;
			}
			const DirectX::Image* rim = rgba.GetImage(0, 0, 0);
			double sr = 0.0;
			std::size_t cnt = 0;
			for (std::size_t y = 0; y < rim->height; ++y) {
				const std::uint8_t* row = rim->pixels + y * rim->rowPitch;
				for (std::size_t x = 0; x < rim->width; ++x) {
					sr += static_cast<double>(row[x * 4 + roughChannel]) / 255.0;
					++cnt;
				}
			}
			if (cnt == 0) {
				return false;
			}
			a_outRoughness = std::clamp(static_cast<float>(sr / cnt), 0.55f, 0.96f);
			return true;
		}

		bool DecodeTextureTopMipRgbaSrgb(const VirtualFileSystem& a_vfs, const std::string& a_texPath, std::uint32_t a_maxDim, DirectX::ScratchImage& a_outRgba)
		{
			if (a_texPath.empty()) {
				return false;
			}
			DecodedTextureMipChain chain;
			if (!a_vfs.ReadTextureDDS(a_texPath, a_maxDim, chain) || chain.ddsBytes.empty()) {
				return false;
			}
			DirectX::TexMetadata meta{};
			DirectX::ScratchImage img;
			if (FAILED(DirectX::LoadFromDDSMemory(
					chain.ddsBytes.data(), chain.ddsBytes.size(), DirectX::DDS_FLAGS_NONE, &meta, img))) {
				return false;
			}
			img.OverrideFormat(DirectX::MakeSRGB(meta.format));
			const DirectX::Image* topMip = img.GetImage(0, 0, 0);
			if (!topMip) {
				return false;
			}
			DirectX::ScratchImage topOnly;
			if (FAILED(topOnly.InitializeFromImage(*topMip))) {
				return false;
			}
			HRESULT hr = E_FAIL;
			if (DirectX::IsCompressed(topMip->format)) {
				hr = DirectX::Decompress(topOnly.GetImages(), 1, topOnly.GetMetadata(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, a_outRgba);
			} else if (topMip->format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || topMip->format == DXGI_FORMAT_R8G8B8A8_UNORM) {
				hr = a_outRgba.InitializeFromImage(*topMip);
				if (SUCCEEDED(hr)) {
					a_outRgba.OverrideFormat(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
				}
			} else {
				hr = DirectX::Convert(
					topOnly.GetImages(), 1, topOnly.GetMetadata(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DirectX::TEX_FILTER_DEFAULT, 0.5f, a_outRgba);
			}
			return SUCCEEDED(hr) && a_outRgba.GetImage(0, 0, 0) != nullptr;
		}

		// Compresses a 256x256 RGBA8_UNORM_SRGB grass card into coverage-preserved BC3_UNORM_SRGB mip chain.
		// Rejects non-foliage solid opaque rock/mud textures (opaqueFrac > 0.78) or pitch-black dead bark/twigs (luma < 0.024).
		bool CompressGrassCardToBc3(
			const DirectX::ScratchImage& a_rgba,
			std::uint32_t a_size,
			float a_alphaRef,
			std::uint8_t* a_dstSlice,
			std::size_t a_expectedBytes,
			float a_outAvgLinear[3],
			bool a_rejectOpaqueSolid)
		{
			const DirectX::Image* im0 = a_rgba.GetImage(0, 0, 0);
			if (!im0) {
				return false;
			}
			double sr = 0, sg = 0, sb = 0, sw = 0;
			std::size_t opaqueCnt = 0;
			const std::size_t totalPx = im0->width * im0->height;
			for (std::size_t y = 0; y < im0->height; ++y) {
				const std::uint8_t* row = im0->pixels + y * im0->rowPitch;
				for (std::size_t x = 0; x < im0->width; ++x) {
					const float a = static_cast<float>(row[x * 4 + 3]) / 255.0f;
					if (a >= 0.50f) {
						++opaqueCnt;
					}
					if (a >= 0.25f) {
						sr += SrgbToLinear(row[x * 4 + 0] / 255.0f) * a;
						sg += SrgbToLinear(row[x * 4 + 1] / 255.0f) * a;
						sb += SrgbToLinear(row[x * 4 + 2] / 255.0f) * a;
						sw += a;
					}
				}
			}
			const float opaqueFrac = (totalPx > 0) ? (static_cast<float>(opaqueCnt) / static_cast<float>(totalPx)) : 0.0f;
			if (sw <= 1e-3 || opaqueFrac < 0.015f) {
				return false;
			}
			if (a_rejectOpaqueSolid && opaqueFrac > 0.72f) {
				return false;
			}
			a_outAvgLinear[0] = static_cast<float>(sr / sw);
			a_outAvgLinear[1] = static_cast<float>(sg / sw);
			a_outAvgLinear[2] = static_cast<float>(sb / sw);
			const float avgLuma = 0.2126f * a_outAvgLinear[0] + 0.7152f * a_outAvgLinear[1] + 0.0722f * a_outAvgLinear[2];
			if (avgLuma < 0.024f) {
				return false;
			}

			std::uint32_t expectedMips = 0;
			CalcBc16SliceBytes(a_size, expectedMips);

			DirectX::ScratchImage resized;
			const DirectX::ScratchImage* baseForMips = &a_rgba;
			if (im0->width != a_size || im0->height != a_size) {
				if (FAILED(DirectX::Resize(
						a_rgba.GetImages(), 1, a_rgba.GetMetadata(), a_size, a_size, DirectX::TEX_FILTER_LINEAR | DirectX::TEX_FILTER_FORCE_NON_WIC, resized))) {
					return false;
				}
				baseForMips = &resized;
			}

			DirectX::ScratchImage mipped;
			if (FAILED(DirectX::GenerateMipMaps(
					baseForMips->GetImages(), 1, baseForMips->GetMetadata(), DirectX::TEX_FILTER_BOX, expectedMips, mipped))) {
				return false;
			}
			PreserveGrassAlphaMipCoverage(mipped, a_alphaRef);

			DirectX::ScratchImage compressed;
			if (FAILED(DirectX::Compress(
					mipped.GetImages(),
					mipped.GetImageCount(),
					mipped.GetMetadata(),
					DXGI_FORMAT_BC3_UNORM_SRGB,
					DirectX::TEX_COMPRESS_DEFAULT,
					0.5f,
					compressed))) {
				return false;
			}

			std::size_t off = 0;
			const std::size_t mips = compressed.GetMetadata().mipLevels;
			for (std::size_t m = 0; m < mips; ++m) {
				const DirectX::Image* im = compressed.GetImage(m, 0, 0);
				if (!im || off + im->slicePitch > a_expectedBytes) {
					return false;
				}
				std::memcpy(a_dstSlice + off, im->pixels, im->slicePitch);
				off += im->slicePitch;
			}
			return off == a_expectedBytes;
		}

		// Exact 2x2-supersampled orthographic 3D-mesh-to-card impostor rasterizer for high-poly mod grass NIFs.
		// Captures the real 3D arching blade silhouette, multi-sprite UVs, and vertex color gradients into a single
		// clean 256x256 card (eliminating floating multi-sprite sheet walls and sub-pixel blade vanishing).
		bool Bake3DGrassImpostorSlice(
			const VirtualFileSystem& a_vfs,
			const std::string& a_texPath,
			const std::vector<MeshVertex>& a_verts,
			const std::vector<std::uint32_t>& a_indices,
			const float a_bmin[3],
			const float a_bmax[3],
			bool a_alphaTest,
			float a_alphaRef,
			std::uint32_t a_size,
			std::uint8_t* a_dstSlice,
			std::size_t a_expectedBytes,
			float a_outAvgLinear[3])
		{
			DirectX::ScratchImage srcRgba;
			if (!DecodeTextureTopMipRgbaSrgb(a_vfs, a_texPath, 512u, srcRgba)) {
				return false;
			}
			const DirectX::Image* srcIm = srcRgba.GetImage(0, 0, 0);
			if (!srcIm || srcIm->width == 0 || srcIm->height == 0) {
				return false;
			}

			const float cx = 0.5f * (a_bmin[0] + a_bmax[0]);
			const float cy = 0.5f * (a_bmin[1] + a_bmax[1]);
			const float spanX = std::max(10.0f, a_bmax[0] - a_bmin[0]);
			const float spanY = std::max(10.0f, a_bmax[1] - a_bmin[1]);
			const float widthU = std::max(spanX, spanY);
			const float heightU = std::max(10.0f, a_bmax[2] - a_bmin[2]);
			const float halfW = widthU * 0.52f;
			const float invH = 1.0f / (heightU * 1.04f);

			const std::uint32_t ss = a_size * 2u;  // 512x512 2x2 supersampled
			std::vector<std::uint8_t> buf(static_cast<std::size_t>(ss) * ss * 4u, 0u);
			std::vector<float> zbuf(static_cast<std::size_t>(ss) * ss, -1.0e30f);

			const float effAlphaRef = a_alphaTest ? std::clamp(a_alphaRef * 0.85f, 0.15f, 0.55f) : 0.0f;
			const int sw = static_cast<int>(srcIm->width);
			const int sh = static_cast<int>(srcIm->height);

			auto rasterizeView = [&](bool a_swapXY) {
				for (std::size_t ti = 0; ti + 2 < a_indices.size(); ti += 3) {
					const std::uint32_t i0 = a_indices[ti + 0];
					const std::uint32_t i1 = a_indices[ti + 1];
					const std::uint32_t i2 = a_indices[ti + 2];
					if (i0 >= a_verts.size() || i1 >= a_verts.size() || i2 >= a_verts.size()) {
						continue;
					}
					const MeshVertex* vs[3]{ &a_verts[i0], &a_verts[i1], &a_verts[i2] };
					float sx[3], sy[3], sz[3];
					for (int k = 0; k < 3; ++k) {
						const float horiz = a_swapXY ? (vs[k]->pos[1] - cy) : (vs[k]->pos[0] - cx);
						const float depth = a_swapXY ? (vs[k]->pos[0] - cx) : (vs[k]->pos[1] - cy);
						sx[k] = ((horiz / halfW) * 0.5f + 0.5f) * static_cast<float>(ss - 1);
						sy[k] = (1.0f - (vs[k]->pos[2] - a_bmin[2]) * invH) * static_cast<float>(ss - 1);
						sz[k] = depth;
					}
					const float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sy[1] - sy[0]) * (sx[2] - sx[0]);
					if (std::abs(area) < 0.05f) {
						continue;
					}
					const float invArea = 1.0f / area;
					const int minX = std::max(0, static_cast<int>(std::floor(std::min({ sx[0], sx[1], sx[2] }))));
					const int maxX = std::min(static_cast<int>(ss) - 1, static_cast<int>(std::ceil(std::max({ sx[0], sx[1], sx[2] }))));
					const int minY = std::max(0, static_cast<int>(std::floor(std::min({ sy[0], sy[1], sy[2] }))));
					const int maxY = std::min(static_cast<int>(ss) - 1, static_cast<int>(std::ceil(std::max({ sy[0], sy[1], sy[2] }))));

					for (int py = minY; py <= maxY; ++py) {
						const float fy = static_cast<float>(py) + 0.5f;
						for (int px = minX; px <= maxX; ++px) {
							const float fx = static_cast<float>(px) + 0.5f;
							const float w0 = ((sx[1] - fx) * (sy[2] - fy) - (sy[1] - fy) * (sx[2] - fx)) * invArea;
							const float w1 = ((sx[2] - fx) * (sy[0] - fy) - (sy[2] - fy) * (sx[0] - fx)) * invArea;
							const float w2 = 1.0f - w0 - w1;
							if (w0 < -1e-4f || w1 < -1e-4f || w2 < -1e-4f) {
								continue;
							}
							const float z = w0 * sz[0] + w1 * sz[1] + w2 * sz[2];
							const std::size_t pidx = static_cast<std::size_t>(py) * ss + static_cast<std::size_t>(px);
							if (z <= zbuf[pidx]) {
								continue;
							}
							float u = w0 * vs[0]->uv[0] + w1 * vs[1]->uv[0] + w2 * vs[2]->uv[0];
							float v = w0 * vs[0]->uv[1] + w1 * vs[1]->uv[1] + w2 * vs[2]->uv[1];
							u -= std::floor(u);
							v -= std::floor(v);
							const int tx = std::clamp(static_cast<int>(u * static_cast<float>(sw)), 0, sw - 1);
							const int ty = std::clamp(static_cast<int>(v * static_cast<float>(sh)), 0, sh - 1);
							const std::uint8_t* sp = srcIm->pixels + static_cast<std::size_t>(ty) * srcIm->rowPitch + static_cast<std::size_t>(tx) * 4u;
							const float texA = a_alphaTest ? (static_cast<float>(sp[3]) / 255.0f) : 1.0f;
							if (texA < effAlphaRef) {
								continue;
							}
							zbuf[pidx] = z;
							// Decouple grayscale NIF vertex AO (just like DFPrepass FO4Foliage::ShouldDecoupleCanopyAO)
							// so impostors preserve chromatic tint without baking double-AO black roots into albedo!
							const float vcR = (w0 * vs[0]->color[0] + w1 * vs[1]->color[0] + w2 * vs[2]->color[0]) / 255.0f;
							const float vcG = (w0 * vs[0]->color[1] + w1 * vs[1]->color[1] + w2 * vs[2]->color[1]) / 255.0f;
							const float vcB = (w0 * vs[0]->color[2] + w1 * vs[1]->color[2] + w2 * vs[2]->color[2]) / 255.0f;
							const float vcMax = std::max({ vcR, vcG, vcB, 0.20f });
							const float cr = std::clamp(vcR / vcMax, 0.55f, 1.0f);
							const float cg = std::clamp(vcG / vcMax, 0.55f, 1.0f);
							const float cb = std::clamp(vcB / vcMax, 0.55f, 1.0f);
							const float lr = SrgbToLinear(sp[0] / 255.0f) * SrgbToLinear(cr);
							const float lg = SrgbToLinear(sp[1] / 255.0f) * SrgbToLinear(cg);
							const float lb = SrgbToLinear(sp[2] / 255.0f) * SrgbToLinear(cb);
							std::uint8_t* dp = &buf[pidx * 4u];
							dp[0] = static_cast<std::uint8_t>(std::clamp(std::round(LinearToSrgb(lr) * 255.0f), 0.0f, 255.0f));
							dp[1] = static_cast<std::uint8_t>(std::clamp(std::round(LinearToSrgb(lg) * 255.0f), 0.0f, 255.0f));
							dp[2] = static_cast<std::uint8_t>(std::clamp(std::round(LinearToSrgb(lb) * 255.0f), 0.0f, 255.0f));
							dp[3] = 255u;
						}
					}
				}
			};

			rasterizeView(false);
			// If 0-deg view had very sparse coverage (e.g. flat fan aligned along Y), also try 90-deg view.
			std::size_t hits = 0;
			for (std::size_t i = 0; i < static_cast<std::size_t>(ss) * ss; ++i) {
				if (buf[i * 4u + 3u] > 0u) {
					++hits;
				}
			}
			if (hits < static_cast<std::size_t>(ss) * ss / 25u) {
				rasterizeView(true);
			}

			// 2x2 downsample to a_size x a_size (linear RGB average of covered subpixels + crisp anti-aliased alpha).
			DirectX::ScratchImage cardImg;
			if (FAILED(cardImg.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, a_size, a_size, 1, 1))) {
				return false;
			}
			const DirectX::Image* cim = cardImg.GetImage(0, 0, 0);
			std::vector<std::uint8_t> valid(static_cast<std::size_t>(a_size) * a_size, 0u);
			for (std::uint32_t y = 0; y < a_size; ++y) {
				std::uint8_t* row = cim->pixels + y * cim->rowPitch;
				for (std::uint32_t x = 0; x < a_size; ++x) {
					float lr = 0.0f, lg = 0.0f, lb = 0.0f;
					int cov = 0;
					for (std::uint32_t dy = 0; dy < 2u; ++dy) {
						for (std::uint32_t dx = 0; dx < 2u; ++dx) {
							const std::uint8_t* sp = &buf[(static_cast<std::size_t>(y * 2u + dy) * ss + (x * 2u + dx)) * 4u];
							if (sp[3] > 0u) {
								lr += SrgbToLinear(sp[0] / 255.0f);
								lg += SrgbToLinear(sp[1] / 255.0f);
								lb += SrgbToLinear(sp[2] / 255.0f);
								++cov;
							}
						}
					}
					if (cov > 0) {
						row[x * 4 + 0] = static_cast<std::uint8_t>(std::clamp(std::round(LinearToSrgb(lr / cov) * 255.0f), 0.0f, 255.0f));
						row[x * 4 + 1] = static_cast<std::uint8_t>(std::clamp(std::round(LinearToSrgb(lg / cov) * 255.0f), 0.0f, 255.0f));
						row[x * 4 + 2] = static_cast<std::uint8_t>(std::clamp(std::round(LinearToSrgb(lb / cov) * 255.0f), 0.0f, 255.0f));
						row[x * 4 + 3] = static_cast<std::uint8_t>(cov * 64 - (cov == 4 ? 1 : 0));
						valid[static_cast<std::size_t>(y) * a_size + x] = 1u;
					} else {
						row[x * 4 + 0] = 0u;
						row[x * 4 + 1] = 0u;
						row[x * 4 + 2] = 0u;
						row[x * 4 + 3] = 0u;
					}
				}
			}

			// 6-pass RGB edge dilation into transparent pixels (eliminates dark borders in bilinear/mip filtering!).
			std::vector<std::uint8_t> nextValid = valid;
			for (int pass = 0; pass < 6; ++pass) {
				bool changed = false;
				for (std::uint32_t y = 0; y < a_size; ++y) {
					for (std::uint32_t x = 0; x < a_size; ++x) {
						const std::size_t idx = static_cast<std::size_t>(y) * a_size + x;
						if (valid[idx]) {
							continue;
						}
						std::uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
						static constexpr int kDx[4]{ -1, 1, 0, 0 };
						static constexpr int kDy[4]{ 0, 0, -1, 1 };
						for (int d = 0; d < 4; ++d) {
							const int nx = static_cast<int>(x) + kDx[d];
							const int ny = static_cast<int>(y) + kDy[d];
							if (nx >= 0 && nx < static_cast<int>(a_size) && ny >= 0 && ny < static_cast<int>(a_size)) {
								if (valid[static_cast<std::size_t>(ny) * a_size + static_cast<std::size_t>(nx)]) {
									const std::uint8_t* np = cim->pixels + ny * cim->rowPitch + nx * 4;
									sr += np[0];
									sg += np[1];
									sb += np[2];
									++cnt;
								}
							}
						}
						if (cnt > 0) {
							std::uint8_t* dp = cim->pixels + y * cim->rowPitch + x * 4;
							dp[0] = static_cast<std::uint8_t>(sr / cnt);
							dp[1] = static_cast<std::uint8_t>(sg / cnt);
							dp[2] = static_cast<std::uint8_t>(sb / cnt);
							nextValid[idx] = 1u;
							changed = true;
						}
					}
				}
				valid.swap(nextValid);
				if (!changed) {
					break;
				}
			}

			return CompressGrassCardToBc3(cardImg, a_size, 0.25f, a_dstSlice, a_expectedBytes, a_outAvgLinear, /*a_rejectOpaqueSolid=*/true);
		}

		bool BakeGrassTextureSlice(
			const VirtualFileSystem& a_vfs,
			const std::string& a_texPath,
			std::uint32_t a_size,
			float a_alphaRef,
			std::uint8_t* a_dstSlice,
			std::size_t a_expectedBytes,
			float a_outAvgLinear[3])
		{
			DirectX::ScratchImage rgba;
			if (!DecodeTextureTopMipRgbaSrgb(a_vfs, a_texPath, a_size, rgba)) {
				return false;
			}
			return CompressGrassCardToBc3(rgba, a_size, a_alphaRef, a_dstSlice, a_expectedBytes, a_outAvgLinear, /*a_rejectOpaqueSolid=*/true);
		}

		bool WriteCompressedSection(
			std::ofstream& a_ofs,
			const void* a_raw,
			std::size_t a_rawBytes,
			cs::nanite::SnanSection& a_outSec)
		{
			a_outSec.fileOffset = static_cast<std::uint64_t>(a_ofs.tellp());
			a_outSec.uncompressedBytes = static_cast<std::uint64_t>(a_rawBytes);
			if (a_rawBytes == 0) {
				a_outSec.compressedBytes = 0;
				return true;
			}
			const int maxDst = LZ4_compressBound(static_cast<int>(a_rawBytes));
			if (maxDst <= 0) {
				return false;
			}
			std::vector<char> comp(static_cast<std::size_t>(maxDst));
			const int compSz = LZ4_compress_default(
				static_cast<const char*>(a_raw),
				comp.data(),
				static_cast<int>(a_rawBytes),
				maxDst);
			if (compSz <= 0) {
				return false;
			}
			a_outSec.compressedBytes = static_cast<std::uint64_t>(compSz);
			a_ofs.write(comp.data(), compSz);
			return static_cast<bool>(a_ofs);
		}
	}

	bool BakeWorldToSgrs(
		const VirtualFileSystem& a_vfs,
		const WorldSceneData& a_scene,
		const GrassBakeOptions& a_options,
		const std::filesystem::path& a_outputSgrsPath,
		GrassBakeReport& a_outReport,
		std::string& a_error)
	{
		const auto tStart = Clock::now();
		a_outReport = {};

		if (a_scene.landCells.empty() || a_scene.grassForms.empty() || a_scene.landTextures.empty()) {
			a_error = "No LAND / LTEX / GRAS data available for worldspace.";
			return false;
		}

		// 1. Pre-resolve valid land grass species per LTEX and tally worldspace coverage to pick top <= 64 species.
		std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> ltexValidGrasses;
		for (const auto& [ltexId, lt] : a_scene.landTextures) {
			std::vector<std::uint32_t> valid;
			for (std::uint32_t gfid : lt.grassFormIds) {
				const auto git = a_scene.grassForms.find(gfid);
				if (git != a_scene.grassForms.end() && !IsNonFoliageGroundClutter(git->second)) {
					valid.push_back(gfid);
				}
			}
			if (!valid.empty()) {
				// Sort highest density first so dominant species win when an LTEX lists many grasses.
				std::sort(valid.begin(), valid.end(), [&](std::uint32_t a, std::uint32_t b) {
					return a_scene.grassForms.at(a).density > a_scene.grassForms.at(b).density;
				});
				ltexValidGrasses[ltexId] = std::move(valid);
			}
		}

		std::unordered_map<std::uint32_t, std::uint64_t> speciesVotes;
		std::int16_t minCX = 32767, minCY = 32767, maxCX = -32768, maxCY = -32768;
		for (const auto& [key, cell] : a_scene.landCells) {
			minCX = std::min(minCX, cell.cellX);
			minCY = std::min(minCY, cell.cellY);
			maxCX = std::max(maxCX, cell.cellX);
			maxCY = std::max(maxCY, cell.cellY);
			for (int i = 0; i < 64; ++i) {
				for (int slot = 0; slot < 2; ++slot) {
					const std::uint32_t tid = (slot == 0) ? cell.ltex0[i] : cell.ltex1[i];
					const std::uint8_t wt = (slot == 0) ? cell.weight0[i] : cell.weight1[i];
					if (tid == 0 || wt < 25u) {
						continue;
					}
					if (const auto it = ltexValidGrasses.find(tid); it != ltexValidGrasses.end()) {
						for (std::size_t k = 0; k < std::min<std::size_t>(it->second.size(), 2u); ++k) {
							speciesVotes[it->second[k]] += static_cast<std::uint64_t>(wt);
						}
					}
				}
			}
		}

		if (speciesVotes.empty() || minCX > maxCX || minCY > maxCY) {
			a_error = "No valid land grass coverage discovered in worldspace.";
			return false;
		}

		// Clamp bounding box to playable cell span (<= 112x112 cells -> <= 896x896 texels, ~9 MiB total maps).
		if (a_scene.minCellX < a_scene.maxCellX && a_scene.minCellY < a_scene.maxCellY) {
			minCX = std::max<std::int16_t>(minCX, static_cast<std::int16_t>(a_scene.minCellX - 4));
			minCY = std::max<std::int16_t>(minCY, static_cast<std::int16_t>(a_scene.minCellY - 4));
			maxCX = std::min<std::int16_t>(maxCX, static_cast<std::int16_t>(a_scene.maxCellX + 4));
			maxCY = std::min<std::int16_t>(maxCY, static_cast<std::int16_t>(a_scene.maxCellY + 4));
		}

		std::vector<std::pair<std::uint32_t, std::uint64_t>> rankedSpecies(speciesVotes.begin(), speciesVotes.end());
		std::sort(rankedSpecies.begin(), rankedSpecies.end(), [](const auto& a, const auto& b) { return a.second > b.second; });

		// 2. Load real GRAS NIF meshes:
		//    - Vanilla low-poly cross-cards (<= 28 tris): keep exact NIF vertices/UVs + coverage-preserved texture slice.
		//    - High-poly 3D blade-clump mod grasses (> 28 tris, e.g. photogrammetry/UE): software-rasterize the REAL 3D tuft
		//      mesh into a 2x2-supersampled 256x256 BC3_UNORM_SRGB side-profile impostor card and mount on a 3-plane
		//      60-deg radial star-clump (6 tris, 12 verts), preserving exact arching silhouettes & rejecting solid clutter.
		std::vector<cs::nanite::SgrsSpecies> speciesList;
		std::vector<cs::nanite::SgrsVertex> vertices;
		std::vector<std::uint32_t> indices;
		std::unordered_map<std::uint32_t, std::uint8_t> formToSpeciesIdx;

		std::uint32_t atlasMips = 0;
		const std::size_t sliceBytes = CalcBc16SliceBytes(a_options.atlasSize, atlasMips);
		std::vector<std::uint8_t> atlasPacked;
		atlasPacked.reserve(static_cast<std::size_t>(a_options.maxSpecies) * sliceBytes);
		std::vector<std::uint8_t> tmpSlice(sliceBytes);
		std::unordered_map<std::string, std::pair<std::uint16_t, std::array<float, 3>>> directTexCache;

		static constexpr float kGrassAttrWeights[5]{ 0.25f, 0.25f, 0.25f, 0.05f, 0.05f };

		for (const auto& [gfid, _] : rankedSpecies) {
			if (speciesList.size() >= a_options.maxSpecies) {
				break;
			}
			const auto& gf = a_scene.grassForms.at(gfid);
			LoadedNifMesh loaded{};
			if (!LoadFo4NifMesh(a_vfs, gf.modelPath, nullptr, /*a_hintFoliage=*/true, loaded) || loaded.subMeshes.empty()) {
				continue;
			}

			// Pick largest visible submesh (grass NIFs almost always have 1 single TriShape).
			std::size_t bestSub = 0;
			for (std::size_t si = 1; si < loaded.subMeshes.size(); ++si) {
				if (loaded.subMeshes[si].surfaceArea > loaded.subMeshes[bestSub].surfaceArea) {
					bestSub = si;
				}
			}
			const auto& sm = loaded.subMeshes[bestSub];
			if (sm.vertices.empty() || sm.indices.size() < 3u || sm.material.diffuseTex.empty()) {
				continue;
			}

			// Weld vertices before measuring bounds & simplifying/impostor-baking.
			std::vector<unsigned int> remap(sm.vertices.size());
			const std::size_t uniqueV = meshopt_generateVertexRemap(
				remap.data(), sm.indices.data(), sm.indices.size(), sm.vertices.data(), sm.vertices.size(), sizeof(MeshVertex));
			std::vector<MeshVertex> vBuf(uniqueV);
			std::vector<std::uint32_t> iBuf(sm.indices.size());
			meshopt_remapVertexBuffer(vBuf.data(), sm.vertices.data(), sm.vertices.size(), sizeof(MeshVertex), remap.data());
			meshopt_remapIndexBuffer(iBuf.data(), sm.indices.data(), sm.indices.size(), remap.data());

			float bmin[3]{ 1e30f, 1e30f, 1e30f };
			float bmax[3]{ -1e30f, -1e30f, -1e30f };
			for (const auto& v : vBuf) {
				for (int k = 0; k < 3; ++k) {
					bmin[k] = std::min(bmin[k], v.pos[k]);
					bmax[k] = std::max(bmax[k], v.pos[k]);
				}
			}
			const float cx = 0.5f * (bmin[0] + bmax[0]);
			const float cy = 0.5f * (bmin[1] + bmax[1]);
			const float widthU = std::max(14.0f, std::max(bmax[0] - bmin[0], bmax[1] - bmin[1]));
			const float heightU = bmax[2] - bmin[2];
			// Skip flat ground pebbles/rubble/fallen-leaf carpet decals (< 13 u = 18 cm) or broken mega-meshes.
			if (heightU < 13.0f || widthU > 450.0f || heightU > 350.0f) {
				continue;
			}

			const std::size_t origTris = iBuf.size() / 3u;
			const std::size_t maxIdx = static_cast<std::size_t>(a_options.maxSpeciesTris) * 3u;
			bool buildImpostor = false;
			if (iBuf.size() > maxIdx) {
				if (origTris <= 48u) {
					std::vector<float> attribs(uniqueV * 5u);
					for (std::size_t i = 0; i < uniqueV; ++i) {
						attribs[i * 5 + 0] = vBuf[i].normal[0];
						attribs[i * 5 + 1] = vBuf[i].normal[1];
						attribs[i * 5 + 2] = vBuf[i].normal[2];
						attribs[i * 5 + 3] = vBuf[i].uv[0];
						attribs[i * 5 + 4] = vBuf[i].uv[1];
					}
					std::vector<std::uint32_t> simp(iBuf.size());
					float err = 0.0f;
					const std::size_t newCnt = meshopt_simplifyWithAttributes(
						simp.data(), iBuf.data(), iBuf.size(),
						&vBuf[0].pos[0], vBuf.size(), sizeof(MeshVertex),
						attribs.data(), sizeof(float) * 5u, kGrassAttrWeights, 5u,
						nullptr, maxIdx, 0.25f, 0u, &err);
					if (newCnt >= 3u && newCnt <= maxIdx) {
						simp.resize(newCnt);
						iBuf = std::move(simp);
					} else {
						buildImpostor = true;
					}
				} else {
					buildImpostor = true;
				}
			}

			std::vector<MeshVertex> compactV;
			std::vector<std::uint32_t> compactI;
			std::uint16_t finalSlice = cs::nanite::kInvalidAtlasSlice;
			float avgLin[3]{ 0.16f, 0.22f, 0.08f };
			float cardWidthU = widthU;
			float cardHeightU = heightU;

			if (buildImpostor) {
				if (!Bake3DGrassImpostorSlice(
						a_vfs,
						sm.material.diffuseTex,
						vBuf,
						iBuf,
						bmin,
						bmax,
						sm.material.alphaTest,
						std::clamp(sm.material.alphaTestRef, 0.20f, 0.70f),
						a_options.atlasSize,
						tmpSlice.data(),
						sliceBytes,
						avgLin)) {
					continue;
				}
				finalSlice = static_cast<std::uint16_t>(atlasPacked.size() / sliceBytes);
				atlasPacked.insert(atlasPacked.end(), tmpSlice.begin(), tmpSlice.end());

				// Clean 3-plane 60-deg radial star-clump (6 tris, 12 verts) showing the exact 3D baked tuft silhouette.
				cardWidthU = std::clamp(widthU, 30.0f, 108.0f);
				cardHeightU = std::clamp(heightU, 18.0f, 52.0f);
				const float halfW = cardWidthU * 0.58f;
				static constexpr float kAngles[3]{ 0.0f, 1.04719755f, 2.09439510f };
				compactV.reserve(12);
				compactI.reserve(18);
				for (int p = 0; p < 3; ++p) {
					const float ca = std::cos(kAngles[p]);
					const float sa = std::sin(kAngles[p]);
					const float nx = -sa * 0.28f;
					const float ny = ca * 0.28f;
					const float nz = 0.9600f;
					const auto bIdx = static_cast<std::uint32_t>(compactV.size());
					MeshVertex qv[4]{};
					qv[0].pos[0] = cx - ca * halfW;
					qv[0].pos[1] = cy - sa * halfW;
					qv[0].pos[2] = bmin[2];
					qv[0].uv[0] = 0.0f;
					qv[0].uv[1] = 1.0f;

					qv[1].pos[0] = cx + ca * halfW;
					qv[1].pos[1] = cy + sa * halfW;
					qv[1].pos[2] = bmin[2];
					qv[1].uv[0] = 1.0f;
					qv[1].uv[1] = 1.0f;

					qv[2].pos[0] = cx + ca * halfW;
					qv[2].pos[1] = cy + sa * halfW;
					qv[2].pos[2] = bmin[2] + cardHeightU;
					qv[2].uv[0] = 1.0f;
					qv[2].uv[1] = 0.0f;

					qv[3].pos[0] = cx - ca * halfW;
					qv[3].pos[1] = cy - sa * halfW;
					qv[3].pos[2] = bmin[2] + cardHeightU;
					qv[3].uv[0] = 0.0f;
					qv[3].uv[1] = 0.0f;

					for (int k = 0; k < 4; ++k) {
						qv[k].normal[0] = nx;
						qv[k].normal[1] = ny;
						qv[k].normal[2] = nz;
						qv[k].color[0] = 255u;
						qv[k].color[1] = 255u;
						qv[k].color[2] = 255u;
						qv[k].color[3] = 255u;
						compactV.push_back(qv[k]);
					}
					compactI.push_back(bIdx + 0u);
					compactI.push_back(bIdx + 1u);
					compactI.push_back(bIdx + 2u);
					compactI.push_back(bIdx + 0u);
					compactI.push_back(bIdx + 2u);
					compactI.push_back(bIdx + 3u);
				}
			} else {
				const std::string tKey = ToLowerAscii(sm.material.diffuseTex);
				if (const auto cit = directTexCache.find(tKey); cit != directTexCache.end()) {
					finalSlice = cit->second.first;
					avgLin[0] = cit->second.second[0];
					avgLin[1] = cit->second.second[1];
					avgLin[2] = cit->second.second[2];
					if (finalSlice == cs::nanite::kInvalidAtlasSlice) {
						continue;
					}
				} else {
					if (!BakeGrassTextureSlice(
							a_vfs, sm.material.diffuseTex, a_options.atlasSize,
							std::clamp(sm.material.alphaTestRef, 0.20f, 0.70f),
							tmpSlice.data(), sliceBytes, avgLin)) {
						directTexCache[tKey] = { cs::nanite::kInvalidAtlasSlice, { 0.0f, 0.0f, 0.0f } };
						continue;
					}
					finalSlice = static_cast<std::uint16_t>(atlasPacked.size() / sliceBytes);
					atlasPacked.insert(atlasPacked.end(), tmpSlice.begin(), tmpSlice.end());
					directTexCache[tKey] = { finalSlice, { avgLin[0], avgLin[1], avgLin[2] } };
				}

				std::vector<std::uint32_t> compactMap(vBuf.size(), UINT32_MAX);
				compactI.reserve(iBuf.size());
				for (std::uint32_t idx : iBuf) {
					if (idx >= vBuf.size()) {
						continue;
					}
					if (compactMap[idx] == UINT32_MAX) {
						compactMap[idx] = static_cast<std::uint32_t>(compactV.size());
						compactV.push_back(vBuf[idx]);
					}
					compactI.push_back(compactMap[idx]);
				}
				if (compactV.empty() || compactI.size() < 3u) {
					continue;
				}
			}

			const auto spIdx = static_cast<std::uint8_t>(speciesList.size());
			formToSpeciesIdx[gfid] = spIdx;

			const std::uint32_t baseVert = static_cast<std::uint32_t>(vertices.size());
			const std::uint32_t firstIdx = static_cast<std::uint32_t>(indices.size());
			for (const auto& v : compactV) {
				cs::nanite::SgrsVertex sv{};
				sv.pos[0] = v.pos[0] - cx;
				sv.pos[1] = v.pos[1] - cy;
				sv.pos[2] = v.pos[2] - bmin[2];
				const float tipW = std::clamp(sv.pos[2] / std::max(cardHeightU, 1.0f), 0.0f, 1.0f);
				const float ao = 0.72f + 0.28f * tipW;
				sv.packedUV = PackHalf2(v.uv[0], v.uv[1]);
				sv.normalAndTip = PackNormalAndTip(v.normal, tipW, ao);
				sv.colorRgba = static_cast<std::uint32_t>(v.color[0]) |
				               (static_cast<std::uint32_t>(v.color[1]) << 8) |
				               (static_cast<std::uint32_t>(v.color[2]) << 16) |
				               (static_cast<std::uint32_t>(v.color[3]) << 24);
				vertices.push_back(sv);
			}
			for (std::uint32_t li : compactI) {
				indices.push_back(li);
			}

			cs::nanite::SgrsSpecies sp{};
			sp.baseColorAndAlphaRef[0] = avgLin[0];
			sp.baseColorAndAlphaRef[1] = avgLin[1];
			sp.baseColorAndAlphaRef[2] = avgLin[2];
			sp.baseColorAndAlphaRef[3] = buildImpostor ? 0.25f : std::clamp(sm.material.alphaTestRef, 0.25f, 0.65f);
			sp.sizeAndRange[0] = cardWidthU;
			sp.sizeAndRange[1] = cardHeightU;
			sp.sizeAndRange[2] = std::clamp(gf.heightRange, 0.0f, 0.45f);
			sp.sizeAndRange[3] = std::clamp(gf.colorRange, 0.0f, 0.35f);

			constexpr float kDegToRad = 3.14159265f / 180.0f;
			const float maxSlopeRad = std::clamp(static_cast<float>(gf.maxSlopeDeg), 10.0f, 85.0f) * kDegToRad;
			const float minSlopeRad = std::clamp(static_cast<float>(gf.minSlopeDeg), 0.0f, 80.0f) * kDegToRad;
			sp.slopeAndWater[0] = std::cos(maxSlopeRad);  // minNormalZ
			sp.slopeAndWater[1] = std::cos(minSlopeRad);  // maxNormalZ
			sp.slopeAndWater[2] = static_cast<float>(gf.distFromWater);
			sp.slopeAndWater[3] = (gf.wavePeriod > 0.05f && std::isfinite(gf.wavePeriod)) ? gf.wavePeriod : 1.0f;

			sp.firstIndex = firstIdx;
			sp.triCount = static_cast<std::uint32_t>(compactI.size() / 3u);
			sp.vertexOffset = baseVert;
			std::uint32_t spFlags = cs::nanite::kGrassFlagNone;
			if ((gf.flags & 0x4u) != 0u) {
				spFlags |= cs::nanite::kGrassFlagFitToSlope;
			}
			if ((gf.flags & 0x2u) != 0u) {
				spFlags |= cs::nanite::kGrassFlagUniformScale;
			}
			if ((gf.flags & 0x1u) != 0u) {
				spFlags |= cs::nanite::kGrassFlagVertexLighting;
			}
			if (buildImpostor || sm.material.alphaTest) {
				spFlags |= cs::nanite::kGrassFlagAlphaTest;
			}
			sp.sliceAndFlags = (static_cast<std::uint32_t>(finalSlice) & 0xFFFFu) | (spFlags << 16);
			speciesList.push_back(sp);
		}

		if (speciesList.empty()) {
			a_error = "No grass species NIF meshes could be loaded from VFS.";
			return false;
		}

		// 4. Rasterize world LAND grid into compact 8x8-per-cell Height / Biome / Tint+Slope maps.
		const std::uint32_t cellsX = static_cast<std::uint32_t>(maxCX - minCX + 1);
		const std::uint32_t cellsY = static_cast<std::uint32_t>(maxCY - minCY + 1);
		const std::uint32_t gridW = cellsX * cs::nanite::kSgrsTexelsPerCell;
		const std::uint32_t gridH = cellsY * cs::nanite::kSgrsTexelsPerCell;
		const std::size_t totalTexels = static_cast<std::size_t>(gridW) * gridH;

		std::vector<float> heightMap(totalTexels, -1.0e8f);
		std::vector<std::uint32_t> biomeMap(totalTexels, 0x0000FFFFu);      // sp0=255, sp1=255, dens0=0, dens1=0
		std::vector<std::uint32_t> tintSlopeMap(totalTexels, 0xFFFFFFFFu);  // white tint, nz=1.0
		std::uint32_t grassyTexels = 0;

		// Precompute per-LTEX top-2 baked species indices + base densities for fast O(1) lookup.
		struct LtexSpeciesPair
		{
			std::uint8_t sp0 = 255u;
			std::uint8_t sp1 = 255u;
			std::uint8_t d0 = 0u;
			std::uint8_t d1 = 0u;
		};
		std::unordered_map<std::uint32_t, LtexSpeciesPair> ltexPairs;
		for (const auto& [ltexId, valid] : ltexValidGrasses) {
			LtexSpeciesPair pr{};
			for (std::uint32_t gfid : valid) {
				const auto fit = formToSpeciesIdx.find(gfid);
				if (fit == formToSpeciesIdx.end()) {
					continue;
				}
				const std::uint8_t dens = a_scene.grassForms.at(gfid).density;
				if (pr.sp0 == 255u) {
					pr.sp0 = fit->second;
					pr.d0 = dens;
				} else if (pr.sp1 == 255u && fit->second != pr.sp0) {
					pr.sp1 = fit->second;
					pr.d1 = dens;
					break;
				}
			}
			if (pr.sp0 != 255u) {
				ltexPairs[ltexId] = pr;
			}
		}

		for (const auto& [key, cell] : a_scene.landCells) {
			if (cell.cellX < minCX || cell.cellX > maxCX || cell.cellY < minCY || cell.cellY > maxCY) {
				continue;
			}
			const std::uint32_t baseX = static_cast<std::uint32_t>(cell.cellX - minCX) * cs::nanite::kSgrsTexelsPerCell;
			const std::uint32_t baseY = static_cast<std::uint32_t>(cell.cellY - minCY) * cs::nanite::kSgrsTexelsPerCell;
			const float waterZ = cell.hasWaterHeight ? cell.waterHeight : a_scene.defaultWaterHeight;

			for (std::uint32_t sy = 0; sy < 8u; ++sy) {
				for (std::uint32_t sx = 0; sx < 8u; ++sx) {
					const std::size_t si = static_cast<std::size_t>(sy * 8u + sx);
					const std::size_t di = static_cast<std::size_t>(baseY + sy) * gridW + (baseX + sx);
					const float h = cell.height[si];
					const std::uint8_t nzByte = cell.normalZ[si];
					const float nz = static_cast<float>(nzByte) / 255.0f;

					heightMap[di] = h;
					tintSlopeMap[di] = static_cast<std::uint32_t>(cell.vclr[si][0]) |
					                   (static_cast<std::uint32_t>(cell.vclr[si][1]) << 8) |
					                   (static_cast<std::uint32_t>(cell.vclr[si][2]) << 16) |
					                   (static_cast<std::uint32_t>(nzByte) << 24);

					// Determine up to 2 grass species at this terrain sample; roads/concrete LTEX have 0 grass!
					std::uint8_t sp0 = 255u, sp1 = 255u;
					std::uint8_t dens0 = 0u, dens1 = 0u;

					auto addFromLtex = [&](std::uint32_t a_ltexId, std::uint8_t a_weight) {
						if (a_ltexId == 0 || a_weight < 24u) {
							return;
						}
						const auto pit = ltexPairs.find(a_ltexId);
						if (pit == ltexPairs.end()) {
							return;
						}
						const float wf = static_cast<float>(a_weight) / 255.0f;
						auto trySlot = [&](std::uint8_t a_sp, std::uint8_t a_rawDens) {
							if (a_sp == 255u || a_rawDens == 0u) {
								return;
							}
							const auto& s = speciesList[a_sp];
							if (nz < s.slopeAndWater[0] || nz > s.slopeAndWater[1] + 0.02f) {
								return;
							}
							if (h < waterZ + s.slopeAndWater[2] + 8.0f) {
								return;
							}
							// Map FO4 GRAS density (typically 4..25) * sqrt(texture weight) to normalized [32..255].
							const float normD = std::clamp((static_cast<float>(a_rawDens) / 16.0f) * std::sqrt(wf), 0.12f, 1.0f);
							const auto dByte = static_cast<std::uint8_t>(std::clamp(std::round(normD * 255.0f), 1.0f, 255.0f));
							if (sp0 == 255u) {
								sp0 = a_sp;
								dens0 = dByte;
							} else if (sp1 == 255u && a_sp != sp0) {
								sp1 = a_sp;
								dens1 = dByte;
							}
						};
						trySlot(pit->second.sp0, pit->second.d0);
						trySlot(pit->second.sp1, pit->second.d1);
					};

					addFromLtex(cell.ltex0[si], cell.weight0[si]);
					addFromLtex(cell.ltex1[si], cell.weight1[si]);

					biomeMap[di] = static_cast<std::uint32_t>(sp0) |
					               (static_cast<std::uint32_t>(sp1) << 8) |
					               (static_cast<std::uint32_t>(dens0) << 16) |
					               (static_cast<std::uint32_t>(dens1) << 24);
					if (sp0 != 255u && dens0 > 0u) {
						++grassyTexels;
					}
				}
			}
		}

		// 4b. Unified Distant Terrain PBR Macro Albedo+Roughness Map (16x16 per cell = 3.66 m/texel, BC3_UNORM_SRGB).
		// Resolves every LTEX -> TXST active diffuse texture from the current Load Order (FlaconOil, UE Foliage, vanilla BA2),
		// composites sequential alpha-over LAND weights * VCLR, and replaces stale 2015 .btr wasteland LOD colors in DFPrepass!
		std::unordered_map<std::uint32_t, LtexPbrMean> ltexMeans;
		std::unordered_map<std::string, std::array<float, 4>> texMeanCache;
		std::uint32_t terrainLtexResolved = 0;
		for (const auto& [ltexId, lt] : a_scene.landTextures) {
			LtexPbrMean mean{};
			mean.roughness = std::clamp(0.92f - (static_cast<float>(lt.specExponent) / 128.0f) * 0.25f, 0.70f, 0.94f);
			if (lt.textureSetId != 0) {
				if (const auto tsIt = a_scene.textureSets.find(lt.textureSetId); tsIt != a_scene.textureSets.end()) {
					// Match FO4 runtime material priority: MNAM (.bgsm) overrides TX00 when present!
					std::string diffPath;
					if (!tsIt->second.materialBgsm.empty()) {
						(void)ExtractDiffuseFromBgsm(a_vfs, tsIt->second.materialBgsm, diffPath);
					}
					if (diffPath.empty()) {
						diffPath = tsIt->second.diffuseTex;
					}
					if (!diffPath.empty()) {
						const std::string key = ToLowerAscii(diffPath);
						if (const auto cit = texMeanCache.find(key); cit != texMeanCache.end()) {
							mean.rgb[0] = cit->second[0];
							mean.rgb[1] = cit->second[1];
							mean.rgb[2] = cit->second[2];
							if (cit->second[3] > 0.0f) {
								mean.roughness = cit->second[3];
							}
							mean.valid = true;
							++terrainLtexResolved;
						} else {
							float sampled[3]{};
							if (SampleTextureLinearMean(a_vfs, diffPath, sampled)) {
								float ormRough = -1.0f;
								if (SampleOrmRoughnessMean(a_vfs, diffPath, ormRough)) {
									mean.roughness = ormRough;
								}
								texMeanCache[key] = { sampled[0], sampled[1], sampled[2], ormRough };
								mean.rgb[0] = sampled[0];
								mean.rgb[1] = sampled[1];
								mean.rgb[2] = sampled[2];
								mean.valid = true;
								++terrainLtexResolved;
							}
						}
					}
				}
			}
			ltexMeans[ltexId] = mean;
		}

		const std::uint32_t terrainW = cellsX * cs::nanite::kSgrsTerrainTexelsPerCell;
		const std::uint32_t terrainH = cellsY * cs::nanite::kSgrsTerrainTexelsPerCell;
		std::uint32_t terrainMips = 0;
		const std::size_t terrainBcBytes = CalcBc16RectBytes(terrainW, terrainH, terrainMips);
		std::vector<std::uint8_t> terrainPacked;
		std::uint16_t outTerrainW = 0, outTerrainH = 0, outTerrainMips = 0;

		if (terrainLtexResolved > 0 && terrainW >= 16u && terrainH >= 16u && terrainW <= 4096u && terrainH <= 4096u) {
			DirectX::ScratchImage rawTerrain;
			if (SUCCEEDED(rawTerrain.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, terrainW, terrainH, 1, 1))) {
				const DirectX::Image* rim = rawTerrain.GetImage(0, 0, 0);
				std::vector<std::uint8_t> validMask(static_cast<std::size_t>(terrainW) * terrainH, 0u);
				// Neutral fallback fill
				for (std::uint32_t y = 0; y < terrainH; ++y) {
					std::uint8_t* row = rim->pixels + y * rim->rowPitch;
					for (std::uint32_t x = 0; x < terrainW; ++x) {
						row[x * 4 + 0] = 92u;
						row[x * 4 + 1] = 88u;
						row[x * 4 + 2] = 74u;
						row[x * 4 + 3] = 224u;
					}
				}

				for (const auto& [key, cell] : a_scene.landCells) {
					if (cell.cellX < minCX || cell.cellX > maxCX || cell.cellY < minCY || cell.cellY > maxCY) {
						continue;
					}
					const std::uint32_t baseX = static_cast<std::uint32_t>(cell.cellX - minCX) * cs::nanite::kSgrsTerrainTexelsPerCell;
					const std::uint32_t baseY = static_cast<std::uint32_t>(cell.cellY - minCY) * cs::nanite::kSgrsTerrainTexelsPerCell;
					for (std::uint32_t my = 0; my < 16u; ++my) {
						std::uint8_t* row = rim->pixels + (baseY + my) * rim->rowPitch;
						for (std::uint32_t mx = 0; mx < 16u; ++mx) {
							const std::size_t mi = static_cast<std::size_t>(my * 16u + mx);
							float linR = 0.0f, linG = 0.0f, linB = 0.0f, rough = 0.0f, wSum = 0.0f;
							auto accum = [&](std::uint32_t a_tid, std::uint8_t a_wb) {
								if (a_tid == 0 || a_wb == 0) {
									return;
								}
								const auto it = ltexMeans.find(a_tid);
								if (it == ltexMeans.end() || !it->second.valid) {
									return;
								}
								const float wf = static_cast<float>(a_wb) / 255.0f;
								linR += it->second.rgb[0] * wf;
								linG += it->second.rgb[1] * wf;
								linB += it->second.rgb[2] * wf;
								rough += it->second.roughness * wf;
								wSum += wf;
							};
							accum(cell.macroLtex0[mi], cell.macroWeight0[mi]);
							accum(cell.macroLtex1[mi], cell.macroWeight1[mi]);
							if (wSum > 1e-3f) {
								linR /= wSum;
								linG /= wSum;
								linB /= wSum;
								rough /= wSum;
								// Multiply by landscape vertex color VCLR in linear space (matches DFPrepass.hlsl:1244).
								linR *= SrgbToLinear(cell.macroVclr[mi][0] / 255.0f);
								linG *= SrgbToLinear(cell.macroVclr[mi][1] / 255.0f);
								linB *= SrgbToLinear(cell.macroVclr[mi][2] / 255.0f);
								const std::uint32_t tx = baseX + mx;
								row[tx * 4 + 0] = static_cast<std::uint8_t>(std::clamp(std::round(LinearToSrgb(linR) * 255.0f), 0.0f, 255.0f));
								row[tx * 4 + 1] = static_cast<std::uint8_t>(std::clamp(std::round(LinearToSrgb(linG) * 255.0f), 0.0f, 255.0f));
								row[tx * 4 + 2] = static_cast<std::uint8_t>(std::clamp(std::round(LinearToSrgb(linB) * 255.0f), 0.0f, 255.0f));
								row[tx * 4 + 3] = static_cast<std::uint8_t>(std::clamp(std::round(rough * 255.0f), 90.0f, 250.0f));
								validMask[static_cast<std::size_t>(baseY + my) * terrainW + tx] = 1u;
							}
						}
					}
				}

				// Smooth 8-pass border dilation so unpopulated coastal/edge cells never bleed harsh seams into mipmaps.
				std::vector<std::uint8_t> nextMask = validMask;
				for (int pass = 0; pass < 8; ++pass) {
					bool changed = false;
					for (std::uint32_t y = 0; y < terrainH; ++y) {
						for (std::uint32_t x = 0; x < terrainW; ++x) {
							const std::size_t idx = static_cast<std::size_t>(y) * terrainW + x;
							if (validMask[idx]) {
								continue;
							}
							std::uint32_t sr = 0, sg = 0, sb = 0, sa = 0, cnt = 0;
							static constexpr int kDx[4]{ -1, 1, 0, 0 };
							static constexpr int kDy[4]{ 0, 0, -1, 1 };
							for (int d = 0; d < 4; ++d) {
								const int nx = static_cast<int>(x) + kDx[d];
								const int ny = static_cast<int>(y) + kDy[d];
								if (nx >= 0 && nx < static_cast<int>(terrainW) && ny >= 0 && ny < static_cast<int>(terrainH)) {
									const std::size_t nidx = static_cast<std::size_t>(ny) * terrainW + static_cast<std::size_t>(nx);
									if (validMask[nidx]) {
										const std::uint8_t* np = rim->pixels + ny * rim->rowPitch + nx * 4;
										sr += np[0];
										sg += np[1];
										sb += np[2];
										sa += np[3];
										++cnt;
									}
								}
							}
							if (cnt > 0) {
								std::uint8_t* dp = rim->pixels + y * rim->rowPitch + x * 4;
								dp[0] = static_cast<std::uint8_t>(sr / cnt);
								dp[1] = static_cast<std::uint8_t>(sg / cnt);
								dp[2] = static_cast<std::uint8_t>(sb / cnt);
								dp[3] = static_cast<std::uint8_t>(sa / cnt);
								nextMask[idx] = 1u;
								changed = true;
							}
						}
					}
					validMask.swap(nextMask);
					if (!changed) {
						break;
					}
				}

				DirectX::ScratchImage mippedTerrain;
				DirectX::ScratchImage compTerrain;
				const HRESULT hrMip = DirectX::GenerateMipMaps(
					rawTerrain.GetImages(),
					1,
					rawTerrain.GetMetadata(),
					DirectX::TEX_FILTER_LINEAR | DirectX::TEX_FILTER_FORCE_NON_WIC,
					terrainMips,
					mippedTerrain);
				const HRESULT hrComp = SUCCEEDED(hrMip) ? DirectX::Compress(
															  mippedTerrain.GetImages(),
															  mippedTerrain.GetImageCount(),
															  mippedTerrain.GetMetadata(),
															  DXGI_FORMAT_BC3_UNORM_SRGB,
															  DirectX::TEX_COMPRESS_DEFAULT,
															  0.5f,
															  compTerrain) :
				                                          hrMip;
				if (SUCCEEDED(hrComp)) {
					terrainPacked.resize(terrainBcBytes);
					std::size_t off = 0;
					bool copyOk = true;
					for (std::size_t m = 0; m < compTerrain.GetMetadata().mipLevels; ++m) {
						const DirectX::Image* cm = compTerrain.GetImage(m, 0, 0);
						if (!cm || off + cm->slicePitch > terrainBcBytes) {
							copyOk = false;
							break;
						}
						std::memcpy(terrainPacked.data() + off, cm->pixels, cm->slicePitch);
						off += cm->slicePitch;
					}
					if (copyOk && off == terrainBcBytes) {
						outTerrainW = static_cast<std::uint16_t>(terrainW);
						outTerrainH = static_cast<std::uint16_t>(terrainH);
						outTerrainMips = static_cast<std::uint16_t>(terrainMips);
					} else {
						terrainPacked.clear();
					}
				} else {
					std::fprintf(
						stderr,
						"[NaniteBaker] WARN: macro terrain %ux%u (mips=%u) failed hrMip=0x%08X hrComp=0x%08X\n",
						terrainW,
						terrainH,
						terrainMips,
						static_cast<unsigned>(hrMip),
						static_cast<unsigned>(hrComp));
				}
			}
		}

		// 5. Write LZ4-compressed .sgrs v2 cache atomically.
		std::error_code ec;
		std::filesystem::create_directories(a_outputSgrsPath.parent_path(), ec);
		const auto tmpPath = a_outputSgrsPath.string() + ".tmp";
		std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
		if (!ofs) {
			a_error = "Failed to open temporary .sgrs output: " + tmpPath;
			return false;
		}

		cs::nanite::SgrsHeader hdr{};
		hdr.worldFormId = a_scene.worldFormId;
		hdr.contentHash = a_options.contentHash;
		std::strncpy(hdr.worldEdid, a_scene.worldEdid.c_str(), sizeof(hdr.worldEdid) - 1);
		hdr.minCellX = minCX;
		hdr.minCellY = minCY;
		hdr.maxCellX = maxCX;
		hdr.maxCellY = maxCY;
		hdr.gridWidth = gridW;
		hdr.gridHeight = gridH;
		hdr.defaultWaterHeight = a_scene.defaultWaterHeight;
		hdr.speciesCount = static_cast<std::uint32_t>(speciesList.size());
		hdr.vertexCount = static_cast<std::uint32_t>(vertices.size());
		hdr.indexCount = static_cast<std::uint32_t>(indices.size());
		hdr.atlasSize = a_options.atlasSize;
		hdr.atlasMipCount = static_cast<std::uint16_t>(atlasMips);
		hdr.albedoSliceCount = static_cast<std::uint16_t>(sliceBytes > 0 ? atlasPacked.size() / sliceBytes : 0);
		hdr.albedoDxgiFormat = static_cast<std::uint32_t>(DXGI_FORMAT_BC3_UNORM_SRGB);
		hdr.terrainWidth = outTerrainW;
		hdr.terrainHeight = outTerrainH;
		hdr.terrainMipCount = outTerrainMips;

		ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
		const bool ok =
			WriteCompressedSection(ofs, speciesList.data(), speciesList.size() * sizeof(cs::nanite::SgrsSpecies), hdr.secSpecies) &&
			WriteCompressedSection(ofs, vertices.data(), vertices.size() * sizeof(cs::nanite::SgrsVertex), hdr.secVertices) &&
			WriteCompressedSection(ofs, indices.data(), indices.size() * sizeof(std::uint32_t), hdr.secIndices) &&
			WriteCompressedSection(ofs, heightMap.data(), heightMap.size() * sizeof(float), hdr.secHeightMap) &&
			WriteCompressedSection(ofs, biomeMap.data(), biomeMap.size() * sizeof(std::uint32_t), hdr.secBiomeMap) &&
			WriteCompressedSection(ofs, tintSlopeMap.data(), tintSlopeMap.size() * sizeof(std::uint32_t), hdr.secTintSlopeMap) &&
			WriteCompressedSection(ofs, atlasPacked.data(), atlasPacked.size(), hdr.secAlbedoAtlas) &&
			WriteCompressedSection(ofs, terrainPacked.data(), terrainPacked.size(), hdr.secTerrainMacroAlbedo);
		if (!ok) {
			ofs.close();
			std::filesystem::remove(tmpPath, ec);
			a_error = "LZ4 compression or disk write failed for .sgrs.";
			return false;
		}
		const std::uint64_t fileBytes = static_cast<std::uint64_t>(ofs.tellp());
		ofs.seekp(0, std::ios::beg);
		ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
		ofs.close();

		std::filesystem::remove(a_outputSgrsPath, ec);
		std::filesystem::rename(tmpPath, a_outputSgrsPath, ec);
		if (ec) {
			a_error = "Failed to finalize .sgrs output file: " + ec.message();
			return false;
		}

		const std::uint64_t gpuBytes =
			speciesList.size() * sizeof(cs::nanite::SgrsSpecies) +
			vertices.size() * sizeof(cs::nanite::SgrsVertex) +
			indices.size() * sizeof(std::uint32_t) +
			heightMap.size() * sizeof(float) +
			biomeMap.size() * sizeof(std::uint32_t) +
			tintSlopeMap.size() * sizeof(std::uint32_t) +
			atlasPacked.size() +
			terrainPacked.size();

		a_outReport.gridWidth = gridW;
		a_outReport.gridHeight = gridH;
		a_outReport.terrainWidth = outTerrainW;
		a_outReport.terrainHeight = outTerrainH;
		a_outReport.terrainLtexResolved = terrainLtexResolved;
		a_outReport.speciesCount = hdr.speciesCount;
		a_outReport.totalVertices = hdr.vertexCount;
		a_outReport.totalIndices = hdr.indexCount;
		a_outReport.albedoSlices = hdr.albedoSliceCount;
		a_outReport.grassyTexels = grassyTexels;
		a_outReport.sgrsFileBytes = fileBytes;
		a_outReport.estimatedGpuVramMiB = static_cast<double>(gpuBytes) / (1024.0 * 1024.0);
		a_outReport.bakeSeconds = std::chrono::duration<double>(Clock::now() - tStart).count();
		return true;
	}
}
