#pragma once

#include "Feature.h"
#include "FeatureCategories.h"
#include "Render/FullscreenPass.h"
#include "TacticalOpticsSettings.h"
#include "Utils/CSBuffer.h"

#include <Windows.h>
#include <d3d11.h>
#include <winrt/base.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace RE
{
	class Actor;
	class BGSKeyword;
	class ImageSpaceModifierInstanceForm;
	class TESImageSpaceModifier;
}

namespace cs::features
{
	// Physical Gen 3+ Low-Light Night Vision (NV1) and LWIR Thermal / ENVG-B Fusion Optics (NV2).
	// Zero stock shader modifications: analyzes linear HDR + G-Buffer at render resolution in PreImagespace
	// and composites crisp output-resolution optics onto RT0 in PostTonemap (before ISGamma, HUD, and NativeOverlay).
	class TacticalOptics : public Feature
	{
	public:
		using Settings = tactical_optics::Settings;
		using OpticsMode = tactical_optics::OpticsMode;

		static TacticalOptics* GetSingleton();

		std::string_view GetName() const override { return "TacticalOptics"; }
		std::string_view GetDisplayName() const override { return "Tactical Optics"; }
		std::string GetCategory() const override { return FeatureCategories::kDisplay; }
		bool DefaultEnabled() const override { return true; }
		bool ParticipatesInPresets() const noexcept override { return false; }
		std::string GetFeatureSummary() const override
		{
			return "Physical Gen 3+ low-light night vision (P43/P45) and LWIR thermal imaging (White-Hot, Black-Hot, Ironbow, ENVG-B Fusion) with seamless vanilla night vision replacement.";
		}

		bool Configure(const toml::table& a_config, std::string& a_error) override;
		void Load() override;
		void OnDataLoaded() override;
		void OnD3D11Ready(IDXGIAdapter*, ID3D11Device* a_device) override;
		void OnEnabledChanged(bool a_enabled) noexcept override;
		bool ReloadShaders(std::string& a_error) override;
		void DrawSettings() override;
		settings::LiveSettingsAccess* GetLiveSettings() override { return &_live; }
		bool ProducesTelemetry() const override { return true; }
		void CollectTelemetry(telemetry::Sink& a_sink) const override;

		// Called by NativeOverlay::OnKeyDown when the panel is closed; returns true if consumed.
		bool OnKeyDown(WPARAM a_vk) noexcept;

		// Called by our IMAD Apply detour on the main thread; returns true when the vanilla IMAD should be suppressed.
		bool OnImadApply(RE::ImageSpaceModifierInstanceForm* a_instance) noexcept;

	private:
		static constexpr std::uint32_t kMaxThermalCapsules = 256u;

		struct alignas(16) ThermalCapsule
		{
			float p0[3]{};
			float radius = 0.0f;
			float p1[3]{};
			// Encoded thermal parameters: positive = surface temp in [0..1]; negative = armored/insulated metal shell (-temp).
			float temperature = 0.0f;
		};
		static_assert(sizeof(ThermalCapsule) == 32);

		struct alignas(16) AnalyzeCB
		{
			std::uint32_t activeSize[2]{};
			std::uint32_t mode = 0u;
			std::uint32_t capsuleCount = 0u;

			float nvgGainLinear = 1.0f;
			float nvgAutoGate = 0.85f;
			float nvgBloom = 0.85f;
			float nvgIrIlluminator = 0.35f;

			float thermalSensitivity = 1.0f;
			float thermalContrast = 1.15f;
			float ambientTemp = 0.22f;
			float daylightFactor = 1.0f;

			std::uint32_t hasAdaptation = 0u;
			std::uint32_t hasBloom = 0u;
			std::uint32_t isInterior = 0u;
			float sunElevation = 0.0f;
		};
		static_assert(sizeof(AnalyzeCB) == 64);

		struct alignas(16) CompositeCB
		{
			std::uint32_t mode = 0u;
			float strength = 0.0f;
			float warmUpFlash = 0.0f;
			float timeSec = 0.0f;

			float nvgNoise = 0.35f;
			float nvgVignette = 0.45f;
			float nvgDistortion = 0.06f;
			float aspectRatio = 16.0f / 9.0f;

			float thermalNoise = 0.16f;
			float thermalScanlines = 0.12f;
			float thermalEdgeStrength = 0.80f;
			float isScopeTrigger = 0.0f;

			float invOutputSize[2]{};
			float invSignalSize[2]{};
		};
		static_assert(sizeof(CompositeCB) == 64);

		TacticalOptics() = default;

