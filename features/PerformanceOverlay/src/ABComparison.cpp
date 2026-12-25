#include "ABComparison.h"

#include "Log.h"
#include "Menu/I18n.h"
#include "Menu/Menu.h"
#include "Menu/Section.h"
#include "Menu/SettingsEdit.h"
#include "Render/FrameDispatcher.h"
#include "Render/ShaderInjection.h"
#include "Settings/LiveSettings.h"
#include "UI/NativeWidgetsBridge.h"
#include "UI/PanelCatalog.h"
#include "Utils/PerfUtils.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <numeric>
#include <span>
#include <sstream>
#include <stdexcept>

namespace cs::features::performance_overlay
{
	namespace
	{
		auto* L = cs::log::Get("cs.feature.performanceoverlay");

		// The two sides as the panel names them; logs and tools keep the labels.
		std::string SideName(std::string_view a_label)
		{
			if (a_label == "USER")
				return i18n::Tr("Baseline", "基准设置");
			if (a_label == "TEST")
				return i18n::Tr("Changed", "改动后");
			if (a_label == "CS off")
				return i18n::Tr("Effects off", "关闭全部效果");
			if (a_label == "CS on")
				return i18n::Tr("Effects on", "开启全部效果");
			return std::string(a_label);
		}

		const char* ValidityText(ABComparison::Validity a_validity)
		{
			switch (a_validity) {
			case ABComparison::Validity::kValid:
				return i18n::Tr("Reliable", "结果可靠");
			case ABComparison::Validity::kMarginal:
				return i18n::Tr("Rough", "结果仅供参考");
			case ABComparison::Validity::kCapped:
				return i18n::Tr("The frame rate is capped, so the result means little", "帧率被限制，结果没有意义");
			default:
				return i18n::Tr("Not enough data yet", "数据还不够");
			}
		}

		// A switch recreates resources; sample only after both gates pass.
		constexpr int kSettleFrames = 10;

		// Mean Total frame time of one window; none when it sampled nothing.
		std::optional<double> WindowMean(const ABInterval& a_interval)
		{
			double sum = 0.0;
			int count = 0;
			for (const auto& frame : a_interval.frameRows) {
				if (const auto total = std::ranges::find(frame, -1, &DrawCallRow::shaderType); total != frame.end()) {
					sum += total->frameTime;
					++count;
				}
			}
			return count ? std::optional{ sum / count } : std::nullopt;
		}

		// ABBA from B: drift cancels within each pair of windows.
		constexpr bool WindowIsB(int a_window) noexcept
		{
			return a_window % 4 == 0 || a_window % 4 == 3;
		}

		double Median(std::vector<double> a_values)
		{
			const auto middle = a_values.begin() + static_cast<std::ptrdiff_t>(a_values.size() / 2);
			std::ranges::nth_element(a_values, middle);
			if (a_values.size() % 2)
				return *middle;
			return (*middle + *std::ranges::max_element(a_values.begin(), middle)) / 2.0;
		}

		// Least-squares slope of y over x; none below two distinct x.
		std::optional<double> Slope(std::span<const std::pair<double, double>> a_points)
		{
			if (a_points.size() < 2)
				return std::nullopt;
			const auto n = static_cast<double>(a_points.size());
			double meanX = 0.0, meanY = 0.0;
			for (const auto& [x, y] : a_points) {
				meanX += x / n;
				meanY += y / n;
			}
			double covariance = 0.0, variance = 0.0;
			for (const auto& [x, y] : a_points) {
				covariance += (x - meanX) * (y - meanY);
				variance += (x - meanX) * (x - meanX);
			}
			return variance > 0.0 ? std::optional{ covariance / variance } : std::nullopt;
		}

