#include "VolumetricClouds.h"

#include "AtmosphereInternal.h"
#include "CloudBlueNoise.h"

#include "Log.h"
#include "Render/Annotation.h"
#include "Render/ComputePasses.h"
#include "Render/Engine.h"
#include "Render/RenderExtents.h"
#include "Render/RendererContext.h"
#include "Render/Scene/SharedHiZ.h"
#include "Render/SharedData.h"
#include "Render/SubstrateSlots.h"
#include "Utils/CSUtil.h"
#include "Utils/F4SEUserDirectory.h"
#include "Utils/PathUtf8.h"

#include <DirectXTex.h>
#include <algorithm>
#include <array>
#include <bit>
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
		// the aerial perspective volume and the ambient; the froxel volume and the sky-fog cube; the far shafts volumes.
		constexpr UINT kSkySlot = cs::render::kAtmosphereSkySlot.first;
		constexpr UINT kFroxelSlot = cs::render::kAtmosphereFroxelSlot.first;
		constexpr UINT kShaftsSlot = cs::render::kAtmosphereShaftsSlot.first;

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

		// Loads a standard DX10 .dds 2D LUT or 3D volume texture (with pre-baked mip chain) from CloudVolumes/.
		winrt::com_ptr<ID3D11ShaderResourceView> LoadCloudDds(ID3D11Device* a_device, const wchar_t* a_file, std::string_view a_name)
		{
			const std::wstring path = std::wstring(L"Data\\Shaders\\FO4\\Atmosphere\\CloudVolumes\\") + a_file;
			DirectX::ScratchImage image;
			if (FAILED(DirectX::LoadFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, image)))
				return nullptr;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			if (FAILED(DirectX::CreateShaderResourceView(a_device, image.GetImages(), image.GetImageCount(), image.GetMetadata(), srv.put())))
				return nullptr;
			winrt::com_ptr<ID3D11Resource> res;
			srv->GetResource(res.put());
			if (res)
				cs::render::annotation::SetName(res.get(), a_name);
			return srv;
		}
	}

	void VolumetricClouds::CollectStartupShaders(std::vector<cs::util::PrewarmShaderSpec>& a_out)
	{
		const std::vector<std::pair<std::string, std::string>> substrate{ { "FO4CS_SUBSTRATE", "1" } };
		a_out.push_back({ kTracePath, substrate, "cs_5_0", "CS_CloudTrace", true });
		a_out.push_back({ kTracePath, substrate, "cs_5_0", "CS_CloudReproject", true });
		a_out.push_back({ kTracePath, substrate, "cs_5_0", "CS_CloudShadowCube", true });
		a_out.push_back({ kTracePath, substrate, "cs_5_0", "CS_BeerShadowMap", true });
		a_out.push_back({ kTracePath, substrate, "cs_5_0", "CS_CloudCube", true });
		a_out.push_back({ kTracePath, substrate, "cs_5_0", "CS_SheetSky", true });
		a_out.push_back({ kNoisePath, {}, "cs_5_0", "CS_CloudWeatherMap" });
		a_out.push_back({ kCompositePath, substrate, "ps_5_0", "main" });
	}

	bool VolumetricClouds::CompileShaders()
	{
		const cs::util::ShaderDefines substrate{ { "FO4CS_SUBSTRATE", "1" } };
		auto weather = CompileCompute("Atmosphere/CloudWeatherMap.CS", "CS_CloudWeatherMap", kNoisePath);
		auto trace = CompileCompute("Atmosphere/CloudTrace.CS", "CS_CloudTrace", kTracePath, substrate);
		auto reproject = CompileCompute("Atmosphere/CloudReproject.CS", "CS_CloudReproject", kTracePath, substrate);
		auto shadowCube = CompileCompute("Atmosphere/CloudShadowCube.CS", "CS_CloudShadowCube", kTracePath, substrate);
		auto beerShadowMap = CompileCompute("Atmosphere/BeerShadowMap.CS", "CS_BeerShadowMap", kTracePath, substrate);
		auto cloudCube = CompileCompute("Atmosphere/CloudCube.CS", "CS_CloudCube", kTracePath, substrate);
		auto sheetSky = CompileCompute("Atmosphere/SheetSky.CS", "CS_SheetSky", kTracePath, substrate);
		auto composite = cs::util::CompilePixelShader("Atmosphere/CloudComposite.PS", kCompositePath, substrate);
		if (!weather || !trace || !reproject || !shadowCube || !beerShadowMap || !cloudCube || !sheetSky || !composite)
			return false;
		_weatherCS = std::move(weather);
		_traceCS = std::move(trace);
		_reprojectCS = std::move(reproject);
		_shadowCubeCS = std::move(shadowCube);
		_beerShadowMapCS = std::move(beerShadowMap);
		_cloudCubeCS = std::move(cloudCube);
		_sheetSkyCS = std::move(sheetSky);
		_compositePS = std::move(composite);
		return true;
	}

	bool VolumetricClouds::ReloadShaders()
	{
		if (!CompileShaders())
			return false;
		// The weather map and every derived texture rebuild with the new shaders.
		_generated = false;
		_occlusionReady = false;
		_cloudCubeFaces = 0;
		Invalidate();
		return true;
	}

	namespace
	{
		// A high cloud texture (Data/Shaders/FO4/Atmosphere/HighClouds), R and G as two channels with its mips,
		// compressed to BC5_UNORM at full resolution (Phase V1-5: 128 MiB -> 64 MiB with identical 2-channel RG sampling).
		bool LoadCloudTexture(const wchar_t* a_file, DirectX::ScratchImage& a_out)
		{
			const std::wstring path = std::wstring(L"Data\\Shaders\\FO4\\Atmosphere\\HighClouds\\") + a_file;
			DirectX::ScratchImage loaded, converted, mips;
			// WIC needs COM on this thread (PostProcessing's LUT loader does the same).
			const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
			const HRESULT read = DirectX::LoadFromWICFile(path.c_str(), DirectX::WIC_FLAGS_IGNORE_SRGB, nullptr, loaded);
			if (SUCCEEDED(com))
				CoUninitialize();
			if (FAILED(read) ||
				FAILED(DirectX::Convert(*loaded.GetImage(0, 0, 0), DXGI_FORMAT_R8G8_UNORM, DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, converted)) ||
				FAILED(DirectX::GenerateMipMaps(*converted.GetImage(0, 0, 0), DirectX::TEX_FILTER_BOX, 0, mips)))
				return false;
			const auto& meta = mips.GetMetadata();
			if ((meta.width % 4u) == 0u && (meta.height % 4u) == 0u &&
				SUCCEEDED(DirectX::Compress(
					mips.GetImages(), mips.GetImageCount(), meta,
					DXGI_FORMAT_BC5_UNORM,
					DirectX::TEX_COMPRESS_DEFAULT | DirectX::TEX_COMPRESS_PARALLEL,
					DirectX::TEX_THRESHOLD_DEFAULT,
					a_out))) {
				return true;
			}
			a_out = std::move(mips);
			return true;
		}

		// The slices as one immutable array, every slice the first's size and format.
		winrt::com_ptr<ID3D11ShaderResourceView> MakeCloudArray(ID3D11Device* a_device, const std::vector<DirectX::ScratchImage>& a_slices)
		{
			const auto& meta = a_slices[0].GetMetadata();
			for (const auto& slice : a_slices)
				if (slice.GetMetadata().width != meta.width || slice.GetMetadata().height != meta.height ||
					slice.GetMetadata().mipLevels != meta.mipLevels || slice.GetMetadata().format != meta.format)
					return nullptr;
			const D3D11_TEXTURE2D_DESC desc{
				.Width = static_cast<UINT>(meta.width),
				.Height = static_cast<UINT>(meta.height),
				.MipLevels = static_cast<UINT>(meta.mipLevels),
				.ArraySize = static_cast<UINT>(a_slices.size()),
				.Format = meta.format,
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

		// Upper cloud genera textures (R = cloud amount, G = shading; see HighClouds/CREDITS.md).
		// All 8 upper-genus cloud texture variants (4 genera x 2 variants), preloaded once into an 8-slice Texture2DArray
		// so per-weather texture transitions never hit disk or stall the render thread.
		constexpr std::array<const wchar_t*, 8> kUpperGeneraFiles{
			L"as_smooth.png", L"as_striated.png",
			L"ci_fibratus.png", L"ci_uncinus.png",
			L"cs_nebulosus.png", L"cs_fibratus.png",
			L"cc_grains.png", L"cc_undulatus.png"
		};
	}

	VolumetricClouds::~VolumetricClouds()
	{
		if (_upperGeneraThread.joinable())
			_upperGeneraThread.join();
	}

	void VolumetricClouds::StartUpperGeneraAsync(ID3D11Device* a_device)
	{
		if (!a_device || _highCloudsWidth == 0u)
			return;
		std::uint8_t expected = 0u;
		if (!_upperGeneraState.compare_exchange_strong(expected, 1u, std::memory_order_acq_rel))
			return;
		winrt::com_ptr<ID3D11Device> deviceRef;
		deviceRef.copy_from(a_device);
		const UINT expectedWidth = _highCloudsWidth;
		_upperGeneraThread = std::jthread([this, deviceRef = std::move(deviceRef), expectedWidth]() mutable {
			std::vector<DirectX::ScratchImage> slices(kUpperGeneraSlices);
			for (std::size_t i = 0; i < slices.size(); ++i) {
				if (!LoadCloudTexture(kUpperGeneraFiles[i], slices[i])) {
					L->warn("Sky & Atmosphere: missing high cloud genus texture slice {} (Data/Shaders/FO4/Atmosphere/HighClouds); only altocumulus is drawn.", i);
					_upperGeneraState.store(3u, std::memory_order_release);
					return;
				}
			}
			// ID3D11Device is free-threaded: build the immutable BC5 Texture2DArray & SRV off the render thread.
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			if (slices[0].GetMetadata().width != expectedWidth || !(srv = MakeCloudArray(deviceRef.get(), slices))) {
				L->warn("Sky & Atmosphere: the high cloud textures by genus are not {} square with mips; only altocumulus is drawn.", expectedWidth);
				_upperGeneraState.store(3u, std::memory_order_release);
				return;
			}
			_upperGeneraStaged = std::move(srv);
			_upperGeneraState.store(2u, std::memory_order_release);
			L->info("Sky & Atmosphere: asynchronously preloaded {} high cloud genus textures ({}x{})", kUpperGeneraSlices, expectedWidth, expectedWidth);
		});
	}

	bool VolumetricClouds::EnsureUpperGenera(ID3D11DeviceContext* a_context)
	{
		if (_upperGenera)
			return true;
		const std::uint8_t state = _upperGeneraState.load(std::memory_order_acquire);
		if (state == 2u) {
			_upperGenera = std::move(_upperGeneraStaged);
			if (_upperGeneraThread.joinable())
				_upperGeneraThread.join();
			return _upperGenera != nullptr;
		}
		if (state == 0u && a_context) {
			winrt::com_ptr<ID3D11Device> device;
			a_context->GetDevice(device.put());
			StartUpperGeneraAsync(device.get());
		}
		return false;
	}

	void VolumetricClouds::BindSheets(ID3D11DeviceContext* a_context, bool a_bind)
	{
		ID3D11ShaderResourceView* high = a_bind ? _highClouds.get() : nullptr;
		ID3D11ShaderResourceView* upper = a_bind ? _upperGenera.get() : nullptr;
		a_context->CSSetShaderResources(kHighCloudSlot, 1, &high);
		a_context->CSSetShaderResources(kUpperGeneraSlot, 1, &upper);
	}

	bool VolumetricClouds::LoadCloudVolumes(ID3D11DeviceContext* a_context)
	{
		if (_cloudVolumesLoadAttempted)
			return _cloudVolumesLoaded;
		_cloudVolumesLoadAttempted = true;
		_cloudVolumesLoaded = false;
		winrt::com_ptr<ID3D11Device> device;
		a_context->GetDevice(device.put());
		if (!device)
			return false;
		auto formation = LoadCloudDds(device.get(), L"cloud_formation.dds", "Atmosphere/CloudFormationVolume");
		auto shape128 = LoadCloudDds(device.get(), L"cloud_shape_128.dds", "Atmosphere/CloudShape128");
		auto detail32 = LoadCloudDds(device.get(), L"cloud_detail_32.dds", "Atmosphere/CloudDetail32");
		auto profile = LoadCloudDds(device.get(), L"cloud_profile.dds", "Atmosphere/CloudProfile");
		if (!formation || !shape128 || !detail32 || !profile) {
			L->warn("Sky & Atmosphere: volumetric cloud DX10 DDS textures missing under Data/Shaders/FO4/Atmosphere/CloudVolumes; low clouds stay off.");
			return false;
		}
		_cloudFormationSRV = std::move(formation);
		_cloudShape128SRV = std::move(shape128);
		_cloudDetail32SRV = std::move(detail32);
		_cloudProfileSRV = std::move(profile);
		_cloudVolumesLoaded = true;
		UpdateVramBytes();
		L->info("Sky & Atmosphere: volumetric cloud DX10 DDS textures loaded (cloud_formation 256x256x128 RG8, cloud_shape_128 128^3 RGBA8, cloud_detail_32 32^3 R8, cloud_profile 64x256 RGBA8)");
		return true;
	}

	void VolumetricClouds::BindCloudVolumes(ID3D11DeviceContext* a_context, bool a_bind)
	{
		ID3D11ShaderResourceView* srvs[4]{
			a_bind && _cloudVolumesLoaded ? _cloudFormationSRV.get() : nullptr,
			a_bind && _cloudVolumesLoaded ? _cloudShape128SRV.get() : nullptr,
			a_bind && _cloudVolumesLoaded ? _cloudDetail32SRV.get() : nullptr,
			a_bind && _cloudVolumesLoaded ? _cloudProfileSRV.get() : nullptr
		};
		a_context->CSSetShaderResources(kCloudFormationSlot, 4, srvs);
	}

	bool VolumetricClouds::LoadHighClouds(ID3D11Device* a_device)
	{
		// R = cloud amount, G = upper-sheet shading (see HighClouds/CREDITS.md for per-texture provenance).
		static constexpr std::array<const wchar_t*, kHighCloudSlices> kFiles{ L"ac_andes.png", L"ac_soft.png", L"ac_sheet.png", L"ac_thin.png" };
		std::vector<DirectX::ScratchImage> slices;
		for (const auto* file : kFiles) {
			DirectX::ScratchImage mips;
			if (!LoadCloudTexture(file, mips))
				return false;
			if (!slices.empty() && (mips.GetMetadata().width != slices[0].GetMetadata().width ||
									   mips.GetMetadata().height != slices[0].GetMetadata().height ||
									   mips.GetMetadata().format != slices[0].GetMetadata().format))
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
			.Format = meta.format,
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
		_weather = cs::render::CreateComputeTexture(kWeatherSize, kWeatherSize, DXGI_FORMAT_R8G8B8A8_UNORM, "Atmosphere/CloudWeatherMap");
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
		else
			StartUpperGeneraAsync(a_device);
		{
			const D3D11_TEXTURE2D_DESC cube{
				.Width = kCloudCubeSize,
				.Height = kCloudCubeSize,
				.MipLevels = 0,
				.ArraySize = 6,
				.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
				.SampleDesc = { 1, 0 },
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS,
				.CPUAccessFlags = 0,
				.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE | D3D11_RESOURCE_MISC_GENERATE_MIPS
			};
			D3D11_SHADER_RESOURCE_VIEW_DESC cubeSRV{ .Format = cube.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE };
			cubeSRV.TextureCube = { .MostDetailedMip = 0, .MipLevels = static_cast<UINT>(-1) };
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
			occlusion.MipLevels = 1;
			occlusion.Format = DXGI_FORMAT_R16_FLOAT;
			occlusion.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			occlusion.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
			D3D11_SHADER_RESOURCE_VIEW_DESC occlusionSRV{ .Format = occlusion.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE };
			occlusionSRV.TextureCube = { .MostDetailedMip = 0, .MipLevels = 1 };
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
		UpdateVramBytes();
		return true;
	}

	void VolumetricClouds::UpdateVramBytes() noexcept
	{
		std::uint64_t total = 0ull;
		if (_weather)
			total += static_cast<std::uint64_t>(kWeatherSize) * kWeatherSize * 4ull;
		if (_cloudCube)
			total += static_cast<std::uint64_t>(kCloudCubeSize) * kCloudCubeSize * 6ull * 8ull * 4ull / 3ull;
		if (_occlusionCube)
			total += static_cast<std::uint64_t>(kOcclusionCubeSize) * kOcclusionCubeSize * 6ull * 2ull;
		if (_cloud && _width > 0u && _height > 0u)
			total += static_cast<std::uint64_t>(_width) * _height * (8ull + 4ull);
		if (_history[0] && _historyWidth > 0u && _historyHeight > 0u)
			total += static_cast<std::uint64_t>(_historyWidth) * _historyHeight * 2ull * (8ull + 4ull);
		if (_lightningTrace)
			total += static_cast<std::uint64_t>(_width) * _height * 2ull + static_cast<std::uint64_t>(_historyWidth) * _historyHeight * 4ull;
		if (_cloudVolumesLoaded) {
			// cloud_formation (256x256x128 RG8=16 MiB) + cloud_shape_128 (128^3 RGBA8=8 MiB) + cloud_detail_32 (32 KiB) + profile (64 KiB).
			total += (256ull * 256ull * 128ull * 2ull) + (128ull * 128ull * 128ull * 4ull) + (32ull * 32ull * 32ull) + (64ull * 256ull * 4ull);
		}
		if (_highCloudsWidth > 0u) {
			// 4 + 8 BC5 slices (1 B/px * 4/3 mips) when preloaded.
			const std::uint64_t slices = _upperGenera ? (kHighCloudSlices + kUpperGeneraSlices) : kHighCloudSlices;
			total += slices * static_cast<std::uint64_t>(_highCloudsWidth) * _highCloudsWidth * 4ull / 3ull;
		}
		_allocatedVramBytes.store(total, std::memory_order_relaxed);
	}

	// Builds the middle/high sheet weather map once on the GPU.
	bool VolumetricClouds::Generate(ID3D11DeviceContext* a_context)
	{
		if (_generated)
			return true;
		cs::engine::ComputeOMScope scope(a_context, 0, 0, 1, 1);
		cs::render::annotation::ScopedEvent event("Atmosphere::CloudNoise");
		ID3D11Buffer* buffer = _noiseCB->CB();
		_noiseCB->Update(NoiseCB{ { static_cast<float>(kWeatherSize), 3.0f, 0.0f, 0.0f } });
		a_context->CSSetConstantBuffers(0, 1, &buffer);
		ID3D11UnorderedAccessView* uav = _weather->uav.get();
		a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		a_context->CSSetShader(_weatherCS.get(), nullptr, 0);
		a_context->Dispatch(Groups(kWeatherSize, 8), Groups(kWeatherSize, 8), 1);
		uav = nullptr;
		a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		buffer = nullptr;
		a_context->CSSetConstantBuffers(0, 1, &buffer);
		_generated = true;
		L->info("Sky & Atmosphere: cloud weather map built ({}^2)", kWeatherSize);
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
		folder /= std::format("CommonwealthShaders/captures/clouds/{}", _captureRequest);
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
		manifest << std::format("{{\"frames\": {}, \"history\": [{}, {}], \"trace\": [{}, {}], \"accumulation\": {:.4f}, \"capture\": [{}]}}\n", kCaptureFrames, _historyWidth, _historyHeight, _width, _height, _lastCB.options[1], frames);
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
		_lightningTrace.reset();
		_lightningHistory[0].reset();
		_lightningHistory[1].reset();
		_lightningHistoryValid = false;
		UpdateVramBytes();
		L->info("Sky & Atmosphere: volumetric clouds traced at {}x{}, accumulated at {}x{} for {}x{}", width, height, historyWidth, historyHeight, a_width, a_height);
		return _cloud && _depth && _history[0] && _history[1] && _historyDepth[0] && _historyDepth[1];
	}

	bool VolumetricClouds::EnsureLightningTargets()
	{
		if (!_width || !_height || !_historyWidth || !_historyHeight)
			return false;
		if (_lightningTrace && _lightningHistory[0] && _lightningHistory[1])
			return true;
		_lightningTrace = cs::render::CreateComputeTexture(_width, _height, DXGI_FORMAT_R16_FLOAT, "Atmosphere/CloudLightningTrace");
		for (int i = 0; i < 2; ++i)
			_lightningHistory[i] = cs::render::CreateComputeTexture(_historyWidth, _historyHeight, DXGI_FORMAT_R16_FLOAT, std::format("Atmosphere/CloudLightningHistory{}", i));
		_lightningHistoryValid = false;
		if (_lightningTrace && _lightningHistory[0] && _lightningHistory[1]) {
			UpdateVramBytes();
			L->info("Sky & Atmosphere: cloud lightning glow targets allocated ({}x{} trace, {}x{} history, R16F)", _width, _height, _historyWidth, _historyHeight);
			return true;
		}
		_lightningTrace.reset();
		_lightningHistory[0].reset();
		_lightningHistory[1].reset();
		return false;
	}

	bool VolumetricClouds::Trace(ID3D11DeviceContext* a_context, const CloudFrameInputs& a_inputs, const CloudAtmosphereViews& a_views, UINT a_width, UINT a_height)
	{
		_traced = false;
		_surfaceDepthFresh = false;
		_sheetSkyValid = false;
		if (!a_context || !_traceCS || !Generate(a_context) || !EnsureTargets(a_width, a_height, a_inputs.fullResolution) || !a_views.transmittance || !a_views.ambient)
			return false;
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
		// The sheets (W3.6): the altocumulus photographs and the other genera's textures beside them. A genus whose texture
		// is missing is not drawn.
		const bool sheets = _highClouds != nullptr;
		const bool generaLoaded = sheets && EnsureUpperGenera(a_context);
		const auto genus = [&](std::size_t a_index) { return (a_index == 0 ? sheets : generaLoaded) ? a_inputs.generaShare[a_index] : 0.0f; };
		const auto depth = [&](std::size_t a_index) { return a_inputs.generaDepth[a_index]; };
		const std::uint32_t upperMask =
			((a_inputs.generaTexture[0] != 0 ? 1u : 0u) << 0) |
			((a_inputs.generaTexture[1] != 0 ? 1u : 0u) << 1) |
			((a_inputs.generaTexture[2] != 0 ? 1u : 0u) << 2) |
			((a_inputs.generaTexture[3] != 0 ? 1u : 0u) << 3);
		const bool volumesLoaded = LoadCloudVolumes(a_context);
		const bool lightningActive = a_inputs.lightningEnabled && a_inputs.lightningActive && EnsureLightningTargets();
		_lightningActiveThisFrame = lightningActive;
		if (!lightningActive) {
			_lightningHistoryValid = false;
		} else if (a_inputs.lightningStrikeId != _lastLightningStrikeId) {
			// New strike position: bypass temporal lightning history on frame 1 so the flash reaches 100% brightness immediately.
			_lightningHistoryValid = false;
			_lastLightningStrikeId = a_inputs.lightningStrikeId;
		}
		// Phase P5-A (C-4): Conservative SharedHiZMax occlusion culling for CS_CloudTrace (skip rays fully behind buildings/terrain).
		ID3D11ShaderResourceView* cloudHiZ = nullptr;
		float hizMipEncoded = -1.0f;
		float hizActivePacked = 0.0f;
		if (a_inputs.debugView == 0.0f && !_capturing && a_inputs.capture == 0u) {
			const auto hizInfo = cs::render::SharedHiZ::GetInfo();
			const std::uint32_t curFrame = cs::engine::GetFrameCount();
			if (hizInfo.maxBuiltFrame == curFrame && hizInfo.activeWidth == a_width && hizInfo.activeHeight == a_height &&
				hizInfo.maxMip0Width > 0u && hizInfo.maxMip0Height > 0u) {
				if (auto* maxSrv = cs::render::SharedHiZ::GetCurrentMaxDepthSRV()) {
					const std::uint32_t hizMip = a_inputs.fullResolution ? 0u : 1u;
					const std::uint32_t mipW = (std::max)(hizInfo.maxMip0Width >> hizMip, 1u);
					const std::uint32_t mipH = (std::max)(hizInfo.maxMip0Height >> hizMip, 1u);
					const std::uint32_t activeMipW = (std::min)((a_width + ((2u << hizMip) - 1u)) >> (hizMip + 1u), mipW);
					const std::uint32_t activeMipH = (std::min)((a_height + ((2u << hizMip) - 1u)) >> (hizMip + 1u), mipH);
					if (activeMipW > 0u && activeMipH > 0u) {
						cloudHiZ = maxSrv;
						hizMipEncoded = static_cast<float>(hizMip);
						hizActivePacked = std::bit_cast<float>((activeMipW & 0xFFFFu) | ((activeMipH & 0xFFFFu) << 16u));
					}
				}
			}
		}

		const TraceCB data{
			.viewport = { static_cast<float>(_width), static_cast<float>(_height), static_cast<float>(_historyWidth), static_cast<float>(_historyHeight) },
			.shell = { a_inputs.bottom, a_inputs.top, a_inputs.planetRadius, a_inputs.maxDistance },
			.weather = { a_inputs.coverage, a_inputs.type, a_inputs.extinction, 32.0f },
			.wind = { a_inputs.windX, a_inputs.windY, a_inputs.volumePosX, a_inputs.volumePosY },
			.volume = { volumesLoaded ? a_inputs.volumeDensity : 0.0f, a_inputs.volumeScale, a_inputs.volumeEvolutionZ, a_inputs.volumeVerticalUV },
			.volumeShape = { a_inputs.volumeErosion, a_inputs.volumeWisps, a_inputs.volumeFloorVariation, a_inputs.volumeMacroVariation },
			.march = { a_inputs.steps, a_inputs.lightSamples, a_inputs.lightStep, a_inputs.multipleScattering },
			.camera = { a_inputs.cameraX, a_inputs.cameraY, a_inputs.cameraZ, a_inputs.opacity },
			.phase = { a_inputs.phase[0], a_inputs.phase[1], a_inputs.phase[2], a_inputs.phase[3] },
			.lighting = { a_inputs.ambient, a_inputs.baseLight, a_inputs.skyDirection, a_inputs.noiseBlur },
			.shade = { a_inputs.groundBounce, a_inputs.ambientAO, a_inputs.deepTint, a_inputs.lightErosion },
			.temporal = { offset[0], offset[1], _historyValid ? 1.0f : 0.0f, (lightningActive && _lightningHistoryValid) ? 1.0f : 0.0f },
			.shadowMap = {},
			.options = { static_cast<float>(a_inputs.frame % 1024), a_inputs.accumulation, a_inputs.beamShare, a_inputs.lowSunShadows ? 1.0f : 0.0f },
			.sheets = { a_inputs.midTexture, a_inputs.highShading, sheets ? 1.0f : 0.0f, a_inputs.debugView },
			.middleGenera = { genus(0), depth(0), genus(1), depth(1) },
			.highGenera = { genus(2), depth(2), genus(3), depth(3) },
			.upperGenera = { genus(4), depth(4), static_cast<float>(upperMask), hizMipEncoded },
			.iceGenera = { a_inputs.generaPristine[2], a_inputs.generaPristine[3], a_inputs.generaPristine[4], hizActivePacked },
			.particulateTint = { a_inputs.particulateTint[0], a_inputs.particulateTint[1], a_inputs.particulateTint[2], 1.0f }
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
		{
			cs::render::annotation::ScopedEvent event("Atmosphere::CloudTrace");
			ID3D11ShaderResourceView* weather = _weather->srv.get();
			a_context->CSSetShaderResources(0, 1, &weather);
			ID3D11ShaderResourceView* high = _highClouds.get();
			a_context->CSSetShaderResources(kHighCloudSlot, 1, &high);
			ID3D11ShaderResourceView* upper = _upperGenera.get();
			a_context->CSSetShaderResources(kUpperGeneraSlot, 1, &upper);
			ID3D11ShaderResourceView* blueNoise = _blueNoise.get();
			a_context->CSSetShaderResources(kBlueNoiseSlot, 1, &blueNoise);
			a_context->CSSetShaderResources(16, 1, &cloudHiZ);
			BindCloudVolumes(a_context, true);
			ID3D11ShaderResourceView* sky[4]{ a_views.transmittance, a_views.skyView, a_views.aerial, a_views.ambient };
			a_context->CSSetShaderResources(kSkySlot, 4, sky);
			ID3D11ShaderResourceView* fog[2]{ a_views.froxel, a_views.skyFog };
			a_context->CSSetShaderResources(kFroxelSlot, 2, fog);
			ID3D11ShaderResourceView* shafts[2]{ a_views.farFog, a_views.skyShadow };
			a_context->CSSetShaderResources(kShaftsSlot, 2, shafts);
			ID3D11UnorderedAccessView* uavs[5]{ _cloud->uav.get(), _depth->uav.get(), nullptr, nullptr, lightningActive ? _lightningTrace->uav.get() : nullptr };
			a_context->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
			a_context->CSSetShader(_traceCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(_width, 8), Groups(_height, 8), 1);
			ID3D11UnorderedAccessView* noUAVs[5]{};
			a_context->CSSetUnorderedAccessViews(0, 5, noUAVs, nullptr);
			// The sheets in the sky ambient's directions, with the trace's resources: the next frame's ambient.
			if (data.sheets[2] > 0.5f && _sheetSkyCS && _sheetSky) {
				ID3D11UnorderedAccessView* sheetSky = _sheetSky->uav.get();
				a_context->CSSetUnorderedAccessViews(kSheetSkySlot, 1, &sheetSky, nullptr);
				a_context->CSSetShader(_sheetSkyCS.get(), nullptr, 0);
				a_context->Dispatch(1, 1, 1);
				sheetSky = nullptr;
				a_context->CSSetUnorderedAccessViews(kSheetSkySlot, 1, &sheetSky, nullptr);
				_sheetSkyValid = true;
			}
			ID3D11ShaderResourceView* noSRVs[4]{};
			a_context->CSSetShaderResources(0, 1, noSRVs);
			a_context->CSSetShaderResources(kSkySlot, 4, noSRVs);
			a_context->CSSetShaderResources(kFroxelSlot, 2, noSRVs);
			a_context->CSSetShaderResources(kShaftsSlot, 2, noSRVs);
			a_context->CSSetShaderResources(kHighCloudSlot, 1, noSRVs);
			a_context->CSSetShaderResources(kUpperGeneraSlot, 1, noSRVs);
			a_context->CSSetShaderResources(kBlueNoiseSlot, 1, noSRVs);
			a_context->CSSetShaderResources(16, 1, noSRVs);
			BindCloudVolumes(a_context, false);
		}
		{
			cs::render::annotation::ScopedEvent event("Atmosphere::CloudReproject");
			const UINT previous = _historyIndex, current = _historyIndex ^ 1u;
			ID3D11ShaderResourceView* srvs[4]{ _cloud->srv.get(), _depth->srv.get(), _history[previous]->srv.get(), _historyDepth[previous]->srv.get() };
			a_context->CSSetShaderResources(5, 4, srvs);
			if (lightningActive) {
				ID3D11ShaderResourceView* lightningSrvs[2]{ _lightningTrace->srv.get(), _lightningHistory[previous]->srv.get() };
				a_context->CSSetShaderResources(14, 2, lightningSrvs);
			}
			ID3D11UnorderedAccessView* uavs[5]{ _history[current]->uav.get(), _historyDepth[current]->uav.get(), nullptr, nullptr,
				lightningActive ? _lightningHistory[current]->uav.get() : nullptr };
			a_context->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
			a_context->CSSetShader(_reprojectCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(_historyWidth, 8), Groups(_historyHeight, 8), 1);
			ID3D11UnorderedAccessView* noUAVs[5]{};
			a_context->CSSetUnorderedAccessViews(0, 5, noUAVs, nullptr);
			ID3D11ShaderResourceView* noSRVs[4]{};
			a_context->CSSetShaderResources(5, 4, noSRVs);
			if (lightningActive) {
				ID3D11ShaderResourceView* noLightning[2]{};
				a_context->CSSetShaderResources(14, 2, noLightning);
				_lightningHistoryValid = true;
			}
			_historyIndex = current;
			_historyValid = true;
		}
		Capture(a_context, a_inputs.capture);
		if (!_occlusionReady || (_temporalFrame & 3u) == 0) {
			// The layer's occlusion in Cloud Shadows' lookup, every fourth frame (the clouds drift slowly).
			cs::render::annotation::ScopedEvent event("Atmosphere::CloudOcclusion");
			ID3D11ShaderResourceView* weather = _weather->srv.get();
			a_context->CSSetShaderResources(0, 1, &weather);
			BindSheets(a_context, true);
			BindCloudVolumes(a_context, true);
			ID3D11UnorderedAccessView* uavs[4]{ nullptr, nullptr, nullptr, _occlusionCubeUAV.get() };
			a_context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
			a_context->CSSetShader(_shadowCubeCS.get(), nullptr, 0);
			a_context->Dispatch(Groups(kOcclusionCubeSize, 8), Groups(kOcclusionCubeSize, 8), 6);
			ID3D11UnorderedAccessView* noUAVs[4]{};
			a_context->CSSetUnorderedAccessViews(0, 4, noUAVs, nullptr);
			ID3D11ShaderResourceView* noSRV = nullptr;
			a_context->CSSetShaderResources(0, 1, &noSRV);
			BindSheets(a_context, false);
			BindCloudVolumes(a_context, false);
			_occlusionReady = true;
		}
		{
			// The off-screen views' clouds (SkyReflectionCube and planar WaterUpdate reflections): fill all 6 faces
			// immediately on the first frame after startup or Invalidate() so reflections never miss clouds for 6 frames,
			// then refresh one rolling face per frame thereafter.
			cs::render::annotation::ScopedEvent event("Atmosphere::CloudCube");
			const bool fillAll = _cloudCubeFaces < 6 || lightningActive || _cloudCubeHadLightning;
			_cloudCubeHadLightning = lightningActive;
			const UINT firstFace = fillAll ? 0u : (_temporalFrame % 6u);
			const UINT faceCount = fillAll ? 6u : 1u;
			ID3D11ShaderResourceView* weather = _weather->srv.get();
			a_context->CSSetShaderResources(0, 1, &weather);
			ID3D11ShaderResourceView* high = _highClouds.get();
			a_context->CSSetShaderResources(kHighCloudSlot, 1, &high);
			ID3D11ShaderResourceView* upper = _upperGenera.get();
			a_context->CSSetShaderResources(kUpperGeneraSlot, 1, &upper);
			BindCloudVolumes(a_context, true);
			ID3D11ShaderResourceView* sky[4]{ a_views.transmittance, a_views.skyView, a_views.aerial, a_views.ambient };
			a_context->CSSetShaderResources(kSkySlot, 4, sky);
			ID3D11ShaderResourceView* fog[2]{ a_views.froxel, a_views.skyFog };
			a_context->CSSetShaderResources(kFroxelSlot, 2, fog);
			ID3D11UnorderedAccessView* uavs[6]{ nullptr, nullptr, nullptr, nullptr, nullptr, _cloudCubeUAV.get() };
			a_context->CSSetUnorderedAccessViews(0, 6, uavs, nullptr);
			a_context->CSSetShader(_cloudCubeCS.get(), nullptr, 0);
			TraceCB cube = data;
			for (UINT i = 0; i < faceCount; ++i) {
				cube.shadowMap[3] = static_cast<float>((firstFace + i) % 6u);
				_traceCB->Update(cube);
				a_context->Dispatch(Groups(kCloudCubeSize, 8), Groups(kCloudCubeSize, 8), 1);
			}
			ID3D11UnorderedAccessView* noUAVs[6]{};
			a_context->CSSetUnorderedAccessViews(0, 6, noUAVs, nullptr);
			ID3D11ShaderResourceView* noSRVs[4]{};
			a_context->CSSetShaderResources(0, 1, noSRVs);
			a_context->CSSetShaderResources(kSkySlot, 4, noSRVs);
			a_context->CSSetShaderResources(kFroxelSlot, 2, noSRVs);
			a_context->CSSetShaderResources(kHighCloudSlot, 1, noSRVs);
			a_context->CSSetShaderResources(kUpperGeneraSlot, 1, noSRVs);
			BindCloudVolumes(a_context, false);
			a_context->GenerateMips(_cloudCubeSRV.get());
			_traceCB->Update(data);
			_cloudCubeFaces = 6;
		}
		ID3D11SamplerState* noSampler = nullptr;
		a_context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &noSampler);
		buffer = nullptr;
		a_context->CSSetConstantBuffers(0, 1, &buffer);
		_traced = true;
		return true;
	}

	bool VolumetricClouds::RenderBeerShadowMap(ID3D11DeviceContext* a_context, const CloudFrameInputs& a_inputs, ID3D11Buffer* a_bsmCB, ID3D11UnorderedAccessView* a_uav, UINT a_size)
	{
		if (!a_context || !_beerShadowMapCS || !a_bsmCB || !a_uav || !a_size || !Generate(a_context))
			return false;
		const bool sheets = _highClouds != nullptr;
		const bool generaLoaded = sheets && EnsureUpperGenera(a_context);
		const auto genus = [&](std::size_t a_index) { return (a_index == 0 ? sheets : generaLoaded) ? a_inputs.generaShare[a_index] : 0.0f; };
		const auto depth = [&](std::size_t a_index) { return a_inputs.generaDepth[a_index]; };
		const std::uint32_t upperMask =
			((a_inputs.generaTexture[0] != 0 ? 1u : 0u) << 0) |
			((a_inputs.generaTexture[1] != 0 ? 1u : 0u) << 1) |
			((a_inputs.generaTexture[2] != 0 ? 1u : 0u) << 2) |
			((a_inputs.generaTexture[3] != 0 ? 1u : 0u) << 3);
		const bool volumesLoaded = LoadCloudVolumes(a_context);
		const TraceCB data{
			.viewport = { static_cast<float>(a_size), static_cast<float>(a_size), static_cast<float>(a_size), static_cast<float>(a_size) },
			.shell = { a_inputs.bottom, a_inputs.top, a_inputs.planetRadius, a_inputs.maxDistance },
			.weather = { a_inputs.coverage, a_inputs.type, a_inputs.extinction, 32.0f },
			.wind = { a_inputs.windX, a_inputs.windY, a_inputs.volumePosX, a_inputs.volumePosY },
			.volume = { volumesLoaded ? a_inputs.volumeDensity : 0.0f, a_inputs.volumeScale, a_inputs.volumeEvolutionZ, a_inputs.volumeVerticalUV },
			.volumeShape = { a_inputs.volumeErosion, a_inputs.volumeWisps, a_inputs.volumeFloorVariation, a_inputs.volumeMacroVariation },
			.march = { a_inputs.steps, a_inputs.lightSamples, a_inputs.lightStep, a_inputs.multipleScattering },
			.camera = { a_inputs.cameraX, a_inputs.cameraY, a_inputs.cameraZ, a_inputs.opacity },
			.phase = { a_inputs.phase[0], a_inputs.phase[1], a_inputs.phase[2], a_inputs.phase[3] },
			.lighting = { a_inputs.ambient, a_inputs.baseLight, a_inputs.skyDirection, a_inputs.noiseBlur },
			.shade = { a_inputs.groundBounce, a_inputs.ambientAO, a_inputs.deepTint, a_inputs.lightErosion },
			.temporal = {},
			.shadowMap = {},
			.options = { static_cast<float>(a_inputs.frame % 1024), a_inputs.accumulation, a_inputs.beamShare, a_inputs.lowSunShadows ? 1.0f : 0.0f },
			.sheets = { a_inputs.midTexture, a_inputs.highShading, sheets ? 1.0f : 0.0f, 0.0f },
			.middleGenera = { genus(0), depth(0), genus(1), depth(1) },
			.highGenera = { genus(2), depth(2), genus(3), depth(3) },
			.upperGenera = { genus(4), depth(4), static_cast<float>(upperMask), 0.0f },
			.iceGenera = { a_inputs.generaPristine[2], a_inputs.generaPristine[3], a_inputs.generaPristine[4], 0.0f }
		};
		_traceCB->Update(data);
		cs::engine::ComputeOMScope scope(a_context, 2, 1, 3, 2);
		cs::render::ScopedComputeSharedDataBinding substrate(a_context);
		cs::render::annotation::ScopedEvent event("Atmosphere::BeerShadowMap");
		ID3D11Buffer* cbs[2]{ _traceCB->CB(), a_bsmCB };
		a_context->CSSetConstantBuffers(0, 2, cbs);
		ID3D11SamplerState* wrap = _wrapSampler.get();
		ID3D11SamplerState* clamp = cs::render::GetLinearClampSampler();
		a_context->CSSetSamplers(0, 1, &wrap);
		a_context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &clamp);
		ID3D11ShaderResourceView* weather = _weather->srv.get();
		a_context->CSSetShaderResources(0, 1, &weather);
		BindSheets(a_context, true);
		BindCloudVolumes(a_context, true);
		ID3D11UnorderedAccessView* uavs[3]{ nullptr, nullptr, a_uav };
		a_context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
		a_context->CSSetShader(_beerShadowMapCS.get(), nullptr, 0);
		a_context->Dispatch(Groups(a_size, 8), Groups(a_size, 8), 1);
		ID3D11UnorderedAccessView* noUAVs[3]{};
		a_context->CSSetUnorderedAccessViews(0, 3, noUAVs, nullptr);
		ID3D11ShaderResourceView* noSRV = nullptr;
		a_context->CSSetShaderResources(0, 1, &noSRV);
		BindSheets(a_context, false);
		BindCloudVolumes(a_context, false);
		ID3D11SamplerState* noSampler = nullptr;
		a_context->CSSetSamplers(cs::render::kLinearClampSamplerSlot.first, 1, &noSampler);
		ID3D11Buffer* noCBs[2]{};
		a_context->CSSetConstantBuffers(0, 2, noCBs);
		return true;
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
		const auto render = cs::render::GetRenderResolution().render;
		const UINT vpW = render.width > 0u ? (std::min)(render.width, desc.Width) : desc.Width;
		const UINT vpH = render.height > 0u ? (std::min)(render.height, desc.Height) : desc.Height;
		cs::render::annotation::ScopedEvent event("Atmosphere::CloudComposite");
		const cs::render::FullscreenPass::Scope pass(_pass, a_context, target, vpW, vpH);
		if (!pass.IsActive())
			return;
		constexpr float kBlendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
		a_context->OMSetBlendState(_blend.get(), kBlendFactor, 0xFFFFFFFFu);
		// The camera's matrices and the atmosphere's rows (Atmosphere/CloudHistory.hlsli).
		cs::render::BindSharedData(a_context, cs::engine::ShaderStage::kPixel);
		// Without this frame's copy the surfaces' depth is the depth as drawn: the moon's disc stays uncovered.
		ID3D11ShaderResourceView* surfaces = _surfaceDepthFresh && _surfaceDepthSRV ? _surfaceDepthSRV.get() : depth;
		ID3D11ShaderResourceView* lightning = _lightningActiveThisFrame && _lightningHistory[_historyIndex] ? _lightningHistory[_historyIndex]->srv.get() : nullptr;
		ID3D11ShaderResourceView* srvs[4]{ _history[_historyIndex]->srv.get(), depth, surfaces, lightning };
		a_context->PSSetShaderResources(0, 4, srvs);
		ID3D11SamplerState* sampler = cs::render::GetLinearClampSampler();
		a_context->PSSetSamplers(0, 1, &sampler);
		pass.Draw(_compositePS.get());
	}
}
