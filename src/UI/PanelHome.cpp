#include "UI/Panel.h"

#include "Diagnostics/BugReport.h"
#include "Feature.h"
#include "Menu/I18n.h"
#include "Menu/Menu.h"
#include "PostProcessing.h"
#include "Render/FrameDispatcher.h"
#include "Render/FrameProfiler.h"
#include "Render/ShaderCacheClear.h"
#include "Settings/PresetManager.h"
#include "UI/NativeOverlay.h"
#include "UI/StyleGallery.h"
#include "UI/Widgets.h"
#include "Utils/PathUtf8.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <format>
#include <utility>

namespace cs::ui
{
	namespace
	{
		using theme::Palette;

		// The color settings most often reached for.
		constexpr std::array<std::string_view, 4> kQuickRows{ "StyleStrength", "ExposureCompensation", "Sharpening", "SplitCompare" };

		// The built-in presets as a scale, from fast to detailed.
		constexpr std::array<const char*, 3> kTiers{ "Performance", "High", "Ultra" };

		void Toast(const std::string& a_text, NativeOverlay::ToastTone a_tone = NativeOverlay::ToastTone::kInfo)
		{
			NativeOverlay::Get().AddToast(a_text, a_tone == NativeOverlay::ToastTone::kError ? 3.5 : 2.2, a_tone);
		}
	}

	// ---- overview ----

	void Panel::DrawOverview()
	{
		const bool zh = i18n::IsChinese();
		const float s = widgets::GetFrameContext().metrics.scale;
		const bool bypassed = FeatureManager::Get().IsGlobalBypassActive();
		bool on = !bypassed;
		const widgets::ModuleHeaderText title{
			.name = _page->name.In(zh),
			.caption = zh ? _page->name.en : "",
			.state = i18n::Tr("All effects", "全部效果"),
			.stateTip = i18n::Tr("Turns every Commonwealth Shaders effect off to compare with the original game. Settings are kept.", "一次关闭所有 Commonwealth Shaders 效果，与原版画面对比，设置不会丢失。"),
		};
		if (widgets::ModuleHeader("##title", title, &on, false, true).toggled)
			NativeOverlay::Get().ToggleGlobalBypass();
		if (bypassed)
			widgets::Note(i18n::Tr("Showing the original game. Your settings are kept.", "正在显示原版画面，设置已保留。"), true);

		DrawPresets();

		auto* post = features::PostProcessing::GetSingleton();
		if (auto* module = Find("PostProcessing"); post && module && post->IsEnabled()) {
			widgets::SectionHeader(i18n::Tr("Color", "调色"));
			ImGui::Dummy(ImVec2(0.0f, 7.0f * s));
			const auto& style = post->CurrentSettings().colorStyle;
			const auto name = StyleGallery::ShortName(style, zh, post->ActiveStyleDisplayName(zh));
			auto tile = StyleGallery::Tile(style, _status.styleAtlas);
			tile.id = "##style";
			tile.title = name;
			tile.tag = i18n::Tr("All styles  ›", "全部风格  ›");
			tile.size = ImVec2(ImGui::GetContentRegionAvail().x, std::floor(134.0f * s));
			switch (widgets::StyleBanner(tile)) {
			case 2:
				Go("PostProcessing");
				break;
			case -1:
				StyleGallery::Step(-1);
				break;
			case 1:
				StyleGallery::Step(1);
				break;
			default:
				break;
			}
			ImGui::Dummy(ImVec2(0.0f, 4.0f * s));
			ImGui::PushID("quick");
			Run(*module, { .pass = native::Pass::kPicked, .feature = "PostProcessing", .picked = kQuickRows });
			ImGui::PopID();
		}

		DrawModuleGrid();
	}

