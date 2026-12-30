#pragma once

#include "Render/FrameBuffer.h"

#include <cstdint>
#include <memory>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;

namespace cs::render
{
	namespace d3d12
	{
		struct SharedChannelTexture;
	}

	// Compact CPU-readable 3-level MaxDepth pyramid (~10 KB async staging readback, zero GPU stall)
	// used by FrontEndSceneCuller (BSCullingProcess::Process1) for camera-only software Hi-Z occlusion.
	struct CpuHiZSnapshot
	{
		std::uint32_t width = 0;         // Level 0 width (<= 96, e.g. 64 at 1080p, 60 at 4K)
		std::uint32_t height = 0;        // Level 0 height (<= 64, e.g. 40 at 1080p, 36 at 4K)
		std::uint32_t mipShift = 0;      // Shift from half-res MaxDepth mip 0 to Level 0
		float activeHalfW = 0.0f;        // renderW * 0.5f
		float activeHalfH = 0.0f;        // renderH * 0.5f
		DirectX::XMFLOAT4X4 viewProj{};  // Row-vector unjittered ViewProjection of the Hi-Z frame
		DirectX::XMFLOAT4 posAdjust{};   // Camera PosAdjust of the Hi-Z frame
		DirectX::XMFLOAT3 camOrigin{};   // World camera origin of the Hi-Z frame
		std::uint32_t frameCount = 0;
		std::uint32_t w1 = 0, h1 = 0;  // Level 1 (2x2 max of Level 0)
		std::uint32_t w2 = 0, h2 = 0;  // Level 2 (2x2 max of Level 1)
		std::vector<float> level0;
		std::vector<float> level1;
		std::vector<float> level2;
		bool valid = false;
	};

	// Full-engine shared dual-semantic Hi-Z pyramid (Standard-Z: 0 = near, 1 = far):
	//   - MinDepth (Mip 0..6, aligned to 64px): closest surface depth for SSR raymarching (eliminates duplicate SSR Hi-Z build).
	//   - MaxDepth (Mip 0..7 starting at half-res 2x2px, double-buffered curr/prev): farthest occluder depth for
	//     two-phase GPU Cluster occlusion culling and LightLimitFix wall-occluded light/slice culling.
	// Strictly 0.000 ms / 0 MiB when disabled (no active consumers).
	class SharedHiZ
	{
	public:
		static constexpr std::uint32_t kAlignment = 64u;
		static constexpr std::uint32_t kMinMipCount = 7u;  // Mip 0..6 (1px .. 64px), matches SSR 1:1
		static constexpr std::uint32_t kMaxMipCount = 8u;  // Mip 0..7 (2px .. 256px)

		static void Initialize(ID3D11Device* a_device);
		static void Shutdown() noexcept;

		// Reference-counted activation so disabled SceneEngine pays 0.000 ms and 0 MiB VRAM.
		static void SetEnabled(bool a_enabled) noexcept;
		[[nodiscard]] static bool IsEnabled() noexcept;

		// Post-DeferredPrePass (right after UpdateCanonicalDepth): builds authoritative MinDepth + MaxDepth from CanonicalDepth
		// and rotates the MaxDepth ring so previous-frame MaxDepth + camera matrices remain valid for next frame's Phase 1 cull.
		static void UpdateFromCanonicalDepth(
			ID3D11DeviceContext* a_context,
			const engine::WorldCameraRecord& a_camera);

		// Mid-frame Z-Prepass helper: builds current-frame MaxDepth directly from raw FO4 scene depth (converting world
		// [0.01..1.0] depth via ProjectionDepth) after Phase 1 opaque clusters render, ready for Phase 2 disocclusion re-test.
		static bool BuildMidFrameMaxFromSceneDepth(
			ID3D11DeviceContext* a_context,
			ID3D11ShaderResourceView* a_rawSceneDepthSRV,
			std::uint32_t a_renderWidth,
			std::uint32_t a_renderHeight);

		// Reloads SharedHiZCS.hlsl on the render thread.
		static bool ReloadShaders(std::string* a_error = nullptr);

		// Valid only for the matching frameCount when SharedHiZ built MinDepth this frame.
		[[nodiscard]] static ID3D11ShaderResourceView* GetMinDepthSRV(std::uint32_t a_frameCount) noexcept;

		// Current-frame MaxDepth (valid after BuildMidFrameMaxFromSceneDepth or UpdateFromCanonicalDepth).
		[[nodiscard]] static ID3D11ShaderResourceView* GetCurrentMaxDepthSRV() noexcept;
		// Zero-copy D3D12 shared alias of Current-frame MaxDepth (null when D3D12Backend is inactive).
		[[nodiscard]] static d3d12::SharedChannelTexture* GetCurrentMaxDepthChannel() noexcept;

		// Previous-frame MaxDepth (valid for Phase 1 two-phase occlusion culling; null on first frame or after reset).
		[[nodiscard]] static ID3D11ShaderResourceView* GetPreviousMaxDepthSRV() noexcept;
		[[nodiscard]] static bool HasPreviousMaxDepth() noexcept;

		// Phase G5-3c: Optional async zero-stall CPU staging readback (~10 KB, DO_NOT_WAIT) for FrontEndSceneCuller.
		static void SetCpuReadbackEnabled(bool a_enabled) noexcept;
		[[nodiscard]] static std::shared_ptr<const CpuHiZSnapshot> GetCpuHiZSnapshot() noexcept;

		// Allocated padded dimensions (aligned up to 64px) and active render dimensions.
		struct Info
		{
			std::uint32_t allocWidth = 0;
			std::uint32_t allocHeight = 0;
			std::uint32_t activeWidth = 0;
			std::uint32_t activeHeight = 0;
			std::uint32_t maxMip0Width = 0;
			std::uint32_t maxMip0Height = 0;
			std::uint32_t minBuiltFrame = UINT32_MAX;
			std::uint32_t maxBuiltFrame = UINT32_MAX;
			std::uint32_t prevMaxFrame = UINT32_MAX;
			bool hasPrevMax = false;
		};
		[[nodiscard]] static Info GetInfo() noexcept;
	};
}
