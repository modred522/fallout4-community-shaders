#include "PerformanceOverlay.h"

#include "Log.h"
#include "Menu/Menu.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "Render/FrameBoundary.h"
#include "Render/FrameDispatcher.h"
#include "Render/FrameProfiler.h"
#include "Render/RenderHooks.h"
#include "Render/ShaderSubclassHooks.h"
#include "Render/TemporalPipeline.h"
#include "Telemetry/Telemetry.h"
#include "UI/NativeOverlay.h"
#include "Utils/PerfUtils.h"

#include <RE/B/BSShaderManager.h>

#include <algorithm>
#include <cmath>
#include <numeric>
#include <sstream>
#include <stdexcept>

namespace cs::features
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.performanceoverlay");

		float Percentage(float a_part, float a_total)
		{
			return a_total > 0.0f ? a_part / a_total * 100.0f : 0.0f;
		}

		float CostPerCall(float a_ms, float a_calls)
		{
			return a_calls > 0.0f ? a_ms / a_calls : 0.0f;
		}

		const char* ShaderTooltip(int a_type)
		{
			using Type = RE::BSShaderManager::ShaderEnum;
			switch (static_cast<Type>(a_type)) {
			case Type::kSky:
				return "Draw calls for the sky dome, clouds, and related effects.";
			case Type::kWater:
				return "Draw calls for water surfaces and effects.";
			case Type::kLighting:
				return "Draw calls for dynamic and static lighting passes.";
			case Type::kEffect:
				return "Draw calls for special effects, particles, and post-processing.";
			case Type::kUtility:
				return "Draw calls for utility passes, such as shadow masks or G-buffer fills.";
			case Type::kDistantTree:
				return "Draw calls for distant tree rendering (LOD vegetation).";
			case Type::kParticle:
				return "Draw calls for particle systems (smoke, sparks, etc.).";
			case Type::kBloodSpatter:
				return "Draw calls for blood splatter effects.";
			case Type::kImageSpace:
				return "Draw calls for image space post-processing effects.";
			default:
				return "Draw calls for this shader type.";
			}
		}
	}

	PerformanceOverlay* PerformanceOverlay::GetSingleton()
	{
		static PerformanceOverlay instance;
		return &instance;
	}

	bool PerformanceOverlay::Configure(const toml::table& a_config, std::string& a_error)
	{
		return _live.Configure(a_config, a_error);
	}

	void PerformanceOverlay::Load()
	{
		engine::InstallShaderSubclassHooks();
		if (!engine::EnsureDrawProfilingInstalled())
			FailLoad("Cannot install shader draw timing boundary");
		render::profiling::SetEnabled(false);
		QueryPerformanceFrequency(&_frequency);
		QueryPerformanceCounter(&_lastFrame);
		if (!render::RegisterPreSwap(*this, [this] { QueryPerformanceCounter(&_presentStart); }) ||
			!render::RegisterPostSwap(*this, [this] {
				AccumulatePresentTime();
				TickFrame();
			}))
			L->warn("Present timing unavailable; frame boundary callbacks were not registered");
		L->info("Loaded: ShowInOverlay={} FrameHistorySize={} toggle_hotkey={}",
			settings.ShowInOverlay, settings.FrameHistorySize, settings.toggleHotkey);
	}

	std::expected<void, std::string> PerformanceOverlay::StartComparison(const performance_overlay::ABComparison::Variant& a_variant, const performance_overlay::ABComparison::RunOptions& a_options)
	{
		return performance_overlay::ABComparison::Try([&] {
			if (a_variant.Empty())
				_comparison.StartCostRun(a_options);
			else
				_comparison.StartRun(a_variant, a_options, "variant", "current");
		});
	}

	std::expected<void, std::string> PerformanceOverlay::StopComparison()
	{
		return performance_overlay::ABComparison::Try([&] { _comparison.SetInterval(0); });
	}

	void PerformanceOverlay::AccumulatePresentTime()
	{
		LARGE_INTEGER end;
		QueryPerformanceCounter(&end);
		const auto ms = static_cast<float>(static_cast<double>(end.QuadPart - _presentStart.QuadPart) * 1000.0 / static_cast<double>(_frequency.QuadPart));
		_smoothPresentMs = _smoothPresentMs * 0.95f + ms * 0.05f;
	}

	bool PerformanceOverlay::FramesCapped() const
	{
		return _frameGeneration || (_refreshHz > 0.0f && _fps >= _refreshHz * 0.97f);
	}

	void PerformanceOverlay::OnDataLoaded()
	{
		_comparison.CaptureBaseline();
		QueryPerformanceCounter(&_lastFrame);
		_history.Resize(static_cast<std::size_t>(settings.FrameHistorySize));
		_postHistory.Resize(static_cast<std::size_t>(settings.FrameHistorySize));
		DEVMODEW mode{};
		mode.dmSize = sizeof(mode);
		if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode))
			_refreshHz = std::max(30.0f, static_cast<float>(mode.dmDisplayFrequency));
	}

	void PerformanceOverlay::OnRuntimeQuarantined(std::string_view, std::string_view) noexcept
	{
		render::profiling::SetEnabled(false);
		_comparison.Abort("Performance Overlay was quarantined; restart required");
	}

	void PerformanceOverlay::UpdateGraphValues()
	{
		_history.Resize(static_cast<std::size_t>(settings.FrameHistorySize));
		_postHistory.Resize(static_cast<std::size_t>(settings.FrameHistorySize));
		LARGE_INTEGER counter{};
		QueryPerformanceCounter(&counter);
		_frameMs = Util::CalcFrameTime(counter.QuadPart - _lastFrame.QuadPart, _frequency.QuadPart);
		_lastFrame = counter;
		_fps = Util::CalcFPS(_frameMs);
		AccumulateFrameStats();
		if (_overlayFrequency.QuadPart == 0) {
			QueryPerformanceFrequency(&_overlayFrequency);
			QueryPerformanceCounter(&_lastUpdate);
		}
		QueryPerformanceCounter(&counter);
		const float delta = static_cast<float>(counter.QuadPart - _lastUpdate.QuadPart) /
		                    static_cast<float>(_overlayFrequency.QuadPart);
		_lastUpdate = counter;

		// The open hitch would dominate the graph scale.
		if (!_graphGate.ShouldSample(++_hostTick))
			return;

		const float oldFrame = _history.GetData()[_history.GetHeadIdx()];
		_history.Push(_frameMs);
		const auto samples = _history.GetData();
		if (_frameMs > _maxFrameMs)
			_maxFrameMs = _frameMs;
		else if (_frameMs < _minFrameMs)
			_minFrameMs = _frameMs;
		else if (oldFrame == _minFrameMs)
			_minFrameMs = *std::ranges::min_element(samples);
		else if (oldFrame == _maxFrameMs)
			_maxFrameMs = *std::ranges::max_element(samples);
		_averageMs = std::accumulate(samples.begin(), samples.end(), 0.0f) / static_cast<float>(samples.size());
		float variance{};
		for (float sample : samples) {
			const float diff = sample - _averageMs;
			variance += diff * diff;
		}
		const float deviation = std::sqrt(variance / static_cast<float>(samples.size()));
		const float spread = std::clamp(deviation * Settings::kGraphSpreadMultiplier,
			Settings::kGraphMinSpread, Settings::kGraphMaxSpread);
		_graphMin += Settings::kSmoothingFactor * (std::max(0.0f, _averageMs - spread) - _graphMin);
		_graphMax += Settings::kSmoothingFactor * (_averageMs + spread - _graphMax);
		if (_frameGeneration) {
			_postHistory.Push(_frameMs / _postMultiplier);
		}
		if (_smoothFrameWeight > 0.0 && _smoothTimeSumMs > 0.0) {
			_displayMs = static_cast<float>(_smoothTimeSumMs / _smoothFrameWeight);
			_displayFps = Util::CalcFPS(_displayMs);
		} else {
			_displayMs = _frameMs;
			_displayFps = _fps;
		}
		if (_frameGeneration) {
			_postDisplayMs = _displayMs / _postMultiplier;
			_postDisplayFps = _displayFps * _postMultiplier;
		}
		// Avg and 1% low sort the whole window, so they refresh on an interval.
		_updateTimer += delta;
		if (_updateTimer >= std::max(settings.UpdateInterval, Settings::kMinStatsRefreshSeconds)) {
			UpdateFrameStats();
			_updateTimer = 0.0f;
		}
	}

	void PerformanceOverlay::AccumulateFrameGeneration(double a_decay)
	{
		const auto diagnostics = render::TemporalPipeline::Get().GetFrameGenerationDiagnostics(false);
		const bool baseline = std::exchange(_postBaseline, true);
		const auto presented = diagnostics.providerPresentedFrames - _presentedFrames;
		const auto dispatches = diagnostics.dispatches - _dispatches;
		_presentedFrames = diagnostics.providerPresentedFrames;
		_dispatches = diagnostics.dispatches;
		_frameGeneration = diagnostics.active;
		_postMeasured = _frameGeneration && diagnostics.providerPresentedFrameCountAvailable;
		// A provider that reports no count generates one frame per real frame.
		if (!_postMeasured)
			_postMultiplier = Settings::kFrameGenerationMultiplier;
		// Presents outside measured generation still count, so the ratio restarts.
		if (!_postMeasured || !baseline) {
			_smoothPresented = _smoothDispatches = 0.0;
			return;
		}
		_smoothPresented = _smoothPresented * a_decay + static_cast<double>(presented);
		_smoothDispatches = _smoothDispatches * a_decay + static_cast<double>(dispatches);
		if (_smoothDispatches > 0.0)
			_postMultiplier = std::max(1.0f, static_cast<float>(_smoothPresented / _smoothDispatches));
	}

	void PerformanceOverlay::ResetFrameStats()
	{
		_postBaseline = false;
		_smoothTimeSumMs = 0.0;
		_smoothFrameWeight = 0.0;
		_windowFrameMs.clear();
		_windowSumMs = 0.0;
		_windowAvgMs = 0.0f;
		_windowP99Ms = 0.0f;
	}

	void PerformanceOverlay::AccumulateFrameStats()
	{
		if (_frameMs <= 0.0f)
			return;
		// Decay by elapsed time, not frame count; the sums' ratio stays frames / time.
		const double timeConstantMs = std::max(settings.UpdateInterval, Settings::kMinSmoothingSeconds) * 1000.0;
		const double decay = std::exp(-_frameMs / timeConstantMs);
		_smoothTimeSumMs = _smoothTimeSumMs * decay + _frameMs;
		_smoothFrameWeight = _smoothFrameWeight * decay + 1.0;
		AccumulateFrameGeneration(decay);

		// Hitches stay in so the average matches frames / elapsed time.
		_windowFrameMs.push_back(_frameMs);
		_windowSumMs += _frameMs;
		constexpr double windowMs = Settings::kStatsWindowSeconds * 1000.0;
		while (_windowFrameMs.size() > 1 && _windowSumMs - _windowFrameMs.front() >= windowMs) {
			_windowSumMs -= _windowFrameMs.front();
			_windowFrameMs.pop_front();
		}
	}

	void PerformanceOverlay::UpdateFrameStats()
	{
		if (_windowFrameMs.empty() || _windowSumMs < Settings::kStatsMinSeconds * 1000.0) {
			_windowAvgMs = 0.0f;
			_windowP99Ms = 0.0f;
			return;
		}
		_windowAvgMs = static_cast<float>(_windowSumMs / static_cast<double>(_windowFrameMs.size()));
		// 1% low is the FPS of the 99th percentile frame time.
		std::vector<float> sorted(_windowFrameMs.begin(), _windowFrameMs.end());
		const auto index = static_cast<std::size_t>(0.99 * static_cast<double>(sorted.size() - 1));
		std::nth_element(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(index), sorted.end());
		_windowP99Ms = sorted[index];
	}

	void PerformanceOverlay::TickFrame()
	{
		// A cost run needs frame time only, so draw profiling stays off for it.
		const bool overlayVisible = ui::NativeOverlay::Get().IsPerfHudVisible() || _comparison.Testing();
		const bool drawTimings = _comparison.WantsDrawTimings();
		const bool consuming = overlayVisible || drawTimings || _comparison.Testing();
		render::profiling::SetEnabled(drawTimings);
		if (drawTimings)
			render::profiling::KeepActive();
		if (!consuming) {
			QueryPerformanceCounter(&_lastFrame);
			_overlayFrequency = {};
			_graphGate = {};
			ResetFrameStats();
			return;
		}
		UpdateGraphValues();
		if (!_comparison.Testing())
			return;
		render::PostToFrame([this, rows = BuildRows(_frameMs), now = Util::GetNowSecs(), capped = FramesCapped()] {
			try {
				if (_comparison.Testing())
					_comparison.Update(now, rows, capped);
			} catch (const std::exception& error) {
				_comparison.Abort(error.what());
			}
		});
	}

	std::vector<DrawCallRow> PerformanceOverlay::BuildRows(float a_totalMs) const
	{
		std::vector<DrawCallRow> rows;
		float measured{}, calls{};
		const auto timings = render::profiling::GetShaderTimings();
		for (const auto& timing : timings) {
			measured += timing.milliseconds;
			calls += timing.calls;
		}
		for (const auto& timing : timings) {
			rows.push_back({ timing.name, timing.type, static_cast<int>(timing.calls),
				timing.milliseconds, Percentage(timing.milliseconds, measured),
				CostPerCall(timing.milliseconds, timing.calls),
				ShaderTooltip(timing.type),
				true, {}, {} });
		}
		float other = a_totalMs - measured;
		if (std::abs(other) < 1e-4f)
			other = 0.0f;
		const float timedPasses = render::profiling::GetProfiler().GetTotalTimeMs();
		// Capped at the unattributed time it is carved from.
		const float present = std::min(_smoothPresentMs, std::max(0.0f, other));
		const float remainingOther = std::max(0.0f, other - present);
		rows.push_back({ "Timed passes:", -3, -1, timedPasses, Percentage(timedPasses, a_totalMs), 0.0f,
			"GPU time of every profiled pass, including engine passes such as the deferred composite and landscape prepass.", true, {}, {} });
		rows.push_back({ "Present:", -4, -1, present, Percentage(present, a_totalMs), 0.0f,
			"CPU time spent waiting inside Main::Swap, which presents the frame. Capped at the frame time not attributed to shader types, so it can read lower than the measured wait.", true, {}, {} });
		rows.push_back({ "Other:", -2, -1, remainingOther, Percentage(remainingOther, a_totalMs), 0.0f,
			"Frame time not attributed to any measured shader type or to Present. This includes UI, post-processing, engine work, and timed passes (whose GPU time is shown separately).", true, {}, {} });
		rows.push_back({ "Total:", -1, static_cast<int>(calls), a_totalMs, 100.0f,
			CostPerCall(a_totalMs, calls), "Total frame time.", true, {}, {} });
		return rows;
	}

	void PerformanceOverlay::DrawSettings()
	{
		cs::settings::SettingsEdit edit{ *this };
		const auto field = edit.Bind(_live);
		constexpr auto clamped = ui::SliderFlags::kAlwaysClamp;
		if (const ui::Section section{ "overlay-content", "Display Options" }; section) {
			field(&Settings::ShowInOverlay);
			if (_live.Draft().ShowInOverlay) {
				field(&Settings::ShowFPS);
				field(&Settings::ShowDrawCalls);
				field(&Settings::ShowVRAM);
				field(&Settings::ShowCSPasses);
			}
		}
		if (_live.Draft().ShowInOverlay) {
			if (const ui::Section section{ "overlay-layout", "Appearance" }; section) {
				field(&Settings::UpdateInterval, { .help = "How long the FPS readout averages over.", .format = "%.2f seconds", .flags = clamped });
				field(&Settings::FrameHistorySize, { .format = "%d", .flags = clamped });
			}
		}
		if (const ui::Section section{ "overlay-ab-test", "A/B Testing" }; section) {
			_comparison.DrawControls();
			_comparison.DrawCostControls();
			_comparison.DrawResults();
		}
	}

	void PerformanceOverlay::RestoreDefaultSettings()
	{
		_comparison.SetInterval(0);
		_history.Resize(600);
		_postHistory.Resize(600);
		_displayMs = _displayFps = _postDisplayMs = _postDisplayFps = 0.0f;
		ResetFrameStats();
		_graphMin = 0.0f;
		_graphMax = 50.0f;
		_minFrameMs = 1000.0f;
		_maxFrameMs = 0.0f;
	}

	void PerformanceOverlay::CollectTelemetry(cs::telemetry::Sink& a_sink) const
	{
		a_sink.Field("enabled", settings.ShowInOverlay)
			.Field("fps", static_cast<double>(_displayFps))
			.Field("frame_ms", static_cast<double>(_frameMs))
			.Field("avg_ms", static_cast<double>(_windowAvgMs))
			.Field("refresh_hz", static_cast<double>(_refreshHz))
			.Field("frame_history_size", static_cast<std::int64_t>(settings.FrameHistorySize))
			.Field("engine_frame_sequence", static_cast<std::int64_t>(render::profiling::FrameSequence()))
			.Field("ab_testing", _comparison.Testing())
			.Field("ab_restore_pending", _comparison.RestorePending())
			.Field("ab_scripted_running", _comparison.ScriptedRunning())
			.Field("post_fg_shown", _frameGeneration)
			.Field("post_fg_measured", _postMeasured)
			.Field("post_fg_multiplier", static_cast<double>(_postMultiplier))
			.Field("vram_available", _vramBudget > 0)
			.Field("vram_used_mb", static_cast<std::int64_t>(_vramUsed / (1024 * 1024)))
			.Field("vram_budget_mb", static_cast<std::int64_t>(_vramBudget / (1024 * 1024)));
	}

	namespace
	{
		struct AutoRegister
		{
			AutoRegister() { FeatureManager::Get().Register(PerformanceOverlay::GetSingleton()); }
		};
		static AutoRegister _autoRegister;
	}
}
