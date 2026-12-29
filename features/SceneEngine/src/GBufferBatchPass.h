#pragma once

#include "MaterialBucketPool.h"
#include "Render/FrameBuffer.h"

#include <atomic>
#include <cstdint>
#include <d3d11.h>
#include <string>

namespace cs::features::scene_engine
{
	struct GBufferBatchStats
	{
		std::uint32_t gpuDraws = 0;
		std::uint32_t l2Draws = 0;
		std::uint32_t l1Draws = 0;
		std::uint32_t frustumSkippedBuckets = 0;
	};

	// Phase G2 GPU-Driven Unified PBR G-Buffer Batch Pass.
	// Culls resident static 64-tri clusters against current-frame frustum + SharedHiZMax in one pass
	// and renders visible L2 Texture2DArray Mega-Buckets + L1 Zero-Copy Buckets into FO4's 6+2 MRT G-Buffer.
	class GBufferBatchPass
	{
	public:
		void Initialize(ID3D11Device* a_device);
		void ReleaseGpuResources() noexcept;
		bool ReloadShaders(std::string* a_error = nullptr);

		void Render(
			ID3D11DeviceContext* a_context,
			const engine::WorldCameraRecord& a_camera,
			MaterialBucketPool& a_buckets,
			std::uint32_t a_renderWidth,
			std::uint32_t a_renderHeight,
			bool a_useHiZCull) noexcept;

		void ResetFrameCounters() noexcept;
		[[nodiscard]] GBufferBatchStats GetStats() const noexcept;

	private:
		struct Impl;
		Impl* _impl = nullptr;
	};
}
