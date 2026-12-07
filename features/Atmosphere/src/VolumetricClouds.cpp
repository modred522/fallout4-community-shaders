#include "VolumetricClouds.h"

#include "AtmosphereInternal.h"
#include "CloudBlueNoise.h"

#include "Log.h"
#include "Render/Annotation.h"
#include "Render/ComputePasses.h"
#include "Render/Engine.h"
#include "Render/RendererContext.h"
#include "Render/SharedData.h"
#include "Render/SubstrateSlots.h"
#include "Utils/CSUtil.h"
#include "Utils/F4SEUserDirectory.h"
#include "Utils/PathUtf8.h"

#include <DirectXTex.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <objbase.h>
#include <utility>
#include <vector>

namespace cs::features::atmosphere
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.atmosphere");

		constexpr auto kNoisePath = L"Data\\Shaders\\FO4\\Atmosphere\\CloudNoiseCS.hlsl";
		constexpr auto kTracePath = L"Data\\Shaders\\FO4\\Atmosphere\\CloudTraceCS.hlsl";
		constexpr auto kCompositePath = L"Data\\Shaders\\FO4\\Atmosphere\\CloudCompositePS.hlsl";
		// The atmosphere's slots in the trace, as the fog consumers bind them (Fog.hlsli): the transmittance, the sky view,
		// the aerial perspective volume and the ambient; the froxel volume and the sky-fog cube.
		constexpr UINT kSkySlot = cs::render::kAtmosphereSkySlot.first;
		constexpr UINT kFroxelSlot = cs::render::kAtmosphereFroxelSlot.first;

		winrt::com_ptr<ID3D11ComputeShader> CompileCompute(std::string_view a_name, const char* a_entry, const wchar_t* a_path, const cs::util::ShaderDefines& a_defines = {})
		{
			auto shader = cs::util::CompileShaderAs<ID3D11ComputeShader>(a_path, a_defines, a_entry);
			if (shader)
				cs::util::detail::SetShaderName(shader.get(), a_name);
			else
				L->error("Sky & Atmosphere: {} did not compile", a_name);
			return shader;
		}

		UINT Groups(UINT a_size, UINT a_group)
		{
			return (a_size + a_group - 1) / a_group;
		}

		std::unique_ptr<buffer::Texture3D> CreateNoise(ID3D11Device* a_device, UINT a_size, std::string_view a_name, DXGI_FORMAT a_format = DXGI_FORMAT_R8G8B8A8_UNORM)
		{
			UINT mips = 1;
			for (UINT size = a_size; size > 1; size >>= 1)
				++mips;
			const D3D11_TEXTURE3D_DESC desc{
				.Width = a_size,
				.Height = a_size,
				.Depth = a_size,
				.MipLevels = mips,
				.Format = a_format,
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET,
				.CPUAccessFlags = 0,
				.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS
			};
			auto texture = std::make_unique<buffer::Texture3D>(a_device, desc, true);
			texture->SetName(a_name);
			return texture;
		}
	}

	bool VolumetricClouds::CompileShaders()
	{
		const cs::util::ShaderDefines substrate{ { "FO4CS_SUBSTRATE", "1" } };
		auto shape = CompileCompute("Atmosphere/CloudShapeNoise.CS", "CS_CloudShapeNoise", kNoisePath);
		auto billow = CompileCompute("Atmosphere/CloudBillowNoise.CS", "CS_CloudBillowNoise", kNoisePath);
		auto erosion = CompileCompute("Atmosphere/CloudErosionNoise.CS", "CS_CloudErosionNoise", kNoisePath);
		auto detail = CompileCompute("Atmosphere/CloudDetailNoise.CS", "CS_CloudDetailNoise", kNoisePath);
		auto weather = CompileCompute("Atmosphere/CloudWeatherMap.CS", "CS_CloudWeatherMap", kNoisePath);
		auto trace = CompileCompute("Atmosphere/CloudTrace.CS", "CS_CloudTrace", kTracePath, substrate);
		auto coverage = CompileCompute("Atmosphere/CloudCoverage.CS", "CS_CloudCoverage", kTracePath, substrate);
		auto reproject = CompileCompute("Atmosphere/CloudReproject.CS", "CS_CloudReproject", kTracePath, substrate);
		auto shadowCube = CompileCompute("Atmosphere/CloudShadowCube.CS", "CS_CloudShadowCube", kTracePath, substrate);
		auto shadowMap = CompileCompute("Atmosphere/CloudShadowMap.CS", "CS_CloudShadowMap", kTracePath, substrate);
		auto cloudCube = CompileCompute("Atmosphere/CloudCube.CS", "CS_CloudCube", kTracePath, substrate);
		auto occlusionCopy = CompileCompute("Atmosphere/CloudShadowCubeCopy.CS", "CS_CloudShadowCubeCopy", kTracePath, substrate);
		auto sheetSky = CompileCompute("Atmosphere/SheetSky.CS", "CS_SheetSky", kTracePath, substrate);
		auto composite = cs::util::CompilePixelShader("Atmosphere/CloudComposite.PS", kCompositePath, substrate);
		if (!shape || !billow || !erosion || !detail || !weather || !trace || !coverage || !reproject || !shadowCube || !shadowMap || !cloudCube || !occlusionCopy || !sheetSky || !composite)
			return false;
		_shapeCS = std::move(shape);
		_billowCS = std::move(billow);
		_erosionCS = std::move(erosion);
		_detailCS = std::move(detail);
		_weatherCS = std::move(weather);
		_traceCS = std::move(trace);
		_coverageCS = std::move(coverage);
		_reprojectCS = std::move(reproject);
		_shadowCubeCS = std::move(shadowCube);
		_shadowMapCS = std::move(shadowMap);
		_cloudCubeCS = std::move(cloudCube);
		_occlusionCopyCS = std::move(occlusionCopy);
		_sheetSkyCS = std::move(sheetSky);
		_compositePS = std::move(composite);
		return true;
	}

	// CloudHdrpReplica (W4 restart): the density kernels with CLOUD_DENSITY_HDRP, compiled on first use.
	bool VolumetricClouds::EnsureHdrpShaders()
	{
		if (_traceHdrpCS)
			return true;
		if (_hdrpFailed)
			return false;
		const cs::util::ShaderDefines hdrp{ { "FO4CS_SUBSTRATE", "1" }, { "CLOUD_DENSITY_HDRP", "1" } };
		auto trace = CompileCompute("Atmosphere/CloudTraceHdrp.CS", "CS_CloudTrace", kTracePath, hdrp);
		auto shadowCube = CompileCompute("Atmosphere/CloudShadowCubeHdrp.CS", "CS_CloudShadowCube", kTracePath, hdrp);
		auto shadowMap = CompileCompute("Atmosphere/CloudShadowMapHdrp.CS", "CS_CloudShadowMap", kTracePath, hdrp);
		auto cloudCube = CompileCompute("Atmosphere/CloudCubeHdrp.CS", "CS_CloudCube", kTracePath, hdrp);
		if (!trace || !shadowCube || !shadowMap || !cloudCube) {
			_hdrpFailed = true;
			L->warn("Sky & Atmosphere: the HDRP replica's cloud kernels did not compile; Cloud density: HDRP replica does nothing.");
			return false;
		}
		_traceHdrpCS = std::move(trace);
		_shadowCubeHdrpCS = std::move(shadowCube);
		_shadowMapHdrpCS = std::move(shadowMap);
		_cloudCubeHdrpCS = std::move(cloudCube);
		L->info("Sky & Atmosphere: the HDRP replica's cloud kernels compiled");
		return true;
	}

	bool VolumetricClouds::ReloadShaders()
	{
		if (!CompileShaders())
			return false;
		// The HDRP replica's kernels compile again on their next use.
		_traceHdrpCS = nullptr;
		_shadowCubeHdrpCS = nullptr;
		_shadowMapHdrpCS = nullptr;
		_cloudCubeHdrpCS = nullptr;
		_hdrpFailed = false;
		// The noise and every derived texture rebuild with the new shaders.
		_generated = false;
		_shapeSlab = 0;
		_billowSlab = 0;
		_occlusionReady = false;
		_cloudCubeFaces = 0;
		Invalidate();
		return true;
	}

	namespace
	{
		// A high cloud texture (Data/Shaders/FO4/Atmosphere/HighClouds), R and G as two channels with its mips.
		bool LoadCloudTexture(const wchar_t* a_file, DirectX::ScratchImage& a_mips)
		{
			const std::wstring path = std::wstring(L"Data\\Shaders\\FO4\\Atmosphere\\HighClouds\\") + a_file;
			DirectX::ScratchImage loaded, converted;
			// WIC needs COM on this thread (PostProcessing's LUT loader does the same).
			const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
			const HRESULT read = DirectX::LoadFromWICFile(path.c_str(), DirectX::WIC_FLAGS_IGNORE_SRGB, nullptr, loaded);
			if (SUCCEEDED(com))
				CoUninitialize();
			return SUCCEEDED(read) &&
			       SUCCEEDED(DirectX::Convert(*loaded.GetImage(0, 0, 0), DXGI_FORMAT_R8G8_UNORM, DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, converted)) &&
			       SUCCEEDED(DirectX::GenerateMipMaps(*converted.GetImage(0, 0, 0), DirectX::TEX_FILTER_BOX, 0, a_mips));
		}

		// The slices as one immutable array, every slice the first's size.
		winrt::com_ptr<ID3D11ShaderResourceView> MakeCloudArray(ID3D11Device* a_device, const std::vector<DirectX::ScratchImage>& a_slices)
		{
			const auto& meta = a_slices[0].GetMetadata();
			for (const auto& slice : a_slices)
				if (slice.GetMetadata().width != meta.width || slice.GetMetadata().height != meta.height || slice.GetMetadata().mipLevels != meta.mipLevels)
					return nullptr;
			const D3D11_TEXTURE2D_DESC desc{
				.Width = static_cast<UINT>(meta.width),
				.Height = static_cast<UINT>(meta.height),
				.MipLevels = static_cast<UINT>(meta.mipLevels),
				.ArraySize = static_cast<UINT>(a_slices.size()),
				.Format = DXGI_FORMAT_R8G8_UNORM,
				.SampleDesc = { 1, 0 },
				.Usage = D3D11_USAGE_IMMUTABLE,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE,
				.CPUAccessFlags = 0,
				.MiscFlags = 0
			};
			std::vector<D3D11_SUBRESOURCE_DATA> data;
			for (const auto& slice : a_slices) {
				for (size_t mip = 0; mip < meta.mipLevels; ++mip) {
					const auto* image = slice.GetImage(mip, 0, 0);
					data.push_back({ image->pixels, static_cast<UINT>(image->rowPitch), static_cast<UINT>(image->slicePitch) });
				}
			}
			winrt::com_ptr<ID3D11Texture2D> texture;
			if (FAILED(a_device->CreateTexture2D(&desc, data.data(), texture.put())))
				return nullptr;
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = desc.Format;
			view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			view.Texture2DArray = { 0, desc.MipLevels, 0, desc.ArraySize };
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			if (FAILED(a_device->CreateShaderResourceView(texture.get(), &view, srv.put())))
				return nullptr;
			return srv;
		}

		// The genera in UpperGeneraTextures by their choices (W3.6): R the cloud amount, G its own shading. The
		// cirrus photograph and pictures by Seedream 5.5 looking straight up (SkinTests/refs/proto/highclouds/seedream, made to tile
		// by SkinTests/highcloud_photo.py; CREDITS.md in the folder).
		constexpr std::array<std::array<const wchar_t*, 3>, 4> kUpperGeneraFiles{ { { L"as_smooth.png", L"as_striated.png", nullptr },
			{ L"ci_fibratus.png", L"ci_uncinus.png", nullptr }, { L"cs_nebulosus.png", L"cs_fibratus.png", nullptr },
			{ L"cc_grains.png", L"cc_undulatus.png", nullptr } } };
	}

	bool VolumetricClouds::EnsureUpperGenera(ID3D11DeviceContext* a_context, const std::array<std::uint32_t, kUpperGeneraSlices>& a_choice)
	{
		std::array<std::uint32_t, kUpperGeneraSlices> choice{};
		for (std::size_t i = 0; i < choice.size(); ++i) {
			const auto& files = kUpperGeneraFiles[i];
			choice[i] = (std::min)(a_choice[i], static_cast<std::uint32_t>(files[2] ? 2 : 1));
		}
		if ((_upperGenera || _upperGeneraFailed) && choice == _upperGeneraChoice)
			return _upperGenera != nullptr;
		_upperGenera = nullptr;
		_upperGeneraChoice = choice;
		_upperGeneraFailed = true;
		winrt::com_ptr<ID3D11Device> device;
		a_context->GetDevice(device.put());
		std::vector<DirectX::ScratchImage> slices(kUpperGeneraSlices);
		for (std::size_t i = 0; i < slices.size(); ++i) {
			if (!LoadCloudTexture(kUpperGeneraFiles[i][choice[i]], slices[i])) {
				L->warn("Sky & Atmosphere: no high cloud texture {} for genus slot {} (Data/Shaders/FO4/Atmosphere/HighClouds); only altocumulus is drawn.", choice[i], i);
				return false;
			}
		}
		// HighLayer takes one level of detail for both arrays.
		if (slices[0].GetMetadata().width != _highCloudsWidth || !(_upperGenera = MakeCloudArray(device.get(), slices))) {
			L->warn("Sky & Atmosphere: the high cloud textures by genus are not {} square with mips; only altocumulus is drawn.", _highCloudsWidth);
			return false;
		}
		_upperGeneraFailed = false;
		L->info("Sky & Atmosphere: high cloud textures by genus {} {} {} {}", choice[0], choice[1], choice[2], choice[3]);
		return true;
	}

	void VolumetricClouds::BindSheets(ID3D11DeviceContext* a_context, bool a_bind)
	{
		ID3D11ShaderResourceView* high = a_bind ? _highClouds.get() : nullptr;
		ID3D11ShaderResourceView* upper = a_bind ? _upperGenera.get() : nullptr;
		a_context->CSSetShaderResources(kHighCloudSlot, 1, &high);
		a_context->CSSetShaderResources(kUpperGeneraSlot, 1, &upper);
	}

	bool VolumetricClouds::LoadHighClouds(ID3D11Device* a_device)
	{
		// R the cloud amount, G the photograph's own shading (SkinTests/highcloud_photo.py; sources in CREDITS.md there).
		static constexpr std::array<const wchar_t*, kHighCloudSlices> kFiles{ L"ac_andes.png", L"ac_soft.png", L"ac_sheet.png", L"ac_thin.png" };
		std::vector<DirectX::ScratchImage> slices;
		for (const auto* file : kFiles) {
			DirectX::ScratchImage mips;
			if (!LoadCloudTexture(file, mips))
				return false;
			if (!slices.empty() && (mips.GetMetadata().width != slices[0].GetMetadata().width || mips.GetMetadata().height != slices[0].GetMetadata().height))
				return false;
			slices.push_back(std::move(mips));
		}
		const auto& meta = slices[0].GetMetadata();
		_highCloudsWidth = static_cast<UINT>(meta.width);
		const D3D11_TEXTURE2D_DESC desc{
			.Width = static_cast<UINT>(meta.width),
			.Height = static_cast<UINT>(meta.height),
			.MipLevels = static_cast<UINT>(meta.mipLevels),
			.ArraySize = kHighCloudSlices,
			.Format = DXGI_FORMAT_R8G8_UNORM,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_IMMUTABLE,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		std::vector<D3D11_SUBRESOURCE_DATA> data;
		for (const auto& slice : slices) {
			for (size_t mip = 0; mip < meta.mipLevels; ++mip) {
				const auto* image = slice.GetImage(mip, 0, 0);
				data.push_back({ image->pixels, static_cast<UINT>(image->rowPitch), static_cast<UINT>(image->slicePitch) });
			}
		}
		winrt::com_ptr<ID3D11Texture2D> texture;
		if (FAILED(a_device->CreateTexture2D(&desc, data.data(), texture.put())))
			return false;
		D3D11_SHADER_RESOURCE_VIEW_DESC view{};
		view.Format = desc.Format;
		view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
		view.Texture2DArray = { 0, desc.MipLevels, 0, kHighCloudSlices };
		if (FAILED(a_device->CreateShaderResourceView(texture.get(), &view, _highClouds.put())))
			return false;
		L->info("Sky & Atmosphere: high cloud textures {}x{}, {} mips, {} slices", meta.width, meta.height, meta.mipLevels, kHighCloudSlices);
		return true;
	}

	bool VolumetricClouds::Create(ID3D11Device* a_device)
	{
		if (!CompileShaders()) {
			L->warn("Sky & Atmosphere: the volumetric clouds did not compile; the sky keeps its 2D cloud layers.");
			return false;
		}
		_traceCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<TraceCB>());
		_traceCB->SetName("Atmosphere/CloudTrace.Buffer");
		_noiseCB = std::make_unique<buffer::ConstantBuffer>(buffer::ConstantBufferDesc<NoiseCB>());
		_noiseCB->SetName("Atmosphere/CloudNoise.Buffer");
		_shape = CreateNoise(a_device, kShapeSize, "Atmosphere/CloudShapeNoise");
		_billows = CreateNoise(a_device, kShapeSize, "Atmosphere/CloudBillowNoise", DXGI_FORMAT_R8_UNORM);
		_erosion = CreateNoise(a_device, kErosionSize, "Atmosphere/CloudErosionNoise", DXGI_FORMAT_R8_UNORM);
		_detail = CreateNoise(a_device, kDetailSize, "Atmosphere/CloudDetailNoise");
		_weather = cs::render::CreateComputeTexture(kWeatherSize, kWeatherSize, DXGI_FORMAT_R8G8B8A8_UNORM, "Atmosphere/CloudWeatherMap");
		_profile = cs::render::CreateComputeTexture(kWeatherSize, kWeatherSize, DXGI_FORMAT_R8G8B8A8_UNORM, "Atmosphere/CloudProfileMap");
		_coverage = cs::render::CreateComputeTexture(1, 1, DXGI_FORMAT_R16_FLOAT, "Atmosphere/CloudLayerCoverage");
		_sheetSky = cs::render::CreateComputeTexture(kSheetSkyTexels, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, "Atmosphere/SheetSky");
		{
			// The ray offsets' blue-noise tile (CloudJitter 2).
			const D3D11_TEXTURE2D_DESC desc{
				.Width = kCloudBlueNoiseSize,
				.Height = kCloudBlueNoiseSize,
				.MipLevels = 1,
				.ArraySize = 1,
				.Format = DXGI_FORMAT_R16_UNORM,
				.SampleDesc = { 1, 0 },
				.Usage = D3D11_USAGE_IMMUTABLE,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE,
				.CPUAccessFlags = 0,
				.MiscFlags = 0
			};
			const D3D11_SUBRESOURCE_DATA data{ kCloudBlueNoise, kCloudBlueNoiseSize * sizeof(std::uint16_t), 0 };
			winrt::com_ptr<ID3D11Texture2D> texture;
			DX::ThrowIfFailed(a_device->CreateTexture2D(&desc, &data, texture.put()));
			DX::ThrowIfFailed(a_device->CreateShaderResourceView(texture.get(), nullptr, _blueNoise.put()));
		}
		if (!LoadHighClouds(a_device))
			L->warn("Sky & Atmosphere: no high cloud textures (Data/Shaders/FO4/Atmosphere/HighClouds); the high layers stay off.");
		{
			const D3D11_TEXTURE2D_DESC cube{
				.Width = kCloudCubeSize,
				.Height = kCloudCubeSize,
				.MipLevels = 1,
				.ArraySize = 6,
				.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
				.SampleDesc = { 1, 0 },
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
				.CPUAccessFlags = 0,
				.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE
			};
			D3D11_SHADER_RESOURCE_VIEW_DESC cubeSRV{ .Format = cube.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE };
			cubeSRV.TextureCube = { .MostDetailedMip = 0, .MipLevels = 1 };
			const D3D11_UNORDERED_ACCESS_VIEW_DESC cubeUAV{
				.Format = cube.Format,
				.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY,
				.Texture2DArray = { .MipSlice = 0, .FirstArraySlice = 0, .ArraySize = 6 }
			};
			DX::ThrowIfFailed(a_device->CreateTexture2D(&cube, nullptr, _cloudCube.put()));
			DX::ThrowIfFailed(a_device->CreateShaderResourceView(_cloudCube.get(), &cubeSRV, _cloudCubeSRV.put()));
			DX::ThrowIfFailed(a_device->CreateUnorderedAccessView(_cloudCube.get(), &cubeUAV, _cloudCubeUAV.put()));
			cs::render::annotation::SetName(_cloudCube.get(), "Atmosphere/CloudCube");
			D3D11_TEXTURE2D_DESC occlusion = cube;
			occlusion.Width = occlusion.Height = kOcclusionCubeSize;
			occlusion.Format = DXGI_FORMAT_R16_FLOAT;
			D3D11_SHADER_RESOURCE_VIEW_DESC occlusionSRV = cubeSRV;
			occlusionSRV.Format = occlusion.Format;
			D3D11_UNORDERED_ACCESS_VIEW_DESC occlusionUAV = cubeUAV;
			occlusionUAV.Format = occlusion.Format;
			DX::ThrowIfFailed(a_device->CreateTexture2D(&occlusion, nullptr, _occlusionCube.put()));
			DX::ThrowIfFailed(a_device->CreateShaderResourceView(_occlusionCube.get(), &occlusionSRV, _occlusionCubeSRV.put()));
			DX::ThrowIfFailed(a_device->CreateUnorderedAccessView(_occlusionCube.get(), &occlusionUAV, _occlusionCubeUAV.put()));
			cs::render::annotation::SetName(_occlusionCube.get(), "Atmosphere/CloudOcclusionCube");
		}
		const D3D11_SAMPLER_DESC wrap{
			.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
			.AddressU = D3D11_TEXTURE_ADDRESS_WRAP,
			.AddressV = D3D11_TEXTURE_ADDRESS_WRAP,
			.AddressW = D3D11_TEXTURE_ADDRESS_WRAP,
			.MaxAnisotropy = 1,
			.ComparisonFunc = D3D11_COMPARISON_NEVER,
			.MaxLOD = D3D11_FLOAT32_MAX
		};
		DX::ThrowIfFailed(a_device->CreateSamplerState(&wrap, _wrapSampler.put()));
		cs::render::annotation::SetName(_wrapSampler.get(), "Atmosphere/CloudWrap.Sampler");

		// destination * transmittance + premultiplied radiance; the destination's alpha stays.
		D3D11_BLEND_DESC blend{};
		auto& target = blend.RenderTarget[0];
		target.BlendEnable = TRUE;
		target.SrcBlend = D3D11_BLEND_ONE;
		target.DestBlend = D3D11_BLEND_SRC_ALPHA;
		target.BlendOp = D3D11_BLEND_OP_ADD;
		target.SrcBlendAlpha = D3D11_BLEND_ZERO;
		target.DestBlendAlpha = D3D11_BLEND_ONE;
		target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
		target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		DX::ThrowIfFailed(a_device->CreateBlendState(&blend, _blend.put()));
		cs::render::annotation::SetName(_blend.get(), "Atmosphere/CloudComposite.Blend");
		_pass.Create(a_device);
		return true;
	}

	// One slab of the shape noise a frame (its Worley octaves are the heaviest part), then the detail noise, the weather
	// map and the mips.
	bool VolumetricClouds::Generate(ID3D11DeviceContext* a_context, bool a_cellSize)
	{
		if (_generated && a_cellSize == _weatherCellSize)
			return true;
		cs::engine::ComputeOMScope scope(a_context, 0, 0, 2, 1);
		cs::render::annotation::ScopedEvent event("Atmosphere::CloudNoise");
		ID3D11Buffer* buffer = _noiseCB->CB();
		ID3D11UnorderedAccessView* none[3]{};
		if (_shapeSlab < kShapeSlabs) {
			// The slab is the dispatch's z range: the shader reads its absolute texel from the group offset.
			_noiseCB->Update(NoiseCB{ { static_cast<float>(kShapeSize), 1.0f, static_cast<float>(_shapeSlab * (kShapeSize / kShapeSlabs)), 0.0f } });
			a_context->CSSetConstantBuffers(0, 1, &buffer);
			ID3D11UnorderedAccessView* uav = _shape->uav.get();
			a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			a_context->CSSetShader(_shapeCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(kShapeSize, 4), Groups(kShapeSize, 4), Groups(kShapeSize / kShapeSlabs, 4));
			a_context->CSSetUnorderedAccessViews(0, 1, none, nullptr);
			++_shapeSlab;
			return false;
		}
		if (_billowSlab < kShapeSlabs) {
			// HDRP's Perlin-Worley (W4.A1), in slabs as the shape noise, into its own texture (u3).
			_noiseCB->Update(NoiseCB{ { static_cast<float>(kShapeSize), 1.0f, static_cast<float>(_billowSlab * (kShapeSize / kShapeSlabs)), 0.0f } });
			a_context->CSSetConstantBuffers(0, 1, &buffer);
			ID3D11UnorderedAccessView* uav = _billows->uav.get();
			a_context->CSSetUnorderedAccessViews(3, 1, &uav, nullptr);
			a_context->CSSetShader(_billowCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(kShapeSize, 4), Groups(kShapeSize, 4), Groups(kShapeSize / kShapeSlabs, 4));
			a_context->CSSetUnorderedAccessViews(3, 1, none, nullptr);
			++_billowSlab;
			return false;
		}
		if (!_generated) {
			_noiseCB->Update(NoiseCB{ { static_cast<float>(kDetailSize), 2.0f, 0.0f, 0.0f } });
			a_context->CSSetConstantBuffers(0, 1, &buffer);
			ID3D11UnorderedAccessView* uav = _detail->uav.get();
			a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			a_context->CSSetShader(_detailCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(kDetailSize, 4), Groups(kDetailSize, 4), Groups(kDetailSize, 4));
			a_context->CSSetUnorderedAccessViews(0, 1, none, nullptr);
			// HDRP's Perlin erosion noise (CloudHdrpReplica), into u3 as the billows.
			_noiseCB->Update(NoiseCB{ { static_cast<float>(kErosionSize), 1.0f, 0.0f, 0.0f } });
			a_context->CSSetConstantBuffers(0, 1, &buffer);
			ID3D11UnorderedAccessView* erosion = _erosion->uav.get();
			a_context->CSSetUnorderedAccessViews(3, 1, &erosion, nullptr);
			a_context->CSSetShader(_erosionCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(kErosionSize, 4), Groups(kErosionSize, 4), Groups(kErosionSize, 4));
			a_context->CSSetUnorderedAccessViews(3, 1, none, nullptr);
		}

		_noiseCB->Update(NoiseCB{ { static_cast<float>(kWeatherSize), 3.0f, 0.0f, a_cellSize ? 1.0f : 0.0f } });
		a_context->CSSetConstantBuffers(0, 1, &buffer);
		ID3D11UnorderedAccessView* weather[3]{ nullptr, _weather->uav.get(), _profile->uav.get() };
		a_context->CSSetUnorderedAccessViews(0, 3, weather, nullptr);
		a_context->CSSetShader(_weatherCS.get(), nullptr, 0);
		a_context->Dispatch(Groups(kWeatherSize, 8), Groups(kWeatherSize, 8), 1);
		a_context->CSSetUnorderedAccessViews(0, 3, none, nullptr);
		buffer = nullptr;
		a_context->CSSetConstantBuffers(0, 1, &buffer);
		_weatherCellSize = a_cellSize;
		if (_generated) {
			// The clouds moved: the history no longer matches them.
			_historyValid = false;
			L->info("Sky & Atmosphere: cloud weather map rebuilt (FixCloudCellSize {})", a_cellSize);
			return true;
		}
		a_context->GenerateMips(_shape->srv.get());
		a_context->GenerateMips(_billows->srv.get());
		a_context->GenerateMips(_detail->srv.get());
		a_context->GenerateMips(_erosion->srv.get());
		_generated = true;
		L->info("Sky & Atmosphere: volumetric cloud noise built ({}^3 shape, {}^3 detail, {}^2 weather map)", kShapeSize, kDetailSize, kWeatherSize);
		return true;
	}

	void VolumetricClouds::Capture(ID3D11DeviceContext* a_context, std::uint32_t a_request)
	{
		if (a_request != 0 && a_request != _captureRequest) {
			_captureRequest = a_request;
			_capturing = true;
			_captureCount = 0;
			L->info("Sky & Atmosphere: capturing {} cloud frames ({})", kCaptureFrames, a_request);
		}
		if (!_capturing)
			return;
		if (_captureCount == kCaptureFrames) {
			// A frame after the last copy, so the maps barely wait for the GPU.
			WriteCapture(a_context);
			_capturing = false;
			return;
		}
		winrt::com_ptr<ID3D11Device> device;
		a_context->GetDevice(device.put());
		const auto copy = [&](const buffer::Texture2D& a_source, winrt::com_ptr<ID3D11Texture2D>& a_target) {
			D3D11_TEXTURE2D_DESC desc = a_source.desc;
			desc.MipLevels = 1;
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			desc.MiscFlags = 0;
			D3D11_TEXTURE2D_DESC have{};
			if (a_target)
				a_target->GetDesc(&have);
			if (!a_target || have.Width != desc.Width || have.Height != desc.Height || have.Format != desc.Format) {
				a_target = nullptr;
				if (FAILED(device->CreateTexture2D(&desc, nullptr, a_target.put())))
					return false;
			}
			a_context->CopySubresourceRegion(a_target.get(), 0, 0, 0, 0, a_source.resource.get(), 0, nullptr);
			return true;
		};
		auto& frame = _capture[_captureCount];
		if (!copy(*_history[_historyIndex], frame.history) || !copy(*_historyDepth[_historyIndex], frame.historyDepth) || !copy(*_cloud, frame.trace)) {
			L->warn("Sky & Atmosphere: cloud capture {} failed (staging texture)", _captureRequest);
			_capturing = false;
			return;
		}
		frame.phase[0] = _lastCB.temporal[0];
		frame.phase[1] = _lastCB.temporal[1];
		frame.wind[0] = _lastCB.wind[0];
		frame.wind[1] = _lastCB.wind[1];
		frame.time = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
		++_captureCount;
	}

	void VolumetricClouds::WriteCapture(ID3D11DeviceContext* a_context)
	{
		auto folder = cs::util::F4SEUserDirectory();
		if (folder.empty()) {
			L->warn("Sky & Atmosphere: cloud capture {}: no user folder", _captureRequest);
			return;
		}
		folder /= std::format("FO4CommunityShaders/captures/clouds/{}", _captureRequest);
		std::error_code error;
		std::filesystem::create_directories(folder, error);
		// Rows without the map's padding: history and trace RGBA16F (8 bytes a texel), the history's depth RG16F (4).
		const auto write = [&](ID3D11Texture2D* a_texture, UINT a_texelBytes, const std::filesystem::path& a_path) {
			D3D11_TEXTURE2D_DESC desc{};
			a_texture->GetDesc(&desc);
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(a_context->Map(a_texture, 0, D3D11_MAP_READ, 0, &mapped)))
				return false;
			std::ofstream out(a_path, std::ios::binary);
			for (UINT y = 0; y < desc.Height; ++y)
				out.write(static_cast<const char*>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch, static_cast<std::streamsize>(desc.Width) * a_texelBytes);
			a_context->Unmap(a_texture, 0);
			return static_cast<bool>(out);
		};
		std::string frames;
		bool ok = true;
		for (UINT i = 0; i < kCaptureFrames; ++i) {
			auto& frame = _capture[i];
			ok = write(frame.history.get(), 8, folder / std::format("history_{:02}.bin", i)) && ok;
			ok = write(frame.historyDepth.get(), 4, folder / std::format("depth_{:02}.bin", i)) && ok;
			ok = write(frame.trace.get(), 8, folder / std::format("trace_{:02}.bin", i)) && ok;
			frames += std::format("{}{{\"phase\": [{}, {}], \"wind\": [{:.9f}, {:.9f}], \"time\": {:.6f}}}", i ? ", " : "", frame.phase[0], frame.phase[1], frame.wind[0], frame.wind[1], frame.time);
		}
		std::ofstream manifest(folder / "manifest.json");
		manifest << std::format("{{\"frames\": {}, \"history\": [{}, {}], \"trace\": [{}, {}], \"accumulation\": {:.4f}, \"capture\": [{}]}}\n", kCaptureFrames, _historyWidth, _historyHeight, _width, _height, _lastCB.types[2], frames);
		L->info("Sky & Atmosphere: cloud capture {} written to {} ({})", _captureRequest, cs::util::PathToUtf8(folder), ok ? "ok" : "incomplete");
	}

	bool VolumetricClouds::EnsureTargets(UINT a_width, UINT a_height, bool a_fullResolution)
	{
		// The history at the screen's resolution or half of it; the trace refreshes one texel of each 2x2 block a frame.
		const UINT historyWidth = a_fullResolution ? (std::max)(a_width, 2u) : (std::max)(Groups(a_width, 2), 2u);
		const UINT historyHeight = a_fullResolution ? (std::max)(a_height, 2u) : (std::max)(Groups(a_height, 2), 2u);
		const UINT width = Groups(historyWidth, 2), height = Groups(historyHeight, 2);
		if (_cloud && historyWidth == _historyWidth && historyHeight == _historyHeight)
			return true;
		_cloud = cs::render::CreateComputeTexture(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, "Atmosphere/CloudTrace");
		// Depth (km) and the clouds' opacity before the fade into the sky.
		_depth = cs::render::CreateComputeTexture(width, height, DXGI_FORMAT_R16G16_FLOAT, "Atmosphere/CloudDepth");
		for (int i = 0; i < 2; ++i) {
			_history[i] = cs::render::CreateComputeTexture(historyWidth, historyHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, std::format("Atmosphere/CloudHistory{}", i));
			_historyDepth[i] = cs::render::CreateComputeTexture(historyWidth, historyHeight, DXGI_FORMAT_R16G16_FLOAT, std::format("Atmosphere/CloudHistoryDepth{}", i));
		}
		_width = width;
		_height = height;
		_historyWidth = historyWidth;
		_historyHeight = historyHeight;
		_traced = false;
		_historyValid = false;
		L->info("Sky & Atmosphere: volumetric clouds traced at {}x{}, accumulated at {}x{} for {}x{}", width, height, historyWidth, historyHeight, a_width, a_height);
		return _cloud && _depth && _history[0] && _history[1];
	}

	bool VolumetricClouds::Trace(ID3D11DeviceContext* a_context, const CloudFrameInputs& a_inputs, const CloudAtmosphereViews& a_views, UINT a_width, UINT a_height)
	{
		_traced = false;
		_surfaceDepthFresh = false;
		_sheetSkyValid = false;
		if (!a_context || !_traceCS || !Generate(a_context, a_inputs.cloudCellSize) || !EnsureTargets(a_width, a_height, a_inputs.fullResolution) || !a_views.transmittance || !a_views.ambient)
			return false;
		// CloudHdrpReplica: the density kernels' variant; switching it breaks the history.
		const bool hdrp = a_inputs.hdrpReplica && EnsureHdrpShaders();
		if (hdrp != _hdrpActive) {
			_hdrpActive = hdrp;
			_historyValid = false;
		}
		const float layerPull = a_views.layerOcclusion ? a_inputs.layerPull : 0.0f;
		// A teleport or a cell change breaks the reprojection.
		const float moved = std::abs(a_inputs.cameraX - _lastCamera[0]) + std::abs(a_inputs.cameraY - _lastCamera[1]) + std::abs(a_inputs.cameraZ - _lastCamera[2]);
		if (moved > 0.3f)
			_historyValid = false;
		_lastCamera[0] = a_inputs.cameraX;
		_lastCamera[1] = a_inputs.cameraY;
		_lastCamera[2] = a_inputs.cameraZ;
		// Each 2x2 block of the history is refreshed in this order, one texel a frame.
		constexpr float kOrder[4][2]{ { 0.0f, 0.0f }, { 1.0f, 1.0f }, { 1.0f, 0.0f }, { 0.0f, 1.0f } };
		const auto& offset = kOrder[_temporalFrame++ % 4];
		// The sheets (W3.6): the altocumulus photographs, the other genera's textures beside them (released while the sheets
		// do not draw). A genus whose texture is missing is not drawn.
		const bool sheets = a_inputs.sheets && _highClouds;
		if (!sheets && (_upperGenera || _upperGeneraFailed)) {
			_upperGenera = nullptr;
			_upperGeneraFailed = false;
		}
		const bool generaLoaded = sheets && EnsureUpperGenera(a_context, a_inputs.generaTexture);
		const auto genus = [&](std::size_t a_index) { return (a_index == 0 ? sheets : generaLoaded) ? a_inputs.generaShare[a_index] : 0.0f; };
		const auto depth = [&](std::size_t a_index) { return a_inputs.generaDepth[a_index]; };
		const TraceCB data{
			.viewport = { static_cast<float>(_width), static_cast<float>(_height), static_cast<float>(_historyWidth), static_cast<float>(_historyHeight) },
			.shell = { a_inputs.bottom, a_inputs.top, a_inputs.planetRadius, a_inputs.maxDistance },
			.weather = { a_inputs.coverage, a_inputs.type, a_inputs.extinction, 32.0f },
			.wind = { a_inputs.windX, a_inputs.windY, a_inputs.windX * 1.7f, a_inputs.windY * 1.7f },
			.noise = { a_inputs.shapePeriod, a_inputs.detailPeriod, a_inputs.detailErosion, static_cast<float>(a_inputs.frame % 1024) },
			.march = { a_inputs.steps, a_inputs.lightSamples, a_inputs.lightStep, a_inputs.multipleScattering },
			.camera = { a_inputs.cameraX, a_inputs.cameraY, a_inputs.cameraZ, a_inputs.opacity },
			.phase = { a_inputs.phase[0], a_inputs.phase[1], a_inputs.phase[2], a_inputs.phase[3] },
			.lighting = { a_inputs.ambient, a_inputs.baseLight, layerPull, a_inputs.noiseBlur },
			.temporal = { offset[0], offset[1], _historyValid ? 1.0f : 0.0f, 0.0f },
			.shadowMap = {},
			.shape = { a_inputs.bodies, a_inputs.bodyFill, a_inputs.bodyTop, a_inputs.convection },
			.types = { a_inputs.fragments, a_inputs.typeProfiles, a_inputs.accumulation, a_inputs.beamShare },
			.high = { 0.0f, a_inputs.midTexture, 0.0f, a_inputs.highShading },
			.detail = { a_inputs.shapeNoise ? 1.0f : 0.0f, a_inputs.coverageFraction ? 1.0f : 0.0f, a_inputs.curl, a_inputs.penetration },
			.shade = { a_inputs.skyOcclusion, a_inputs.groundBounce, a_inputs.noiseOutline ? 1.0f : 0.0f, a_inputs.powder },
			.detail2 = { a_inputs.detailFine, a_inputs.lightErosion, a_inputs.debugView, a_inputs.skyDirection },
			.detail3 = { a_inputs.edgeSharpness, a_inputs.deepTint, a_inputs.edgeErosion ? 1.0f : 0.0f, a_inputs.lowSunShadows ? 1.0f : 0.0f },
			.middleGenera = { genus(0), depth(0), genus(1), depth(1) },
			.highGenera = { genus(2), depth(2), genus(3), depth(3) },
			.upperGenera = { genus(4), depth(4), 0.0f, sheets ? 1.0f : 0.0f },
			.iceGenera = { a_inputs.generaPristine[2], a_inputs.generaPristine[3], a_inputs.generaPristine[4], 0.0f },
			// The element map's tile per km (kElementsPerTile elements per 32 km, CloudNoiseCS.hlsl ElementField).
			.lowGenera = { a_inputs.cellSize > 0.0f ? 1.0f / (kElementsPerTile * a_inputs.cellSize) : 0.0f, 1.0f + 3.0f * a_inputs.rolls,
				a_inputs.windDirX, a_inputs.windDirY },
			.precipitation = { a_inputs.baseRamp, a_inputs.fragmentBand, a_inputs.fragmentCoverage, a_inputs.densityCurve ? 1.0f : 0.0f }
		};
		_traceCB->Update(data);
		_lastCB = data;
		cs::engine::ComputeOMScope scope(a_context, 8, 1, 6, 1);
		cs::render::ScopedComputeSharedDataBinding substrate(a_context);
		ID3D11Buffer* buffer = _traceCB->CB();
		a_context->CSSetConstantBuffers(0, 1, &buffer);
		ID3D11SamplerState* clamp = cs::render::GetLinearClampSampler();
		ID3D11SamplerState* wrap = _wrapSampler.get();
		a_context->CSSetSamplers(0, 1, &wrap);
		a_context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &clamp);
		// The share of sky the game's 2D layers cover.
		if (a_views.layerOcclusion) {
			cs::render::annotation::ScopedEvent event("Atmosphere::CloudCoverage");
			ID3D11ShaderResourceView* srvs[5]{ nullptr, nullptr, nullptr, nullptr, a_views.layerOcclusion };
			a_context->CSSetShaderResources(0, 5, srvs);
			ID3D11UnorderedAccessView* uavs[3]{ nullptr, nullptr, _coverage->uav.get() };
			a_context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
			a_context->CSSetShader(_coverageCS.get(), nullptr, 0);
			a_context->Dispatch(1, 1, 1);
			ID3D11UnorderedAccessView* noUAVs[3]{};
			a_context->CSSetUnorderedAccessViews(0, 3, noUAVs, nullptr);
		}
		{
			cs::render::annotation::ScopedEvent event("Atmosphere::CloudTrace");
			ID3D11ShaderResourceView* srvs[4]{ _shape->srv.get(), _detail->srv.get(), _weather->srv.get(), _coverage->srv.get() };
			a_context->CSSetShaderResources(0, 4, srvs);
			ID3D11ShaderResourceView* profile = _profile->srv.get();
			a_context->CSSetShaderResources(kProfileSlot, 1, &profile);
			ID3D11ShaderResourceView* billows = _billows->srv.get();
			a_context->CSSetShaderResources(kBillowSlot, 1, &billows);
			ID3D11ShaderResourceView* erosion = _erosion->srv.get();
			a_context->CSSetShaderResources(kErosionSlot, 1, &erosion);
			ID3D11ShaderResourceView* high = _highClouds.get();
			a_context->CSSetShaderResources(kHighCloudSlot, 1, &high);
			ID3D11ShaderResourceView* upper = _upperGenera.get();
			a_context->CSSetShaderResources(kUpperGeneraSlot, 1, &upper);
			ID3D11ShaderResourceView* blueNoise = _blueNoise.get();
			a_context->CSSetShaderResources(kBlueNoiseSlot, 1, &blueNoise);
			ID3D11ShaderResourceView* sky[4]{ a_views.transmittance, a_views.skyView, a_views.aerial, a_views.ambient };
			a_context->CSSetShaderResources(kSkySlot, 4, sky);
			ID3D11ShaderResourceView* fog[2]{ a_views.froxel, a_views.skyFog };
			a_context->CSSetShaderResources(kFroxelSlot, 2, fog);
			ID3D11UnorderedAccessView* uavs[2]{ _cloud->uav.get(), _depth->uav.get() };
			a_context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
			a_context->CSSetShader((_hdrpActive ? _traceHdrpCS : _traceCS).get(), nullptr, 0);
			a_context->Dispatch(Groups(_width, 8), Groups(_height, 8), 1);
			ID3D11UnorderedAccessView* noUAVs[2]{};
			a_context->CSSetUnorderedAccessViews(0, 2, noUAVs, nullptr);
			// The sheets in the sky ambient's directions, with the trace's resources: the next frame's ambient.
			if (data.upperGenera[3] > 0.5f && _sheetSkyCS && _sheetSky) {
				ID3D11UnorderedAccessView* sheetSky = _sheetSky->uav.get();
				a_context->CSSetUnorderedAccessViews(kSheetSkySlot, 1, &sheetSky, nullptr);
				a_context->CSSetShader(_sheetSkyCS.get(), nullptr, 0);
				a_context->Dispatch(1, 1, 1);
				sheetSky = nullptr;
				a_context->CSSetUnorderedAccessViews(kSheetSkySlot, 1, &sheetSky, nullptr);
				_sheetSkyValid = true;
			}
			ID3D11ShaderResourceView* noSRVs[5]{};
			a_context->CSSetShaderResources(0, 5, noSRVs);
			a_context->CSSetShaderResources(kSkySlot, 4, noSRVs);
			a_context->CSSetShaderResources(kFroxelSlot, 2, noSRVs);
			a_context->CSSetShaderResources(kHighCloudSlot, 1, noSRVs);
			a_context->CSSetShaderResources(kUpperGeneraSlot, 1, noSRVs);
			a_context->CSSetShaderResources(kBlueNoiseSlot, 1, noSRVs);
		}
		{
			cs::render::annotation::ScopedEvent event("Atmosphere::CloudReproject");
			const UINT previous = _historyIndex, current = _historyIndex ^ 1u;
			ID3D11ShaderResourceView* srvs[4]{ _cloud->srv.get(), _depth->srv.get(), _history[previous]->srv.get(), _historyDepth[previous]->srv.get() };
			a_context->CSSetShaderResources(5, 4, srvs);
			ID3D11UnorderedAccessView* uavs[2]{ _history[current]->uav.get(), _historyDepth[current]->uav.get() };
			a_context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
			a_context->CSSetShader(_reprojectCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(_historyWidth, 8), Groups(_historyHeight, 8), 1);
			ID3D11UnorderedAccessView* noUAVs[2]{};
			a_context->CSSetUnorderedAccessViews(0, 2, noUAVs, nullptr);
			ID3D11ShaderResourceView* noSRVs[4]{};
			a_context->CSSetShaderResources(5, 4, noSRVs);
			_historyIndex = current;
			_historyValid = true;
		}
		Capture(a_context, a_inputs.capture);
		if (!_occlusionReady || (_temporalFrame & 3u) == 0) {
			// The layer's occlusion in Cloud Shadows' lookup, every fourth frame (the clouds drift slowly).
			cs::render::annotation::ScopedEvent event("Atmosphere::CloudOcclusion");
			ID3D11ShaderResourceView* srvs[4]{ _shape->srv.get(), _detail->srv.get(), _weather->srv.get(), _coverage->srv.get() };
			a_context->CSSetShaderResources(0, 4, srvs);
			ID3D11ShaderResourceView* profile = _profile->srv.get();
			a_context->CSSetShaderResources(kProfileSlot, 1, &profile);
			ID3D11ShaderResourceView* billows = _billows->srv.get();
			a_context->CSSetShaderResources(kBillowSlot, 1, &billows);
			ID3D11ShaderResourceView* erosion = _erosion->srv.get();
			a_context->CSSetShaderResources(kErosionSlot, 1, &erosion);
			BindSheets(a_context, true);
			ID3D11UnorderedAccessView* uavs[4]{ nullptr, nullptr, nullptr, _occlusionCubeUAV.get() };
			a_context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
			a_context->CSSetShader((_hdrpActive ? _shadowCubeHdrpCS : _shadowCubeCS).get(), nullptr, 0);
			a_context->Dispatch(Groups(kOcclusionCubeSize, 8), Groups(kOcclusionCubeSize, 8), 6);
			ID3D11UnorderedAccessView* noUAVs[4]{};
			a_context->CSSetUnorderedAccessViews(0, 4, noUAVs, nullptr);
			ID3D11ShaderResourceView* noSRVs[4]{};
			a_context->CSSetShaderResources(0, 4, noSRVs);
			BindSheets(a_context, false);
			_occlusionReady = true;
		}
		{
			// The off-screen views' clouds, one face a frame.
			cs::render::annotation::ScopedEvent event("Atmosphere::CloudCube");
			const UINT face = _temporalFrame % 6;
			TraceCB cube = data;
			cube.shadowMap[3] = static_cast<float>(face);
			_traceCB->Update(cube);
			ID3D11ShaderResourceView* srvs[4]{ _shape->srv.get(), _detail->srv.get(), _weather->srv.get(), _coverage->srv.get() };
			a_context->CSSetShaderResources(0, 4, srvs);
			ID3D11ShaderResourceView* profile = _profile->srv.get();
			a_context->CSSetShaderResources(kProfileSlot, 1, &profile);
			ID3D11ShaderResourceView* billows = _billows->srv.get();
			a_context->CSSetShaderResources(kBillowSlot, 1, &billows);
			ID3D11ShaderResourceView* erosion = _erosion->srv.get();
			a_context->CSSetShaderResources(kErosionSlot, 1, &erosion);
			ID3D11ShaderResourceView* high = _highClouds.get();
			a_context->CSSetShaderResources(kHighCloudSlot, 1, &high);
			ID3D11ShaderResourceView* upper = _upperGenera.get();
			a_context->CSSetShaderResources(kUpperGeneraSlot, 1, &upper);
			ID3D11ShaderResourceView* sky[4]{ a_views.transmittance, a_views.skyView, a_views.aerial, a_views.ambient };
			a_context->CSSetShaderResources(kSkySlot, 4, sky);
			ID3D11ShaderResourceView* fog[2]{ a_views.froxel, a_views.skyFog };
			a_context->CSSetShaderResources(kFroxelSlot, 2, fog);
			ID3D11UnorderedAccessView* uavs[6]{ nullptr, nullptr, nullptr, nullptr, nullptr, _cloudCubeUAV.get() };
			a_context->CSSetUnorderedAccessViews(0, 6, uavs, nullptr);
			a_context->CSSetShader((_hdrpActive ? _cloudCubeHdrpCS : _cloudCubeCS).get(), nullptr, 0);
			a_context->Dispatch(Groups(kCloudCubeSize, 8), Groups(kCloudCubeSize, 8), 1);
			ID3D11UnorderedAccessView* noUAVs[6]{};
			a_context->CSSetUnorderedAccessViews(0, 6, noUAVs, nullptr);
			ID3D11ShaderResourceView* noSRVs[4]{};
			a_context->CSSetShaderResources(0, 4, noSRVs);
			a_context->CSSetShaderResources(kSkySlot, 4, noSRVs);
			a_context->CSSetShaderResources(kFroxelSlot, 2, noSRVs);
			a_context->CSSetShaderResources(kHighCloudSlot, 1, noSRVs);
			a_context->CSSetShaderResources(kUpperGeneraSlot, 1, noSRVs);
			_traceCB->Update(data);
			_cloudCubeFaces = (std::min)(_cloudCubeFaces + 1, 6u);
		}
		ID3D11SamplerState* noSampler = nullptr;
		a_context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &noSampler);
		buffer = nullptr;
		a_context->CSSetConstantBuffers(0, 1, &buffer);
		_traced = true;
		return true;
	}

	bool VolumetricClouds::WriteLayerShadows(ID3D11DeviceContext* a_context, ID3D11UnorderedAccessView* a_target, UINT a_size)
	{
		if (!a_context || !a_target || !a_size || !_generated || !_occlusionReady)
			return false;
		cs::engine::ComputeOMScope scope(a_context, 10, 1, 4, 0);
		cs::render::annotation::ScopedEvent event("Atmosphere::CloudLayerShadows");
		ID3D11SamplerState* clamp = cs::render::GetLinearClampSampler();
		a_context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &clamp);
		ID3D11ShaderResourceView* occlusion = _occlusionCubeSRV.get();
		a_context->CSSetShaderResources(9, 1, &occlusion);
		ID3D11UnorderedAccessView* uavs[4]{ nullptr, nullptr, nullptr, a_target };
		a_context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
		a_context->CSSetShader(_occlusionCopyCS.get(), nullptr, 0);
		a_context->Dispatch(Groups(a_size, 8), Groups(a_size, 8), 6);
		ID3D11UnorderedAccessView* noUAVs[4]{};
		a_context->CSSetUnorderedAccessViews(0, 4, noUAVs, nullptr);
		occlusion = nullptr;
		a_context->CSSetShaderResources(9, 1, &occlusion);
		ID3D11SamplerState* noSampler = nullptr;
		a_context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &noSampler);
		return true;
	}

	void VolumetricClouds::RenderShadowSlice(ID3D11DeviceContext* a_context, const CloudMapView& a_view, UINT a_firstRow, UINT a_rows)
	{
		if (!_traced || !a_context || !a_view.uav)
			return;
		TraceCB data = _lastCB;
		data.temporal[3] = static_cast<float>(a_firstRow);
		using detail::kUnitsToKm;
		data.shadowMap[0] = a_view.originX * kUnitsToKm;
		data.shadowMap[1] = a_view.originY * kUnitsToKm;
		data.shadowMap[2] = a_view.extent * kUnitsToKm;
		_traceCB->Update(data);
		cs::render::ScopedComputeSharedDataBinding substrate(a_context);
		ID3D11Buffer* buffer = _traceCB->CB();
		a_context->CSSetConstantBuffers(0, 1, &buffer);
		ID3D11SamplerState* wrap = _wrapSampler.get();
		a_context->CSSetSamplers(0, 1, &wrap);
		ID3D11ShaderResourceView* srvs[4]{ _shape->srv.get(), _detail->srv.get(), _weather->srv.get(), _coverage->srv.get() };
		a_context->CSSetShaderResources(0, 4, srvs);
		ID3D11ShaderResourceView* profile = _profile->srv.get();
		a_context->CSSetShaderResources(kProfileSlot, 1, &profile);
		ID3D11ShaderResourceView* billows = _billows->srv.get();
		a_context->CSSetShaderResources(kBillowSlot, 1, &billows);
		ID3D11ShaderResourceView* erosion = _erosion->srv.get();
		a_context->CSSetShaderResources(kErosionSlot, 1, &erosion);
		BindSheets(a_context, true);
		ID3D11UnorderedAccessView* uavs[5]{ nullptr, nullptr, nullptr, nullptr, a_view.uav };
		a_context->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
		a_context->CSSetShader((_hdrpActive ? _shadowMapHdrpCS : _shadowMapCS).get(), nullptr, 0);
		a_context->Dispatch(Groups(a_view.size, 8), Groups(a_rows, 8), 1);
		ID3D11UnorderedAccessView* noUAVs[5]{};
		a_context->CSSetUnorderedAccessViews(0, 5, noUAVs, nullptr);
		ID3D11ShaderResourceView* noSRVs[4]{};
		a_context->CSSetShaderResources(0, 4, noSRVs);
		BindSheets(a_context, false);
	}

	void VolumetricClouds::SnapshotDepth(ID3D11DeviceContext* a_context)
	{
		_surfaceDepthFresh = false;
		auto* depth = cs::engine::GetDepthStencilTexture(RE::BSGraphics::DepthStencilTargetID::kMain);
		auto* depthView = cs::engine::GetDepthStencilDepthSRV(RE::BSGraphics::DepthStencilTargetID::kMain);
		if (!_traced || !a_context || !depth || !depthView)
			return;
		cs::render::annotation::ScopedEvent event("Atmosphere::CloudSurfaceDepth");
		D3D11_TEXTURE2D_DESC desc{};
		depth->GetDesc(&desc);
		D3D11_TEXTURE2D_DESC held{};
		if (_surfaceDepth)
			_surfaceDepth->GetDesc(&held);
		if (!_surfaceDepth || held.Width != desc.Width || held.Height != desc.Height || held.Format != desc.Format || held.ArraySize != desc.ArraySize) {
			_surfaceDepth = nullptr;
			_surfaceDepthSRV = nullptr;
			winrt::com_ptr<ID3D11Device> device;
			a_context->GetDevice(device.put());
			// The engine's description and depth view, so the copy reads as the depth does.
			D3D11_TEXTURE2D_DESC copy = desc;
			copy.Usage = D3D11_USAGE_DEFAULT;
			copy.CPUAccessFlags = 0;
			copy.MiscFlags = 0;
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			depthView->GetDesc(&view);
			if (!device || FAILED(device->CreateTexture2D(&copy, nullptr, _surfaceDepth.put())) ||
				FAILED(device->CreateShaderResourceView(_surfaceDepth.get(), &view, _surfaceDepthSRV.put()))) {
				_surfaceDepth = nullptr;
				_surfaceDepthSRV = nullptr;
				if (!std::exchange(_surfaceDepthFailed, true))
					L->warn("Sky & Atmosphere: no copy of the depth ({}x{}, format {}); the clouds leave the moon's disc uncovered.", desc.Width, desc.Height, static_cast<int>(desc.Format));
				return;
			}
			cs::render::annotation::SetName(_surfaceDepth.get(), "Atmosphere/CloudSurfaceDepth");
		}
		a_context->CopyResource(_surfaceDepth.get(), depth);
		_surfaceDepthFresh = true;
	}

	void VolumetricClouds::Composite(ID3D11DeviceContext* a_context)
	{
		if (!_traced || !a_context || !_compositePS || !_pass.Ready())
			return;
		auto* target = cs::engine::GetRenderTargetRTV(RE::BSGraphics::RenderTargetID::kMain);
		auto* texture = cs::engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kMain);
		ID3D11ShaderResourceView* depth = cs::engine::GetDepthStencilDepthSRV(RE::BSGraphics::DepthStencilTargetID::kMain);
		if (!target || !texture || !depth)
			return;
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		cs::render::annotation::ScopedEvent event("Atmosphere::CloudComposite");
		const cs::render::FullscreenPass::Scope pass(_pass, a_context, target, desc.Width, desc.Height);
		if (!pass.IsActive())
			return;
		constexpr float kBlendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
		a_context->OMSetBlendState(_blend.get(), kBlendFactor, 0xFFFFFFFFu);
		// The camera's matrices and the atmosphere's rows (Atmosphere/CloudHistory.hlsli).
		cs::render::BindSharedData(a_context, cs::engine::ShaderStage::kPixel);
		// Without this frame's copy the surfaces' depth is the depth as drawn: the moon's disc stays uncovered.
		ID3D11ShaderResourceView* surfaces = _surfaceDepthFresh && _surfaceDepthSRV ? _surfaceDepthSRV.get() : depth;
		ID3D11ShaderResourceView* srvs[3]{ _history[_historyIndex]->srv.get(), depth, surfaces };
		a_context->PSSetShaderResources(0, 3, srvs);
		ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
		a_context->PSSetSamplers(0, 1, &sampler);
		pass.Draw(_compositePS.get());
	}
}
