#include "UI/Panel.h"

#include "Menu/I18n.h"
#include "Render/FrameDispatcher.h"
#include "UI/NativeOverlay.h"
#include "UI/SearchText.h"
#include "UI/Widgets.h"
#include "World/EditorIDs.h"
#include "World/GameTime.h"
#include "World/Weather.h"
#include "World/Weather/Core.h"
#include "World/WeatherControl.h"

#include <RE/S/Sky.h>
#include <RE/T/TESWeather.h>
#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>

namespace cs::ui
{
	namespace
	{
		using theme::Palette;
		using WeatherFlag = RE::TESWeather::WeatherDataFlags;

		struct Kind
		{
			std::uint8_t mask;
			const char* en;
			const char* zh;
		};

		// A weather is listed as the first kind whose flag it carries.
		constexpr std::array kKinds{
			Kind{ static_cast<std::uint8_t>(WeatherFlag::kRainy), "Rain", "雨天" },
			Kind{ static_cast<std::uint8_t>(static_cast<std::uint8_t>(WeatherFlag::kPermAurora) | static_cast<std::uint8_t>(WeatherFlag::kAuroraFollowsSun)), "Radiation", "辐射" },
			Kind{ static_cast<std::uint8_t>(WeatherFlag::kSnow), "Dust", "沙尘" },
			Kind{ static_cast<std::uint8_t>(WeatherFlag::kCloudy), "Cloudy", "多云" },
			Kind{ static_cast<std::uint8_t>(WeatherFlag::kPleasant), "Clear", "晴朗" },
		};
		// The filter's order, from calm to rough, after "all".
		constexpr std::array kFilters{ 4, 3, 0, 1, 2 };

		[[nodiscard]] int KindOf(const RE::TESWeather& a_weather) noexcept
		{
			const auto flags = static_cast<std::uint8_t>(a_weather.weatherData[static_cast<std::size_t>(RE::TESWeather::WeatherData::kFlags)]);
			const auto found = std::ranges::find_if(kKinds, [flags](const Kind& a_kind) { return (flags & a_kind.mask) != 0; });
			return found != kKinds.end() ? static_cast<int>(found - kKinds.begin()) : -1;
		}

		[[nodiscard]] const char* KindName(int a_kind, bool a_zh) noexcept
		{
			if (a_kind < 0)
				return a_zh ? "特殊" : "Other";
			const auto& kind = kKinds[static_cast<std::size_t>(a_kind)];
			return a_zh ? kind.zh : kind.en;
		}

		[[nodiscard]] std::string NameOf(const RE::TESWeather& a_weather)
		{
			const auto name = engine::GetEditorID(&a_weather);
			return name.empty() ? std::format("0x{:08X}", a_weather.GetFormID()) : std::string(name);
		}

		[[nodiscard]] std::string Clock(float a_hour)
		{
			const int minutes = static_cast<int>(std::lround(std::fmod(std::fmod(a_hour, 24.0f) + 24.0f, 24.0f) * 60.0f)) % (24 * 60);
			return std::format("{:02d}:{:02d}", minutes / 60, minutes % 60);
		}

		// How long a value just set is shown before the engine's own is read back.
		constexpr double kHold = 0.3;
	}

