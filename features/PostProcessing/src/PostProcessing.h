#pragma once

#include "CameraLensModel.h"
#include "DepthOfFieldPass.h"
#include "Feature.h"
#include "FeatureCategories.h"
#include "LensFlarePass.h"
#include "MotionBlurPass.h"
#include "OpenDRTSettings.h"
#include "PostProcessingConstants.h"
#include "PostProcessingSettings.h"
#include "PostProcessingStyles.h"
#include "ShaderDefines.h"
#include "Utils/CSBuffer.h"
#include "World/Weather/Block.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include <winrt/base.h>

namespace cs::settings
{
	class SettingsEdit;
}

namespace cs::features
{
	// Upstream Post Processing's histogram auto exposure, COD bloom and color grading LUT, applied by ISHDR's tonemap.
	class PostProcessing : public ShaderFeature<post_processing_shader::kShaderDefines>
	{
	public:
		using Settings = post_processing::Settings;

		static PostProcessing* GetSingleton();

		std::string_view GetName() const override { return "PostProcessing"; }
		std::string_view GetDisplayName() const override { return "Post Processing"; }
		std::string GetCategory() const override { return FeatureCategories::kDisplay; }
		std::string GetFeatureSummary() const override
		{
			return "Histogram auto exposure, mip chain bloom and a graded tone mapping LUT in place of the vanilla tonemap.";
		}

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void CollectStartupShaders(std::vector<util::PrewarmShaderSpec>& a_out) const override;
		void OnD3D11Ready(IDXGIAdapter*, ID3D11Device*) override;
		// Turning on meters afresh instead of adapting from a stale value; turning off releases optional lens VRAM.
		void OnEnabledChanged(bool a_enabled) noexcept override
		{
			if (a_enabled) {
				_resetAdaptation = true;
			} else {
				_lensFlare.ReleaseResources();
				_dof.SyncVanillaSuppression(false);
				_dof.ReleaseResources();
				_motionBlur.ReleaseResources();
				post_processing::camera_lens::Controller::SetVanillaLensFlareSuppressed(false);
				_lensFlareSRV = nullptr;
			}
		}
		void DrawSettings() override;
		bool ReloadShaders(std::string& a_error) override;
		std::uint64_t EstimateVramBytes() const noexcept override { return _allocatedVramBytes.load(std::memory_order_relaxed); }
		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }
		weather::Profiles* GetWeatherProfiles() override { return &_weather; }

		// Live split-screen comparison state (consumed by NativeOverlay's split divider).
		struct SplitScreenInfo
		{
			float position = 0.5f;
			std::string leftLabel;
			std::string rightLabel;
		};
		std::optional<SplitScreenInfo> SplitScreenState() const;
		bool IsSplitCompareEnabled() const noexcept { return _settings.splitCompare; }
		void SetSplitCompareEnabled(bool a_enabled);
		float GetSplitComparePosition() const noexcept { return _settings.splitComparePosition; }
		void SetSplitComparePosition(float a_pos);

		// Color Style catalog & Creative LUT browser (shared with Home and Presets pages).
		std::vector<post_processing::ColorStylePreset> GetColorStyles();
		void RefreshColorStyles();
		std::vector<std::string> GetAvailableCreativeLuts();
		void RefreshCreativeLuts();
		std::string ActiveStyleDisplayName(bool a_chinese = false) const;
		bool ApplyColorStyleId(const std::string& a_styleId);
		bool SaveCurrentAsCustomStyle(const std::string& a_name, std::string& a_error);
		bool DeleteCustomStyle(const std::string& a_id, std::string& a_error);
		const Settings& CurrentSettings() const noexcept { return _settings; }
		// Read-only accessors for downstream optical consumers (e.g. TacticalOptics NVG auto-gating & tube halo).
		[[nodiscard]] ID3D11ShaderResourceView* GetAdaptationSRV() const noexcept { return _adaptation ? _adaptation->SRV() : nullptr; }
		[[nodiscard]] ID3D11ShaderResourceView* GetBloomSRV() const noexcept { return (_frame.values.bloom && _bloom) ? _bloomMipSRVs[0].get() : nullptr; }