		nlohmann::json SnapshotJson(const std::map<Feature*, toml::table>& a_snapshot)
		{
			auto result = nlohmann::json::object();
			for (const auto& [feature, values] : a_snapshot) {
				auto& output = result[std::string(feature->GetName())];
				output = nlohmann::json::object();
				for (const auto& [key, node] : values) {
					if (const auto* boolean = node.as_boolean())
						output[std::string(key.str())] = boolean->get();
					else if (const auto* integer = node.as_integer())
						output[std::string(key.str())] = integer->get();
					else if (const auto* number = node.as_floating_point())
						output[std::string(key.str())] = number->get();
					else if (const auto* text = node.as_string())
						output[std::string(key.str())] = text->get();
				}
			}
			return result;
		}

		nlohmann::json OwnershipJson(const feature_config::ShaderOwnershipConfig& a_ownership)
		{
			auto targets = nlohmann::json::object();
			for (const auto& target : engine::GetShaderInjectionTargets())
				targets[std::string(target.name)] = a_ownership.targets[target.id];
			return { { "enable_shaders", a_ownership.enableShaders }, { "targets", std::move(targets) } };
		}
	}

	ABComparison::Progress ABComparison::GetProgress() const noexcept
	{
		return { _testing, _restorePending, ScriptedRunning(), std::min(_windowsDone + 1, _windowLimit), _windowLimit, _variantB,
			_testing ? std::max(0.0, _testInterval - (Util::GetNowSecs() - _lastSwitch)) : 0.0 };
	}

	std::optional<ABComparison::Summary> ABComparison::Summarize() const
	{
		if (!_aggregator.HasResults())
			return std::nullopt;
		Summary summary;
		summary.frames = _aggregator.GetTotalFrameCount();
		summary.duration = _aggregator.GetTotalTestDuration();
		const auto& intervals = _aggregator.GetIntervals();
		std::vector<double> deltas;
		std::vector<std::pair<double, double>> currentWindows;
		for (std::size_t index = 0; index < intervals.size(); ++index) {
			const auto& interval = intervals[index];
			const auto mean = WindowMean(interval);
			if (interval.variant == ABVariant::B && mean) {
				const std::chrono::duration<double, std::ratio<60>> elapsed = interval.startTime - intervals.front().startTime;
				currentWindows.emplace_back(elapsed.count(), *mean);
			}
			// Windows pair in order, (B, A) then (A, B).
			if (index % 2) {
				const auto& first = intervals[index - 1];
				const auto firstMean = WindowMean(first);
				if (mean && firstMean && first.variant != interval.variant)
					deltas.push_back(interval.variant == ABVariant::B ? *mean - *firstMean : *firstMean - *mean);
			}
			++summary.windows;
			summary.excluded += interval.excludedFrames;
		}
		summary.pairs = static_cast<int>(deltas.size());
		summary.comparable = !deltas.empty();
		if (summary.comparable) {
			const auto n = static_cast<double>(deltas.size());
			const double average = std::accumulate(deltas.begin(), deltas.end(), 0.0) / n;
			summary.delta = static_cast<float>(average);
			summary.deltaMedian = static_cast<float>(Median(deltas));
			if (deltas.size() >= 2) {
				double squares = 0.0;
				for (const auto delta : deltas)
					squares += (delta - average) * (delta - average);
				summary.deltaStdErr = static_cast<float>(std::sqrt(squares / (n - 1.0) / n));
			}
		}
		if (const auto slope = Slope(currentWindows))
			summary.driftPerMinute = static_cast<float>(*slope);
		for (const auto& row : _aggregator.GetAggregatedResults()) {
			if (row.shaderType != -1 || !summary.comparable)
				continue;
			summary.meanA = row.meanA;
			summary.meanB = row.meanB;
			summary.medianA = row.medianA;
			summary.medianB = row.medianB;
			summary.fpsA = Util::CalcFPS(row.meanA);
			summary.fpsB = Util::CalcFPS(row.meanB);
		}
		summary.validPercent = summary.frames + summary.excluded > 0 ? 100.0f * static_cast<float>(summary.frames) / static_cast<float>(summary.frames + summary.excluded) : 0.0f;
		const bool capped = _cappedFrames * 2 > _measuredFrames;
		summary.validity = summary.comparable && summary.frames >= kMinimumSamplesForValidity && summary.duration >= kMinimumTestDuration &&
		                           summary.validPercent >= kMinimumValidFramesPercent ?
		                       (capped ? Validity::kCapped : Validity::kValid) :
		                   summary.comparable && summary.frames >= kMinimumSamplesForMarginal && summary.duration >= kMinimumDurationForMarginal ? (capped ? Validity::kCapped : Validity::kMarginal) :
		                                                                                                                                           Validity::kInsufficient;
		return summary;
	}

