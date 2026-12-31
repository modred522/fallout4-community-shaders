#include "Translucency.h"

#include "DynamicCubemaps.h"
#include "GlobalIllumination.h"
#include "LightLimitFix.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "PbrMaterialRegistry.h"
#include "Render/DerivedBlendStates.h"
#include "Render/Engine.h"
#include "Render/ForwardDraw.h"
#include "Render/FrameBuffer.h"
#include "Render/ShaderInjection.h"
#include "Render/ShaderObservers.h"
#include "Render/SubstrateSlots.h"
#include "ScreenSpaceReflections.h"
#include "Telemetry/Telemetry.h"
#include "VanillaPBR.h"

#include "RE/B/BSEffectShaderMaterial.h"
#include "RE/B/BSEffectShaderProperty.h"
#include "RE/B/BSGeometry.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSRenderPass.h"
#include "RE/N/NiAlphaProperty.h"
#include "RE/N/NiRTTI.h"

#include <algorithm>

namespace cs::features
{
	namespace
	{
		using namespace translucency;

		constexpr std::array kDebugViews{
			FeatureDebugView{ "translucency-model", "Glass: model (blue thin, green shell, red opaque, yellow solid, magenta fabric)", FeatureDebugViewKind::kFullscreen },
			FeatureDebugView{ "translucency-source", "Glass: material entry (blue vanilla, green PBR textures, yellow sidecar JSON)", FeatureDebugViewKind::kFullscreen }
		};

		constexpr auto kTarget = engine::ShaderInjectionTarget::kEffect;
		constexpr auto kLightingTarget = engine::ShaderInjectionTarget::kBsLighting;

		thread_local const RE::BSRenderPass* t_lightingPass = nullptr;

		void SetupLightingGeometry(RE::BSShader*, RE::BSRenderPass* a_pass) noexcept
		{
			t_lightingPass = a_pass;
		}

		void RestoreLightingGeometry(RE::BSShader*, RE::BSRenderPass*) noexcept
		{
			t_lightingPass = nullptr;
		}

		// Which model a stock blend state asks for.
		[[nodiscard]] Model GetModel(const D3D11_RENDER_TARGET_BLEND_DESC& a_blend) noexcept
		{
			if (!a_blend.BlendEnable)
				return Model::kOpaque;
			if (a_blend.SrcBlend != D3D11_BLEND_SRC_ALPHA || a_blend.BlendOp != D3D11_BLEND_OP_ADD)
				return Model::kStock;
			return a_blend.DestBlend == D3D11_BLEND_INV_SRC_ALPHA ? Model::kThin :
			       a_blend.DestBlend == D3D11_BLEND_ONE           ? Model::kCoat :
			                                                        Model::kStock;
		}

		// Phase P5-B (C-9): Flat thread-local pointer caches avoid per-draw ID3D11BlendState::GetDesc /
		// ID3D11RasterizerState::GetDesc virtual calls (FO4's stock blend/RS state objects live for process lifetime).
		[[nodiscard]] Model GetCachedBlendModel(ID3D11BlendState* a_blend) noexcept
		{
			if (!a_blend)
				return Model::kStock;
			struct Entry
			{
				ID3D11BlendState* ptr = nullptr;
				Model model = Model::kStock;
			};
			thread_local std::array<Entry, 32> t_cache{};
			thread_local std::size_t t_next = 0u;
			for (const auto& e : t_cache) {
				if (e.ptr == a_blend)
					return e.model;
			}
			D3D11_BLEND_DESC desc{};
			a_blend->GetDesc(&desc);
			const Model m = GetModel(desc.RenderTarget[0]);
			t_cache[t_next & 31u] = { a_blend, m };
			++t_next;
			return m;
		}

		[[nodiscard]] D3D11_CULL_MODE GetCachedCullMode(ID3D11RasterizerState* a_rs) noexcept
		{
			if (!a_rs)
				return D3D11_CULL_BACK;
			struct Entry
			{
				ID3D11RasterizerState* ptr = nullptr;
				D3D11_CULL_MODE cull = D3D11_CULL_BACK;
			};
			thread_local std::array<Entry, 32> t_cache{};
			thread_local std::size_t t_next = 0u;
			for (const auto& e : t_cache) {
				if (e.ptr == a_rs)
					return e.cull;
			}
			D3D11_RASTERIZER_DESC desc{};
			a_rs->GetDesc(&desc);
			t_cache[t_next & 31u] = { a_rs, desc.CullMode };
			++t_next;
			return desc.CullMode;
		}

