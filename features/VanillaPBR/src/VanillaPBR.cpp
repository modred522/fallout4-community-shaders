#include "VanillaPBR.h"

#include "DynamicCubemaps.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "PbrMaterialRegistry.h"
#include "Render/Annotation.h"
#include "Render/Engine.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/FrameBindings.h"
#include "Render/GBufferViews.h"
#include "Render/ObjectLOD.h"
#include "Render/OverlayShape.h"
#include "Render/PrepassExtraTargets.h"
#include "Render/PrepassTechnique.h"
#include "Render/RenderExtents.h"
#include "Render/RenderHooks.h"
#include "Render/RendererContext.h"
#include "Render/ShaderObservers.h"
#include "Render/ShaderSubclassHooks.h"
#include "Render/SharedData.h"
#include "Render/SharedDataLayout.h"
#include "Render/SubstrateSlots.h"
#include "Telemetry/Telemetry.h"

#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSLightingShaderMaterialLandscape.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSRenderPass.h"
#include "RE/N/NiRTTI.h"

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <filesystem>

namespace cs::features
{
	namespace
	{
		constexpr std::array kDebugViews{
			FeatureDebugView{ "pbr-basecolor", "Unified PBR: BaseColor (linear)", FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ "pbr-roughness", "Unified PBR: Roughness", FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ "pbr-metallic", "Unified PBR: Metallic", FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ "pbr-ao", "Unified PBR: Material AO", FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ "pbr-model", "Unified PBR: Shading Model", FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ "pbr-ibl", "Unified PBR: Specular IBL + SSR", FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ "pbr-f0", "Unified PBR: Dielectric F0 (x6.25)", FeatureDebugViewKind::kFullscreen }
		};

		constexpr const wchar_t* kPbrOverridesDir = L"Data\\PBRMaterials";

		// Height lives in _s / *_orm.dds alpha, so only formats that store alpha can carry it.
		[[nodiscard]] bool HasAlphaChannel(DXGI_FORMAT a_format) noexcept
		{
			switch (a_format) {
			case DXGI_FORMAT_BC2_UNORM:
			case DXGI_FORMAT_BC2_UNORM_SRGB:
			case DXGI_FORMAT_BC3_UNORM:
			case DXGI_FORMAT_BC3_UNORM_SRGB:
			case DXGI_FORMAT_BC7_UNORM:
			case DXGI_FORMAT_BC7_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
				return true;
			default:
				return false;
			}
		}

		// FO4: _s / *_orm.dds alpha format + async mip-2 height-variance probe marks parallax eligibility;
		// skips non-POM pass flags (grass/alpha-test/skin/hair/eye/face/LOD), decals/overlays, and 4K texture packs
		// whose BC7/BC3 _s.dds stores a flat constant alpha.
		bool IsParallaxEligible(engine::PrepassDrawContext& a_draw) noexcept
		{
			auto* pass = a_draw.pass;
			if (!pass || a_draw.InObjectLOD() || engine::IsOverlayShape(pass))
				return false;
			constexpr std::uint32_t kNonPomFlags =
				engine::prepass_technique::kLandscape |
				engine::prepass_technique::kLodLandscape |
				engine::prepass_technique::kModelSpaceNormals |
				engine::prepass_technique::kGrass |
				engine::prepass_technique::kAlphaTest |
				engine::prepass_technique::kSkinTint |
				engine::prepass_technique::kHair |
				engine::prepass_technique::kEye |
				engine::prepass_technique::kFace |
				engine::prepass_technique::kTessellateDispHeight |
				engine::prepass_technique::kDismembermentMeatCuff |
				engine::prepass_technique::kPipboyScreen |
				engine::prepass_technique::kMenuScreen;
			if ((pass->passEnum & kNonPomFlags) != 0u)
				return false;
			const auto* property = netimmerse_cast<RE::BSLightingShaderProperty*>(pass->GetShaderProperty());
			const auto* material = property ? static_cast<const RE::BSLightingShaderMaterialBase*>(property->material) : nullptr;
			if (!material || !HasAlphaChannel(engine::GetTextureFormat(material->smoothnessSpecMaskTexture.get())))
				return false;
			if (auto* pbr = VanillaPBR::GetSingleton()) {
				return pbr->TerrainTextureHasRealHeight(material->smoothnessSpecMaskTexture.get());
			}
			return true;
		}

