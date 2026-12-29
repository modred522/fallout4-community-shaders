#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "ShaderDefines.h"
#include "TerrainBlendingSettings.h"

#include <atomic>
#include <cstdint>
#include <span>

struct ID3D11DeviceContext;
struct ID3D11VertexShader;

namespace RE
{
	class BSGeometry;
}

namespace cs::engine
{
	struct HeldPrepassBucket;
}

namespace cs::features
{
	class TerrainBlending : public ShaderFeature<terrain_blending_shader::kShaderDefines>
	{
	public:
		using Settings = terrain_blending::Settings;
		using ReplayDrawCB = terrain_blending::ReplayDrawCB;
		using ZOffsetCB = terrain_blending::ZOffsetCB;

		static TerrainBlending* GetSingleton();

		std::string_view GetName() const override { return "TerrainBlending"; }
		std::string_view GetDisplayName() const override { return "Terrain Blending"; }
		std::string_view GetHostFeature() const override { return "TerrainVariation"; }
		bool DefaultEnabled() const override { return true; }
		std::string GetCategory() const override { return FeatureCategories::kLandscapeAndTextures; }
		std::string GetFeatureSummary() const override
		{
			return "Height-modulated physical PBR terrain-to-object blending with crevice contact AO and smooth distance fade.";
		}

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device) override;
		void DrawSettings() override;
		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }
		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink& a_sink) const override;

		void WriteSharedData(render::SharedFeatureDataCB& a_feature, render::FO4SharedDataCB&) override;

		// Render thread: offset near terrain depth, hold landscape, replay blended.
		bool HoldsTechnique(std::uint32_t a_technique) const noexcept;
		void Replay(std::span<const engine::HeldPrepassBucket> a_buckets);
		void BindReplayDraw(ID3D11DeviceContext* a_context) noexcept;
		ID3D11VertexShader* SelectZPrepassShader(const RE::BSGeometry& a_geometry) noexcept;

	private:
		std::string_view GetRegistrationFailureMessage() const override;
		bool ValidateInjectionPrerequisites(std::string& a_error) override;
		TerrainBlending() = default;
		bool IsOperational() const noexcept;
		bool CopyObjectDepth(ID3D11DeviceContext* a_context);
		void UpdateReplayConstants(ID3D11DeviceContext* a_context) noexcept;
		void DrawHeld(std::span<const engine::HeldPrepassBucket> a_buckets, std::uint32_t a_pass);

		settings::LiveSettings<terrain_blending::kSchema> _live{
			{ .normalize = [](Settings& a_s) { terrain_blending::Normalize(a_s); } }
		};
		const Settings& _settings = _live.Get();

		std::atomic_bool _resourcesReady{ false };

		std::atomic_uint32_t _frameBuckets{ 0 };
		std::atomic_uint32_t _framePasses{ 0 };
		std::atomic_uint64_t _bucketsHeld{ 0 };
		std::atomic_uint64_t _passesHeld{ 0 };
		std::atomic_uint64_t _replays{ 0 };
		std::atomic_uint64_t _unblendedReplays{ 0 };
		std::atomic_uint64_t _opaqueDraws{ 0 };
		std::atomic_uint64_t _colorDraws{ 0 };
		std::atomic_uint64_t _dataDraws{ 0 };
		std::atomic_uint64_t _colorPassesCulled{ 0 };
		std::atomic_uint64_t _dataPassesCulled{ 0 };
		std::atomic_uint64_t _depthCopies{ 0 };
		std::atomic_uint64_t _zPassesOffset{ 0 };
	};
}
