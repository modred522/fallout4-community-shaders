#pragma once

#include "CameraLensModel.h"
#include "PostProcessingConstants.h"
#include "PostProcessingSettings.h"
#include "Utils/CSBuffer.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <cstdint>
#include <memory>

namespace cs::features::post_processing
{
	// 4-component quarter-resolution HDR lens flare (chromatic ghosts, optical halo, iris-blade diffraction starburst,
	// and anamorphic horizontal cinema streak). Lazily allocated; releases all textures immediately when disabled (0 VRAM).
	class LensFlarePass
	{
	public:
		bool Initialize(ID3D11Device* a_device);
		bool ReloadShaders();
		void ReleaseResources() noexcept;

		// Executes the quarter-res flare pipeline from Bloom's prefiltered half-res mip 0 + mip 2.
		// Returns the output SRV for Tonemap (t84) on success, or nullptr if inactive/failed.
		[[nodiscard]] ID3D11ShaderResourceView* Render(
			ID3D11DeviceContext* a_context,
			const Settings& a_settings,
			const Frame& a_frame,
			const camera_lens::PhysicalCameraState& a_camera,
			ID3D11ShaderResourceView* a_sceneHDRSRV,
			ID3D11ShaderResourceView* a_adaptationSRV,
			UINT a_activeWidth,
			UINT a_activeHeight,
			float a_sourceUvScaleU = 1.0f,
			float a_sourceUvScaleV = 1.0f);

		[[nodiscard]] ID3D11ShaderResourceView* OutputSRV() const noexcept
		{
			return _produced && _output ? _output->srv.get() : nullptr;
		}
		[[nodiscard]] bool IsProduced() const noexcept { return _produced; }

	private:
		bool CompileShaders();
		bool EnsureResources(UINT a_quarterWidth, UINT a_quarterHeight);

		winrt::com_ptr<ID3D11ComputeShader> _thresholdCS;
		winrt::com_ptr<ID3D11ComputeShader> _ghostHaloCS;
		winrt::com_ptr<ID3D11ComputeShader> _streakPassCS;
		winrt::com_ptr<ID3D11ComputeShader> _streakAccumCS;
		winrt::com_ptr<ID3D11ComputeShader> _composeCS;

		winrt::com_ptr<ID3D11SamplerState> _borderSampler;
		std::unique_ptr<buffer::ConstantBuffer> _cb;

		std::unique_ptr<buffer::Texture2D> _threshold;
		std::unique_ptr<buffer::Texture2D> _ghostHalo;
		std::unique_ptr<buffer::Texture2D> _streakPing;
		std::unique_ptr<buffer::Texture2D> _streakPong;
		std::unique_ptr<buffer::Texture2D> _streakAccum;
		std::unique_ptr<buffer::Texture2D> _output;

		bool _produced = false;
	};
}
