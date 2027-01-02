#pragma once

#include "AtmosphereConstants.h"
#include "Render/FullscreenPass.h"
#include "Utils/CSBuffer.h"

#include <d3d11.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>
#include <winrt/base.h>

namespace cs::util
{
	struct PrewarmShaderSpec;
}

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
		float windX = 0.0f, windY = 0.0f;
		float steps = 48.0f, lightSamples = 6.0f, lightStep = 0.05f, multipleScattering = 1.0f;
		// The sky light's scale and its share at the layer's base relative to the top (no setting sets it).
		float ambient = 1.0f, baseLight = 0.5f;
		float noiseBlur = 1.0f;  // scale of the noise filter's footprint (1: one history pixel)
		// The middle and high cloud sheets (weather framework W3.6): the altocumulus photograph, the photographs' own
		// shading; each genus's share and optical depth where thickest (altocumulus, altostratus, cirrus, cirrostratus,
		// cirrocumulus) and the textures chosen for the four in UpperGeneraTextures (kUpperGeneraFiles).
		float midTexture = 0.0f, highShading = 0.6f;
		std::array<float, 5> generaShare{}, generaDepth{};
		// The ice genera's pristine crystals (cirrus, cirrostratus, cirrocumulus at their UpperGenus indices).
		std::array<float, 5> generaPristine{};
		std::array<std::uint32_t, 4> generaTexture{};
		float accumulation = 0.9f;
		// The share of the clouds' optical depth the beam that lights the scene crosses (W3.6 step 3a; 1: all of it).
		float beamShare = 1.0f;
		float groundBounce = 0.0f;                    // the ground's albedo
		float lightErosion = 1.0f, debugView = 0.0f;  // 3D erosion on near light segments; development view
		float skyDirection = 1.0f;                    // the view-facing sky light's share
		float deepTint = 0.0f;                        // the deep diffused light's turn to the sky light's colour
		float ambientAO = 0.5f;                       // sky light occlusion (Nubis 2022 sqrt(1 - field))
		float volumeScale = 1.0f;                     // volumetric cloud horizontal reference scale (fixed at 1.4 / 0.6 km)
		float volumeDensity = 0.0f;                   // volumetric cloud FinalDensity (0..2.05) mapped from Description coverage
		float volumeErosion = 1.2f;                   // 128^3 cellular erosion intensity (default 1.2)
		float volumeWisps = 0.24f;                    // 32^3 cellular HF wisps amount (default 0.24)
		float volumeFloorVariation = 1.0f;            // multiplier on cloud base unevenness (default 1.0)
		float volumeMacroVariation = 0.16f;           // large-scale coverage macro variation gain (default 0.16)
		float volumePosX = 0.0f, volumePosY = 0.0f, volumeEvolutionZ = 0.0f, volumeVerticalUV = 0.0f;
		bool lowSunShadows = false;   // the surfaces' shadows down to the horizon (while the model lights the ground)
		std::uint32_t capture = 0;    // development: a new value captures the next frames (CloudCapture)
		bool fullResolution = false;  // the history at the screen's resolution (the trace at half of it), else half and a quarter
		bool lightningEnabled = false;
		bool lightningActive = false;
		std::uint32_t lightningStrikeId = 0;
		float phase[4]{};
		std::array<float, 3> particulateTint{ 1.0f, 1.0f, 1.0f };
		std::uint32_t frame = 0;
	};

	// The atmosphere's textures the trace reads.
	struct CloudAtmosphereViews
	{
		ID3D11ShaderResourceView* transmittance = nullptr;
		ID3D11ShaderResourceView* ambient = nullptr;
		// The fog consumers' other lookups (FO4/Atmosphere/Fog.hlsli; null while missing): the air and the fog over the
		// clouds under the cloud deck model (CloudTraceCS.hlsl AirOver).
		ID3D11ShaderResourceView* skyView = nullptr;
		ID3D11ShaderResourceView* aerial = nullptr;
		ID3D11ShaderResourceView* froxel = nullptr;
		ID3D11ShaderResourceView* skyFog = nullptr;
		ID3D11ShaderResourceView* farFog = nullptr;
		ID3D11ShaderResourceView* skyShadow = nullptr;
	};

	// Volumetric clouds (P6, FO4/Atmosphere/VolumetricClouds.hlsli): tiling noise and a weather map generated on the
	// GPU (spread over frames), a trace into a quarter-resolution target at the deferred composite, and a composite
	// over the sky after the sky draws.
	class VolumetricClouds
	{
	public:
		static void CollectStartupShaders(std::vector<cs::util::PrewarmShaderSpec>& a_out);
		// False when a shader did not compile.
		bool Create(ID3D11Device* a_device);
		~VolumetricClouds();
		// The high layers' photographic textures; false leaves the layers off.
		bool LoadHighClouds(ID3D11Device* a_device);
		// Traces a quarter of the main target per axis and accumulates a half-resolution history (one texel of every 2x2
		// block per frame, the rest reprojected); false while the noise is still building.
		bool Trace(ID3D11DeviceContext* a_context, const CloudFrameInputs& a_inputs, const CloudAtmosphereViews& a_views, UINT a_width, UINT a_height);
		// Copies the main depth as the surfaces left it, before the sky draws (at the deferred composite, after this frame's
		// trace), for the composite: the moon's mask writes depth a few steps short of 1 over its disc, to hide the stars
		// behind it, and the clouds cover the moon. Called only while the moon can be on screen.
		void SnapshotDepth(ID3D11DeviceContext* a_context);
		// Over the sky pixels of the main target, after the sky draws.
		void Composite(ID3D11DeviceContext* a_context);
		[[nodiscard]] bool Traced() const noexcept { return _traced; }
		// Renders the light-space 3-channel Beer Shadow Map (UE 5.6 VolumetricCloud.usf) directly from a_inputs
		// before RenderFog so AirOver, Sky, Aerial and FarFog all see this frame's exact cloud silhouettes.
		bool RenderBeerShadowMap(ID3D11DeviceContext* a_context, const CloudFrameInputs& a_inputs, ID3D11Buffer* a_bsmCB, ID3D11UnorderedAccessView* a_uav, UINT a_size);
		// Camera-centered 64x64x6 R16_FLOAT occlusion cube directly bound to t25 (CloudShadowsTexture) for deferred
		// surfaces and water without a per-frame 2D capture or copy pass.
		[[nodiscard]] ID3D11ShaderResourceView* OcclusionCubeSRV() const noexcept { return _occlusionReady ? _occlusionCubeSRV.get() : nullptr; }
		// The clouds for off-screen views (premultiplied radiance, transmittance); null until every face is built.
		[[nodiscard]] ID3D11ShaderResourceView* CloudCube() const noexcept { return _cloudCubeFaces >= 6 ? _cloudCubeSRV.get() : nullptr; }
		// This frame's history of the cloud depth (x, km) and the clouds' own opacity (y, before the fade into the sky)
		// over the main view; null when nothing was traced this frame.
		[[nodiscard]] ID3D11ShaderResourceView* CloudMask() const noexcept { return _traced && _historyValid ? _historyDepth[_historyIndex]->srv.get() : nullptr; }
		// This frame's history over the main view (premultiplied radiance, transmittance), which the composite draws over
		// the sky; null when nothing was traced this frame.
		[[nodiscard]] ID3D11ShaderResourceView* CloudHistory() const noexcept { return _traced && _historyValid ? _history[_historyIndex]->srv.get() : nullptr; }
		// The middle and high sheets in the sky ambient's directions and their opacity along the lights, as the last trace drew
		// them (CS_SheetSky, W3.6), for the next frame's ambient (LutCS.hlsl SheetSky); null when it did not.
		[[nodiscard]] ID3D11ShaderResourceView* SheetSky() const noexcept { return _sheetSkyValid ? _sheetSky->srv.get() : nullptr; }
		// Also drops the occlusion cube and the off-screen cloud cube, so no old shadows or reflections follow a cut.
		void Invalidate() noexcept
		{
			_traced = false;
			_historyValid = false;
			_occlusionReady = false;
			_cloudCubeFaces = 0;
			_sheetSkyValid = false;
			_lightningHistoryValid = false;
			_lastLightningStrikeId = 0;
			_lightningActiveThisFrame = false;
			_cloudCubeHadLightning = false;
		}
		// Recompiles every shader from disk and rebuilds the noise; false (the previous shaders stay) on a compile failure.
		bool ReloadShaders();

		[[nodiscard]] bool HasCloudVolumes() const noexcept { return _cloudVolumesLoaded; }
		[[nodiscard]] std::uint64_t GetVramBytes() const noexcept { return _allocatedVramBytes.load(std::memory_order_relaxed); }

	private:
		void UpdateVramBytes() noexcept;
		bool CompileShaders();

		static constexpr UINT kWeatherSize = 512;
		// The high layers' textures: an array of the altocumulus photographs (CloudTraceCS t11).
		static constexpr UINT kHighCloudSlot = 11;
		// The ray offsets' blue-noise tile (CloudBlueNoise.h; CloudTraceCS t12).
		static constexpr UINT kBlueNoiseSlot = 12;
		static constexpr UINT kHighCloudSlices = 4;
		// The genera without a photograph choice of their own (W3.6; CloudTraceCS t13), loaded while the sheets draw.
		static constexpr UINT kUpperGeneraSlot = 13;
		static constexpr UINT kUpperGeneraSlots = 4;
		static constexpr UINT kUpperGeneraSlices = 8;  // 4 genera x 2 variants preloaded once (zero transition stalls)
		// Procedural volumetric cloud DX10 DDS textures (Data/Shaders/FO4/Atmosphere/CloudVolumes, VolumetricClouds.hlsli t18-t21):
		// cloud_formation (256x256x128 RG8), cloud_shape_128 (128^3 RGBA8), cloud_detail_32 (32^3 R8), cloud_profile (64x256 RGBA8).
		static constexpr UINT kCloudFormationSlot = 18;
		static constexpr UINT kCloudShape128Slot = 19;
		static constexpr UINT kCloudDetail32Slot = 20;
		static constexpr UINT kCloudProfileSlot = 21;
		// Preloads all 8 upper-genus texture variants asynchronously into a single Texture2DArray (zero frame hitch).
		void StartUpperGeneraAsync(ID3D11Device* a_device);
		bool EnsureUpperGenera(ID3D11DeviceContext* a_context);
		// The sheets' textures for a pass that reads them (bound: true; false unbinds).
		void BindSheets(ID3D11DeviceContext* a_context, bool a_bind);
		// Loads the procedural 3D cloud volumes and 2D profile DX10 DDS textures once on first trace (graceful fallback if absent).
		bool LoadCloudVolumes(ID3D11DeviceContext* a_context);
		// Binds or unbinds the cloud volume textures (t18-t21) for every pass that samples Clouds::Density.
		void BindCloudVolumes(ID3D11DeviceContext* a_context, bool a_bind);

		using TraceCB = CloudTraceConstants;
		using NoiseCB = CloudNoiseConstants;

		// Builds the middle/high sheet weather map once on the GPU.
		bool Generate(ID3D11DeviceContext* a_context);
		bool EnsureTargets(UINT a_width, UINT a_height, bool a_fullResolution);
		// Lazily allocates R16F lightning glow trace & history targets only when CloudLightning is enabled.
		bool EnsureLightningTargets();

		// Development (CloudCapture): the history, its depth and opacity and the trace of kCaptureFrames consecutive frames
		// copied to staging textures after the reprojection, written a frame after the last copy (raw half floats and a
		// manifest, in F4SE's user folder under CommonwealthShaders/captures/clouds/<value>).
		static constexpr UINT kCaptureFrames = 16;
		struct CaptureFrame
		{
			winrt::com_ptr<ID3D11Texture2D> history, historyDepth, trace;
			float phase[2]{};
			float wind[2]{};
			double time = 0.0;
		};
		void Capture(ID3D11DeviceContext* a_context, std::uint32_t a_request);
		void WriteCapture(ID3D11DeviceContext* a_context);
		std::array<CaptureFrame, kCaptureFrames> _capture{};
		std::uint32_t _captureRequest = 0;
		UINT _captureCount = 0;
		bool _capturing = false;

		winrt::com_ptr<ID3D11ComputeShader> _weatherCS, _traceCS, _reprojectCS, _shadowCubeCS, _beerShadowMapCS;
		static constexpr UINT kCloudCubeSize = 256;
		winrt::com_ptr<ID3D11ComputeShader> _cloudCubeCS;
		winrt::com_ptr<ID3D11Texture2D> _cloudCube;
		winrt::com_ptr<ID3D11ShaderResourceView> _cloudCubeSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _cloudCubeUAV;
		UINT _cloudCubeFaces = 0;
		static constexpr UINT kOcclusionCubeSize = 64;
		winrt::com_ptr<ID3D11Texture2D> _occlusionCube;
		winrt::com_ptr<ID3D11ShaderResourceView> _occlusionCubeSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _occlusionCubeUAV;
		bool _occlusionReady = false;
		TraceCB _lastCB{};
		UINT _highCloudsWidth = 0;
		winrt::com_ptr<ID3D11ShaderResourceView> _upperGenera;
		winrt::com_ptr<ID3D11ShaderResourceView> _upperGeneraStaged;
		std::atomic<std::uint8_t> _upperGeneraState{ 0u };  // 0=idle, 1=loading, 2=ready, 3=failed
		std::jthread _upperGeneraThread;
		// The sheets in the sky ambient's 64 directions, texel 64 their opacity along the lights (CS_SheetSky; CloudTraceCS u6).
		static constexpr UINT kSheetSkyTexels = 65;
		static constexpr UINT kSheetSkySlot = 6;
		winrt::com_ptr<ID3D11ComputeShader> _sheetSkyCS;
		std::unique_ptr<buffer::Texture2D> _sheetSky;
		bool _sheetSkyValid = false;
		winrt::com_ptr<ID3D11PixelShader> _compositePS;
		std::unique_ptr<buffer::ConstantBuffer> _traceCB, _noiseCB;
		std::unique_ptr<buffer::Texture2D> _weather, _cloud, _depth;
		winrt::com_ptr<ID3D11ShaderResourceView> _cloudFormationSRV, _cloudShape128SRV, _cloudDetail32SRV, _cloudProfileSRV;
		bool _cloudVolumesLoaded = false;
		bool _cloudVolumesLoadAttempted = false;
		winrt::com_ptr<ID3D11ShaderResourceView> _highClouds;
		winrt::com_ptr<ID3D11ShaderResourceView> _blueNoise;
		std::unique_ptr<buffer::Texture2D> _history[2], _historyDepth[2];
		std::unique_ptr<buffer::Texture2D> _lightningTrace, _lightningHistory[2];
		bool _lightningHistoryValid = false;
		std::uint32_t _lastLightningStrikeId = 0;
		bool _lightningActiveThisFrame = false;
		bool _cloudCubeHadLightning = false;
		UINT _historyIndex = 0;
		UINT _historyWidth = 0, _historyHeight = 0;
		bool _historyValid = false;
		float _lastCamera[3]{};
		std::uint32_t _temporalFrame = 0;
		winrt::com_ptr<ID3D11SamplerState> _wrapSampler;
		winrt::com_ptr<ID3D11BlendState> _blend;
		render::FullscreenPass _pass;
		UINT _width = 0, _height = 0;
		bool _generated = false;
		bool _traced = false;
		// SnapshotDepth's copy (the engine's format) and whether it holds this frame's depth.
		winrt::com_ptr<ID3D11Texture2D> _surfaceDepth;
		winrt::com_ptr<ID3D11ShaderResourceView> _surfaceDepthSRV;
		bool _surfaceDepthFresh = false;
		bool _surfaceDepthFailed = false;  // logged once
		std::atomic_uint64_t _allocatedVramBytes{ 0 };
	};
}