	private:
		using F4 = std::array<float, 4>;
		// Jimenez 2014 fused half-res bloom pyramid (postfx_b3 sign-off): mip 0 = half-res through mip 6 = 1/128.
		static constexpr std::uint32_t kBloomMips = 7;
		static constexpr std::uint32_t kLutSize = 64;
		// UE 5.6 Exposure Fusion Laplacian pyramid: mip 0 = half-res through mip 5 = 1/64.
		static constexpr std::uint32_t kFusionMips = 6;
		// Upstream LocalExposure: the broad blur runs on mip 5 of the log luminance; the grid has 64-pixel tiles and
		// 32 luminance bins.
		static constexpr std::uint32_t kLocalBlurMip = 5;
		static constexpr std::uint32_t kGridTile = 64;
		static constexpr std::uint32_t kGridDepth = 32;
		static constexpr float kMaxLocalBlurRadius = 64.0f;
		static constexpr float kLocalLogMin = -13.0f;
		static constexpr float kLocalLogMax = 18.0f;

		using AutoExposureCB = post_processing::AutoExposureConstants;

		using LocalExposureCB = post_processing::LocalExposureConstants;

		using ExposureFusionCB = post_processing::ExposureFusionConstants;

		using BloomCB = post_processing::BloomConstants;

		using ColorCB = post_processing::ColorConstants;

		using TonemapCB = post_processing::TonemapConstants;

		PostProcessing() = default;

		std::string_view GetRegistrationFailureMessage() const override { return "Post Processing could not register its imagespace shader define."; }

		bool CanRun() const noexcept { return _registrationsReady && IsEnabled() && !_failed; }
		bool CompileShaders();
		// The LUT generator of a_tonemapper (an index into kTonemappers).
		bool EnsureLutShader(std::uint32_t a_tonemapper);
		bool EnsureResources(const D3D11_TEXTURE2D_DESC& a_scene);
		void OnPreImagespace();
		ID3D11ShaderResourceView* RunPreTonemapOpticalPasses(
			ID3D11DeviceContext* a_context,
			ID3D11ShaderResourceView* a_sceneSRV,
			ID3D11ShaderResourceView* a_pipboySRV);
		void Meter(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_scene, UINT a_width, UINT a_height);
		void Bloom(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_scene, UINT a_activeWidth, UINT a_activeHeight, UINT a_sourceWidth, UINT a_sourceHeight);
		bool EnsureLocalResources(const D3D11_TEXTURE2D_DESC& a_scene);
		void LocalExposure(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_scene, UINT a_width, UINT a_height);
		bool EnsureFusionResources(UINT a_activeWidth, UINT a_activeHeight);
		void UpdateVramBytes() noexcept;
		void ExposureFusion(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_scene, UINT a_activeWidth, UINT a_activeHeight, UINT a_sourceWidth, UINT a_sourceHeight);
		void UpdateLut(ID3D11DeviceContext* a_context);
		void EnsureBaselineLut(ID3D11DeviceContext* a_context);
		// Loads the creative LUT file when the setting names a new one; a failure leaves none and a status.
		void EnsureCreativeLut();
		static ColorCB BuildColorConstants(const Settings& a_values, std::uint32_t a_tonemapper);
		// Custom's sliders for the chosen curve's parameters (a_values is the draft).
		static void DrawCurveParameters(settings::SettingsEdit& a_edit, Settings& a_values);
		void BindTonemap(ID3D11DeviceContext* a_context);

		settings::LiveSettings<post_processing::kSchema> _live{ { .normalize = [](Settings& a_settings) { post_processing::Normalize(a_settings); } } };
		const Settings& _settings = _live.Get();
		// The grading a weather overrides (kWeatherVariables); OnPreImagespace resolves the frame from these values.
		weather::Block<std::remove_cv_t<decltype(post_processing::kSchema)>> _weather{ "postprocessing", post_processing::kSchema, post_processing::kWeatherVariables,
			{ .rest = weather::VariableKind::kArt } };

		bool _failed = false;
		bool _resetAdaptation = true;
		bool _autoExposureWasOn = false;
		bool _adaptationHeld = false;              // the adaptation held through a lightning flash
		std::uint32_t _lutFailedTonemapper = ~0u;  // the curve whose LUT generator did not compile

		winrt::com_ptr<ID3D11ComputeShader> _histogramCS, _averageCS;
		winrt::com_ptr<ID3D11ComputeShader> _bloomPrefilterCS, _bloomDownsampleCS, _bloomUpsampleCS;
		winrt::com_ptr<ID3D11ComputeShader> _lutCS;
		winrt::com_ptr<ID3D11ComputeShader> _localSetupCS, _localDownsampleCS, _localBlurHCS, _localBlurVCS, _localGridCS;
		winrt::com_ptr<ID3D11ComputeShader> _fusionSetupCS, _fusionDownsampleCS, _fusionBlendCoarseCS, _fusionBlendLaplacianCS, _fusionBlendFinalCS;
		std::uint32_t _lutTonemapper = ~0u;

