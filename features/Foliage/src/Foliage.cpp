#include "Foliage.h"

#include <dxgiformat.h>

#include <algorithm>
#include <bit>
#include <cstdint>

#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSRenderPass.h"
#include "RE/B/BSShaderProperty.h"
#include "RE/N/NiRTTI.h"
#include "Render/Engine.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/PrepassTechnique.h"
#include "Render/ShaderSubclassHooks.h"
#include "Render/SharedDataLayout.h"
#include "Telemetry/Telemetry.h"

namespace cs::features
{
	namespace
	{
		// Formats whose sampled RGB carries an explicit Blue channel (BC7/RGBA/BC1..BC3).
		// Two-channel BC5_UNORM returns B == 0 by D3D11 spec, so checking format distinguishes
		// Next-Gen BC7 leaf atlases (where B == 0 means opaque woody twigs!) from vanilla BC5 leaves.
		[[nodiscard]] bool HasBlueChannel(DXGI_FORMAT a_format) noexcept
		{
			switch (a_format) {
			case DXGI_FORMAT_BC1_UNORM:
			case DXGI_FORMAT_BC1_UNORM_SRGB:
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
			case DXGI_FORMAT_B8G8R8X8_UNORM:
			case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
			case DXGI_FORMAT_R11G11B10_FLOAT:
				return true;
			default:
				return false;
			}
		}

		// Writes disjoint negative lane codes into PrepassFeatureLane.w (Skin owns > 0):
		//   -2.0f : Next-Gen 3/4-channel _s.dds (BC7/RGBA) -> pixel-exact _s.B LeafTranslucencyMask (0 = wood!)
		//   -1.0f : Vanilla 2-channel BC5 _s.dds           -> graceful procedural leaf fallback mask.
		//    0.0f : Non-foliage (solid bark, stone, metal, terrain, skin, hair, etc.).
		float ClassifyFoliageDraw(cs::engine::PrepassDrawContext& a_draw) noexcept
		{
			namespace pt = cs::engine::prepass_technique;
			auto* pass = a_draw.pass;
			if (!pass)
				return 0.0f;

			const std::uint32_t e = pass->passEnum;
			constexpr std::uint32_t kExcludedBits =
				pt::kBlend | pt::kLandscape | pt::kLodLandscape | pt::kFace | pt::kSkinTint |
				pt::kHair | pt::kEye | pt::kPipboyScreen | pt::kMenuScreen | pt::kSkinned;
			if ((e & kExcludedBits) != 0u)
				return 0.0f;

			const auto* property = netimmerse_cast<RE::BSLightingShaderProperty*>(pass->GetShaderProperty());
			if (!property)
				return 0.0f;

			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			if (property->flags.any(Flag::kDecal, Flag::kDynamicDecal, Flag::kLODLandscape,
					Flag::kFace, Flag::kHairTint, Flag::kEyeReflect, Flag::kPipboyScreen, Flag::kMenuScreen))
				return 0.0f;

			const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
			const bool isGrass = (e & pt::kGrass) != 0u;
			const bool isAlphaTest = (e & pt::kAlphaTest) != 0u || property->flags.any(Flag::kAlphaTest);
			const bool isTreeAnim = (e & pt::kTreeAnim) != 0u || property->flags.any(Flag::kTreeAnim);
			const bool isTwoSidedBacklitLeaf =
				isAlphaTest && property->flags.any(Flag::kTwoSided) && material &&
				(material->subSurfaceLightRolloff > 0.01f || material->backLightPower > 0.01f);

			if (!(isGrass || (isTreeAnim && isAlphaTest) || isTwoSidedBacklitLeaf))
				return 0.0f;

			const bool hasBlue = material && HasBlueChannel(cs::engine::GetTextureFormat(material->smoothnessSpecMaskTexture.get()));
			return hasBlue ? -2.0f : -1.0f;
		}
	}

	Foliage* Foliage::GetSingleton()
	{
		static Foliage instance;
		return &instance;
	}

	bool Foliage::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	void Foliage::Load()
	{
		if (!cs::engine::RegisterFeatureShaderBindings(*this, [](cs::engine::ShaderReplacementRegistration&) {})) {
			FailLoad("Foliage shader contribution registration failed.");
			return;
		}
		if (!cs::engine::RegisterPrepassDrawValueClassifier(*this, cs::engine::PrepassLaneComponent::kW, &ClassifyFoliageDraw)) {
			FailLoad("Foliage prepass draw classifier registration failed.");
			return;
		}
		_registrationsReady.store(true, std::memory_order_release);
	}

	void Foliage::CollectTelemetry(cs::telemetry::Sink& a_sink) const
	{
		a_sink
			.Field("operational", _injectionsOperational.load(std::memory_order_relaxed))
			.Field("overhaul_active", _settings.EnableFoliageOverhaul);
	}

	void Foliage::WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4)
	{
		std::uint32_t flags = 0u;
		const bool active = IsEnabled() && _injectionsOperational.load(std::memory_order_acquire) && _settings.EnableFoliageOverhaul;
		const float transStrength = std::clamp(_settings.TranslucencyStrength, 0.0f, 2.5f);
		const float transWrap = std::clamp(_settings.TranslucencyWrap, 0.10f, 0.85f);
		const float alphaSharpen = std::clamp(_settings.AlphaSharpenStrength, 0.0f, 1.0f);
		const float colorVar = std::clamp(_settings.InstanceColorVariation, 0.0f, 1.0f);

		if (active) {
			flags |= 1u;
			if (_settings.EnableTranslucency && transStrength > 1e-4f)
				flags |= 2u;
			if (_settings.DecoupleCanopyVertexAO)
				flags |= 4u;
			if (_settings.EnableAntiFlickerAlpha && alphaSharpen > 1e-4f)
				flags |= 8u;
			if (colorVar > 1e-4f)
				flags |= 16u;
		}

		a_fo4.FoliageParams0 = { transStrength, transWrap, alphaSharpen, std::bit_cast<float>(flags) };
		a_fo4.FoliageParams1 = { colorVar, 0.0f, 0.0f, 0.0f };
	}

	void Foliage::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		if (const ui::Section section{ "foliage-optics", "Next-Gen Foliage Optics" }; section) {
			field(&Settings::EnableFoliageOverhaul);
			if (_settings.EnableFoliageOverhaul) {
				field(&Settings::EnableTranslucency);
				if (_settings.EnableTranslucency) {
					field(&Settings::TranslucencyStrength, { .format = "%.2f" });
					field(&Settings::TranslucencyWrap, { .format = "%.2f" });
				}
				field(&Settings::DecoupleCanopyVertexAO);
				field(&Settings::EnableAntiFlickerAlpha);
				if (_settings.EnableAntiFlickerAlpha) {
					field(&Settings::AlphaSharpenStrength, { .format = "%.2f" });
				}
				field(&Settings::InstanceColorVariation, { .format = "%.2f" });
			}
		}
	}

	namespace
	{
		struct AutoRegister
		{
			AutoRegister() { FeatureManager::Get().Register(Foliage::GetSingleton()); }
		};
		static AutoRegister _autoRegister;
	}
}