		void PrepassSetupObserver(RE::BSShader* a_shader, RE::BSRenderPass* a_pass) noexcept
		{
			VanillaPBR::GetSingleton()->OnPrepassSetupGeometry(a_shader, a_pass);
		}

		void PrepassRestoreObserver(RE::BSShader* a_shader, RE::BSRenderPass* a_pass) noexcept
		{
			VanillaPBR::GetSingleton()->OnPrepassRestoreGeometry(a_shader, a_pass);
		}
	}

	VanillaPBR* VanillaPBR::GetSingleton()
	{
		static VanillaPBR instance;
		return &instance;
	}

	bool VanillaPBR::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	void VanillaPBR::Load()
	{
		if (!engine::RegisterFeatureShaderBindings(*this, [this](engine::ShaderReplacementRegistration& registration) {
				using Target = engine::ShaderInjectionTarget;
				if (registration.targetId == Target::kBsdfComposite)
					registration.bind = [this](ID3D11DeviceContext* a_context) { BindCompositeInputs(a_context); };
				else if (registration.targetId == Target::kBsdfLight || registration.targetId == Target::kDfTiledLighting)
					registration.bind = [this](ID3D11DeviceContext* a_context) { BindDirectInputs(a_context); };
				else if (registration.targetId == Target::kDeferredPrepass)
					registration.bind = [this](ID3D11DeviceContext* a_context) { BindPrepassInputs(a_context); };
			})) {
			FailLoad("Unified PBR shader contribution registration failed.");
			return;
		}
		if (!engine::RegisterPrepassExtraTarget(*this, { .name = "VanillaPBR/ParallaxShadow", .rtvSlot = cs::render::kParallaxShadowTargetSlot, .format = DXGI_FORMAT_R8_UNORM, .clear = { 1, 1, 1, 1 }, .publishSlot = cs::render::kParallaxShadowSlot, .active = [this] { return ParallaxShadowsActive(); } }))
			Log()->warn("Unified PBR parallax shadow target unavailable; parallax soft shadows disabled.");
		if (!engine::RegisterPrepassDrawClassifier(*this, engine::PrepassLaneComponent::kZ, &IsParallaxEligible))
			Log()->warn("Unified PBR parallax draw classifier unavailable; object parallax disabled.");
		if (!engine::RegisterPrepassDrawValueClassifier(*this, engine::PrepassLaneComponent::kW, &vanilla_pbr::PbrMaterialRegistry::ClassifyDraw))
			Log()->warn("Unified PBR prepass lane classifier unavailable; L1/L2 ORM/JSON classification disabled.");
		if (!engine::RegisterPreDeferredComposite(*this, [this] { OnPreDeferredComposite(); }))
			Log()->warn("Unified PBR pre-composite albedo snapshot hook unavailable.");
		try {
			engine::ObserveShaderGeometry(engine::ShaderInjectionTarget::kDeferredPrepass, { &PrepassSetupObserver, &PrepassRestoreObserver });
		} catch (const std::exception& e) {
			Log()->warn("Unified PBR landscape geometry observer unavailable ({}); terrain stays L0.", e.what());
		}
		vanilla_pbr::PbrMaterialRegistry::GetSingleton()->ScanDirectory(std::filesystem::path(kPbrOverridesDir), Log());
		_registrationsReady.store(true, std::memory_order_release);
	}

