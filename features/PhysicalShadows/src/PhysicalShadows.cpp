#include "PhysicalShadows.h"

#include "Log.h"
#include "LogThrottle.h"
#include "Menu/I18n.h"
#include "Menu/Menu.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "Render/Annotation.h"
#include "Render/CanonicalDepth.h"
#include "Render/ComputePasses.h"
#include "Render/Engine.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/FrameProfiler.h"
#include "Render/RenderExtents.h"
#include "Render/RenderHooks.h"
#include "Render/RendererContext.h"
#include "Render/ShaderInjection.h"
#include "Render/ShadowCascades.h"
#include "Render/SharedData.h"
#include "Render/SharedDataLayout.h"
#include "Render/SubstrateSlots.h"
#include "Render/SunShadowLights.h"
#include "Telemetry/Telemetry.h"
#include "Utils/CSUtil.h"

#include <RE/B/BSShadowDirectionalLight.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <exception>
#include <format>
#include <stdexcept>
#include <utility>

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.physicalshadows");

		using RT = RE::BSGraphics::RenderTargetID;
		using cs::render::ComputePasses;
		using cs::render::CreateComputeTexture;

		constexpr const wchar_t* kSunShadowPath = L"Data\\Shaders\\FO4\\PhysicalShadows\\PhysicalSunShadowCS.hlsl";
		constexpr const wchar_t* kBilateralPath = L"Data\\Shaders\\FO4\\PhysicalShadows\\ShadowBilateralCS.hlsl";
		constexpr const wchar_t* kDebugOverlayPath = L"Data\\Shaders\\FO4\\PhysicalShadows\\DebugOverlayPS.hlsl";

		struct AutoRegister
		{
			AutoRegister() { cs::FeatureManager::Get().Register(PhysicalShadows::GetSingleton()); }
		} autoRegister;
	}

	PhysicalShadows* PhysicalShadows::GetSingleton()
	{
		static PhysicalShadows instance;
		return &instance;
	}

	bool PhysicalShadows::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	void PhysicalShadows::Load()
	{
		if (!cs::engine::RegisterFeatureShaderBindings(*this, [this](cs::engine::ShaderReplacementRegistration& a_registration) {
				using Target = cs::engine::ShaderInjectionTarget;
				if (a_registration.targetId == Target::kBsWater || a_registration.targetId == Target::kEffect) {
					a_registration.bind = [this](ID3D11DeviceContext* a_context) { BindForwardConsumer(a_context); };
				}
			})) {
			FailLoad("Failed to register PhysicalShadows shader bindings.");
			return;
		}
		if (!cs::engine::AcquireSunShadowLights<3>() || !cs::engine::AcquireSunCascadeMirror()) {
			FailLoad("PhysicalShadows requires the shared sun shadow light substrate.");
			return;
		}
		if (!cs::engine::RegisterPreDeferredLightsImpl(
				*this, [this] { OnPreDeferredLights(); }, cs::engine::HookPriority::Default) ||
			!cs::engine::RegisterPostSunShadowRender(
				*this, [this] { Produce(); }, cs::engine::HookPriority::Default) ||
			!cs::engine::RegisterPostDeferredComposite(
				*this, [this] { DrawDebugOverlay(); }, cs::engine::HookPriority::Late) ||
			!cs::engine::SetSunShadowCascadeHooks(
				&PhysicalShadows::PreSunShadowAccumulateStatic,
				&PhysicalShadows::FilterSunShadowMaskStatic,
				&PhysicalShadows::PostSunShadowRenderStatic)) {
			FailLoad("Failed to register PhysicalShadows render hooks.");
			return;
		}
		_registrationsReady.store(true, std::memory_order_release);
		L->info("Registered PhysicalShadows hooks (enabled={}, mask slot t{}).",
			IsEnabled(), cs::render::kPhysicalShadowsMaskSlot.first);
	}

	bool PhysicalShadows::CompileShaders(std::string* a_error)
	{
		const cs::util::ShaderDefines defines{ { "FO4CS_SUBSTRATE", "1" } };
		const cs::util::ShaderDefines bilateralHDefines{ { "FO4CS_SUBSTRATE", "1" }, { "BILATERAL_HORIZONTAL", "1" } };
		const cs::util::ShaderDefines bilateralVDefines{ { "FO4CS_SUBSTRATE", "1" }, { "BILATERAL_VERTICAL", "1" } };
		auto sunCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kSunShadowPath, defines, "main");
		auto bilateralHCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kBilateralPath, bilateralHDefines, "main");
		auto bilateralVCS = cs::util::CompileShaderAs<ID3D11ComputeShader>(kBilateralPath, bilateralVDefines, "main");
		auto debugPS = cs::util::CompileShaderAs<ID3D11PixelShader>(kDebugOverlayPath, defines, "main");
		if (!sunCS || !bilateralHCS || !bilateralVCS || !debugPS) {
			if (a_error) {
				*a_error = !sunCS        ? "PhysicalSunShadowCS compilation failed" :
				           !bilateralHCS ? "ShadowBilateralCS (H) compilation failed" :
				           !bilateralVCS ? "ShadowBilateralCS (V) compilation failed" :
				                           "DebugOverlayPS compilation failed";
			}
			L->error("PhysicalShadows shader compilation failed (sunCS={}, bilateralH={}, bilateralV={}, debugPS={}).",
				static_cast<bool>(sunCS), static_cast<bool>(bilateralHCS), static_cast<bool>(bilateralVCS), static_cast<bool>(debugPS));
			return false;
		}
		cs::render::annotation::SetName(sunCS.get(), "PhysicalShadows/SunShadow.CS");
		cs::render::annotation::SetName(bilateralHCS.get(), "PhysicalShadows/BilateralH.CS");
		cs::render::annotation::SetName(bilateralVCS.get(), "PhysicalShadows/BilateralV.CS");
		cs::render::annotation::SetName(debugPS.get(), "PhysicalShadows/DebugOverlay.PS");
		_sunShadowCS = std::move(sunCS);
		_bilateralHCS = std::move(bilateralHCS);
		_bilateralVCS = std::move(bilateralVCS);
		_debugOverlayPS = std::move(debugPS);
		_shadersReady.store(true, std::memory_order_release);
		return true;
	}

	bool PhysicalShadows::ReloadShaders(std::string& a_error)
	{
		return CompileShaders(&a_error);
	}

	bool PhysicalShadows::EnsureTargets(std::uint32_t a_width, std::uint32_t a_height)
	{
		if (a_width == 0u || a_height == 0u)
			return false;
		if (_shadowMask && _shadowMaskTemp && _tileFlags && _allocWidth == a_width && _allocHeight == a_height)
			return true;
		try {
			const std::uint32_t tilesX = (a_width + 7u) / 8u;
			const std::uint32_t tilesY = (a_height + 7u) / 8u;
			_shadowMask = CreateComputeTexture(a_width, a_height, DXGI_FORMAT_R8G8_UNORM, "PhysicalShadows/SunMask");
			_shadowMaskTemp = CreateComputeTexture(a_width, a_height, DXGI_FORMAT_R8G8_UNORM, "PhysicalShadows/SunMaskTemp");
			_tileFlags = CreateComputeTexture(tilesX, tilesY, DXGI_FORMAT_R8_UINT, "PhysicalShadows/TileFlags");
			_allocWidth = a_width;
			_allocHeight = a_height;
			RefreshVramEstimate();
			L->info("Allocated PhysicalShadows targets ({}x{}, tiles {}x{}).", a_width, a_height, tilesX, tilesY);
			return true;
		} catch (const std::exception& e) {
			ReleaseTargets(false);
			CS_LOG_EVERY_MS(L, 2000, spdlog::level::err, "PhysicalShadows target allocation failed: {}", e.what());
			return false;
		}
	}

	void PhysicalShadows::RefreshVramEstimate() noexcept
	{
		std::uint64_t total = 0ull;
		if (_shadowMask && _allocWidth > 0u && _allocHeight > 0u) {
			const std::uint64_t px = static_cast<std::uint64_t>(_allocWidth) * static_cast<std::uint64_t>(_allocHeight);
			total += px * 2ull;  // _shadowMask R8G8_UNORM
			if (_shadowMaskTemp)
				total += px * 2ull;  // _shadowMaskTemp R8G8_UNORM
			if (_tileFlags)
				total += static_cast<std::uint64_t>((_allocWidth + 7u) / 8u) * static_cast<std::uint64_t>((_allocHeight + 7u) / 8u);
		}
		if (_c2Cache.texture && _c2Cache.width > 0u && _c2Cache.height > 0u) {
			const std::uint64_t bpp = (_c2Cache.format == DXGI_FORMAT_R16_TYPELESS || _c2Cache.format == DXGI_FORMAT_D16_UNORM || _c2Cache.format == DXGI_FORMAT_R16_UNORM) ? 2ull : 4ull;
			total += static_cast<std::uint64_t>(_c2Cache.width) * static_cast<std::uint64_t>(_c2Cache.height) * bpp;
		}
		_allocatedVramBytes.store(total, std::memory_order_relaxed);
	}

	void PhysicalShadows::ReleaseTargets(bool a_alsoReleaseCascade2) noexcept
	{
		const bool hadMain = _shadowMask || _shadowMaskTemp || _tileFlags;
		_shadowMask.reset();
		_shadowMaskTemp.reset();
		_tileFlags.reset();
		_allocWidth = 0;
		_allocHeight = 0;
		if (a_alsoReleaseCascade2) {
			if (_c2Cache.texture) {
				_c2Cache.texture = nullptr;
				_c2Cache.width = 0;
				_c2Cache.height = 0;
				_c2Cache.format = DXGI_FORMAT_UNKNOWN;
			}
			InvalidateCascade2Cache();
		}
		RefreshVramEstimate();
		if (hadMain) {
			L->info("PhysicalShadows: released idle sun shadow targets (externalRtOverride={}).",
				_externalRtOverride.load(std::memory_order_acquire));
		}
	}

	void PhysicalShadows::OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device)
	{
		if (!_registrationsReady.load(std::memory_order_acquire) || !a_device)
			return;
		if (_deviceIdentity != a_device) {
			_deviceIdentity = a_device;
			_resourcesReady.store(false, std::memory_order_release);
			_shadersReady.store(false, std::memory_order_release);
			_shadowMask.reset();
			_shadowMaskTemp.reset();
			_tileFlags.reset();
			_sunShadowCB.reset();
			_bilateralCB.reset();
			_debugOverlayCB.reset();
			_shadowCmpSampler = nullptr;
			_sunShadowCS = nullptr;
			_bilateralHCS = nullptr;
			_bilateralVCS = nullptr;
			_debugOverlayPS = nullptr;
			InvalidateCascade2Cache();
			_c2Cache.skippedAccumulate = false;
			_c2Cache.pendingAccumulateDrain = false;
			_c2Cache.texture = nullptr;
			_c2Cache.width = 0;
			_c2Cache.height = 0;
			_c2Cache.format = DXGI_FORMAT_UNKNOWN;
			_allocWidth = 0;
			_allocHeight = 0;
			RefreshVramEstimate();
			try {
				_sunShadowCB = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<SunShadowCB>());
				_sunShadowCB->SetName("PhysicalShadows/SunShadow.CB");
				_bilateralCB = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<BilateralCB>());
				_bilateralCB->SetName("PhysicalShadows/Bilateral.CB");
				_debugOverlayCB = std::make_unique<cs::buffer::ConstantBuffer>(cs::buffer::ConstantBufferDesc<DebugOverlayCB>());
				_debugOverlayCB->SetName("PhysicalShadows/DebugOverlay.CB");

				D3D11_SAMPLER_DESC cmpDesc{};
				cmpDesc.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
				cmpDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
				cmpDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
				cmpDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
				cmpDesc.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
				cmpDesc.MinLOD = 0.0f;
				cmpDesc.MaxLOD = D3D11_FLOAT32_MAX;
				if (FAILED(a_device->CreateSamplerState(&cmpDesc, _shadowCmpSampler.put()))) {
					throw std::runtime_error("Failed to create hardware comparison sampler state");
				}
				cs::render::annotation::SetName(_shadowCmpSampler.get(), "PhysicalShadows/ShadowCmp.Sampler");

				_fullscreenPass.Create(a_device);
				_resourcesReady.store(true, std::memory_order_release);
			} catch (const std::exception& e) {
				L->error("PhysicalShadows D3D11 resource creation failed: {}", e.what());
				return;
			}
			(void)CompileShaders();
		}
	}

	void PhysicalShadows::WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4)
	{
		// Activated dynamically per-frame in PostSunShadowRender once the sun mask is produced.
		a_fo4.EnabledPhysicalShadows = 0u;
	}

	void PhysicalShadows::InvalidateCascade2Cache() noexcept
	{
		_c2Cache.valid = false;
		_c2Cache.sourceTex = nullptr;
		_c2Cache.framesSinceRefresh = 0;
	}

	bool PhysicalShadows::EnsureCachedCascade2Target(ID3D11Texture2D* a_engineTex) noexcept
	{
		if (!a_engineTex)
			return false;
		D3D11_TEXTURE2D_DESC srcDesc{};
		a_engineTex->GetDesc(&srcDesc);
		if (srcDesc.Width == 0u || srcDesc.Height == 0u || srcDesc.ArraySize < 3u)
			return false;
		if (_c2Cache.texture && _c2Cache.width == srcDesc.Width && _c2Cache.height == srcDesc.Height && _c2Cache.format == srcDesc.Format)
			return true;

		auto* device = cs::engine::GetDevice();
		if (!device)
			return false;

		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = srcDesc.Width;
		desc.Height = srcDesc.Height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = srcDesc.Format;
		desc.SampleDesc = srcDesc.SampleDesc;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = 0;
		winrt::com_ptr<ID3D11Texture2D> tex;
		if (FAILED(device->CreateTexture2D(&desc, nullptr, tex.put()))) {
			InvalidateCascade2Cache();
			return false;
		}
		cs::render::annotation::SetName(tex.get(), "PhysicalShadows/CachedCascade2");
		_c2Cache.texture = std::move(tex);
		_c2Cache.width = srcDesc.Width;
		_c2Cache.height = srcDesc.Height;
		_c2Cache.format = srcDesc.Format;
		_c2Cache.valid = false;
		RefreshVramEstimate();
		return true;
	}

	std::uint32_t PhysicalShadows::PreSunShadowAccumulateStatic(RE::BSShadowDirectionalLight& a_light) noexcept
	{
		return GetSingleton()->PreSunShadowAccumulate(a_light);
	}

	std::uint32_t PhysicalShadows::FilterSunShadowMaskStatic(RE::BSShadowDirectionalLight& a_light, std::uint32_t a_mask) noexcept
	{
		return GetSingleton()->FilterSunShadowMask(a_light, a_mask);
	}

	void PhysicalShadows::PostSunShadowRenderStatic(RE::BSShadowDirectionalLight& a_light, std::uint32_t a_effectiveMask) noexcept
	{
		GetSingleton()->PostSunShadowRender(a_light, a_effectiveMask);
	}

	bool PhysicalShadows::ShouldSkipCascade2(const RE::BSShadowDirectionalLight& a_light) const noexcept
	{
		if (!IsEnabled() || !IsHealthy() || !_settings.CachedCascade2 || _settings.CachedCascade2Interval < 2u) {
			return false;
		}
		if (_c2Cache.pendingAccumulateDrain || !_c2Cache.valid || !_c2Cache.texture) {
			return false;
		}
		if (a_light.shadowMapCount != 3u || !a_light.shadowMapData) {
			return false;
		}
		const auto& entry = a_light.shadowMapData[2];
		if (!entry.camera || entry.depthStencilTarget >= static_cast<std::uint32_t>(RE::BSGraphics::DepthStencilTargetID::kCount)) {
			return false;
		}
		auto* engineTex = cs::engine::GetDepthStencilTexture(static_cast<RE::BSGraphics::DepthStencilTargetID>(entry.depthStencilTarget));
		if (!engineTex || _c2Cache.sourceTex != engineTex) {
			return false;
		}

		// Force immediate refresh on frame interval expiry, split distance change, live sun rotation (>0.31 deg),
		// live Cascade 2 orthographic frustum scale change (>1%), or Cascade 2 camera translation (>2.5% of extent).
		if (_c2Cache.framesSinceRefresh + 1u >= _settings.CachedCascade2Interval) {
			return false;
		}
		const float split2 = a_light.splitDistances[2];
		if (!std::isfinite(split2) || std::fabs(split2 - _c2Cache.splitEnd) > 1.0f) {
			return false;
		}

		const auto& dir = a_light.acceptedDirection;
		const float dirLen = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
		if (!std::isfinite(dirLen) || dirLen < 1e-6f) {
			return false;
		}
		const float sunDot = (dir.x * _c2Cache.lightDir.x + dir.y * _c2Cache.lightDir.y + dir.z * _c2Cache.lightDir.z) / dirLen;
		if (sunDot < 0.999985f) {
			return false;
		}

		const auto& frustum = entry.camera->viewFrustum;
		const float extentX = std::fabs(frustum.right - frustum.left);
		const float extentY = std::fabs(frustum.top - frustum.bottom);
		if (!std::isfinite(extentX) || !std::isfinite(extentY) || extentX <= 1e-3f || extentY <= 1e-3f) {
			return false;
		}
		if (std::fabs(extentX - _c2Cache.frustumExtentX) > _c2Cache.frustumExtentX * 0.01f ||
			std::fabs(extentY - _c2Cache.frustumExtentY) > _c2Cache.frustumExtentY * 0.01f) {
			return false;
		}

		const auto& pos = entry.camera->world.translate;
		const float dx = pos.x - _c2Cache.camTranslate.x;
		const float dy = pos.y - _c2Cache.camTranslate.y;
		const float dz = pos.z - _c2Cache.camTranslate.z;
		const float moveDist = std::sqrt(dx * dx + dy * dy + dz * dz);
		const float maxExtent = (std::max)(extentX, extentY);
		if (!std::isfinite(moveDist) || moveDist > maxExtent * 0.025f) {
			return false;
		}

		return true;
	}

	std::uint32_t PhysicalShadows::PreSunShadowAccumulate(RE::BSShadowDirectionalLight& a_light) noexcept
	{
		// Phase O3-4: When DXR ortho sun cascades own SunCascadeMirror/Array + DirectionalShadowLights,
		// skip 100% of vanilla BSShadowDirectionalLight CPU culling (accumulators stay cleanly empty!).
		if (_externalRtOverride.load(std::memory_order_acquire) &&
			_externalCascadeBypass.load(std::memory_order_acquire)) {
			_c2Cache.bypassedAllAccumulate = true;
			_c2Cache.skippedAccumulate = false;
			return 0u;
		}
		_c2Cache.bypassedAllAccumulate = false;

		// Phase O1-4 fallback: When DXR 1.1 RT Sun Shadows owns deferred shadows without full ortho cascade bypass,
		// skip Cascade 2 CPU culling & draw 100% of frames.
		if (_externalRtOverride.load(std::memory_order_acquire) &&
			a_light.shadowMapCount >= 3u &&
			a_light.shadowMapData &&
			a_light.shadowMapData[2].worldUnitsPerTexel > 0.0f &&
			std::isfinite(a_light.splitDistances[2]) &&
			a_light.splitDistances[2] > a_light.splitDistances[1]) {
			_c2Cache.skippedAccumulate = true;
			return 2u;
		}
		if (ShouldSkipCascade2(a_light)) {
			// Skip Cascade 2 CPU culling & BSRenderPass accumulation at the source so shadowMapData[2].accumulator stays empty.
			_c2Cache.skippedAccumulate = true;
			return 2u;
		}
		_c2Cache.skippedAccumulate = false;
		if (a_light.shadowMapCount >= 3u) {
			_c2Cache.pendingAccumulateDrain = true;
		}
		return a_light.shadowMapCount;
	}

	std::uint32_t PhysicalShadows::FilterSunShadowMask(RE::BSShadowDirectionalLight&, std::uint32_t a_mask) noexcept
	{
		const bool bypassedAll = std::exchange(_c2Cache.bypassedAllAccumulate, false);
		const bool skippedAccum = std::exchange(_c2Cache.skippedAccumulate, false);
		if (bypassedAll && a_mask == 7u) {
			// All cascades skipped in AccumulateGeometry -> zero undrained passes; bypass Render(7) & ShadowBatchPass!
			return 0u;
		}
		if (skippedAccum && a_mask == 7u) {
			// Cascade 2 was not accumulated this frame; skip RenderShadowMapData(2) and restore cached slice 2 in PostSunShadowRender.
			return 3u;
		}
		return a_mask;
	}

	void PhysicalShadows::PostSunShadowRender(RE::BSShadowDirectionalLight& a_light, std::uint32_t a_effectiveMask) noexcept
	{
		if ((a_effectiveMask & 4u) != 0u) {
			_c2Cache.pendingAccumulateDrain = false;
		}
		if (_externalRtOverride.load(std::memory_order_acquire)) {
			if (_c2Cache.texture) {
				_c2Cache.texture = nullptr;
				_c2Cache.width = 0;
				_c2Cache.height = 0;
				_c2Cache.format = DXGI_FORMAT_UNKNOWN;
				RefreshVramEstimate();
			}
			InvalidateCascade2Cache();
			return;
		}
		const bool cacheEnabled = IsEnabled() && IsHealthy() && _settings.CachedCascade2 && _settings.CachedCascade2Interval >= 2u;
		if (!cacheEnabled && a_effectiveMask != 3u) {
			InvalidateCascade2Cache();
			return;
		}
		if (a_light.shadowMapCount != 3u || !a_light.shadowMapData) {
			InvalidateCascade2Cache();
			return;
		}
		auto* context = cs::engine::GetImmediateContext();
		const auto& entry = a_light.shadowMapData[2];
		const auto targetId = entry.depthStencilTarget;
		if (!context || targetId >= static_cast<std::uint32_t>(RE::BSGraphics::DepthStencilTargetID::kCount)) {
			InvalidateCascade2Cache();
			return;
		}
		auto* engineTex = cs::engine::GetDepthStencilTexture(static_cast<RE::BSGraphics::DepthStencilTargetID>(targetId));
		if (!engineTex || !EnsureCachedCascade2Target(engineTex)) {
			InvalidateCascade2Cache();
			return;
		}

		// Flush DSV binding around CopySubresourceRegion so compressed depth/HiZ metadata resolves cleanly.
		ID3D11RenderTargetView* savedRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
		ID3D11DepthStencilView* savedDSV = nullptr;
		context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRTVs, &savedDSV);
		context->OMSetRenderTargets(0, nullptr, nullptr);

		if (a_effectiveMask == 3u && _c2Cache.valid && _c2Cache.sourceTex == engineTex) {
			// Restore cached Cascade 2 depth slice (Focus Shadows overwrote slice 2 on the previous frame)
			// and restore frozen worldToShadow/viewport/texel metrics BEFORE SunShadowLights::Publish() runs.
			context->CopySubresourceRegion(engineTex, 2u, 0u, 0u, 0u, _c2Cache.texture.get(), 0u, nullptr);
			std::memcpy(a_light.shadowMapData[2].worldToShadow, _c2Cache.worldToShadow, sizeof(_c2Cache.worldToShadow));
			std::memcpy(a_light.shadowMapData[2].viewport, _c2Cache.viewport, sizeof(_c2Cache.viewport));
			a_light.shadowMapData[2].worldUnitsPerTexel = _c2Cache.worldUnitsPerTexel;
			++_c2Cache.framesSinceRefresh;
			_cachedC2Hits.fetch_add(1, std::memory_order_relaxed);
			if (!cacheEnabled) {
				// Cleanly finish a mid-frame toggle off without exposing an empty Cascade 2 slice.
				InvalidateCascade2Cache();
			}
		} else if (cacheEnabled && (a_effectiveMask & 4u) != 0u && entry.camera) {
			// Snapshot freshly rendered Cascade 2 depth slice, projection metadata, and live camera/sun state.
			context->CopySubresourceRegion(_c2Cache.texture.get(), 0u, 0u, 0u, 0u, engineTex, 2u, nullptr);
			std::memcpy(_c2Cache.worldToShadow, entry.worldToShadow, sizeof(_c2Cache.worldToShadow));
			std::memcpy(_c2Cache.viewport, entry.viewport, sizeof(_c2Cache.viewport));
			_c2Cache.worldUnitsPerTexel = entry.worldUnitsPerTexel;
			_c2Cache.splitEnd = a_light.splitDistances[2];
			const auto& dir = a_light.acceptedDirection;
			const float dirLen = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
			if (std::isfinite(dirLen) && dirLen > 1e-6f) {
				_c2Cache.lightDir = { dir.x / dirLen, dir.y / dirLen, dir.z / dirLen };
			} else {
				_c2Cache.lightDir = { 0.0f, 0.0f, 1.0f };
			}
			const auto& pos = entry.camera->world.translate;
			_c2Cache.camTranslate = { pos.x, pos.y, pos.z };
			const auto& frustum = entry.camera->viewFrustum;
			_c2Cache.frustumExtentX = std::fabs(frustum.right - frustum.left);
			_c2Cache.frustumExtentY = std::fabs(frustum.top - frustum.bottom);
			_c2Cache.sourceTex = engineTex;
			_c2Cache.framesSinceRefresh = 0;
			_c2Cache.valid = (_c2Cache.frustumExtentX > 1e-3f && _c2Cache.frustumExtentY > 1e-3f);
			_cachedC2Refreshes.fetch_add(1, std::memory_order_relaxed);
		} else {
			InvalidateCascade2Cache();
		}

		context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRTVs, savedDSV);
		for (auto* rtv : savedRTVs) {
			if (rtv)
				rtv->Release();
		}
		if (savedDSV)
			savedDSV->Release();
	}

	void PhysicalShadows::SetExternalSunShadowOverride(bool a_active) noexcept
	{
		_externalRtOverride.store(a_active, std::memory_order_release);
		if (!a_active) {
			_externalCascadeBypass.store(false, std::memory_order_release);
		}
	}

	void PhysicalShadows::SetExternalSunCascadeBypass(bool a_active) noexcept
	{
		_externalCascadeBypass.store(a_active, std::memory_order_release);
	}

	void PhysicalShadows::OnPreDeferredLights()
	{
		_producedThisFrame = false;
		_activeLastFrame.store(false, std::memory_order_relaxed);
		// Phase P6-P2: Under DXR external sun cascade bypass, PostSunShadowRender / Produce() is skipped completely;
		// reclaim idle D3D11 PCSS targets & cached Cascade 2 here so toggling RT ON frees ~16-32 MiB immediately!
		if (_externalRtOverride.load(std::memory_order_acquire) &&
			(_shadowMask || _shadowMaskTemp || _tileFlags || _c2Cache.texture)) {
			ReleaseTargets(true);
		}
		if (auto* context = cs::engine::GetImmediateContext()) {
			// Bit 1 activates unified local spot/omni & character focus shadow filtering even in sunless interiors.
			const std::uint32_t localBit = (IsEnabled() && IsHealthy() && _settings.LocalAndFocusShadows) ? 2u : 0u;
			cs::render::SetPhysicalShadowsFlags(context, localBit);
		}
	}

	void PhysicalShadows::BindForwardConsumer(ID3D11DeviceContext* a_context) const noexcept
	{
		if (!a_context || !IsEnabled() || !IsHealthy())
			return;
		auto* mirror = cs::engine::GetSunCascadeMirrorSRV();
		auto* lights = cs::engine::GetSunShadowLightsSRV<2>();
		if (!mirror || !lights)
			return;
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kSunCascadeMirrorSlot, 1, &mirror);
		cs::engine::BindInjectionShaderResources(a_context, cs::render::kSunShadowLightsSlot, 1, &lights);
	}

	void PhysicalShadows::Produce()
	{
		_producedThisFrame = false;
		auto* context = cs::engine::GetImmediateContext();
		if (!context)
			return;

		auto markSkipped = []() {
			cs::render::profiling::MarkPassSkipped("PhysicalShadows::SunShadow");
			cs::render::profiling::MarkPassSkipped("PhysicalShadows::BilateralH");
			cs::render::profiling::MarkPassSkipped("PhysicalShadows::BilateralV");
		};

		if (!_registrationsReady.load(std::memory_order_acquire) ||
			!IsEnabled() || !IsHealthy() ||
			_externalRtOverride.load(std::memory_order_acquire) ||
			!_resourcesReady.load(std::memory_order_acquire) ||
			!_shadersReady.load(std::memory_order_acquire) ||
			!cs::render::IsSharedDataReady()) {
			if (_externalRtOverride.load(std::memory_order_acquire) && (_shadowMask || _shadowMaskTemp || _tileFlags || _c2Cache.texture)) {
				ReleaseTargets(true);
			}
			markSkipped();
			return;
		}

		const auto& sunState = cs::engine::GetSunShadowLightState();
		const auto& snapshot = sunState.snapshot;
		auto* cascadesSRV = cs::engine::GetSunCascadeArraySRV();
		if (!sunState.published || sunState.status != cs::engine::SunCascadeStatus::kOk ||
			!snapshot.texture || !cascadesSRV || snapshot.count == 0u) {
			markSkipped();
			return;
		}

		auto* canonicalDepth = cs::render::GetCanonicalSceneDepthSRV();
		auto* rawDepth = cs::engine::GetSceneDepthSRV();
		auto* gbufferNormal = cs::engine::GetRenderTargetSRV(RT::kGBufferNormal);
		auto* gbufferMaterial = cs::engine::GetRenderTargetSRV(RT::kGBufferAmbient);
		if (!canonicalDepth || !rawDepth || !gbufferNormal || !gbufferMaterial) {
			markSkipped();
			return;
		}

		const auto resolution = cs::render::GetRenderResolution();
		if (!resolution.render.IsValid() || !resolution.output.IsValid()) {
			markSkipped();
			return;
		}
		if (!EnsureTargets(resolution.render.width, resolution.render.height)) {
			markSkipped();
			return;
		}

		D3D11_TEXTURE2D_DESC shadowDesc{};
		snapshot.texture->GetDesc(&shadowDesc);
		if (shadowDesc.Width == 0u || shadowDesc.Height == 0u) {
			markSkipped();
			return;
		}

		const float mapWidth = static_cast<float>(shadowDesc.Width);
		const float mapHeight = static_cast<float>(shadowDesc.Height);
		const float invMapWidth = 1.0f / mapWidth;
		const float invMapHeight = 1.0f / mapHeight;
		const std::uint32_t cascadeCount = (std::min)(snapshot.count, static_cast<std::uint32_t>(cs::engine::kMaxSunCascades));

		SunShadowCB cb{};
		for (std::uint32_t c = 0u; c < cs::engine::kMaxSunCascades; ++c) {
			const std::uint32_t src = (std::min)(c, cascadeCount - 1u);
			const auto& m = snapshot.worldToShadow[src];
			cb.WorldToShadow[c] = m;

			const float uGrad = std::sqrt(m._11 * m._11 + m._21 * m._21 + m._31 * m._31);
			const float vGrad = std::sqrt(m._12 * m._12 + m._22 * m._22 + m._32 * m._32);
			const float zGrad = std::sqrt(m._13 * m._13 + m._23 * m._23 + m._33 * m._33);
			const float unitsPerDepth = (std::isfinite(zGrad) && zGrad > 1e-9f) ? (1.0f / zGrad) : 10000.0f;
			const float unitsPerTexel = (std::isfinite(snapshot.worldUnitsPerTexel[src]) && snapshot.worldUnitsPerTexel[src] > 1e-6f) ?
			                                snapshot.worldUnitsPerTexel[src] :
			                                ((std::isfinite(uGrad) && uGrad > 1e-9f) ? (1.0f / (uGrad * mapWidth)) : 1.0f);
			cb.CascadeMetrics[c] = { uGrad, vGrad, unitsPerDepth, unitsPerTexel };

			// Engine viewport: left, right, top, bottom with Y up from bottom edge; matrix UV is top-down (SubsurfaceScattering.cpp:768).
			const auto [u0, u1] = std::minmax(snapshot.viewport[src][0], snapshot.viewport[src][1]);
			const auto [y0, y1] = std::minmax(snapshot.viewport[src][2], snapshot.viewport[src][3]);
			float minU = static_cast<float>(u0) * invMapWidth + invMapWidth;
			float maxU = static_cast<float>(u1) * invMapWidth - invMapWidth;
			float minV = (1.0f - static_cast<float>(y1) * invMapHeight) + invMapHeight;
			float maxV = (1.0f - static_cast<float>(y0) * invMapHeight) - invMapHeight;
			if (!(minU < maxU)) {
				minU = invMapWidth;
				maxU = 1.0f - invMapWidth;
			}
			if (!(minV < maxV)) {
				minV = invMapHeight;
				maxV = 1.0f - invMapHeight;
			}
			cb.CascadeViewportUV[c] = { minU, maxU, minV, maxV };
		}

		// Derive exact shadow-casting light direction (toward light) directly from cascade 0 Z axis.
		const auto& m0 = snapshot.worldToShadow[0];
		float lx = -m0._13;
		float ly = -m0._23;
		float lz = -m0._33;
		const float lLen = std::sqrt(lx * lx + ly * ly + lz * lz);
		if (std::isfinite(lLen) && lLen > 1e-9f) {
			lx /= lLen;
			ly /= lLen;
			lz /= lLen;
		} else {
			lx = 0.0f;
			ly = 0.0f;
			lz = 1.0f;
		}

		const float s0 = snapshot.splitEnd[0];
		const float s1 = cascadeCount > 1u ? snapshot.splitEnd[1] : s0;
		const float s2 = cascadeCount > 2u ? snapshot.splitEnd[2] : s1;
		cb.SplitDistances = { s0, s1, s2, snapshot.overlap };
		cb.LightDirAndMap = { lx, ly, lz, invMapWidth };
		cb.FilterParams = { _settings.PenumbraScale, _settings.CloudSoftening, _settings.MaxPenumbraMeters, _settings.NormalBiasTexels };
		cb.BiasAndBlend = { _settings.ReceiverPlaneBias, _settings.CascadeBlendFraction, mapWidth, static_cast<float>(_settings.QualityPreset) };
		const std::uint32_t activeDebug = _settings.DebugView != 0u ? _settings.DebugView : _uiDebugView.load(std::memory_order_acquire);
		cb.RenderDims[0] = resolution.render.width;
		cb.RenderDims[1] = resolution.render.height;
		cb.RenderDims[2] = cascadeCount;
		cb.RenderDims[3] = activeDebug;

		_sunShadowCB->Update(cb);

		{
			// Engine still has cascade array bound as DSV on PostSunShadowRender; ComputeOMScope unbinds/restores OM safely.
			cs::engine::ComputeOMScope scope(context, 4, 2, 2, 1);
			cs::render::ScopedComputeSharedDataBinding substrate(context);

			ID3D11SamplerState* samplers[2]{ cs::render::GetPointClampSampler(), _shadowCmpSampler.get() };
			auto* cbBuf = _sunShadowCB->CB();
			context->CSSetSamplers(0, 2, samplers);
			context->CSSetConstantBuffers(0, 1, &cbBuf);

			ComputePasses pass(context);
			pass.Run(
				_sunShadowCS.get(),
				{ cascadesSRV, gbufferNormal, gbufferMaterial, rawDepth },
				{ _shadowMask->uav.get(), _tileFlags->uav.get() },
				resolution.render.width,
				resolution.render.height,
				8u,
				"PhysicalShadows::SunShadow");

			if (_settings.BilateralDenoise && _settings.BilateralStrength > 0.001f && _bilateralHCS && _bilateralVCS) {
				BilateralCB bcb{};
				// Resolution-independent screen-fraction cap (~6.9 px at 2160p, ~3.5 px at 1080p) so angular filter stays identical.
				const float maxRadiusPx = std::clamp(static_cast<float>(resolution.render.height) * 0.0032f, 2.0f, 8.0f);
				bcb.BilateralParams = { _settings.MaxPenumbraMeters, _settings.BilateralStrength, maxRadiusPx, 0.0f };
				bcb.RenderDims[0] = resolution.render.width;
				bcb.RenderDims[1] = resolution.render.height;
				bcb.RenderDims[2] = 0u;
				bcb.RenderDims[3] = 0u;
				_bilateralCB->Update(bcb);

				auto* bcbBuf = _bilateralCB->CB();
				context->CSSetConstantBuffers(0, 1, &bcbBuf);

				pass.Run(
					_bilateralHCS.get(),
					{ _shadowMask->srv.get(), _tileFlags->srv.get(), gbufferNormal },
					{ _shadowMaskTemp->uav.get() },
					resolution.render.width,
					resolution.render.height,
					8u,
					"PhysicalShadows::BilateralH");

				pass.Run(
					_bilateralVCS.get(),
					{ _shadowMaskTemp->srv.get(), _tileFlags->srv.get(), gbufferNormal },
					{ _shadowMask->uav.get() },
					resolution.render.width,
					resolution.render.height,
					8u,
					"PhysicalShadows::BilateralV");
			} else {
				cs::render::profiling::MarkPassSkipped("PhysicalShadows::BilateralH");
				cs::render::profiling::MarkPassSkipped("PhysicalShadows::BilateralV");
			}
		}

		ID3D11ShaderResourceView* maskSRV = _shadowMask->srv.get();
		cs::engine::BindFrameShaderResources(
			context, cs::engine::ShaderStage::kPixel, cs::render::kPhysicalShadowsMaskSlot.first, 1, &maskSRV);
		const std::uint32_t localBit = _settings.LocalAndFocusShadows ? 2u : 0u;
		const std::uint32_t contactBlendByte = static_cast<std::uint32_t>(std::clamp(_settings.ContactShadowBlend, 0.0f, 1.0f) * 255.0f + 0.5f);
		cs::render::SetPhysicalShadowsFlags(context, 1u | localBit | (contactBlendByte << 8u));

		_producedThisFrame = true;
		_lastSplitDistances = cb.SplitDistances;
		_lastProducedCascadeCount = cascadeCount;
		_activeLastFrame.store(true, std::memory_order_relaxed);
		_lastCascadeCount.store(cascadeCount, std::memory_order_relaxed);
		_lastMapSize.store(shadowDesc.Width, std::memory_order_relaxed);
		_lastWidth.store(resolution.render.width, std::memory_order_relaxed);
		_lastHeight.store(resolution.render.height, std::memory_order_relaxed);
	}

	void PhysicalShadows::DrawDebugOverlay()
	{
		const std::uint32_t activeDebug = _settings.DebugView != 0u ? _settings.DebugView : _uiDebugView.load(std::memory_order_acquire);
		if (!_producedThisFrame || activeDebug == 0u || !_fullscreenPass.Ready() || !_debugOverlayPS || !_shadowMask || !_tileFlags)
			return;

		auto* context = cs::engine::GetImmediateContext();
		auto* mainRTV = cs::engine::GetRenderTargetRTV(RT::kMain);
		auto* canonicalDepth = cs::render::GetCanonicalSceneDepthSRV();
		if (!context || !mainRTV || !canonicalDepth)
			return;

		const auto resolution = cs::render::GetRenderResolution();
		if (!resolution.render.IsValid())
			return;

		DebugOverlayCB cb{};
		cb.SplitDistances = _lastSplitDistances;
		cb.Params = { _settings.MaxPenumbraMeters, _settings.CascadeBlendFraction, static_cast<float>(_lastProducedCascadeCount), static_cast<float>(activeDebug) };
		cb.RenderDims[0] = resolution.render.width;
		cb.RenderDims[1] = resolution.render.height;
		cb.RenderDims[2] = _lastProducedCascadeCount;
		cb.RenderDims[3] = activeDebug;
		_debugOverlayCB->Update(cb);

		cs::render::annotation::ScopedEvent event("PhysicalShadows::DebugOverlay");
		cs::render::FullscreenPass::Scope scope(_fullscreenPass, context, mainRTV, resolution.render.width, resolution.render.height);
		if (!scope.IsActive())
			return;

		cs::render::BindSharedData(context, cs::engine::ShaderStage::kPixel);
		auto* cbBuf = _debugOverlayCB->CB();
		ID3D11ShaderResourceView* srvs[3]{ _shadowMask->srv.get(), _tileFlags->srv.get(), canonicalDepth };
		context->PSSetConstantBuffers(0, 1, &cbBuf);
		context->PSSetShaderResources(0, 3, srvs);
		scope.Draw(_debugOverlayPS.get());
	}

	void PhysicalShadows::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		constexpr ui::Collapsible closed{};
		if (const ui::Section section{ "physical-shadows-pcss", i18n::Tr("Physical Shadow Quality", "物理阴影画质与柔度") }; section) {
			field(&Settings::QualityPreset, { .label = i18n::Tr("Quality preset (0 Perf, 1 High, 2 Ultra)", "阴影画质档位 (0 性能 / 1 高 / 2 极致)") });
			field(&Settings::PenumbraScale, { .label = i18n::Tr("Penumbra softness scale", "物理半影柔和倍率") });
			field(&Settings::CloudSoftening, { .label = i18n::Tr("Cloud deck softening", "阴天云层软阴影联动") });
			field(&Settings::BilateralDenoise, { .label = i18n::Tr("Spatial bilateral denoiser", "边缘保持空间降噪") });
			field(&Settings::LocalAndFocusShadows, { .label = i18n::Tr("Local spot/omni & focus shadows", "点光源与人物特写软阴影") });
			field(&Settings::CachedCascade2, { .label = i18n::Tr("Cache far Cascade 2 (CPU/FPS opt)", "远景级联 2 分帧缓存 (提升帧率)") });
		}
		if (const ui::Section section{ "physical-shadows-advanced", i18n::Tr("Advanced Bias & Cascade Tuning", "偏移、级联与降噪微调 (高级)"), closed }; section) {
			field(&Settings::MaxPenumbraMeters, { .label = i18n::Tr("Max penumbra (m)", "最大半影半径 (m)") });
			field(&Settings::NormalBiasTexels, { .label = i18n::Tr("Normal-offset bias (texels)", "法线偏移 (纹素)") });
			field(&Settings::ReceiverPlaneBias, { .label = i18n::Tr("Receiver-plane depth bias", "接收面斜率深度偏移 (RPDB)") });
			field(&Settings::CascadeBlendFraction, { .label = i18n::Tr("Cascade crossfade fraction", "级联过渡带比例") });
			field(&Settings::BilateralStrength, { .label = i18n::Tr("Bilateral filter strength", "双边滤波强度") });
			field(&Settings::ContactShadowBlend, { .label = i18n::Tr("Contact shadow (SSS) coordination", "接触阴影半影协同") });
			field(&Settings::CachedCascade2Interval, { .label = i18n::Tr("Cached Cascade 2 refresh interval", "远景级联缓存刷新间隔 (帧)") });
			if (cs::Menu::Get().IsDeveloperMode())
				field(&Settings::DebugView, { .label = "Debug view (0 Off, 1 Vis, 2 Cascades, 3 Penumbra, 4 Tiles)" });
		}
	}

	void PhysicalShadows::CollectTelemetry(cs::telemetry::Sink& a_sink) const
	{
		const auto hits = _cachedC2Hits.load(std::memory_order_relaxed);
		const auto refreshes = _cachedC2Refreshes.load(std::memory_order_relaxed);
		a_sink
			.Field("active", _activeLastFrame.load(std::memory_order_relaxed))
			.Field("cascades", static_cast<std::int64_t>(_lastCascadeCount.load(std::memory_order_relaxed)))
			.Field("map_size", static_cast<std::int64_t>(_lastMapSize.load(std::memory_order_relaxed)))
			.Field("cached_c2_hits", static_cast<std::int64_t>(hits))
			.Field("cached_c2_refreshes", static_cast<std::int64_t>(refreshes))
			.Dimensions("mask", _lastWidth.load(std::memory_order_relaxed), _lastHeight.load(std::memory_order_relaxed));
		cs::render::profiling::CollectPassTimings(a_sink, *this);
	}

	std::span<const FeatureDebugView> PhysicalShadows::GetDebugViews() const noexcept
	{
		static constexpr std::array views{
			FeatureDebugView{ .id = "visibility", .label = "Shadow visibility (fullscreen)", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "cascades", .label = "Cascade index & blend (fullscreen)", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "penumbra", .label = "Physical penumbra width (fullscreen)", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ .id = "tiles", .label = "8x8 Tile early-out classification (fullscreen)", .kind = FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{
				.id = "mask_preview",
				.label = "Shadow mask preview",
				.kind = FeatureDebugViewKind::kTexturePreview,
				.textureProvider = [](const Feature& a_feature) {
					return static_cast<const PhysicalShadows&>(a_feature).GetMaskPreviewTexture();
				} }
		};
		return views;
	}

	void PhysicalShadows::SetDebugView(std::string_view a_view) noexcept
	{
		std::uint32_t mode = 0u;
		bool preview = false;
		if (a_view == "visibility")
			mode = 1u;
		else if (a_view == "cascades")
			mode = 2u;
		else if (a_view == "penumbra")
			mode = 3u;
		else if (a_view == "tiles")
			mode = 4u;
		else if (a_view == "mask_preview")
			preview = true;
		_uiDebugView.store(mode, std::memory_order_release);
		_previewEnabled.store(preview, std::memory_order_release);
	}

	FeatureDebugTexture PhysicalShadows::GetMaskPreviewTexture() const
	{
		FeatureDebugTexture result{ .unavailableText = "PhysicalShadows mask not allocated." };
		if (!_previewEnabled.load(std::memory_order_acquire) || !_shadowMask || !_shadowMask->srv || _allocWidth == 0u || _allocHeight == 0u)
			return result;
		result.texture = _shadowMask->srv.get();
		result.width = _allocWidth;
		result.height = _allocHeight;
		return result;
	}
}