		// framebuffer = Color + framebuffer * Transmittance, per channel.
		bool UseDualSource(D3D11_BLEND_DESC& a_desc)
		{
			auto& blend = a_desc.RenderTarget[0];
			const auto model = GetModel(blend);
			if (model != Model::kThin && model != Model::kCoat)
				return false;
			blend.SrcBlend = D3D11_BLEND_ONE;
			blend.DestBlend = D3D11_BLEND_SRC1_COLOR;
			// Dual-source blending has one target.
			a_desc.IndependentBlendEnable = FALSE;
			return true;
		}

		engine::DerivedBlendStates g_dualSource{ &UseDualSource, "Translucency/DualSource" };

		bool UseCullFront(D3D11_RASTERIZER_DESC& a_desc)
		{
			if (a_desc.CullMode == D3D11_CULL_FRONT)
				return false;
			a_desc.CullMode = D3D11_CULL_FRONT;
			return true;
		}

		bool UseCullBack(D3D11_RASTERIZER_DESC& a_desc)
		{
			if (a_desc.CullMode == D3D11_CULL_BACK)
				return false;
			a_desc.CullMode = D3D11_CULL_BACK;
			return true;
		}

		bool DisableDepthWrite(D3D11_DEPTH_STENCIL_DESC& a_desc)
		{
			if (a_desc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO)
				return false;
			a_desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
			return true;
		}

		engine::DerivedRasterizerStates g_cullFront{ &UseCullFront, "Translucency/CullFront" };
		engine::DerivedRasterizerStates g_cullBack{ &UseCullBack, "Translucency/CullBack" };
		engine::DerivedDepthStencilStates g_noDepthWrite{ &DisableDepthWrite, "Translucency/NoDepthWrite" };

		// Splits a stock-shader two-sided alpha-blended draw (e.g. BSLightingShader BGSM forward glass or non-world
		// inventory/Pip-Boy glass preview) into Pass 1 (CullFront back wall) -> Pass 2 (CullBack front wall) without Z-write.
		bool TrySplitNativeTwoSidedAlpha(
			ID3D11DeviceContext* a_context,
			ID3D11BlendState* a_blend,
			std::optional<bool> a_twoSidedOverride) noexcept
		{
			if (!a_context || !a_blend)
				return false;
			if (GetCachedBlendModel(a_blend) != Model::kThin)
				return false;

			winrt::com_ptr<ID3D11RasterizerState> rs;
			a_context->RSGetState(rs.put());
			if (!rs)
				return false;
			const D3D11_CULL_MODE cullMode = GetCachedCullMode(rs.get());
			const bool wantTwoPass = a_twoSidedOverride ? *a_twoSidedOverride : (cullMode == D3D11_CULL_NONE);
			if (!wantTwoPass) {
				if (a_twoSidedOverride && !*a_twoSidedOverride && cullMode == D3D11_CULL_NONE) {
					engine::CaptureShaderInjectionRasterizerState(a_context);
					a_context->RSSetState(g_cullBack.Get(rs.get()));
				}
				return false;
			}

			winrt::com_ptr<ID3D11DepthStencilState> dss;
			UINT stencilRef = 0u;
			a_context->OMGetDepthStencilState(dss.put(), &stencilRef);
			if (dss) {
				if (auto* noWrite = g_noDepthWrite.Get(dss.get()); noWrite != dss.get()) {
					engine::CaptureShaderInjectionDepthStencilState(a_context);
					a_context->OMSetDepthStencilState(noWrite, stencilRef);
				}
			}

			engine::CaptureShaderInjectionRasterizerState(a_context);
			a_context->RSSetState(g_cullFront.Get(rs.get()));
			return engine::BindInjectionSecondPass({ .context = a_context, .rasterizer = g_cullBack.Get(rs.get()) });
		}