	void VanillaPBR::EnsureTerrainLayerBuffers(ID3D11Device* a_device)
	{
		if (!a_device)
			return;
		if (!_terrainLayerZeroCB) {
			const TerrainPbrLayerCB zero{};
			const D3D11_BUFFER_DESC desc{
				.ByteWidth = sizeof(TerrainPbrLayerCB),
				.Usage = D3D11_USAGE_IMMUTABLE,
				.BindFlags = D3D11_BIND_CONSTANT_BUFFER
			};
			const D3D11_SUBRESOURCE_DATA init{ .pSysMem = &zero };
			if (SUCCEEDED(a_device->CreateBuffer(&desc, &init, _terrainLayerZeroCB.put())))
				cs::render::annotation::SetName(_terrainLayerZeroCB.get(), "VanillaPBR/TerrainLayerZero.CB");
		}
		if (!_terrainLayerDynamicCB) {
			const D3D11_BUFFER_DESC desc{
				.ByteWidth = sizeof(TerrainPbrLayerCB),
				.Usage = D3D11_USAGE_DYNAMIC,
				.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
				.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE
			};
			if (SUCCEEDED(a_device->CreateBuffer(&desc, nullptr, _terrainLayerDynamicCB.put())))
				cs::render::annotation::SetName(_terrainLayerDynamicCB.get(), "VanillaPBR/TerrainLayerDraw.CB");
		}
		if (!_terrainAlphaProbeCS) {
			// Probes both lowest-mip mean (< 254.5/255 matching DFPrepass::HeightScaleOf) AND 16 golden-ratio
			// samples at mip 2 for real height relief (maxA - minA > 2.5/255), cleanly rejecting 4K texture packs
			// whose BC7/BC3 _s.dds carries flat constant alpha (0.0, 0.5, or quantized 1.0) while keeping periodic
			// brick/plank/cobble heightmaps 100% intact!
			static constexpr char kProbeHlsl[] =
				"Texture2D<float4> SrcTex : register(t0);\n"
				"SamplerState LinearClamp : register(s0);\n"
				"RWTexture2D<unorm float> OutAlpha : register(u0);\n"
				"cbuffer ProbeCB : register(b0) { uint Slot; uint3 Pad; };\n"
				"[numthreads(1, 1, 1)]\n"
				"void main() {\n"
				"    uint w = 0, h = 0, mips = 1;\n"
				"    SrcTex.GetDimensions(0, w, h, mips);\n"
				"    if ((max(w, h) >> (mips - 1u)) > 4u) {\n"
				"        OutAlpha[int2(Slot & 255u, 0)] = 0.0;\n"
				"        return;\n"
				"    }\n"
				"    float meanA = SrcTex.SampleLevel(LinearClamp, 0.5, mips - 1u).a;\n"
				"    if (meanA >= 254.5 / 255.0) {\n"
				"        OutAlpha[int2(Slot & 255u, 0)] = 0.0;\n"
				"        return;\n"
				"    }\n"
				"    uint probeMip = min(2u, mips - 1u);\n"
				"    float minA = 1.0;\n"
				"    float maxA = 0.0;\n"
				"    [unroll] for (uint i = 0u; i < 16u; ++i) {\n"
				"        float2 uv = float2(frac(0.5 + float(i) * 0.754877666), frac(0.5 + float(i) * 0.569840291)) * 0.94 + 0.03;\n"
				"        float a = SrcTex.SampleLevel(LinearClamp, uv, probeMip).a;\n"
				"        minA = min(minA, a);\n"
				"        maxA = max(maxA, a);\n"
				"    }\n"
				"    OutAlpha[int2(Slot & 255u, 0)] = ((maxA - minA) > (2.5 / 255.0)) ? 1.0 : 0.0;\n"
				"}\n";
			Microsoft::WRL::ComPtr<ID3DBlob> bc;
			if (SUCCEEDED(D3DCompile(kProbeHlsl, sizeof(kProbeHlsl) - 1, "TerrainAlphaProbeCS", nullptr, nullptr,
					"main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, bc.GetAddressOf(), nullptr)) &&
				bc) {
				if (SUCCEEDED(a_device->CreateComputeShader(bc->GetBufferPointer(), bc->GetBufferSize(), nullptr, _terrainAlphaProbeCS.put()))) {
					cs::render::annotation::SetName(_terrainAlphaProbeCS.get(), "VanillaPBR/TerrainAlphaProbe.CS");
				}
			}
			const D3D11_BUFFER_DESC cbDesc{
				.ByteWidth = 16u,
				.Usage = D3D11_USAGE_DYNAMIC,
				.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
				.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE
			};
			(void)a_device->CreateBuffer(&cbDesc, nullptr, _terrainAlphaProbeCB.put());
			const D3D11_TEXTURE2D_DESC texDesc{
				.Width = 256u,
				.Height = 1u,
				.MipLevels = 1u,
				.ArraySize = 1u,
				.Format = DXGI_FORMAT_R8_UNORM,
				.SampleDesc = { 1u, 0u },
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_UNORDERED_ACCESS
			};
			if (SUCCEEDED(a_device->CreateTexture2D(&texDesc, nullptr, _terrainAlphaProbeTex.put()))) {
				(void)a_device->CreateUnorderedAccessView(_terrainAlphaProbeTex.get(), nullptr, _terrainAlphaProbeUAV.put());
			}
			auto stDesc = texDesc;
			stDesc.Usage = D3D11_USAGE_STAGING;
			stDesc.BindFlags = 0u;
			stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			(void)a_device->CreateTexture2D(&stDesc, nullptr, _terrainAlphaProbeStaging.put());
		}
	}

	void VanillaPBR::UpdateTerrainAlphaProbes(ID3D11DeviceContext* a_context) noexcept
	{
		if (!a_context || !_terrainAlphaProbeCS || !_terrainAlphaProbeCB || !_terrainAlphaProbeUAV || !_terrainAlphaProbeStaging)
			return;
		if (_terrainProbePending) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(a_context->Map(_terrainAlphaProbeStaging.get(), 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) {
				const auto* row = static_cast<const std::uint8_t*>(mapped.pData);
				for (std::size_t i = 0; i < _inFlightTerrainProbes.size() && i < 256u; ++i) {
					// Probe outputs 1.0 (255) when real height variance exists, 0.0 (0) when flat/opaque/no-height.
					_terrainAlphaCache[_inFlightTerrainProbes[i]] = (row[i] >= 128u) ? TerrainAlphaState::kHasHeight : TerrainAlphaState::kNoHeight;
				}
				a_context->Unmap(_terrainAlphaProbeStaging.get(), 0u);
				_inFlightTerrainProbes.clear();
				_terrainProbePending = false;
			}
		}
		if (_terrainProbePending || _pendingTerrainProbes.empty())
			return;
		auto* samp = render::GetLinearClampSampler();
		if (!samp)
			return;

		const std::size_t count = (std::min<std::size_t>)(_pendingTerrainProbes.size(), 256u);
		_inFlightTerrainProbes.clear();
		_inFlightTerrainProbes.reserve(count);
		{
			engine::ComputeOMScope scope(a_context, 1u, 1u, 1u, 1u);
			ID3D11Buffer* cb = _terrainAlphaProbeCB.get();
			ID3D11UnorderedAccessView* uav = _terrainAlphaProbeUAV.get();
			a_context->CSSetShader(_terrainAlphaProbeCS.get(), nullptr, 0u);
			a_context->CSSetConstantBuffers(0u, 1u, &cb);
			a_context->CSSetSamplers(0u, 1u, &samp);
			a_context->CSSetUnorderedAccessViews(0u, 1u, &uav, nullptr);
			for (std::size_t i = 0; i < count; ++i) {
				auto& [key, srv] = _pendingTerrainProbes[i];
				if (!srv)
					continue;
				const std::uint32_t cbData[4]{ static_cast<std::uint32_t>(_inFlightTerrainProbes.size()), 0u, 0u, 0u };
				if (SUCCEEDED(engine::WriteDiscard(a_context, _terrainAlphaProbeCB.get(), cbData))) {
					ID3D11ShaderResourceView* s = srv.get();
					a_context->CSSetShaderResources(0u, 1u, &s);
					a_context->Dispatch(1u, 1u, 1u);
					_inFlightTerrainProbes.push_back(key);
				}
			}
			ID3D11ShaderResourceView* nullSrv = nullptr;
			ID3D11UnorderedAccessView* nullUav = nullptr;
			a_context->CSSetShaderResources(0u, 1u, &nullSrv);
			a_context->CSSetUnorderedAccessViews(0u, 1u, &nullUav, nullptr);
			a_context->CSSetShader(nullptr, nullptr, 0u);
		}
		_pendingTerrainProbes.erase(_pendingTerrainProbes.begin(), _pendingTerrainProbes.begin() + static_cast<std::ptrdiff_t>(count));
		if (!_inFlightTerrainProbes.empty()) {
			a_context->CopyResource(_terrainAlphaProbeStaging.get(), _terrainAlphaProbeTex.get());
			_terrainProbePending = true;
		}
	}

	bool VanillaPBR::TerrainTextureHasRealHeight(const RE::NiTexture* a_specTex) noexcept
	{
		if (!a_specTex || !HasAlphaChannel(engine::GetTextureFormat(a_specTex)))
			return false;
		const auto* rt = a_specTex->rendererTexture;
		auto* srv = rt ? reinterpret_cast<ID3D11ShaderResourceView*>(rt->srView) : nullptr;
		if (!srv || !_terrainAlphaProbeCS)
			return true;
		if (_terrainAlphaCache.size() > 8192u) {
			_terrainAlphaCache.clear();
		}
		if (const auto it = _terrainAlphaCache.find(srv); it != _terrainAlphaCache.end()) {
			return it->second != TerrainAlphaState::kNoHeight;
		}
		_terrainAlphaCache.emplace(srv, TerrainAlphaState::kPending);
		if (_pendingTerrainProbes.size() < 256u) {
			winrt::com_ptr<ID3D11ShaderResourceView> ref;
			ref.copy_from(srv);
			_pendingTerrainProbes.emplace_back(srv, std::move(ref));
		}
		return true;  // Conservative default during 2-frame async probe -> zero visual pop!
	}

	void VanillaPBR::OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device)
	{
		_device = a_device;
		if (_registrationsReady.load(std::memory_order_acquire)) {
			vanilla_pbr::PbrMaterialRegistry::GetSingleton()->EnsureGpuBuffer(a_device, Log());
			EnsureTerrainLayerBuffers(a_device);
		}
	}

	void VanillaPBR::OnEnabledChanged(bool a_enabled) noexcept
	{
		if (!a_enabled)
			_releaseGpuResources.store(true, std::memory_order_release);
	}

	void VanillaPBR::OnPrepassSetupGeometry(RE::BSShader*, RE::BSRenderPass* a_pass) noexcept
	{
		_activeTerrainLayerCB = _terrainLayerZeroCB.get();
		if (!a_pass || !IsEnabled() || !IsInjectionOperational() || !_terrainLayerDynamicCB)
			return;
		const std::uint32_t e = a_pass->passEnum;
		if ((e & engine::prepass_technique::kLandscape) == 0u || (e & engine::prepass_technique::kLodLandscape) != 0u)
			return;

		const auto* property = netimmerse_cast<RE::BSLightingShaderProperty*>(a_pass->GetShaderProperty());
		auto* baseMat = property ? static_cast<RE::BSLightingShaderMaterialBase*>(property->material) : nullptr;
		if (!baseMat)
			return;

		const auto feature = baseMat->GetFeature();
		const bool isLandscapeMat =
			feature == RE::BSShaderMaterial::Feature::kLandscape ||
			feature == RE::BSShaderMaterial::Feature::kLODLandscapeBlend;
		if (!isLandscapeMat)
			return;

		const auto* landMat = static_cast<const RE::BSLightingShaderMaterialLandscape*>(baseMat);
		TerrainPbrLayerCB cb{};
		const RE::NiTexture* specTex[4]{
			baseMat->smoothnessSpecMaskTexture.get(),
			landMat->landscapeSpecularTexture[0].get(),
			landMat->landscapeSpecularTexture[1].get(),
			landMat->landscapeSpecularTexture[2].get()
		};
		const RE::NiTexture* diffTex[4]{
			baseMat->diffuseTexture.get(),
			landMat->landscapeDiffuseTexture[0].get(),
			landMat->landscapeDiffuseTexture[1].get(),
			landMat->landscapeDiffuseTexture[2].get()
		};

		bool anyNonZero = false;
		for (std::size_t i = 0; i < 4; ++i) {
			if (!specTex[i] && !diffTex[i])
				continue;
			const float code = vanilla_pbr::PbrMaterialRegistry::ClassifyLandscapeLayer(specTex[i], diffTex[i]);
			const float hasHeight = TerrainTextureHasRealHeight(specTex[i]) ? 1.0f : 0.0f;
			cb.LayerCodes[i] = code;
			cb.LayerHasHeight[i] = hasHeight;
			if (code != 0.0f || hasHeight != 0.0f)
				anyNonZero = true;
		}
		if (!anyNonZero)
			return;

		auto* context = engine::GetImmediateContext();
		if (!context)
			return;
		if (!_hasLastTerrainLayerCB || std::memcmp(&_lastTerrainLayerCB, &cb, sizeof(TerrainPbrLayerCB)) != 0) {
			if (FAILED(engine::WriteDiscard(context, _terrainLayerDynamicCB.get(), cb)))
				return;
			_lastTerrainLayerCB = cb;
			_hasLastTerrainLayerCB = true;
		}
		_activeTerrainLayerCB = _terrainLayerDynamicCB.get();
	}

	void VanillaPBR::OnPrepassRestoreGeometry(RE::BSShader*, RE::BSRenderPass*) noexcept
	{
		_activeTerrainLayerCB = _terrainLayerZeroCB.get();
	}

	void VanillaPBR::Prepass()
	{
		auto* context = engine::GetImmediateContext();
		if (!context)
			return;
		auto* registry = vanilla_pbr::PbrMaterialRegistry::GetSingleton();
		if (_releaseGpuResources.exchange(false, std::memory_order_acq_rel)) {
			registry->ReleaseGpu();
			_albedoSnapshotSRV = nullptr;
			_albedoSnapshotTex = nullptr;
			_albedoSnapW = 0u;
			_albedoSnapH = 0u;
			_albedoSnapFmt = DXGI_FORMAT_UNKNOWN;
			_terrainAlphaCache.clear();
			_pendingTerrainProbes.clear();
			_inFlightTerrainProbes.clear();
			_terrainProbePending = false;
		}
		if (IsEnabled()) {
			UpdateTerrainAlphaProbes(context);
		}
		if (_reloadOverridesQueued.exchange(false, std::memory_order_acq_rel)) {
			registry->ScanDirectory(std::filesystem::path(kPbrOverridesDir), Log());
			if (_device)
				registry->EnsureGpuBuffer(_device, Log());
		}

		ID3D11ShaderResourceView* overrideSrv = nullptr;
		if (IsEnabled() && _device) {
			registry->EnsureGpuBuffer(_device, Log());
			overrideSrv = registry->GetSRV();
		}
		_overrideSrv.store(overrideSrv, std::memory_order_release);
		engine::BindFrameShaderResources(context, engine::ShaderStage::kPixel, cs::render::kPbrMaterialOverridesSlot, 1, &overrideSrv);
	}

	void VanillaPBR::BindPrepassInputs(ID3D11DeviceContext* a_context) const
	{
		engine::BindPrepassExtraTargets(a_context);
		auto* overrides = _overrideSrv.load(std::memory_order_acquire);
		engine::BindInjectionShaderResources(a_context, cs::render::kPbrMaterialOverridesSlot.first, 1, &overrides);
		ID3D11Buffer* layerCb = _activeTerrainLayerCB ? _activeTerrainLayerCB : _terrainLayerZeroCB.get();
		if (layerCb)
			engine::BindInjectionConstantBuffers(a_context, cs::render::kTerrainPbrLayerSlot.first, 1, &layerCb);
	}

	void VanillaPBR::BindDirectInputs(ID3D11DeviceContext* a_context) const
	{
		using RE::BSGraphics::RenderTargetID;
		// The light passes run after the prepass, so the target is no longer an RTV.
		auto* environment = engine::GetRenderTargetSRV(RenderTargetID::kGBufferEnvironment);
		engine::BindInjectionShaderResources(a_context, cs::render::kVanillaPbrEnvironmentSlot.first, 1, &environment);
		engine::BindGBufferViews(a_context);
	}

	void VanillaPBR::OnPreDeferredComposite()
	{
		if (!IsEnabled() || !_device)
			return;
		auto* context = engine::GetImmediateContext();
		auto* albedoTex = engine::GetRenderTargetTexture(RE::BSGraphics::RenderTargetID::kGBufferAlbedoSpecular);
		auto* albedoSrv = engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferAlbedoSpecular);
		if (!context || !albedoTex || !albedoSrv)
			return;

		D3D11_TEXTURE2D_DESC srcDesc{};
		albedoTex->GetDesc(&srcDesc);
		D3D11_SHADER_RESOURCE_VIEW_DESC srcSrvDesc{};
		albedoSrv->GetDesc(&srcSrvDesc);

		const auto renderExt = render::GetRenderResolution().render;
		const UINT snapW = (srcDesc.SampleDesc.Count == 1u && renderExt.IsValid()) ? (std::min)(renderExt.width, srcDesc.Width) : srcDesc.Width;
		const UINT snapH = (srcDesc.SampleDesc.Count == 1u && renderExt.IsValid()) ? (std::min)(renderExt.height, srcDesc.Height) : srcDesc.Height;

		if (!_albedoSnapshotTex || _albedoSnapW != snapW || _albedoSnapH != snapH || _albedoSnapFmt != srcDesc.Format) {
			_albedoSnapshotSRV = nullptr;
			_albedoSnapshotTex = nullptr;
			D3D11_TEXTURE2D_DESC dstDesc = srcDesc;
			dstDesc.Width = snapW;
			dstDesc.Height = snapH;
			dstDesc.MipLevels = 1u;
			dstDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			dstDesc.MiscFlags = 0u;
			dstDesc.CPUAccessFlags = 0u;
			dstDesc.Usage = D3D11_USAGE_DEFAULT;
			if (FAILED(_device->CreateTexture2D(&dstDesc, nullptr, _albedoSnapshotTex.put())))
				return;
			if (FAILED(_device->CreateShaderResourceView(_albedoSnapshotTex.get(), &srcSrvDesc, _albedoSnapshotSRV.put()))) {
				_albedoSnapshotTex = nullptr;
				return;
			}
			_albedoSnapW = snapW;
			_albedoSnapH = snapH;
			_albedoSnapFmt = srcDesc.Format;
		}
		if (snapW == srcDesc.Width && snapH == srcDesc.Height) {
			context->CopyResource(_albedoSnapshotTex.get(), albedoTex);
		} else {
			const D3D11_BOX box{ 0u, 0u, 0u, snapW, snapH, 1u };
			context->CopySubresourceRegion(_albedoSnapshotTex.get(), 0u, 0u, 0u, 0u, albedoTex, 0u, &box);
		}
	}