	void ABComparison::CaptureBaseline()
	{
		_baseline = Capture();
		_a = _b = {};
		_aggregator.Clear();
		_lastSummary.reset();
		_measuredFrames = _cappedFrames = 0;
		_scripted = false;
		_testError.clear();
	}

	void ABComparison::Abort(std::string_view a_reason) noexcept
	{
		_testError = a_reason;
		L->error("A/B test stopped: {}", _testError);
		render::PostToFrame([this] {
			try {
				SetInterval(0);
			} catch (const std::exception&) {
				// The stop path already recorded the failed restoration.
			}
		});
		Menu::ShowToast(_testError, 8.0, ui::ToastSeverity::kError, std::string(_owner.GetDisplayName()));
	}

	void ABComparison::Fail(std::string a_message)
	{
		_testError = std::move(a_message);
		Menu::ShowToast(_testError, 6.0, ui::ToastSeverity::kError, std::string(_owner.GetDisplayName()));
	}

	ABComparison::State ABComparison::Capture()
	{
		State state;
		state.ownership = engine::GetShaderOwnershipConfig();
		for (auto* feature : FeatureManager::Get().GetAll()) {
			auto values = FeatureManager::Get().SnapshotLiveSettings(*feature, true);
			if (!feature->IsHealthy() || !values)
				continue;
			state.live.emplace(feature, std::move(*values));
		}
		return state;
	}

	void ABComparison::Apply(const State& a_state, bool a_restoring)
	{
		auto& manager = FeatureManager::Get();
		if (a_state.ownership != engine::GetShaderOwnershipConfig())
			manager.ApplyShaderOwnership(a_state.ownership);
		const cs::settings::ComparisonKey key{};
		std::vector<cs::settings::PreparedLiveSettings> prepared;
		for (const auto& [feature, values] : a_state.live) {
			if (!a_restoring && !feature->IsHealthy())
				throw std::runtime_error(std::format("{} is no longer healthy", feature->GetName()));
			// Re-preparing runs finalize hooks and bumps versions, which skews timings.
			if (!a_restoring && manager.SnapshotLiveSettings(*feature, true) == values)
				continue;
			std::string error;
			auto value = manager.PrepareLiveSettings(*feature, values, cs::settings::Scope::kImmediate, cs::settings::Persist::kNo, "ABComparison::Finalize", error, &key);
			if (!value)
				throw std::runtime_error(std::format("{}: {}", feature->GetName(), error));
			if (a_restoring && !feature->IsHealthy())
				value->finalize = {};
			prepared.push_back(std::move(*value));
		}
		cs::settings::ApplyPreparedLiveSettings(prepared);
	}

	void ABComparison::Begin(State a_a, State a_b, std::string a_labelA, std::string a_labelB, int a_interval, int a_windowLimit, double a_settleSeconds)
	{
		_a = std::move(a_a);
		_b = std::move(a_b);
		_labelA = std::move(a_labelA);
		_labelB = std::move(a_labelB);
		_aggregator.Clear();
		_lastSummary.reset();
		_measuredFrames = _cappedFrames = 0;
		auto describe = [](const State& a_state) {
			auto json = SnapshotJson(a_state.live);
			json["ShaderOwnership"] = OwnershipJson(a_state.ownership);
			return json;
		};
		_aggregator.SetSettingsA(describe(_a));
		_aggregator.SetSettingsB(describe(_b));
		_variantB = true;
		_windowsDone = 0;
		_windowLimit = a_windowLimit;
		_scripted = a_windowLimit > 0;
		_settleSeconds = a_settleSeconds;
		_framesSinceSwitch = 0;
		_aggregator.OnABSwitch(ABVariant::B);
		_lastSwitch = Util::GetNowSecs();
		_testInterval = a_interval;
		_testError.clear();
		_testing = true;
		cs::settings::liveComparisonActive = true;
	}

