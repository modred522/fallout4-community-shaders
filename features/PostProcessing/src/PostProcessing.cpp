#include "PostProcessing.h"

#include "Atmosphere.h"
#include "ColorSpace.h"
#include "HDRDisplay.h"
#include "Log.h"
#include "LogThrottle.h"
#include "Menu/I18n.h"
#include "Menu/Menu.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "Render/BrightSources.h"
#include "Render/CanonicalDepth.h"
#include "Render/ComputePasses.h"
#include "Render/Engine.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/FrameBuffer.h"
#include "Render/FrameDispatcher.h"
#include "Render/FrameState.h"
#include "Render/RenderExtents.h"
#include "Render/RenderHooks.h"
#include "Render/RendererContext.h"
#include "Render/ShaderInjection.h"
#include "Render/SharedData.h"
#include "Render/SubstrateSlots.h"
#include "UI/NativeWidgetsBridge.h"
#include "Utils/CSUtil.h"
#include "World/Sky.h"
#include "World/Weather/Core.h"

#include <DirectXTex.h>
#include <d3d11.h>
#include <objbase.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.postprocessing");
		namespace pp = post_processing;

		constexpr auto kHistogramPath = L"Data\\Shaders\\FO4\\PostProcessing\\HistogramCS.hlsl";
		constexpr auto kBloomPath = L"Data\\Shaders\\FO4\\PostProcessing\\BloomCS.hlsl";
		constexpr auto kLutFolder = L"Data\\F4SE\\Plugins\\CommonwealthShaders\\PostProcessing\\LUTs";
		constexpr auto kGradingPath = L"Data\\Shaders\\PostProcessing\\ColorGrading\\colorgrading.hlsl";
		constexpr auto kLocalExposurePath = L"Data\\Shaders\\PostProcessing\\LocalExposure\\localexposure.cs.hlsl";
		constexpr auto kExposureFusionPath = L"Data\\Shaders\\FO4\\PostProcessing\\ExposureFusionCS.hlsl";
		// ColorSpace.h indices: sRGB scene input and SDR output, upstream's ACEScg working space.
		constexpr int kInputSpace = 0;
		constexpr int kWorkingSpace = 5;
		constexpr int kOutputSpace = 0;
		// Upstream standalone auto exposure maps the metered luminance to middle grey.
		constexpr float kExposureTarget = 0.18f;
		// Tonemap.hlsli runs the feature only when both markers hold exactly this value.
		constexpr float kProducedMarker = 1234.5f;
		// Upstream ColorGrading log encoding: ACEScct, inverted back to linear for the tone mapper.
		constexpr std::uint32_t kLogType = (1u << 0) | (1u << 3);

		winrt::com_ptr<ID3D11ComputeShader> Compile(std::string_view a_name, const wchar_t* a_path, const char* a_entry, const cs::util::ShaderDefines& a_defines = {})
		{
			auto shader = cs::util::CompileShaderAs<ID3D11ComputeShader>(a_path, a_defines, a_entry);
			if (shader)
				cs::util::detail::SetShaderName(shader.get(), a_name);
			else
				L->error("Post Processing: {} did not compile", a_name);
			return shader;
		}

		void StoreMatrix(const DirectX::SimpleMath::Matrix& a_matrix, std::array<float, 4> (&a_out)[3])
		{
			for (int row = 0; row < 3; ++row)
				a_out[row] = { a_matrix(row, 0), a_matrix(row, 1), a_matrix(row, 2), 0.0f };
		}

		// getWhiteAdaptedRGBMatrix between two of the available spaces, built once: it formats names and searches tables,
		// and the LUT's key is rebuilt every frame (W0.4). Render thread.
		const DirectX::SimpleMath::Matrix& AdaptedMatrix(std::size_t a_in, std::size_t a_out)
		{
			const auto& spaces = pp::getAvailableColorSpaces();
			constexpr std::size_t kSpaces = std::tuple_size_v<std::remove_cvref_t<decltype(pp::getAvailableColorSpaces())>>;
			static std::array<std::array<std::optional<DirectX::SimpleMath::Matrix>, kSpaces>, kSpaces> cache;
			auto& entry = cache.at(a_in).at(a_out);
			if (!entry)
				entry = pp::getWhiteAdaptedRGBMatrix(spaces[a_in], spaces[a_out]);
			return *entry;
		}

		std::size_t SpaceIndex(std::string_view a_name)
		{
			const auto& spaces = pp::getAvailableColorSpaces();
			std::size_t index = 0;
			while (index < spaces.size() && a_name != spaces[index])
				++index;
			return index;
		}

		UINT Groups(UINT a_size, UINT a_group)
		{
			return (a_size + a_group - 1) / a_group;
		}

		// The day weight. ENB's from the game hour: night until 5, day from 7 to 19, night again from 21. With DayFromClimate
		// the climate's windows as the game lights them (the weather core's frame): night to day over the first half of the
		// sunrise window, until the sun reaches the horizon, and back over the second half of the sunset window; NAC's
		// climate (5 to 9, 17 to 21) gives ENB's hours.
		float DayWeight(const cs::weather::Moment& a_moment, bool a_fromClimate)
		{
			const auto ramp = [](float a_from, float a_to, float a_x) {
				const float t = std::clamp((a_x - a_from) / (std::max)(a_to - a_from, 1e-3f), 0.0f, 1.0f);
				return t * t * (3.0f - 2.0f * t);
			};
			if (a_fromClimate && a_moment.climate) {
				const float sunriseMiddle = (a_moment.sunriseBegin + a_moment.sunriseEnd) * 0.5f;
				const float sunsetMiddle = (a_moment.sunsetBegin + a_moment.sunsetEnd) * 0.5f;
				return ramp(a_moment.sunriseBegin, sunriseMiddle, a_moment.hour) * (1.0f - ramp(sunsetMiddle, a_moment.sunsetEnd, a_moment.hour));
			}
			const auto* calendar = RE::Calendar::GetSingleton();
			const float hour = calendar && calendar->gameHour ? calendar->gameHour->value : 12.0f;
			return ramp(5.0f, 7.0f, hour) * (1.0f - ramp(19.0f, 21.0f, hour));
		}

		struct LoadedLut
		{
			std::vector<std::uint8_t> data;
			UINT size = 0;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			UINT texel = 0;
		};

		// Adobe .cube: LUT_3D_SIZE N, then N^3 "r g b" rows with red varying fastest.
		std::optional<LoadedLut> LoadCube(const std::filesystem::path& a_path, std::string& a_error)
		{
			std::ifstream file(a_path);
			if (!file) {
				a_error = "cannot open the file";
				return std::nullopt;
			}
			UINT size = 0;
			std::vector<float> values;
			std::string line;
			while (std::getline(file, line)) {
				std::istringstream in(line);
				std::string first;
				if (!(in >> first) || first[0] == '#')
					continue;
				if (first == "LUT_3D_SIZE") {
					in >> size;
					continue;
				}
				if (std::isalpha(static_cast<unsigned char>(first[0])))
					continue;  // TITLE, DOMAIN_MIN, DOMAIN_MAX
				float g = 0.0f, b = 0.0f;
				in >> g >> b;
				values.insert(values.end(), { std::stof(first), g, b, 1.0f });
			}
			if (size < 2 || size > 128 || values.size() != static_cast<std::size_t>(size) * size * size * 4) {
				a_error = "not a 3D .cube LUT";
				return std::nullopt;
			}
			LoadedLut lut{ .size = size, .format = DXGI_FORMAT_R32G32B32A32_FLOAT, .texel = 16 };
			lut.data.resize(values.size() * sizeof(float));
			std::memcpy(lut.data.data(), values.data(), lut.data.size());
			return lut;
		}

		// ENB and ReShade strip: N*N wide, N high; x = blue * N + red, y = green.
		std::optional<LoadedLut> LoadStrip(const std::filesystem::path& a_path, std::string& a_error)
		{
			DirectX::ScratchImage image;
			auto extension = a_path.extension().wstring();
			std::ranges::transform(extension, extension.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
			HRESULT result;
			if (extension == L".dds") {
				result = DirectX::LoadFromDDSFile(a_path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, image);
			} else if (extension == L".tga") {
				result = DirectX::LoadFromTGAFile(a_path.c_str(), nullptr, image);
			} else {
				const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
				result = DirectX::LoadFromWICFile(a_path.c_str(), DirectX::WIC_FLAGS_NONE, nullptr, image);
				if (SUCCEEDED(com))
					CoUninitialize();
			}
			if (FAILED(result) || !image.GetImage(0, 0, 0)) {
				a_error = std::format("cannot read the image (0x{:08X})", static_cast<std::uint32_t>(result));
				return std::nullopt;
			}
			const DirectX::Image* source = image.GetImage(0, 0, 0);
			DirectX::ScratchImage converted;
			if (source->format != DXGI_FORMAT_R8G8B8A8_UNORM) {
				if (DirectX::IsCompressed(source->format))
					result = DirectX::Decompress(*source, DXGI_FORMAT_R8G8B8A8_UNORM, converted);
				else
					result = DirectX::Convert(*source, DXGI_FORMAT_R8G8B8A8_UNORM, DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, converted);
				if (FAILED(result) || !converted.GetImage(0, 0, 0)) {
					a_error = "cannot convert the image to RGBA8";
					return std::nullopt;
				}
				source = converted.GetImage(0, 0, 0);
			}
			const auto size = static_cast<UINT>(source->height);
			if (size < 2 || size > 64 || source->width != static_cast<std::size_t>(size) * size) {
				a_error = std::format("expected an N*N by N strip, got {}x{}", source->width, source->height);
				return std::nullopt;
			}
			LoadedLut lut{ .size = size, .format = DXGI_FORMAT_R8G8B8A8_UNORM, .texel = 4 };
			lut.data.resize(static_cast<std::size_t>(size) * size * size * 4);
			for (UINT blue = 0; blue < size; ++blue)
				for (UINT green = 0; green < size; ++green)
					std::memcpy(&lut.data[((blue * size + green) * size) * 4], source->pixels + green * source->rowPitch + blue * size * 4, size * 4);
			return lut;
		}
	}

	PostProcessing* PostProcessing::GetSingleton()
	{
		static PostProcessing instance;
		return &instance;
	}

	bool PostProcessing::Configure(const toml::table& a_config, std::string& a_error)
	{
		if (!_live.Configure(a_config, a_error) || !_weather.Configure(a_config.get("weather"), a_error))
			return false;
		for (const auto& warning : _weather.Warnings())
			L->warn("Post Processing: weather {}", warning);
		cs::weather::Attach(_weather, std::function<Settings()>([this] { return _live.Get(); }));
		return true;
	}

	void PostProcessing::Load()
	{
		if (!cs::engine::RegisterFeatureShaderBindings(*this, [this](cs::engine::ShaderReplacementRegistration& a_registration) {
				if (a_registration.targetId == cs::engine::ShaderInjectionTarget::kImageSpace) {
					a_registration.bind = [this](ID3D11DeviceContext* a_context) { BindTonemap(a_context); };
					// ISHDR keeps its POSTPROCESS branch while the feature is off; b8 must then hold the inactive
					// constants, not whatever the last draw left there.
					a_registration.bindWhileDisabled = true;
				}
			})) {
			FailLoad(std::string(GetRegistrationFailureMessage()));
			return;
		}
		if (!cs::engine::RegisterPreImagespace(*this, [this] { OnPreImagespace(); })) {
			FailLoad("Post Processing needs the imagespace hook.");
			return;
		}
		if (!cs::engine::RegisterPreTonemap(*this, [] {})) {
			L->warn("Post Processing: Tonemap hook unavailable; physical DoF and shutter motion blur disabled.");
		}
		pp::camera_lens::Controller::InstallVanillaLensFlareSuppressionHook();
		_registrationsReady.store(true, std::memory_order_release);
	}

	void PostProcessing::CollectStartupShaders(std::vector<util::PrewarmShaderSpec>& a_out) const
	{
		if (!_registrationsReady)
			return;
		constexpr auto kDofPath = L"Data\\Shaders\\FO4\\PostProcessing\\DepthOfFieldCS.hlsl";
		constexpr auto kLensFlarePath = L"Data\\Shaders\\FO4\\PostProcessing\\LensFlareCS.hlsl";
		constexpr auto kMotionBlurPath = L"Data\\Shaders\\FO4\\PostProcessing\\MotionBlurCS.hlsl";

		a_out.push_back({ kLocalExposurePath, {}, "cs_5_0", "CSSetupLogLuminance", true });
		a_out.push_back({ kLocalExposurePath, {}, "cs_5_0", "CSDownsampleLogLuminance", true });
		a_out.push_back({ kLocalExposurePath, {}, "cs_5_0", "CSBlurHorizontal", true });
		a_out.push_back({ kLocalExposurePath, {}, "cs_5_0", "CSBlurVertical", true });
		a_out.push_back({ kLocalExposurePath, {}, "cs_5_0", "CSBuildLuminanceGrid", true });

		const auto index = (std::min)(_settings.tonemapper, static_cast<std::uint32_t>(pp::kTonemappers.size() - 1));
		a_out.push_back({ kGradingPath, { { "TONEMAP_FUNC", std::string(pp::kTonemappers[index].function) } }, "cs_5_0", "CSLUTGen", true });

		a_out.push_back({ kDofPath, { { "DOF_RING_COUNT", "4" } }, "cs_5_0", "CS_FarGather", true });
		a_out.push_back({ kDofPath, { { "DOF_RING_COUNT", "5" } }, "cs_5_0", "CS_FarGather", true });
		a_out.push_back({ kDofPath, { { "DOF_RING_COUNT", "4" } }, "cs_5_0", "CS_NearGather", true });
		a_out.push_back({ kDofPath, { { "DOF_RING_COUNT", "5" } }, "cs_5_0", "CS_NearGather", true });
		a_out.push_back({ kDofPath, {}, "cs_5_0", "CS_UpdateFocus" });
		a_out.push_back({ kDofPath, {}, "cs_5_0", "CS_CalculateCoC" });
		a_out.push_back({ kDofPath, {}, "cs_5_0", "CS_Downsample" });
		a_out.push_back({ kDofPath, {}, "cs_5_0", "CS_ReduceColorCoC" });
		a_out.push_back({ kDofPath, {}, "cs_5_0", "CS_ReduceColor" });
		a_out.push_back({ kDofPath, {}, "cs_5_0", "CS_CoCTileFlatten" });
		a_out.push_back({ kDofPath, {}, "cs_5_0", "CS_CoCTileDilateH" });
		a_out.push_back({ kDofPath, {}, "cs_5_0", "CS_CoCTileDilateV" });
		a_out.push_back({ kDofPath, {}, "cs_5_0", "CS_PostFilter" });
		a_out.push_back({ kDofPath, {}, "cs_5_0", "CS_Combiner" });

		a_out.push_back({ kExposureFusionPath, {}, "cs_5_0", "CS_FusionSetup" });
		a_out.push_back({ kExposureFusionPath, {}, "cs_5_0", "CS_FusionDownsample" });
		a_out.push_back({ kExposureFusionPath, {}, "cs_5_0", "CS_FusionBlendCoarse" });
		a_out.push_back({ kExposureFusionPath, {}, "cs_5_0", "CS_FusionBlendLaplacian" });
		a_out.push_back({ kExposureFusionPath, {}, "cs_5_0", "CS_FusionBlendFinal" });

		a_out.push_back({ kLensFlarePath, {}, "cs_5_0", "CS_FlareThreshold" });
		a_out.push_back({ kLensFlarePath, {}, "cs_5_0", "CS_FlareGhostHalo" });
		a_out.push_back({ kLensFlarePath, {}, "cs_5_0", "CS_FlareStreakPass" });
		a_out.push_back({ kLensFlarePath, {}, "cs_5_0", "CS_FlareStreakAccum" });
		a_out.push_back({ kLensFlarePath, {}, "cs_5_0", "CS_FlareCompose" });

		a_out.push_back({ kMotionBlurPath, {}, "cs_5_0", "CS_TileMaxH" });
		a_out.push_back({ kMotionBlurPath, {}, "cs_5_0", "CS_TileMaxV" });
		a_out.push_back({ kMotionBlurPath, {}, "cs_5_0", "CS_NeighborMax" });
		a_out.push_back({ kMotionBlurPath, {}, "cs_5_0", "CS_MotionBlur" });

		a_out.push_back({ kBloomPath, {}, "cs_5_0", "CS_Prefilter" });
		a_out.push_back({ kBloomPath, {}, "cs_5_0", "CS_Downsample" });
		a_out.push_back({ kBloomPath, {}, "cs_5_0", "CS_Upsample" });
		a_out.push_back({ kHistogramPath, {}, "cs_5_0", "CS_Histogram" });
		a_out.push_back({ kHistogramPath, {}, "cs_5_0", "CS_Average" });
	}

	void PostProcessing::OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device)
	{
		if (!_registrationsReady || !a_device)
			return;
		try {
			_autoExposureCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<AutoExposureCB>());
			_autoExposureCB->SetName("PostProcessing/AutoExposure.Buffer");
			_bloomCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<BloomCB>());
			_bloomCB->SetName("PostProcessing/Bloom.Buffer");
			_colorCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<ColorCB>());
			_colorCB->SetName("PostProcessing/ColorGrading.Buffer");
			_tonemapCB.Create("PostProcessing/Tonemap.Buffer");
			_localCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<LocalExposureCB>());
			_localCB->SetName("PostProcessing/LocalExposure.Buffer");
			_fusionCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<ExposureFusionCB>());
			_fusionCB->SetName("PostProcessing/ExposureFusion.Buffer");
			// Upstream's broad blur reads past the edges mirrored.
			const D3D11_SAMPLER_DESC mirror{ .Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR, .AddressU = D3D11_TEXTURE_ADDRESS_MIRROR, .AddressV = D3D11_TEXTURE_ADDRESS_MIRROR, .AddressW = D3D11_TEXTURE_ADDRESS_MIRROR, .MaxAnisotropy = 1, .ComparisonFunc = D3D11_COMPARISON_NEVER, .MaxLOD = D3D11_FLOAT32_MAX };
			if (FAILED(a_device->CreateSamplerState(&mirror, _mirrorSampler.put())))
				throw std::runtime_error("mirror sampler");

			_histogram = std::make_unique<buffer::StructuredBuffer>(buffer::StructuredBufferDesc<std::uint32_t>(256), 256);
			_histogram->CreateUAV();
			_histogram->SetName("PostProcessing/Histogram");
			_adaptation = std::make_unique<buffer::StructuredBuffer>(buffer::StructuredBufferDesc<float>(1), 1);
			_adaptation->CreateSRV();
			_adaptation->CreateUAV();
			_adaptation->SetName("PostProcessing/Adaptation");

			const D3D11_TEXTURE3D_DESC lut{
				.Width = kLutSize,
				.Height = kLutSize,
				.Depth = kLutSize,
				.MipLevels = 1,
				.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
				.CPUAccessFlags = 0,
				.MiscFlags = 0
			};
			_lut = std::make_unique<buffer::Texture3D>(a_device, lut, true);
			_lut->SetName("PostProcessing/GradingLUT");
			UpdateVramBytes();
			_failed = !CompileShaders();
			if (!_lensFlare.Initialize(a_device))
				L->warn("Post Processing: physical lens flare pass unavailable.");
			if (!_dof.Initialize(a_device))
				L->warn("Post Processing: physical depth of field pass unavailable.");
			if (!_motionBlur.Initialize(a_device))
				L->warn("Post Processing: shutter motion blur pass unavailable.");
		} catch (const std::exception& e) {
			L->error("Post Processing: resource setup failed: {}", e.what());
			_failed = true;
		}
		if (_failed)
			L->error("Post Processing is off: the vanilla tonemap stays.");
	}

	bool PostProcessing::CompileShaders()
	{
		_histogramCS = Compile("PostProcessing/Histogram.CS", kHistogramPath, "CS_Histogram");
		_averageCS = Compile("PostProcessing/HistogramAverage.CS", kHistogramPath, "CS_Average");
		_bloomPrefilterCS = Compile("PostProcessing/BloomPrefilter.CS", kBloomPath, "CS_Prefilter");
		_bloomDownsampleCS = Compile("PostProcessing/BloomDownsample.CS", kBloomPath, "CS_Downsample");
		_bloomUpsampleCS = Compile("PostProcessing/BloomUpsample.CS", kBloomPath, "CS_Upsample");
		// Local exposure is optional: without its shaders the rest still runs.
		_localSetupCS = Compile("PostProcessing/LocalExposureSetup.CS", kLocalExposurePath, "CSSetupLogLuminance");
		_localDownsampleCS = Compile("PostProcessing/LocalExposureDownsample.CS", kLocalExposurePath, "CSDownsampleLogLuminance");
		_localBlurHCS = Compile("PostProcessing/LocalExposureBlurH.CS", kLocalExposurePath, "CSBlurHorizontal");
		_localBlurVCS = Compile("PostProcessing/LocalExposureBlurV.CS", kLocalExposurePath, "CSBlurVertical");
		_localGridCS = Compile("PostProcessing/LocalExposureGrid.CS", kLocalExposurePath, "CSBuildLuminanceGrid");
		// Exposure Fusion is optional (default off): failure falls back cleanly to the bilateral grid.
		_fusionSetupCS = Compile("PostProcessing/ExposureFusionSetup.CS", kExposureFusionPath, "CS_FusionSetup");
		_fusionDownsampleCS = Compile("PostProcessing/ExposureFusionDownsample.CS", kExposureFusionPath, "CS_FusionDownsample");
		_fusionBlendCoarseCS = Compile("PostProcessing/ExposureFusionBlendCoarse.CS", kExposureFusionPath, "CS_FusionBlendCoarse");
		_fusionBlendLaplacianCS = Compile("PostProcessing/ExposureFusionBlendLaplacian.CS", kExposureFusionPath, "CS_FusionBlendLaplacian");
		_fusionBlendFinalCS = Compile("PostProcessing/ExposureFusionBlendFinal.CS", kExposureFusionPath, "CS_FusionBlendFinal");
		return _histogramCS && _averageCS && _bloomPrefilterCS && _bloomDownsampleCS && _bloomUpsampleCS && EnsureLutShader(_settings.tonemapper);
	}

	bool PostProcessing::ReloadShaders(std::string& a_error)
	{
		_lutTonemapper = ~0u;
		_lutFailedTonemapper = ~0u;
		_lutValid = false;
		_baselineLutCS = nullptr;
		_baselineLutValid = false;
		if (!CompileShaders()) {
			a_error = "Post Processing shader reload failed";
			return false;
		}
		(void)_lensFlare.ReloadShaders();
		(void)_dof.ReloadShaders();
		(void)_motionBlur.ReloadShaders();
		return true;
	}

	// One LUT generator per tone mapper (TONEMAP_FUNC); a switch compiles the new one once.
	bool PostProcessing::EnsureLutShader(std::uint32_t a_tonemapper)
	{
		const auto index = (std::min)(a_tonemapper, static_cast<std::uint32_t>(pp::kTonemappers.size() - 1));
		if (_lutCS && _lutTonemapper == index)
			return true;
		// A curve that did not compile is not retried (or logged) every frame; choosing another curve tries again.
		if (_lutFailedTonemapper == index)
			return false;
		const auto& tonemapper = pp::kTonemappers[index];
		const std::string function(tonemapper.function);
		auto shader = Compile(std::format("PostProcessing/GradingLUT.{}.CS", tonemapper.function), kGradingPath, "CSLUTGen", { { "TONEMAP_FUNC", function.c_str() } });
		if (!shader) {
			_lutFailedTonemapper = index;
			return false;
		}
		_lutFailedTonemapper = ~0u;
		_lutCS = std::move(shader);
		_lutTonemapper = index;
		_lutValid = false;
		return true;
	}

	bool PostProcessing::EnsureResources(const D3D11_TEXTURE2D_DESC& a_scene)
	{
		const UINT halfW = (std::max)(a_scene.Width / 2u, 1u);
		const UINT halfH = (std::max)(a_scene.Height / 2u, 1u);
		if (_bloom && _bloom->desc.Width == halfW && _bloom->desc.Height == halfH)
			return true;
		_bloom.reset();
		_bloomMipSRVs = {};
		_bloomMipUAVs = {};
		auto* device = cs::engine::GetDevice();
		if (!device || a_scene.Width < 2 || a_scene.Height < 2)
			return false;
		// Half-res Jimenez 2014 bloom pyramid; R16G16B16A16 keeps typed UAV loads in the upsample.
		constexpr auto kFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
		auto bloom = cs::render::CreateComputeTexture(halfW, halfH, kFormat, "PostProcessing/Bloom", kBloomMips);
		for (UINT mip = 0; mip < kBloomMips; ++mip) {
			const D3D11_SHADER_RESOURCE_VIEW_DESC srv{ .Format = kFormat, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = mip, .MipLevels = 1 } };
			const D3D11_UNORDERED_ACCESS_VIEW_DESC uav{ .Format = kFormat, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = mip } };
			if (FAILED(device->CreateShaderResourceView(bloom->resource.get(), &srv, _bloomMipSRVs[mip].put())) ||
				FAILED(device->CreateUnorderedAccessView(bloom->resource.get(), &uav, _bloomMipUAVs[mip].put())))
				return false;
		}
		_bloom = std::move(bloom);
		UpdateVramBytes();
		L->info("Post Processing: fused half-res bloom chain {}x{} with {} mips", halfW, halfH, kBloomMips);
		return true;
	}

	void PostProcessing::UpdateVramBytes() noexcept
	{
		std::uint64_t total = 0ull;
		if (_lut)
			total += static_cast<std::uint64_t>(kLutSize) * kLutSize * kLutSize * 8ull;
		if (_baselineLut)
			total += static_cast<std::uint64_t>(kLutSize) * kLutSize * kLutSize * 8ull;
		if (_bloom)
			total += static_cast<std::uint64_t>(_bloom->desc.Width) * _bloom->desc.Height * 8ull * 4ull / 3ull;
		if (_localLog)
			total += static_cast<std::uint64_t>(_localLog->desc.Width) * _localLog->desc.Height * 2ull * 4ull / 3ull;
		if (_localGrid && _localLog) {
			const std::uint64_t gx = (_localLog->desc.Width + kGridTile - 1u) / kGridTile;
			const std::uint64_t gy = (_localLog->desc.Height + kGridTile - 1u) / kGridTile;
			total += gx * gy * kGridDepth * 8ull;
		}
		if (_fusionExposures) {
			const std::uint64_t fpx = static_cast<std::uint64_t>(_fusionExposures->desc.Width) * _fusionExposures->desc.Height;
			// Exposures(RGBA16F=8) + Weights(RGBA16F=8) + Blend(R16F=2) with 6-mip chain.
			total += fpx * 18ull * 4ull / 3ull;
		}
		_allocatedVramBytes.store(total, std::memory_order_relaxed);
	}

	void PostProcessing::OnPreImagespace()
	{
		cs::engine::SetVanillaBloomSuppressed(false);
		if (!CanRun() || !_lut || !_adaptation)
			return;
		auto* context = cs::engine::GetImmediateContext();
		auto* texture = cs::engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kMain);
		auto* scene = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kMain);
		if (!context || !texture || !scene)
			return;
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		const auto render = cs::render::GetRenderResolution().render;
		const UINT activeW = render.width > 0u ? (std::min)(render.width, desc.Width) : desc.Width;
		const UINT activeH = render.height > 0u ? (std::min)(render.height, desc.Height) : desc.Height;
		D3D11_TEXTURE2D_DESC activeDesc = desc;
		activeDesc.Width = activeW;
		activeDesc.Height = activeH;
		// The frame's parameters, resolved once: the passes below and BindTonemap read them. Day and night by game hour (or
		// the climate's windows); interiors count as day. The weather core's frame gives the interior flag, the hour and the
		// climate. Outdoors the weather's overrides of the grading come first, blended through its transition.
		const auto moment = cs::weather::Current();
		const bool interior = moment.interior;
		const float day = interior ? 1.0f : DayWeight(moment, _settings.dayFromClimate);
		// Evaluate per-weather grading against neutral defaults, then compose user's global sliders on top so
		// per-weather TOML packs never clobber user adjustments (e.g. Saturation, Contrast, Temperature) outdoors.
		pp::Settings weatherBase{};
		weatherBase.weatherGradingNight = _settings.weatherGradingNight;
		const auto weatherOnly = pp::ApplyWeatherGradingNight(
			weatherBase, cs::weather::Evaluate(_weather, weatherBase), day, interior);
		const auto evaluated = pp::ComposeWeatherAndUserSettings(_settings, weatherOnly);
		const float sceneIrradiance = interior ? 0.0f : Atmosphere::GetSingleton()->GetPhysicalGroundIrradiance();
		_frame = pp::Resolve(evaluated, { .interior = interior, .day = day, .sceneIrradiance = sceneIrradiance });
		// Preserve per-weather BloomIntensity overrides over built-in Look presets (Normalize already sets _settings.bloomIntensity
		// to the look's bloom when no weather overrides it).
		_frame.values.bloomIntensity = evaluated.bloomIntensity;
		// Apply selected Color Style preset (0.000 ms runtime: baked into the 64^3 LUT; strictly identity for "natural_aces").
		if (!_settings.colorStyle.empty() && _settings.colorStyle != pp::kDefaultStyleId) {
			const auto styles = GetColorStyles();
			if (const auto* style = pp::FindColorStyle(styles, _settings.colorStyle)) {
				const float nightFactor = interior ? 1.0f : std::lerp(std::clamp(_settings.styleNight, 0.0f, 1.0f), 1.0f, std::clamp(day, 0.0f, 1.0f));
				const float styleWeight = std::clamp(_settings.styleStrength, 0.0f, 1.0f) * nightFactor;
				pp::ApplyColorStyle(_frame.values, _frame.creativeLutStrength, *style, styleWeight, _settings.look == 0);
			}
		}
		const auto& values = _frame.values;
		// The first frame after a load meters afresh, and so does auto exposure switched back on; loading screens and the
		// main menu are not metered (only a pending reset, so the first frame ever has a level).
		const auto frameState = cs::render::GetFrameState();
		if (frameState.HasReset(static_cast<cs::render::ResetMask>(cs::render::ResetReason::kLoad)) || (values.autoExposure && !_autoExposureWasOn))
			_resetAdaptation = true;
		_autoExposureWasOn = values.autoExposure;

		// Update unified physical camera state (FOV follows game projection by default; updates dialogue target & ADS fade).
		const auto* timer = RE::BSTimer::GetSingleton();
		const float deltaSec = timer ? (std::max)(timer->realTimeDelta, 0.0f) : 0.0f;
		const auto camRecord = cs::engine::GetCapturedWorldCameraRecord(cs::engine::GetFrameCount());
		const float aspect = static_cast<float>(activeW) / static_cast<float>((std::max)(activeH, 1u));
		_camera.Update(values, camRecord ? &*camRecord : nullptr, frameState, aspect, deltaSec);
		const auto& camState = _camera.State();
		pp::camera_lens::Controller::SetVanillaLensFlareSuppressed(
			values.lensFlare && values.suppressVanillaLensFlare && values.lensFlareIntensity > 1e-4f);
		_dof.SyncVanillaSuppression(values.dof);
		_motionBlur.SyncVanillaSuppression(values.motionBlur);
		if (!values.dof)
			_dof.ReleaseResources();
		if (!values.motionBlur)
			_motionBlur.ReleaseResources();
		_lensFlareSRV = nullptr;

		const bool hdrActive = HDRDisplay::GetSingleton()->IsHdrActive();
		try {
			if (!hdrActive && !EnsureLutShader(values.tonemapper))
				return;
			if (values.bloom && !EnsureResources(activeDesc))
				return;
			cs::engine::ComputeOMScope scope(context);
			if (_resetAdaptation) {
				const UINT zero[4]{};
				context->ClearUnorderedAccessViewUint(_histogram->UAV(), zero);
			}
			if (!hdrActive) {
				UpdateLut(context);
				if (values.splitCompare)
					EnsureBaselineLut(context);
			}
			if (values.autoExposure && (!frameState.mainOrLoading || _resetAdaptation))
				Meter(context, scene, activeW, activeH);
			_localProduced = false;
			_localFusionActive = false;
			if (values.localExposure) {
				if (values.localExposureFusion && _fusionSetupCS && _fusionDownsampleCS && _fusionBlendCoarseCS && _fusionBlendLaplacianCS && _fusionBlendFinalCS &&
					EnsureFusionResources(activeW, activeH)) {
					ExposureFusion(context, scene, activeW, activeH, desc.Width, desc.Height);
					_localProduced = true;
					_localFusionActive = true;
				} else if (_localSetupCS && _localDownsampleCS && _localBlurHCS && _localBlurVCS && _localGridCS &&
						   EnsureLocalResources(activeDesc)) {
					LocalExposure(context, scene, activeW, activeH);
					_localProduced = true;
				}
			}
			if (values.bloom)
				Bloom(context, scene, activeW, activeH, desc.Width, desc.Height);
			if (values.lensFlare && !frameState.mainOrLoading) {
				// Always sample crisp pre-bloom HDR scene (kMain) directly instead of post-upsample blurred Bloom mip 0,
				// so pinpoint solar disks & lamps yield sharp ghosts, razor starbursts, and clean anamorphic streaks with zero sky fog.
				const float srcScaleU = static_cast<float>(activeW) / static_cast<float>((std::max)(desc.Width, 1u));
				const float srcScaleV = static_cast<float>(activeH) / static_cast<float>((std::max)(desc.Height, 1u));
				_lensFlareSRV = _lensFlare.Render(
					context, values, _frame, camState, scene, _adaptation->SRV(), activeW, activeH, srcScaleU, srcScaleV);
			} else if (!values.lensFlare) {
				_lensFlare.ReleaseResources();
			}
		} catch (const std::exception& e) {
			CS_LOG_EVERY_MS(L, 5000, spdlog::level::err, "Post Processing: frame skipped: {}", e.what());
			return;
		}
		if (!hdrActive && !_lutValid)
			return;
		EnsureCreativeLut();
		const float compensation = std::exp2(_frame.compensationEV);
		const float darkest = std::exp2(_frame.darkestEV);
		const float brightest = std::exp2(_frame.brightestEV);
		const auto& tint = _frame.nightTintColor;
		const auto outputRes = cs::render::GetRenderResolution().output;
		const float invOutW = 1.0f / static_cast<float>((std::max)(outputRes.width, 1u));
		const float invOutH = 1.0f / static_cast<float>((std::max)(outputRes.height, 1u));
		const bool splitActive = !hdrActive && values.splitCompare && _baselineLutValid;
		_grainPhase = std::fmod(_grainPhase + 1.0f, 1024.0f);
		_tonemapData = {
			.exposure = { values.autoExposure ? kExposureTarget * compensation : compensation, darkest, brightest, values.autoExposure ? 1.0f : 0.0f },
			.bloom = { values.bloomIntensity, values.bloomRadius, values.bloom ? 1.0f : 0.0f, kProducedMarker },
			.game = { values.gameCinematic, values.gameTint, values.gameFade, kProducedMarker },
			.creative = { _creativeLut ? _frame.creativeLutStrength : 0.0f, _creativeLutSize, values.gameLut, !hdrActive ? (1.0f / 255.0f) : 0.0f },
			.night = { _frame.purkinjeStrength, _frame.purkinjeStart, _frame.purkinjeFull, _frame.nightTint },
			.nightTint = { tint[0], tint[1], tint[2], _frame.nightExposureCurveEV },
			.local0 = { _localProduced ? values.localStrength : 0.0f, values.localHighlightContrast, values.localShadowContrast, values.localDetail },
			.local1 = { values.localBaseBlend, values.localMiddleGreyBias, values.localHighlightThreshold, values.localShadowThreshold },
			.local2 = { values.localKnee, (std::max)(values.localHaloLimit, 0.25f), kLocalLogMin, kLocalLogMax },
			.local3 = { static_cast<float>(activeW), static_cast<float>(activeH), _localFusionActive ? 1.0f : 0.0f, 0.0f },
			.camera0 = { values.sharpening, values.vignetteIntensity, values.vignetteSoftness, values.filmHalation },
			.camera1 = { values.filmGrain, values.filmGrainSize, values.chromaticAberration, _grainPhase },
			.camera2 = { _lensFlareSRV ? values.lensFlareIntensity : 0.0f, values.lensFlareDirt, camState.effectiveDistortion, values.chromaticFalloff },
			.camera3 = { values.peripheralSoftness, values.peripheralFalloff, camState.apertureVignetteBoost, camState.aspectRatio },
			.split = { splitActive ? std::clamp(values.splitComparePosition, 0.05f, 0.95f) : 0.0f, invOutW, invOutH, splitActive ? 1.0f : 0.0f }
		};
		StoreGlare(_tonemapData);
		_producedFrame.store(cs::engine::GetFrameCount(), std::memory_order_release);
		// Phase P5-A (V-2): ISHDR.hlsl calls PostProcess::Expose() and discards vanilla BloomTexture completely.
		cs::engine::SetVanillaBloomSuppressed(true);
	}

	ID3D11ShaderResourceView* PostProcessing::RunPreTonemapOpticalPasses(
		ID3D11DeviceContext* a_context,
		ID3D11ShaderResourceView* a_sceneSRV,
		ID3D11ShaderResourceView* a_pipboySRV)
	{
		if (!a_context || !a_sceneSRV)
			return nullptr;
		const auto& values = _frame.values;
		if (!values.dof && !values.motionBlur)
			return nullptr;
		const auto frameState = cs::render::GetFrameState();
		if (frameState.mainOrLoading)
			return nullptr;

		const auto camRecord = cs::engine::GetCapturedWorldCameraRecord(cs::engine::GetFrameCount());
		if (!camRecord)
			return nullptr;

		winrt::com_ptr<ID3D11Resource> sceneRes;
		a_sceneSRV->GetResource(sceneRes.put());
		const auto sceneTex = sceneRes.try_as<ID3D11Texture2D>();
		if (!sceneTex)
			return nullptr;
		D3D11_TEXTURE2D_DESC sceneDesc{};
		sceneTex->GetDesc(&sceneDesc);
		if (sceneDesc.SampleDesc.Count != 1u || sceneDesc.Width < 320u || sceneDesc.Height < 180u)
			return nullptr;

		UINT numVP = 1u;
		D3D11_VIEWPORT vp{};
		a_context->RSGetViewports(&numVP, &vp);
		const UINT activeW = (numVP > 0u && vp.Width >= 320.0f) ? (std::min)(static_cast<UINT>(vp.Width), sceneDesc.Width) : sceneDesc.Width;
		const UINT activeH = (numVP > 0u && vp.Height >= 180.0f) ? (std::min)(static_cast<UINT>(vp.Height), sceneDesc.Height) : sceneDesc.Height;

		auto* rawDepthSRV = cs::engine::GetSceneDepthSRV();
		auto* canonicalDepthSRV = cs::render::UpdateOutputCanonicalDepth(a_context, *camRecord);
		auto* materialClassSRV = a_pipboySRV ? a_pipboySRV : cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferAmbient);
		if (!canonicalDepthSRV || !rawDepthSRV || !materialClassSRV)
			return nullptr;

		UINT depthAllocW = sceneDesc.Width;
		UINT depthAllocH = sceneDesc.Height;
		{
			winrt::com_ptr<ID3D11Resource> depthRes;
			rawDepthSRV->GetResource(depthRes.put());
			if (const auto depthTex = depthRes.try_as<ID3D11Texture2D>()) {
				D3D11_TEXTURE2D_DESC depthDesc{};
				depthTex->GetDesc(&depthDesc);
				depthAllocW = depthDesc.Width;
				depthAllocH = depthDesc.Height;
			}
		}
		const auto liveRender = cs::render::ReadLiveResolution().render;
		const UINT depthActiveW = liveRender.width > 0u ? (std::min)(liveRender.width, depthAllocW) : depthAllocW;
		const UINT depthActiveH = liveRender.height > 0u ? (std::min)(liveRender.height, depthAllocH) : depthAllocH;

		static bool loggedOnce = false;
		if (!loggedOnce) {
			loggedOnce = true;
			L->info(
				"PostProcessing PreTonemap optical pipeline active: scene={}x{} active={}x{} depth={}x{} liveRender={}x{} fmt={}",
				sceneDesc.Width, sceneDesc.Height, activeW, activeH,
				depthAllocW, depthAllocH, depthActiveW, depthActiveH,
				static_cast<std::uint32_t>(sceneDesc.Format));
		}

		const bool hdrActive = HDRDisplay::GetSingleton()->IsHdrActive();
		const bool splitActive = !hdrActive && values.splitCompare && _baselineLutValid;
		const float splitX = splitActive ? std::clamp(values.splitComparePosition, 0.05f, 0.95f) : 0.0f;
		const auto& camState = _camera.State();

		ID3D11ShaderResourceView* currentSRV = a_sceneSRV;
		try {
			if (values.dof) {
				if (auto* dofOut = _dof.Render(
						a_context, values, camState, *camRecord,
						currentSRV, canonicalDepthSRV, rawDepthSRV, materialClassSRV,
						activeW, activeH, sceneDesc.Width, sceneDesc.Height,
						depthActiveW, depthActiveH, depthAllocW, depthAllocH,
						splitActive, splitX)) {
					currentSRV = dofOut;
				}
			}
			if (values.motionBlur) {
				auto* motionVectorSRV = cs::engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferMotionVectors);
				if (motionVectorSRV) {
					if (auto* mbOut = _motionBlur.Render(
							a_context, values, camState, *camRecord,
							currentSRV, motionVectorSRV, canonicalDepthSRV, rawDepthSRV, materialClassSRV,
							activeW, activeH, sceneDesc.Width, sceneDesc.Height,
							depthActiveW, depthActiveH, depthAllocW, depthAllocH,
							splitActive, splitX)) {
						currentSRV = mbOut;
					}
				}
			}
		} catch (const std::exception& e) {
			CS_LOG_EVERY_MS(L, 5000, spdlog::level::err, "Post Processing: PreTonemap lens pass skipped: {}", e.what());
			return nullptr;
		}
		return (currentSRV != a_sceneSRV) ? currentSRV : nullptr;
	}

	void PostProcessing::StoreGlare(TonemapCB& a_data)
	{
		_glareSources = nullptr;
		const auto& values = _frame.values;
		const auto* sources = cs::render::bright_sources::Current();
		if (!values.glare || !(values.glareStrength > 0.0f) || !sources)
			return;
		const auto camera = cs::engine::GetCapturedWorldCameraRecord(cs::engine::GetFrameCount());
		if (!camera)
			return;
		// The view's half extents from the projection's scales (the jitter left out: ISHDR runs on the resolved image).
		const auto& projection = camera->ProjectionUnjittered;
		if (!(projection._11 > 0.0f) || !(projection._22 > 0.0f))
			return;
		const auto basis = cs::engine::GetCameraWorldBasis(*camera);
		const auto onto = [](const float (&a_direction)[3], const DirectX::XMFLOAT3& a_axis) {
			return a_direction[0] * a_axis.x + a_direction[1] * a_axis.y + a_direction[2] * a_axis.z;
		};
		const std::uint32_t count = (std::min)(sources->count, cs::render::bright_sources::kMaxSources);
		for (std::uint32_t i = 0; i < count; ++i) {
			const auto& source = sources->sources[i];
			a_data.glareSource[i] = { onto(source.direction, basis.right), onto(source.direction, basis.up), onto(source.direction, basis.forward), source.angularRadius };
		}
		const float reach = (std::max)(values.glareReach, 1.0f);
		a_data.glare = { values.glareStrength, 1.0f / (reach * reach), 0.0f, static_cast<float>(count) };
		a_data.glareView = { 1.0f / projection._11, 1.0f / projection._22, 0.0f, 0.0f };
		_glareSources = sources->illuminance;
	}

	// Upstream HistogramAutoExposure: a 256-bin log histogram of the focus area, then the trimmed average adapts.
	void PostProcessing::Meter(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_scene, UINT a_width, UINT a_height)
	{
		const auto* timer = RE::BSTimer::GetSingleton();
		const float delta = timer ? (std::max)(timer->realTimeDelta, 0.0f) : 0.0f;
		const auto& values = _frame.values;
		// FO4: the adaptation in stops, faster toward a brighter level than toward a darker one, held while the weather's
		// lightning flashes.
		const float flash = (std::max)(cs::weather::Current().flash, cs::weather::CurrentDynamicState().lightningPulse);
		const bool held = flash > 0.0f;
		if (held && !_adaptationHeld)
			L->info("Post Processing: lightning flash {:.2f}, adaptation held", flash);
		_adaptationHeld = held;
		const auto lerpAt = [&](float a_speed) {
			return _resetAdaptation ? 1.0f : held ? 0.0f :
			                                        std::clamp(1.0f - std::exp(-delta * a_speed), 0.0f, 1.0f);
		};
		// FO4: the sky, the main depth's far plane, metered at a quarter of its area (in full without the depth).
		ID3D11ShaderResourceView* depth = cs::engine::GetDepthStencilDepthSRV(RE::BSGraphics::DepthStencilTargetID::kMain);
		const AutoExposureCB data{
			.adaptArea = { values.adaptAreaWidth, values.adaptAreaHeight },
			.adaptationRange = { std::exp2(_frame.darkestEV), std::exp2(_frame.brightestEV) },
			.adaptLerp = lerpAt(values.adaptSpeed * pp::kAdaptBrighterScale),
			.exposureCompensation = std::exp2(_frame.compensationEV),
			.purkinjeStartEV = 0.0f,
			.purkinjeMaxEV = 0.0f,
			.purkinjeStrength = 0.0f,
			.exposureTarget = kExposureTarget,
			.lowPercent = values.meteringLow,
			.highPercent = values.meteringHigh,
			.skyWeight = depth ? pp::kMeterSkyWeight : 1.0f,
			.adaptLerpDarker = lerpAt(values.adaptSpeed * pp::kAdaptDarkerScale),
			.reserved = { static_cast<float>(a_width), static_cast<float>(a_height) }
		};
		_resetAdaptation = false;
		_autoExposureCB->Update(data);
		ID3D11Buffer* buffer = _autoExposureCB->CB();
		a_context->CSSetConstantBuffers(1, 1, &buffer);
		ID3D11UnorderedAccessView* uavs[2]{ _histogram->UAV(), _adaptation->UAV() };
		a_context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
		ID3D11ShaderResourceView* inputs[2]{ a_scene, depth };
		a_context->CSSetShaderResources(0, 2, inputs);
		// Each 32x32 group thread samples one pixel of an 8x8 cell.
		{
			cs::render::annotation::ScopedEvent event("PostProcessing::Histogram");
			a_context->CSSetShader(_histogramCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(Groups(a_width, 32), 8), Groups(Groups(a_height, 32), 8), 1);
		}
		{
			cs::render::annotation::ScopedEvent event("PostProcessing::Average");
			a_context->CSSetShader(_averageCS.get(), nullptr, 0);
			a_context->Dispatch(1, 1, 1);
		}
		ID3D11ShaderResourceView* noSRVs[2]{};
		ID3D11UnorderedAccessView* noUAVs[2]{};
		a_context->CSSetShaderResources(0, 2, noSRVs);
		a_context->CSSetUnorderedAccessViews(0, 2, noUAVs, nullptr);
	}

	// Jimenez 2014 fused half-res COD bloom (FO4/PostProcessing/BloomCS.hlsl): fuses threshold + 13-tap Karis
	// downsample directly into half-res mip 0, then downsamples through mip 6 and tent-upsamples back to mip 0.
	void PostProcessing::Bloom(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_scene, UINT a_activeWidth, UINT a_activeHeight, UINT a_sourceWidth, UINT a_sourceHeight)
	{
		const float invSrcW = 1.0f / static_cast<float>((std::max)(a_sourceWidth, 1u));
		const float invSrcH = 1.0f / static_cast<float>((std::max)(a_sourceHeight, 1u));
		const float scaleX = static_cast<float>(a_activeWidth) * invSrcW;
		const float scaleY = static_cast<float>(a_activeHeight) * invSrcH;
		const float maxU = (std::max)(static_cast<float>(a_activeWidth) - 0.5f, 0.0f) * invSrcW;
		const float maxV = (std::max)(static_cast<float>(a_activeHeight) - 0.5f, 0.0f) * invSrcH;
		const auto& values = _frame.values;
		const float compensation = std::exp2(_frame.compensationEV);
		const float darkest = std::exp2(_frame.darkestEV);
		const float brightest = std::exp2(_frame.brightestEV);
		const bool applyLocalFusion = _localProduced && _localFusionActive && _fusionBlend && _fusionBlendSRVs[0] && values.localStrength > 0.0f;
		BloomCB data{
			.threshold = std::exp2(values.bloomThreshold),
			.upsampleRadius = values.bloomRadius,
			.upsampleMult = 1.0f,
			.currentMipMult = 1.0f,
			.sourceUvScale = { scaleX, scaleY, maxU, maxV },
			.exposure = { values.autoExposure ? kExposureTarget * compensation : compensation, darkest, brightest, values.autoExposure ? 1.0f : 0.0f },
			.localParams = { applyLocalFusion ? values.localStrength : 0.0f, _frame.nightExposureCurveEV, 0.0f, 0.0f }
		};
		_bloomCB->Update(data);
		ID3D11Buffer* buffer = _bloomCB->CB();
		a_context->CSSetConstantBuffers(1, 1, &buffer);
		ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
		a_context->CSSetSamplers(0, 1, &sampler);
		const UINT width = _bloom->desc.Width, height = _bloom->desc.Height;

		auto pass = [&](ID3D11ComputeShader* a_shader, ID3D11ShaderResourceView* a_color, ID3D11ShaderResourceView* a_bloomIn, UINT a_target, bool a_bindFusion = false) {
			ID3D11UnorderedAccessView* uav = _bloomMipUAVs[a_target].get();
			a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			ID3D11ShaderResourceView* srvs[4]{
				a_color,
				a_bloomIn,
				a_bindFusion && _adaptation ? _adaptation->SRV() : nullptr,
				a_bindFusion ? _fusionBlendSRVs[0].get() : nullptr
			};
			a_context->CSSetShaderResources(0, 4, srvs);
			a_context->CSSetShader(a_shader, nullptr, 0);
			a_context->Dispatch(Groups((std::max)(width >> a_target, 1u), 8), Groups((std::max)(height >> a_target, 1u), 8), 1);
			ID3D11ShaderResourceView* none[4]{};
			a_context->CSSetShaderResources(0, 4, none);
		};

		{
			cs::render::annotation::ScopedEvent event("PostProcessing::BloomPrefilter");
			pass(_bloomPrefilterCS.get(), a_scene, nullptr, 0, applyLocalFusion);
		}
		{
			cs::render::annotation::ScopedEvent event("PostProcessing::BloomDownsample");
			for (UINT mip = 0; mip + 1 < kBloomMips; ++mip)
				pass(_bloomDownsampleCS.get(), nullptr, _bloomMipSRVs[mip].get(), mip + 1);
		}
		{
			cs::render::annotation::ScopedEvent event("PostProcessing::BloomUpsample");
			for (int mip = static_cast<int>(kBloomMips) - 2; mip >= 0; --mip)
				pass(_bloomUpsampleCS.get(), nullptr, _bloomMipSRVs[static_cast<UINT>(mip) + 1].get(), static_cast<UINT>(mip));
		}

		ID3D11UnorderedAccessView* noUAV = nullptr;
		a_context->CSSetUnorderedAccessViews(0, 1, &noUAV, nullptr);
		sampler = nullptr;
		a_context->CSSetSamplers(0, 1, &sampler);
	}

	bool PostProcessing::EnsureLocalResources(const D3D11_TEXTURE2D_DESC& a_scene)
	{
		if (_localLog && _localLog->desc.Width == a_scene.Width && _localLog->desc.Height == a_scene.Height)
			return true;
		_localLog.reset();
		_localLogSRVs = {};
		_localLogUAVs = {};
		_localGrid = nullptr;
		_localGridSRV = nullptr;
		_localGridUAV = nullptr;
		_localBlurTemp.reset();
		_localBlurred.reset();
		auto* device = cs::engine::GetDevice();
		if (!device || (a_scene.Width >> kLocalBlurMip) == 0 || (a_scene.Height >> kLocalBlurMip) == 0)
			return false;
		constexpr auto kFormat = DXGI_FORMAT_R16_FLOAT;
		auto log = cs::render::CreateComputeTexture(a_scene.Width, a_scene.Height, kFormat, "PostProcessing/LocalLogLuminance", kLocalBlurMip + 1);
		for (UINT mip = 0; mip <= kLocalBlurMip; ++mip) {
			const D3D11_SHADER_RESOURCE_VIEW_DESC srv{ .Format = kFormat, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = mip, .MipLevels = 1 } };
			const D3D11_UNORDERED_ACCESS_VIEW_DESC uav{ .Format = kFormat, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = mip } };
			if (FAILED(device->CreateShaderResourceView(log->resource.get(), &srv, _localLogSRVs[mip].put())) ||
				FAILED(device->CreateUnorderedAccessView(log->resource.get(), &uav, _localLogUAVs[mip].put())))
				return false;
		}
		const D3D11_TEXTURE3D_DESC grid{ .Width = (a_scene.Width + kGridTile - 1) / kGridTile, .Height = (a_scene.Height + kGridTile - 1) / kGridTile, .Depth = kGridDepth, .MipLevels = 1, .Format = DXGI_FORMAT_R32G32_FLOAT, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, .CPUAccessFlags = 0, .MiscFlags = 0 };
		if (FAILED(device->CreateTexture3D(&grid, nullptr, _localGrid.put())) ||
			FAILED(device->CreateShaderResourceView(_localGrid.get(), nullptr, _localGridSRV.put())) ||
			FAILED(device->CreateUnorderedAccessView(_localGrid.get(), nullptr, _localGridUAV.put())))
			return false;
		cs::render::annotation::SetName(_localGrid.get(), "PostProcessing/LocalLuminanceGrid");
		const UINT blurWidth = a_scene.Width >> kLocalBlurMip, blurHeight = a_scene.Height >> kLocalBlurMip;
		_localBlurTemp = cs::render::CreateComputeTexture(blurWidth, blurHeight, kFormat, "PostProcessing/LocalBlurTemp");
		_localBlurred = cs::render::CreateComputeTexture(blurWidth, blurHeight, kFormat, "PostProcessing/LocalBlurred");
		_localLog = std::move(log);
		UpdateVramBytes();
		L->info("Post Processing: local exposure {}x{}, grid {}x{}x{}, broad blur {}x{}", a_scene.Width, a_scene.Height, grid.Width, grid.Height,
			kGridDepth, blurWidth, blurHeight);
		return true;
	}

	// Upstream LocalExposure: scene log luminance, its pyramid to mip 5, the broad Gaussian there, and the edge-aware
	// grid of 64-pixel tiles by 32 luminance bins. ISHDR resolves the base and the tonal remap.
	void PostProcessing::LocalExposure(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_scene, UINT a_width, UINT a_height)
	{
		cs::render::annotation::ScopedEvent event("PostProcessing::LocalExposure");
		const UINT blurWidth = _localBlurred->desc.Width, blurHeight = _localBlurred->desc.Height;
		const auto& values = _frame.values;
		const LocalExposureCB data{
			.manualExposure = 1.0f,
			.strength = values.localStrength,
			.highlightContrast = values.localHighlightContrast,
			.shadowContrast = values.localShadowContrast,
			.detailStrength = values.localDetail,
			.baseBlend = values.localBaseBlend,
			.blurRadius = (std::min)(blurWidth * std::clamp(values.localBlurSize, 0.0f, 100.0f) * 0.005f, kMaxLocalBlurRadius),
			.middleGreyBias = values.localMiddleGreyBias,
			.highlightThreshold = values.localHighlightThreshold,
			.shadowThreshold = values.localShadowThreshold,
			.inputWidth = a_width,
			.inputHeight = a_height,
			.blurredWidth = blurWidth,
			.blurredHeight = blurHeight,
			.logLuminanceMin = kLocalLogMin,
			.logLuminanceMax = kLocalLogMax,
			.padding = {}
		};
		_localCB->Update(data);
		ID3D11Buffer* buffer = _localCB->CB();
		a_context->CSSetConstantBuffers(1, 1, &buffer);
		ID3D11SamplerState* samplers[2]{ cs::render::GetLinearClampSampler(), _mirrorSampler.get() };
		a_context->CSSetSamplers(0, 2, samplers);

		auto pass = [&](ID3D11ComputeShader* a_shader, ID3D11ShaderResourceView* a_color, ID3D11ShaderResourceView* a_log,
						ID3D11UnorderedAccessView* a_output, ID3D11UnorderedAccessView* a_grid, UINT a_x, UINT a_y) {
			ID3D11UnorderedAccessView* uavs[2]{ a_output, a_grid };
			a_context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
			ID3D11ShaderResourceView* srvs[2]{ a_color, a_log };
			a_context->CSSetShaderResources(0, 2, srvs);
			a_context->CSSetShader(a_shader, nullptr, 0);
			a_context->Dispatch(a_x, a_y, 1);
			ID3D11ShaderResourceView* noSRVs[2]{};
			ID3D11UnorderedAccessView* noUAVs[2]{};
			a_context->CSSetShaderResources(0, 2, noSRVs);
			a_context->CSSetUnorderedAccessViews(0, 2, noUAVs, nullptr);
		};
		const auto mipSize = [](UINT a_size, UINT a_mip) { return (std::max)(1u, (a_size + (1u << a_mip) - 1u) >> a_mip); };

		pass(_localSetupCS.get(), a_scene, nullptr, _localLogUAVs[0].get(), nullptr, Groups(a_width, 8), Groups(a_height, 8));
		for (UINT mip = 1; mip <= kLocalBlurMip; ++mip)
			pass(_localDownsampleCS.get(), nullptr, _localLogSRVs[mip - 1].get(), _localLogUAVs[mip].get(), nullptr,
				Groups(mipSize(a_width, mip), 8), Groups(mipSize(a_height, mip), 8));
		pass(_localBlurHCS.get(), nullptr, _localLogSRVs[kLocalBlurMip].get(), _localBlurTemp->uav.get(), nullptr, Groups(blurWidth, 8), Groups(blurHeight, 8));
		pass(_localBlurVCS.get(), nullptr, _localBlurTemp->srv.get(), _localBlurred->uav.get(), nullptr, Groups(blurWidth, 8), Groups(blurHeight, 8));
		pass(_localGridCS.get(), nullptr, _localLogSRVs[0].get(), nullptr, _localGridUAV.get(), Groups(a_width, kGridTile), Groups(a_height, kGridTile));

		ID3D11SamplerState* noSamplers[2]{};
		a_context->CSSetSamplers(0, 2, noSamplers);
	}

	bool PostProcessing::EnsureFusionResources(UINT a_activeWidth, UINT a_activeHeight)
	{
		const UINT halfW = (std::max)(1u, a_activeWidth >> 1);
		const UINT halfH = (std::max)(1u, a_activeHeight >> 1);
		if (_fusionBlend && _fusionBlend->desc.Width == halfW && _fusionBlend->desc.Height == halfH)
			return true;
		_fusionExposures.reset();
		_fusionWeights.reset();
		_fusionBlend.reset();
		_fusionExpSRVs = {};
		_fusionWgtSRVs = {};
		_fusionBlendSRVs = {};
		_fusionExpUAVs = {};
		_fusionWgtUAVs = {};
		_fusionBlendUAVs = {};
		auto* device = cs::engine::GetDevice();
		if (!device || (halfW >> (kFusionMips - 1)) == 0 || (halfH >> (kFusionMips - 1)) == 0)
			return false;
		auto makePyramid = [&](std::unique_ptr<buffer::Texture2D>& a_tex,
							   std::array<winrt::com_ptr<ID3D11ShaderResourceView>, kFusionMips>& a_srvs,
							   std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kFusionMips>& a_uavs,
							   DXGI_FORMAT a_format, const char* a_name) -> bool {
			auto tex = cs::render::CreateComputeTexture(halfW, halfH, a_format, a_name, kFusionMips);
			if (!tex)
				return false;
			for (UINT mip = 0; mip < kFusionMips; ++mip) {
				const D3D11_SHADER_RESOURCE_VIEW_DESC srv{ .Format = a_format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = mip, .MipLevels = 1 } };
				const D3D11_UNORDERED_ACCESS_VIEW_DESC uav{ .Format = a_format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = mip } };
				if (FAILED(device->CreateShaderResourceView(tex->resource.get(), &srv, a_srvs[mip].put())) ||
					FAILED(device->CreateUnorderedAccessView(tex->resource.get(), &uav, a_uavs[mip].put())))
					return false;
			}
			a_tex = std::move(tex);
			return true;
		};
		if (!makePyramid(_fusionExposures, _fusionExpSRVs, _fusionExpUAVs, DXGI_FORMAT_R16G16B16A16_FLOAT, "PostProcessing/FusionExposures") ||
			!makePyramid(_fusionWeights, _fusionWgtSRVs, _fusionWgtUAVs, DXGI_FORMAT_R16G16B16A16_FLOAT, "PostProcessing/FusionWeights") ||
			!makePyramid(_fusionBlend, _fusionBlendSRVs, _fusionBlendUAVs, DXGI_FORMAT_R16_FLOAT, "PostProcessing/FusionBlend")) {
			_fusionExposures.reset();
			_fusionWeights.reset();
			_fusionBlend.reset();
			return false;
		}
		UpdateVramBytes();
		L->info("Post Processing: Exposure Fusion Laplacian pyramid {}x{} ({} mips)", halfW, halfH, kFusionMips);
		return true;
	}

	// UE 5.6 Exposure Fusion Laplacian pyramid (Mertens et al. 2007; PostProcessLocalExposure.usf).
	void PostProcessing::ExposureFusion(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_scene, UINT a_activeWidth, UINT a_activeHeight, UINT a_sourceWidth, UINT a_sourceHeight)
	{
		cs::render::annotation::ScopedEvent event("PostProcessing::ExposureFusion");
		const auto& values = _frame.values;
		const float compensation = std::exp2(_frame.compensationEV);
		const float darkest = std::exp2(_frame.darkestEV);
		const float brightest = std::exp2(_frame.brightestEV);
		// Map the existing contrast sliders monotonically (1.0 = identity, lower = stronger highlight compression / shadow lift).
		// Symmetric 4-stop span on both highlights (-4..0 EV) and shadows (0..+4 EV) gives night lamps full recovery headroom.
		const float hiScale = std::exp2(-4.0f * (1.0f - std::clamp(values.localHighlightContrast, 0.0f, 1.0f)));
		const float loScale = std::exp2(4.0f * (1.0f - std::clamp(values.localShadowContrast, 0.0f, 1.0f)));
		const float targetLinear = kExposureTarget * std::exp2(values.localMiddleGreyBias + _settings.exposureCompensation);
		const float targetTonemapped = std::sqrt((std::max)(targetLinear, 0.0f) / (1.0f + (std::max)(targetLinear, 0.0f)));
		const float invSrcW = 1.0f / static_cast<float>((std::max)(a_sourceWidth, 1u));
		const float invSrcH = 1.0f / static_cast<float>((std::max)(a_sourceHeight, 1u));
		const ExposureFusionCB data{
			.exposure = { values.autoExposure ? kExposureTarget * compensation : compensation, darkest, brightest, values.autoExposure ? 1.0f : 0.0f },
			.fusionParams = { hiScale, loScale, targetTonemapped, _frame.nightExposureCurveEV },
			.sourceUvScale = {
				static_cast<float>(a_activeWidth) * invSrcW,
				static_cast<float>(a_activeHeight) * invSrcH,
				(std::max)(static_cast<float>(a_activeWidth) - 0.5f, 0.0f) * invSrcW,
				(std::max)(static_cast<float>(a_activeHeight) - 0.5f, 0.0f) * invSrcH }
		};
		_fusionCB->Update(data);
		ID3D11Buffer* buffer = _fusionCB->CB();
		a_context->CSSetConstantBuffers(1, 1, &buffer);
		ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
		a_context->CSSetSamplers(0, 1, &sampler);

		const UINT baseW = _fusionBlend->desc.Width;
		const UINT baseH = _fusionBlend->desc.Height;
		const auto mipW = [baseW](UINT a_mip) { return (std::max)(1u, baseW >> a_mip); };
		const auto mipH = [baseH](UINT a_mip) { return (std::max)(1u, baseH >> a_mip); };
		ID3D11ShaderResourceView* noSRVs[6]{};
		ID3D11UnorderedAccessView* noUAVs[3]{};

		// 1. Half-res setup -> exposures mip 0 (u0) & weights mip 0 (u1).
		{
			ID3D11ShaderResourceView* srvs[2]{ a_scene, _adaptation->SRV() };
			ID3D11UnorderedAccessView* uavs[2]{ _fusionExpUAVs[0].get(), _fusionWgtUAVs[0].get() };
			a_context->CSSetShaderResources(0, 2, srvs);
			a_context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
			a_context->CSSetShader(_fusionSetupCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(baseW, 8), Groups(baseH, 8), 1);
			a_context->CSSetShaderResources(0, 2, noSRVs);
			a_context->CSSetUnorderedAccessViews(0, 2, noUAVs, nullptr);
		}
		// 2. Simultaneous 2x Gaussian downsample of exposures & weights (mip 1..kFusionMips-1).
		a_context->CSSetShader(_fusionDownsampleCS.get(), nullptr, 0);
		for (UINT mip = 1; mip < kFusionMips; ++mip) {
			ID3D11ShaderResourceView* srvs[2]{ _fusionExpSRVs[mip - 1].get(), _fusionWgtSRVs[mip - 1].get() };
			ID3D11UnorderedAccessView* uavs[2]{ _fusionExpUAVs[mip].get(), _fusionWgtUAVs[mip].get() };
			a_context->CSSetShaderResources(2, 2, srvs);
			a_context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
			a_context->Dispatch(Groups(mipW(mip), 8), Groups(mipH(mip), 8), 1);
			a_context->CSSetShaderResources(2, 2, noSRVs);
			a_context->CSSetUnorderedAccessViews(0, 2, noUAVs, nullptr);
		}
		// 3. Coarsest mip blend -> fusionBlend mip (kFusionMips - 1) (u2).
		{
			constexpr UINT coarse = kFusionMips - 1;
			ID3D11ShaderResourceView* srvs[2]{ _fusionExpSRVs[coarse].get(), _fusionWgtSRVs[coarse].get() };
			ID3D11UnorderedAccessView* uav = _fusionBlendUAVs[coarse].get();
			a_context->CSSetShaderResources(2, 2, srvs);
			a_context->CSSetUnorderedAccessViews(2, 1, &uav, nullptr);
			a_context->CSSetShader(_fusionBlendCoarseCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(mipW(coarse), 8), Groups(mipH(coarse), 8), 1);
			a_context->CSSetShaderResources(2, 2, noSRVs);
			a_context->CSSetUnorderedAccessViews(2, 1, noUAVs, nullptr);
		}
		// 4. Laplacian reconstruction from coarsest-1 up to mip 0 -> fusionBlend mip 0 (u2) stores signed log2 exposure gain.
		for (int mip = static_cast<int>(kFusionMips) - 2; mip >= 0; --mip) {
			const auto fine = static_cast<UINT>(mip);
			const auto coarse = fine + 1u;
			ID3D11ShaderResourceView* srvs[4]{ _fusionExpSRVs[fine].get(), _fusionWgtSRVs[fine].get(), _fusionExpSRVs[coarse].get(), _fusionBlendSRVs[coarse].get() };
			ID3D11UnorderedAccessView* uav = _fusionBlendUAVs[fine].get();
			a_context->CSSetShaderResources(2, 4, srvs);
			a_context->CSSetUnorderedAccessViews(2, 1, &uav, nullptr);
			a_context->CSSetShader(fine == 0u ? _fusionBlendFinalCS.get() : _fusionBlendLaplacianCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(mipW(fine), 8), Groups(mipH(fine), 8), 1);
			a_context->CSSetShaderResources(2, 4, noSRVs);
			a_context->CSSetUnorderedAccessViews(2, 1, noUAVs, nullptr);
		}

		sampler = nullptr;
		a_context->CSSetSamplers(0, 1, &sampler);
	}

	PostProcessing::ColorCB PostProcessing::BuildColorConstants(const Settings& a_values, std::uint32_t a_tonemapper)
	{
		const auto curve = (std::min)(a_tonemapper, static_cast<std::uint32_t>(pp::kTonemappers.size() - 1));
		const auto& tonemapper = pp::kTonemappers[curve];
		ColorCB data{};
		data.asccdl[0] = { 1.0f, 1.0f, 1.0f, 0.0f };
		data.asccdl[1] = { 1.0f, 1.0f, 1.0f, 0.0f };
		// colorgrading.hlsl passes liftgammagain[k].gbar -> (r, g, b, luma), so C++ packs (luma, r, g, b).
		data.liftgammagain[0] = { 0.0f, a_values.sdrLift[0], a_values.sdrLift[1], a_values.sdrLift[2] };
		data.liftgammagain[1] = { 0.0f, a_values.sdrGamma[0], a_values.sdrGamma[1], a_values.sdrGamma[2] };
		data.liftgammagain[2] = { 1.0f, a_values.sdrGain[0], a_values.sdrGain[1], a_values.sdrGain[2] };
		data.inOutGamma = { 1.0f, 1.0f, 1.0f, 1.0f };
		const auto params = pp::CurveParameters(a_values, curve);
		data.oklchSaturation = { a_values.saturation, a_values.vibrance, a_values.hueShift, 0.0f };
		const std::array<settings::Float3, 7> bands{
			a_values.oklchRed, a_values.oklchOrange, a_values.oklchYellow,
			a_values.oklchGreen, a_values.oklchCyan, a_values.oklchBlue, a_values.oklchMagenta
		};
		for (std::size_t i = 0; i < 7; ++i)
			data.oklchColorMixer[i] = { bands[i][0], bands[i][1], bands[i][2], 0.0f };
		data.contrast = { a_values.contrast, a_values.contrast, a_values.contrast, 0.0f };
		data.pivot = { pp::kContrastPivot, pp::kContrastPivot, pp::kContrastPivot, 0.0f };
		data.exposureTemperatureTint = { std::exp2(a_values.gradingExposure), a_values.temperature, a_values.tint, 0.0f };
		data.shadows = { a_values.shadowsGain[0], a_values.shadowsGain[1], a_values.shadowsGain[2], 0.0f };
		data.midtones = { a_values.midtonesGain[0], a_values.midtonesGain[1], a_values.midtonesGain[2], 0.0f };
		data.highlights = { a_values.highlightsGain[0], a_values.highlightsGain[1], a_values.highlightsGain[2], 0.0f };
		data.shadowsOffset = { a_values.shadowsOffset[0], a_values.shadowsOffset[1], a_values.shadowsOffset[2], 0.0f };
		data.midtonesOffset = { a_values.midtonesOffset[0], a_values.midtonesOffset[1], a_values.midtonesOffset[2], 0.0f };
		data.highlightsOffset = { a_values.highlightsOffset[0], a_values.highlightsOffset[1], a_values.highlightsOffset[2], 0.0f };
		data.shadowsHighlightsRange = { 0.0f, 0.3f, 0.55f, 1.0f };
		data.tonemapParams[0] = { params[0], params[1], params[2], params[3] };
		data.tonemapParams[1] = { params[4], params[5], params[6], params[7] };
		static const std::size_t xyz = SpaceIndex("XYZ");
		StoreMatrix(AdaptedMatrix(kInputSpace, kWorkingSpace), data.inputToWorking);
		StoreMatrix(AdaptedMatrix(kWorkingSpace, static_cast<std::size_t>(tonemapper.input)), data.workingToTonemap);
		StoreMatrix(AdaptedMatrix(static_cast<std::size_t>(tonemapper.output), kOutputSpace), data.tonemapToOutput);
		StoreMatrix(AdaptedMatrix(kWorkingSpace, xyz), data.workingToXYZ);
		StoreMatrix(AdaptedMatrix(xyz, kWorkingSpace), data.xyzToWorking);
		data.workingWhitePoint = { 0.3127f, 0.3290f, 0.0f, 0.0f };
		// The LUT holds grading and tone mapping only; ISHDR applies the game's cinematic, tint and fade after it.
		data.cinematic = { 1.0f, 1.0f, 1.0f, 1.0f };
		data.logType = kLogType;
		data.enableTonemap = 1;
		data.enableColorSpaceTransform = 1;
		data.hdrPeakNits = 1000.0f;
		data.hdrPaperWhiteNits = 203.0f;
		return data;
	}

	// Upstream CSLUTGen, regenerated only when its constants or generator change.
	void PostProcessing::UpdateLut(ID3D11DeviceContext* a_context)
	{
		const ColorCB data = BuildColorConstants(_frame.values, _lutTonemapper);
		if (_lutValid && std::memcmp(&data, _lutKey.data(), sizeof(ColorCB)) == 0)
			return;
		cs::render::annotation::ScopedEvent event("PostProcessing::Lut");
		_colorCB->Update(data);
		ID3D11Buffer* buffer = _colorCB->CB();
		a_context->CSSetConstantBuffers(1, 1, &buffer);
		ID3D11UnorderedAccessView* uav = _lut->uav.get();
		a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		a_context->CSSetShader(_lutCS.get(), nullptr, 0);
		a_context->Dispatch(kLutSize / 8, kLutSize / 8, kLutSize / 8);
		uav = nullptr;
		a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		std::memcpy(_lutKey.data(), &data, sizeof(ColorCB));
		_lutValid = true;
	}

	// Lazy-allocated neutral ACES baseline LUT for live split-screen Before/After comparison.
	void PostProcessing::EnsureBaselineLut(ID3D11DeviceContext* a_context)
	{
		if (!_baselineLut) {
			auto* device = cs::engine::GetDevice();
			if (!device)
				return;
			const D3D11_TEXTURE3D_DESC lut{
				.Width = kLutSize,
				.Height = kLutSize,
				.Depth = kLutSize,
				.MipLevels = 1,
				.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
				.CPUAccessFlags = 0,
				.MiscFlags = 0
			};
			_baselineLut = std::make_unique<buffer::Texture3D>(device, lut, true);
			_baselineLut->SetName("PostProcessing/BaselineGradingLUT");
			_baselineLutValid = false;
		}
		constexpr std::uint32_t kAcesTonemapper = 2;  // ACES in kTonemappers
		if (!_baselineLutCS) {
			const auto& tm = pp::kTonemappers[kAcesTonemapper];
			const std::string fn(tm.function);
			_baselineLutCS = Compile("PostProcessing/BaselineLUT.ACESTonemap.CS", kGradingPath, "CSLUTGen", { { "TONEMAP_FUNC", fn.c_str() } });
			if (!_baselineLutCS)
				return;
		}
		// Pure neutral ACES baseline LUT (cached once; style exposure offsets stay inside the active LUT).
		Settings neutral{};
		neutral.tonemapper = kAcesTonemapper;
		const ColorCB data = BuildColorConstants(neutral, kAcesTonemapper);
		if (_baselineLutValid && std::memcmp(&data, _baselineLutKey.data(), sizeof(ColorCB)) == 0)
			return;
		cs::render::annotation::ScopedEvent event("PostProcessing::BaselineLut");
		_colorCB->Update(data);
		ID3D11Buffer* buffer = _colorCB->CB();
		a_context->CSSetConstantBuffers(1, 1, &buffer);
		ID3D11UnorderedAccessView* uav = _baselineLut->uav.get();
		a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		a_context->CSSetShader(_baselineLutCS.get(), nullptr, 0);
		a_context->Dispatch(kLutSize / 8, kLutSize / 8, kLutSize / 8);
		uav = nullptr;
		a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		std::memcpy(_baselineLutKey.data(), &data, sizeof(ColorCB));
		_baselineLutValid = true;
	}

	void PostProcessing::BindTonemap(ID3D11DeviceContext* a_context)
	{
		if (!a_context || !_tonemapCB.CB())
			return;
		const bool produced = CanRun() && _producedFrame.load(std::memory_order_acquire) == cs::engine::GetFrameCount();
		ID3D11Buffer* buffer = _tonemapCB.Update(produced ? _tonemapData : TonemapCB{});
		cs::engine::BindInjectionConstantBuffers(a_context, cs::render::kPostProcessConstantsSlot.first, 1, &buffer);
		ID3D11ShaderResourceView* lensFlare = produced ? _lensFlareSRV : nullptr;
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kPostProcessLensFlareSlot.first, 1, &lensFlare);
		ID3D11ShaderResourceView* views[4]{
			produced ? _adaptation->SRV() : nullptr,
			produced && _frame.values.bloom && _bloom ? _bloomMipSRVs[0].get() : nullptr,
			produced && _lutValid ? _lut->srv.get() : nullptr,
			produced ? _creativeLut.get() : nullptr
		};
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kPostProcessTonemapSlot.first, 4, views);
		const bool local = produced && _localProduced;
		ID3D11ShaderResourceView* localViews[2]{
			local && !_localFusionActive ? _localGridSRV.get() : nullptr,
			local ? (_localFusionActive ? _fusionBlendSRVs[0].get() : _localBlurred->srv.get()) : nullptr
		};
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kPostProcessLocalExposureSlot.first, 2, localViews);
		// The tonemap's glare reads it only while its row is set, which it is on the frames that publish it.
		ID3D11ShaderResourceView* glare = produced ? _glareSources : nullptr;
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kPostProcessGlareSlot.first, 1, &glare);
		ID3D11ShaderResourceView* baseline = (produced && _frame.values.splitCompare && _baselineLutValid && _baselineLut) ? _baselineLut->srv.get() : nullptr;
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kPostProcessSplitBaselineSlot.first, 1, &baseline);

		// Intercept ISHDR BLEND directly at its draw call inside ImageSpaceEffectHDR::Render:
		// PS t0 (AE/NG) or t1 (OG) is guaranteed to be the exact post-TAA / post-DLSS-SR linear HDR scene texture,
		// and t3 (PipboyMask) distinguishes the final full-res BLEND pass from HDR DOWNSAMPLE sub-passes.
		if (produced && cs::engine::IsInsideTonemap() && (_frame.values.dof || _frame.values.motionBlur)) {
			winrt::com_ptr<ID3D11ShaderResourceView> pipboySRV;
			a_context->PSGetShaderResources(3, 1, pipboySRV.put());
			if (pipboySRV) {
				const UINT sceneSlot = REX::FModule::IsRuntimeOG() ? 1u : 0u;
				const auto frameCount = cs::engine::GetFrameCount();
				if (_preTonemapFrame != frameCount) {
					winrt::com_ptr<ID3D11ShaderResourceView> sceneSRV;
					a_context->PSGetShaderResources(sceneSlot, 1, sceneSRV.put());
					_preTonemapFrame = frameCount;
					_preTonemapOutputSRV = RunPreTonemapOpticalPasses(a_context, sceneSRV.get(), pipboySRV.get());

					// Re-evaluate Local Exposure / Exposure Fusion on the post-DoF/post-MotionBlur scene so
					// pre-DoF sharp silhouette luminance ratios are never stamped onto optically blurred pixels.
					if (_preTonemapOutputSRV && _localProduced && _frame.values.localExposure) {
						winrt::com_ptr<ID3D11Resource> outRes;
						_preTonemapOutputSRV->GetResource(outRes.put());
						if (const auto outTex = outRes.try_as<ID3D11Texture2D>()) {
							D3D11_TEXTURE2D_DESC outDesc{};
							outTex->GetDesc(&outDesc);
							UINT numVP = 1u;
							D3D11_VIEWPORT vp{};
							a_context->RSGetViewports(&numVP, &vp);
							const UINT outActiveW = (numVP > 0u && vp.Width >= 320.0f) ? (std::min)(static_cast<UINT>(vp.Width), outDesc.Width) : outDesc.Width;
							const UINT outActiveH = (numVP > 0u && vp.Height >= 180.0f) ? (std::min)(static_cast<UINT>(vp.Height), outDesc.Height) : outDesc.Height;
							cs::engine::ComputeOMScope omScope(a_context, 6, 3, 2, 2);
							if (_localFusionActive && _fusionSetupCS && _fusionDownsampleCS && _fusionBlendCoarseCS && _fusionBlendLaplacianCS && _fusionBlendFinalCS && _fusionBlend) {
								ExposureFusion(a_context, _preTonemapOutputSRV, outActiveW, outActiveH, outDesc.Width, outDesc.Height);
							} else if (!_localFusionActive && _localSetupCS && _localDownsampleCS && _localBlurHCS && _localBlurVCS && _localGridCS && _localLog &&
									   _localLog->desc.Width == outActiveW && _localLog->desc.Height == outActiveH) {
								LocalExposure(a_context, _preTonemapOutputSRV, outActiveW, outActiveH);
							}
						}
					}
				}
				if (_preTonemapOutputSRV) {
					cs::engine::OverrideInjectionFrameShaderResource(a_context, sceneSlot, _preTonemapOutputSRV);
					if (_localProduced) {
						ID3D11ShaderResourceView* refreshedLocalViews[2]{
							!_localFusionActive ? _localGridSRV.get() : nullptr,
							_localFusionActive ? _fusionBlendSRVs[0].get() : _localBlurred->srv.get()
						};
						cs::engine::BindInjectionShaderResources(a_context, cs::render::kPostProcessLocalExposureSlot.first, 2, refreshedLocalViews);
					}
				}
			}
		}
	}

	std::optional<PostProcessing::SplitScreenInfo> PostProcessing::SplitScreenState() const
	{
		if (!CanRun() || !_settings.splitCompare || HDRDisplay::GetSingleton()->IsHdrActive())
			return std::nullopt;
		const bool zh = i18n::IsChinese();
		return SplitScreenInfo{
			.position = std::clamp(_settings.splitComparePosition, 0.05f, 0.95f),
			.leftLabel = zh ? "默认 ACES" : "Default ACES",
			.rightLabel = ActiveStyleDisplayName(zh)
		};
	}

	void PostProcessing::SetSplitCompareEnabled(bool a_enabled)
	{
		cs::render::PostToFrame([this, a_enabled] {
			toml::table patch;
			patch.insert("SplitCompare", a_enabled);
			std::string err;
			(void)FeatureManager::Get().CommitLiveSettings(*this, patch, settings::Scope::kImmediate, settings::Persist::kNo, "PostProcessing::SplitCompare", err);
		});
	}

	void PostProcessing::SetSplitComparePosition(float a_pos)
	{
		cs::render::PostToFrame([this, a_pos] {
			toml::table patch;
			patch.insert("SplitComparePosition", static_cast<double>(std::clamp(a_pos, 0.05f, 0.95f)));
			std::string err;
			(void)FeatureManager::Get().CommitLiveSettings(*this, patch, settings::Scope::kImmediate, settings::Persist::kNo, "PostProcessing::SplitComparePosition", err);
		});
	}

	std::vector<post_processing::ColorStylePreset> PostProcessing::GetColorStyles()
	{
		std::scoped_lock lock(_catalogMutex);
		if (!_styleCatalogLoaded) {
			_styleCatalog = pp::BuildColorStyleCatalog();
			_styleCatalogLoaded = true;
		}
		return _styleCatalog;
	}

	void PostProcessing::RefreshColorStyles()
	{
		std::scoped_lock lock(_catalogMutex);
		_styleCatalog = pp::BuildColorStyleCatalog();
		_styleCatalogLoaded = true;
	}

	std::vector<std::string> PostProcessing::GetAvailableCreativeLuts()
	{
		std::scoped_lock lock(_catalogMutex);
		if (!_lutFilesLoaded) {
			_lutFiles.clear();
			std::error_code ec;
			if (std::filesystem::is_directory(kLutFolder, ec)) {
				for (const auto& entry : std::filesystem::directory_iterator(kLutFolder, ec)) {
					if (!entry.is_regular_file(ec))
						continue;
					auto ext = entry.path().extension().string();
					std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
					if (ext == ".cube" || ext == ".png" || ext == ".dds" || ext == ".tga")
						_lutFiles.push_back(entry.path().filename().string());
				}
				std::ranges::sort(_lutFiles);
			}
			_lutFilesLoaded = true;
		}
		return _lutFiles;
	}

	void PostProcessing::RefreshCreativeLuts()
	{
		{
			std::scoped_lock lock(_catalogMutex);
			_lutFilesLoaded = false;
		}
		(void)GetAvailableCreativeLuts();
		RefreshColorStyles();
	}

	std::string PostProcessing::ActiveStyleDisplayName(bool a_chinese) const
	{
		std::scoped_lock lock(_catalogMutex);
		const auto& catalog = _styleCatalogLoaded ? _styleCatalog : pp::BuiltinColorStyles();
		if (const auto* s = pp::FindColorStyle(catalog, _settings.colorStyle))
			return a_chinese ? s->nameZh : s->nameEn;
		return a_chinese ? "自然写实 (默认 ACES)" : "Natural ACES (Default)";
	}

	bool PostProcessing::ApplyColorStyleId(const std::string& a_styleId)
	{
		cs::render::PostToFrame([this, a_styleId] {
			toml::table patch;
			patch.insert("ColorStyle", a_styleId);
			std::string err;
			(void)FeatureManager::Get().CommitLiveSettings(*this, patch, settings::Scope::kAll, settings::Persist::kNow, "PostProcessing::ApplyColorStyle", err);
		});
		return true;
	}

	bool PostProcessing::SaveCurrentAsCustomStyle(const std::string& a_name, std::string& a_error)
	{
		std::string sanitized;
		sanitized.reserve(a_name.size());
		for (unsigned char c : a_name) {
			if (std::isalnum(c))
				sanitized.push_back(static_cast<char>(std::tolower(c)));
			else if (c == ' ' || c == '-' || c == '_')
				sanitized.push_back('_');
		}
		while (!sanitized.empty() && sanitized.front() == '_')
			sanitized.erase(sanitized.begin());
		while (!sanitized.empty() && sanitized.back() == '_')
			sanitized.pop_back();
		if (sanitized.empty()) {
			a_error = "Please enter an ASCII/alphanumeric style name.";
			return false;
		}
		for (const auto& b : pp::BuiltinColorStyles()) {
			if (b.id == sanitized) {
				sanitized += "_custom";
				break;
			}
		}
		// Bake effective resolved grading deltas into a portable user style TOML.
		const auto& v = _frame.values;
		pp::ColorStylePreset custom{
			.id = sanitized,
			.nameEn = a_name,
			.nameZh = a_name,
			.tagEn = "Custom",
			.tagZh = "自定义",
			.descEn = "Custom style saved from current Post Processing grading.",
			.descZh = "从当前后期调色保存的自定义风格。",
			.previewFile = sanitized + ".png",
			.isBuiltin = false,
			.isLutBacked = !v.creativeLut.empty(),
			.preferredTonemapper = static_cast<std::int32_t>(v.tonemapper),
			.exposureOffsetEV = 0.0f,
			.temperatureDelta = v.temperature - 65.0f,
			.tintDelta = v.tint,
			.contrastMult = v.contrast,
			.saturationMult = v.saturation,
			.vibranceMult = v.vibrance,
			.hueShift = v.hueShift,
			.shadowsGain = v.shadowsGain,
			.midtonesGain = v.midtonesGain,
			.highlightsGain = v.highlightsGain,
			.shadowsOffset = v.shadowsOffset,
			.midtonesOffset = v.midtonesOffset,
			.highlightsOffset = v.highlightsOffset,
			.sdrLift = v.sdrLift,
			.sdrGamma = v.sdrGamma,
			.sdrGain = v.sdrGain,
			.oklchMixer = { v.oklchRed, v.oklchOrange, v.oklchYellow, v.oklchGreen, v.oklchCyan, v.oklchBlue, v.oklchMagenta },
			.creativeLutFile = v.creativeLut,
			.creativeLutStrength = v.creativeLut.empty() ? 0.0f : _frame.creativeLutStrength
		};
		if (!pp::SaveUserStyleFile(pp::kStylesFolder, custom, a_error))
			return false;
		RefreshColorStyles();
		return true;
	}

	bool PostProcessing::DeleteCustomStyle(const std::string& a_id, std::string& a_error)
	{
		for (const auto& b : pp::BuiltinColorStyles()) {
			if (b.id == a_id) {
				a_error = "Built-in styles cannot be deleted.";
				return false;
			}
		}
		std::error_code ec;
		const auto path = std::filesystem::path(pp::kStylesFolder) / (a_id + ".toml");
		if (!std::filesystem::remove(path, ec) || ec) {
			a_error = ec ? ec.message() : "Style file not found.";
			return false;
		}
		if (_settings.colorStyle == a_id)
			(void)ApplyColorStyleId(std::string(pp::kDefaultStyleId));
		RefreshColorStyles();
		return true;
	}

	void PostProcessing::EnsureCreativeLut()
	{
		if (_frame.values.creativeLut == _creativeLutName)
			return;
		_creativeLutName = _frame.values.creativeLut;
		_creativeLut = nullptr;
		_creativeLutSize = 0.0f;
		if (_creativeLutName.empty()) {
			_creativeLutStatus.clear();
			return;
		}
		std::string error;
		std::optional<LoadedLut> lut;
		const auto path = std::filesystem::path(kLutFolder) / std::filesystem::path(_creativeLutName).filename();
		try {
			auto extension = path.extension().string();
			std::ranges::transform(extension, extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			lut = extension == ".cube" ? LoadCube(path, error) : LoadStrip(path, error);
		} catch (const std::exception& e) {
			error = e.what();
		}
		auto* device = cs::engine::GetDevice();
		if (lut && device) {
			const D3D11_TEXTURE3D_DESC desc{ .Width = lut->size, .Height = lut->size, .Depth = lut->size, .MipLevels = 1, .Format = lut->format, .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_SHADER_RESOURCE, .CPUAccessFlags = 0, .MiscFlags = 0 };
			const D3D11_SUBRESOURCE_DATA data{ .pSysMem = lut->data.data(), .SysMemPitch = lut->size * lut->texel, .SysMemSlicePitch = lut->size * lut->size * lut->texel };
			winrt::com_ptr<ID3D11Texture3D> texture;
			if (SUCCEEDED(device->CreateTexture3D(&desc, &data, texture.put())) && SUCCEEDED(device->CreateShaderResourceView(texture.get(), nullptr, _creativeLut.put()))) {
				cs::render::annotation::SetName(texture.get(), "PostProcessing/CreativeLUT");
				_creativeLutSize = static_cast<float>(lut->size);
				_creativeLutStatus = std::format("Loaded {} ({}^3).", _creativeLutName, lut->size);
				L->info("Post Processing: creative LUT {} ({}^3)", path.string(), lut->size);
				return;
			}
			error = "cannot create the texture";
		}
		_creativeLutStatus = std::format("{}: {}", _creativeLutName, error);
		L->warn("Post Processing: creative LUT {} not loaded: {}", path.string(), error);
	}

	void PostProcessing::DrawSettings()
	{
		const bool zh = i18n::IsChinese();
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		if (_failed)
			ui::native::DrawNote(i18n::Tr("Shaders or resources failed; the vanilla tonemap is in use.", "着色器或资源初始化失败，已回退至原版色调映射。"));
		else if (_lutFailedTonemapper == (std::min)(_settings.tonemapper, static_cast<std::uint32_t>(pp::kTonemappers.size() - 1)))
			ui::native::DrawNote(std::vformat(i18n::Tr("The {} curve did not compile; the vanilla tonemap is in use. Choose another curve.", "{} 曲线编译失败，正在使用原版色调映射，请换一条曲线。"),
				std::make_format_args(pp::kTonemappers[_lutFailedTonemapper].name)));
		const bool hdrActive = HDRDisplay::GetSingleton()->IsHdrActive();
		constexpr ui::Collapsible closed{};
		if (hdrActive)
			ui::native::DrawNote(i18n::Tr(
				"HDR Display is active: exposure, local exposure, bloom and glare apply; SDR tone mapping, grading and creative LUT are bypassed.",
				"HDR 显示已启用：曝光、局部曝光、泛光与眩光生效；SDR 色调映射、调色与 Creative LUT 自动旁路。"));
		const bool custom = _settings.look >= pp::kLooks.size();
		if (const ui::Section section{ "post-processing-style", i18n::Tr("Color Style & Live Compare", "调色风格与实时分屏对比") }; section) {
			const ui::native::DisabledScope hdrDisabled(hdrActive);
			const auto styles = GetColorStyles();
			std::vector<std::string> names;
			std::vector<const char*> ptrs;
			names.reserve(styles.size());
			ptrs.reserve(styles.size());
			int selectedIdx = 0;
			for (std::size_t i = 0; i < styles.size(); ++i) {
				names.push_back(zh ? styles[i].nameZh : styles[i].nameEn);
				if (styles[i].id == field.Values().colorStyle)
					selectedIdx = static_cast<int>(i);
			}
			for (const auto& n : names)
				ptrs.push_back(n.c_str());
			const auto st = ui::native::DrawChoiceField(
				"##nc_ColorStyle", i18n::Tr("Color Style", "调色风格"), "",
				ptrs, selectedIdx, field.Values().colorStyle != "natural_aces", true);
			if (st.resetPressed) {
				field.Values().colorStyle = "natural_aces";
				edit.Apply({ true, true });
			} else if (st.changed && selectedIdx >= 0 && static_cast<std::size_t>(selectedIdx) < styles.size()) {
				field.Values().colorStyle = styles[static_cast<std::size_t>(selectedIdx)].id;
				edit.Apply({ true, true });
			}
			field(&Settings::styleStrength, { .label = i18n::Tr("Style strength", "风格强度"), .format = "%.2f" });
			field(&Settings::styleNight, { .label = i18n::Tr("Style strength at night", "夜间风格保留比例"), .format = "%.2f" });
			field(&Settings::splitCompare, { .label = i18n::Tr("Live split-screen compare", "开启实时分屏对比 (左默认 / 右当前)") });
			if (_live.Draft().splitCompare)
				field(&Settings::splitComparePosition, { .label = i18n::Tr("Split divider position", "分屏分割线位置"), .format = "%.2f" });
		}
		if (const ui::Section section{ "post-processing-camera", i18n::Tr("Physical Camera & Lens Presets", "物理相机与镜头预设") }; section) {
			std::array<const char*, pp::camera_lens::kLensPresets.size()> presetPtrs{};
			for (std::size_t i = 0; i < pp::camera_lens::kLensPresets.size(); ++i)
				presetPtrs[i] = zh ? pp::camera_lens::kLensPresets[i].nameZh.data() : pp::camera_lens::kLensPresets[i].nameEn.data();
			int presetIdx = std::clamp(_selectedLensPreset, 0, static_cast<int>(presetPtrs.size()) - 1);
			const auto pst = ui::native::DrawChoiceField(
				"##nc_LensPreset", i18n::Tr("Lens Preset", "镜头一键预设"), "",
				presetPtrs, presetIdx, presetIdx != 0, true);
			if (pst.resetPressed) {
				_selectedLensPreset = 0;
				pp::camera_lens::ApplyLensPreset(field.Values(), 0);
				edit.Apply({ true, true });
			} else if (pst.changed && presetIdx >= 0 && static_cast<std::size_t>(presetIdx) < pp::camera_lens::kLensPresets.size()) {
				_selectedLensPreset = presetIdx;
				pp::camera_lens::ApplyLensPreset(field.Values(), static_cast<std::size_t>(presetIdx));
				edit.Apply({ true, true });
			}
			const auto& camState = _camera.State();
			if (camState.valid) {
				ui::native::DrawNote(std::vformat(
					i18n::Tr("Live optics: {:.1f} mm equiv. ({:.1f}° H-FOV)  ·  f/{:.1f}  ·  {} blades  ·  {:.0f}° shutter",
						"当前等效镜头：{:.1f} mm（水平视场 {:.1f}°） ·  f/{:.1f}  ·  {} 光圈叶片  ·  {:.0f}° 快门"),
					std::make_format_args(camState.focalLengthMM, camState.horizontalFovDeg, camState.fNumber, camState.apertureBlades, camState.shutterAngleDeg)));
			}
			static const std::array<ui::ChoiceOption<std::uint32_t>, 4> filmbacks{ {
				{ 0u, "Full Frame (36x24 mm)", "full_frame" },
				{ 1u, "Super 35 (24.89 mm)", "super35" },
				{ 2u, "APS-C (23.6 mm)", "apsc" },
				{ 3u, "Custom", "custom" },
			} };
			field.Choice(&Settings::cameraFilmback, filmbacks);
			if (_live.Draft().cameraFilmback == 3u)
				field(&Settings::cameraSensorWidth, { .format = "%.1f mm" });
			field(&Settings::cameraFovOverride);
			if (_live.Draft().cameraFovOverride)
				field(&Settings::cameraFocalLength, { .format = "%.1f mm" });
			field(&Settings::cameraFNumber, { .format = "f/%.1f" });
			field(&Settings::cameraApertureBlades, { .format = "%d" });
			field(&Settings::cameraApertureRoundness, { .format = "%.2f" });
			field(&Settings::cameraApertureRotation, { .format = "%.0f deg" });
			field(&Settings::cameraShutterAngle, { .format = "%.0f deg" });
		}
		if (const ui::Section section{ "post-processing-lens-flare", i18n::Tr("Physical Lens Flare", "物理镜头炫光"), closed }; section) {
			field(&Settings::lensFlare);
			const ui::native::DisabledScope flareDisabled(!_live.Draft().lensFlare);
			field(&Settings::suppressVanillaLensFlare);
			field(&Settings::lensFlareIntensity, { .format = "%.2f" });
			field(&Settings::lensFlareThreshold, { .format = "%.1f EV" });
			field(&Settings::lensFlareKnee, { .format = "%.2f EV" });
			field(&Settings::lensFlareGhostIntensity, { .format = "%.2f" });
			if (_live.Draft().lensFlareGhostIntensity > 0.0f)
				field(&Settings::lensFlareGhostDispersion, { .format = "%.3f" });
			field(&Settings::lensFlareHaloIntensity, { .format = "%.2f" });
			if (_live.Draft().lensFlareHaloIntensity > 0.0f) {
				field(&Settings::lensFlareHaloRadius, { .format = "%.2f" });
				field(&Settings::lensFlareHaloWidth, { .format = "%.2f" });
			}
			field(&Settings::lensFlareStarburstIntensity, { .format = "%.2f" });
			if (_live.Draft().lensFlareStarburstIntensity > 0.0f)
				field(&Settings::lensFlareStarburstLength, { .format = "%.2f" });
			field(&Settings::lensFlareAnamorphicIntensity, { .format = "%.2f" });
			if (_live.Draft().lensFlareAnamorphicIntensity > 0.0f) {
				field(&Settings::lensFlareAnamorphicLength, { .format = "%.2f" });
				field(&Settings::lensFlareAnamorphicTint, { .label = i18n::Tr("Anamorphic coating tint", "宽银幕镀膜色调") });
			}
			field(&Settings::lensFlareDirt, { .format = "%.2f" });
		}
		if (const ui::Section section{ "post-processing-dof", i18n::Tr("Physical Depth of Field (Bokeh)", "物理散景景深 (DoF)"), closed }; section) {
			field(&Settings::dof);
			const ui::native::DisabledScope dofDisabled(!_live.Draft().dof);
			static const std::array<ui::ChoiceOption<std::uint32_t>, 3> focusModes{ {
				{ 0u, "Smart Auto", "smart_auto" },
				{ 1u, "Dialogue / Target Only", "dialogue_target" },
				{ 2u, "Manual", "manual" },
			} };
			static const std::array<ui::ChoiceOption<std::uint32_t>, 2> dofQualities{ {
				{ 0u, "Performance (4 rings)", "perf_4" },
				{ 1u, "Quality (5 rings)", "qual_5" },
			} };
			field.Choice(&Settings::dofFocusMode, focusModes);
			field.Choice(&Settings::dofQuality, dofQualities);
			if (_live.Draft().dofFocusMode == 2u) {
				field(&Settings::dofManualFocus, { .format = "%.2f m" });
			} else if (_live.Draft().dofFocusMode == 0u) {
				field(&Settings::dofFocusPointX, { .format = "%.2f" });
				field(&Settings::dofFocusPointY, { .format = "%.2f" });
			}
			field(&Settings::dofTransitionSpeed, { .format = "%.1f" });
			field(&Settings::dofFarBlurScale, { .format = "%.2f" });
			field(&Settings::dofNearBlurScale, { .format = "%.2f" });
			field(&Settings::dofMaxCoCRadius, { .format = "%.3f" });
			field(&Settings::dofCatEyeVignetting, { .format = "%.2f" });
			field(&Settings::dofPetzvalSwirl, { .format = "%.2f" });
			field(&Settings::dofHighlightBoost, { .format = "%.2f" });
			field(&Settings::dofFirstPersonProtection, { .format = "%.2f" });
			field(&Settings::dofDialogueTargetFocus);
			field(&Settings::dofGameplayAutoSuspend);
		}
		if (const ui::Section section{ "post-processing-optics", i18n::Tr("Lens Aberrations, Film & Sharpening", "镜头像差、胶片质感与锐化"), closed }; section) {
			const ui::native::DisabledScope hdrDisabled(hdrActive);
			field(&Settings::lensDistortion, { .format = "%.3f" });
			field(&Settings::lensDistortionAuto);
			field(&Settings::chromaticAberration, { .label = i18n::Tr("Chromatic aberration", "边缘镜头色散"), .format = "%.2f" });
			if (_live.Draft().chromaticAberration > 0.0f)
				field(&Settings::chromaticFalloff, { .format = "%.1f" });
			field(&Settings::peripheralSoftness, { .format = "%.2f" });
			if (_live.Draft().peripheralSoftness > 0.0f)
				field(&Settings::peripheralFalloff, { .format = "%.1f" });
			field(&Settings::vignetteIntensity, { .label = i18n::Tr("Optical vignette", "物理暗角强度"), .format = "%.2f" });
			field(&Settings::vignetteFollowAperture);
			if (_live.Draft().vignetteIntensity > 0.0f || _live.Draft().vignetteFollowAperture)
				field(&Settings::vignetteSoftness, { .label = i18n::Tr("Vignette softness", "暗角过渡柔度"), .format = "%.2f" });
			field(&Settings::filmHalation, { .label = i18n::Tr("Film halation", "胶片红晕 (Halation)"), .format = "%.2f" });
			field(&Settings::filmGrain, { .label = i18n::Tr("Film grain", "胶片颗粒"), .format = "%.2f" });
			if (_live.Draft().filmGrain > 0.0f)
				field(&Settings::filmGrainSize, { .label = i18n::Tr("Film grain size", "颗粒尺寸"), .format = "%.2f px" });
			field(&Settings::sharpening, { .label = i18n::Tr("CAS sharpening", "CAS 自适应锐化"), .format = "%.2f" });
		}
		if (const ui::Section section{ "post-processing-motion-blur", i18n::Tr("Shutter Motion Blur", "快门运动模糊"), closed }; section) {
			field(&Settings::motionBlur);
			const ui::native::DisabledScope mbDisabled(!_live.Draft().motionBlur);
			field(&Settings::motionBlurIntensity, { .format = "%.2f" });
			field(&Settings::motionBlurSamples, { .format = "%d" });
			field(&Settings::motionBlurMaxRadius, { .format = "%.0f px" });
			field(&Settings::motionBlurExcludeFirstPerson);
		}
		if (const ui::Section section{ "post-processing-exposure", i18n::Tr("Exposure & Brightness", "曝光与画面亮度") }; section) {
			field(&Settings::autoExposure, { .label = i18n::Tr("Auto exposure", "自动曝光") });
			field(&Settings::exposureCompensation, { .label = i18n::Tr("Exposure compensation", "画面亮度 (曝光补偿)"), .format = "%.2f EV" });
			field(&Settings::adaptSpeed, { .label = i18n::Tr("Adaptation speed", "人眼明暗适应速度"), .format = "%.2f" });
		}
		if (const ui::Section section{ "post-processing-basic-grading", i18n::Tr("Color Grading", "基础色彩微调") }; section) {
			const ui::native::DisabledScope hdrDisabled(hdrActive);
			field(&Settings::temperature, { .format = "%.0f" });
			field(&Settings::tint, { .format = "%.2f" });
			field(&Settings::saturation, { .format = "%.2f" });
			field(&Settings::vibrance, { .format = "%.2f" });
			field(&Settings::contrast, { .format = "%.2f" });
			field(&Settings::gradingExposure, { .format = "%.2f EV" });
			field(&Settings::hueShift, { .format = "%.3f" });
		}
		if (const ui::Section section{ "post-processing-bloom", i18n::Tr("Bloom & Glare", "泛光与镜头眩光"), closed }; section) {
			field(&Settings::bloom, { .label = i18n::Tr("Bloom", "开启泛光 (Bloom)") });
			{
				const ui::native::DisabledScope bloomDisabled(!_live.Draft().bloom);
				field(&Settings::bloomThreshold, { .format = "%.1f" });
				field(&Settings::bloomRadius, { .format = "%.1f" });
				if (custom)
					field(&Settings::bloomIntensity, { .format = "%.3f" });
			}
			field(&Settings::glare, { .label = i18n::Tr("Sun / Moon glare", "开启日月眩光 (Glare)") });
			{
				const ui::native::DisabledScope glareDisabled(!_live.Draft().glare);
				field(&Settings::glareStrength, { .format = "%.3f" });
				field(&Settings::glareReach, { .format = "%.0f deg" });
			}
		}
		if (const ui::Section section{ "post-processing-grading", i18n::Tr("Three-Way & SDR Grading (Advanced)", "三路与 SDR 精细调色 (高级)"), closed }; section) {
			const ui::native::DisabledScope hdrDisabled(hdrActive);
			field(&Settings::shadowsGain, { .label = "Shadows" });
			field(&Settings::midtonesGain, { .label = "Midtones" });
			field(&Settings::highlightsGain, { .label = "Highlights" });
			field(&Settings::shadowsOffset, { .label = "Shadows offset" });
			field(&Settings::midtonesOffset, { .label = "Midtones offset" });
			field(&Settings::highlightsOffset, { .label = "Highlights offset" });
			field(&Settings::sdrLift, { .label = "SDR Lift (black)" });
			field(&Settings::sdrGamma, { .label = "SDR Gamma" });
			field(&Settings::sdrGain, { .label = "SDR Gain (white)" });
			field(&Settings::weatherGradingNight, { .format = "%.2f" });
		}
		if (const ui::Section section{ "post-processing-oklch-mixer", i18n::Tr("Oklch 7-Band Color Mixer (HSL)", "Oklch 七色相独立混色器 (高级)"), closed }; section) {
			const ui::native::DisabledScope hdrDisabled(hdrActive);
			field(&Settings::oklchRed, { .label = i18n::Tr("Red", "红色 (Red)") });
			field(&Settings::oklchOrange, { .label = i18n::Tr("Orange", "橙色 / 肤色 (Orange)") });
			field(&Settings::oklchYellow, { .label = i18n::Tr("Yellow", "黄色 (Yellow)") });
			field(&Settings::oklchGreen, { .label = i18n::Tr("Green", "绿色 / 植被 (Green)") });
			field(&Settings::oklchCyan, { .label = i18n::Tr("Cyan", "青色 (Cyan)") });
			field(&Settings::oklchBlue, { .label = i18n::Tr("Blue", "蓝色 / 天空 (Blue)") });
			field(&Settings::oklchMagenta, { .label = i18n::Tr("Magenta", "品红 (Magenta)") });
		}
		if (const ui::Section section{ "post-processing-local-exposure", i18n::Tr("Local Exposure (HDR Fusion)", "局部曝光融合 (高级)"), closed }; section) {
			field(&Settings::localExposure);
			const ui::native::DisabledScope localDisabled(!_live.Draft().localExposure);
			field(&Settings::localExposureFusion);
			field(&Settings::localStrength, { .format = "%.2f" });
			field(&Settings::localHighlightContrast, { .format = "%.2f" });
			field(&Settings::localShadowContrast, { .format = "%.2f" });
			field(&Settings::localMiddleGreyBias, { .format = "%.2f EV" });
			if (!_live.Draft().localExposureFusion) {
				field(&Settings::localDetail, { .format = "%.2f" });
				field(&Settings::localBaseBlend, { .format = "%.2f" });
				field(&Settings::localBlurSize, { .format = "%.0f%%" });
				field(&Settings::localHighlightThreshold, { .format = "%.2f EV" });
				field(&Settings::localShadowThreshold, { .format = "%.2f EV" });
				field(&Settings::localKnee, { .format = "%.2f EV" });
				field(&Settings::localHaloLimit, { .format = "%.2f EV" });
			}
		}
		if (const ui::Section section{ "post-processing-periods", i18n::Tr("Night and Interiors", "夜间与室内曝光"), closed }; section) {
			field(&Settings::nightExposureOffset, { .format = "%.2f EV" });
			field(&Settings::adaptationMinNight, { .format = "%.1f" });
			field(&Settings::interiorExposureOffset, { .format = "%.2f EV" });
			field(&Settings::adaptationMinInterior, { .format = "%.1f" });
			field(&Settings::dayFromClimate);
			field(&Settings::nightTint, { .format = "%.2f" });
			field(&Settings::nightTintColor, { .label = "Night tint color" });
			field(&Settings::purkinjeStrength, { .format = "%.2f" });
			field(&Settings::purkinjeStart, { .format = "%.1f" });
			field(&Settings::purkinjeFull, { .format = "%.1f" });
		}
		if (const ui::Section section{ "post-processing-look", i18n::Tr("Look & Tone Curve (Advanced)", "基础色调曲线 (高级)"), closed }; section) {
			static const auto looks = [] {
				std::array<ui::ChoiceOption<std::uint32_t>, pp::kLooks.size() + 1> options;
				for (std::uint32_t i = 0; i < pp::kLooks.size(); ++i)
					options[i] = { i, std::string(pp::kLooks[i].name) + (i == 0 ? " (default)" : ""), std::string(pp::kLooks[i].name) };
				options[pp::kLooks.size()] = { pp::kCustomLook, "Custom", "custom" };
				return options;
			}();
			// Custom starts from the look's tone curve and parameters without mutating global grading/exposure sliders.
			if (const auto before = field.Values().look; field.Choice(&Settings::look, looks) && before < pp::kLooks.size() && field.Values().look == pp::kCustomLook) {
				auto previous = field.Values();
				previous.look = before;
				field.Values() = pp::EnterCustom(previous);
			}
			if (custom) {
				const ui::native::DisabledScope hdrDisabled(hdrActive);
				static const auto choices = [] {
					std::array<ui::ChoiceOption<std::uint32_t>, pp::kTonemappers.size()> options;
					for (std::uint32_t i = 0; i < options.size(); ++i)
						options[i] = { i, std::string(pp::kTonemappers[i].name), std::string(pp::kTonemappers[i].function) };
					return options;
				}();
				// Another curve's parameters mean other things: a new curve starts from its defaults.
				if (const auto before = field.Values().tonemapper; field.Choice(&Settings::tonemapper, choices) && field.Values().tonemapper != before) {
					field.Values().curveParameters = {};
					field.Values().curveParameters2 = {};
				}
				DrawCurveParameters(edit, field.Values());
			}
		}
		if (const ui::Section section{ "post-processing-exposure-metering", i18n::Tr("Exposure Metering (Advanced)", "测光范围与阈值 (高级)"), closed }; section) {
			field(&Settings::adaptationMin, { .format = "%.1f" });
			field(&Settings::adaptationMax, { .format = "%.1f" });
			field(&Settings::adaptAreaWidth, { .format = "%.2f" });
			field(&Settings::adaptAreaHeight, { .format = "%.2f" });
			if (custom || pp::kLooks[_settings.look].meteringLow < 0.0f) {
				field(&Settings::meteringLow, { .format = "%.2f" });
				field(&Settings::meteringHigh, { .format = "%.2f" });
			}
		}
		if (const ui::Section section{ "post-processing-creative-lut", i18n::Tr("Creative LUT Override", "手动指定 Creative LUT (高级)"), closed }; section) {
			const ui::native::DisabledScope hdrDisabled(hdrActive);
			const auto lutFiles = GetAvailableCreativeLuts();
			const std::string noneLabel = zh ? "自动（跟随风格）" : "Auto (Follow Style)";
			std::vector<const char*> ptrs;
			ptrs.reserve(lutFiles.size() + 1);
			ptrs.push_back(noneLabel.c_str());
			int selectedIdx = 0;
			for (std::size_t i = 0; i < lutFiles.size(); ++i) {
				ptrs.push_back(lutFiles[i].c_str());
				if (field.Values().creativeLut == lutFiles[i])
					selectedIdx = static_cast<int>(i + 1);
			}
			const auto st = ui::native::DrawChoiceField(
				"##nc_CreativeLut", i18n::Tr("LUT File", "LUT 文件"), "",
				ptrs, selectedIdx, !field.Values().creativeLut.empty(), true);
			if (st.resetPressed || (st.changed && selectedIdx == 0)) {
				field.Values().creativeLut.clear();
				edit.Apply({ true, true });
			} else if (st.changed && selectedIdx > 0 && static_cast<std::size_t>(selectedIdx - 1) < lutFiles.size()) {
				field.Values().creativeLut = lutFiles[static_cast<std::size_t>(selectedIdx - 1)];
				edit.Apply({ true, true });
			}
			if (ui::native::DrawActionButton("##lut_refresh", i18n::Tr("Refresh LUT list", "刷新 LUT 列表")))
				RefreshCreativeLuts();
			field(&Settings::creativeLutStrength, { .label = i18n::Tr("Creative LUT strength", "LUT 强度"), .format = "%.2f" });
			field(&Settings::creativeLutNight, { .label = i18n::Tr("Creative LUT at night", "夜间 LUT 保留比例"), .format = "%.2f" });
		}
		if (const ui::Section section{ "post-processing-game", i18n::Tr("Game Imagespace", "游戏原生滤镜混合 (高级)"), closed }; section) {
			const ui::native::DisabledScope hdrDisabled(hdrActive);
			field(&Settings::gameCinematic, { .format = "%.2f" });
			field(&Settings::gameTint, { .format = "%.2f" });
			field(&Settings::gameFade, { .format = "%.2f" });
			field(&Settings::gameLut, { .format = "%.2f" });
		}
	}

	// Upstream ColorGrading's per-curve sliders for Custom: the curve's parameters, each with a Reset to its default.
	void PostProcessing::DrawCurveParameters(settings::SettingsEdit& a_edit, Settings& a_values)
	{
		static constexpr std::array<std::string_view, 8> kIds{ "CurveParameter0", "CurveParameter1", "CurveParameter2", "CurveParameter3",
			"CurveParameter4", "CurveParameter5", "CurveParameter6", "CurveParameter7" };
		const auto curve = (std::min)(a_values.tonemapper, static_cast<std::uint32_t>(pp::kTonemappers.size() - 1));
		const auto& tonemapper = pp::kTonemappers[curve];
		auto parameters = pp::CurveParameters(a_values, curve);
		bool changed = false;
		for (const auto& parameter : tonemapper.parameters) {
			float value = parameters[parameter.slot];
			const std::string cid = std::string(kIds[parameter.slot]) + "_" + std::string(parameter.name);
			const ui::FieldSpec spec{ .id = cid, .look = { .label = parameter.name, .help = "A parameter of the curve (upstream Color Grading's).", .format = parameter.min < 0.01f && parameter.min > 0.0f ? "%.4f" : "%.2f" } };
			if (a_edit.Apply(ui::EditSetting(spec, value, tonemapper.defaults[parameter.slot], settings::Range<float>{ parameter.min, parameter.max }))) {
				parameters[parameter.slot] = value;
				changed = true;
			}
		}
		if (changed) {
			a_values.curveParameters = { parameters[0], parameters[1], parameters[2], parameters[3] };
			a_values.curveParameters2 = { parameters[4], parameters[5], parameters[6], parameters[7] };
		}
	}

	namespace
	{
		struct AutoRegister
		{
			AutoRegister() { FeatureManager::Get().Register(PostProcessing::GetSingleton()); }
		};
		static AutoRegister _autoRegister;
	}
}
