#include "ScreenSpaceReflections.h"

#include "Log.h"
#include "LogThrottle.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "Render/Annotation.h"
#include "Render/CanonicalDepth.h"
#include "Render/ComputePasses.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/FrameProfiler.h"
#include "Render/FrameState.h"
#include "Render/RenderExtents.h"
#include "Render/RenderHooks.h"
#include "Render/RendererContext.h"
#include "Render/Scene/SharedHiZ.h"
#include "Render/ShaderInjection.h"
#include "Render/SharedData.h"
#include "Render/SharedDataLayout.h"
#include "Render/SubstrateSlots.h"
#include "Telemetry/Telemetry.h"
#include "Utils/CSUtil.h"

#include <RE/T/TES.h>
#include <RE/T/TESObjectCELL.h>

#include <DirectXTex.h>
#include <algorithm>
#include <array>
#include <format>
#include <stdexcept>

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.screenspacereflections");

		using RT = RE::BSGraphics::RenderTargetID;
		using cs::render::ComputePasses;
		using cs::render::CreateComputeTexture;

		constexpr const wchar_t* kHiZBuildPath = L"Data\\Shaders\\FO4\\ScreenSpaceReflections\\HiZBuildCS.hlsl";
		constexpr const wchar_t* kColorPyramidPath = L"Data\\Shaders\\FO4\\ScreenSpaceReflections\\SceneColorPyramidCS.hlsl";
		constexpr const wchar_t* kTracePath = L"Data\\Shaders\\FO4\\ScreenSpaceReflections\\TraceCS.hlsl";
		constexpr const wchar_t* kTemporalPath = L"Data\\Shaders\\FO4\\ScreenSpaceReflections\\TemporalResolveCS.hlsl";
		constexpr const wchar_t* kSpatialPath = L"Data\\Shaders\\FO4\\ScreenSpaceReflections\\SpatialDenoiseCS.hlsl";
		constexpr const wchar_t* kWaterTracePath = L"Data\\Shaders\\FO4\\ScreenSpaceReflections\\WaterTraceCS.hlsl";
		constexpr const wchar_t* kDebugPath = L"Data\\Shaders\\FO4\\ScreenSpaceReflections\\DebugCS.hlsl";
		constexpr const wchar_t* kSTBNNoisePath = L"Data\\Shaders\\ScreenSpaceGI\\fast_2uges.dds";

		// Creation Engine scale: 70 game units == 1.0 meter.
		constexpr float kUnitsToMeters = 1.0f / 70.0f;

		UINT AlignUp(UINT a_value, UINT a_align) noexcept
		{
			return (a_value + a_align - 1u) & ~(a_align - 1u);
		}

		winrt::com_ptr<ID3D11ComputeShader> CompileEntry(
			std::string_view a_name,
			const wchar_t* a_path,
			const char* a_entry,
			std::string* a_error)
		{
			auto shader = cs::util::CompileShaderAs<ID3D11ComputeShader>(a_path, {}, a_entry);
			if (shader) {
				cs::render::annotation::SetName(shader.get(), a_name);
			} else if (a_error && a_error->empty()) {
				*a_error = std::format("failed to compile {} ({})", a_name, a_entry);
			}
			return shader;
		}

		void TransposeMatrix(DirectX::XMFLOAT4X4& a_dest, const DirectX::XMFLOAT4X4& a_src) noexcept
		{
			DirectX::XMStoreFloat4x4(&a_dest, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&a_src)));
		}

		void CreateMipChain(
			ID3D11Device* a_device,
			UINT a_width,
			UINT a_height,
			DXGI_FORMAT a_format,
			UINT a_mipCount,
			std::string_view a_name,
			std::unique_ptr<cs::buffer::Texture2D>& a_texOut,
			std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, ssr::kHiZMipCount>& a_uavsOut)
		{
			a_uavsOut = {};
			a_texOut = CreateComputeTexture(a_width, a_height, a_format, a_name, a_mipCount);
			for (UINT mip = 0; mip < a_mipCount; ++mip) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
				uavDesc.Format = a_format;
				uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				uavDesc.Texture2D.MipSlice = mip;
				DX::ThrowIfFailed(a_device->CreateUnorderedAccessView(
					a_texOut->resource.get(), &uavDesc, a_uavsOut[mip].put()));
				cs::render::annotation::SetName(
					a_uavsOut[mip].get(), std::format("{}[{}].UAV", a_name, mip));
			}
		}

		struct AutoRegister
		{
			AutoRegister() { cs::FeatureManager::Get().Register(ScreenSpaceReflections::GetSingleton()); }
		} autoRegister;
	}

	ScreenSpaceReflections* ScreenSpaceReflections::GetSingleton()
	{
		static ScreenSpaceReflections instance;
		return &instance;
	}

	bool ScreenSpaceReflections::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	void ScreenSpaceReflections::OnEnabledChanged(bool) noexcept
	{
		InvalidateHistory();
	}

	void ScreenSpaceReflections::InvalidateHistory() noexcept
	{
		_prevSceneValid = false;
		_historyValid = false;
		_waterHistoryValid = false;
		_resetCount.fetch_add(1, std::memory_order_relaxed);
	}

	void ScreenSpaceReflections::Load()
	{
		if (!cs::engine::RegisterFeatureShaderBindings(*this)) {
			FailLoad("Failed to register ScreenSpaceReflections shader bindings.");
			return;
		}

		if (!cs::engine::RegisterPostDeferredPrePass(
				*this, [this] {
					const bool csOwnsDeferredSSR =
						_externalRtOverride.load(std::memory_order_acquire) ||
						(IsEnabled() && IsInjectionOperational() && _shadersReady.load(std::memory_order_acquire) && _noise && _constants);
					cs::engine::SetVanillaDeferredSSLRSuppressed(csOwnsDeferredSSR);
				},
				cs::engine::HookPriority::Early) ||
			!cs::engine::RegisterPreDeferredComposite(*this, [this] { OnPreDeferredComposite(); }, cs::engine::HookPriority::Default) || !cs::engine::RegisterPostForwardSky(*this, [this] { OnPostForwardSky(); }, cs::engine::HookPriority::Late) || !cs::engine::RegisterPreImagespace(*this, [this] { OnPreImagespace(); }, cs::engine::HookPriority::Default)) {
			FailLoad("Failed to register ScreenSpaceReflections render hooks.");
			return;
		}

		_registrationsReady.store(true, std::memory_order_release);
		L->info("Registered ScreenSpaceReflections hooks (t{} deferred, t{} water).",
			cs::render::kScreenSpaceReflectionsDeferredSlot.first,
			cs::render::kScreenSpaceReflectionsWaterSlot.first);
	}

	void ScreenSpaceReflections::CollectStartupShaders(std::vector<util::PrewarmShaderSpec>& a_out) const
	{
		if (!_registrationsReady.load(std::memory_order_acquire))
			return;
		a_out.push_back({ kTracePath, {}, "cs_5_0", "main", true });
		a_out.push_back({ kWaterTracePath, {}, "cs_5_0", "CS_WaterTrace", true });
		a_out.push_back({ kWaterTracePath, {}, "cs_5_0", "CS_WaterDenoise" });
		a_out.push_back({ kTemporalPath, {}, "cs_5_0", "main" });
		a_out.push_back({ kSpatialPath, {}, "cs_5_0", "main" });
		a_out.push_back({ kSpatialPath, {}, "cs_5_0", "CS_Step1LDS" });
		a_out.push_back({ kHiZBuildPath, {}, "cs_5_0", "CS_HiZBuild03" });
		a_out.push_back({ kHiZBuildPath, {}, "cs_5_0", "CS_HiZBuild46" });
		a_out.push_back({ kColorPyramidPath, {}, "cs_5_0", "CS_ColorMip03" });
		a_out.push_back({ kColorPyramidPath, {}, "cs_5_0", "CS_ColorMip45" });
		a_out.push_back({ kDebugPath, {}, "cs_5_0", "main" });
	}

	bool ScreenSpaceReflections::CompileShaders(Shaders& a_out, std::string* a_error) const
	{
		Shaders compiled;
		compiled.hizBuild03 = CompileEntry("SSR/HiZBuild03.CS", kHiZBuildPath, "CS_HiZBuild03", a_error);
		compiled.hizBuild46 = CompileEntry("SSR/HiZBuild46.CS", kHiZBuildPath, "CS_HiZBuild46", a_error);
		compiled.colorMip03 = CompileEntry("SSR/ColorMip03.CS", kColorPyramidPath, "CS_ColorMip03", a_error);
		compiled.colorMip45 = CompileEntry("SSR/ColorMip45.CS", kColorPyramidPath, "CS_ColorMip45", a_error);
		compiled.traceDeferred = CompileEntry("SSR/TraceDeferred.CS", kTracePath, "main", a_error);
		compiled.temporalResolve = CompileEntry("SSR/TemporalResolve.CS", kTemporalPath, "main", a_error);
		compiled.spatialDenoise = CompileEntry("SSR/SpatialDenoise.CS", kSpatialPath, "main", a_error);
		compiled.spatialDenoiseStep1 = CompileEntry("SSR/SpatialDenoiseStep1.CS", kSpatialPath, "CS_Step1LDS", a_error);
		compiled.waterTrace = CompileEntry("SSR/WaterTrace.CS", kWaterTracePath, "CS_WaterTrace", a_error);
		compiled.waterDenoise = CompileEntry("SSR/WaterDenoise.CS", kWaterTracePath, "CS_WaterDenoise", a_error);
		compiled.debugView = CompileEntry("SSR/DebugView.CS", kDebugPath, "main", a_error);

		const bool ok = compiled.hizBuild03 && compiled.hizBuild46 &&
		                compiled.colorMip03 && compiled.colorMip45 &&
		                compiled.traceDeferred && compiled.temporalResolve &&
		                compiled.spatialDenoise && compiled.spatialDenoiseStep1 && compiled.waterTrace &&
		                compiled.waterDenoise && compiled.debugView;
		if (ok) {
			a_out = std::move(compiled);
		}
		return ok;
	}

	bool ScreenSpaceReflections::ReloadShaders(std::string& a_error)
	{
		Shaders reloaded;
		if (!CompileShaders(reloaded, &a_error)) {
			if (a_error.empty())
				a_error = "One or more ScreenSpaceReflections compute shaders failed to compile.";
			return false;
		}
		_shaders = std::move(reloaded);
		_shadersReady.store(true, std::memory_order_release);
		InvalidateHistory();
		L->info("Reloaded ScreenSpaceReflections compute shaders.");
		return true;
	}

	void ScreenSpaceReflections::OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device)
	{
		if (!_registrationsReady.load(std::memory_order_acquire) || !a_device)
			return;
		try {
			_constants = std::make_unique<cs::buffer::ConstantBuffer>(
				cs::buffer::ConstantBufferDesc<ssr::Constants>());
			_constants->SetName("SSR/Constants.Buffer");

			DirectX::ScratchImage image;
			DX::ThrowIfFailed(DirectX::LoadFromDDSFile(
				kSTBNNoisePath, DirectX::DDS_FLAGS_NONE, nullptr, image));
			DX::ThrowIfFailed(DirectX::CreateShaderResourceView(
				a_device, image.GetImages(), image.GetImageCount(), image.GetMetadata(), _noise.put()));
			cs::render::annotation::SetName(_noise.get(), "SSR/STBNNoise.SRV");

			std::string error;
			const bool shadersOk = CompileShaders(_shaders, &error);
			_shadersReady.store(shadersOk, std::memory_order_release);
			if (!shadersOk) {
				_failed.store(true, std::memory_order_release);
				L->error("ScreenSpaceReflections shader compilation failed: {}", error);
				return;
			}
			// Defer target allocation to the first active render frame so active render resolution (DLSS/DR)
			// is known and DXR RT Reflections override pays 0 MiB VRAM.
		} catch (const std::exception& e) {
			_failed.store(true, std::memory_order_release);
			L->error("ScreenSpaceReflections initialization failed: {}", e.what());
		}
	}

	void ScreenSpaceReflections::ReleaseLocalHiZ() noexcept
	{
		_hizDepth.uavs = {};
		_hizDepth.texture.reset();
		_hizDepth.mipCount = 0;
		_hizMip3Staging.reset();
	}

	bool ScreenSpaceReflections::EnsureLocalHiZ()
	{
		auto* device = cs::engine::GetDevice();
		if (!device || !_hizAllocWidth || !_hizAllocHeight)
			return false;
		if (_hizDepth.texture && _hizMip3Staging &&
			_hizDepth.texture->desc.Width == _hizAllocWidth &&
			_hizDepth.texture->desc.Height == _hizAllocHeight) {
			return true;
		}
		CreateMipChain(device, _hizAllocWidth, _hizAllocHeight, DXGI_FORMAT_R32_FLOAT, ssr::kHiZMipCount,
			"SSR/HiZDepth", _hizDepth.texture, _hizDepth.uavs);
		_hizDepth.mipCount = ssr::kHiZMipCount;
		_hizMip3Staging = CreateComputeTexture(_hizAllocWidth >> 3u, _hizAllocHeight >> 3u, DXGI_FORMAT_R32_FLOAT, "SSR/HiZMip3Staging");
		UpdateVramBytes();
		return true;
	}

	void ScreenSpaceReflections::UpdateVramBytes() noexcept
	{
		auto texBytes = [](const Texture& a_tex) noexcept -> std::uint64_t {
			if (!a_tex || !a_tex->resource)
				return 0ull;
			std::uint64_t bpp = 4ull;
			switch (a_tex->desc.Format) {
			case DXGI_FORMAT_R16_FLOAT:
				bpp = 2ull;
				break;
			case DXGI_FORMAT_R16G16B16A16_FLOAT:
				bpp = 8ull;
				break;
			default:
				bpp = 4ull;
				break;
			}
			const std::uint64_t base = static_cast<std::uint64_t>(a_tex->desc.Width) * static_cast<std::uint64_t>(a_tex->desc.Height) * bpp;
			return (a_tex->desc.MipLevels > 1u) ? (base * 4ull / 3ull) : base;
		};
		const std::uint64_t total =
			texBytes(_hizDepth.texture) + texBytes(_hizMip3Staging) +
			texBytes(_prevSceneColor.texture) + texBytes(_prevColorMip3Staging) + texBytes(_prevLinearDepth) +
			texBytes(_traceRaw) + texBytes(_hitData) +
			texBytes(_temporalHistory[0]) + texBytes(_temporalHistory[1]) +
			texBytes(_temporalMeta[0]) + texBytes(_temporalMeta[1]) +
			texBytes(_spatialTemp) + texBytes(_deferredOut) +
			texBytes(_waterRaw) + texBytes(_waterHistory[0]) + texBytes(_waterHistory[1]) +
			texBytes(_debugOut);
		_allocatedVramBytes.store(total, std::memory_order_relaxed);
	}

	void ScreenSpaceReflections::ReleaseDeferredTargets() noexcept
	{
		_resourcesReady.store(false, std::memory_order_release);
		_prevSceneColor.uavs = {};
		_prevSceneColor.texture.reset();
		_prevSceneColor.mipCount = 0;
		_prevColorMip3Staging.reset();
		_prevLinearDepth.reset();
		_traceRaw.reset();
		_hitData.reset();
		_temporalHistory[0].reset();
		_temporalHistory[1].reset();
		_temporalMeta[0].reset();
		_temporalMeta[1].reset();
		_spatialTemp.reset();
		_deferredOut.reset();
		_debugOut.reset();
		_colorAllocWidth = 0;
		_colorAllocHeight = 0;
		_historyIndex = 0;
		_historyValid = false;
		_lastDeferredSRV = nullptr;
		UpdateVramBytes();
	}

	bool ScreenSpaceReflections::EnsureWaterOnlyResources()
	{
		auto* state = cs::engine::GetGraphicsState();
		auto* device = cs::engine::GetDevice();
		auto* context = cs::engine::GetImmediateContext();
		if (!state || !device || !context || !state->screenWidth || !state->screenHeight)
			return false;

		const auto res = cs::render::GetRenderResolution();
		const UINT allocW = res.render.IsValid() ? (std::min)(res.render.width, state->screenWidth) : state->screenWidth;
		const UINT allocH = res.render.IsValid() ? (std::min)(res.render.height, state->screenHeight) : state->screenHeight;
		const bool halfRes = (_settings.Resolution == 0u);
		const UINT traceW = halfRes ? ((allocW + 1u) >> 1u) : allocW;
		const UINT traceH = halfRes ? ((allocH + 1u) >> 1u) : allocH;
		if (!allocW || !allocH || !traceW || !traceH)
			return false;

		const UINT hizW = AlignUp(allocW, ssr::kHiZAlignment);
		const UINT hizH = AlignUp(allocH, ssr::kHiZAlignment);
		if (allocW != _outputWidth || allocH != _outputHeight || hizW != _hizAllocWidth || hizH != _hizAllocHeight) {
			ReleaseLocalHiZ();
			_lastHiZSRV = nullptr;
			_outputWidth = allocW;
			_outputHeight = allocH;
			_hizAllocWidth = hizW;
			_hizAllocHeight = hizH;
			_prevSceneValid = false;
		}
		if (traceW != _traceAllocWidth || traceH != _traceAllocHeight || halfRes != _allocHalfRes) {
			_waterRaw.reset();
			_waterHistory[0].reset();
			_waterHistory[1].reset();
			_waterHistoryIndex = 0;
			_waterHistoryValid = false;
			_lastWaterSRV = nullptr;
			_traceAllocWidth = traceW;
			_traceAllocHeight = traceH;
			_allocHalfRes = halfRes;
		}
		return true;
	}

	void ScreenSpaceReflections::ReleaseAllTargets() noexcept
	{
		ReleaseDeferredTargets();
		ReleaseLocalHiZ();
		_waterRaw.reset();
		_waterHistory[0].reset();
		_waterHistory[1].reset();
		_outputWidth = 0;
		_outputHeight = 0;
		_hizAllocWidth = 0;
		_hizAllocHeight = 0;
		_traceAllocWidth = 0;
		_traceAllocHeight = 0;
		_waterHistoryIndex = 0;
		_lastWaterSRV = nullptr;
		_lastHiZSRV = nullptr;
		InvalidateHistory();
		UpdateVramBytes();
	}

	bool ScreenSpaceReflections::EnsureResources()
	{
		auto* state = cs::engine::GetGraphicsState();
		auto* device = cs::engine::GetDevice();
		auto* context = cs::engine::GetImmediateContext();
		if (!state || !device || !context || !state->screenWidth || !state->screenHeight)
			return false;

		const auto res = cs::render::GetRenderResolution();
		const UINT allocW = res.render.IsValid() ? (std::min)(res.render.width, state->screenWidth) : state->screenWidth;
		const UINT allocH = res.render.IsValid() ? (std::min)(res.render.height, state->screenHeight) : state->screenHeight;
		const bool halfRes = (_settings.Resolution == 0u);

		if (_resourcesReady.load(std::memory_order_acquire) &&
			allocW == _outputWidth && allocH == _outputHeight &&
			halfRes == _allocHalfRes &&
			_prevSceneColor.texture && _prevColorMip3Staging && _prevLinearDepth &&
			_traceRaw && _hitData && _temporalHistory[0] && _temporalHistory[1] &&
			_temporalMeta[0] && _temporalMeta[1] && _spatialTemp && _deferredOut) {
			return true;
		}

		try {
			_resourcesReady.store(false, std::memory_order_release);

			const bool extentChanged = (allocW != _outputWidth || allocH != _outputHeight || !_prevSceneColor.texture);
			if (extentChanged) {
				const UINT hizW = AlignUp(allocW, ssr::kHiZAlignment);
				const UINT hizH = AlignUp(allocH, ssr::kHiZAlignment);
				// Color pyramid has 6 mips (0..5) -> align to 32 (2^5) for exact power-of-two downsampling.
				const UINT colorW = AlignUp(allocW, 32u);
				const UINT colorH = AlignUp(allocH, 32u);

				// Local Hi-Z allocates lazily only when SharedHiZ MinDepth is unavailable (saves ~19-42 MiB).
				ReleaseLocalHiZ();
				_lastHiZSRV = nullptr;

				CreateMipChain(device, colorW, colorH, DXGI_FORMAT_R11G11B10_FLOAT, ssr::kColorMipCount,
					"SSR/PrevSceneColor", _prevSceneColor.texture, _prevSceneColor.uavs);
				_prevSceneColor.mipCount = ssr::kColorMipCount;
				_prevColorMip3Staging = CreateComputeTexture(colorW >> 3u, colorH >> 3u, DXGI_FORMAT_R11G11B10_FLOAT, "SSR/PrevColorMip3Staging");
				_prevLinearDepth = CreateComputeTexture(colorW, colorH, DXGI_FORMAT_R16_FLOAT, "SSR/PrevLinearDepth");

				_outputWidth = allocW;
				_outputHeight = allocH;
				_hizAllocWidth = hizW;
				_hizAllocHeight = hizH;
				_colorAllocWidth = colorW;
				_colorAllocHeight = colorH;
			}

			const UINT traceW = halfRes ? ((allocW + 1u) >> 1u) : allocW;
			const UINT traceH = halfRes ? ((allocH + 1u) >> 1u) : allocH;

			_traceRaw = CreateComputeTexture(traceW, traceH, DXGI_FORMAT_R16G16B16A16_FLOAT, "SSR/TraceRaw");
			_hitData = CreateComputeTexture(traceW, traceH, DXGI_FORMAT_R16G16_FLOAT, "SSR/HitData");
			for (UINT i = 0; i < 2; ++i) {
				_temporalHistory[i] = CreateComputeTexture(
					traceW, traceH, DXGI_FORMAT_R16G16B16A16_FLOAT, std::format("SSR/TemporalHistory[{}]", i));
				_temporalMeta[i] = CreateComputeTexture(
					traceW, traceH, DXGI_FORMAT_R16G16_FLOAT, std::format("SSR/TemporalMeta[{}]", i));
			}
			_spatialTemp = CreateComputeTexture(traceW, traceH, DXGI_FORMAT_R16G16B16A16_FLOAT, "SSR/SpatialTemp");
			_deferredOut = CreateComputeTexture(traceW, traceH, DXGI_FORMAT_R16G16B16A16_FLOAT, "SSR/DeferredOut");
			// Water and debug outputs allocate lazily on first use so disabled modes pay zero VRAM.
			_waterRaw.reset();
			_waterHistory[0].reset();
			_waterHistory[1].reset();
			_waterHistoryIndex = 0;
			_debugOut.reset();

			const float clearZero[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
			for (auto* tex : { _traceRaw.get(), _hitData.get(), _temporalHistory[0].get(), _temporalHistory[1].get(),
					 _temporalMeta[0].get(), _temporalMeta[1].get(), _spatialTemp.get(),
					 _deferredOut.get() }) {
				if (tex && tex->uav)
					context->ClearUnorderedAccessViewFloat(tex->uav.get(), clearZero);
			}

			_traceAllocWidth = traceW;
			_traceAllocHeight = traceH;
			_allocHalfRes = halfRes;
			_historyIndex = 0;
			_lastDeferredSRV = _deferredOut->srv.get();
			_lastWaterSRV = nullptr;
			InvalidateHistory();

			_resourcesReady.store(true, std::memory_order_release);
			_failed.store(false, std::memory_order_release);
			UpdateVramBytes();
			L->info("Resources ready (render={}x{}, trace={}x{}, hiz={}x{}, halfRes={}).",
				_outputWidth, _outputHeight, _traceAllocWidth, _traceAllocHeight,
				_hizAllocWidth, _hizAllocHeight, _allocHalfRes);
			return true;
		} catch (const std::exception& e) {
			_failed.store(true, std::memory_order_release);
			_resourcesReady.store(false, std::memory_order_release);
			L->error("ScreenSpaceReflections resource allocation failed: {}", e.what());
			return false;
		}
	}

	void ScreenSpaceReflections::WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4)
	{
		if (!IsEnabled() || !IsInjectionOperational() || !_shadersReady.load(std::memory_order_acquire)) {
			a_fo4.EnabledScreenSpaceReflections = 0u;
			return;
		}
		if (_externalRtOverride.load(std::memory_order_acquire)) {
			// DXR RT Reflections owns deferred t46; keep forward water SSR flag alive when WaterSSR is enabled.
			a_fo4.EnabledScreenSpaceReflections =
				(_settings.WaterSSR && !_failed.load(std::memory_order_acquire)) ? ssr::kSharedWaterBit : 0u;
			return;
		}
		if (!_resourcesReady.load(std::memory_order_acquire)) {
			a_fo4.EnabledScreenSpaceReflections = 0u;
			return;
		}

		std::uint32_t flags = ssr::kSharedDeferredBit;
		if (_settings.WaterSSR)
			flags |= ssr::kSharedWaterBit;
		if (_allocHalfRes)
			flags |= ssr::kSharedHalfResBit;
		if (_debugView.load(std::memory_order_acquire) != 0u)
			flags |= ssr::kSharedDebugOutputBit;
		a_fo4.EnabledScreenSpaceReflections = flags;
	}

	void ScreenSpaceReflections::FillBaseConstants(
		ssr::Constants& a_out,
		const cs::engine::WorldCameraRecord& a_camera,
		UINT a_renderW,
		UINT a_renderH,
		UINT a_traceW,
		UINT a_traceH,
		std::uint32_t a_frameCount) const noexcept
	{
		a_out = {};
		a_out.RenderDim[0] = static_cast<float>(a_renderW);
		a_out.RenderDim[1] = static_cast<float>(a_renderH);
		a_out.RenderDim[2] = 1.0f / static_cast<float>(a_renderW);
		a_out.RenderDim[3] = 1.0f / static_cast<float>(a_renderH);

		a_out.TraceDim[0] = static_cast<float>(a_traceW);
		a_out.TraceDim[1] = static_cast<float>(a_traceH);
		a_out.TraceDim[2] = 1.0f / static_cast<float>(a_traceW);
		a_out.TraceDim[3] = 1.0f / static_cast<float>(a_traceH);

		a_out.HiZInfo[0] = static_cast<float>(_hizAllocWidth);
		a_out.HiZInfo[1] = static_cast<float>(_hizAllocHeight);
		a_out.HiZInfo[2] = static_cast<float>(ssr::kHiZMipCount - 1u);
		a_out.HiZInfo[3] = _allocHalfRes ? 2.0f : 1.0f;

		a_out.PrevColorInfo[0] = static_cast<float>(_colorAllocWidth);
		a_out.PrevColorInfo[1] = static_cast<float>(_colorAllocHeight);
		a_out.PrevColorInfo[2] = static_cast<float>(_prevRenderWidth ? _prevRenderWidth : a_renderW);
		a_out.PrevColorInfo[3] = static_cast<float>(_prevRenderHeight ? _prevRenderHeight : a_renderH);

		a_out.RayParams[0] = static_cast<float>(_settings.MaxSteps);
		a_out.RayParams[1] = _settings.MaxRoughness;
		a_out.RayParams[2] = _settings.RoughnessBias;
		a_out.RayParams[3] = _settings.ThicknessBase;

		a_out.FilterParams[0] = _settings.ThicknessSlope;
		a_out.FilterParams[1] = _settings.EdgeFadeX;
		a_out.FilterParams[2] = _settings.EdgeFadeY;
		a_out.FilterParams[3] = _settings.TemporalStability;

		std::uint32_t ctrl = 0u;
		if (_prevSceneValid)
			ctrl |= ssr::kCtrlPrevSceneValid;
		if (_historyValid)
			ctrl |= ssr::kCtrlHistoryValid;
		if (_settings.SpatialDenoise)
			ctrl |= ssr::kCtrlSpatialDenoise;
		if (_allocHalfRes)
			ctrl |= ssr::kCtrlHalfRes;
		if (_settings.WaterSSR)
			ctrl |= ssr::kCtrlWaterSSR;

		a_out.Control[0] = a_frameCount;
		a_out.Control[1] = ctrl;
		a_out.Control[2] = _debugView.load(std::memory_order_acquire);
		a_out.Control[3] = 0u;

		a_out.PrevView = _prevView;
		a_out.PrevViewProj = _prevViewProj;

		a_out.CameraDelta[0] = a_camera.PosAdjust.x - _prevPosAdjust.x;
		a_out.CameraDelta[1] = a_camera.PosAdjust.y - _prevPosAdjust.y;
		a_out.CameraDelta[2] = a_camera.PosAdjust.z - _prevPosAdjust.z;
		a_out.CameraDelta[3] = kUnitsToMeters;
	}

	void ScreenSpaceReflections::BindDeferredOutput(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_srv)
	{
		if (!a_context)
			return;
		_lastDeferredSRV = a_srv;
		cs::engine::BindFrameShaderResources(
			a_context,
			cs::engine::ShaderStage::kPixel,
			cs::render::kScreenSpaceReflectionsDeferredSlot.first,
			1,
			&a_srv);
	}

	void ScreenSpaceReflections::BindWaterOutput(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_srv)
	{
		if (!a_context)
			return;
		_lastWaterSRV = a_srv;
		cs::engine::BindFrameShaderResources(
			a_context,
			cs::engine::ShaderStage::kPixel,
			cs::render::kScreenSpaceReflectionsWaterSlot.first,
			1,
			&a_srv);
	}

	bool ScreenSpaceReflections::BindForwardTrace(ID3D11DeviceContext* a_context) const
	{
		const auto* state = cs::engine::GetGraphicsState();
		ID3D11ShaderResourceView* hiz = nullptr;
		if (state && IsEnabled() && IsInjectionOperational() && _hizBuiltFrame == state->frameCount) {
			hiz = _lastHiZSRV ? _lastHiZSRV : (_hizDepth.texture ? _hizDepth.texture->srv.get() : nullptr);
		}
		const bool ready = (hiz != nullptr) && (_constants != nullptr);
		auto* depth = ready ? hiz : nullptr;
		auto* constants = ready ? _constants->CB() : nullptr;
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kScreenSpaceReflectionsForwardSlot, 1, &depth);
		cs::engine::BindInjectionConstantBuffers(a_context, cs::render::kScreenSpaceReflectionsForwardConstantsSlot, 1, &constants);
		return ready;
	}

	void ScreenSpaceReflections::SetExternalRtReflectionsOverride(bool a_active) noexcept
	{
		_externalRtOverride.store(a_active, std::memory_order_release);
	}

	void ScreenSpaceReflections::Prepass()
	{
		auto* context = cs::engine::GetImmediateContext();
		if (!context)
			return;
		if (_externalRtOverride.load(std::memory_order_acquire)) {
			// DXR RT Reflections owns t46 deferred reflections; keep water SSR bound if active.
			BindWaterOutput(context, _lastWaterSRV);
			return;
		}
		if (!IsEnabled() || !IsInjectionOperational() || !_resourcesReady.load(std::memory_order_acquire)) {
			BindDeferredOutput(context, nullptr);
			BindWaterOutput(context, nullptr);
			return;
		}
		BindDeferredOutput(context, _lastDeferredSRV);
		BindWaterOutput(context, _lastWaterSRV);
	}

	void ScreenSpaceReflections::OnPreDeferredComposite()
	{
		_deferredProduced.store(false, std::memory_order_relaxed);
		if (_externalRtOverride.load(std::memory_order_acquire)) {
			cs::engine::SetVanillaDeferredSSLRSuppressed(true);
			auto* context = cs::engine::GetImmediateContext();
			auto* state = cs::engine::GetGraphicsState();
			const bool wantWater =
				_registrationsReady.load(std::memory_order_acquire) && context && state &&
				IsEnabled() && IsInjectionOperational() && _settings.WaterSSR &&
				_shadersReady.load(std::memory_order_acquire) && _noise && _constants;
			if (!wantWater) {
				if (_traceRaw || _deferredOut || _prevSceneColor.texture || _hizDepth.texture || _waterRaw || _debugOut) {
					ReleaseAllTargets();
				}
				if (context) {
					BindWaterOutput(context, nullptr);
				}
				return;
			}
			// Release only deferred-only SSR targets (~100-220 MiB reclaimed) while keeping forward water SSR alive!
			if (_traceRaw || _deferredOut || _prevSceneColor.texture || _debugOut) {
				ReleaseDeferredTargets();
			}
			if (!EnsureWaterOnlyResources()) {
				return;
			}
			if (_hizBuiltFrame == state->frameCount) {
				return;
			}
			const auto resolution = cs::render::GetRenderResolution();
			const UINT renderW = resolution.render.width;
			const UINT renderH = resolution.render.height;
			const UINT traceW = _allocHalfRes ? ((renderW + 1u) >> 1u) : renderW;
			const UINT traceH = _allocHalfRes ? ((renderH + 1u) >> 1u) : renderH;
			const auto camera = cs::engine::GetCapturedWorldCameraRecord(cs::engine::GetFrameCount());
			auto* canonicalDepth = cs::render::GetCanonicalSceneDepthSRV();
			if (!renderW || !renderH || !traceW || !traceH || !camera || !canonicalDepth || !cs::render::IsSharedDataReady()) {
				return;
			}
			try {
				ID3D11ShaderResourceView* hizSRV = nullptr;
				if (auto* sharedMin = cs::render::SharedHiZ::GetMinDepthSRV(state->frameCount)) {
					const auto info = cs::render::SharedHiZ::GetInfo();
					if (info.allocWidth == _hizAllocWidth && info.allocHeight == _hizAllocHeight) {
						hizSRV = sharedMin;
						if (_hizDepth.texture)
							ReleaseLocalHiZ();
					}
				}
				if (!hizSRV) {
					if (!EnsureLocalHiZ())
						return;
					cs::engine::ComputeOMScope scope(context, 1, 5, 1, 1);
					cs::render::ScopedComputeSharedDataBinding substrate(context);
					ID3D11SamplerState* linearClamp = cs::render::GetLinearClampSampler();
					context->CSSetSamplers(0, 1, &linearClamp);
					auto* cb = _constants->CB();
					context->CSSetConstantBuffers(0, 1, &cb);
					ComputePasses pass(context);
					ssr::Constants data{};
					FillBaseConstants(data, *camera, renderW, renderH, traceW, traceH, state->frameCount);
					const UINT activeHizW = (std::min)((renderW + 63u) & ~63u, _hizAllocWidth);
					const UINT activeHizH = (std::min)((renderH + 63u) & ~63u, _hizAllocHeight);
					data.PassDims[0] = activeHizW;
					data.PassDims[1] = activeHizH;
					_constants->Update(data);
					pass.Run(
						_shaders.hizBuild03.get(),
						{ canonicalDepth },
						{ _hizDepth.uavs[0].get(), _hizDepth.uavs[1].get(), _hizDepth.uavs[2].get(),
							_hizDepth.uavs[3].get(), _hizMip3Staging->uav.get() },
						activeHizW, activeHizH, 8, "SSR::HiZBuild03");
					data.PassDims[0] = activeHizW >> 3u;
					data.PassDims[1] = activeHizH >> 3u;
					_constants->Update(data);
					pass.Run(
						_shaders.hizBuild46.get(),
						{ _hizMip3Staging->srv.get() },
						{ _hizDepth.uavs[4].get(), _hizDepth.uavs[5].get(), _hizDepth.uavs[6].get() },
						activeHizW >> 3u, activeHizH >> 3u, 8, "SSR::HiZBuild46");
					hizSRV = _hizDepth.texture->srv.get();
				}
				_lastHiZSRV = hizSRV;
				_hizBuiltFrame = state->frameCount;
			} catch (const std::exception& e) {
				CS_LOG_EVERY_MS(L, 2000, spdlog::level::err, "SSR water-only Hi-Z build failed: {}", e.what());
			}
			return;
		}
		auto* context = cs::engine::GetImmediateContext();
		auto* state = cs::engine::GetGraphicsState();
		if (!_registrationsReady.load(std::memory_order_acquire) || !context || !state) {
			cs::engine::SetVanillaDeferredSSLRSuppressed(false);
			return;
		}

		if (cs::render::GetFrameState().HasReset())
			InvalidateHistory();

		if (!IsEnabled() || !IsInjectionOperational() || !_shadersReady.load(std::memory_order_acquire) || !_noise || !_constants) {
			cs::engine::SetVanillaDeferredSSLRSuppressed(false);
			BindDeferredOutput(context, nullptr);
			return;
		}
		if (!EnsureResources()) {
			cs::engine::SetVanillaDeferredSSLRSuppressed(false);
			BindDeferredOutput(context, nullptr);
			return;
		}

		// Guard against duplicate execution within the same frame.
		if (_deferredFrame == state->frameCount) {
			BindDeferredOutput(context, _lastDeferredSRV);
			return;
		}

		const auto resolution = cs::render::GetRenderResolution();
		const UINT renderW = resolution.render.width;
		const UINT renderH = resolution.render.height;
		if (!renderW || !renderH) {
			BindDeferredOutput(context, _deferredOut->srv.get());
			return;
		}

		const UINT traceW = _allocHalfRes ? ((renderW + 1u) >> 1u) : renderW;
		const UINT traceH = _allocHalfRes ? ((renderH + 1u) >> 1u) : renderH;
		if (!traceW || !traceH)
			return;

		if (_lastRenderWidth && (_lastRenderWidth != renderW || _lastRenderHeight != renderH))
			InvalidateHistory();
		_lastRenderWidth = renderW;
		_lastRenderHeight = renderH;

		const auto camera = cs::engine::GetCapturedWorldCameraRecord(cs::engine::GetFrameCount());
		auto* canonicalDepth = cs::render::GetCanonicalSceneDepthSRV();
		auto* rawDepth = cs::engine::GetSceneDepthSRV();
		auto* normals = cs::engine::GetRenderTargetSRV(RT::kGBufferNormal);
		auto* ambient = cs::engine::GetRenderTargetSRV(RT::kGBufferAmbient);
		auto* environment = cs::engine::GetRenderTargetSRV(RT::kGBufferEnvironment);
		auto* motion = cs::engine::GetRenderTargetSRV(RT::kGBufferMotionVectors);

		if (!camera || !canonicalDepth || !rawDepth || !normals || !ambient || !environment || !motion ||
			!cs::render::IsSharedDataReady()) {
			const float clearZero[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
			context->ClearUnorderedAccessViewFloat(_deferredOut->uav.get(), clearZero);
			BindDeferredOutput(context, _deferredOut->srv.get());
			InvalidateHistory();
			return;
		}

		try {
			cs::engine::ComputeOMScope scope(context, 10, 6, 1, 1);
			cs::render::ScopedComputeSharedDataBinding substrate(context);

			ID3D11SamplerState* linearClamp = cs::render::GetLinearClampSampler();
			context->CSSetSamplers(0, 1, &linearClamp);
			auto* cb = _constants->CB();
			context->CSSetConstantBuffers(0, 1, &cb);

			ComputePasses pass(context);
			ssr::Constants data{};
			FillBaseConstants(data, *camera, renderW, renderH, traceW, traceH, state->frameCount);

			// Pass 1: Conservative Min-Depth Hi-Z Pyramid (mip 0..6 in 2 TGSM dispatches).
			// Reuse SharedHiZ MinDepth directly when available (zero duplicate Hi-Z build & zero local Hi-Z VRAM).
			ID3D11ShaderResourceView* hizSRV = nullptr;
			if (auto* sharedMin = cs::render::SharedHiZ::GetMinDepthSRV(state->frameCount)) {
				const auto info = cs::render::SharedHiZ::GetInfo();
				if (info.allocWidth == _hizAllocWidth && info.allocHeight == _hizAllocHeight) {
					hizSRV = sharedMin;
					if (_hizDepth.texture)
						ReleaseLocalHiZ();
				}
			}
			if (!hizSRV) {
				if (!EnsureLocalHiZ())
					return;
				// Under dynamic resolution / upscaling, clamp dispatch to active extent rounded up to 64px (Mip 6 block).
				const UINT activeHizW = (std::min)((renderW + 63u) & ~63u, _hizAllocWidth);
				const UINT activeHizH = (std::min)((renderH + 63u) & ~63u, _hizAllocHeight);
				data.PassDims[0] = activeHizW;
				data.PassDims[1] = activeHizH;
				_constants->Update(data);
				pass.Run(
					_shaders.hizBuild03.get(),
					{ canonicalDepth },
					{ _hizDepth.uavs[0].get(), _hizDepth.uavs[1].get(), _hizDepth.uavs[2].get(),
						_hizDepth.uavs[3].get(), _hizMip3Staging->uav.get() },
					activeHizW, activeHizH, 8, "SSR::HiZBuild03");

				data.PassDims[0] = activeHizW >> 3u;
				data.PassDims[1] = activeHizH >> 3u;
				_constants->Update(data);
				pass.Run(
					_shaders.hizBuild46.get(),
					{ _hizMip3Staging->srv.get() },
					{ _hizDepth.uavs[4].get(), _hizDepth.uavs[5].get(), _hizDepth.uavs[6].get() },
					activeHizW >> 3u, activeHizH >> 3u, 8, "SSR::HiZBuild46");
				hizSRV = _hizDepth.texture->srv.get();
			} else {
				_constants->Update(data);
			}
			_lastHiZSRV = hizSRV;
			_hizBuiltFrame = state->frameCount;

			// Pass 2: Deferred & Wetness/Puddle Stochastic GGX VNDF Hi-Z Trace.
			pass.Run(
				_shaders.traceDeferred.get(),
				{ hizSRV, normals, ambient, environment,
					_prevSceneColor.texture->srv.get(), _prevLinearDepth->srv.get(),
					motion, _noise.get(), rawDepth },
				{ _traceRaw->uav.get(), _hitData->uav.get() },
				traceW, traceH, 8, "SSR::DeferredTrace");

			// Pass 3: Dual-Path Temporal Reprojection & YCoCg Variance Clipping.
			const UINT nextHist = 1u - _historyIndex;
			pass.Run(
				_shaders.temporalResolve.get(),
				{ _traceRaw->srv.get(), _hitData->srv.get(),
					_temporalHistory[_historyIndex]->srv.get(), _temporalMeta[_historyIndex]->srv.get(),
					motion, hizSRV, _prevLinearDepth->srv.get() },
				{ _temporalHistory[nextHist]->uav.get(), _temporalMeta[nextHist]->uav.get() },
				traceW, traceH, 8, "SSR::TemporalResolve");
			_historyIndex = nextHist;
			_historyValid = true;

			// Pass 4: Roughness-Adaptive 2-Pass A-Trous Bilateral Spatial Denoise.
			ID3D11ShaderResourceView* finalSRV = _temporalHistory[_historyIndex]->srv.get();
			if (_settings.SpatialDenoise) {
				data.Control[3] = 1u;
				_constants->Update(data);
				pass.Run(
					_shaders.spatialDenoiseStep1.get(),
					{ _temporalHistory[_historyIndex]->srv.get(), _hitData->srv.get(),
						normals, hizSRV },
					{ _spatialTemp->uav.get() },
					traceW, traceH, 8, "SSR::SpatialDenoise1");

				data.Control[3] = 2u;
				_constants->Update(data);
				pass.Run(
					_shaders.spatialDenoise.get(),
					{ _spatialTemp->srv.get(), _hitData->srv.get(),
						normals, hizSRV },
					{ _deferredOut->uav.get() },
					traceW, traceH, 8, "SSR::SpatialDenoise2");
				finalSRV = _deferredOut->srv.get();
			}

			ID3D11ShaderResourceView* boundSRV = finalSRV;
			if (_debugView.load(std::memory_order_acquire) != 0u) {
				if (!_debugOut) {
					_debugOut = CreateComputeTexture(_traceAllocWidth, _traceAllocHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, "SSR/DebugOut");
					UpdateVramBytes();
				}
				pass.Run(
					_shaders.debugView.get(),
					{ finalSRV, _traceRaw->srv.get(), _hitData->srv.get(),
						_temporalMeta[_historyIndex]->srv.get(), hizSRV,
						environment, ambient },
					{ _debugOut->uav.get() },
					traceW, traceH, 8, "SSR::DebugView");
				boundSRV = _debugOut->srv.get();
			}

			_deferredFrame = state->frameCount;
			_deferredProduced.store(true, std::memory_order_relaxed);
			cs::engine::SetVanillaDeferredSSLRSuppressed(true);
			BindDeferredOutput(context, boundSRV);
		} catch (const std::exception& e) {
			cs::engine::SetVanillaDeferredSSLRSuppressed(false);
			InvalidateHistory();
			CS_LOG_EVERY_MS(L, 2000, spdlog::level::err, "SSR deferred pass failed: {}", e.what());
		}
	}

	void ScreenSpaceReflections::OnPostForwardSky()
	{
		_waterProduced.store(false, std::memory_order_relaxed);
		auto* context = cs::engine::GetImmediateContext();
		auto* state = cs::engine::GetGraphicsState();
		if (!_registrationsReady.load(std::memory_order_acquire) || !context || !state) {
			_waterHistoryValid = false;
			return;
		}

		const bool rtWaterOnly = _externalRtOverride.load(std::memory_order_acquire) &&
		                         (_traceAllocWidth > 0u && _traceAllocHeight > 0u);
		if (!IsEnabled() || !IsInjectionOperational() || !_settings.WaterSSR ||
			!_shadersReady.load(std::memory_order_acquire) ||
			(!_resourcesReady.load(std::memory_order_acquire) && !rtWaterOnly) ||
			_hizBuiltFrame != state->frameCount) {
			_waterHistoryValid = false;
			BindWaterOutput(context, nullptr);
			return;
		}

		// Phase P5-D (C-8): Skip forward WaterSSR trace + denoise in dry interior cells (zero water surfaces!).
		if (const auto* tes = RE::TES::GetSingleton(); tes && tes->interiorCell && !tes->interiorCell->HasWater()) {
			_waterHistoryValid = false;
			BindWaterOutput(context, nullptr);
			cs::render::profiling::MarkPassSkipped("SSR::WaterTrace");
			cs::render::profiling::MarkPassSkipped("SSR::WaterDenoise");
			return;
		}

		if (_waterFrame == state->frameCount) {
			BindWaterOutput(context, _lastWaterSRV);
			return;
		}

		const auto resolution = cs::render::GetRenderResolution();
		const UINT renderW = resolution.render.width;
		const UINT renderH = resolution.render.height;
		const UINT traceW = _allocHalfRes ? ((renderW + 1u) >> 1u) : renderW;
		const UINT traceH = _allocHalfRes ? ((renderH + 1u) >> 1u) : renderH;
		if (!renderW || !renderH || !traceW || !traceH) {
			_waterHistoryValid = false;
			BindWaterOutput(context, nullptr);
			return;
		}

		const auto camera = cs::engine::GetCapturedWorldCameraRecord(cs::engine::GetFrameCount());
		// Read BSWATER_SSLR_RAY targets (kSSRPrepass = packed damped normal XY, kSSRDepth = -ndcDepth) directly
		// instead of kSSR so forward water SSR stays 100% immune when standalone Upscaling.dll overrides ISSSLRRaytracing.
		auto* waterNormal = cs::engine::GetRenderTargetSRV(RT::kSSRPrepass);
		auto* waterDepth = cs::engine::GetRenderTargetSRV(RT::kSSRDepth);
		auto* mainColor = cs::engine::GetRenderTargetSRV(RT::kMain);
		if (!camera || !waterNormal || !waterDepth || !mainColor || !cs::render::IsSharedDataReady()) {
			_waterHistoryValid = false;
			BindWaterOutput(context, nullptr);
			return;
		}

		try {
			bool allocWater = false;
			if (!_waterRaw) {
				_waterRaw = CreateComputeTexture(_traceAllocWidth, _traceAllocHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, "SSR/WaterRaw");
				allocWater = true;
			}
			if (_settings.SpatialDenoise && (!_waterHistory[0] || !_waterHistory[1])) {
				const float clearZero[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
				for (UINT i = 0; i < 2; ++i) {
					_waterHistory[i] = CreateComputeTexture(
						_traceAllocWidth, _traceAllocHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, std::format("SSR/WaterOut[{}]", i));
					context->ClearUnorderedAccessViewFloat(_waterHistory[i]->uav.get(), clearZero);
				}
				_waterHistoryIndex = 0;
				_waterHistoryValid = false;
				allocWater = true;
			}
			if (allocWater)
				UpdateVramBytes();

			cs::engine::ComputeOMScope scope(context, 6, 1, 1, 1);
			cs::render::ScopedComputeSharedDataBinding substrate(context);

			ID3D11SamplerState* linearClamp = cs::render::GetLinearClampSampler();
			context->CSSetSamplers(0, 1, &linearClamp);
			auto* cb = _constants->CB();
			context->CSSetConstantBuffers(0, 1, &cb);

			ssr::Constants data{};
			FillBaseConstants(data, *camera, renderW, renderH, traceW, traceH, state->frameCount);
			const bool contiguousWaterFrame = (_waterFrame + 1u == state->frameCount);
			const bool waterTemporalReady =
				_waterHistoryValid && contiguousWaterFrame && _prevSceneValid &&
				!cs::render::GetFrameState().HasReset() && (_settings.TemporalStability > 0.001f);
			data.Control[3] = waterTemporalReady ? 1u : 0u;
			_constants->Update(data);

			ID3D11ShaderResourceView* waterHizSRV = _hizDepth.texture ? _hizDepth.texture->srv.get() : nullptr;
			if (auto* sharedMin = cs::render::SharedHiZ::GetMinDepthSRV(state->frameCount)) {
				const auto info = cs::render::SharedHiZ::GetInfo();
				if (info.allocWidth == _hizAllocWidth && info.allocHeight == _hizAllocHeight) {
					waterHizSRV = sharedMin;
				}
			}
			if (!waterHizSRV) {
				_waterHistoryValid = false;
				BindWaterOutput(context, nullptr);
				return;
			}

			ComputePasses pass(context);
			pass.Run(
				_shaders.waterTrace.get(),
				{ waterNormal, waterDepth, waterHizSRV, mainColor, _noise.get() },
				{ _waterRaw->uav.get() },
				traceW, traceH, 8, "SSR::WaterTrace");

			ID3D11ShaderResourceView* waterSRV = _waterRaw->srv.get();
			if (_settings.SpatialDenoise) {
				const UINT nextWaterHist = 1u - _waterHistoryIndex;
				if (_lastWaterSRV == _waterHistory[nextWaterHist]->srv.get()) {
					BindWaterOutput(context, nullptr);
				}
				pass.Run(
					_shaders.waterDenoise.get(),
					{ nullptr, waterDepth, nullptr, _waterRaw->srv.get(), nullptr, _waterHistory[_waterHistoryIndex]->srv.get() },
					{ _waterHistory[nextWaterHist]->uav.get() },
					traceW, traceH, 8, "SSR::WaterDenoise");
				_waterHistoryIndex = nextWaterHist;
				_waterHistoryValid = true;
				waterSRV = _waterHistory[_waterHistoryIndex]->srv.get();
			} else {
				_waterHistoryValid = false;
			}

			_waterFrame = state->frameCount;
			_waterProduced.store(true, std::memory_order_relaxed);
			BindWaterOutput(context, waterSRV);
			if (rtWaterOnly) {
				// Keep water temporal reprojection matrices current while deferred SSR / OnPreImagespace is paused under RT Reflections.
				TransposeMatrix(_prevView, camera->View);
				TransposeMatrix(_prevViewProj, camera->ViewProjection);
				_prevPosAdjust = camera->PosAdjust;
				_prevRenderWidth = renderW;
				_prevRenderHeight = renderH;
				_prevSceneValid = true;
			}
		} catch (const std::exception& e) {
			_waterHistoryValid = false;
			CS_LOG_EVERY_MS(L, 2000, spdlog::level::err, "SSR water pass failed: {}", e.what());
		}
	}

	void ScreenSpaceReflections::OnPreImagespace()
	{
		auto* context = cs::engine::GetImmediateContext();
		auto* state = cs::engine::GetGraphicsState();
		if (!_registrationsReady.load(std::memory_order_acquire) || !context || !state)
			return;

		if (!IsEnabled() || !IsInjectionOperational() ||
			!_shadersReady.load(std::memory_order_acquire) || !_resourcesReady.load(std::memory_order_acquire) ||
			_deferredFrame != state->frameCount) {
			return;
		}
		// Keep the last real HDR scene pyramid frozen while DebugView overwrites kMain in DFComposite;
		// otherwise DebugView 1/2 (mostly black reflection buffers) feeds back into PrevSceneColor in 2 frames.
		if (_debugView.load(std::memory_order_acquire) != 0u && _prevSceneValid) {
			return;
		}

		const auto resolution = cs::render::GetRenderResolution();
		const UINT renderW = resolution.render.width;
		const UINT renderH = resolution.render.height;
		const auto camera = cs::engine::GetCapturedWorldCameraRecord(cs::engine::GetFrameCount());
		auto* mainColor = cs::engine::GetRenderTargetSRV(RT::kMain);
		auto* canonicalDepth = cs::render::GetCanonicalSceneDepthSRV();
		if (!renderW || !renderH || !camera || !mainColor || !canonicalDepth || !cs::render::IsSharedDataReady())
			return;

		try {
			cs::engine::ComputeOMScope scope(context, 2, 6, 1, 0);
			cs::render::ScopedComputeSharedDataBinding substrate(context);

			auto* cb = _constants->CB();
			context->CSSetConstantBuffers(0, 1, &cb);

			const UINT traceW = _allocHalfRes ? ((renderW + 1u) >> 1u) : renderW;
			const UINT traceH = _allocHalfRes ? ((renderH + 1u) >> 1u) : renderH;
			ssr::Constants data{};
			FillBaseConstants(data, *camera, renderW, renderH, traceW, traceH, state->frameCount);
			const UINT activeColorW = (std::min)((renderW + 63u) & ~63u, _colorAllocWidth);
			const UINT activeColorH = (std::min)((renderH + 63u) & ~63u, _colorAllocHeight);
			data.PassDims[0] = activeColorW;
			data.PassDims[1] = activeColorH;
			_constants->Update(data);

			ComputePasses pass(context);
			pass.Run(
				_shaders.colorMip03.get(),
				{ mainColor, canonicalDepth },
				{ _prevSceneColor.uavs[0].get(), _prevSceneColor.uavs[1].get(),
					_prevSceneColor.uavs[2].get(), _prevSceneColor.uavs[3].get(),
					_prevColorMip3Staging->uav.get(), _prevLinearDepth->uav.get() },
				activeColorW, activeColorH, 8, "SSR::ColorPyramid03");

			data.PassDims[0] = activeColorW >> 3u;
			data.PassDims[1] = activeColorH >> 3u;
			_constants->Update(data);
			pass.Run(
				_shaders.colorMip45.get(),
				{ _prevColorMip3Staging->srv.get() },
				{ _prevSceneColor.uavs[4].get(), _prevSceneColor.uavs[5].get() },
				activeColorW >> 3u, activeColorH >> 3u, 8, "SSR::ColorPyramid45");

			// Snapshot Frame N matrices & active viewport for Frame N+1 disocclusion and virtual-hit reprojection.
			TransposeMatrix(_prevView, camera->View);
			TransposeMatrix(_prevViewProj, camera->ViewProjection);
			_prevPosAdjust = camera->PosAdjust;
			_prevRenderWidth = renderW;
			_prevRenderHeight = renderH;
			_prevSceneValid = true;
		} catch (const std::exception& e) {
			_prevSceneValid = false;
			CS_LOG_EVERY_MS(L, 2000, spdlog::level::err, "SSR scene color snapshot failed: {}", e.what());
		}
	}

	std::span<const FeatureDebugView> ScreenSpaceReflections::GetDebugViews() const noexcept
	{
		static constexpr std::array views{
			FeatureDebugView{ .id = "ssr_final", .label = "Final reflection (fullscreen)", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "ssr_raw", .label = "Raw 1-spp trace (fullscreen)", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "ssr_confidence", .label = "Hit confidence (fullscreen)", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "ssr_hiz", .label = "Conservative Hi-Z Mip 3 (fullscreen)", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "ssr_temporal", .label = "Temporal accumulation (fullscreen)", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "ssr_roughness", .label = "Roughness & mask (fullscreen)", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{
				.id = "deferred_ssr",
				.label = "Deferred SSR preview",
				.kind = FeatureDebugViewKind::kTexturePreview,
				.textureProvider = [](const Feature& a_feature) {
					return static_cast<const ScreenSpaceReflections&>(a_feature)
			            .GetPreviewTexture(PreviewMode::kDeferred);
				} },
			FeatureDebugView{ .id = "water_ssr", .label = "Water SSR preview", .kind = FeatureDebugViewKind::kTexturePreview, .textureProvider = [](const Feature& a_feature) {
								 return static_cast<const ScreenSpaceReflections&>(a_feature)
			                         .GetPreviewTexture(PreviewMode::kWater);
							 } },
			FeatureDebugView{ .id = "hiz_depth", .label = "Conservative Hi-Z preview", .kind = FeatureDebugViewKind::kTexturePreview, .textureProvider = [](const Feature& a_feature) {
								 return static_cast<const ScreenSpaceReflections&>(a_feature)
			                         .GetPreviewTexture(PreviewMode::kHiZ);
							 } }
		};
		return views;
	}

	void ScreenSpaceReflections::SetDebugView(std::string_view a_view) noexcept
	{
		PreviewMode preview = PreviewMode::kOff;
		std::uint32_t fullscreen = 0u;
		if (a_view == "ssr_final")
			fullscreen = 1u;
		else if (a_view == "ssr_raw")
			fullscreen = 2u;
		else if (a_view == "ssr_confidence")
			fullscreen = 3u;
		else if (a_view == "ssr_hiz")
			fullscreen = 4u;
		else if (a_view == "ssr_temporal")
			fullscreen = 5u;
		else if (a_view == "ssr_roughness")
			fullscreen = 6u;
		else if (a_view == "deferred_ssr")
			preview = PreviewMode::kDeferred;
		else if (a_view == "water_ssr")
			preview = PreviewMode::kWater;
		else if (a_view == "hiz_depth")
			preview = PreviewMode::kHiZ;
		_debugView.store(fullscreen, std::memory_order_release);
		_previewMode.store(preview, std::memory_order_release);
	}

	FeatureDebugTexture ScreenSpaceReflections::GetPreviewTexture(PreviewMode a_mode) const
	{
		FeatureDebugTexture result{ .unavailableText = "SSR buffer not allocated." };
		if (_previewMode.load(std::memory_order_acquire) != a_mode || !_resourcesReady.load(std::memory_order_acquire))
			return result;

		switch (a_mode) {
		case PreviewMode::kDeferred:
			if (_lastDeferredSRV) {
				result.texture = _lastDeferredSRV;
				result.width = _traceAllocWidth;
				result.height = _traceAllocHeight;
			}
			break;
		case PreviewMode::kWater:
			if (_lastWaterSRV) {
				result.texture = _lastWaterSRV;
				result.width = _traceAllocWidth;
				result.height = _traceAllocHeight;
			}
			break;
		case PreviewMode::kHiZ:
			if (auto* hiz = _lastHiZSRV ? _lastHiZSRV : (_hizDepth.texture ? _hizDepth.texture->srv.get() : nullptr)) {
				result.texture = hiz;
				result.width = _hizAllocWidth;
				result.height = _hizAllocHeight;
			}
			break;
		default:
			break;
		}
		return result;
	}

	void ScreenSpaceReflections::CollectTelemetry(cs::telemetry::Sink& a_sink) const
	{
		a_sink
			.Field("shaders_ready", _shadersReady.load(std::memory_order_acquire))
			.Field("resources_ready", _resourcesReady.load(std::memory_order_acquire))
			.Field("failed", _failed.load(std::memory_order_acquire))
			.Field("deferred_produced", _deferredProduced.load(std::memory_order_relaxed))
			.Field("water_produced", _waterProduced.load(std::memory_order_relaxed))
			.Field("half_res", _allocHalfRes)
			.Field("prev_scene_valid", _prevSceneValid)
			.Field("history_valid", _historyValid)
			.Field("reset_count", static_cast<std::int64_t>(_resetCount.load(std::memory_order_relaxed)))
			.Dimensions("trace", _traceAllocWidth, _traceAllocHeight)
			.Dimensions("hiz", _hizAllocWidth, _hizAllocHeight);
	}

	void ScreenSpaceReflections::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		const bool dis = !IsSwitchedOn();

		if (const ui::Section section{ "ssr-quality", "Quality & Scope" }; section) {
			const ui::native::DisabledScope guard(dis);
			static const std::array resolutions{
				ui::ChoiceOption<std::uint32_t>{ 0u, "Half (Bilateral Upsample)", "half" },
				ui::ChoiceOption<std::uint32_t>{ 1u, "Full", "full" }
			};
			field.Choice(&Settings::Resolution, resolutions,
				{ .label = "Trace resolution", .help = "Half resolution with depth-bilateral upsampling is recommended at 4K." });
			field(&Settings::MaxSteps, { .label = "Max Hi-Z steps" });
			field(&Settings::WaterSSR, { .label = "Forward water SSR" });
		}

		if (const ui::Section section{ "ssr-raymarch", "Raymarch & Material" }; section) {
			const ui::native::DisabledScope guard(dis);
			field(&Settings::MaxRoughness, { .label = "Max roughness", .format = "%.2f" });
			field(&Settings::RoughnessBias, { .label = "GGX tail bias", .format = "%.2f" });
			field(&Settings::ThicknessBase, { .label = "Base thickness (m)", .format = "%.2f m" });
			field(&Settings::ThicknessSlope, { .label = "Distance thickness slope", .format = "%.2f" });
			field(&Settings::EdgeFadeX, { .label = "Horizontal edge fade", .format = "%.2f" });
			field(&Settings::EdgeFadeY, { .label = "Vertical edge fade", .format = "%.2f" });
		}

		if (const ui::Section section{ "ssr-denoise", "Denoising" }; section) {
			const ui::native::DisabledScope guard(dis);
			field(&Settings::TemporalStability, { .label = "Temporal stability", .format = "%.2f" });
			field(&Settings::SpatialDenoise, { .label = "Roughness-adaptive A-Trous denoise" });
		}
	}
}