	void ABComparison::SetInterval(int a_interval)
	{
		if (!a_interval) {
			if (_testing || _restorePending) {
				try {
					Apply(_b, true);
				} catch (const std::exception& error) {
					// Leave the run so shaders stop toggling; a retry restores.
					const auto message = std::format("{} restoration failed: {}", _labelB, error.what());
					_testError += (_testError.empty() ? "" : "; ") + message;
					L->error("{}", _testError);
					_testing = false;
					_restorePending = true;
					_testInterval = 0;
					_aggregator.OnTestEnd();
					throw std::runtime_error(message);
				}
				_aggregator.OnTestEnd();
				_lastSummary = Summarize();
				if (_scripted)
					LogSummary();
			}
			_testing = false;
			_restorePending = false;
			cs::settings::liveComparisonActive = false;
			_testInterval = 0;
			return;
		}
		if (_restorePending)
			throw std::runtime_error(std::format("Restore {} before starting another comparison", _labelB));
		if (_testing) {
			if (_scripted)
				throw std::runtime_error("A scripted comparison is running; stop it first");
			_testInterval = a_interval;
			_testError.clear();
			return;
		}
		if (_baseline.live.empty())
			throw std::runtime_error("No healthy live-effect settings are available for A/B testing");
		auto test = Capture();
		if (test.live.size() != _baseline.live.size())
			throw std::runtime_error("Loaded features changed; capture a new USER baseline");
		for (const auto& [feature, values] : test.live) {
			(void)values;
			if (!_baseline.live.contains(feature))
				throw std::runtime_error("Loaded features changed; capture a new USER baseline");
		}
		if (test == _baseline)
			throw std::runtime_error("USER and TEST live settings are identical");
		Begin(_baseline, std::move(test), "USER", "TEST", a_interval, 0, RunOptions{}.settleSeconds);
	}

	void ABComparison::StartRun(const Variant& a_variant, const RunOptions& a_options, std::string a_labelA, std::string a_labelB)
	{
		if (_testing || _restorePending)
			throw std::runtime_error("A comparison is already running");
		if (a_options.windowSeconds < 1 || a_options.cycles < 1)
			throw std::runtime_error("A run needs at least one cycle of one-second windows");
		if (a_options.settleSeconds < kMinSettleSeconds || a_options.settleSeconds >= a_options.windowSeconds) {
			throw std::runtime_error(std::format("settleSeconds must be from {} up to but not including windowSeconds ({})",
				kMinSettleSeconds, a_options.windowSeconds));
		}
		const cs::settings::ComparisonKey pass{};
		auto current = Capture();
		auto variant = current;
		for (const auto& [feature, overrides] : a_variant.settings) {
			const auto live = variant.live.find(feature);
			if (live == variant.live.end())
				throw std::runtime_error(std::format("{} has no live settings to compare (not loaded or not healthy)", feature->GetName()));
			for (const auto& [key, node] : overrides) {
				if (!live->second.contains(key))
					throw std::runtime_error(std::format("{}.{} is not a comparable live setting", feature->GetName(), key.str()));
				live->second.insert_or_assign(key, node);
			}
			if (std::string error; !FeatureManager::Get().PrepareLiveSettings(*feature, live->second, cs::settings::Scope::kImmediate, cs::settings::Persist::kNo, "ABComparison::StartRun", error, &pass))
				throw std::runtime_error(std::format("{}: {}", feature->GetName(), error));
		}
		if (a_variant.ownership)
			variant.ownership = *a_variant.ownership;
		if (variant == current)
			throw std::runtime_error("The variant changes nothing from the current state");
		Begin(std::move(variant), std::move(current), std::move(a_labelA), std::move(a_labelB), a_options.windowSeconds, a_options.cycles * 2, a_options.settleSeconds);
	}