	void VanillaPBR::BindCompositeInputs(ID3D11DeviceContext* a_context) const
	{
		engine::BindGBufferViews(a_context);
		if (_albedoSnapshotSRV) {
			auto* snap = _albedoSnapshotSRV.get();
			engine::BindInjectionShaderResources(a_context, cs::render::kGBufferViewSlot.first, 1, &snap);
		}
		auto* environment = engine::GetRenderTargetSRV(RE::BSGraphics::RenderTargetID::kGBufferEnvironment);
		engine::BindInjectionShaderResources(a_context, cs::render::kVanillaPbrEnvironmentSlot.first, 1, &environment);
	}

	bool VanillaPBR::ParallaxShadowsActive() const noexcept
	{
		return IsInjectionOperational() && IsEnabled() && _settings.EnableShadows &&
		       (_settings.EnableParallax || _settings.EnableTerrain);
	}

	bool VanillaPBR::ValidateInjectionPrerequisites(std::string& a_error)
	{
		return RequireSharedData(a_error, "Unified PBR & Parallax requires shared b6/b7 substrate");
	}

	void VanillaPBR::WriteSharedData(render::SharedFeatureDataCB& a_feature, render::FO4SharedDataCB& a_fo4)
	{
		if (!IsInjectionOperational())
			return;
		auto& parallax = a_feature.extendedMaterialSettings;
		parallax.EnableParallax = _settings.EnableParallax ? 1u : 0u;
		parallax.EnableTerrainParallax = _settings.EnableTerrain ? 1u : 0u;
		parallax.EnableHeightBlending = _settings.EnableHeightBlending ? 1u : 0u;
		parallax.EnableShadows = _settings.EnableShadows ? 1u : 0u;
		parallax.EnableParallaxWarpingFix = _settings.EnableParallaxWarpingFix ? 1u : 0u;

		const auto* dc = DynamicCubemaps::GetSingleton();
		const bool environmentReady = dc->GetReflectionsSRV() != nullptr || dc->GetEnvironmentSRV() != nullptr;
		_liveEnvironmentReady = environmentReady;

		const auto* registry = vanilla_pbr::PbrMaterialRegistry::GetSingleton();
		const std::uint32_t overrideCount = registry->OverrideCount();

		std::uint32_t pbrFlags = 1u << 0;  // Unified PBR is always active when PBR & Parallax is enabled.
		if (overrideCount > 0u && registry->GetSRV() != nullptr)
			pbrFlags |= 1u << 1;
		if (_settings.SplitScreen)
			pbrFlags |= 1u << 2;
		if (environmentReady)
			pbrFlags |= 1u << 3;
		if (_settings.EnableEyeSpecialHandling)
			pbrFlags |= 1u << 4;
		if (_settings.EnableShadingModels)
			pbrFlags |= 1u << 5;

		a_fo4.PBRParams0 = {
			std::clamp(_settings.VanillaMetalnessScale, 0.0f, 2.0f),
			std::clamp(_settings.RoughnessMultiplier, 0.25f, 2.0f),
			std::clamp(_settings.IndirectSpecularScale, 0.0f, 2.0f),
			std::bit_cast<float>(pbrFlags)
		};
		a_fo4.PBRParams1 = {
			std::clamp(_settings.SplitPosition, 0.0f, 1.0f),
			0.04f,
			std::bit_cast<float>(_pbrDebugMode.load(std::memory_order_relaxed)),
			std::bit_cast<float>(overrideCount)
		};
	}

