#pragma once

#include "CloudShadowsSettings.h"
#include "Feature.h"
#include "FeatureCategories.h"
#include "Render/FullscreenPass.h"
#include "Render/RgbaPreview.h"
#include "Render/SharedFeatureData.h"
#include "ShaderDefines.h"
#include "World/Weather/Block.h"

#include <d3d11.h>
#include <d3d11_1.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <winrt/base.h>

namespace cs::features
{
	class CloudShadows : public ShaderFeature<cloud_shadows_shader::kShaderDefines>
	{
	public:
		using Settings = cloud_shadows::Settings;

		static CloudShadows* GetSingleton();

		// The cloud occlusion cube (camera-centred) for other features' compute passes; null while not produced.
		[[nodiscard]] ID3D11ShaderResourceView* GetOcclusionSRV() const noexcept { return IsEnabled() && IsHealthy() ? _cubeSRV.get() : nullptr; }
		// Another feature's clouds standing in for the 2D layers on the surfaces: mip 0 of the occlusion cube (all six
		// faces), written after the prepass fills it and before the lights read it (Sky & Atmosphere's volumetric clouds, at
		// the post-deferred prepass). The view is Cloud Shadows' and lives as long as the cube; null while not produced.
		struct OcclusionTarget
		{
			ID3D11UnorderedAccessView* uav = nullptr;
			std::uint32_t size = 0;  // the face size
		};
		[[nodiscard]] OcclusionTarget GetOcclusionTarget() const noexcept
		{
			return IsEnabled() && IsHealthy() && _cubeUAV ? OcclusionTarget{ _cubeUAV.get(), _cubeSize } : OcclusionTarget{};
		}
		// Binds the cube for the lights again (pixel stage, as the prepass does) after another feature wrote it through
		// GetOcclusionTarget: binding its UAV unbinds the cube's views from every stage (D3D11), and the frame's binding
		// cache, still holding it as bound, would not bind it again, so the lights would sample nothing.
		void RebindOcclusion(ID3D11DeviceContext* a_context) const noexcept;
		// The shadow opacity the sun lighting uses this frame (the weather's override outdoors, then another feature's
		// request), so other consumers shadow alike.
		[[nodiscard]] float GetOpacity() const noexcept { return _opacity.load(std::memory_order_relaxed); }
		// The weather's opacity this frame, before another feature's request.
		[[nodiscard]] float GetWeatherOpacity() const noexcept { return _weatherOpacity.load(std::memory_order_relaxed); }
		// Another feature's opacity (Sky & Atmosphere's ground light from its model, at full opacity): from the next frame the
		// shadows move from the weather's opacity toward it by the share; a share of 0 for none. Any thread.
		void RequestOpacity(float a_opacity, float a_share) noexcept
		{
			_requestedOpacity.store(a_opacity, std::memory_order_relaxed);
			_requestedShare.store(a_share, std::memory_order_relaxed);
		}

		std::string_view GetName() const override { return "CloudShadows"; }
		std::string_view GetDisplayName() const override { return "Cloud Shadows"; }
		std::string GetCategory() const override { return FeatureCategories::kLighting; }
		std::string GetFeatureSummary() const override
		{
			return "Adds realistic cloud shadows that move across the landscape, creating dynamic lighting changes as clouds pass overhead, enhancing atmospheric immersion.";
		}

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void OnD3D11Ready(IDXGIAdapter* a_adapter, ID3D11Device* a_device) override;
		void Prepass() override;
		void DrawSettings() override;
		bool HasDebugUI() const override;
		void DrawDebug() override;

		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink& a_sink) const override;
		std::span<const FeatureDebugView> GetDebugViews() const noexcept override;
		void SetDebugView(std::string_view a_view) noexcept override;

		void WriteSharedData(cs::render::SharedFeatureDataCB& a_feature, cs::render::FO4SharedDataCB&) override;

