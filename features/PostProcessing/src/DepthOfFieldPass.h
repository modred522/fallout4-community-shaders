#pragma once

#include "CameraLensModel.h"
#include "PostProcessingConstants.h"
#include "PostProcessingSettings.h"
#include "Render/FrameBuffer.h"
#include "Utils/CSBuffer.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <array>
#include <cstdint>
#include <memory>

namespace cs::features::post_processing
{
	// Linear HDR thin-lens physical diaphragm Depth of Field (PreTonemap, post-upscale).
	// Features polygonal iris bokeh, cat's-eye optical vignetting, Petzval swirl, 16x16 CoC tile dilation & early-out,
	// dialogue head lock, first-person weapon protection, and gameplay ADS/menu auto-suspend.
	// Lazily allocated; releases all GPU resources immediately when disabled (0 VRAM / 0 ms).
	class DepthOfFieldPass
	{
	public:
		bool Initialize(ID3D11Device* a_device);
		bool ReloadShaders();
		void ReleaseResources() noexcept;

		// Synchronizes vanilla DoF suppression state with whether CS DoF is active.
		void SyncVanillaSuppression(bool a_suppress) noexcept;

		// Executes the full PreTonemap HDR DoF pipeline and returns the resolved output SRV (sized to colorAlloc).
		// Returns nullptr when DoF is bypassed/inactive.
		[[nodiscard]] ID3D11ShaderResourceView* Render(
			ID3D11DeviceContext* a_context,
			const Settings& a_settings,
			const camera_lens::PhysicalCameraState& a_camera,
			const engine::WorldCameraRecord& a_cameraRecord,
			ID3D11ShaderResourceView* a_sourceSRV,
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
		bool EnsureResources(UINT a_activeWidth, UINT a_activeHeight, UINT a_colorAllocWidth, UINT a_colorAllocHeight);
		void UpdateApertureBuffer(std::uint32_t a_blades, float a_roundness);

		winrt::com_ptr<ID3D11ComputeShader> _updateFocusCS;
		winrt::com_ptr<ID3D11ComputeShader> _calculateCoCCS;
		winrt::com_ptr<ID3D11ComputeShader> _downsampleCS;
		winrt::com_ptr<ID3D11ComputeShader> _reduceColorCoCCS;
		winrt::com_ptr<ID3D11ComputeShader> _reduceColorCS;
		winrt::com_ptr<ID3D11ComputeShader> _tileFlattenCS;
		winrt::com_ptr<ID3D11ComputeShader> _tileDilateHCS;
		winrt::com_ptr<ID3D11ComputeShader> _tileDilateVCS;
		std::array<winrt::com_ptr<ID3D11ComputeShader>, 2> _farGatherCS;
		std::array<winrt::com_ptr<ID3D11ComputeShader>, 2> _nearGatherCS;
		winrt::com_ptr<ID3D11ComputeShader> _postFilterCS;
		winrt::com_ptr<ID3D11ComputeShader> _combinerCS;

		std::unique_ptr<buffer::ConstantBuffer> _cb;
		std::unique_ptr<buffer::StructuredBuffer> _apertureSamples;

		std::unique_ptr<buffer::Texture2D> _focusCurr;
		std::unique_ptr<buffer::Texture2D> _focusPrev;
		std::unique_ptr<buffer::Texture2D> _cocFull;
		std::unique_ptr<buffer::Texture2D> _preBlurHalf;
		std::unique_ptr<buffer::Texture2D> _cocHalf;
		std::array<std::unique_ptr<buffer::Texture2D>, 3> _gatherColor;
		std::array<std::unique_ptr<buffer::Texture2D>, 3> _gatherCoC;
		std::unique_ptr<buffer::Texture2D> _tileCoC;
		std::unique_ptr<buffer::Texture2D> _tileCoCTmp;
		std::unique_ptr<buffer::Texture2D> _tileCoCDilated;
		std::unique_ptr<buffer::Texture2D> _farBlurred;
		std::unique_ptr<buffer::Texture2D> _nearBlurred;
		std::unique_ptr<buffer::Texture2D> _farFiltered;
		std::unique_ptr<buffer::Texture2D> _nearFiltered;
		std::unique_ptr<buffer::Texture2D> _output;

		std::uint32_t _cachedBlades = 0u;
		float _cachedRoundness = -1.0f;
		bool _resetFocus = true;
		bool _vanillaSuppressed = false;
		std::uint32_t _savedForceNoBokeh = 0u;
	};
}