	void ABComparison::StartCostRun(const RunOptions& a_options)
	{
		if (!engine::GetShaderOwnershipConfig().enableShaders)
			throw std::runtime_error("Custom shaders are already off; turn them on to measure their cost");
		auto ownership = engine::GetShaderOwnershipConfig();
		ownership.enableShaders = false;
		StartRun({ .ownership = ownership }, a_options, "CS off", "CS on");
	}

	void ABComparison::Update(double a_now, const std::vector<DrawCallRow>& a_rows, bool a_capped)
	{
		if (!_testing)
			return;
		for (const auto& [feature, values] : _b.live) {
			(void)values;
			if (!feature->IsHealthy())
				throw std::runtime_error(std::format("{} was quarantined", feature->GetName()));
		}
		++_framesSinceSwitch;
		if (_framesSinceSwitch >= kSettleFrames && a_now - _lastSwitch >= _settleSeconds) {
			++_measuredFrames;
			_cappedFrames += a_capped;
			// Per-type rows freeze without draw profiling; scripted runs keep Total.
			if (!_scripted) {
				_aggregator.OnFrame(a_rows);
			} else if (const auto total = std::ranges::find(a_rows, -1, &DrawCallRow::shaderType); total != a_rows.end()) {
				_aggregator.OnFrame({ *total });
			}
		}
		if (a_now - _lastSwitch > static_cast<double>(_testInterval)) {
			++_windowsDone;
			if (_scripted && _windowsDone >= _windowLimit) {
				SetInterval(0);
				return;
			}
			if (const bool variantB = WindowIsB(_windowsDone); variantB != _variantB) {
				Apply(variantB ? _b : _a);
				_variantB = variantB;
			}
			_aggregator.OnABSwitch(_variantB ? ABVariant::B : ABVariant::A);
			_lastSwitch = a_now;
			_framesSinceSwitch = 0;
		}
	}

	void ABComparison::LogSummary() const
	{
		if (!_lastSummary)
			return;
		const auto& summary = *_lastSummary;
		if (!summary.comparable) {
			L->info("{} vs {}: not measured, {} windows, {}", _labelB, _labelA, summary.windows, ValidityName(summary.validity));
			return;
		}
		L->info("{} vs {}: {} {:.2f} ms ({:.1f} FPS), {} {:.2f} ms ({:.1f} FPS), {}, {} windows, {}",
			_labelB, _labelA, _labelB, summary.meanB, summary.fpsB, _labelA, summary.meanA, summary.fpsA, DescribeDelta(summary),
			summary.windows, ValidityName(summary.validity));
	}

	std::string ABComparison::DescribeDelta(const Summary& a_summary)
	{
		auto text = std::format("delta {:+.2f}{} ms (median {:+.2f}, {} pairs)", a_summary.delta,
			a_summary.deltaStdErr ? std::format(" \u00b1 {:.2f}", *a_summary.deltaStdErr) : std::string{},
			a_summary.deltaMedian, a_summary.pairs);
		if (a_summary.driftPerMinute)
			text += std::format(", drift {:+.2f} ms/min", *a_summary.driftPerMinute);
		return text;
	}

	std::string ABComparison::CostHelp() const
	{
		std::string unaffected;
		for (auto* feature : FeatureManager::Get().GetAll()) {
			if (!feature->IsActive())
				continue;
			if (feature->FollowsShaderOwnership() || !feature->IsInMenu())
				continue;
			const auto* module = ui::catalog::FindModule(feature->GetName());
			unaffected += unaffected.empty() ? "" : i18n::Tr(", ", "、");
			unaffected += module ? std::string_view(module->name.In(i18n::IsChinese())) : feature->GetDisplayName();
		}
		const RunOptions options;
		auto text = std::vformat(i18n::Tr("Turns the effects off and on every {} seconds, {} times over. The plugin's own small overhead is not part of the result.",
									 "每 {} 秒关闭再开启一次全部效果，共 {} 轮。本插件自身的少量固定开销不计入结果。"),
			std::make_format_args(options.windowSeconds, options.cycles));
		if (!unaffected.empty())
			text += std::vformat(i18n::Tr(" These stay on: {}.", "以下模块始终开启，也不计入：{}。"), std::make_format_args(unaffected));
		return text;
	}