		[[nodiscard]] std::string_view FileName(std::string_view a_path) noexcept
		{
			const auto slash = a_path.find_last_of("\\/");
			return slash == std::string_view::npos ? a_path : a_path.substr(slash + 1);
		}

		// "vertibird06_s.dds" is the specular map of "vertibird06_d.dds".
		[[nodiscard]] bool IsOwnSpecularMap(std::string_view a_mask, std::string_view a_base) noexcept
		{
			a_mask = FileName(a_mask);
			a_base = FileName(a_base);
			constexpr std::size_t kSuffix = 6;  // "_s.dds"
			if (a_mask.size() <= kSuffix || a_mask.size() != a_base.size())
				return false;
			const auto same = [](std::string_view a, std::string_view b) {
				return std::ranges::equal(a, b, [](char x, char y) {
					const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
					return lower(x) == lower(y);
				});
			};
			const auto stem = a_mask.size() - kSuffix;
			return same(a_mask.substr(stem), "_s.dds") && same(a_base.substr(stem), "_d.dds") && same(a_mask.substr(0, stem), a_base.substr(0, stem));
		}

		// The split screen divides opaque surfaces by the pixel; a glass draw belongs to the side its center is on.
		[[nodiscard]] bool IsLeftOfSplit(const render::forward_draw::Draw& a_draw) noexcept
		{
			const auto split = VanillaPBR::GetSingleton()->SplitScreenPosition();
			const auto camera = split ? engine::GetCapturedWorldCameraRecord() : std::nullopt;
			const auto* geometry = a_draw.pass->GetGeometry();
			if (!camera || !geometry)
				return false;
			constexpr render::Extent kGrid{ 4096, 4096 };
			const auto& center = geometry->worldBound.center;
			const auto rect = engine::ProjectSphereToPixelRect(*camera, { center.x, center.y, center.z }, 0.0f, kGrid);
			return rect && static_cast<float>(rect->x0) < *split * static_cast<float>(kGrid.width);
		}

		[[nodiscard]] float Smoothstep(float a_low, float a_high, float a_value) noexcept
		{
			const float t = std::clamp((a_value - a_low) / (a_high - a_low), 0.0f, 1.0f);
			return t * t * (3.0f - 2.0f * t);
		}
	}

	Translucency* Translucency::GetSingleton()
	{
		static Translucency instance;
		return &instance;
	}

	bool Translucency::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	bool Translucency::ValidateInjectionPrerequisites(std::string& a_error)
	{
		// One lighting for every surface: glass takes its lamps from the clusters, not from the effect shader's four lights.
		if (!LightLimitFix::GetSingleton()->IsLoaded()) {
			a_error = "Light Limit Fix is not loaded, so glass keeps its stock look";
			return false;
		}
		return RequireSharedData(a_error, "Glass needs the shared b4-b7 data");
	}

	void Translucency::Load()
	{
		// No define: the effect shader stays as it is, and chosen draws run the forward shader instead.
		if (!engine::RegisterReplacement({ .targetId = kTarget,
				.contributor = std::string(GetName()),
				.feature = this,
				.bind = [this](ID3D11DeviceContext* a_context) { Bind(a_context); } })) {
			FailLoad("The effect draws did not register.");
			return;
		}
		// Forward BSLightingShader (BGSM) alpha-blended two-sided meshes stay stock bytecode; bind-only callback splits
		// Pass 1 (CullFront back wall) -> Pass 2 (CullBack front wall) cleanly (verified in f4_decomp 0x27CE4E0).
		engine::ObserveShaderGeometry(kLightingTarget, { &SetupLightingGeometry, &RestoreLightingGeometry });
		if (!engine::RegisterReplacement({ .targetId = kLightingTarget,
				.contributor = std::string(GetName()),
				.feature = this,
				.bind = [this](ID3D11DeviceContext* a_context) { BindLighting(a_context); },
				.allowNativeBind = true })) {
			Log()->warn("BSLightingShader forward two-pass hook did not register; BGSM two-sided alpha stays single-pass.");
		}
		vanilla_pbr::PbrMaterialRegistry::GetSingleton()->EnsureScanned(L"Data\\PBRMaterials", Log());
		_registrationsReady.store(true, std::memory_order_release);
	}