		std::unique_ptr<buffer::ConstantBuffer> _autoExposureCB, _bloomCB, _colorCB, _localCB, _fusionCB;
		winrt::com_ptr<ID3D11SamplerState> _mirrorSampler;
		buffer::CachedConstantBuffer<TonemapCB> _tonemapCB;
		std::unique_ptr<buffer::StructuredBuffer> _histogram, _adaptation;

		std::unique_ptr<buffer::Texture2D> _bloom;
		std::array<winrt::com_ptr<ID3D11ShaderResourceView>, kBloomMips> _bloomMipSRVs;
		std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kBloomMips> _bloomMipUAVs;
		// Local exposure: the log luminance pyramid (mips 0 to kLocalBlurMip), its grid and broad blur.
		std::unique_ptr<buffer::Texture2D> _localLog;
		std::array<winrt::com_ptr<ID3D11ShaderResourceView>, kLocalBlurMip + 1> _localLogSRVs;
		std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kLocalBlurMip + 1> _localLogUAVs;
		winrt::com_ptr<ID3D11Texture3D> _localGrid;
		winrt::com_ptr<ID3D11ShaderResourceView> _localGridSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _localGridUAV;
		std::unique_ptr<buffer::Texture2D> _localBlurTemp, _localBlurred;
		// UE 5.6 Exposure Fusion Laplacian pyramid (allocated lazily when LocalExposureFusion is enabled).
		std::unique_ptr<buffer::Texture2D> _fusionExposures, _fusionWeights, _fusionBlend;
		std::array<winrt::com_ptr<ID3D11ShaderResourceView>, kFusionMips> _fusionExpSRVs, _fusionWgtSRVs, _fusionBlendSRVs;
		std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kFusionMips> _fusionExpUAVs, _fusionWgtUAVs, _fusionBlendUAVs;
		bool _localProduced = false;
		bool _localFusionActive = false;
		std::unique_ptr<buffer::Texture3D> _lut;
		bool _lutValid = false;
		std::array<std::byte, sizeof(ColorCB)> _lutKey{};

		// Lazy-allocated neutral ACES baseline LUT for live split-screen compare (0 VRAM when compare is off).
		winrt::com_ptr<ID3D11ComputeShader> _baselineLutCS;
		std::unique_ptr<buffer::Texture3D> _baselineLut;
		bool _baselineLutValid = false;
		std::array<std::byte, sizeof(ColorCB)> _baselineLutKey{};

		float _grainPhase = 0.0f;

		mutable std::mutex _catalogMutex;
		std::vector<post_processing::ColorStylePreset> _styleCatalog;
		bool _styleCatalogLoaded = false;
		std::vector<std::string> _lutFiles;
		bool _lutFilesLoaded = false;

		winrt::com_ptr<ID3D11ShaderResourceView> _creativeLut;
		float _creativeLutSize = 0.0f;
		std::string _creativeLutName;
		std::string _creativeLutStatus;

		// This frame's parameters (pp::Resolve at PreImagespace); the passes and BindTonemap read these, not _settings.
		post_processing::Frame _frame{};
		// Frame whose PreImagespace produced exposure, bloom and LUT for the tonemap; others keep the vanilla path.
		std::atomic<std::uint64_t> _producedFrame{ ~0ull };
		std::uint64_t _preTonemapFrame{ ~0ull };
		ID3D11ShaderResourceView* _preTonemapOutputSRV = nullptr;
		TonemapCB _tonemapData{};
		// The camera's glare: this frame's bright sources (Sky & Atmosphere's, Render/BrightSources.h) into the tonemap's
		// constants, and their light for BindTonemap; null without a producer this frame.
		void StoreGlare(TonemapCB& a_data);
		ID3D11ShaderResourceView* _glareSources = nullptr;
		ID3D11ShaderResourceView* _lensFlareSRV = nullptr;

		// Unified modern camera lens controller & optional optical passes (L1 LensFlare, L2 DoF, L4 MotionBlur).
		post_processing::camera_lens::Controller _camera;
		post_processing::LensFlarePass _lensFlare;
		post_processing::DepthOfFieldPass _dof;
		post_processing::MotionBlurPass _motionBlur;
		int _selectedLensPreset = 0;
		std::atomic_uint64_t _allocatedVramBytes{ 0 };
	};
}
