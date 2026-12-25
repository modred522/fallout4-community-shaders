#include "Upscaling.h"

#include <algorithm>
#include <array>
#include <format>
#include <string>

#include "Log.h"
#include "Menu/I18n.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "Render/Annotation.h"
#include "Render/FeatureShaderBindings.h"
#include "Render/RenderHooks.h"
#include "Render/SharedData.h"
#include "Render/TemporalPipeline.h"
#include "Render/TemporalPresentation.h"
#include "Render/TemporalRenderer.h"
#include "Telemetry/Telemetry.h"
#include "Utils/CSUtil.h"

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.upscaling");

		std::string_view MethodName(std::uint32_t a_method) noexcept
		{
			return render::temporal::presentation::Name(
				static_cast<render::temporal::SuperResolutionMethod>(a_method));
		}

	}

	Upscaling* Upscaling::GetSingleton()
	{
		static Upscaling instance;
		return &instance;
	}

	bool Upscaling::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	void Upscaling::SubmitConfiguration()
	{
		render::TemporalPipeline::Get().SubmitLiveConfiguration();
	}

	namespace
	{
		ID3D11PixelShader* SelectZPrepassAlphaPS() noexcept
		{
			return Upscaling::GetSingleton()->GetZPrepassAlphaPS();
		}
	}

	ID3D11PixelShader* Upscaling::GetZPrepassAlphaPS() const noexcept
	{
		return render::GetMainViewMipBias() != 0.0f ? _zPrepassAlphaPS.get() : nullptr;
	}

	void Upscaling::OnD3D11Ready(IDXGIAdapter*, ID3D11Device*)
	{
		_zPrepassAlphaPS = cs::util::CompilePixelShader("Upscaling/ZPrepassAlpha.PS", L"Data\\Shaders\\ZPrePass.hlsl", { { "ALPHA_TEST", "" } });
		if (!_zPrepassAlphaPS) {
			FailLoad("Upscaling could not compile the biased Z-prepass alpha-test pixel shader");
			return;
		}
	}

	void Upscaling::Load()
	{
		if (!cs::engine::RegisterAlphaTestZPrepassPixelShader(&SelectZPrepassAlphaPS)) {
			FailLoad("Upscaling needs the alpha-test Z-prepass draw hook to bias its alpha test");
		}
		for (const auto& [name, provider] : _shaderContributions) {
			if (!cs::engine::RegisterFeatureShaderBindings(name, *provider)) {
				FailLoad(std::format("Upscaling could not register its {} shader define", name));
			}
		}
	}

	bool Upscaling::ValidateShaderInjections(std::string& a_error)
	{
		return std::ranges::all_of(_shaderContributions, [&](const auto& a_contribution) {
			return cs::engine::ValidateShaderInjectionRoutes(a_contribution.name, a_error);
		});
	}

	void Upscaling::OnRuntimeQuarantined(std::string_view a_phase, std::string_view a_reason) noexcept
	{
		render::TemporalPipeline::Get().Quarantine(
			render::temporal::FailureDomain::kSuperResolution,
			std::string(a_phase) + ": " + std::string(a_reason));
	}

	void Upscaling::DrawSettings()
	{
		settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		auto& pipeline = render::TemporalPipeline::Get();
		const auto status = pipeline.GetStatus();
		const auto fidelityFx = pipeline.GetFidelityFXCapabilities();
		const auto availability = [&](std::uint32_t a_method) {
			return render::temporal::presentation::Describe(
				static_cast<render::temporal::SuperResolutionMethod>(a_method),
				status,
				fidelityFx);
		};
		const auto methodOption = [&](std::uint32_t a_method,
									  std::string_view a_key) {
			const auto methodAvailability = availability(a_method);
			return ui::ChoiceOption<std::uint32_t>{
				a_method,
				render::temporal::presentation::OptionLabel(
					MethodName(a_method), methodAvailability),
				std::string(a_key),
				methodAvailability.Selectable()
			};
		};
		const std::array methods{
			methodOption(0, "off"),
			methodOption(1, "taa"),
			methodOption(2, "fsr-3"),
			methodOption(3, "dlss"),
			methodOption(4, "fsr-4")
		};
		if (const ui::Section section{ "upscaling-super-resolution", i18n::Tr("Super Resolution", "超分辨率") }; section) {
			ui::native::DrawNote(i18n::Tr(
				"DLSS and FSR require windowed or borderless mode; exclusive fullscreen uses TAA.",
				"DLSS 与 FSR 需在窗口化或无边框全屏模式下生效，独占全屏将回退至 TAA。"));
			field.Choice(&Settings::upscaleMethod, methods, { .label = i18n::Tr("Method", "超分算法") });

			const bool externalMethod =
				render::temporal::IsExternalUpscaler(static_cast<render::temporal::SuperResolutionMethod>(_live.Draft().upscaleMethod));
			if (externalMethod) {
				const std::array qualityModes{
					ui::ChoiceOption<std::uint32_t>{
						0,
						_live.Draft().upscaleMethod ==
								static_cast<std::uint32_t>(
									render::temporal::SuperResolutionMethod::kDLSS) ?
							"DLAA" :
							"Native AA",
						"native-aa" },
					ui::ChoiceOption<std::uint32_t>{ 1, i18n::Tr("Quality", "质量"), "quality" },
					ui::ChoiceOption<std::uint32_t>{ 2, i18n::Tr("Balanced", "平衡"), "balanced" },
					ui::ChoiceOption<std::uint32_t>{
						3, i18n::Tr("Performance", "性能"), "performance" },
					ui::ChoiceOption<std::uint32_t>{
						4, i18n::Tr("Ultra Performance", "超级性能"), "ultra-performance" }
				};
				field.Choice(&Settings::qualityMode, qualityModes, { .label = i18n::Tr("Quality", "画质档位") });

				if (_live.Draft().upscaleMethod ==
					static_cast<std::uint32_t>(render::temporal::SuperResolutionMethod::kDLSS)) {
					// One slider over the enable flag and strength; zero turns it off.
					const Settings defaults = _live.DefaultSettings();
					float sharpness = _live.Draft().sharpnessEnabledDLSS ? _live.Draft().sharpnessDLSS : 0.0f;
					const float defaultSharpness = defaults.sharpnessEnabledDLSS ? defaults.sharpnessDLSS : 0.0f;
					const auto sharpnessRange = render::temporal::kSchema.EditRange(&Settings::sharpnessDLSS);
					if (edit.Apply(ui::EditSetting(
							{ "sharpness_dlss", { .label = i18n::Tr("Sharpening", "锐化强度"), .help = "DLSS sharpening strength; 0 turns sharpening off." } },
							sharpness, defaultSharpness, sharpnessRange))) {
						auto& draft = field.Values();
						draft.sharpnessEnabledDLSS = sharpness > 0.0f;
						if (draft.sharpnessEnabledDLSS) {
							draft.sharpnessDLSS = sharpness;
						}
					}
				} else {
					field(&Settings::sharpnessFSR, { .label = i18n::Tr("Sharpening", "锐化强度") });
				}
				if (_live.Draft().upscaleMethod ==
					static_cast<std::uint32_t>(render::temporal::SuperResolutionMethod::kDLSS)) {
					static const std::array presets{
						ui::ChoiceOption<std::uint32_t>{
							0, "NVIDIA default", "default" },
						ui::ChoiceOption<std::uint32_t>{ 1, "J", "j" },
						ui::ChoiceOption<std::uint32_t>{ 2, "K", "k" },
						ui::ChoiceOption<std::uint32_t>{ 3, "L", "l" },
						ui::ChoiceOption<std::uint32_t>{ 4, "M", "m" }
					};
					field.Choice(&Settings::presetDLSS, presets, { .label = i18n::Tr("DLSS preset", "DLSS 模型预设") });
				}
			}

			const auto effectiveName =
				render::temporal::presentation::Name(status.effective.superResolution);
			const auto selectedName = MethodName(_live.Draft().upscaleMethod);
			const auto selectedAvailability = availability(_live.Draft().upscaleMethod);
			if (status.transitionInFlight) {
				ui::native::DrawNote(std::vformat(i18n::Tr("Switching to {}...", "正在切换到 {}……"), std::make_format_args(selectedName)));
			} else if (selectedAvailability.kind !=
					   render::temporal::presentation::AvailabilityKind::kAvailable) {
				ui::native::DrawNote(std::vformat(i18n::Tr("{} {} remains active.", "{} 当前仍使用 {}。"), std::make_format_args(selectedAvailability.reason, effectiveName)));
			} else if (status.effective.superResolution !=
						   static_cast<render::temporal::SuperResolutionMethod>(
							   _live.Draft().upscaleMethod) &&
					   !status.failure.empty()) {
				ui::native::DrawNote(std::vformat(i18n::Tr("Could not activate {}. {} remains active.", "无法启用 {}，当前仍使用 {}。"), std::make_format_args(selectedName, effectiveName)));
			}
		}

		if (const ui::Section section{ "upscaling-latency", "Latency" }; section) {
			using render::temporal::LatencyBackend;
			using render::temporal::LatencyUnavailableReason;
			const auto& latency = status.latency;
			const bool reflexActive = status.latencyBackend == LatencyBackend::kReflex;
			const bool dlssgForcesLatency =
				status.effective.frameGenerationEnabled &&
				status.effective.frameGeneration ==
					render::temporal::FrameGenerationMethod::kDLSSG;
			const char* latencyStatus = "Unavailable on this GPU or driver";
			switch (status.latencyBackend) {
			case LatencyBackend::kReflex:
				latencyStatus = dlssgForcesLatency ?
				                    "Using NVIDIA Reflex, forced on by DLSS Frame Generation" :
				                    "Using NVIDIA Reflex";
				break;
			case LatencyBackend::kAntiLag2:
				latencyStatus = "Using AMD Radeon Anti-Lag 2 (Experimental)";
				break;
			case LatencyBackend::kNone:
				switch (latency.unavailableReason) {
				case LatencyUnavailableReason::kPresentationFailed:
					latencyStatus = "Inactive because Direct3D 12 presentation failed";
					break;
				case LatencyUnavailableReason::kUpdateFailing:
					latencyStatus = "The driver is rejecting Anti-Lag 2 updates";
					break;
				case LatencyUnavailableReason::kNone:
					if (_live.Draft().latencyReduction == 0) {
						latencyStatus = "Turn Latency Reduction on to detect a supported backend";
					}
					break;
				case LatencyUnavailableReason::kUnsupportedAdapter:
				case LatencyUnavailableReason::kInitializeFailed:
					break;
				}
				break;
			}
			ui::native::DrawNote(latencyStatus);
			const std::array reductions{
				ui::ChoiceOption<std::uint32_t>{ 0, i18n::Tr("Off", "关闭"), "off" },
				ui::ChoiceOption<std::uint32_t>{ 1, i18n::Tr("On", "开启"), "on" },
				ui::ChoiceOption<std::uint32_t>{ 2, i18n::Tr("On + Boost", "开启 + 加速"), "on-boost", reflexActive }
			};
			field.Choice(&Settings::latencyReduction, reductions, { .label = i18n::Tr("Latency Reduction", "低延迟模式 (Reflex / Anti-Lag 2)") });
			field(&Settings::latencyFpsLimitEnabled, { .label = i18n::Tr("Frame Rate Limit", "帧率上限开关") });
			{
				const ui::native::DisabledScope dis(!_live.Draft().latencyFpsLimitEnabled);
				field(&Settings::latencyFpsLimit, { .label = i18n::Tr("Limit", "帧率上限 (FPS)"), .help = "Frame rate cap in FPS.", .format = "%.0f" });
			}
			{
				const ui::native::DisabledScope dis(!status.latency.markersAvailable);
				field(&Settings::latencyUseMarkers, { .label = i18n::Tr("Use Markers To Optimize", "使用延迟标记优化") });
			}
		}
	}

	void Upscaling::DrawDebug()
	{
		settings::SettingsEdit edit{ *this };
		auto& pipeline = render::TemporalPipeline::Get();
		const auto currentStatus = pipeline.GetStatus();
		const auto [renderWidth, renderHeight] =
			pipeline.Renderer().GetRenderSize();
		const auto effectiveName =
			render::temporal::presentation::Name(
				currentStatus.effective.superResolution);

		static const std::array logLevels{
			ui::ChoiceOption<std::uint32_t>{ 0, "Off", "off" },
			ui::ChoiceOption<std::uint32_t>{ 1, "Default", "default" },
			ui::ChoiceOption<std::uint32_t>{ 2, "Verbose", "verbose" }
		};
		edit.Bind(_live)
			.Choice(&Settings::streamlineLogLevel, logLevels, { .label = "Streamline logging" });
		const auto [scale, ready] = pipeline.Renderer().GetReadiness();
		ui::native::DrawNote(std::format(
			"Render: {}x{} -> {}x{} ({:.0f}%) | resources: {}",
			renderWidth,
			renderHeight,
			currentStatus.display.output.width,
			currentStatus.display.output.height,
			static_cast<double>(scale) * 100.0,
			ready ? "ready" : "not ready"));
		ui::native::DrawNote(std::format(
			"Requested: {} | effective: {}",
			MethodName(settings.upscaleMethod),
			effectiveName));
		if (currentStatus.pending.required)
			ui::native::DrawNote(std::format("Restart required: {}", currentStatus.pending.reason));
		if (!currentStatus.failure.empty())
			ui::native::DrawNote(currentStatus.failure);
		DrawDebugSnapshotRefresh(pipeline.Renderer().SuperResolutionSnapshot());
	}

	void Upscaling::DrawDebugSnapshotRefresh(render::DebugSnapshotChannel& a_snapshot)
	{
		if (!a_snapshot.HasSelection())
			return;
		if (ui::native::DrawActionButton("##upscale_refresh_snap", "Refresh snapshot"))
			a_snapshot.Refresh();
		if (a_snapshot.Pending())
			ui::native::DrawNote("Refresh pending; the previous snapshot remains visible.");
	}

	void Upscaling::CollectTelemetry(cs::telemetry::Sink& a_sink) const
	{
		render::TemporalPipeline::Get().Renderer().CollectTelemetry(a_sink);
		const auto capabilities =
			render::TemporalPipeline::Get()
				.GetFidelityFXCapabilities();
		const auto status = render::TemporalPipeline::Get().GetStatus();
		const auto latency = render::temporal::FindDiagnostics(
			status.latencyBackends, render::temporal::LatencyBackend::kReflex);
		a_sink
			.Field("reflex_available", latency.available)
			.Field("reflex_low_latency_available", latency.lowLatencyAvailable)
			.Field("reflex_latency_report_available", latency.latencyReportAvailable)
			.Field("reflex_mode", static_cast<std::uint8_t>(latency.effective.mode))
			.Field("reflex_frame_limit_us", latency.effective.frameLimitUs)
			.Field("reflex_use_markers", latency.effective.useMarkers)
			.Field("reflex_sleep_calls", latency.sleepCalls)
			.Field("reflex_sleep_failures", latency.sleepFailures)
			.Field("reflex_marker_failures", latency.markerFailures)
			.Field("reflex_report_frame", latency.reportFrame)
			.Field("reflex_simulation_to_present_us", latency.simulationToPresentUs)
			.Field("reflex_gpu_frame_time_us", latency.gpuFrameTimeUs)
			.Field("latency_pauses", status.latency.pauses);
		capabilities.fsr4SuperResolution.CollectTelemetry(a_sink, "fsr4_", false);
	}
	std::span<const FeatureDebugView> Upscaling::GetDebugViews() const noexcept
	{
		return render::TemporalPipeline::Get().Renderer().GetDebugViews();
	}
	void Upscaling::SetDebugView(std::string_view a_view) noexcept
	{
		std::uint32_t selected = 0;
		const auto views = GetDebugViews();
		for (std::size_t i = 0; i < views.size(); ++i) {
			if (views[i].id == a_view) {
				selected = static_cast<std::uint32_t>(i + 1);
				break;
			}
		}
		render::TemporalPipeline::Get().Renderer().SuperResolutionSnapshot().Select(selected);
	}

	namespace
	{
		struct AutoRegister
		{
			AutoRegister() { cs::FeatureManager::Get().Register(Upscaling::GetSingleton()); }
		};
		static AutoRegister autoRegister;
	}
}