	void Panel::DrawPresets()
	{
		const auto& ctx = widgets::GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		auto& presets = PresetManager::Get();
		if (presets.List().empty())
			presets.Refresh();

		widgets::SectionHeader(i18n::Tr("Quality", "画质档位"));
		int tier = -1;
		for (int i = 0; i < static_cast<int>(kTiers.size()); ++i)
			if (presets.activeIdentity == MakePresetIdentity('B', kTiers[static_cast<std::size_t>(i)]))
				tier = i;
		const bool modified = tier >= 0 && presets.IsActiveModified();
		std::array<std::string, 3> tierStrings{
			i18n::Tr("Performance", "性能"),
			i18n::Tr("High", "高"),
			i18n::Tr("Ultra", "极致")
		};
		if (modified)
			tierStrings[static_cast<std::size_t>(tier)] += i18n::Tr(" · Edited", " · 已改");
		const std::array<const char*, 3> labels{ tierStrings[0].c_str(), tierStrings[1].c_str(), tierStrings[2].c_str() };
		if (widgets::SegmentedBar("##tier", labels, tier, 44.0f * s, modified))
			if (const auto* preset = presets.FindByIdentity(MakePresetIdentity('B', kTiers[static_cast<std::size_t>(tier)])))
				ApplyPreset(*preset);
		if (ImGui::IsMouseHoveringRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax()) && ImGui::IsWindowHovered())
			widgets::ReportHover(i18n::Tr("Quality", "画质档位"),
				modified ? i18n::Tr("Active tier has custom tweaks. Click it again to restore its defaults, or pick another tier. Upscaling, HDR and display settings are never changed.", "当前档位已有手动调整；再次点击可一键恢复该档位默认，或切换其他档位。超分、帧生成、HDR 与显示偏好不会被覆盖。") :
						   i18n::Tr("Sets all visual modules to one curated tier at once (Performance: high FPS with full Scene Engine & visual uplift; High: balanced D3D11; Ultra: DXR 2.0 ray tracing with auto D3D11 fallback). Upscaling, HDR and display settings are never changed.", "一键将全部画面模块设为对应档位（性能：高帧率且保留完整场景引擎与核心画质提升；高：均衡 D3D11 旗舰画质；极致：开启 DXR 2.0 硬件光追，不支持光追的显卡自动回落至极致 D3D11）。不会改动超分、帧生成、HDR 与显示偏好。"));

		// The user's presets.
		for (const auto& preset : std::vector(presets.List())) {
			if (preset.builtin)
				continue;
			ImGui::PushID(preset.identity.c_str());
			const bool active = preset.identity == presets.activeIdentity;
			const ImVec2 origin = ImGui::GetCursorScreenPos();
			const float width = ImGui::GetContentRegionAvail().x;
			const float height = m.RowHeight();
			auto* dl = ImGui::GetWindowDrawList();
			const ImVec2 lo(origin.x - m.Gutter(), origin.y);
			const ImVec2 hi(origin.x + width + m.Gutter() * 0.6f, origin.y + height);
			const float hover = widgets::Animate(ImGui::GetID("##hover"), ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(lo, hi) ? 1.0f : 0.0f, 20.0f);
			widgets::RowLight(dl, lo, hi, hover, widgets::Animate(ImGui::GetID("##active"), active ? 1.0f : 0.0f, 16.0f));
			widgets::Fill(dl, origin.x, hi.y - widgets::Hair(), origin.x + width, hi.y, theme::ToU32(Palette::Line));
			const char* load = i18n::Tr("Load", "载入");
			const char* remove = i18n::Tr("Delete", "删除");
			const char* confirm = i18n::Tr("Delete?", "确认删除？");
			const float loadWidth = widgets::Measure(ctx.sans, m.FontSmall(), load).x + 4.0f * s;
			const float removeWidth = (std::max)(widgets::Measure(ctx.sans, m.FontSmall(), remove).x, widgets::Measure(ctx.sans, m.FontSmall(), confirm).x) + 4.0f * s;
			widgets::Text(dl, ctx.sans, m.FontBody(), ImVec2(origin.x, origin.y + (height - m.FontBody()) * 0.5f), active ? Palette::Bright : theme::LerpColor(Palette::TextBody, Palette::Bright, hover), preset.name, width - loadWidth - removeWidth - 40.0f * s);
			const float linkY = origin.y + (height - m.FontSmall() - 11.0f * s) * 0.5f;
			ImGui::SetCursorScreenPos(ImVec2(origin.x + width - removeWidth - loadWidth - 18.0f * s, linkY));
			if (widgets::Link("##load", load))
				ApplyPreset(preset);
			ImGui::SetCursorScreenPos(ImVec2(origin.x + width - removeWidth + 4.0f * s, linkY));
			if (widgets::ConfirmLink("##delete", remove, confirm)) {
				std::string error;
				if (presets.Delete(preset, error))
					Toast(std::format("{}{}", i18n::Tr("Preset deleted: ", "已删除预设："), preset.name));
				else
					Toast(error, NativeOverlay::ToastTone::kError);
				presets.Refresh();
			}
			ImGui::SetCursorScreenPos(origin);
			ImGui::Dummy(ImVec2(width, height));
			ImGui::PopID();
		}

		bool keep = Menu::Get().KeepsStyleOnPreset();
		if (widgets::ToggleRow({ .id = "##keep_style",
								   .label = i18n::Tr("Keep the color style", "载入时保留调色"),
								   .tip = i18n::Tr("Loading a level or preset leaves the color style and its adjustments as they are.", "切换档位或载入预设时，不改动当前的调色风格与调色参数。"),
								   .meta = i18n::Tr("Default on", "默认 开启"),
								   .modified = !keep,
								   .resettable = true },
				keep)
				.changed)
			Menu::Get().SetKeepStyleOnPreset(keep);