	void Panel::DrawWeather()
	{
		const auto& ctx = widgets::GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const bool zh = ctx.isChinese;
		const auto* sky = RE::Sky::GetSingleton();
		const auto moment = weather::Current();
		const bool outdoors = sky && sky->mode.get() == RE::Sky::Mode::kFull && !moment.interior;
		auto* current = outdoors ? sky->currentWeather : nullptr;
		auto* locked = engine::GetLockedWeather();
		auto* dl = ImGui::GetWindowDrawList();

		DrawTitle(_page->name.In(zh));
		{
			// The weather now, and what holds or moves it.
			const ImVec2 at = ImGui::GetCursorScreenPos();
			const float width = ImGui::GetContentRegionAvail().x;
			std::string state;
			if (locked)
				state = i18n::Tr("Locked", "已锁定");
			else if (outdoors && moment.previous && sky->currentWeatherPct < 0.995f)
				state = std::format("{} {:.0f}%", i18n::Tr("Changing", "过渡中"), std::clamp(sky->currentWeatherPct, 0.0f, 1.0f) * 100.0f);
			const float height = m.FontModule() + 4.0f * s;
			const float cy = at.y + m.FontModule() * 0.5f;
			const float stateWidth = widgets::Measure(ctx.sans, m.FontSmall(), state).x;
			widgets::Text(dl, ctx.sans, m.FontSmall(), ImVec2(at.x + width - stateWidth, cy - m.FontSmall() * 0.5f), locked ? Palette::Amber : Palette::TextSecondary, state);
			const std::string kind = current ? KindName(KindOf(*current), zh) : i18n::Tr("Interior", "室内");
			const float kindWidth = widgets::Measure(ctx.serif, m.FontModule(), kind).x;
			widgets::Text(dl, ctx.serif, m.FontModule(), at, Palette::Bright, kind);
			if (current)
				widgets::Text(dl, ctx.sans, m.FontSmall(), ImVec2(at.x + kindWidth + 14.0f * s, cy - m.FontSmall() * 0.5f + 1.5f * s), Palette::TextSecondary, NameOf(*current), width - stateWidth - kindWidth - 30.0f * s);
			ImGui::Dummy(ImVec2(width, height));
		}

		widgets::SectionHeader(i18n::Tr("Time of day", "时刻"));
		const auto hour = engine::GetGameHour();
		const auto scale = engine::GetTimeScale();
		if (!hour || !scale) {
			widgets::Note(i18n::Tr("Available once a save is loaded.", "载入存档后可用。"));
		} else {
			const double now = ImGui::GetTime();
			if (now > _hourHeldUntil)
				_hourDraft = *hour;
			const auto setHour = [&](float a_hour) {
				_hourDraft = a_hour;
				_hourHeldUntil = now + kHold;
				render::PostToFrame([a_hour] { engine::SetGameHour(a_hour); });
			};
			float shownHour = _hourDraft;
			const auto clock = Clock(shownHour);
			if (widgets::SliderRow({ .id = "##hour", .label = i18n::Tr("Hour", "当前时刻"), .tip = i18n::Tr("Moves the sun, the sky and every shadow with it.", "拖动时太阳、天空与所有光影同步变化。") }, shownHour,
					{ .min = 0.0f, .max = 23.99f, .display = clock.c_str() })
					.changed)
				setHour(shownHour);

			// Marks of the day, at the climate's own sunrise and sunset.
			const float dawn = moment.climate ? moment.sunriseBegin : 5.0f;
			const float day = moment.climate ? moment.sunriseEnd : 9.0f;
			const float evening = moment.climate ? moment.sunsetBegin : 17.0f;
			const float night = moment.climate ? moment.sunsetEnd : 21.0f;
			const std::array<float, 6> hours{ (dawn + day) * 0.5f, day, (day + evening) * 0.5f, (evening + night) * 0.5f, night, 0.0f };
			const std::array<const char*, 6> names{ i18n::Tr("Sunrise", "日出"), i18n::Tr("Morning", "清晨"), i18n::Tr("Noon", "正午"), i18n::Tr("Sunset", "日落"), i18n::Tr("Dusk", "黄昏"), i18n::Tr("Midnight", "午夜") };
			int mark = -1;
			for (int i = 0; i < static_cast<int>(hours.size()); ++i) {
				const float apart = std::fabs(_hourDraft - hours[static_cast<std::size_t>(i)]);
				if ((std::min)(apart, 24.0f - apart) < 0.4f)
					mark = i;
			}
			if (widgets::SegmentedBar("##marks", names, mark))
				setHour(hours[static_cast<std::size_t>(mark)]);

			bool paused = engine::IsGameTimePaused();
			if (widgets::ToggleRow({ .id = "##pause", .label = i18n::Tr("Pause time", "暂停时间"), .tip = i18n::Tr("Holds the light still while you adjust the picture.", "让光影停在这一刻，便于对比与调整。") }, paused).changed) {
				render::PostToFrame([paused] {
					if (paused)
						engine::PauseGameTime();
					else
						engine::ResumeGameTime();
				});
			}

			if (now > _timeScaleHeldUntil)
				_timeScaleDraft = std::clamp(*scale, 0.1f, 1000.0f);
			const native::DrawScope scope;
			const native::DisabledScope disabled(paused);
			const auto row = widgets::SliderRow({ .id = "##scale",
													.label = i18n::Tr("Time scale", "时间流速"),
													.tip = i18n::Tr("How many game seconds pass in one real second.", "现实中的一秒等于游戏里的多少秒。"),
													.meta = i18n::Tr("Default 20  ·  Range 0.1 – 1000", "默认 20  ·  范围 0.1 – 1000"),
													.modified = std::fabs(_timeScaleDraft - engine::kVanillaTimeScale) > 0.05f,
													.resettable = true },
				_timeScaleDraft, { .min = 0.1f, .max = 1000.0f, .format = "%.1fx", .defaultValue = engine::kVanillaTimeScale, .logarithmic = true });
			if (row.reset) {
				_timeScaleDraft = engine::kVanillaTimeScale;
				_timeScaleHeldUntil = now + kHold;
				render::PostToFrame([] { engine::ResetTimeScale(); });
			} else if (row.changed) {
				_timeScaleHeldUntil = now + kHold;
				render::PostToFrame([value = _timeScaleDraft] { engine::SetTimeScale(value); });
			}
		}

		widgets::SectionHeader(i18n::Tr("Weather", "天气"));
		if (!outdoors) {
			widgets::Note(i18n::Tr("Go outdoors to change the weather.", "室内没有天空，到室外后可切换天气。"));
			return;
		}
		const auto all = engine::GetAllWeathers();
		if (all.empty()) {
			render::PostToFrame([] {
				if (engine::GetAllWeathers().empty())
					engine::LoadWeatherList();
			});
		}
		(void)widgets::ToggleRow({ .id = "##instant", .label = i18n::Tr("Change at once", "立即切换"), .tip = i18n::Tr("Skips the game's slow transition.", "跳过游戏的缓慢过渡。") }, _weatherInstant);
		bool hold = locked != nullptr;
		if (widgets::ToggleRow({ .id = "##lock", .label = i18n::Tr("Lock the weather", "锁定天气"), .tip = i18n::Tr("The climate and scripts cannot change it. A weather you pick below stays locked too.", "游戏的天气轮换与脚本都无法改动。锁定后在下方选择新天气，会继续保持锁定。") }, hold).changed) {
			render::PostToFrame([hold, current] {
				if (hold && current)
					engine::LockWeather(current);
				else
					engine::UnlockWeather();
			});
		}
		if (const auto catalog = weather::GetCatalog(); catalog && catalog->Continuity().active) {
			bool continuity = weather::IsContinuityEnabled();
			if (widgets::ToggleRow({ .id = "##continuity",
									   .label = i18n::Tr("Meteorological continuity", "气象连贯演进"),
									   .tip = i18n::Tr("Guides natural regional weather transitions along realistic meteorological sequences and time-of-day rhythms (quests and manual overrides stay untouched).", "引导自然区域天气按真实气象顺序与昼夜节律平滑演进（不干扰任务剧情与手动切天气）。") },
					continuity)
					.changed) {
				weather::SetContinuityEnabled(continuity);
			}
		}

		std::array<const char*, kFilters.size() + 1> kinds{ i18n::Tr("All", "全部") };
		for (std::size_t i = 0; i < kFilters.size(); ++i)
			kinds[i + 1] = KindName(kFilters[i], zh);
		(void)widgets::SegmentedBar("##kind", kinds, _weatherKind);
		ImGui::Dummy(ImVec2(0.0f, 8.0f * s));
		const ImVec2 line = ImGui::GetCursorScreenPos();
		const float width = ImGui::GetContentRegionAvail().x;
		const char* natural = i18n::Tr("Natural weather", "恢复自然天气");
		const float button = widgets::Measure(ctx.sans, m.FontValue(), natural).x + 32.0f * s;
		(void)widgets::SearchInput("##search", i18n::Tr("Name or form ID", "天气名称或 Form ID"), _weatherSearch, sizeof(_weatherSearch), width - button - 20.0f * s);
		ImGui::SetCursorScreenPos(ImVec2(line.x + width - button, line.y + 4.0f * s));
		if (widgets::Button("##natural", natural, false, ImVec2(button, 32.0f * s))) {
			render::PostToFrame([] {
				engine::UnlockWeather();
				engine::ResetWeather();
				NativeOverlay::Get().AddToast(i18n::Tr("Natural weather restored", "已恢复自然天气"), 2.0);
			});
		}
		widgets::DescribeItem(natural, i18n::Tr("Unlocks the weather and returns to what the region's climate would have.", "解除锁定，回到当前地区气候的自然轮换。"));
		ImGui::Dummy(ImVec2(0.0f, 6.0f * s));

		// The list scrolls on its own, so the controls above stay in reach.
		const float gutter = m.Gutter();
		const float height = (std::max)(240.0f * s, ImGui::GetContentRegionAvail().y - 8.0f * s);
		ImGui::SetCursorScreenPos(ImVec2(line.x - gutter, ImGui::GetCursorScreenPos().y));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(gutter, 0.0f));
		const bool visible = ImGui::BeginChild("##weathers", ImVec2(width + gutter * 2.0f, height), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
		ImGui::PopStyleVar();
		if (visible) {
			const search::Query query(_weatherSearch);
			const float rowHeight = m.GridRow();
			auto* list = ImGui::GetWindowDrawList();
			bool any = false;
			for (auto* weather : all) {
				const int kind = KindOf(*weather);
				if (_weatherKind > 0 && kind != kFilters[static_cast<std::size_t>(_weatherKind - 1)])
					continue;
				const auto name = NameOf(*weather);
				const auto form = std::format("{:08X}", weather->GetFormID());
				if (!query.Empty() && !query.Matches(search::Fold(name) + '\n' + search::Fold(form)))
					continue;
				any = true;
				const ImVec2 at = ImGui::GetCursorScreenPos();
				ImGui::PushID(static_cast<int>(weather->GetFormID()));
				const bool clicked = ImGui::InvisibleButton("##weather", ImVec2(width, rowHeight));
				const bool over = ImGui::IsItemHovered();
				const float hover = widgets::Animate(ImGui::GetItemID() + 1, over ? 1.0f : 0.0f, 20.0f);
				ImGui::PopID();
				if (clicked) {
					render::PostToFrame([weather, instant = _weatherInstant] { engine::ApplyWeather(weather, instant); });
				}
				if (!ImGui::IsItemVisible())
					continue;
				if (over) {
					ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
					widgets::ReportHover(name, engine::DescribeWeather(weather), form);
				}
				const bool active = weather == current;
				const float cy = at.y + rowHeight * 0.5f;
				const float chosen = widgets::Animate(ImGui::GetItemID() + 2, active ? 1.0f : 0.0f, 16.0f);
				widgets::RowLight(list, ImVec2(at.x - gutter, at.y), ImVec2(at.x + width + gutter * 0.6f, at.y + rowHeight), hover, chosen);
				widgets::Fill(list, at.x, at.y + rowHeight - widgets::Hair(), at.x + width, at.y + rowHeight, theme::ToU32(Palette::Line));
				const char* label = KindName(kind, zh);
				const float labelWidth = widgets::Measure(ctx.sans, m.FontSmall(), label).x;
				widgets::Text(list, ctx.sans, m.FontSmall(), ImVec2(at.x + width - labelWidth, cy - m.FontSmall() * 0.5f), theme::LerpColor(Palette::TextMuted, Palette::TextBody, (std::max)(hover, chosen)), label);
				widgets::Text(list, ctx.sans, m.FontValue(), ImVec2(at.x + 3.0f * s * hover * (1.0f - chosen), cy - m.FontValue() * 0.5f),
					theme::LerpColor(Palette::TextBody, Palette::Bright, (std::max)(hover, chosen)), name, width - labelWidth - 16.0f * s);
			}
			if (!any)
				widgets::Note(all.empty() ? i18n::Tr("Reading the weather list…", "正在读取天气列表…") : i18n::Tr("No weather matches.", "没有匹配的天气。"));
			widgets::ScrollHandle();
		}
		ImGui::EndChild();
	}
}
