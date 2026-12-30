#pragma once

#include "Render/ShadowCascades.h"

#include <DirectXMath.h>
#include <d3d11_1.h>
#include <dxgi1_4.h>
#include <winrt/base.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <string>

namespace RE
{
	class BSShadowDirectionalLight;
}

namespace cs::features::scene_engine
{
	class DistantNanitePass;

	struct ShadowCacheStats
	{
		bool cacheActive = false;
		std::uint32_t cachedSlicesAllocated = 0;
		std::uint64_t cacheBytesUsed = 0;
		std::uint64_t c1Hits = 0;
		std::uint64_t c1Misses = 0;
		std::uint64_t c2Hits = 0;
		std::uint64_t c2Misses = 0;
		std::uint64_t dirtyInvalidations = 0;
	};

	// Renders static GPU clusters into FO4's main directional sun shadow map array slices (Cascades 0..2).
	// Executes inside SunShadowRender_Hook right after native dynamic draws and before PhysicalShadows::PostSunShadowRender.
	// Phase G2s: Optional world-stable static-layer cache for Cascades 1 & 2 composited with DepthFunc=LESS
	// over live dynamic actors/foliage (0 dynamic ghosting, instant StaticSceneRegistry dirty invalidation).
	class ShadowBatchPass
	{
	public:
		void Initialize(IDXGIAdapter* a_adapter, ID3D11Device* a_device) noexcept;

		void Render(
			ID3D11DeviceContext* a_context,
			const RE::BSShadowDirectionalLight& a_light,
			std::uint32_t a_effectiveMask,
			float a_subTexelThreshold,
			bool a_enableStaticCache,
			DistantNanitePass* a_distantNanite = nullptr,
			bool a_cacheOnlyC1 = false) noexcept;

		bool ReloadShaders(std::string* a_error = nullptr) noexcept;
		void InvalidateStaticCache() noexcept;
		void ReleaseStaticCache() noexcept { ReleaseStaticCacheResources(); }
		void ReleaseGpuResources() noexcept;

		[[nodiscard]] ShadowCacheStats GetStats() const noexcept;

	private:
		static constexpr std::uint32_t kCachedCascadeCount = 2u;  // Cascade 1 (slot 0) and Cascade 2 (slot 1)

		struct CachedSlice
		{
			bool valid = false;
			DirectX::XMFLOAT4X4 worldToShadow{};  // Guard-banded row-vector orthographic projection
			DirectX::XMFLOAT3 sunDir{};
			float worldUnitsPerTexel = 0.0f;
			float guardScale = 1.0f;
		};

		bool EnsureCascadeDSVs(ID3D11Texture2D* a_texture, std::uint32_t a_count) noexcept;
		bool EnsureStaticCacheResources(DXGI_FORMAT a_engineFormat, std::uint32_t a_width, std::uint32_t a_height, bool a_cacheOnlyC1) noexcept;
		bool CompileCompositeShaders(std::string* a_error) noexcept;
		void ReleaseStaticCacheResources() noexcept;
		void PollVramBudget() noexcept;

		bool TryCompositeCachedCascade(
			ID3D11DeviceContext* a_context,
			std::uint32_t a_cascadeIdx,
			std::uint32_t a_cacheSlot,
			const DirectX::XMFLOAT4X4& a_liveMatrix,
			const std::array<std::int32_t, 4>& a_liveViewport,
			const DirectX::XMFLOAT3& a_liveSunDir,
			float a_liveWorldUnitsPerTexel) noexcept;

		bool RefreshAndCompositeStaticCascade(
			ID3D11DeviceContext* a_context,
			std::uint32_t a_cascadeIdx,
			std::uint32_t a_cacheSlot,
			const DirectX::XMFLOAT4X4& a_liveMatrix,
			const std::array<std::int32_t, 4>& a_liveViewport,
			const DirectX::XMFLOAT3& a_liveSunDir,
			float a_liveWorldUnitsPerTexel,
			float a_subTexelThreshold,
			DistantNanitePass* a_distantNanite) noexcept;

		void DispatchDepthComposite(
			ID3D11DeviceContext* a_context,
			ID3D11DepthStencilView* a_liveDSV,
			std::uint32_t a_cacheSlot,
			const std::array<std::int32_t, 4>& a_liveViewport,
			const double (&a_liveToCache)[4][4]) noexcept;

		winrt::com_ptr<IDXGIAdapter3> _adapter3;
		ID3D11Device* _device = nullptr;

		ID3D11Texture2D* _boundTexture = nullptr;
		std::uint32_t _width = 0;
		std::uint32_t _height = 0;
		std::uint32_t _cascadeCount = 0;
		DXGI_FORMAT _engineFormat = DXGI_FORMAT_UNKNOWN;
		std::array<winrt::com_ptr<ID3D11DepthStencilView>, engine::kMaxSunCascades> _sliceDSVs{};

		// Phase G2s: Static-layer shadow cache resources (Cascades 1 & 2).
		winrt::com_ptr<ID3D11Texture2D> _cacheTex;
		winrt::com_ptr<ID3D11ShaderResourceView> _cacheSRV;
		std::array<winrt::com_ptr<ID3D11DepthStencilView>, kCachedCascadeCount> _cacheDSVs{};
		std::uint32_t _cacheWidth = 0;
		std::uint32_t _cacheHeight = 0;
		std::uint32_t _cacheSliceCount = 0;  // 0 = disabled, 1 = C1-only (when _cacheOnlyC1) or C2-only, 2 = Cascades 1 & 2
		bool _cacheOnlyC1 = false;
		DXGI_FORMAT _cacheTexFormat = DXGI_FORMAT_UNKNOWN;
		std::uint64_t _cacheBytesUsed = 0;

		winrt::com_ptr<ID3D11VertexShader> _compositeVS;
		winrt::com_ptr<ID3D11PixelShader> _compositePS;
		winrt::com_ptr<ID3D11Buffer> _compositeCB;
		winrt::com_ptr<ID3D11DepthStencilState> _compositeDSS;
		winrt::com_ptr<ID3D11RasterizerState> _compositeRS;
		winrt::com_ptr<ID3DDeviceContextState> _compositeState;
		bool _compositeShadersReady = false;

		std::array<CachedSlice, kCachedCascadeCount> _slices{};
		std::uint64_t _vramBudgetBytes = 0;
		std::uint64_t _vramUsageBytes = 0;
		std::chrono::steady_clock::time_point _lastVramPoll{};

		std::uint64_t _c1Hits = 0;
		std::uint64_t _c1Misses = 0;
		std::uint64_t _c2Hits = 0;
		std::uint64_t _c2Misses = 0;
		std::uint64_t _dirtyInvalidations = 0;
	};
}