		ImGui::Dummy(ImVec2(0.0f, 7.0f * s));
		if (!_namingPreset) {
			if (widgets::Link("##save", i18n::Tr("+  Save the current settings as a preset", "+  将当前设置存为预设"))) {
				_namingPreset = _focusPresetName = true;
				_presetName[0] = '\0';
			}
			return;
		}
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		const float width = ImGui::GetContentRegionAvail().x;
		const float height = 32.0f * s;
		bool save = widgets::NameInput("##name", i18n::Tr("Preset name", "预设名称"), _presetName, sizeof(_presetName), width - 140.0f * s, std::exchange(_focusPresetName, false));
		ImGui::SetCursorScreenPos(ImVec2(origin.x + width - 132.0f * s, origin.y));
		save |= widgets::Button("##ok", i18n::Tr("Save", "保存"), true, ImVec2(62.0f * s, height));
		if (save) {
			std::string error;
			const auto path = std::filesystem::path("Data\\F4SE\\Plugins\\CommonwealthShaders\\Presets") / (std::string(_presetName) + ".toml");
			if (ValidatePresetName(_presetName, presets.List(), error) && presets.Save(path, _presetName, error, false)) {
				presets.Refresh();
				Toast(i18n::Tr("Preset saved", "预设已保存"), NativeOverlay::ToastTone::kSuccess);
				_namingPreset = false;
			} else {
				Toast(error, NativeOverlay::ToastTone::kError);
			}
		}
		ImGui::SetCursorScreenPos(ImVec2(origin.x + width - 62.0f * s, origin.y));
		if (widgets::Button("##cancel", i18n::Tr("Cancel", "取消"), false, ImVec2(62.0f * s, height)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
			_namingPreset = false;
	}

	void Panel::DrawModuleGrid()
	{
		const auto& ctx = widgets::GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		widgets::SectionHeader(i18n::Tr("Modules", "模块开关"));
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		const float gap = 32.0f * s;
		const float width = std::floor((ImGui::GetContentRegionAvail().x - gap) * 0.5f);
		const float height = m.GridRow();
		// The lamp at the right end is a switch of its own; the name opens the module's page.
		const float lamp = 34.0f * s;
		auto* dl = ImGui::GetWindowDrawList();
		std::vector<std::pair<const catalog::Module*, Feature*>> shown;
		for (const auto& module : catalog::Modules())
			if (auto* feature = Find(module.feature); feature && feature->SupportsEnableToggle() && !feature->IsDeveloperTool())
				shown.emplace_back(&module, feature);
		const auto rows = (shown.size() + 1) / 2;
		for (std::size_t i = 0; i < shown.size(); ++i) {
			const auto& [module, feature] = shown[i];
			const ImVec2 at(origin.x + static_cast<float>(i / rows) * (width + gap), origin.y + static_cast<float>(i % rows) * height);
			const char* name = module->name.In(ctx.isChinese);
			ImGui::PushID(module->feature.data(), module->feature.data() + module->feature.size());
			ImGui::SetCursorScreenPos(at);
			if (ImGui::InvisibleButton("##name", ImVec2(width - lamp, height)))
				Go(module->feature);
			const bool overName = ImGui::IsItemHovered();
			ImGui::SetCursorScreenPos(ImVec2(at.x + width - lamp, at.y));
			const bool on = feature->IsSwitchedOn();
			const auto extOverride = on ? feature->GetExternalOverride() : Feature::ExternalOverrideInfo{};
			const bool overridden = extOverride.scope != Feature::ExternalOverrideScope::kNone;
			if (ImGui::InvisibleButton("##switch", ImVec2(lamp + 8.0f * s, height)))
				SetEnabled(*feature, !on);
			const bool overLamp = ImGui::IsItemHovered();
			if (overName || overLamp) {
				ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
				if (overridden) {
					const std::string_view reason = ctx.isChinese ? extOverride.reasonZh : extOverride.reasonEn;
					const std::string_view badge = ctx.isChinese ? extOverride.badgeZh : extOverride.badgeEn;
					widgets::ReportHover(name,
						overName ? std::format("{} {}", module->description.In(ctx.isChinese), reason) : std::string(reason),
						overName ? badge : i18n::Tr("Click to turn off (still editable)", "点击关闭（仍可随时开关）"));
				} else {
					widgets::ReportHover(name, module->description.In(ctx.isChinese), overName ? i18n::Tr("Click to open its settings", "点击打开设置") : on ? i18n::Tr("Click to turn off", "点击关闭") :
																																							   i18n::Tr("Click to turn on", "点击开启"));
				}
			}
			const auto id = ImGui::GetID("##cell");
			const float hover = widgets::Animate(id, overName || overLamp ? 1.0f : 0.0f, 20.0f);
			const float lampTarget = !on ? 0.0f : (extOverride.scope == Feature::ExternalOverrideScope::kFull ? 0.45f : (extOverride.scope == Feature::ExternalOverrideScope::kPartial ? 0.85f : 1.0f));
			const float lit = widgets::Animate(id + 1, lampTarget, 14.0f);
			const ImVec2 hi(at.x + width, at.y + height);
			widgets::RowLight(dl, ImVec2(at.x - 10.0f * s, at.y), hi, hover);
			widgets::Fill(dl, at.x, hi.y - widgets::Hair(), hi.x, hi.y, theme::ToU32(Palette::Line));
			float rightReserve = lamp;
			if (overridden && !extOverride.shortTag.empty()) {
				const float tagSize = m.FontMicro() * 0.90f;
				const float tagW = widgets::Tracked(nullptr, ctx.digits, tagSize, {}, Palette::Amber, extOverride.shortTag, 0.10f);
				const float tagX = hi.x - 18.0f * s - tagW;
				const ImVec4 tagInk = theme::LerpColor(ImVec4(Palette::Amber.x, Palette::Amber.y, Palette::Amber.z, 0.78f), Palette::Bright, hover * 0.45f);
				(void)widgets::Tracked(dl, ctx.digits, tagSize, ImVec2(tagX, at.y + (height - tagSize) * 0.5f), tagInk, extOverride.shortTag, 0.10f);
				rightReserve = (std::max)(lamp, hi.x - tagX + 8.0f * s);
			}
			widgets::Text(dl, ctx.sans, m.FontValue(), ImVec2(at.x + 3.0f * s * hover, at.y + (height - m.FontValue()) * 0.5f),
				theme::LerpColor(theme::LerpColor(Palette::TextMuted, Palette::TextBody, lit), Palette::Bright, hover), name, width - rightReserve);
			widgets::Lamp(dl, ImVec2(hi.x - 6.0f * s, at.y + height * 0.5f), lit, widgets::Animate(id + 2, overLamp ? 1.0f : 0.0f, 20.0f));
			ImGui::PopID();
		}
		ImGui::SetCursorScreenPos(origin);
		ImGui::Dummy(ImVec2(width * 2.0f + gap, static_cast<float>(rows) * height));
	}

	// ---- parts of the picture pages ----

	void Panel::DrawColorHead() { StyleGallery::Get().DrawGrid(_status.styleAtlas); }

	void Panel::DrawReadoutSwitch()
	{
		bool shown = NativeOverlay::Get().IsPerfHudVisible();
		if (widgets::ToggleRow({ .id = "##readout", .label = i18n::Tr("Performance readout", "性能读数"), .tip = i18n::Tr("Frame rate, frame time and video memory in the corner of the screen.", "在屏幕角落显示帧率、帧耗时与显存占用。") }, shown).changed)
			render::PostToFrame([shown] { Menu::Get().SetPerformanceReadout(shown); });
	}

	// ---- one-click bug report page ----

	void Panel::DrawBugReport()
	{
		const auto& ctx = widgets::GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const bool zh = ctx.isChinese;
		auto& menu = Menu::Get();
		auto& reporter = diagnostics::BugReport::Get();

		DrawTitle(_page->name.In(zh));

		if (!_bugOutputDirLoaded) {
			const auto& saved = menu.GetBugReportDirectory();
			const std::string initial = saved.empty() ? util::PathToUtf8(diagnostics::BugReport::DefaultOutputDirectory()) : saved;
			std::snprintf(_bugOutputDir, sizeof(_bugOutputDir), "%s", initial.c_str());
			_bugOutputDirLoaded = true;
		}

		// 1. Compact live scene & hardware preview strip.
		{
			const auto live = diagnostics::BugReport::CaptureLiveSummary();
			const auto* rtFeature = Find("RayTracing");
			const bool rtOn = rtFeature && rtFeature->IsSwitchedOn();
			std::string line1;
			if (live.worldLoaded) {
				line1 = std::format("{} ({})  ·  ({:.0f}, {:.0f}, {:.0f})  ·  Yaw {:.0f}° Pitch {:.0f}°",
					live.cellName.empty() ? "Unknown" : live.cellName,
					live.isInterior ? i18n::Tr("Interior", "室内") : i18n::Tr("Exterior", "室外"),
					live.playerX, live.playerY, live.playerZ, live.yawDeg, live.pitchDeg);
			} else {
				line1 = i18n::Tr("Main menu / loading screen (no world loaded)", "主菜单或加载界面（未进入游戏世界）");
			}
			std::string line2 = std::format("{:.0f} FPS ({:.1f} ms)  ·  DXR RT: {}",
				_status.fps, _status.frameMs, rtOn ? i18n::Tr("ON", "开") : i18n::Tr("OFF", "关"));
			if (_status.vramKnown)
				line2 += std::format("  ·  VRAM {:.2f} GB", _status.vramGB);
			if (!live.weatherName.empty())
				line2 += std::format("  ·  {}", live.weatherName);
			if (live.hasGameHour) {
				const int totalMin = static_cast<int>(std::lround(std::fmod(std::fmod(live.gameHour, 24.0f) + 24.0f, 24.0f) * 60.0f)) % (24 * 60);
				line2 += std::format("  ·  {:02d}:{:02d}", totalMin / 60, totalMin % 60);
			}

			const float width = ImGui::GetContentRegionAvail().x;
			const ImVec2 lo = ImGui::GetCursorScreenPos();
			const float padX = 12.0f * s;
			const float padY = 9.0f * s;
			const float h1 = widgets::Paragraph(nullptr, m.FontSmall(), {}, 0, line1, width - padX * 2.0f);
			const float h2 = widgets::Paragraph(nullptr, m.FontGroup(), {}, 0, line2, width - padX * 2.0f);
			const float boxH = padY * 2.0f + h1 + 5.0f * s + h2;
			auto* dl = ImGui::GetWindowDrawList();
			widgets::Plate(dl, lo, ImVec2(lo.x + width, lo.y + boxH), 0.65f);
			widgets::Fill(dl, lo.x, lo.y, lo.x + 2.5f * s, lo.y + boxH, theme::ToU32(Palette::Amber, 0.85f));
			(void)widgets::Paragraph(dl, m.FontSmall(), ImVec2(lo.x + padX, lo.y + padY), theme::ToU32(Palette::Bright), line1, width - padX * 2.0f);
			(void)widgets::Paragraph(dl, m.FontGroup(), ImVec2(lo.x + padX, lo.y + padY + h1 + 5.0f * s), theme::ToU32(Palette::TextSecondary), line2, width - padX * 2.0f);
			ImGui::Dummy(ImVec2(width, boxH + 6.0f * s));
		}

		// 2. Quick issue category.
		widgets::SectionHeader(i18n::Tr("Issue Category", "问题分类"));
		static constexpr std::array<const char*, 7> kCatKeys{
			"General", "Shadows", "GI / Lighting", "Reflections", "Water / Weather", "Flicker / Noise", "Performance"
		};
		const std::array<const char*, 7> catLabels{
			i18n::Tr("General", "综合"),
			i18n::Tr("Shadows", "阴影"),
			i18n::Tr("GI / Light", "光照/GI"),
			i18n::Tr("Reflections", "反射"),
			i18n::Tr("Water/Sky", "水体/天气"),
			i18n::Tr("Flicker", "闪烁/噪点"),
			i18n::Tr("Perf", "性能"),
		};
		int cat = std::clamp(_bugCategory, 0, static_cast<int>(kCatKeys.size()) - 1);
		if (widgets::ChoiceRow({ .id = "##bug_cat", .label = i18n::Tr("Category", "类型"), .tip = i18n::Tr("Tags the report so the issue is easy to group and triage.", "为报障包打上分类标签，便于定位与整理。") }, catLabels, cat).changed)
			_bugCategory = cat;

		// 3. Bug description input (supports Chinese IME & English).
		widgets::SectionHeader(i18n::Tr("Bug Description", "问题描述"));
		ImGui::Dummy(ImVec2(0.0f, 4.0f * s));
		const bool submitShortcut = widgets::MultilineInput(
			"##bug_desc",
			i18n::Tr("Describe what looks wrong here (e.g. black blocks on wood floor, shadow flicker, sudden FPS drop)...  Ctrl+Enter to submit.",
				"请描述你看到的异常（例如：地板出现黑块、阴影边缘闪烁、某视角掉帧、发梢发白等）…… 按 Ctrl+Enter 可快捷提交。"),
			_bugDescription,
			sizeof(_bugDescription),
			116.0f * s,
			0.0f,
			std::exchange(_bugFocusDescription, false));
		ImGui::Dummy(ImVec2(0.0f, 6.0f * s));

		// 4. Output folder configuration (persisted to CommonwealthShaders.toml).
		widgets::SectionHeader(i18n::Tr("Output Folder", "输出路径"));
		ImGui::Dummy(ImVec2(0.0f, 4.0f * s));
		const float availW = ImGui::GetContentRegionAvail().x;
		bool dirDeactivated = false;
		const bool dirEntered = widgets::NameInput(
			"##bug_dir",
			i18n::Tr("Folder path (empty = default Documents\\My Games\\Fallout4\\F4SE\\CommonwealthShaders_BugReports)",
				"输出目录路径（留空则使用默认 Documents\\My Games\\Fallout4\\F4SE\\CommonwealthShaders_BugReports）"),
			_bugOutputDir,
			sizeof(_bugOutputDir),
			availW,
			false,
			&dirDeactivated);
		if (dirEntered || dirDeactivated) {
			const std::string val(_bugOutputDir);
			const std::string defStr = util::PathToUtf8(diagnostics::BugReport::DefaultOutputDirectory());
			render::PostToFrame([saveVal = (val == defStr ? std::string{} : val)] {
				Menu::Get().SetBugReportDirectory(saveVal);
			});
		}
		ImGui::Dummy(ImVec2(0.0f, 4.0f * s));
		if (widgets::Link("##bug_open_root", i18n::Tr("Open output folder", "打开输出目录"))) {
			const auto dir = diagnostics::BugReport::ResolveOutputDirectory(_bugOutputDir);
			if (!diagnostics::BugReport::OpenDirectoryInExplorer(dir))
				Toast(i18n::Tr("Could not open folder", "无法打开目录"), NativeOverlay::ToastTone::kError);
		}
		ImGui::SameLine(0.0f, 20.0f * s);
		if (widgets::Link("##bug_reset_dir", i18n::Tr("Use default folder", "恢复默认路径"))) {
			const std::string defStr = util::PathToUtf8(diagnostics::BugReport::DefaultOutputDirectory());
			std::snprintf(_bugOutputDir, sizeof(_bugOutputDir), "%s", defStr.c_str());
			render::PostToFrame([] { Menu::Get().SetBugReportDirectory({}); });
			Toast(i18n::Tr("Restored default bug report folder", "已恢复默认报障输出目录"));
		}

		// 5. Bundle content switches.
		widgets::SectionHeader(i18n::Tr("Bundle Contents", "导出内容"));
		(void)widgets::ToggleRow({ .id = "##bug_shot",
									 .label = i18n::Tr("Include clean screenshot (no panel)", "附带无面板干净 1:1 截图"),
									 .tip = i18n::Tr("Captures the full-resolution game frame right before this panel is drawn, so the UI never covers the bug.", "在绘制本面板前直接截取当前全分辨率干净画面，面板不会遮挡异常区域。"),
									 .meta = "screenshot.png" },
			_bugIncludeScreenshot);
		(void)widgets::ToggleRow({ .id = "##bug_cfglog",
									 .label = i18n::Tr("Include settings & session log", "附带当前配置与运行日志"),
									 .tip = i18n::Tr("Copies CommonwealthShaders.toml and the latest CommonwealthShaders.log (up to 2 MiB) into the bundle.", "自动打包当前 CommonwealthShaders.toml 与最新 CommonwealthShaders.log（最多 2 MiB）。"),
									 .meta = ".toml + .log" },
			_bugIncludeConfigLog);
		(void)widgets::ToggleRow({ .id = "##bug_clip",
									 .label = i18n::Tr("Copy report folder path to clipboard", "生成后自动复制路径到剪贴板"),
									 .tip = i18n::Tr("Lets you paste the output path right into chat or GitHub.", "生成后可直接 Ctrl+V 粘贴报障路径发给开发者或贴到反馈页。"),
									 .meta = "Ctrl+V" },
			_bugCopyPath);

		// 6. Primary one-click submit button.
		ImGui::Dummy(ImVec2(0.0f, 12.0f * s));
		const auto status = reporter.GetStatus();
		const float btnW = ImGui::GetContentRegionAvail().x;
		const float btnH = 40.0f * s;
		const char* btnLabel = status.busy ?
		                           i18n::Tr("Capturing & saving bug report...", "正在截图并打包报障信息…") :
		                           i18n::Tr("Create Bug Report Bundle", "一键生成报障包");
		const bool clicked = widgets::Button("##bug_submit", btnLabel, true, ImVec2(btnW, btnH));
		if ((clicked || (submitShortcut && !NativeOverlay::Get().IsImeComposing())) && !status.busy) {
			const std::string dirStr(_bugOutputDir);
			const std::string defStr = util::PathToUtf8(diagnostics::BugReport::DefaultOutputDirectory());
			render::PostToFrame([saveVal = (dirStr == defStr ? std::string{} : dirStr)] {
				Menu::Get().SetBugReportDirectory(saveVal);
			});
			diagnostics::BugReportRequest req{
				.category = kCatKeys[static_cast<std::size_t>(cat)],
				.description = _bugDescription,
				.outputDirectory = dirStr,
				.includeScreenshot = _bugIncludeScreenshot,
				.includeConfigAndLog = _bugIncludeConfigLog,
				.copyPathToClipboard = _bugCopyPath,
			};
			if (!reporter.RequestReport(std::move(req))) {
				Toast(i18n::Tr("A bug report is already being saved.", "已有报障包正在保存，请稍候。"), NativeOverlay::ToastTone::kWarning);
			}
		}

		// 7. Last generated report result card.
		if (!status.lastFolder.empty() || !status.lastError.empty()) {
			ImGui::Dummy(ImVec2(0.0f, 10.0f * s));
			if (!status.lastError.empty()) {
				widgets::Note(std::format("{}{}", i18n::Tr("Last error: ", "上次失败："), status.lastError), true);
			} else {
				widgets::Note(std::format("{}{}", i18n::Tr("Saved to: ", "最近已生成："), status.lastFolder), false);
				if (widgets::Link("##bug_open_last", i18n::Tr("Open this report folder", "打开本次报障目录"))) {
					const auto dir = diagnostics::BugReport::ResolveOutputDirectory(status.lastFolder);
					(void)diagnostics::BugReport::OpenDirectoryInExplorer(dir);
				}
				ImGui::SameLine(0.0f, 20.0f * s);
				if (widgets::Link("##bug_copy_last", i18n::Tr("Copy path", "复制路径"))) {
					if (diagnostics::BugReport::CopyUtf8ToClipboard(status.lastFolder))
						Toast(i18n::Tr("Report folder path copied", "已复制报障路径"), NativeOverlay::ToastTone::kSuccess);
				}
			}
		}
	}

	// ---- the panel's own settings ----

	void Panel::DrawPanelSettings()
	{
		auto& menu = Menu::Get();
		DrawTitle(_page->name.In(i18n::IsChinese()));

		static constexpr std::array<const char*, 3> kLanguages{ "auto", "zh_CN", "en" };
		const auto current = i18n::GetLanguageMode();
		int language = current == "zh_CN" ? 1 : current == "en" ? 2 :
		                                                          0;
		const std::array<const char*, 3> languages{ i18n::Tr("Auto", "自动"), "简体中文", "English" };
		if (const auto row = widgets::ChoiceRow({ .id = "##language", .label = i18n::Tr("Language", "语言"), .tip = i18n::Tr("Auto follows the game and the system.", "自动：跟随游戏与系统语言。"), .modified = language != 0, .resettable = true }, languages, language); row.changed || row.reset)
			menu.SetLanguageMode(kLanguages[row.reset ? 0u : static_cast<std::size_t>(language)]);

		int side = menu.IsDrawerRight() ? 1 : 0;
		const std::array<const char*, 2> sides{ i18n::Tr("Left", "左侧"), i18n::Tr("Right", "右侧") };
		if (const auto row = widgets::ChoiceRow({ .id = "##side", .label = i18n::Tr("Position", "停靠位置"), .tip = i18n::Tr("The screen edge the panel sits at.", "面板停靠在屏幕的哪一侧。"), .modified = side != 0, .resettable = true }, sides, side); row.changed || row.reset)
			menu.SetDrawerSide(!row.reset && side == 1 ? "right" : "left");

		static constexpr std::array<float, 4> kScales{ 0.85f, 1.0f, 1.15f, 1.3f };
		int size = 0;
		for (int i = 0; i < static_cast<int>(kScales.size()); ++i)
			if (std::fabs(kScales[static_cast<std::size_t>(i)] - menu.GetInterfaceScale()) < std::fabs(kScales[static_cast<std::size_t>(size)] - menu.GetInterfaceScale()))
				size = i;
		const std::array<const char*, 4> sizes{ i18n::Tr("Small", "小"), i18n::Tr("Medium", "标准"), i18n::Tr("Large", "大"), i18n::Tr("Larger", "特大") };
		if (const auto row = widgets::ChoiceRow({ .id = "##size", .label = i18n::Tr("Interface size", "界面大小"), .tip = i18n::Tr("Scales the text and controls; the panel follows the screen's resolution by itself.", "缩放文字与控件。面板本身会随屏幕分辨率自动调整。"), .meta = i18n::Tr("Default Medium", "默认 标准"), .modified = size != 1, .resettable = true }, sizes, size); row.changed || row.reset)
			menu.SetInterfaceScale(kScales[row.reset ? 1u : static_cast<std::size_t>(size)]);

		float backdrop = menu.GetBackdrop() * 100.0f;
		const auto depth = widgets::SliderRow({ .id = "##backdrop", .label = i18n::Tr("Background", "背景深度"), .tip = i18n::Tr("Raise it for easier reading over bright scenes, lower it to see more of the scene.", "亮场景下看不清文字时调高，想多看到画面时调低。"), .meta = i18n::Tr("Default 100%  ·  Range 50 – 120", "默认 100%  ·  范围 50 – 120"), .modified = std::fabs(backdrop - 100.0f) > 0.5f, .resettable = true },
			backdrop, { .min = 50.0f, .max = 120.0f, .format = "%.0f%%", .defaultValue = 100.0f, .keepPanel = true });
		if (depth.changed || depth.completed || depth.reset)
			menu.SetBackdrop(depth.reset ? 1.0f : backdrop * 0.01f, depth.completed || depth.reset);

		bool fade = menu.FadesWhileDragging();
		if (const auto row = widgets::ToggleRow({ .id = "##fade", .label = i18n::Tr("Fade while dragging", "拖动滑块时隐去面板"), .tip = i18n::Tr("Only the slider in hand stays, so the whole scene shows the change.", "拖动时只保留正在调的那一行，便于看清整个画面的变化。"), .meta = i18n::Tr("Default on", "默认 开启"), .modified = !fade, .resettable = true }, fade); row.changed || row.reset)
			menu.SetFadeWhileDragging(row.reset || fade);

		static constexpr std::array<const char*, 10> kHotkeys{ "Shift+F2", "F2", "F3", "F4", "PageDown", "PageUp", "Insert", "ScrollLock", "Shift+End", "End" };
		int hotkey = 0;
		for (int i = 0; i < static_cast<int>(kHotkeys.size()); ++i)
			if (_stricmp(menu.GetToggleKey().c_str(), kHotkeys[static_cast<std::size_t>(i)]) == 0)
				hotkey = i;
		if (const auto row = widgets::ChoiceRow({ .id = "##hotkey", .label = i18n::Tr("Panel hotkey", "呼出快捷键"), .tip = i18n::Tr("Opens and closes this panel. Applies at once.", "打开或收起面板的按键，立即生效。"), .meta = i18n::Tr("Default Shift+F2", "默认 Shift+F2"), .modified = hotkey != 0, .resettable = true }, kHotkeys, hotkey); row.changed || row.reset)
			menu.SetToggleKey(kHotkeys[row.reset ? 0u : static_cast<std::size_t>(hotkey)]);

		bool developer = menu.IsDeveloperMode();
		if (const auto row = widgets::ToggleRow({ .id = "##developer", .label = i18n::Tr("Developer mode", "开发者模式"), .tip = i18n::Tr("Adds the developer page with pass timings and capture tools, and debug readouts on some pages.", "增加「开发」页面，提供各阶段耗时与截帧工具，并在部分页面显示调试数据。"), .meta = i18n::Tr("Default off", "默认 关闭"), .modified = developer, .resettable = true }, developer); row.changed || row.reset)
			menu.SetDeveloperMode(!row.reset && developer);
	}

	// ---- developer page ----

	void Panel::DrawDeveloper()
	{
		const auto& ctx = widgets::GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		DrawTitle(_page->name.In(ctx.isChinese));
		if (native::DrawScope scope; native::DrawActionButton("##clear_cache", i18n::Tr("Clear the shader cache", "清空着色器缓存"), i18n::Tr("Removes compiled shaders from memory and disk; they compile again as they are needed.", "清除内存与磁盘中的已编译着色器，之后会在用到时重新编译。"))) {
			render::PostToFrame([] {
				if (const auto result = engine::ClearShaderCache(engine::ShaderCacheScope::kMemoryAndDisk); result.succeeded)
					Toast(i18n::Tr("Shader cache cleared", "着色器缓存已清空"), NativeOverlay::ToastTone::kSuccess);
				else
					Toast(result.error, NativeOverlay::ToastTone::kError);
			});
		}

		widgets::SectionHeader(i18n::Tr("Slowest GPU passes", "最耗时的 GPU 阶段"));
		auto results = render::profiling::GetProfiler().GetResults();
		std::erase_if(results, [](const auto& a_result) { return !a_result.valid || a_result.gpuTimeMs <= 0.001f; });
		std::ranges::sort(results, [](const auto& a_left, const auto& a_right) { return a_left.gpuTimeMs > a_right.gpuTimeMs; });
		if (results.size() > 16)
			results.resize(16);
		if (results.empty())
			widgets::Note(i18n::Tr("No timings yet.", "暂无数据。"));
		auto* dl = ImGui::GetWindowDrawList();
		const float width = ImGui::GetContentRegionAvail().x;
		const float longest = results.empty() ? 1.0f : results.front().gpuTimeMs;
		for (const auto& result : results) {
			const ImVec2 at = ImGui::GetCursorScreenPos();
			const float height = 30.0f * s;
			const float cy = at.y + height * 0.5f;
			const float bar = 110.0f * s;
			const float barX = at.x + width - bar - 72.0f * s;
			const auto time = std::format("{:.2f}", result.gpuTimeMs);
			const std::array<widgets::Figure, 1> cost{ { { time, "ms" } } };
			const float size = m.FontSmall();
			widgets::Text(dl, ctx.sans, size, ImVec2(at.x, cy - size * 0.5f), Palette::TextBody, result.name, barX - at.x - 12.0f * s);
			widgets::Fill(dl, barX, cy, barX + bar, cy + widgets::Hair(), theme::ToU32(Palette::Track));
			widgets::Fill(dl, barX, cy - widgets::Hair(), barX + bar * result.gpuTimeMs / longest, cy + widgets::Hair(), theme::ToU32(Palette::Amber, 0.9f));
			(void)widgets::Figures(dl, ImVec2(at.x + width - widgets::Figures(nullptr, {}, m.FontValue(), cost), cy - m.FontValue() * 0.5f), m.FontValue(), cost);
			widgets::Fill(dl, at.x, at.y + height - widgets::Hair(), at.x + width, at.y + height, theme::ToU32(Palette::Line));
			ImGui::Dummy(ImVec2(width, height));
		}
		for (const auto& block : _page->blocks)
			DrawBlock(block, false);
	}
}
