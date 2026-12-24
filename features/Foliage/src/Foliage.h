#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "FoliageSettings.h"
#include "ShaderDefines.h"
#include "Utils/CSBuffer.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>

#include <winrt/base.h>

struct ID3D11ComputeShader;
struct ID3D11SamplerState;

namespace cs::features
{
	class Foliage : public ShaderFeature<foliage_shader::kShaderDefines>
	{
	public:
		static constexpr std::uint32_t kBendFieldSize = 256u;
		static constexpr std::uint32_t kMaxBendCapsules = 32u;
		static constexpr float kBendCellMeters = 0.125f;
		static constexpr float kBendWorldMeters = kBendFieldSize * kBendCellMeters;  // 32.0 m
		static constexpr float kUnitsPerMeter = 70.0f;
		static constexpr float kBendCellUnits = kBendCellMeters * kUnitsPerMeter;  // 8.75 FO4 units
		static constexpr float kBendWorldUnits = kBendFieldSize * kBendCellUnits;  // 2240.0 FO4 units

		struct alignas(16) BendFieldCB
		{
			std::int32_t OriginCell[2]{ 0, 0 };
			std::int32_t PrevOriginCell[2]{ 0, 0 };
			float FieldRefZUnits = 0.0f;
			float DeltaTime = 0.0f;
			float Stiffness = 3.80f;
			float Damping = 0.72f;
			std::uint32_t CapsuleCount = 0u;
			std::uint32_t ResetField = 1u;
			float MaxBendMeters = 0.55f;
			float Pad0 = 0.0f;
		};
		STATIC_ASSERT_ALIGNAS_16(BendFieldCB);

		struct alignas(16) BendCapsule
		{
			float PosAndRadius[4]{ 0.0f, 0.0f, 0.0f, 0.42f };
			float VelAndHeight[4]{ 0.0f, 0.0f, 1.80f, 1.0f };
		};
		STATIC_ASSERT_ALIGNAS_16(BendCapsule);

		static Foliage* GetSingleton();

		std::string_view GetName() const override { return "Foliage"; }
		std::string_view GetDisplayName() const override { return "Next-Gen Foliage"; }
		std::string GetCategory() const override { return FeatureCategories::kMaterials; }
		std::string GetFeatureSummary() const override
		{
			return "Physically based foliage optics, GrassLighting, and native 32 m spring-damper interactive bending for grass, shrubs and low branches.";
		}

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void OnD3D11Ready(IDXGIAdapter* a_adapter, ID3D11Device* a_device) override;
		void Prepass() override;
		void OnEnabledChanged(bool a_enabled) noexcept override
		{
			if (a_enabled)
				_bendResetQueued.store(true, std::memory_order_release);
		}
		bool ReloadShaders(std::string& a_error) override;
		void DrawSettings() override;
		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink& a_sink) const override;
		std::span<const FeatureDebugView> GetDebugViews() const noexcept override;
		void SetDebugView(std::string_view a_view) noexcept override;
		void WriteSharedData(render::SharedFeatureDataCB& a_feature, render::FO4SharedDataCB& a_fo4) override;

		using Settings = foliage::Settings;

	private:
		struct TrackedActor
		{
			float lastX = 0.0f;
			float lastY = 0.0f;
			float lastZ = 0.0f;
			float velX = 0.0f;
			float velY = 0.0f;
			std::uint32_t lastFrame = 0u;
		};

		Foliage() = default;

		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }
		bool CompileBendFieldShader(std::string& a_error);
		void BindBendField(ID3D11DeviceContext* a_context) const noexcept;
		FeatureDebugTexture GetBendFieldDebugTexture() const;

		settings::LiveSettings<foliage::kSchema> _live;
		const Settings& _settings = _live.Get();
		engine::OwnedShaderDefineProvider _vertexDefines{ foliage_shader::kVertexShaderDefines, *this };

		// Phase F2: Native 256x256 RGBA16F spring-damper 2D vector bend field (1.5 MB total VRAM).
		std::unique_ptr<buffer::ConstantBuffer> _bendCB;
		std::unique_ptr<buffer::StructuredBuffer> _bendCapsules;
		std::unique_ptr<buffer::Texture2D> _bendDisp[2];
		std::unique_ptr<buffer::Texture2D> _bendVel;
		winrt::com_ptr<ID3D11SamplerState> _bendWrapSampler;
		winrt::com_ptr<ID3D11ComputeShader> _bendFieldCS;

		std::atomic_bool _bendResourcesReady{ false };
		std::atomic_bool _bendResetQueued{ true };
		std::atomic_bool _bendDebugSelected{ false };
		std::atomic<std::uint32_t> _bendActiveCapsules{ 0u };

		// Render-thread simulation state (Prepass only).
		std::uint32_t _bendCurrIndex = 0u;
		std::uint32_t _bendLastFrame = UINT32_MAX;
		std::uint32_t _bendLastSpaceId = 0u;
		std::int32_t _bendOriginCellX = 0;
		std::int32_t _bendOriginCellY = 0;
		float _bendFieldRefZ = 0.0f;
		bool _bendInitialized = false;
		bool _bendWasActive = false;
		std::unordered_map<std::uint32_t, TrackedActor> _trackedActors;
	};
}