	void VanillaPBR::DrawSettings()
	{
		using namespace vanilla_pbr;
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		if (const ui::Section section{ "vanilla-pbr-unified", "Unified PBR (Metallic-Roughness)" }; section) {
			field(&Settings::VanillaMetalnessScale, { .help = "Scales the inferred metallic weight for vanilla envmap materials." });
			field(&Settings::RoughnessMultiplier, { .help = "Global roughness multiplier on unified PBR surfaces (1.0 = physical baseline)." });
			field(&Settings::IndirectSpecularScale, { .help = "Scales unified Split-Sum EnvBRDF + SSR/DynamicCubemaps indirect specular intensity (1.0 = physical baseline)." });
			field(&Settings::EnableEyeSpecialHandling, { .help = "Preserves dedicated cornea shading (F0 = 0.027, roughness = 0.10) on character eyes." });
			field(&Settings::EnableShadingModels, { .help = "Enables Phase P2 ClearCoat (car/lacquer), Fuzz/Cloth (velvet/moss), and Subsurface (jade/wax) PBR models." });
		}
		if (const ui::Section section{ "vanilla-pbr-parallax", "Parallax & Height Mapping" }; section) {
			field(&Settings::EnableParallax);
			field(&Settings::EnableTerrain);
			field(&Settings::EnableHeightBlending);
			field(&Settings::EnableShadows);
			field(&Settings::EnableParallaxWarpingFix);
		}
		if (const ui::Section section{ "vanilla-pbr-comparison", "Split-Screen Comparison", ui::Collapsible{} }; section) {
			field(&Settings::SplitScreen, { .help = "Stock Fallout 4 on the left; Unified PBR & Parallax on the right." });
			field(&Settings::SplitPosition);
		}
	}

