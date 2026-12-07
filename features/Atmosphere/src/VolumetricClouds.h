#pragma once

#include "AtmosphereConstants.h"
#include "CloudProvider.h"
#include "Render/FullscreenPass.h"
#include "Utils/CSBuffer.h"

#include <d3d11.h>

#include <array>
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
		float windX = 0.0f, windY = 0.0f;
		float shapePeriod = 9.0f, detailPeriod = 0.8f, detailErosion = 0.35f;
		float steps = 64.0f, lightSamples = 6.0f, lightStep = 0.05f, multipleScattering = 1.0f;
		// The sky light's scale, its share at the layer's base relative to the top (no setting sets it), and the pull of
		// the coverage toward the 2D layers'.
		float ambient = 1.0f, baseLight = 0.5f, layerPull = 0.5f;
		float noiseBlur = 1.0f;  // scale of the noise filter's footprint (1: one history pixel)
		// Cloud bodies (C1): blend from the smooth coverage field to the cell map, the coverage inside the bodies and the
		// tops' scale.
		float bodies = 0.0f, bodyFill = 0.6f, bodyTop = 1.0f;
		float convection = 1.0f;  // the time of day's convection (cumulus growth)
		// The stratocumulus elements (weather framework W4.3): spacing (km, 0: none), rolls (0 round .. 1 four times as long)
		// and the wind's direction (where it blows to, world x and y).
		float cellSize = 0.0f, rolls = 0.0f, windDirX = 0.0f, windDirY = 1.0f;
		// What the precipitation does to the base (weather framework W4.4), in the layer's height fractions: the deck's base
		// ramp (0: a twentieth), the ragged fragments' band under the deck (0: none) and their coverage.
		float baseRamp = 0.0f, fragmentBand = 0.0f, fragmentCoverage = 0.0f;
		float fragments = 1.0f;     // the fragments between the bodies (scale of the fair-weather field's coverage there)
		float typeProfiles = 1.0f;  // the cloud types' own profiles and shaping
		// The middle and high cloud sheets (weather framework W3.6) draw with the cloud bodies: the altocumulus photograph,
		// the photographs' own shading; each genus's share and optical depth where thickest (altocumulus, altostratus, cirrus,
		// cirrostratus, cirrocumulus) and the textures chosen for the four in UpperGeneraTextures (altostratus, cirrus,
		// cirrostratus, cirrocumulus; kUpperGeneraFiles).
		bool sheets = false;
		float midTexture = 0.0f, highShading = 0.6f;
		std::array<float, 5> generaShare{}, generaDepth{};
		// The ice genera's pristine crystals (cirrus, cirrostratus, cirrocumulus at their UpperGenus indices).
		std::array<float, 5> generaPristine{};
		std::array<std::uint32_t, 4> generaTexture{};
		float accumulation = 0.9f;
		// The share of the clouds' optical depth the beam that lights the scene crosses (W3.6 step 3a; 1: all of it).
		float beamShare = 1.0f;
		float curl = 0.0f;                                // the swirl of the edges' detail noise (km)
		float penetration = 0.0f;                         // the light's deep share
		float skyOcclusion = 0.0f, groundBounce = 0.0f;   // the sky light's occlusion by the cloud above; the ground's albedo
		float powder = 0.0f;                              // the diffused light's build-up below a lit surface
		bool shapeNoise = false;                          // W4.A1: the cumulus cut from HDRP's Perlin-Worley noise
		bool coverageFraction = false;                    // W4.A2: the low coverage as the cloud fraction from above
		bool edgeErosion = false;                         // W4.A4: erosion in the noise's units, density pow 0.27 (Nubis 2022)
		bool noiseOutline = false;                        // W4 restart R2: the outline from the 3D noise alone (HDRP)
		bool densityCurve = false;                        // W4 restart R3: HDRP Cloudy's density curve as the cumulus profile
		bool hdrpReplica = false;                         // W4 restart R1: HDRP's cloud density as it ships
		float detailFine = 0.0f;                          // the edge noise's finer octave
		float lightErosion = 0.0f, debugView = 0.0f;      // the cheap samples' share of the mean erosion; the development view
		float skyDirection = 0.0f, edgeSharpness = 0.0f;  // the view-facing sky light's share; the edge's narrowing
		float deepTint = 0.0f;                            // the deep diffused light's turn to the sky light's colour
		bool lowSunShadows = false;                       // the surfaces' shadows down to the horizon (while the model lights the ground)
		bool cloudCellSize = false;                       // W0 review: the weather map averages a cloud's size over its cells
		std::uint32_t capture = 0;                        // development: a new value captures the next frames (CloudCapture)
		bool fullResolution = false;                      // the history at the screen's resolution (the trace at half of it), else half and a quarter
		float phase[4]{};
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
		ID3D11ShaderResourceView* layerOcclusion = nullptr;  // Cloud Shadows' cube of the game's 2D layers
	};

	// Volumetric clouds (P6, FO4/Atmosphere/VolumetricClouds.hlsli): tiling noise and a weather map generated on the
	// GPU (spread over frames), a trace into a quarter-resolution target at the deferred composite, and a composite
	// over the sky after the sky draws.
	class VolumetricClouds
	{
	public:
		// False when a shader did not compile.
		bool Create(ID3D11Device* a_device);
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
		// The world shadow map's rows (the fog's and the haze's cloud shadows), after this frame's trace.
		void RenderShadowSlice(ID3D11DeviceContext* a_context, const CloudMapView& a_view, UINT a_firstRow, UINT a_rows);
		// Fills Cloud Shadows' occlusion cube (its GetOcclusionTarget: mip 0, a_size per face) from the volumetric layer, so
		// the surfaces take its shadows; uses the last trace's parameters. False before the first trace.
		bool WriteLayerShadows(ID3D11DeviceContext* a_context, ID3D11UnorderedAccessView* a_target, UINT a_size);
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
		}
		// Recompiles every shader from disk and rebuilds the noise; false (the previous shaders stay) on a compile failure.
		bool ReloadShaders();

	private:
		bool CompileShaders();

		static constexpr UINT kShapeSize = 128;
		// 64: the third octave's Worley cells (8 per tile) span 8 texels; at 32 their trilinear creases showed as stripes.
		static constexpr UINT kDetailSize = 64;
		static constexpr UINT kWeatherSize = 512;
		// The stratocumulus elements across the weather map's tile (CloudNoiseCS.hlsl kElements): 0.5 km apart at scale 1.
		static constexpr float kElementsPerTile = 64.0f;
		// The profile map's slot in every pass that samples the density (VolumetricClouds.hlsli CloudProfileMap).
		static constexpr UINT kProfileSlot = 10;
		// HDRP's Perlin-Worley shape noise (W4.A1, CloudShapeNoise; VolumetricClouds.hlsli CloudBillowNoise), beside the profile.
		static constexpr UINT kBillowSlot = 14;
		// HDRP's Perlin erosion noise (CloudHdrpReplica; CloudNoiseCS.hlsl CS_CloudErosionNoise), its size and slot.
		static constexpr UINT kErosionSize = 32;
		static constexpr UINT kErosionSlot = 15;
		// The high layers' textures: an array of the altocumulus photographs and the cirrus one (CloudTraceCS t11).
		static constexpr UINT kHighCloudSlot = 11;
		// The ray offsets' blue-noise tile (CloudBlueNoise.h; CloudTraceCS t12, CloudJitter 2).
		static constexpr UINT kBlueNoiseSlot = 12;
		static constexpr UINT kHighCloudSlices = 4;
		// The genera without a photograph choice of their own (W3.6; CloudTraceCS t13), loaded while the sheets draw.
		static constexpr UINT kUpperGeneraSlot = 13;
		static constexpr UINT kUpperGeneraSlices = 4;
		// Loads the chosen textures when they are not the loaded ones; false while they cannot be.
		bool EnsureUpperGenera(ID3D11DeviceContext* a_context, const std::array<std::uint32_t, kUpperGeneraSlices>& a_choice);
		// The sheets' textures for a pass that reads them (bound: true; false unbinds).
		void BindSheets(ID3D11DeviceContext* a_context, bool a_bind);
		static constexpr UINT kShapeSlabs = 8;  // the shape noise builds over this many frames

		using TraceCB = CloudTraceConstants;
		using NoiseCB = CloudNoiseConstants;

		// Builds the noise over the first frames; afterwards rebuilds only the weather map when a_cellSize changes.
		bool Generate(ID3D11DeviceContext* a_context, bool a_cellSize);
		bool EnsureTargets(UINT a_width, UINT a_height, bool a_fullResolution);

		// Development (CloudCapture): the history, its depth and opacity and the trace of kCaptureFrames consecutive frames
		// copied to staging textures after the reprojection, written a frame after the last copy (raw half floats and a
		// manifest, in F4SE's user folder under FO4CommunityShaders/captures/clouds/<value>).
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

		winrt::com_ptr<ID3D11ComputeShader> _shapeCS, _billowCS, _erosionCS, _detailCS, _weatherCS, _traceCS, _coverageCS, _reprojectCS, _shadowCubeCS, _shadowMapCS;
		static constexpr UINT kCloudCubeSize = 64;
		winrt::com_ptr<ID3D11ComputeShader> _cloudCubeCS;
		// CloudHdrpReplica (W4 restart): the density kernels compiled with CLOUD_DENSITY_HDRP on first use (the trace takes
		// most of a minute to compile; nobody else pays for it).
		bool EnsureHdrpShaders();
		winrt::com_ptr<ID3D11ComputeShader> _traceHdrpCS, _shadowCubeHdrpCS, _shadowMapHdrpCS, _cloudCubeHdrpCS;
		bool _hdrpActive = false;  // this frame's density kernels are the replica's
		bool _hdrpFailed = false;  // they did not compile: the switch does nothing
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
		TraceCB _lastCB{};
		UINT _highCloudsWidth = 0;
		winrt::com_ptr<ID3D11ShaderResourceView> _upperGenera;
		std::array<std::uint32_t, kUpperGeneraSlices> _upperGeneraChoice{};
		bool _upperGeneraFailed = false;
		// The sheets in the sky ambient's 64 directions, texel 64 their opacity along the lights (CS_SheetSky; CloudTraceCS u6).
		static constexpr UINT kSheetSkyTexels = 65;
		static constexpr UINT kSheetSkySlot = 6;
		winrt::com_ptr<ID3D11ComputeShader> _sheetSkyCS;
		std::unique_ptr<buffer::Texture2D> _sheetSky;
		bool _sheetSkyValid = false;
		winrt::com_ptr<ID3D11PixelShader> _compositePS;
		std::unique_ptr<buffer::ConstantBuffer> _traceCB, _noiseCB;
		std::unique_ptr<buffer::Texture3D> _shape, _detail;
		std::unique_ptr<buffer::Texture3D> _billows;  // HDRP's Perlin-Worley (W4.A1), R8 at the shape noise's size
		std::unique_ptr<buffer::Texture3D> _erosion;  // HDRP's Perlin erosion noise (CloudHdrpReplica), R8 32^3
		// _profile: the cloud bodies' heights (R base offset, G convective strength; B, A reserved for the upper layers).
		std::unique_ptr<buffer::Texture2D> _weather, _profile, _coverage, _cloud, _depth;
		winrt::com_ptr<ID3D11ShaderResourceView> _highClouds;
		winrt::com_ptr<ID3D11ShaderResourceView> _blueNoise;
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
		UINT _shapeSlab = 0, _billowSlab = 0;
		bool _generated = false;
		bool _weatherCellSize = false;  // the weather map was built with FixCloudCellSize
		bool _traced = false;
		// SnapshotDepth's copy (the engine's format) and whether it holds this frame's depth.
		winrt::com_ptr<ID3D11Texture2D> _surfaceDepth;
		winrt::com_ptr<ID3D11ShaderResourceView> _surfaceDepthSRV;
		bool _surfaceDepthFresh = false;
		bool _surfaceDepthFailed = false;  // logged once
	};
}
