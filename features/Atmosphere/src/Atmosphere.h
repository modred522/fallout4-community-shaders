#pragma once

#include "AtmosphereConstants.h"
#include "AtmosphereSettings.h"
#include "Celestial.h"
#include "CloudProvider.h"
#include "Feature.h"
#include "FeatureCategories.h"
#include "FrameScheduler.h"
#include "ShaderDefines.h"
#include "Utils/CSBuffer.h"
#include "VolumetricClouds.h"
#include "World/Weather/Block.h"

#include <DirectXMath.h>
#include <d3d11.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <winrt/base.h>

namespace cs::features
{
	// Sky & Atmosphere: one physically based pipeline for the sky, aerial perspective, fog and volumetric light.
	// Phase 1: the Hillaire 2020 atmosphere LUTs and the sky shader consumer (dome, sun, moon, stars, clouds).
	class Atmosphere : public ShaderFeature<atmosphere_shader::kShaderDefines>
	{
	public:
		using Settings = atmosphere::Settings;

		static Atmosphere* GetSingleton();

		std::string_view GetName() const override { return "Atmosphere"; }
		std::string_view GetDisplayName() const override { return "Sky & Atmosphere"; }
		std::string GetCategory() const override { return FeatureCategories::kLighting; }
		std::string GetFeatureSummary() const override
		{
			return "Physically based sky from atmospheric scattering, with the sun, moon, stars and clouds lit through the same atmosphere.";
		}

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device) override;
		bool ReloadShaders(std::string& a_error) override;
		void OnEnabledChanged(bool a_enabled) noexcept override;
		void OnRuntimeQuarantined(std::string_view a_phase, std::string_view a_reason) noexcept override;
		void DrawSettings() override;
		bool HasDebugUI() const override { return true; }
		void DrawDebug() override;
		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink& a_sink) const override;
		void WriteSharedData(cs::render::SharedFeatureDataCB&, cs::render::FO4SharedDataCB& a_fo4) override;
		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }
		weather::Profiles* GetWeatherProfiles() override { return &_weather; }

	private:
		using F4 = DirectX::XMFLOAT4;
		using Params = std::array<F4, ATMOSPHERE_ROW_COUNT>;

		static constexpr UINT kTransmittanceWidth = 256;
		static constexpr UINT kTransmittanceHeight = 64;
		static constexpr UINT kMultiScatteringSize = 32;
		static constexpr UINT kMultiScatteringAxis = 8;
		static constexpr UINT kSkyViewWidth = 192;
		static constexpr UINT kSkyViewHeight = 108;
		static constexpr UINT kSkyViewSlices = 2;

		using LutCB = atmosphere::LutConstants;

		// Engine inputs gathered each frame on the render thread.
		struct Inputs
		{
			DirectX::XMFLOAT3 sunDir{ 0.0f, 0.0f, 1.0f };
			DirectX::XMFLOAT3 moonDir{ 0.0f, 0.0f, -1.0f };
			bool moonVisible = false;
			// The billboards' fades (the game's and Sky Sync's: the sun's disc property, the moon mesh's blend alpha) and the
			// moon disc's angular radius (radians), for the camera's glare.
			float sunFade = 0.0f;
			float moonFade = 0.0f;
			float moonRadius = 0.0f;
			float cameraAltitudeKm = 0.01f;
			// The sky's sun and moon above the atmosphere (luminance, FO4 light units): the climate's sun (ReadFixedSun) and the
			// moon from it; 0 until the climate's sun is first read.
			float sunIlluminance = 0.0f;
			float moonIlluminance = 0.0f;
			// The description's visibility at this time of day, against the climate's clear sky (the haze is one over it).
			float visibility = 1.0f;
			// The weather's fog as an exponential height fog (blended through transitions and day and night).
			float fogSigma = 0.0f;          // per km
			float fogVeil = 0.0f;           // optical depth of the near veil (FitFog)
			float cloudCoverage = 0.0f;     // the weather's volumetric cloud coverage
			float cloudType = 0.5f;         // 0 stratus .. 1 cumulus
			float cloudAltocumulus = 0.0f;  // the weather class's high layers' shares
			float cloudCirrus = 0.0f;
			// The middle and high clouds by genus (High clouds by genus, W3.6; cs::weather::UpperGenera): each genus's share and
			// optical depth where thickest, through the transition.
			std::array<float, 5> cloudGeneraShare{}, cloudGeneraDepth{}, cloudGeneraPristine{};
			float cloudBase = 1.5f;                        // km, the weather class's cloud layer
			float cloudThickness = 2.5f;                   // km
			float cloudDensity = 200.0f;                   // per km
			std::string cloudTemplate, cloudLastTemplate;  // the weather's template and its transition's, for the menu and the log
			float cloudSuppress = 0.0f;                    // 1 for weathers that keep their 2D layers (kept, fog, rain, snow)
			float cameraZKm = 0.0f;                        // the camera's world z, unclamped (the fog's height reference)
			std::uint32_t weatherID = 0;                   // for the log
			float fogVeilStart = 0.0f;                     // km
			float fogVeilWidth = 1.0f;                     // km
			float fogFloor = 1.0f;                         // density share that does not fall off with height
			float fogBase = 0.0f;                          // km
			float fogInverseHeight = 1.0f;                 // per km
			float fogMaxOpacity = 1.0f;
			float fogSkyDistance = 0.0f;    // km
			float fogLayerSigma = 0.0f;     // the fog layer's droplets, per km (ModelFog)
			float fogLayerDepth = 0.0f;     // km above the camera
			atmosphere::Aerosol aerosol{};  // the description's (ModelFog), for the sky's Mie and the world's haze
			bool aerosolFromDescription = false;
			DirectX::XMFLOAT3 authoredFog{};
			bool interior = false;
			float weatherHaze = 1.0f;
			// The authored sky's share the weather keeps (covered, kept, or grey in the authored upper sky color's
			// saturation), WeatherSkyBlend's of the covered and grey part; 1 indoors.
			float weatherSkyBlend = 0.0f;
			// The part of it that keeps the authored colours whatever CoveredSkyGrey says: the kept weathers' (the
			// description's AuthoredSky: radiation storms, dust), blended through the transition; 1 indoors.
			float keptSkyBlend = 0.0f;
			// The cloud deck under CloudDeckSky (BuildParams; CloudDeck.h): its share of the sky and its optical depth.
			float deckShare = 0.0f;
			float deckOpticalDepth = 0.0f;
			float skySaturation = 0.0f;
			float lightZ = 0.0f;
			float gameHour = 0.0f;
			// Climate sunrise and sunset windows (hours) and the sky sun's lift (radians) they imply.
			float sunriseBegin = 5.0f;
			float sunriseEnd = 7.0f;
			float sunsetBegin = 18.0f;
			float sunsetEnd = 20.0f;
			float twilightLift = 0.0f;
			// Mean sky luminance: the physical estimate, the one the game's ambient implies, and the smoothed scale.
			float physicalLuminance = 0.0f;
			float ambientSkyLuminance = 0.0f;
			float brightnessScale = 1.0f;
			// CloudLitSun: the scale it asks of the ground's sunlight (1 off), and what Sky Sync did to the light at its last
			// color update (the fog takes it, the sky's calibration takes it back out).
			float groundSunScale = 1.0f;
			float groundSunGain = 1.0f;
			bool groundSunFromModel = false;   // GroundSunFromModel in effect this frame (W3.4)
			bool groundMoonFromModel = false;  // GroundMoonFromModel in effect this frame (W3.5)
		};

		Atmosphere() = default;

		std::string_view GetRegistrationFailureMessage() const override { return "Sky & Atmosphere could not register its sky shader define."; }

		bool CanRun() const noexcept { return _registrationsReady && IsEnabled() && !_failed; }
		bool CreateResources(ID3D11Device* a_device);
		// Every atmosphere pass but the clouds'; at a reload, all or nothing.
		bool CompilePasses();
		void OnFrame();
		void UpdateInputs();
		// The climate's sun above the atmosphere (W2.5 step 2; AtmosphereWeather.cpp), the sky's sun and its moon. valid is
		// false when the climate or the clear-sky reference is unknown.
		struct FixedSunReading
		{
			bool valid = false;
			float illuminance = 0.0f;  // the sky's sun above the atmosphere: top times factor
			float top = 0.0f;          // the climate's clear-sky value
			float factor = 1.0f;       // the weather's grey factor
			float noonZ = 0.0f;        // the climate's noon sun height
			float moonTop = 0.0f;      // the climate's clear night as the full moon above the atmosphere (MoonFromClearNight)
			float moonEv = 0.0f;       // that moon over the real full moon (the sun's top at its share), in EV
			const RE::TESWeather* reference = nullptr;
		};
		[[nodiscard]] FixedSunReading ReadFixedSun() const;
		Params BuildParams();
		void RenderLuts(ID3D11DeviceContext* a_context, const Params& a_params);
		// The sky consumers' textures (FO4/Atmosphere/Fog.hlsli and Sky.hlsli) at their slots, for the frame's draws or, at
		// a cube capture, the reflection cube's.
		struct ConsumerViews
		{
			std::array<ID3D11ShaderResourceView*, 4> sky{};     // cs::render::kAtmosphereSkySlot
			std::array<ID3D11ShaderResourceView*, 2> froxel{};  // kAtmosphereFroxelSlot
			std::array<ID3D11ShaderResourceView*, 2> clouds{};  // kAtmosphereCloudSlot
		};
		[[nodiscard]] ConsumerViews GetConsumerViews(bool a_cubeCapture) const;
		void BindConsumers(ID3D11DeviceContext* a_context);
		// PreDeferredComposite, once the frame's camera is set: the volumetric clouds, the fog, then the bright sources.
		void OnPreComposite();
		// The aerial perspective volume, the fog's cloud map and sky cube, and the froxel volume.
		void RenderFog();

		settings::LiveSettings<atmosphere::kSchema> _live;
		// The settings a weather overrides (kWeatherVariables), over these settings. The clouds' amounts come from the weather
		// core's description (weather::CurrentDescription).
		weather::Block<std::remove_cv_t<decltype(atmosphere::kSchema)>> _weather{ "atmosphere", atmosphere::kSchema, atmosphere::kWeatherVariables,
			{ .art = atmosphere::kWeatherArtVariables, .oldPaths = atmosphere::kWeatherOldPaths } };
		// This frame's settings: the live settings under the weather's overrides outdoors, evaluated at the start of OnFrame;
		// everything that renders reads these. The menu edits the live settings.
		Settings _frameSettings{};
		const Settings& _settings = _frameSettings;

		bool _failed = false;
		winrt::com_ptr<ID3D11ComputeShader> _transmittanceCS, _multiScatteringCS, _skyViewCS, _ambientCS, _aerialCS;
		static constexpr UINT kAerialSize = 32;
		// Aerial perspective reach (km): FO4's farthest LOD views stay within it.
		static constexpr float kAerialDistance = 24.0f;
		// The ambient texture's texels (LutCS.hlsl CS_SkyAmbient).
		static constexpr UINT kAmbientTexels = 9;
		std::unique_ptr<buffer::Texture2D> _ambient;
		winrt::com_ptr<ID3D11Texture3D> _aerial;
		winrt::com_ptr<ID3D11ShaderResourceView> _aerialSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _aerialUAV;
		bool _ambientValid = false;  // render thread only, as everything that reads it (BuildParams, BindConsumers)
		std::atomic_bool _aerialValid{ false };

		// Froxel volume: two scattering volumes (this frame, last frame) and the integrated one.
		using FroxelCB = atmosphere::FroxelConstants;
		bool EnsureFroxels(UINT a_width, UINT a_height);
		void RenderFroxels(ID3D11DeviceContext* a_context, UINT a_width, UINT a_height);
		void AdaptFroxels();
		// A load, a teleport or a jump of the game's time: histories restart and the smoothed values snap.
		void ResetHistory() noexcept;
		winrt::com_ptr<ID3D11ComputeShader> _injectCS, _integrateCS;
		std::unique_ptr<buffer::ConstantBuffer> _froxelCB;
		std::array<winrt::com_ptr<ID3D11Texture3D>, 2> _scattering;
		std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 2> _scatteringSRV;
		std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, 2> _scatteringUAV;
		winrt::com_ptr<ID3D11Texture3D> _integrated;
		winrt::com_ptr<ID3D11ShaderResourceView> _integratedSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _integratedUAV;
		std::array<UINT, 3> _froxelDims{};
		UINT _froxelTile = 0;
		std::uint32_t _scatteringIndex = 0;
		bool _historyValid = false;
		std::atomic_bool _froxelValid{ false };
		// Adaptive quality: extra pixels per tile over the preset, and frames since the last change.
		UINT _adaptiveExtra = 0;
		std::uint32_t _adaptFrames = 0;
		float _froxelMs = 0.0f;
		DirectX::XMFLOAT3 _windOffset{};
		std::uint32_t _froxelFrame = 0;
		std::uint32_t _cloudFrame = 0;  // the clouds' march offsets (CloudFrameInputs::frame)
		std::uint32_t _snapFrames = 0;  // frames the smoothed values still snap after ResetHistory
		float _lastGameHour = -1.0f;
		std::array<float, 4> _fogScaleLog{};
		std::uint32_t _lastFrame = ~0u;

		// Volumetric clouds (P6, VolumetricClouds.h): traced at the deferred composite, composited after the sky.
		void RenderClouds();
		std::unique_ptr<atmosphere::VolumetricClouds> _volumetricClouds;
		// How much the volumetric clouds replace the game's 2D cloud layers (0 none .. 1 all), decided once a frame by the
		// trace (CloudReplaceLayers, the clouds' opacity) and read through CloudLayersReplaced by everything that follows
		// it: the sky shader's layer visibility (ATMOSPHERE_ROW_LAYERS, a frame later), the surfaces' shadows
		// (WriteLayerShadows) and the clouds in the reflection cube. W2's authority table takes the decision over.
		std::atomic<float> _cloudLayersReplaced{ 0.0f };
		[[nodiscard]] float CloudLayersReplaced() const noexcept { return _cloudLayersReplaced.load(std::memory_order_relaxed); }
		std::array<float, 3> _groundSunLight{};   // GroundSunFromModel's light (linear, as the deferred sun pass takes it)
		float _skySunZ = 1.0f;                    // the sky's sun's height at the last parameter build, which that light takes
		std::array<float, 3> _groundMoonLight{};  // GroundMoonFromModel's light (linear, as the deferred sun pass takes it)
		float _skyMoon = 0.0f;                    // the sky's moon above the atmosphere at the last parameter build
		// AmbientFromModel (W3.5 step 1): the ambient texture read back kAmbientLatency frames later without waiting (its
		// eight texels' four half floats), and the six axes' colours Sky Sync last got (+x, -x, +y, -y, +z, -z; rgb).
		static constexpr std::size_t kAmbientLatency = 3;
		std::array<winrt::com_ptr<ID3D11Texture2D>, kAmbientLatency> _ambientStaging;
		std::array<bool, kAmbientLatency> _ambientPending{};
		std::size_t _ambientSlot = 0;
		std::array<float, 32> _ambientRead{};
		bool _ambientReadValid = false;
		bool _modelAmbientActive = false;
		std::array<float, 18> _modelAmbient{};
		void ReadBackAmbient(ID3D11DeviceContext* a_context);
		bool _cloudMapVolumetric = false;
		float _cloudWindX = 0.0f, _cloudWindY = 0.0f;
		// The sun's and moon's light that reaches the camera, for Post Processing's glare: the
		// sources from the frame's parameters, the game's 2D layers' share at the post-deferred prepass (before the
		// volumetric clouds take Cloud Shadows' cube over), the rest once the clouds and the fog are rendered.
		void UpdateBrightSources();
		std::unique_ptr<atmosphere::celestial::BrightSources> _brightSources;
		std::array<atmosphere::celestial::Source, 2> _celestialSources{};
		// The sun's last logged heading and elevation (degrees; test tooling).
		float _loggedSunHeading = -1000.0f, _loggedSunElevation = -1000.0f;
		float _loggedMoonHeading = -1000.0f, _loggedMoonElevation = -1000.0f;
		float _loggedMoonRadius = -1.0f;  // radians

		// Sky-matched fog cube: the host's sky reflection cube blurred into 32^2 faces with mips (SkyFogCS.hlsl).
		static constexpr UINT kSkyFogSize = 32;
		static constexpr UINT kSkyFogMips = 6;
		using SkyFogCB = atmosphere::SkyFogConstants;
		void UpdateSkyFog(ID3D11DeviceContext* a_context);
		bool _skyCubeConsumer = false;
		winrt::com_ptr<ID3D11ComputeShader> _skyFogCS;
		std::unique_ptr<buffer::ConstantBuffer> _skyFogCB;
		winrt::com_ptr<ID3D11Texture2D> _skyFog;
		winrt::com_ptr<ID3D11ShaderResourceView> _skyFogSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _skyFogUAV;
		std::atomic_bool _skyFogValid{ false };
		// The cube's weight in the fog: eases toward 1 while the cube is valid and toward 0 otherwise, so the fog color
		// does not jump when the host cube drops out (a teleport, a cell change) or comes back.
		std::atomic<float> _skyFogWeight{ 0.0f };
		std::uint32_t _skyFogMissing = 0;
		static constexpr std::uint32_t kSkyFogGraceFrames = 90;
		atmosphere::FrameScheduler::Task _skyFogTask{ .name = "SkyFogCube", .policy = atmosphere::FrameScheduler::Policy::kInterval, .interval = 2 };

		// Cloud shadow map (P5): written in slices by the active provider, read by the froxels and the aerial perspective.
		static constexpr UINT kCloudMapSize = 256;
		static constexpr float kCloudMapExtent = 32.0f * 70000.0f;  // 32 km across
		void UpdateCloudMap(ID3D11DeviceContext* a_context);
		// Gives back what the ground's sun switches (GroundSunTint, CloudLitSun) asked of Sky Sync and Cloud Shadows, while
		// this feature does not run.
		void ReleaseGroundSun() noexcept;
		// CloudLitSun (W2 七.2 item 3c): Cloud Shadows' mean occlusion and the mean of its square over 8 km around the camera,
		// as the ground's lighting looks it up, read back kCloudMeanLatency frames later without waiting.
		void UpdateCloudOcclusionMean();
		static constexpr std::size_t kCloudMeanLatency = 3;
		winrt::com_ptr<ID3D11ComputeShader> _cloudMeanCS;
		std::unique_ptr<buffer::ConstantBuffer> _cloudMeanCB;
		winrt::com_ptr<ID3D11Buffer> _cloudMeanBuffer;
		winrt::com_ptr<ID3D11UnorderedAccessView> _cloudMeanUAV;
		std::array<winrt::com_ptr<ID3D11Buffer>, kCloudMeanLatency> _cloudMeanStaging;
		std::array<bool, kCloudMeanLatency> _cloudMeanPending{};
		std::size_t _cloudMeanSlot = 0;
		// The latest readback (negative: none, off), smoothed in UpdateInputs; the field's contrast (0 even, 1 all or nothing)
		// and the shadow opacity CloudLitSun asks of Cloud Shadows.
		std::atomic<float> _cloudOcclusionRead{ -1.0f };
		std::atomic<float> _cloudOcclusionSquareRead{ 0.0f };
		float _cloudOcclusion = 0.0f;
		float _cloudOcclusionSquare = 0.0f;
		float _cloudContrast = 0.0f;
		float _cloudLitOpacity = 0.0f;
		FixedSunReading _fixedSun;         // the climate's sun this frame (UpdateInputs)
		bool _cloudOcclusionFresh = true;  // the next reading is taken as it is
		std::unique_ptr<atmosphere::CloudProvider> _cloudProvider;
		std::unique_ptr<buffer::Texture2D> _cloudMap;
		float _cloudOriginX = 0.0f, _cloudOriginY = 0.0f;
		bool _cloudMapValid = false;
		std::atomic_bool _cloudMapReady{ false };
		atmosphere::FrameScheduler::Task _cloudTask{ .name = "CloudShadowMap", .policy = atmosphere::FrameScheduler::Policy::kSliced, .slices = 4 };
		std::unique_ptr<buffer::ConstantBuffer> _lutCB;
		std::unique_ptr<buffer::Texture2D> _transmittance, _multiScattering;
		winrt::com_ptr<ID3D11Texture2D> _skyView;
		winrt::com_ptr<ID3D11ShaderResourceView> _skyViewSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _skyViewUAV;

		atmosphere::FrameScheduler _scheduler;
		// Transmittance and multiple scattering depend on the medium only: rebuilt on change, at most every 4th frame
		// while a weather transition keeps changing it.
		atmosphere::FrameScheduler::Task _mediumTask{ .name = "Medium", .policy = atmosphere::FrameScheduler::Policy::kOnChange, .interval = 4 };
		atmosphere::FrameScheduler::Task _skyViewTask{ .name = "SkyView" };

		// Render thread only.
		Inputs _inputs;
		Params _params{};
		bool _mediumValid = false;
		// The sky-view LUT's moon slice has been drawn since it was created (it is then skipped while the moon is dark).
		bool _skyViewMoonFilled = false;
		std::atomic_bool _produced{ false };
		std::uint64_t _frames = 0;
		// Luminance of the engine's ambient (DALC) on an up-facing surface, from the last shared-data write.
		std::atomic<float> _ambientUp{ 0.0f };
		// Mean of the engine's ambient over the six axes (FO4 radiance of a uniform environment), from the same write.
		std::array<std::atomic<float>, 3> _ambientMean{};
	};
}
