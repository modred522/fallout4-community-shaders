#pragma once

#include "CameraLensModel.h"
#include "PostProcessingConstants.h"
#include "PostProcessingSettings.h"
#include "Render/FrameBuffer.h"
#include "Utils/CSBuffer.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <cstdint>
#include <memory>

namespace cs::features::post_processing
{
	// Shutter-angle 3-pass tile NeighborMax depth-aware motion blur (McGuire et al. 2012 / Jimenez COD:AW 2014).
	// Runs in PreTonemap (linear HDR, post-upscale). Lazily allocated; releases all GPU textures when disabled (0 VRAM / 0 ms).
	class MotionBlurPass
	{
	public:
		bool Initialize(ID3D11Device* a_device);
		bool ReloadShaders();
		void ReleaseResources() noexcept;

		void SyncVanillaSuppression(bool a_suppress) noexcept;

		[[nodiscard]] ID3D11ShaderResourceView* Render(
			ID3D11DeviceContext* a_context,
			const Settings& a_settings,
			const camera_lens::PhysicalCameraState& a_camera,
			const engine::WorldCameraRecord& a_cameraRecord,
			ID3D11ShaderResourceView* a_sourceSRV,
			ID3D11ShaderResourceView* a_motionVectorSRV,
			ID3D11ShaderResourceView* a_canonicalDepthSRV,
			ID3D11ShaderResourceView* a_rawDepthSRV,
			ID3D11ShaderResourceView* a_materialClassSRV,
			UINT a_activeWidth,
			UINT a_activeHeight,
			UINT a_colorAllocWidth,
			UINT a_colorAllocHeight,
			UINT a_depthActiveWidth,
			UINT a_depthActiveHeight,
			UINT a_depthAllocWidth,
			UINT a_depthAllocHeight,
			bool a_splitActive,
			float a_splitDividerX);

	private:
		bool CompileShaders();
		bool EnsureResources(UINT a_activeWidth, UINT a_activeHeight, UINT a_colorAllocWidth, UINT a_colorAllocHeight, UINT a_tileW, UINT a_tileH);

		winrt::com_ptr<ID3D11ComputeShader> _tileMaxHCS;
		winrt::com_ptr<ID3D11ComputeShader> _tileMaxVCS;
		winrt::com_ptr<ID3D11ComputeShader> _neighborMaxCS;
		winrt::com_ptr<ID3D11ComputeShader> _blurCS;

		std::unique_ptr<buffer::ConstantBuffer> _cb;

		std::unique_ptr<buffer::Texture2D> _tileTemp;
		std::unique_ptr<buffer::Texture2D> _tileMax;
		std::unique_ptr<buffer::Texture2D> _neighborMax;
		std::unique_ptr<buffer::Texture2D> _output;
	};
}
