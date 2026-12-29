#pragma once

#include "Background.h"
#include "Feature.h"
#include "FeatureCategories.h"
#include "Render/ShaderInjection.h"
#include "TranslucencyDraw.h"
#include "TranslucencySettings.h"
#include "Utils/CSBuffer.h"

#include <array>
#include <atomic>
#include <optional>
#include <string>
#include <unordered_set>

struct ID3D11DeviceContext;

namespace cs::features
{
	// The translucent half of Unified PBR: glass, plastic, lenses and sheer cloth take their surface from the same three
	// material entries as opaque objects, the same lighting, and one of three transmission models.
	class Translucency : public ShaderInjectionFeature
	{
	public:
		static Translucency* GetSingleton();
		std::string_view GetName() const override { return "Translucency"; }
		std::string_view GetDisplayName() const override { return "Glass & Translucency"; }
		std::string GetCategory() const override { return FeatureCategories::kMaterials; }
		std::string GetFeatureSummary() const override { return "Glass, bottles, clear plastic and sheer cloth with PBR lighting, reflections, colored transmission and refraction."; }
		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device) override;
		void Prepass() override;
		void OnEnabledChanged(bool a_enabled) noexcept override;
		bool ReloadShaders(std::string& a_error) override;
		void DrawSettings() override;
		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }
		std::span<const FeatureDebugView> GetDebugViews() const noexcept override;
		void SetDebugView(std::string_view a_view) noexcept override;
		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(telemetry::Sink& a_sink) const override;

	private:
		// Draws of one frame, and of the last whole one.
		struct Counter
		{
			std::atomic_uint32_t frame{ 0 };
			std::atomic_uint32_t last{ 0 };
			void Add() noexcept { frame.fetch_add(1, std::memory_order_relaxed); }
			void Roll() noexcept { last.store(frame.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed); }
			[[nodiscard]] std::uint32_t Last() const noexcept { return last.load(std::memory_order_relaxed); }
		};

		struct DrawPlan
		{
			translucency::DrawCB draw;
			std::optional<bool> twoSidedOverride;
		};

		Translucency() = default;
		bool ValidateInjectionPrerequisites(std::string& a_error) override;
		// Render thread, per effect draw: the forward shader, the material's constants and the blend/cull/depth states.
		void Bind(ID3D11DeviceContext* a_context);
		// Render thread, per BSLightingShader forward draw: splits two-sided alpha-blended BGSM glass into CullFront -> CullBack.
		void BindLighting(ID3D11DeviceContext* a_context);
		[[nodiscard]] DrawPlan Describe(ID3D11DeviceContext* a_context, ID3D11BlendState* a_blend, std::uint32_t a_variantFlags);

		settings::LiveSettings<translucency::kSchema> _live;
		const translucency::Settings& _settings = _live.Get();
		// Without and with vertex colors.
		std::array<std::optional<engine::SubstitutePixelShader>, 2> _shaders;
		buffer::CachedConstantBuffer<translucency::DrawCB> _drawBuffer;
		buffer::CachedConstantBuffer<translucency::DrawCB> _secondPassBuffer;
		translucency::Background _background;
		std::unordered_set<std::string> _seenMaterials;
		std::atomic_bool _releaseGpuResources{ false };
		std::atomic_uint32_t _debugFlags{ 0 };
		std::array<Counter, static_cast<std::size_t>(translucency::Model::kCount)> _modelDraws;
		Counter _pbrTextureDraws;
		Counter _sidecarDraws;
		Counter _backgroundDraws;
		Counter _twoPassDraws;
		Counter _lightingTwoPassDraws;
		std::atomic_uint32_t _sharedTargetDraws{ 0 };
		std::atomic_bool _shadersReady{ false };
	};
}
