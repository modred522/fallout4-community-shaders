#include "ShadowBatchPass.h"

#include "DistantNanitePass.h"
#include "Log.h"
#include "Render/Annotation.h"
#include "Render/Engine.h"
#include "Render/FrameProfiler.h"
#include "Render/Scene/ClusterGeometryPool.h"
#include "Render/Scene/StaticSceneRegistry.h"
#include "Render/ScopedContextState.h"
#include "Utils/CSUtil.h"

#include "RE/B/BSShadowDirectionalLight.h"

#include <d3d11_1.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <vector>

namespace cs::features::scene_engine
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.sceneengine.shadow");

		constexpr const wchar_t* kCompositeShaderPath = L"Data\\Shaders\\FO4\\SceneEngine\\StaticShadowComposite.hlsl";
		constexpr float kGuardScaleC1 = 1.15f;
		constexpr float kGuardScaleC2 = 1.18f;
		// ~0.10 deg sun rotation threshold (cos(0.10 deg) = 0.99999848).
		constexpr float kSunDirMinDot = 0.9999985f;
		constexpr std::uint64_t kHeadroomBothSlicesBytes = 512ull * 1024ull * 1024ull;
		constexpr std::uint64_t kHeadroomSingleSliceBytes = 256ull * 1024ull * 1024ull;

		struct alignas(16) StaticShadowCompositeCB
		{
			float UvRow0[4]{};
			float UvRow1[4]{};
			float UvOffsetAndZ[4]{};
			float TargetAndCacheDim[4]{};
			std::uint32_t SliceAndFlags[4]{};
		};
		static_assert(sizeof(StaticShadowCompositeCB) == 80);

		[[nodiscard]] bool IsFiniteMatrix(const DirectX::XMFLOAT4X4& a_m) noexcept
		{
			for (const auto& row : a_m.m) {
				for (const float v : row) {
					if (!std::isfinite(v))
						return false;
				}
			}
			return true;
		}

		[[nodiscard]] bool NormalizeSunDir(const RE::NiPoint3& a_dir, DirectX::XMFLOAT3& a_out) noexcept
		{
			const double lenSq = static_cast<double>(a_dir.x) * a_dir.x +
			                     static_cast<double>(a_dir.y) * a_dir.y +
			                     static_cast<double>(a_dir.z) * a_dir.z;
			if (!std::isfinite(lenSq) || lenSq < 1e-12)
				return false;
			const double invLen = 1.0 / std::sqrt(lenSq);
			a_out = {
				static_cast<float>(a_dir.x * invLen),
				static_cast<float>(a_dir.y * invLen),
				static_cast<float>(a_dir.z * invLen)
			};
			return true;
		}

		// Converts FO4 bottom-up shadow viewport {left, right, top, bottom} to normalized top-down UV bounds.
		void ViewportToUV(
			const std::array<std::int32_t, 4>& a_vp,
			std::uint32_t a_width,
			std::uint32_t a_height,
			double& a_u0,
			double& a_u1,
			double& a_v0,
			double& a_v1) noexcept
		{
			a_u0 = 0.0;
			a_u1 = 1.0;
			a_v0 = 0.0;
			a_v1 = 1.0;
			if (a_width == 0u || a_height == 0u)
				return;
			const auto [u0i, u1i] = std::minmax(a_vp[0], a_vp[1]);
			const auto [y0i, y1i] = std::minmax(a_vp[2], a_vp[3]);
			if (u1i > u0i && y1i > y0i) {
				const double invW = 1.0 / static_cast<double>(a_width);
				const double invH = 1.0 / static_cast<double>(a_height);
				a_u0 = std::clamp(static_cast<double>(u0i) * invW, 0.0, 1.0);
				a_u1 = std::clamp(static_cast<double>(u1i) * invW, a_u0, 1.0);
				a_v0 = std::clamp((static_cast<double>(a_height) - static_cast<double>(y1i)) * invH, 0.0, 1.0);
				a_v1 = std::clamp((static_cast<double>(a_height) - static_cast<double>(y0i)) * invH, a_v0, 1.0);
			}
		}

		[[nodiscard]] D3D11_RECT ViewportToScissor(
			const std::array<std::int32_t, 4>& a_vp,
			std::uint32_t a_width,
			std::uint32_t a_height) noexcept
		{
			const auto targetW = static_cast<LONG>(a_width);
			const auto targetH = static_cast<LONG>(a_height);
			D3D11_RECT scissor{ 0, 0, targetW, targetH };
			const auto [u0, u1] = std::minmax(a_vp[0], a_vp[1]);
			const auto [y0, y1] = std::minmax(a_vp[2], a_vp[3]);
			if (u1 > u0 && y1 > y0) {
				scissor.left = std::clamp<LONG>(u0, 0, targetW);
				scissor.right = std::clamp<LONG>(u1, scissor.left, targetW);
				scissor.top = std::clamp<LONG>(targetH - y1, 0, targetH);
				scissor.bottom = std::clamp<LONG>(targetH - y0, scissor.top, targetH);
			}
			return scissor;
		}

		// Double-precision inverse of row-vector orthographic affine 4x4 (col 3 == [0, 0, 0, 1]^T).
		// Preserves sub-texel accuracy even at far-origin world coordinates (~120,000 world units).
		[[nodiscard]] bool InvertOrthoAffine4x4(const DirectX::XMFLOAT4X4& a_in, double (&a_out)[4][4]) noexcept
		{
			if (std::fabs(a_in._14) > 1e-4f || std::fabs(a_in._24) > 1e-4f ||
				std::fabs(a_in._34) > 1e-4f || std::fabs(a_in._44 - 1.0f) > 1e-4f) {
				return false;
			}
			const double m00 = a_in._11, m01 = a_in._12, m02 = a_in._13;
			const double m10 = a_in._21, m11 = a_in._22, m12 = a_in._23;
			const double m20 = a_in._31, m21 = a_in._32, m22 = a_in._33;

			const double c00 = m11 * m22 - m12 * m21;
			const double c01 = -(m10 * m22 - m12 * m20);
			const double c02 = m10 * m21 - m11 * m20;
			const double det = m00 * c00 + m01 * c01 + m02 * c02;
			if (!std::isfinite(det) || std::fabs(det) < 1e-24)
				return false;

			const double invDet = 1.0 / det;
			a_out[0][0] = c00 * invDet;
			a_out[0][1] = -(m01 * m22 - m02 * m21) * invDet;
			a_out[0][2] = (m01 * m12 - m02 * m11) * invDet;
			a_out[0][3] = 0.0;

			a_out[1][0] = c01 * invDet;
			a_out[1][1] = (m00 * m22 - m02 * m20) * invDet;
			a_out[1][2] = -(m00 * m12 - m02 * m10) * invDet;
			a_out[1][3] = 0.0;

			a_out[2][0] = c02 * invDet;
			a_out[2][1] = -(m00 * m21 - m01 * m20) * invDet;
			a_out[2][2] = (m00 * m11 - m01 * m10) * invDet;
			a_out[2][3] = 0.0;

			const double tx = a_in._41, ty = a_in._42, tz = a_in._43;
			a_out[3][0] = -(tx * a_out[0][0] + ty * a_out[1][0] + tz * a_out[2][0]);
			a_out[3][1] = -(tx * a_out[0][1] + ty * a_out[1][1] + tz * a_out[2][1]);
			a_out[3][2] = -(tx * a_out[0][2] + ty * a_out[1][2] + tz * a_out[2][2]);
			a_out[3][3] = 1.0;
			return true;
		}

		// Row-vector multiply: out = a * b (double precision).
		void MulDouble4x4(const double (&a_a)[4][4], const DirectX::XMFLOAT4X4& a_b, double (&a_out)[4][4]) noexcept
		{
			for (int r = 0; r < 4; ++r) {
				for (int c = 0; c < 4; ++c) {
					a_out[r][c] =
						a_a[r][0] * static_cast<double>(a_b.m[0][c]) +
						a_a[r][1] * static_cast<double>(a_b.m[1][c]) +
						a_a[r][2] * static_cast<double>(a_b.m[2][c]) +
						a_a[r][3] * static_cast<double>(a_b.m[3][c]);
				}
			}
		}

		[[nodiscard]] bool BoundOverlapsOrthoCascade(const RE::NiBound& a_bound, const DirectX::XMFLOAT4X4& a_m) noexcept
		{
			if (!(a_bound.fRadius > 0.0f) || !std::isfinite(a_bound.fRadius))
				return true;
			const float cx = a_bound.center.x, cy = a_bound.center.y, cz = a_bound.center.z;
			const float r = a_bound.fRadius * 1.05f + 8.0f;
			const float colX = std::sqrt(a_m._11 * a_m._11 + a_m._21 * a_m._21 + a_m._31 * a_m._31);
			const float colY = std::sqrt(a_m._12 * a_m._12 + a_m._22 * a_m._22 + a_m._32 * a_m._32);
			const float colZ = std::sqrt(a_m._13 * a_m._13 + a_m._23 * a_m._23 + a_m._33 * a_m._33);
			const float u = cx * a_m._11 + cy * a_m._21 + cz * a_m._31 + a_m._41;
			const float v = cx * a_m._12 + cy * a_m._22 + cz * a_m._32 + a_m._42;
			const float z = cx * a_m._13 + cy * a_m._23 + cz * a_m._33 + a_m._43;
			return !(u + r * colX < 0.0f || u - r * colX > 1.0f ||
					 v + r * colY < 0.0f || v - r * colY > 1.0f ||
					 z - r * colZ > 1.0f);
		}

		[[nodiscard]] bool MapDepthFormats(
			DXGI_FORMAT a_engineFmt,
			DXGI_FORMAT& a_texFmt,
			DXGI_FORMAT& a_dsvFmt,
			DXGI_FORMAT& a_srvFmt,
			std::uint32_t& a_bytesPerPixel) noexcept
		{
			switch (a_engineFmt) {
			case DXGI_FORMAT_R16_TYPELESS:
			case DXGI_FORMAT_D16_UNORM:
				a_texFmt = DXGI_FORMAT_R16_TYPELESS;
				a_dsvFmt = DXGI_FORMAT_D16_UNORM;
				a_srvFmt = DXGI_FORMAT_R16_UNORM;
				a_bytesPerPixel = 2u;
				return true;
			case DXGI_FORMAT_R32_TYPELESS:
			case DXGI_FORMAT_D32_FLOAT:
				a_texFmt = DXGI_FORMAT_R32_TYPELESS;
				a_dsvFmt = DXGI_FORMAT_D32_FLOAT;
				a_srvFmt = DXGI_FORMAT_R32_FLOAT;
				a_bytesPerPixel = 4u;
				return true;
			case DXGI_FORMAT_R24G8_TYPELESS:
			case DXGI_FORMAT_D24_UNORM_S8_UINT:
				a_texFmt = DXGI_FORMAT_R24G8_TYPELESS;
				a_dsvFmt = DXGI_FORMAT_D24_UNORM_S8_UINT;
				a_srvFmt = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
				a_bytesPerPixel = 4u;
				return true;
			default:
				return false;
			}
		}
	}

	void ShadowBatchPass::Initialize(IDXGIAdapter* a_adapter, ID3D11Device* a_device) noexcept
	{
		_device = a_device;
		_adapter3 = nullptr;
		if (a_adapter) {
			a_adapter->QueryInterface(IID_PPV_ARGS(_adapter3.put()));
		}
	}

	void ShadowBatchPass::InvalidateStaticCache() noexcept
	{
		for (auto& s : _slices)
			s.valid = false;
	}

	void ShadowBatchPass::ReleaseStaticCacheResources() noexcept
	{
		for (auto& dsv : _cacheDSVs)
			dsv = nullptr;
		_cacheSRV = nullptr;
		_cacheTex = nullptr;
		_cacheWidth = 0;
		_cacheHeight = 0;
		_cacheSliceCount = 0;
		_cacheTexFormat = DXGI_FORMAT_UNKNOWN;
		_cacheBytesUsed = 0;
		InvalidateStaticCache();
	}

	void ShadowBatchPass::ReleaseGpuResources() noexcept
	{
		for (auto& dsv : _sliceDSVs)
			dsv = nullptr;
		_boundTexture = nullptr;
		_width = 0;
		_height = 0;
		_cascadeCount = 0;
		_engineFormat = DXGI_FORMAT_UNKNOWN;

		ReleaseStaticCacheResources();
		_compositeVS = nullptr;
		_compositePS = nullptr;
		_compositeCB = nullptr;
		_compositeDSS = nullptr;
		_compositeRS = nullptr;
		_compositeState = nullptr;
		_compositeShadersReady = false;
	}

	void ShadowBatchPass::PollVramBudget() noexcept
	{
		if (!_adapter3)
			return;
		const auto now = std::chrono::steady_clock::now();
		if (_lastVramPoll.time_since_epoch().count() != 0 &&
			std::chrono::duration_cast<std::chrono::milliseconds>(now - _lastVramPoll).count() < 1000) {
			return;
		}
		_lastVramPoll = now;
		DXGI_QUERY_VIDEO_MEMORY_INFO info{};
		if (SUCCEEDED(_adapter3->QueryVideoMemoryInfo(0u, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
			_vramBudgetBytes = info.Budget;
			_vramUsageBytes = info.CurrentUsage;
		}
	}

	bool ShadowBatchPass::CompileCompositeShaders(std::string* a_error) noexcept
	{
		auto vs = util::CompileShaderAs<ID3D11VertexShader>(kCompositeShaderPath, {}, "VS_FullscreenShadow");
		auto ps = util::CompileShaderAs<ID3D11PixelShader>(kCompositeShaderPath, {}, "PS_CompositeStaticShadow");
		if (!vs || !ps) {
			if (a_error)
				*a_error = "failed to compile StaticShadowComposite.hlsl";
			return false;
		}
		render::annotation::SetName(vs.get(), "SceneEngine/StaticShadowComposite.VS");
		render::annotation::SetName(ps.get(), "SceneEngine/StaticShadowComposite.PS");
		_compositeVS = std::move(vs);
		_compositePS = std::move(ps);
		_compositeShadersReady = true;
		return true;
	}

	bool ShadowBatchPass::ReloadShaders(std::string* a_error) noexcept
	{
		if (!_compositeShadersReady)
			return true;
		return CompileCompositeShaders(a_error);
	}

	bool ShadowBatchPass::EnsureCascadeDSVs(ID3D11Texture2D* a_texture, std::uint32_t a_count) noexcept
	{
		if (!a_texture || a_count == 0u || a_count > engine::kMaxSunCascades)
			return false;
		if (_boundTexture == a_texture && _cascadeCount == a_count && _sliceDSVs[0])
			return true;

		for (auto& dsv : _sliceDSVs)
			dsv = nullptr;
		_boundTexture = nullptr;
		_width = 0;
		_height = 0;
		_cascadeCount = 0;
		_engineFormat = DXGI_FORMAT_UNKNOWN;
		InvalidateStaticCache();

		auto* device = _device ? _device : engine::GetDevice();
		if (!device)
			return false;

		D3D11_TEXTURE2D_DESC desc{};
		a_texture->GetDesc(&desc);
		if (desc.Width == 0u || desc.Height == 0u || desc.ArraySize < a_count || desc.SampleDesc.Count != 1u ||
			!(desc.BindFlags & D3D11_BIND_DEPTH_STENCIL)) {
			return false;
		}

		DXGI_FORMAT texFmt{}, dsvFormat{}, srvFmt{};
		std::uint32_t bpp = 0u;
		if (!MapDepthFormats(desc.Format, texFmt, dsvFormat, srvFmt, bpp))
			return false;

		for (std::uint32_t c = 0u; c < a_count; ++c) {
			D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
			dsvDesc.Format = dsvFormat;
			dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
			dsvDesc.Texture2DArray.MipSlice = 0u;
			dsvDesc.Texture2DArray.FirstArraySlice = c;
			dsvDesc.Texture2DArray.ArraySize = 1u;
			if (FAILED(device->CreateDepthStencilView(a_texture, &dsvDesc, _sliceDSVs[c].put()))) {
				L->error("ShadowBatchPass: failed to create slice {} DSV ({}x{}, fmt={})", c, desc.Width, desc.Height, static_cast<int>(desc.Format));
				ReleaseGpuResources();
				return false;
			}
			render::annotation::SetName(_sliceDSVs[c].get(), std::format("SceneEngine/SunCascade{}.DSV", c));
		}

		_boundTexture = a_texture;
		_width = desc.Width;
		_height = desc.Height;
		_cascadeCount = a_count;
		_engineFormat = desc.Format;
		L->info("ShadowBatchPass ready: {}x{}x{} sun cascade DSVs bound.", _width, _height, _cascadeCount);
		return true;
	}

	bool ShadowBatchPass::EnsureStaticCacheResources(
		DXGI_FORMAT a_engineFormat,
		std::uint32_t a_width,
		std::uint32_t a_height,
		bool a_cacheOnlyC1) noexcept
	{
		auto* device = _device ? _device : engine::GetDevice();
		if (!device || a_width == 0u || a_height == 0u)
			return false;

		DXGI_FORMAT texFmt{}, dsvFmt{}, srvFmt{};
		std::uint32_t bpp = 0u;
		if (!MapDepthFormats(a_engineFormat, texFmt, dsvFmt, srvFmt, bpp))
			return false;

		if (_cacheTex && _cacheSRV && _compositeShadersReady &&
			_cacheWidth == a_width && _cacheHeight == a_height &&
			_cacheTexFormat == texFmt && _cacheOnlyC1 == a_cacheOnlyC1) {
			return true;
		}

		ReleaseStaticCacheResources();

		// Check DXGI local VRAM headroom before allocating static shadow cache slices.
		PollVramBudget();
		const std::uint64_t oneSliceBytes = static_cast<std::uint64_t>(a_width) * a_height * bpp;
		std::uint32_t desiredSlices = a_cacheOnlyC1 ? 1u : kCachedCascadeCount;  // C1-only under RT Sun Shadows, else C1 + C2
		if (_vramBudgetBytes > 0u) {
			const std::uint64_t freeBytes = (_vramBudgetBytes > _vramUsageBytes) ? (_vramBudgetBytes - _vramUsageBytes) : 0u;
			if (freeBytes < oneSliceBytes + kHeadroomSingleSliceBytes) {
				return false;
			}
			if (desiredSlices > 1u && freeBytes < 2u * oneSliceBytes + kHeadroomBothSlicesBytes) {
				desiredSlices = 1u;  // Cascade 2 only under tight VRAM
			}
		}

		if (!_compositeShadersReady) {
			std::string err;
			if (!CompileCompositeShaders(&err)) {
				L->error("ShadowBatchPass: {}", err);
				return false;
			}
		}

		if (!_compositeCB) {
			D3D11_BUFFER_DESC cbDesc{};
			cbDesc.ByteWidth = sizeof(StaticShadowCompositeCB);
			cbDesc.Usage = D3D11_USAGE_DYNAMIC;
			cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			if (FAILED(device->CreateBuffer(&cbDesc, nullptr, _compositeCB.put())))
				return false;
			render::annotation::SetName(_compositeCB.get(), "SceneEngine/StaticShadowComposite.CB");
		}

		if (!_compositeDSS) {
			D3D11_DEPTH_STENCIL_DESC dsDesc{};
			dsDesc.DepthEnable = TRUE;
			dsDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
			// Strictly keeps the closer of live dynamic depth and cached static depth -> zero dynamic ghosting!
			dsDesc.DepthFunc = D3D11_COMPARISON_LESS;
			if (FAILED(device->CreateDepthStencilState(&dsDesc, _compositeDSS.put())))
				return false;
			render::annotation::SetName(_compositeDSS.get(), "SceneEngine/StaticShadowComposite.DSS");
		}

		if (!_compositeRS) {
			D3D11_RASTERIZER_DESC rsDesc{};
			rsDesc.FillMode = D3D11_FILL_SOLID;
			rsDesc.CullMode = D3D11_CULL_NONE;
			rsDesc.DepthClipEnable = FALSE;
			rsDesc.ScissorEnable = TRUE;
			if (FAILED(device->CreateRasterizerState(&rsDesc, _compositeRS.put())))
				return false;
			render::annotation::SetName(_compositeRS.get(), "SceneEngine/StaticShadowComposite.RS");
		}

		if (!_compositeState) {
			winrt::com_ptr<ID3D11Device1> device1;
			if (FAILED(device->QueryInterface(IID_PPV_ARGS(device1.put()))))
				return false;
			constexpr D3D_FEATURE_LEVEL kLevel = D3D_FEATURE_LEVEL_11_0;
			D3D_FEATURE_LEVEL chosen{};
			if (FAILED(device1->CreateDeviceContextState(
					0u, &kLevel, 1u, D3D11_SDK_VERSION, __uuidof(ID3D11Device), &chosen, _compositeState.put()))) {
				return false;
			}
		}

		D3D11_TEXTURE2D_DESC texDesc{};
		texDesc.Width = a_width;
		texDesc.Height = a_height;
		texDesc.MipLevels = 1u;
		texDesc.ArraySize = desiredSlices;
		texDesc.Format = texFmt;
		texDesc.SampleDesc.Count = 1u;
		texDesc.Usage = D3D11_USAGE_DEFAULT;
		texDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;

		if (FAILED(device->CreateTexture2D(&texDesc, nullptr, _cacheTex.put()))) {
			ReleaseStaticCacheResources();
			return false;
		}
		render::annotation::SetName(_cacheTex.get(), "SceneEngine/StaticSunShadowCache");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = srvFmt;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
		srvDesc.Texture2DArray.MostDetailedMip = 0u;
		srvDesc.Texture2DArray.MipLevels = 1u;
		srvDesc.Texture2DArray.FirstArraySlice = 0u;
		srvDesc.Texture2DArray.ArraySize = desiredSlices;
		if (FAILED(device->CreateShaderResourceView(_cacheTex.get(), &srvDesc, _cacheSRV.put()))) {
			ReleaseStaticCacheResources();
			return false;
		}
		render::annotation::SetName(_cacheSRV.get(), "SceneEngine/StaticSunShadowCache.SRV");

		for (std::uint32_t s = 0u; s < desiredSlices; ++s) {
			D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
			dsvDesc.Format = dsvFmt;
			dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
			dsvDesc.Texture2DArray.MipSlice = 0u;
			dsvDesc.Texture2DArray.FirstArraySlice = s;
			dsvDesc.Texture2DArray.ArraySize = 1u;
			if (FAILED(device->CreateDepthStencilView(_cacheTex.get(), &dsvDesc, _cacheDSVs[s].put()))) {
				ReleaseStaticCacheResources();
				return false;
			}
			render::annotation::SetName(_cacheDSVs[s].get(), std::format("SceneEngine/StaticSunShadowCache[{}].DSV", s));
		}

		_cacheWidth = a_width;
		_cacheHeight = a_height;
		_cacheSliceCount = desiredSlices;
		_cacheOnlyC1 = a_cacheOnlyC1;
		_cacheTexFormat = texFmt;
		_cacheBytesUsed = oneSliceBytes * desiredSlices;
		InvalidateStaticCache();
		L->info("ShadowBatchPass: allocated static sun shadow cache {}x{}x{} ({:.1f} MiB).",
			_cacheWidth, _cacheHeight, _cacheSliceCount, static_cast<double>(_cacheBytesUsed) / (1024.0 * 1024.0));
		return true;
	}

	void ShadowBatchPass::DispatchDepthComposite(
		ID3D11DeviceContext* a_context,
		ID3D11DepthStencilView* a_liveDSV,
		std::uint32_t a_cacheSlot,
		const std::array<std::int32_t, 4>& a_liveViewport,
		const double (&a_liveToCache)[4][4]) noexcept
	{
		if (!a_context || !a_liveDSV || !_cacheSRV || !_compositeVS || !_compositePS || !_compositeCB || !_compositeState)
			return;

		const double zScale = 1.0 / a_liveToCache[2][2];
		const double zBias = -a_liveToCache[3][2] * zScale;

		StaticShadowCompositeCB cb{};
		cb.UvRow0[0] = static_cast<float>(a_liveToCache[0][0]);
		cb.UvRow0[1] = static_cast<float>(a_liveToCache[0][1]);
		cb.UvRow1[0] = static_cast<float>(a_liveToCache[1][0]);
		cb.UvRow1[1] = static_cast<float>(a_liveToCache[1][1]);
		cb.UvOffsetAndZ[0] = static_cast<float>(a_liveToCache[3][0]);
		cb.UvOffsetAndZ[1] = static_cast<float>(a_liveToCache[3][1]);
		cb.UvOffsetAndZ[2] = static_cast<float>(zScale);
		cb.UvOffsetAndZ[3] = static_cast<float>(zBias);
		cb.TargetAndCacheDim[0] = 1.0f / static_cast<float>(_width);
		cb.TargetAndCacheDim[1] = 1.0f / static_cast<float>(_height);
		cb.TargetAndCacheDim[2] = static_cast<float>(_cacheWidth);
		cb.TargetAndCacheDim[3] = static_cast<float>(_cacheHeight);
		cb.SliceAndFlags[0] = a_cacheSlot;

		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(a_context->Map(_compositeCB.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)))
			return;
		std::memcpy(mapped.pData, &cb, sizeof(cb));
		a_context->Unmap(_compositeCB.get(), 0u);

		const render::annotation::ScopedEvent ev("SceneEngine::StaticShadowComposite");
		const render::ScopedContextState scope(a_context, _compositeState.get());
		if (!scope.IsActive())
			return;

		const D3D11_VIEWPORT vp{
			0.0f, 0.0f,
			static_cast<float>(_width), static_cast<float>(_height),
			0.0f, 1.0f
		};
		const D3D11_RECT scissor = ViewportToScissor(a_liveViewport, _width, _height);
		ID3D11Buffer* cbs[1]{ _compositeCB.get() };
		ID3D11ShaderResourceView* srvs[1]{ _cacheSRV.get() };

		a_context->IASetInputLayout(nullptr);
		a_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		a_context->VSSetShader(_compositeVS.get(), nullptr, 0);
		a_context->PSSetShader(_compositePS.get(), nullptr, 0);
		a_context->PSSetConstantBuffers(0u, 1u, cbs);
		a_context->PSSetShaderResources(0u, 1u, srvs);
		a_context->RSSetState(_compositeRS.get());
		a_context->RSSetViewports(1u, &vp);
		a_context->RSSetScissorRects(1u, &scissor);
		a_context->OMSetDepthStencilState(_compositeDSS.get(), 0u);
		a_context->OMSetRenderTargets(0u, nullptr, a_liveDSV);
		a_context->Draw(3u, 0u);
		a_context->OMSetRenderTargets(0u, nullptr, nullptr);
	}

	bool ShadowBatchPass::TryCompositeCachedCascade(
		ID3D11DeviceContext* a_context,
		std::uint32_t a_cascadeIdx,
		std::uint32_t a_cacheSlot,
		const DirectX::XMFLOAT4X4& a_liveMatrix,
		const std::array<std::int32_t, 4>& a_liveViewport,
		const DirectX::XMFLOAT3& a_liveSunDir,
		float a_liveWorldUnitsPerTexel) noexcept
	{
		const auto& slice = _slices[a_cacheSlot];
		if (!slice.valid || !_cacheSRV)
			return false;

		// 1. Sun direction rotation gate (~0.10 deg).
		const float sunDot = a_liveSunDir.x * slice.sunDir.x +
		                     a_liveSunDir.y * slice.sunDir.y +
		                     a_liveSunDir.z * slice.sunDir.z;
		if (!std::isfinite(sunDot) || sunDot < kSunDirMinDot)
			return false;

		// 2. Texel density gate (handles FOV/zoom or split distance shifts).
		if (!(a_liveWorldUnitsPerTexel > 0.0f) || !(slice.worldUnitsPerTexel > 0.0f) ||
			std::fabs(a_liveWorldUnitsPerTexel - slice.worldUnitsPerTexel) > slice.worldUnitsPerTexel * 0.08f) {
			return false;
		}

		// 3. Exact double-precision live-to-cache transform T = Inv(M_live) * M_cache.
		double invLive[4][4]{};
		if (!InvertOrthoAffine4x4(a_liveMatrix, invLive))
			return false;
		double liveToCache[4][4]{};
		MulDouble4x4(invLive, slice.worldToShadow, liveToCache);

		// Verify light basis remains parallel (no off-axis UV<->Z coupling and bounded near-plane drift).
		if (std::fabs(liveToCache[0][2]) > 2e-3 || std::fabs(liveToCache[1][2]) > 2e-3 ||
			std::fabs(liveToCache[2][0]) > 2e-3 || std::fabs(liveToCache[2][1]) > 2e-3 ||
			liveToCache[2][2] < 0.90 || liveToCache[2][2] > 1.12 ||
			std::fabs(liveToCache[3][2]) > 0.025) {
			return false;
		}

		// 4. Verify all 4 corners of the live cascade viewport stay strictly inside cached [0.002 .. 0.998]^2.
		double u0 = 0.0, u1 = 1.0, v0 = 0.0, v1 = 1.0;
		ViewportToUV(a_liveViewport, _width, _height, u0, u1, v0, v1);
		const double corners[4][2]{ { u0, v0 }, { u1, v0 }, { u0, v1 }, { u1, v1 } };
		for (const auto& pt : corners) {
			const double cu = pt[0] * liveToCache[0][0] + pt[1] * liveToCache[1][0] + liveToCache[3][0];
			const double cv = pt[0] * liveToCache[0][1] + pt[1] * liveToCache[1][1] + liveToCache[3][1];
			if (!std::isfinite(cu) || !std::isfinite(cv) || cu < 0.002 || cu > 0.998 || cv < 0.002 || cv > 0.998)
				return false;
		}

		DispatchDepthComposite(a_context, _sliceDSVs[a_cascadeIdx].get(), a_cacheSlot, a_liveViewport, liveToCache);
		return true;
	}

	bool ShadowBatchPass::RefreshAndCompositeStaticCascade(
		ID3D11DeviceContext* a_context,
		std::uint32_t a_cascadeIdx,
		std::uint32_t a_cacheSlot,
		const DirectX::XMFLOAT4X4& a_liveMatrix,
		const std::array<std::int32_t, 4>& a_liveViewport,
		const DirectX::XMFLOAT3& a_liveSunDir,
		float a_liveWorldUnitsPerTexel,
		float a_subTexelThreshold,
		DistantNanitePass* a_distantNanite) noexcept
	{
		if (!_cacheDSVs[a_cacheSlot])
			return false;

		const double guardScale = (a_cascadeIdx == 1u) ? static_cast<double>(kGuardScaleC1) : static_cast<double>(kGuardScaleC2);
		double u0 = 0.0, u1 = 1.0, v0 = 0.0, v1 = 1.0;
		ViewportToUV(a_liveViewport, _width, _height, u0, u1, v0, v1);
		const double uSpan = (std::max)(u1 - u0, 1e-4);
		const double vSpan = (std::max)(v1 - v0, 1e-4);
		const double uMid = 0.5 * (u0 + u1);
		const double vMid = 0.5 * (v0 + v1);
		const double sx = 1.0 / (guardScale * uSpan);
		const double sy = 1.0 / (guardScale * vSpan);
		const double tx = 0.5 - uMid * sx;
		const double ty = 0.5 - vMid * sy;

		// M_cache = M_live * S (row-vector post-multiply in double precision).
		DirectX::XMFLOAT4X4 cacheMat{};
		for (int r = 0; r < 3; ++r) {
			cacheMat.m[r][0] = static_cast<float>(static_cast<double>(a_liveMatrix.m[r][0]) * sx);
			cacheMat.m[r][1] = static_cast<float>(static_cast<double>(a_liveMatrix.m[r][1]) * sy);
			cacheMat.m[r][2] = a_liveMatrix.m[r][2];
			cacheMat.m[r][3] = 0.0f;
		}
		cacheMat.m[3][0] = static_cast<float>(static_cast<double>(a_liveMatrix.m[3][0]) * sx + tx);
		cacheMat.m[3][1] = static_cast<float>(static_cast<double>(a_liveMatrix.m[3][1]) * sy + ty);
		cacheMat.m[3][2] = a_liveMatrix.m[3][2];
		cacheMat.m[3][3] = 1.0f;
		if (!IsFiniteMatrix(cacheMat))
			return false;

		a_context->ClearDepthStencilView(_cacheDSVs[a_cacheSlot].get(), D3D11_CLEAR_DEPTH, 1.0f, 0u);

		float minRadius = 0.0f;
		if (a_subTexelThreshold > 0.0f && std::isfinite(a_liveWorldUnitsPerTexel) && a_liveWorldUnitsPerTexel > 0.0f) {
			minRadius = 0.5f * a_subTexelThreshold * a_liveWorldUnitsPerTexel * static_cast<float>(guardScale);
		}
		const std::array<std::int32_t, 4> fullVp{ 0, static_cast<std::int32_t>(_cacheWidth), static_cast<std::int32_t>(_cacheHeight), 0 };
		engine::ClusterGeometryPool::DrawSunShadowCascade(
			a_context,
			_cacheDSVs[a_cacheSlot].get(),
			_cacheWidth,
			_cacheHeight,
			cacheMat,
			fullVp,
			minRadius,
			/*a_includeAlpha=*/true);

		if (a_distantNanite) {
			a_distantNanite->RenderSunShadowCascade(
				a_context,
				_cacheDSVs[a_cacheSlot].get(),
				_cacheWidth,
				_cacheHeight,
				cacheMat,
				fullVp,
				minRadius);
		}

		auto& slice = _slices[a_cacheSlot];
		slice.valid = true;
		slice.worldToShadow = cacheMat;
		slice.sunDir = a_liveSunDir;
		slice.worldUnitsPerTexel = a_liveWorldUnitsPerTexel;
		slice.guardScale = static_cast<float>(guardScale);

		// Immediately composite freshly built cache onto live cascade DSV using exact S transform.
		double sMat[4][4]{
			{ sx, 0.0, 0.0, 0.0 },
			{ 0.0, sy, 0.0, 0.0 },
			{ 0.0, 0.0, 1.0, 0.0 },
			{ tx, ty, 0.0, 1.0 }
		};
		DispatchDepthComposite(a_context, _sliceDSVs[a_cascadeIdx].get(), a_cacheSlot, a_liveViewport, sMat);
		return true;
	}

	void ShadowBatchPass::Render(
		ID3D11DeviceContext* a_context,
		const RE::BSShadowDirectionalLight& a_light,
		std::uint32_t a_effectiveMask,
		float a_subTexelThreshold,
		bool a_enableStaticCache,
		DistantNanitePass* a_distantNanite,
		bool a_cacheOnlyC1) noexcept
	{
		if (!a_enableStaticCache && _cacheTex)
			ReleaseStaticCacheResources();
		if (!a_context || !a_light.shadowMapData || a_light.shadowMapCount == 0u || a_effectiveMask == 0u)
			return;

		const std::uint32_t count = (std::min)(a_light.shadowMapCount, static_cast<std::uint32_t>(engine::kMaxSunCascades));
		const auto targetId = a_light.shadowMapData[0].depthStencilTarget;
		if (targetId >= static_cast<std::uint32_t>(RE::BSGraphics::DepthStencilTargetID::kCount))
			return;
		for (std::uint32_t c = 1u; c < count; ++c) {
			if (a_light.shadowMapData[c].depthStencilTarget != targetId)
				return;
		}

		auto* engineTex = engine::GetDepthStencilTexture(static_cast<RE::BSGraphics::DepthStencilTargetID>(targetId));
		if (!EnsureCascadeDSVs(engineTex, count))
			return;

		bool useCache = false;
		DirectX::XMFLOAT3 liveSunDir{};
		if (a_enableStaticCache) {
			// Always drain StaticSceneRegistry dirty bounds so Workshop build/scrap/cell edits invalidate immediately.
			bool fullRebuild = false;
			std::vector<RE::NiBound> dirtyBounds;
			engine::StaticSceneRegistry::ConsumeShadowDirty(fullRebuild, dirtyBounds);

			if (fullRebuild) {
				bool hadValid = false;
				for (const auto& s : _slices)
					hadValid = hadValid || s.valid;
				InvalidateStaticCache();
				if (hadValid)
					++_dirtyInvalidations;
			} else if (!dirtyBounds.empty()) {
				for (std::uint32_t slot = 0u; slot < _cacheSliceCount; ++slot) {
					if (!_slices[slot].valid)
						continue;
					for (const auto& bound : dirtyBounds) {
						if (BoundOverlapsOrthoCascade(bound, _slices[slot].worldToShadow)) {
							_slices[slot].valid = false;
							++_dirtyInvalidations;
							break;
						}
					}
				}
			}

			if (NormalizeSunDir(a_light.acceptedDirection, liveSunDir) &&
				EnsureStaticCacheResources(_engineFormat, _width, _height, a_cacheOnlyC1)) {
				useCache = true;
			}
		} else if (_cacheTex) {
			ReleaseStaticCacheResources();
		}

		const render::annotation::ScopedEvent ev("SceneEngine::SunShadows");
		for (std::uint32_t c = 0u; c < count; ++c) {
			// Skip cascades bypassed by PhysicalShadows temporal cache (e.g. effectiveMask == 3 skips C2).
			if ((a_effectiveMask & (1u << c)) == 0u)
				continue;
			const auto& entry = a_light.shadowMapData[c];
			DirectX::XMFLOAT4X4 worldToShadow{};
			static_assert(sizeof(entry.worldToShadow) == sizeof(DirectX::XMFLOAT4X4));
			std::memcpy(&worldToShadow, entry.worldToShadow, sizeof(worldToShadow));
			if (!IsFiniteMatrix(worldToShadow))
				continue;

			std::array<std::int32_t, 4> viewport{};
			std::memcpy(viewport.data(), entry.viewport, sizeof(viewport));

			// Cascade 0 always draws 100% live every frame; Cascades 1 & 2 use the static-layer cache when ready.
			int cacheSlot = -1;
			if (useCache && c >= 1u && c <= 2u) {
				if (_cacheSliceCount == 2u) {
					cacheSlot = static_cast<int>(c - 1u);
				} else if (_cacheSliceCount == 1u) {
					if (_cacheOnlyC1 && c == 1u) {
						cacheSlot = 0;
					} else if (!_cacheOnlyC1 && c == 2u) {
						cacheSlot = 0;
					}
				}
			}

			if (cacheSlot >= 0) {
				const auto slotIdx = static_cast<std::uint32_t>(cacheSlot);
				if (TryCompositeCachedCascade(
						a_context, c, slotIdx, worldToShadow, viewport, liveSunDir, entry.worldUnitsPerTexel)) {
					if (c == 1u)
						++_c1Hits;
					else
						++_c2Hits;
					continue;
				}
				if (RefreshAndCompositeStaticCascade(
						a_context, c, slotIdx, worldToShadow, viewport, liveSunDir, entry.worldUnitsPerTexel, a_subTexelThreshold, a_distantNanite)) {
					if (c == 1u)
						++_c1Misses;
					else
						++_c2Misses;
					continue;
				}
			}

			// Fallback / Cascade 0 live direct draw.
			float minRadius = 0.0f;
			if (c > 0u && a_subTexelThreshold > 0.0f && std::isfinite(entry.worldUnitsPerTexel) && entry.worldUnitsPerTexel > 0.0f) {
				minRadius = 0.5f * a_subTexelThreshold * entry.worldUnitsPerTexel;
			}

			engine::ClusterGeometryPool::DrawSunShadowCascade(
				a_context,
				_sliceDSVs[c].get(),
				_width,
				_height,
				worldToShadow,
				viewport,
				minRadius,
				/*a_includeAlpha=*/true);

			if (a_distantNanite && c >= 1u) {
				a_distantNanite->RenderSunShadowCascade(
					a_context,
					_sliceDSVs[c].get(),
					_width,
					_height,
					worldToShadow,
					viewport,
					minRadius);
			}
		}
	}

	ShadowCacheStats ShadowBatchPass::GetStats() const noexcept
	{
		return {
			.cacheActive = _cacheTex != nullptr && _cacheSliceCount > 0u,
			.cachedSlicesAllocated = _cacheSliceCount,
			.cacheBytesUsed = _cacheBytesUsed,
			.c1Hits = _c1Hits,
			.c1Misses = _c1Misses,
			.c2Hits = _c2Hits,
			.c2Misses = _c2Misses,
			.dirtyInvalidations = _dirtyInvalidations
		};
	}
}