	void Translucency::OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device)
	{
		if (!a_device)
			return;
		_drawBuffer.Create("Translucency.Draw");
		_secondPassBuffer.Create("Translucency.DrawPass2");
		engine::ShaderInjectionDefines defines{ { "PSHADER", "1" } };
		if (GlobalIllumination::GetSingleton()->IsLoaded())
			defines.emplace("GLOBAL_ILLUMINATION", "1");
		_shaders[0].emplace(kTarget, kForwardShader, defines);
		defines.emplace(kVertexColorDefine, "1");
		_shaders[1].emplace(kTarget, kForwardShader, defines);
		if (std::string error; !_background.CompileShaders(error))
			Log()->warn("{} Frosted and solid glass stay clear.", error);
	}

	bool Translucency::ReloadShaders(std::string& a_error)
	{
		return _background.CompileShaders(a_error);
	}

	void Translucency::OnEnabledChanged(bool a_enabled) noexcept
	{
		if (!a_enabled)
			_releaseGpuResources.store(true, std::memory_order_release);
	}

	void Translucency::Prepass()
	{
		if (_releaseGpuResources.exchange(false, std::memory_order_acq_rel))
			_background.Release();
		if (IsInjectionOperational())
			_shadersReady.store(std::ranges::all_of(_shaders, [](auto& a_shader) { return a_shader && a_shader->Prepare(); }), std::memory_order_relaxed);
		for (auto& counter : _modelDraws)
			counter.Roll();
		for (auto* counter : { &_pbrTextureDraws, &_sidecarDraws, &_backgroundDraws, &_twoPassDraws, &_lightingTwoPassDraws })
			counter->Roll();
	}

	void Translucency::Bind(ID3D11DeviceContext* a_context)
	{
		const auto* defines = engine::GetActiveShaderInjectionVariantDefines(kTarget);
		const auto variant = defines ? GetVariantFlags(*defines) : std::nullopt;
		if (!variant || !IsInjectionOperational())
			return;
		winrt::com_ptr<ID3D11BlendState> blend;
		float factor[4];
		UINT sampleMask = 0;
		a_context->OMGetBlendState(blend.put(), factor, &sampleMask);

		auto& shader = _shaders[defines->contains(kVertexColorDefine) ? 1 : 0];
		const auto plan = blend && shader && shader->Prepare() ? Describe(a_context, blend.get(), *variant) : DrawPlan{};
		const auto& draw = plan.draw;
		_modelDraws[static_cast<std::size_t>(draw.Model)].Add();
		if (draw.Model == Model::kStock) {
			// Non-world glass previews (Inventory / Pip-Boy / Loading Screen / Workbench) keep stock shading
			// but still split two-sided hollow vessels into back-wall -> front-wall passes.
			const auto* current = render::forward_draw::Current();
			if (current && current->pass && !current->inWorld && blend && VanillaPBR::GetSingleton()->IsActive() && VanillaPBR::GetSingleton()->IsEnabled()) {
				const auto* prop = netimmerse_cast<RE::BSEffectShaderProperty*>(current->pass->GetShaderProperty());
				const auto* mat = prop ? static_cast<const RE::BSEffectShaderMaterial*>(prop->material) : nullptr;
				if (mat && !prop->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kEyeReflect)) {
					const auto sidecar = vanilla_pbr::PbrMaterialRegistry::GetSingleton()->Find(
						prop->name, mat->environmentMaskTexturePath, mat->sourceTexturePath);
					if (!sidecar || sidecar->Body.Model != vanilla_pbr::TranslucentModel::kNone) {
						if (TrySplitNativeTwoSidedAlpha(a_context, blend.get(), sidecar ? sidecar->Body.TwoSided : std::nullopt))
							_twoPassDraws.Add();
					}
				}
			}
			return;
		}
		if (!shader->Bind(a_context))
			return;
		if (auto* gi = GlobalIllumination::GetSingleton(); gi->IsLoaded())
			gi->BindVoxelDensity(a_context);
		if (draw.Model == Model::kOpaque) {
			auto* constants = _drawBuffer.Update(draw);
			engine::BindInjectionConstantBuffers(a_context, cs::render::kTranslucencyDrawSlot, 1, &constants);
			return;
		}

		engine::CaptureShaderInjectionBlendState(a_context);
		a_context->OMSetBlendState(g_dualSource.Get(blend.get()), factor, sampleMask);

		// Translucent glass must never Z-write and self-cull its own back walls or glass behind it (e.g. DrinkingGlass ZW=1).
		winrt::com_ptr<ID3D11DepthStencilState> dss;
		UINT stencilRef = 0u;
		a_context->OMGetDepthStencilState(dss.put(), &stencilRef);
		if (dss) {
			if (auto* noWrite = g_noDepthWrite.Get(dss.get()); noWrite != dss.get()) {
				engine::CaptureShaderInjectionDepthStencilState(a_context);
				a_context->OMSetDepthStencilState(noWrite, stencilRef);
			}
		}

		winrt::com_ptr<ID3D11RasterizerState> rs;
		a_context->RSGetState(rs.put());
		const D3D11_CULL_MODE origCull = rs ? GetCachedCullMode(rs.get()) : D3D11_CULL_BACK;

		// Split two-sided hollow thin glass / sheer fabric into Pass 1 (CullFront back wall) -> Pass 2 (CullBack front wall)
		// so dual-source blending composes exact back-to-front transmittance & reflections without triangle-order pops.
		if ((draw.Model == Model::kThin || draw.Model == Model::kFabric) && rs) {
			const bool wantTwoPass = plan.twoSidedOverride ? *plan.twoSidedOverride : (origCull == D3D11_CULL_NONE);
			if (wantTwoPass) {
				engine::CaptureShaderInjectionRasterizerState(a_context);
				a_context->RSSetState(g_cullFront.Get(rs.get()));
				DrawCB pass1 = draw;
				pass1.Flags |= kBackPass;
				auto* pass1Cb = _drawBuffer.Update(pass1);
				engine::BindInjectionConstantBuffers(a_context, cs::render::kTranslucencyDrawSlot, 1, &pass1Cb);

				DrawCB pass2 = draw;
				pass2.Flags &= ~kBackPass;
				auto* pass2Cb = _secondPassBuffer.Update(pass2);
				if (engine::BindInjectionSecondPass({ .context = a_context,
						.rasterizer = g_cullBack.Get(rs.get()),
						.psConstantBuffer = pass2Cb,
						.psConstantBufferSlot = cs::render::kTranslucencyDrawSlot })) {
					_twoPassDraws.Add();
				}
				return;
			}
			if (plan.twoSidedOverride && !*plan.twoSidedOverride && origCull == D3D11_CULL_NONE) {
				engine::CaptureShaderInjectionRasterizerState(a_context);
				a_context->RSSetState(g_cullBack.Get(rs.get()));
			}
		} else if (draw.Model == Model::kSolid && rs) {
			// Solid refractive bodies: Pass 1 (CullBack) computes exact HDRP refraction over FB_0 == own;
			// Pass 2 (CullFront) adds internal back-wall Fresnel & total internal reflection attenuated by body transmittance.
			if (origCull != D3D11_CULL_BACK) {
				engine::CaptureShaderInjectionRasterizerState(a_context);
				a_context->RSSetState(g_cullBack.Get(rs.get()));
			}
			auto* pass1Cb = _drawBuffer.Update(draw);
			engine::BindInjectionConstantBuffers(a_context, cs::render::kTranslucencyDrawSlot, 1, &pass1Cb);

			const bool wantInternalBack = !plan.twoSidedOverride || *plan.twoSidedOverride;
			if (wantInternalBack) {
				DrawCB pass2 = draw;
				pass2.Flags = (draw.Flags & ~kSeeThrough) | kBackPass | kSolidBackPass;
				auto* pass2Cb = _secondPassBuffer.Update(pass2);
				if (engine::BindInjectionSecondPass({ .context = a_context,
						.rasterizer = g_cullFront.Get(rs.get()),
						.psConstantBuffer = pass2Cb,
						.psConstantBufferSlot = cs::render::kTranslucencyDrawSlot })) {
					_twoPassDraws.Add();
				}
			}
			return;
		}

		auto* constants = _drawBuffer.Update(draw);
		engine::BindInjectionConstantBuffers(a_context, cs::render::kTranslucencyDrawSlot, 1, &constants);
	}

	void Translucency::BindLighting(ID3D11DeviceContext* a_context)
	{
		// Verified via f4_decomp BSLightingShaderProperty::GetRenderPasses_Forward (0x27CE4E0):
		// passType (eAccumulationHint) == 1 strictly marks alpha-blended forward passes; skips all opaque/fade draws in 1 byte check.
		const auto* pass = t_lightingPass;
		if (!a_context || !pass || pass->passType != 1u || !IsInjectionOperational() ||
			!VanillaPBR::GetSingleton()->IsActive() || !VanillaPBR::GetSingleton()->IsEnabled())
			return;

		const auto* geometry = pass->GetGeometry();
		const auto* alphaProp = geometry ? netimmerse_cast<RE::NiAlphaProperty*>(geometry->properties[0].get()) : nullptr;
		if (!alphaProp || !alphaProp->GetAlphaBlending())
			return;

		const auto* property = netimmerse_cast<RE::BSLightingShaderProperty*>(pass->GetShaderProperty());
		if (!property)
			return;
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (property->flags.any(Flag::kDecal, Flag::kDynamicDecal, Flag::kEyeReflect, Flag::kHairTint, Flag::kPipboyScreen, Flag::kMenuScreen))
			return;

		std::optional<bool> twoSidedOverride;
		if (const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material)) {
			const std::string_view bgsmName = !property->rootName.empty() ? std::string_view(property->rootName) : std::string_view(property->name);
			const auto* specTex = material->smoothnessSpecMaskTexture.get();
			const auto* diffTex = material->diffuseTexture.get();
			if (const auto sidecar = vanilla_pbr::PbrMaterialRegistry::GetSingleton()->Find(
					bgsmName,
					specTex ? specTex->GetName() : std::string_view{},
					diffTex ? diffTex->GetName() : std::string_view{})) {
				if (sidecar->Body.Model == vanilla_pbr::TranslucentModel::kNone)
					return;
				twoSidedOverride = sidecar->Body.TwoSided;
			}
		}

		winrt::com_ptr<ID3D11BlendState> blend;
		float factor[4];
		UINT sampleMask = 0u;
		a_context->OMGetBlendState(blend.put(), factor, &sampleMask);
		if (TrySplitNativeTwoSidedAlpha(a_context, blend.get(), twoSidedOverride)) {
			_twoPassDraws.Add();
			_lightingTwoPassDraws.Add();
		}
	}

	Translucency::DrawPlan Translucency::Describe(ID3D11DeviceContext* a_context, ID3D11BlendState* a_blend, std::uint32_t a_variantFlags)
	{
		const DrawPlan stock{};
		const auto* current = render::forward_draw::Current();
		// Glass is a part of Unified PBR and leaves with it.
		if (!current || !current->pass || !current->inWorld || !VanillaPBR::GetSingleton()->IsActive() || !VanillaPBR::GetSingleton()->IsEnabled() || IsLeftOfSplit(*current))
			return stock;
		const auto model = GetCachedBlendModel(a_blend);
		if (model == Model::kStock)
			return stock;
		// The live environment is the reflection; without it the authored cube keeps its look.
		const auto* cubemaps = DynamicCubemaps::GetSingleton();
		if (!cubemaps->GetReflectionsSRV() && !cubemaps->GetEnvironmentSRV())
			return stock;
		ID3D11RenderTargetView* targets[2]{};
		a_context->OMGetRenderTargets(2, targets, nullptr);
		const bool shared = targets[1] != nullptr;
		for (auto* target : targets) {
			if (target)
				target->Release();
		}
		if (shared) {
			_sharedTargetDraws.fetch_add(1, std::memory_order_relaxed);
			return stock;
		}

		const auto* property = netimmerse_cast<RE::BSEffectShaderProperty*>(current->pass->GetShaderProperty());
		const auto* material = property ? static_cast<const RE::BSEffectShaderMaterial*>(property->material) : nullptr;
		if (!material || property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kEyeReflect))
			return stock;
		const std::string_view name = property->name;
		const auto* map = material->environmentMaskTexture.get();
		const auto sidecar = vanilla_pbr::PbrMaterialRegistry::GetSingleton()->Find(name, material->environmentMaskTexturePath, material->sourceTexturePath);
		if (sidecar && sidecar->Body.Model == vanilla_pbr::TranslucentModel::kNone)
			return stock;

		DrawPlan plan;
		auto& draw = plan.draw;
		draw.Model = model;
		draw.Roughness = _settings.GlassRoughness;
		draw.MaterialAlpha = (std::max)(property->alpha, 1e-3f);
		draw.Flags = a_variantFlags | _debugFlags.load(std::memory_order_relaxed);

		// L2: the opaque materials' sidecar, with the body under its surface.
		if (sidecar) {
			const auto& body = sidecar->Body;
			draw.Flags |= kSidecar;
			draw.Sidecar = sidecar->Surface;
			draw.IndexOfRefraction = body.IndexOfRefraction;
			draw.Dispersion = body.Dispersion;
			if (body.TransmittanceColor) {
				draw.Flags |= kTransmittanceColor;
				std::ranges::copy(*body.TransmittanceColor, draw.TransmittanceColor);
			}
			plan.twoSidedOverride = body.TwoSided;
			if (body.FilmOpacity)
				draw.FilmOpacity = *body.FilmOpacity;
			if (body.FilmRoughness)
				draw.FilmRoughness = *body.FilmRoughness;
			if (model != Model::kOpaque && body.Model != vanilla_pbr::TranslucentModel::kUnstated)
				draw.Model = body.Model == vanilla_pbr::TranslucentModel::kSolid ? Model::kSolid : body.Model == vanilla_pbr::TranslucentModel::kFabric ? Model::kFabric :
				                                                                                                                                          Model::kThin;
			_sidecarDraws.Add();
		}
		if (draw.Model == Model::kSolid) {
			constexpr float kUnitsPerCm = 70.0f / 100.0f;
			// Estimate: a body as thick as its bounding sphere is wide.
			const auto* geometry = current->pass->GetGeometry();
			const std::optional<float> authoredThickness = sidecar ? sidecar->Body.Thickness : std::nullopt;
			draw.Thickness = authoredThickness ? *authoredThickness * kUnitsPerCm : geometry ? 2.0f * geometry->worldBound.fRadius :
			                                                                                   1.0f;
		}

		// L1: the opaque materials' texture set, in the mask slot.
		const bool pbrTexture = (vanilla_pbr::IsTruePbrTexture(map) || (draw.Sidecar.Flags & vanilla_pbr::kPbrOverrideFlagUseOrm) != 0) &&
		                        (draw.Sidecar.Flags & vanilla_pbr::kPbrOverrideFlagForceVanilla) == 0;
		if (pbrTexture) {
			draw.Flags |= kPbrTexture;
			_pbrTextureDraws.Add();
		} else {
			// The authored strength belongs to the authored cube. Only "off" is meaningful: glows and mud keep 0.01 to 0.06
			// to silence the slot, the faintest real glass has 0.10.
			if (!sidecar || sidecar->Body.Model == vanilla_pbr::TranslucentModel::kUnstated)
				draw.ReflectionWeight = Smoothstep(0.05f, 0.1f, material->environmentMaskScaleOrRefractionPower);
			if (engine::GetTextureFormat(map) == DXGI_FORMAT_BC5_UNORM && IsOwnSpecularMap(material->environmentMaskTexturePath, material->sourceTexturePath))
				draw.Flags |= kGlossMap;
			if (material->falloffStopOpacity > material->falloffStartOpacity && (a_variantFlags & (kColorFalloff | kAlphaFalloff)) != 0) {
				draw.Flags |= kFresnelFalloff;
				draw.FacingOpacity = material->falloffStartOpacity;
			}
		}

		// Near reflections, and what rough or solid bodies blur and bend, come from the picture before the first glass. Clear
		// sheets do not bend what lies behind them.
		const float effectiveGlassRough =
			(draw.Sidecar.Flags & vanilla_pbr::kPbrOverrideFlagOverrideRoughness) != 0 ? draw.Sidecar.RoughnessScale :
																						 draw.Roughness * draw.Sidecar.RoughnessScale;
		const bool rough = pbrTexture || effectiveGlassRough > 0.1f;
		const bool seeThrough = _settings.GlassRefraction && (draw.Model == Model::kSolid || (draw.Model == Model::kThin && rough));
		if (const bool traced = ScreenSpaceReflections::GetSingleton()->BindForwardTrace(a_context); traced || seeThrough) {
			// Demand-driven mip count: clear glass SSR only needs mips 0..3 (single CS_ColorMip03 dispatch);
			// frosted/refractive glass lazily extends the pyramid to all 9 levels on demand.
			const std::uint32_t neededLevels = seeThrough ? 9u : (rough ? 6u : 4u);
			if (auto* background = _background.Capture(a_context, neededLevels)) {
				draw.Flags |= seeThrough ? kSeeThrough : 0u;
				draw.BackgroundLevels = static_cast<float>(_background.Levels());
				engine::BindInjectionShaderResources(a_context, cs::render::kTranslucencyBackgroundSlot.first, 1, &background);
				_backgroundDraws.Add();
			}
		}
		if (auto* log = Log(); log->should_log(spdlog::level::debug) && _seenMaterials.emplace(name).second)
			log->debug("{} model {} flags {:#x} alpha {} base {} {} {} {} scale {} env {} falloff {} {} {} {} lit {}", name, static_cast<std::uint32_t>(draw.Model),
				draw.Flags, property->alpha, material->baseColor.r, material->baseColor.g, material->baseColor.b, material->baseColor.a, material->baseColorScale,
				material->environmentMaskScaleOrRefractionPower, material->falloffStartAngle, material->falloffStopAngle, material->falloffStartOpacity,
				material->falloffStopOpacity, material->lightingInfluence);
		return plan;
	}

	void Translucency::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		if (const ui::Section section{ "translucency-glass", "Glass" }; section) {
			field(&Settings::GlassRefraction);
			field(&Settings::GlassRoughness);
		}
	}

	std::span<const FeatureDebugView> Translucency::GetDebugViews() const noexcept { return kDebugViews; }

	void Translucency::SetDebugView(std::string_view a_view) noexcept
	{
		_debugFlags.store(a_view == kDebugViews[0].id ? kDebugModel : a_view == kDebugViews[1].id ? kDebugSource :
																									0u,
			std::memory_order_relaxed);
	}

	void Translucency::CollectTelemetry(telemetry::Sink& a_sink) const
	{
		const auto draws = [this](Model a_model) { return _modelDraws[static_cast<std::size_t>(a_model)].Last(); };
		a_sink.Field("injection_operational", IsInjectionOperational())
			.Field("draws_stock", draws(Model::kStock))
			.Field("draws_thin", draws(Model::kThin))
			.Field("draws_coat", draws(Model::kCoat))
			.Field("draws_opaque", draws(Model::kOpaque))
			.Field("draws_solid", draws(Model::kSolid))
			.Field("draws_fabric", draws(Model::kFabric))
			.Field("draws_pbr_textures", _pbrTextureDraws.Last())
			.Field("draws_sidecar", _sidecarDraws.Last())
			.Field("draws_with_background", _backgroundDraws.Last())
			.Field("draws_two_pass", _twoPassDraws.Last())
			.Field("draws_lighting_two_pass", _lightingTwoPassDraws.Last())
			.Field("draws_with_second_target", _sharedTargetDraws.load(std::memory_order_relaxed))
			.Field("shaders_ready", _shadersReady.load(std::memory_order_relaxed))
			.Field("background_copies", _background.Copies())
			.Field("background_levels", _background.Levels());
	}

	namespace
	{
		struct AutoRegister
		{
			AutoRegister() { FeatureManager::Get().Register(Translucency::GetSingleton()); }
		};
		static AutoRegister _autoRegister;
	}
}