	private:
		std::string_view GetRegistrationFailureMessage() const override;
		bool ValidateInjectionPrerequisites(std::string& a_error) override;
		CloudShadows() = default;

		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }
		weather::Profiles* GetWeatherProfiles() override { return &_weather; }

		static constexpr std::uint32_t kFaceCount = 6;
		static constexpr std::uint32_t kPreviewWidth = 512;
		static constexpr std::uint32_t kPreviewHeight = 256;

		// The engine cube exists only after the renderer targets are created.
		bool EnsureCube(ID3D11DeviceContext* a_context);
		void ClearFace(ID3D11DeviceContext* a_context, std::uint32_t a_face);
		void ClearAllFaces(ID3D11DeviceContext* a_context);
		// Clears once when the weather has no cloud layer to overwrite the last one.
		void ClearWithoutClouds(ID3D11DeviceContext* a_context);

		// Per cloud draw of the sky shader.
		void BindSkyDraw(ID3D11DeviceContext* a_context);
		void BindCubeDepth(ID3D11DeviceContext* a_context);
		bool CaptureCloudDraw(ID3D11DeviceContext* a_context, bool a_skirt);
		void UnbindExtraTarget(ID3D11DeviceContext* a_context);

		void RenderDebugPreview(ID3D11DeviceContext* a_context);
		// Draws the selected fullscreen view over the final scene image.
		void RenderOverlay();
		void BuildOverlayResources(ID3D11Device* a_device);
		// Debug-only per-layer cube, made when the layers view first captures.
		bool EnsureLayerCube();
		void RefreshLegend();
		// Unit direction to the drawn sun disc in w=1, else zero.
		void UpdateOverlayConstants(ID3D11DeviceContext* a_context);
		FeatureDebugTexture GetOcclusionDebugTexture() const;

		settings::LiveSettings<cloud_shadows::kSchema> _live;
		const Settings& _settings = _live.Get();
		// The opacity a weather overrides, evaluated once a frame in WriteSharedData.
		weather::Block<std::remove_cv_t<decltype(cloud_shadows::kSchema)>> _weather{ "cloudshadows", cloud_shadows::kSchema, cloud_shadows::kWeatherVariables,
			{ .rest = weather::VariableKind::kArt } };
		std::atomic<float> _opacity{ Settings{}.Opacity };
		std::atomic<float> _weatherOpacity{ Settings{}.Opacity };
		std::atomic<float> _requestedOpacity{ 1.0f };  // RequestOpacity
		std::atomic<float> _requestedShare{ 0.0f };

		// Render thread only.
		winrt::com_ptr<ID3D11Texture2D> _cube;
		winrt::com_ptr<ID3D11ShaderResourceView> _cubeSRV;
		winrt::com_ptr<ID3D11UnorderedAccessView> _cubeUAV;  // GetOcclusionTarget
		std::uint32_t _cubeSize = 0;
		std::array<winrt::com_ptr<ID3D11RenderTargetView>, kFaceCount> _faceRTV;
		const ID3D11Texture2D* _engineCube = nullptr;
		winrt::com_ptr<ID3D11BlendState> _blend;
		std::uint64_t _clearedSerial = 0;
		bool _clearedWithoutClouds = false;
		bool _resourceFailureLogged = false;

		cs::render::RgbaPreview _preview;
		winrt::com_ptr<ID3D11ComputeShader> _previewCS;
		std::atomic_bool _previewSelected{ false };
		// 0 off, 1 sky overlay, 2 shadow term, 3 cloud layers.
		std::atomic<std::uint32_t> _overlayMode{ 0 };
		cs::render::FullscreenPass _overlayPass;
		std::array<winrt::com_ptr<ID3D11PixelShader>, 3> _overlayPS;
		winrt::com_ptr<ID3D11BlendState> _overlayBlend;
		winrt::com_ptr<ID3D11Buffer> _overlayConstants;

		// Render thread only.
		winrt::com_ptr<ID3D11Texture2D> _layerCube;
		winrt::com_ptr<ID3D11ShaderResourceView> _layerCubeSRV;
		std::array<winrt::com_ptr<ID3D11RenderTargetView>, kFaceCount> _layerFaceRTV;
		winrt::com_ptr<ID3D11BlendState> _layerBlend;
		std::uint64_t _layerClearedSerial = 0;
		std::uint32_t _legendFrame = 0;
		std::atomic_bool _logLegend{ false };

		struct LegendRow
		{
			std::uint32_t slot = 0;
			std::string name;
			std::string texture;
			float alpha = 0.0f;
			std::array<float, 3> color{};
			bool skirt = false;
		};
		mutable std::mutex _legendMutex;
		std::vector<LegendRow> _legend;
		std::atomic_bool _overlayReady{ false };

		struct Counters
		{
			std::atomic<std::uint64_t> cloudDraws{ 0 };
			std::atomic<std::uint64_t> facesCleared{ 0 };
			std::atomic<std::uint64_t> noCloudClears{ 0 };
			std::atomic<std::uint64_t> framesBound{ 0 };
			std::atomic<std::uint64_t> worldCloudDraws{ 0 };
			std::atomic<std::uint64_t> extraTargetsUnbound{ 0 };
			std::atomic<std::uint64_t> skippedNoCube{ 0 };
			std::atomic<std::uint64_t> skippedNoDepth{ 0 };
			std::atomic<std::uint64_t> horizonFillSkipped{ 0 };
			std::atomic<std::uint64_t> overlayFrames{ 0 };
			std::atomic<std::uint64_t> overlaySkipped{ 0 };
			std::atomic<std::uint64_t> layerDraws{ 0 };
			std::atomic<std::uint32_t> cubeSize{ 0 };
			std::atomic<std::uint32_t> cubeMips{ 0 };
		} _counters;
	};
}
