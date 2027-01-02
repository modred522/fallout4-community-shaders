#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "Render/Engine.h"
#include "ScreenSpaceGISettings.h"
#include "ShaderDefines.h"
#include "Utils/CSBuffer.h"
#include "VBAOConstants.h"

#include <array>
#include <atomic>
#include <memory>
#include <optional>
#include <string>

namespace cs::features
{
	class ScreenSpaceGI :
		public ShaderFeature<ssgi::kShaderDefines>
	{
	public:
		struct SharedDepthPyramidView
		{
			ID3D11ShaderResourceView* srv = nullptr;  // 5-mip half-res linear depth in physical meters (R16_FLOAT)
			UINT halfWidth = 0;
			UINT halfHeight = 0;
			UINT renderWidth = 0;
			UINT renderHeight = 0;
		};

		static ScreenSpaceGI* GetSingleton();
		void WriteSharedData(render::SharedFeatureDataCB&, render::FO4SharedDataCB& a_fo4) override;
		std::string_view GetName() const override { return "ScreenSpaceGI"; }
		std::string_view GetDisplayName() const override { return "Ambient Occlusion (VB-GTAO)"; }
		std::string GetCategory() const override { return FeatureCategories::kLighting; }
		std::string GetFeatureSummary() const override { return "Native FO4 32-bit Visibility Bitmask GTAO + Bent Normal with shared depth pyramid."; }
		bool Configure(const toml::table&, std::string&) override;
		void Load() override;
		void Prepass() override;
		void OnEnabledChanged(bool) noexcept override { QueueReset("enabled_changed"); }
		void OnD3D11Ready(IDXGIAdapter*, ID3D11Device*) override;
		void DrawSettings() override;
		bool ReloadShaders(std::string& a_error) override;
		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }
		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(cs::telemetry::Sink&) const override;
		std::uint64_t EstimateVramBytes() const noexcept override { return _allocatedVramBytes.load(std::memory_order_relaxed); }
		std::span<const FeatureDebugView> GetDebugViews() const noexcept override;
		void SetDebugView(std::string_view) noexcept override;
		// Exposes the half-res 5-mip linear depth pyramid built at HookPriority::Early so
		// GlobalIllumination::GINearFieldCS can reuse it on the same frame without duplicate depth work.
		SharedDepthPyramidView GetSharedHalfDepthPyramid() const noexcept;
		using Settings = ssgi_settings::Settings;

	private:
		using VBAOCB = ssgi::VBAOConstants;

		struct alignas(16) ConsumerCB
		{
			std::uint32_t Enabled{}, pad0{}, pad1{}, pad2{};
			bool operator==(const ConsumerCB&) const = default;
		};
		static_assert(sizeof(ConsumerCB) == 16);

		using Texture = std::unique_ptr<cs::buffer::Texture2D>;
		using TexturePair = std::array<Texture, 2>;
		struct MipTexture
		{
			Texture texture;
			std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, 5> uavs;
		};
		struct VBAOResources
		{
			MipTexture depthPyramid;  // half-res 5-mip linear depth (meters, R16_FLOAT)
			Texture prevDepth;        // half-res 1-mip previous-frame linear depth (meters, R16_FLOAT)
			TexturePair history;      // work-res R16G16B16A16_FLOAT (.xyz = unitBentNormalWS, .w = visibility)
			Texture output;           // full-res R8G8B8A8_UNORM (.rgb = unitBentNormalWS * 0.5 + 0.5, .a = visibility)
			UINT screenW = 0, screenH = 0;
			UINT renderW = 0, renderH = 0;
			UINT halfW = 0, halfH = 0;
			UINT workW = 0, workH = 0;
			bool halfRes = true;
		};

		enum class DebugPreviewMode : std::uint8_t
		{
			kNone = 0,
			kOcclusion = 1,
			kBentNormal = 2
		};

		void OnSettingsChanged(const Settings& a_previous);
		bool EnsureVBAOResources(UINT a_screenW, UINT a_screenH, UINT a_renderW, UINT a_renderH);
		bool CompileShaders(std::string* a_error = nullptr);
		void QueueReset(const char*) noexcept;
		void OnPostDeferredLights();
		void ApplyVanillaSSAO();
		void BindComposition(ID3D11DeviceContext*);
		void UpdateConsumer(bool a_enabled);
		FeatureDebugTexture GetDebugTexture(DebugPreviewMode a_mode) const;
		double ComputeAllocatedVRAMMB() const noexcept;

		settings::LiveSettings<ssgi_settings::kSchema> _live{ { .finalize = [this](const Settings& a_previous) { OnSettingsChanged(a_previous); } } };
		const Settings& _settings = _live.Get();
		VBAOResources _vbao;
		std::unique_ptr<cs::buffer::ConstantBuffer> _vbaoConstants, _consumer;
		std::optional<ConsumerCB> _consumerData;
		winrt::com_ptr<ID3D11ComputeShader> _vbaoDepthPyramidCS;
		winrt::com_ptr<ID3D11ComputeShader> _vbaoTraceCS;
		winrt::com_ptr<ID3D11ComputeShader> _vbaoUpsampleCS;
		std::optional<bool> _vanillaSSAOSnapshot;
		std::atomic_bool _vbaoReady{ false }, _produced{ false };
		std::atomic_bool _recompile{ true }, _queuedReset{ true };
		std::atomic<DebugPreviewMode> _previewMode{ DebugPreviewMode::kNone };
		std::atomic_bool _cameraReady{ false }, _failed{ false };
		std::atomic_bool _motionAvailable{ false }, _historyUsed{ false };
		std::atomic_bool _shortRangeActive{ false };
		std::atomic_bool _vanillaSSAOApplied{ false };
		std::array<std::atomic<float>, 3> _origin{}, _previousOrigin{};
		std::atomic<const char*> _resetReason{ "first_frame" };
		std::atomic_uint32_t _resetCount{ 0 }, _binds{ 0 }, _repeats{ 0 };
		std::atomic_uint64_t _allocatedVramBytes{ 0 };
		UINT _generation{}, _lastFrame{};
		UINT _vbaoHistoryIndex{}, _vbaoFrameIndex{};
		bool _vbaoHistoryValid = false;
		bool _hasFrame = false;
	};
}
