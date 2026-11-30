#pragma once

#include "CloudProvider.h"
#include "Render/FullscreenPass.h"
#include "Utils/CSBuffer.h"

#include <d3d11.h>

#include <cstdint>
#include <memory>
#include <winrt/base.h>

namespace cs::features::atmosphere
{
	// What Sky & Atmosphere hands the cloud renderer each frame (distances km, light in FO4 units).
	struct CloudFrameInputs
	{
		float coverage = 0.0f;     // the weather's coverage
		float type = 0.5f;         // 0 stratus .. 1 cumulus
		float extinction = 90.0f;  // per km at density 1
		float opacity = 1.0f;      // fades the clouds (weathers that keep their authored sky)
		float bottom = 1.5f, top = 4.0f, planetRadius = 6360.0f, maxDistance = 60.0f;
		float cameraX = 0.0f, cameraY = 0.0f, cameraZ = 0.0f;
		// The wind's drift as each texture's offset (km, wrapped to its tile on the CPU so it never jumps), and this
		// frame's drift (the history's reprojection follows the clouds).
		float weatherOffset[2]{}, shapeOffset[2]{}, detailOffset[2]{}, windDelta[2]{};
		bool fullResolution = true;  // the history at the target's resolution (4x4 blocks), else half (2x2 blocks)
		float shapePeriod = 9.0f, detailPeriod = 0.8f, detailErosion = 0.35f;
		float steps = 64.0f, lightSamples = 6.0f, lightStep = 0.05f, multipleScattering = 1.0f;
		float ambient = 1.0f, baseLight = 0.5f, layerPull = 0.5f;
		float noiseBlur = 1.0f;    // scale of the noise filter's footprint (1: one history pixel)
		float edgeSharpen = 1.0f;  // exponent on the eroded density (1 off)
		float lightingModel = 0.0f, debugView = 0.0f, powder = 0.5f;
		float tuning[4]{ 0.3f, 0.3f, 0.25f, 0.05f };
		float shafts = 1.0f, shaftDistance = 30.0f;  // crepuscular rays over the sky: strength, reach (km)  // model 2: sky light floor, multiple scattering floor, its extinction, inside toward the sun
		float phase[4]{};
		std::uint32_t frame = 0;
	};

	// The atmosphere's textures the trace reads.
	struct CloudAtmosphereViews
	{
		ID3D11ShaderResourceView* transmittance = nullptr;
		ID3D11ShaderResourceView* ambient = nullptr;
		ID3D11ShaderResourceView* layerOcclusion = nullptr;  // Cloud Shadows' cube of the game's 2D layers
		ID3D11ShaderResourceView* cloudShadowMap = nullptr;  // the world cloud shadow map (the crepuscular rays)
	};

	// Volumetric clouds (P6, FO4/Atmosphere/VolumetricClouds.hlsli): tiling noise and a weather map generated on the
	// GPU (spread over frames), a trace into a quarter-resolution target at the deferred composite, and a composite
	// over the sky after the sky draws.
	class VolumetricClouds
	{
	public:
		// False when a shader did not compile.
		bool Create(ID3D11Device* a_device);
		// Traces a quarter of the main target per axis and accumulates a half-resolution history (one texel of every 2x2
		// block per frame, the rest reprojected); false while the noise is still building.
		bool Trace(ID3D11DeviceContext* a_context, const CloudFrameInputs& a_inputs, const CloudAtmosphereViews& a_views, UINT a_width, UINT a_height);
		// Over the sky pixels of the main target, after the sky draws.
		void Composite(ID3D11DeviceContext* a_context);
		[[nodiscard]] bool Traced() const noexcept { return _traced; }
		// The world shadow map's rows (the fog's and the haze's cloud shadows), after this frame's trace.
		void RenderShadowSlice(ID3D11DeviceContext* a_context, const CloudMapView& a_view, UINT a_firstRow, UINT a_rows);
		// Fills Cloud Shadows' occlusion cube (mip 0) from the volumetric layer, so the surfaces take its shadows; uses the
		// last trace's parameters. False before the first trace.
		bool WriteLayerShadows(ID3D11DeviceContext* a_context, ID3D11Texture2D* a_cube);
		// The clouds for off-screen views (premultiplied radiance, transmittance); null until every face is built.
		[[nodiscard]] ID3D11ShaderResourceView* CloudCube() const noexcept { return _cloudCubeFaces >= 6 ? _cloudCubeSRV.get() : nullptr; }
		// This frame's history of the cloud depth (x, km) and the clouds' own opacity (y, before the fade into the sky)
		// over the main view; null when nothing was traced this frame.
		[[nodiscard]] ID3D11ShaderResourceView* CloudMask() const noexcept { return _traced && _historyValid ? _historyDepth[_historyIndex]->srv.get() : nullptr; }
		void Invalidate() noexcept
		{
			_traced = false;
			_historyValid = false;
		}
		// Recompiles every shader from disk and rebuilds the noise; false (the previous shaders stay) on a compile failure.
		bool ReloadShaders();