	std::expected<void, std::string> ABComparison::Try(const std::function<void()>& a_action)
	{
		try {
			a_action();
		} catch (const std::exception& error) {
			return std::unexpected(error.what());
		}
		return {};
	}

	void ABComparison::Attempt(std::function<void()> a_action)
	{
		render::PostToFrame([this, action = std::move(a_action)] {
			if (auto result = Try(action); !result)
				Fail(std::move(result.error()));
		});
	}

	void ABComparison::DrawControls()
	{
		ui::native::DrawNote("Capture USER before editing TEST. Set the interval to 0 to restore TEST.");
		if (_restorePending && ui::native::DrawActionButton("##ab_retry", std::format("{}{}", i18n::Tr("Restore again: ", "重新恢复："), SideName(_labelB))))
			Attempt([this] { SetInterval(0); });
		if (ui::native::DrawActionButton("##ab_capture", "Capture USER Baseline", {}, _testing || _restorePending))
			CaptureBaseline();
		{
			const ui::native::DisabledScope disabled{ ScriptedRunning() };
			int interval = _testInterval;
			if (ui::EditSetting({ "overlay-ab-test-interval", { .label = "A/B Test Interval" } }, interval, 0, cs::settings::Range{ 0, 10 }).changed)
				Attempt([this, interval] { SetInterval(interval); });
		}
	}

	void ABComparison::DrawCostControls()
	{
		if (ui::native::DrawActionButton("##ab_cost", "Measure CS cost", {}, _testing || _restorePending))
			Attempt([this] { StartCostRun(RunOptions{}); });
		if (ScriptedRunning() && ui::native::DrawActionButton("##ab_stop", "Stop Scripted Comparison"))
			Attempt([this] { SetInterval(0); });
		ui::native::DrawNote(CostHelp());
	}

	void ABComparison::DrawResults()
	{
		if (_testing) {
			const auto progress = GetProgress();
			const auto side = SideName(_variantB ? _labelB : _labelA);
			auto line = std::vformat(i18n::Tr("Measuring: {}, {:.0f} seconds left", "正在测量：{}，还剩 {:.0f} 秒"), std::make_format_args(side, progress.windowSecondsLeft));
			if (progress.scripted)
				line += std::vformat(i18n::Tr(" (part {} of {})", "（第 {} 段，共 {} 段）"), std::make_format_args(progress.window, progress.windows));
			ui::native::DrawNote(line);
		}
		if (!_testError.empty())
			ui::native::DrawNote(std::format("{}{}", i18n::Tr("The test stopped: ", "测试中止："), _testError));
		const auto summary = Summarize();
		if (!summary)
			return;
		if (summary->comparable) {
			const auto line = [](std::string_view a_label, double a_ms, double a_fps) {
				ui::native::DrawNote(std::format("{}{}{:.2f} ms · {:.0f} FPS", SideName(a_label), i18n::Tr(": ", "："), a_ms, a_fps));
			};
			line(_labelA, summary->meanA, summary->fpsA);
			line(_labelB, summary->meanB, summary->fpsB);
			ui::native::DrawNote(std::format("{}{:+.2f}{} ms", i18n::Tr("Difference per frame: ", "每帧相差："), summary->delta,
				summary->deltaStdErr ? std::format(" ± {:.2f}", *summary->deltaStdErr) : std::string{}));
		}
		const char* validity = ValidityText(summary->validity);
		ui::native::DrawNote(std::vformat(i18n::Tr("{}. {} frames in {:.0f} seconds, {} left out.", "{}。共 {} 帧、{:.0f} 秒，剔除 {} 帧。"),
			std::make_format_args(validity, summary->frames, summary->duration, summary->excluded)));
	}
}