	std::optional<float> VanillaPBR::SplitScreenPosition() const noexcept
	{
		if (!IsActive() || !IsEnabled() || !_settings.SplitScreen)
			return std::nullopt;
		return std::clamp(_settings.SplitPosition, 0.0f, 1.0f);
	}

	std::span<const FeatureDebugView> VanillaPBR::GetDebugViews() const noexcept { return kDebugViews; }
	void VanillaPBR::SetDebugView(std::string_view a_view) noexcept
	{
		const std::uint32_t pbrMode =
			a_view == "pbr-basecolor" ? 1u :
			a_view == "pbr-roughness" ? 2u :
			a_view == "pbr-metallic"  ? 3u :
			a_view == "pbr-ao"        ? 4u :
			a_view == "pbr-model"     ? 5u :
			a_view == "pbr-ibl"       ? 6u :
			a_view == "pbr-f0"        ? 7u :
										0u;
		_pbrDebugMode.store(pbrMode, std::memory_order_relaxed);
	}
	FullscreenDebugData VanillaPBR::GetFullscreenDebugData() const noexcept
	{
		return { .owner = FullscreenDebugOwner::VanillaPBR, .mode = _pbrDebugMode.load() };
	}
	void VanillaPBR::CollectTelemetry(telemetry::Sink& a_sink) const
	{
		const auto* registry = vanilla_pbr::PbrMaterialRegistry::GetSingleton();
		a_sink.Field("unified_pbr_enabled", IsEnabled())
			.Field("pbr_json_overrides", registry->OverrideCount())
			.Field("pbr_l1_orm_draws", registry->L1OrmDraws())
			.Field("pbr_l2_json_draws", registry->L2JsonDraws())
			.Field("pbr_l1_landscape_layers", registry->L1LandscapeLayers())
			.Field("pbr_l2_landscape_layers", registry->L2LandscapeLayers())
			.Field("live_environment_ready", _liveEnvironmentReady.load())
			.Field("injection_operational", IsInjectionOperational());
		engine::WritePrepassLaneTelemetry(a_sink, engine::PrepassLaneComponent::kZ, "parallax_eligible");
	}
	namespace
	{
		struct AutoRegister
		{
			AutoRegister() { FeatureManager::Get().Register(VanillaPBR::GetSingleton()); }
		};
		static AutoRegister _autoRegister;
	}
}