		void InstallImadHooks();
		void ResolveThermalKeywords();
		void SyncCachedHotkeys(const Settings& a_settings) noexcept;
		bool CompileShaders();
		bool EnsureAnalyzeResources(UINT a_activeWidth, UINT a_activeHeight);
		bool EnsurePrepassStencilResources(UINT a_activeWidth, UINT a_activeHeight);
		ID3D11ShaderResourceView* ResolveMainStencilSRV(ID3D11Device* a_device);
		bool EnsureSceneCopy(ID3D11Device* a_device, UINT a_width, UINT a_height, DXGI_FORMAT a_format);
		void ReleaseGpuResources() noexcept;

		void BuildThermalCapsules(std::array<ThermalCapsule, kMaxThermalCapsules>& a_out, std::uint32_t& a_outCount, std::uint32_t& a_outActors);
		void OnPostDeferredPrePass();
		void OnPreImagespace();
		void OnPostTonemap();

		settings::LiveSettings<tactical_optics::kSchema> _live{
			{ .normalize = [this](Settings& a_settings) {
				tactical_optics::Normalize(a_settings);
				SyncCachedHotkeys(a_settings);
			} }
		};
		const Settings& _settings = _live.Get();

		// Lock-free packed hotkeys read on WndProc thread (bits 0..15 = VK, 16=Ctrl, 17=Shift, 18=Alt).
		std::atomic<std::uint32_t> _toggleHotkeyPacked{ 0u };
		std::atomic<std::uint32_t> _cycleModeHotkeyPacked{ 0u };

		ID3D11Device* _device = nullptr;
		bool _shadersReady = false;
		std::atomic_bool _releaseRequested{ false };

		winrt::com_ptr<ID3D11ComputeShader> _analyzeCS;
		winrt::com_ptr<ID3D11ComputeShader> _copyStencilCS;
		winrt::com_ptr<ID3D11PixelShader> _compositePS;
		cs::render::FullscreenPass _fullscreenPass;
		std::unique_ptr<buffer::ConstantBuffer> _analyzeCB;
		std::unique_ptr<buffer::ConstantBuffer> _compositeCB;
		std::unique_ptr<buffer::StructuredBuffer> _capsuleBuffer;
		std::unique_ptr<buffer::Texture2D> _signalTex;
		std::unique_ptr<buffer::Texture2D> _prepassStencilTex;
		ID3D11Texture2D* _cachedMainDepthTex = nullptr;
		winrt::com_ptr<ID3D11ShaderResourceView> _fallbackMainStencilSRV;
		std::uint64_t _prepassStencilFrame = ~0ull;

		// Output-res copy of post-tonemap RT0 (same format handling as UI::Backdrop).
		winrt::com_ptr<ID3D11Texture2D> _sceneCopyTex;
		winrt::com_ptr<ID3D11ShaderResourceView> _sceneCopySRV;
		UINT _sceneCopyW = 0u;
		UINT _sceneCopyH = 0u;
		DXGI_FORMAT _sceneCopyFormat = DXGI_FORMAT_UNKNOWN;

		// Thermal classification keywords resolved in OnDataLoaded().
		struct ThermalKeywords
		{
			const RE::BGSKeyword* robot = nullptr;
			const RE::BGSKeyword* turret = nullptr;
			const RE::BGSKeyword* synth = nullptr;
			const RE::BGSKeyword* bug = nullptr;
			const RE::BGSKeyword* mirelurk = nullptr;
			const RE::BGSKeyword* powerArmor = nullptr;
			bool resolved = false;
		} _keywords;

		// Live IMAD interception state (written by game-thread Apply detour, read on render thread).
		std::atomic<std::uint64_t> _imadLastFrame{ 0u };
		std::atomic<std::uint32_t> _imadKind{ 0u };  // tactical_optics::ImadMatchKind
		std::atomic<float> _imadStrength{ 0.0f };
		std::atomic<std::uint64_t> _imadInterceptCount{ 0u };

		// Hotkey remembers last active non-zero mode for ToggleHotkey.
		std::atomic<std::uint32_t> _lastNonZeroMode{ static_cast<std::uint32_t>(OpticsMode::kNvgWhite) };

		// Per-frame resolved optics state (render thread).
		OpticsMode _activeMode = OpticsMode::kOff;
		OpticsMode _displayMode = OpticsMode::kOff;
		float _envelope = 0.0f;
		float _warmUpFlash = 0.0f;
		bool _activeFromScope = false;
		float _clockSec = 0.0f;
		std::uint64_t _analyzedFrame = ~0ull;
		UINT _signalW = 0u;
		UINT _signalH = 0u;

		// Telemetry snapshots.
		std::atomic<std::uint32_t> _telemetryMode{ 0u };
		std::atomic<float> _telemetryStrength{ 0.0f };
		std::atomic<std::uint32_t> _telemetryThermalActors{ 0u };
		std::atomic<std::uint32_t> _telemetryThermalCapsules{ 0u };
		std::atomic<std::uint32_t> _telemetryTriggerSource{ 0u };  // 0=none, 1=manual, 2=scope_imad, 3=perk_imad
	};
}
