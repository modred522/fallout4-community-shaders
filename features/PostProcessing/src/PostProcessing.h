#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "OpenDRTSettings.h"
#include "PostProcessingSettings.h"
#include "ShaderDefines.h"
#include "Utils/CSBuffer.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <winrt/base.h>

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
		void OnD3D11Ready(IDXGIAdapter*, ID3D11Device*) override;
		// Turning on meters afresh instead of adapting from a stale value.
		void OnEnabledChanged(bool a_enabled) noexcept override
		{
			if (a_enabled)
				_resetAdaptation = true;
		}
		void DrawSettings() override;
		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }

	private:
		using F4 = std::array<float, 4>;
		static constexpr std::uint32_t kBloomMips = 9;
		static constexpr std::uint32_t kLutSize = 64;

		// Upstream AutoExposureCB (b1 of the histogram passes).
		struct alignas(16) AutoExposureCB
		{
			float adaptArea[2];
			float adaptationRange[2];
			float adaptLerp;
			float exposureCompensation;
			float purkinjeStartEV;
			float purkinjeMaxEV;
			float purkinjeStrength;
			float exposureTarget;
			// Upstream's padding; the FO4 histogram reads its trimmed range here.
			float lowPercent;
			float highPercent;
		};
		static_assert(sizeof(AutoExposureCB) == 48);

		// Upstream BloomCB (b1 of the bloom passes).
		struct alignas(16) BloomCB
		{
			float threshold;
			float upsampleRadius;
			float upsampleMult;
			float currentMipMult;
		};

		// Upstream ColorCB (b1 of the LUT generator), field for field.
		struct alignas(16) ColorCB
		{
			F4 asccdl[3];
			F4 liftgammagain[3];
			F4 inOutGamma;
			F4 oklchSaturation;
			F4 oklchColorMixer[7];
			F4 contrast;
			F4 pivot;
			F4 exposureTemperatureTint;
			F4 shadows;
			F4 midtones;
			F4 highlights;
			F4 shadowsHighlightsRange;
			F4 tonemapParams[2];
			F4 inputToWorking[3];
			F4 workingToTonemap[3];
			F4 tonemapToOutput[3];
			F4 workingToXYZ[3];
			F4 xyzToWorking[3];
			F4 workingWhitePoint;
			F4 shadowsOffset;
			F4 midtonesOffset;
			F4 highlightsOffset;
			F4 cinematic;
			F4 fade;
			F4 tint;
			std::uint32_t logType;
			std::uint32_t skipLDR;
			std::uint32_t skipLUT;
			std::uint32_t enableTonemap;
			std::uint32_t enableColorSpaceTransform;
			std::uint32_t enableHDR;
			float hdrPeakNits;
			float hdrPaperWhiteNits;
			post_processing::OpenDRTSettings odrtConfig;
		};

		// ISHDR's PostProcessTonemap (b12); see FO4/PostProcessing/Tonemap.hlsli.
		struct alignas(16) TonemapCB
		{
			F4 exposure;
			F4 bloom;
			F4 game;
			// x strength, y LUT size; zero without a creative LUT.
			F4 creative;
			// x Purkinje strength, y fade-in and z full levels (log2 adapted luminance), w night tint weight.
			F4 night;
			// Night tint color with luminance 1.
			F4 nightTint;
			bool operator==(const TonemapCB&) const = default;
		};

		PostProcessing() = default;

		std::string_view GetRegistrationFailureMessage() const override { return "Post Processing could not register its imagespace shader define."; }

		bool CanRun() const noexcept { return _registrationsReady && IsEnabled() && !_failed; }
		bool CompileShaders();
		bool EnsureLutShader();
		bool EnsureResources(const D3D11_TEXTURE2D_DESC& a_scene);
		void OnPreImagespace();
		void Meter(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_scene, UINT a_width, UINT a_height);
		void Bloom(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_scene);
		void UpdateLut(ID3D11DeviceContext* a_context);
		// Loads the creative LUT file when the setting names a new one; a failure leaves none and a status.
		void EnsureCreativeLut();
		ColorCB BuildColorConstants() const;
		void BindTonemap(ID3D11DeviceContext* a_context);

		settings::LiveSettings<post_processing::kSchema> _live{ { .normalize = [](Settings& a_settings) { post_processing::Normalize(a_settings); } } };
		const Settings& _settings = _live.Get();

		bool _failed = false;
		bool _resetAdaptation = true;

		winrt::com_ptr<ID3D11ComputeShader> _histogramCS, _averageCS;
		winrt::com_ptr<ID3D11ComputeShader> _thresholdCS, _downsampleFirstCS, _downsampleCS, _upsampleCS;
		winrt::com_ptr<ID3D11ComputeShader> _lutCS;
		std::uint32_t _lutTonemapper = ~0u;

		std::unique_ptr<buffer::ConstantBuffer> _autoExposureCB, _bloomCB, _colorCB;
		buffer::CachedConstantBuffer<TonemapCB> _tonemapCB;
		std::unique_ptr<buffer::StructuredBuffer> _histogram, _adaptation;

		std::unique_ptr<buffer::Texture2D> _bloom;
		std::array<winrt::com_ptr<ID3D11ShaderResourceView>, kBloomMips> _bloomMipSRVs;
		std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kBloomMips> _bloomMipUAVs;
		std::unique_ptr<buffer::Texture3D> _lut;
		bool _lutValid = false;
		std::array<std::byte, sizeof(ColorCB)> _lutKey{};

		winrt::com_ptr<ID3D11ShaderResourceView> _creativeLut;
		float _creativeLutSize = 0.0f;
		std::string _creativeLutName;
		std::string _creativeLutStatus;

		// Frame whose PreImagespace produced exposure, bloom and LUT for the tonemap; others keep the vanilla path.
		std::atomic<std::uint64_t> _producedFrame{ ~0ull };
		TonemapCB _tonemapData{};
	};
}