	private:
		bool CompileShaders();

		static constexpr UINT kShapeSize = 128;
		static constexpr UINT kDetailSize = 128;
		static constexpr UINT kDetailSlabs = 32;  // the detail noise builds over this many frames
		static constexpr UINT kWeatherSize = 512;
		static constexpr UINT kShapeSlabs = 8;  // the shape noise builds over this many frames

		struct alignas(16) TraceCB
		{
			float viewport[4];
			float shell[4];
			float weather[4];
			float wind[4];
			float noise[4];
			float march[4];
			float camera[4];
			float phase[4];
			float lighting[4];
			float temporal[4];
			float shadowMap[4];
			float motion[4];
			float shape[4];
			float tuning[4];
			float shafts[4];
		};
		static_assert(sizeof(TraceCB) == 240);
		struct alignas(16) NoiseCB
		{
			float params[4];
		};

		bool Generate(ID3D11DeviceContext* a_context);
		bool EnsureTargets(UINT a_width, UINT a_height, bool a_full);

		winrt::com_ptr<ID3D11ComputeShader> _shapeCS, _detailCS, _weatherCS, _traceCS, _coverageCS, _reprojectCS, _shadowCubeCS, _shadowMapCS;
		static constexpr UINT kCloudCubeSize = 64;
		winrt::com_ptr<ID3D11ComputeShader> _cloudCubeCS;
		winrt::com_ptr<ID3D11Texture2D> _cloudCube;
		winrt::com_ptr<ID3D11ShaderResourceView> _cloudCubeSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _cloudCubeUAV;
		UINT _cloudCubeFaces = 0;
		static constexpr UINT kOcclusionCubeSize = 64;
		winrt::com_ptr<ID3D11ComputeShader> _occlusionCopyCS;
		winrt::com_ptr<ID3D11Texture2D> _occlusionCube;
		winrt::com_ptr<ID3D11ShaderResourceView> _occlusionCubeSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _occlusionCubeUAV;
		bool _occlusionReady = false;
		ID3D11Texture2D* _layerCube = nullptr;
		winrt::com_ptr<ID3D11UnorderedAccessView> _layerCubeUAV;
		UINT _layerCubeSize = 0;
		TraceCB _lastCB{};
		winrt::com_ptr<ID3D11PixelShader> _compositePS;
		std::unique_ptr<buffer::ConstantBuffer> _traceCB, _noiseCB;
		std::unique_ptr<buffer::Texture3D> _shape, _detail;
		std::unique_ptr<buffer::Texture2D> _weather, _weatherField, _coverage, _cloud, _depth;
		winrt::com_ptr<ID3D11ComputeShader> _weatherFieldCS, _weatherHistogramCS;
		winrt::com_ptr<ID3D11Buffer> _weatherHistogram;
		winrt::com_ptr<ID3D11UnorderedAccessView> _weatherHistogramUAV;
		std::unique_ptr<buffer::Texture2D> _history[2], _historyDepth[2];
		UINT _historyIndex = 0;
		UINT _historyWidth = 0, _historyHeight = 0;
		bool _historyValid = false;
		float _lastCamera[3]{};
		std::uint32_t _temporalFrame = 0;
		winrt::com_ptr<ID3D11SamplerState> _wrapSampler;
		winrt::com_ptr<ID3D11BlendState> _blend;
		render::FullscreenPass _pass;
		UINT _width = 0, _height = 0;
		UINT _block = 2;  // history texels per trace texel along each axis
		UINT _shapeSlab = 0;
		UINT _detailSlab = 0;
		bool _generated = false;
		bool _traced = false;
	};
}
