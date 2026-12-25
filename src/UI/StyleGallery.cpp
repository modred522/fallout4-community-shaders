#include "UI/StyleGallery.h"

#include "Feature.h"
#include "Menu/I18n.h"
#include "PostProcessing.h"
#include "Render/FrameDispatcher.h"
#include "UI/NativeOverlay.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>
#include <vector>

namespace cs::ui
{
	namespace
	{
		using features::PostProcessing;
		using theme::Palette;

		struct Still
		{
			std::string_view id;
			const char* en;
			const char* zh;
		};

		// The stills of styles_atlas.png in reading order, with names that fit a caption.
		constexpr std::array kStills{
			Still{ "natural_aces", "Natural ACES", "自然写实" },
			Still{ "wasteland_cinema", "Wasteland", "废土电影" },
			Still{ "boston_autumn", "Boston Autumn", "波士顿秋日" },
			Still{ "bleach_bypass", "Bleach Bypass", "银盐跳漂" },
			Still{ "crisp_photography", "Crisp Photo", "写实摄影" },
			Still{ "classic_commonwealth", "Commonwealth", "辐射复古" },
			Still{ "nordic_overcast", "Nordic Noir", "北欧冷冽" },
			Still{ "vibrant_nextgen", "Vibrant", "鲜活次世代" },
			Still{ "lut_kodak_2383", "Kodak 2383", "柯达 2383" },
			Still{ "lut_fuji_3513", "Fuji 3513", "富士 3513" },
			Still{ "lut_classic_chrome", "Classic Chrome", "经典克罗姆" },
			Still{ "lut_portra_400", "Portra 400", "柯达 Portra" },
			Still{ "lut_fuji_velvia", "Velvia 50", "富士 Velvia" },
			Still{ "lut_fuji_superia", "Superia 400", "富士 Superia" },
			Still{ "lut_trix_400", "Tri-X 400", "柯达黑白" },
		};
		constexpr int kColumns = 5;
		constexpr int kRows = 3;
		constexpr float kAtlasWidth = 1600.0f;
		constexpr float kAtlasHeight = 540.0f;

		[[nodiscard]] std::string Tag(std::string_view a_id, bool a_film, std::int32_t a_tonemapper)
		{
			if (a_id == "natural_aces")
				return i18n::Tr("DEFAULT", "默认");
			if (a_id == "lut_trix_400")
				return i18n::Tr("B&W", "黑白");
			if (a_film)
				return i18n::Tr("FILM", "胶片");
			if (a_tonemapper == 10)
				return "OpenDRT";
			return a_tonemapper == 1 ? "AgX" : i18n::Tr("GRADE", "调色");
		}

		[[nodiscard]] PostProcessing* ActivePostProcessing()
		{
			auto* post = PostProcessing::GetSingleton();
			return post && post->IsEnabled() ? post : nullptr;
		}

		void Apply(PostProcessing& a_post, const std::string& a_id)
		{
			if (!a_post.ApplyColorStyleId(a_id))
				NativeOverlay::Get().AddToast(i18n::Tr("This style could not be loaded.", "无法载入这个风格。"), 3.0, NativeOverlay::ToastTone::kError);
		}

		void CommitStrength(PostProcessing& a_post, float a_strength, bool a_done)
		{
			render::PostToFrame([post = &a_post, a_strength, a_done] {
				std::string error;
				(void)FeatureManager::Get().CommitLiveSettings(*post, toml::table{ { "StyleStrength", a_strength } }, settings::Scope::kImmediate,
					a_done ? settings::Persist::kNow : settings::Persist::kDeferred, "NativeUI::Gallery", error);
			});
		}
	}

	StyleGallery& StyleGallery::Get() noexcept
	{
		static StyleGallery instance;
		return instance;
	}

	widgets::StyleTile StyleGallery::Tile(std::string_view a_id, ID3D11ShaderResourceView* a_atlas) noexcept
	{
		widgets::StyleTile tile{};
		const auto found = std::ranges::find(kStills, a_id, &Still::id);
		// A style of the user's own has no still.
		if (found == kStills.end()) {
			tile.blank = i18n::Tr("Your style", "自定义");
			return tile;
		}
		const auto index = static_cast<int>(found - kStills.begin());
		const auto column = static_cast<float>(index % kColumns);
		const auto row = static_cast<float>(index / kColumns);
		tile.srv = a_atlas;
		// Half a texel inside, so a neighbour never bleeds in.
		tile.uv0 = ImVec2(column / kColumns + 0.5f / kAtlasWidth, row / kRows + 0.5f / kAtlasHeight);
		tile.uv1 = ImVec2((column + 1.0f) / kColumns - 0.5f / kAtlasWidth, (row + 1.0f) / kRows - 0.5f / kAtlasHeight);
		return tile;
	}

	std::string StyleGallery::ShortName(std::string_view a_id, bool a_zh, std::string_view a_fallback)
	{
		const auto found = std::ranges::find(kStills, a_id, &Still::id);
		return found != kStills.end() ? (a_zh ? found->zh : found->en) : std::string(a_fallback);
	}

	void StyleGallery::Step(int a_direction)
	{
		auto* post = ActivePostProcessing();
		if (!post)
			return;
		const auto styles = post->GetColorStyles();
		if (styles.empty())
			return;
		const auto current = std::ranges::find(styles, post->CurrentSettings().colorStyle, [](const auto& a_style) { return a_style.id; });
		const auto count = static_cast<int>(styles.size());
		const int index = current != styles.end() ? static_cast<int>(current - styles.begin()) : 0;
		Apply(*post, styles[static_cast<std::size_t>((index + a_direction + count) % count)].id);
	}

	bool StyleGallery::Shows(bool a_builtin, bool a_film) const noexcept
	{
		switch (_filter) {
		case 1:
			return a_builtin && !a_film;
		case 2:
			return a_film;
		case 3:
			return !a_builtin;
		default:
			return true;
		}
	}

	void StyleGallery::DrawNaming(float a_width)
	{
		const float s = widgets::GetFrameContext().metrics.scale;
		const float height = 32.0f * s;
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		bool save = widgets::NameInput("##name", i18n::Tr("Style name", "风格名称"), _name, sizeof(_name), a_width - 140.0f * s, std::exchange(_focusName, false));
		ImGui::SetCursorScreenPos(ImVec2(origin.x + a_width - 132.0f * s, origin.y));
		save |= widgets::Button("##save", i18n::Tr("Save", "保存"), true, ImVec2(62.0f * s, height));
		if (save) {
			std::string error;
			if (auto* post = ActivePostProcessing(); post && post->SaveCurrentAsCustomStyle(_name, error)) {
				NativeOverlay::Get().AddToast(i18n::Tr("Style saved", "风格已保存"), 2.4, NativeOverlay::ToastTone::kSuccess);
				_naming = false;
			} else {
				NativeOverlay::Get().AddToast(error, 3.5, NativeOverlay::ToastTone::kError);
			}
		}
		ImGui::SetCursorScreenPos(ImVec2(origin.x + a_width - 62.0f * s, origin.y));
		if (widgets::Button("##cancel", i18n::Tr("Cancel", "取消"), false, ImVec2(62.0f * s, height)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
			_naming = false;
	}

	void StyleGallery::DrawGrid(ID3D11ShaderResourceView* a_atlas)
	{
		auto* post = ActivePostProcessing();
		if (!post)
			return;
		const auto& ctx = widgets::GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const bool zh = ctx.isChinese;
		const auto styles = post->GetColorStyles();
		const auto& active = post->CurrentSettings().colorStyle;

		ImGui::Dummy(ImVec2(0.0f, 6.0f * s));
		const std::array<const char*, 4> filters{ i18n::Tr("All", "全部"), i18n::Tr("Grades", "调色"), i18n::Tr("Film", "胶片"), i18n::Tr("My styles", "我的") };
		(void)widgets::SegmentedBar("##filter", filters, _filter);
		ImGui::Dummy(ImVec2(0.0f, 14.0f * s));

		constexpr int kAcross = 4;
		const float gap = 10.0f * s;
		const float width = std::floor((ImGui::GetContentRegionAvail().x - gap * (kAcross - 1)) / kAcross);
		const float height = std::floor(width * 9.0f / 16.0f);
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		const float step = height + 38.0f * s;
		int shown = 0;
		for (const auto& style : styles) {
			if (!Shows(style.isBuiltin, style.isLutBacked))
				continue;
			ImGui::SetCursorScreenPos(ImVec2(origin.x + static_cast<float>(shown % kAcross) * (width + gap), origin.y + static_cast<float>(shown / kAcross) * step));
			++shown;
			const auto name = ShortName(style.id, zh, zh ? style.nameZh : style.nameEn);
			auto tile = Tile(style.id, a_atlas);
			tile.id = style.id.c_str();
			tile.title = name;
			tile.size = ImVec2(width, height);
			tile.selected = style.id == active;
			if (widgets::StyleCard(tile))
				Apply(*post, style.id);
			if (ImGui::IsItemHovered())
				widgets::ReportHover(zh ? style.nameZh : style.nameEn, zh ? style.descZh : style.descEn, Tag(style.id, style.isLutBacked, style.preferredTonemapper));
		}
		ImGui::SetCursorScreenPos(origin);
		if (shown == 0)
			widgets::Note(i18n::Tr("Styles you save appear here.", "你保存的风格会显示在这里。"));
		else
			ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, static_cast<float>((shown + kAcross - 1) / kAcross) * step));

		if (_naming) {
			DrawNaming(ImGui::GetContentRegionAvail().x);
			return;
		}
		if (widgets::Link("##strip", i18n::Tr("Browse large stills  ›", "大图浏览  ›")))
			NativeOverlay::Get().SetMode(NativeOverlay::Mode::kFilmstrip);
		widgets::DescribeItem(i18n::Tr("Browse large stills", "大图浏览"), i18n::Tr("Moves the styles to the bottom of the screen, leaving the scene in view.", "把风格移到屏幕底部挑选，让出整个画面。"));
		ImGui::SameLine(0.0f, 22.0f * s);
		if (widgets::Link("##save", i18n::Tr("+  Save as a style", "+  存为新风格"))) {
			_naming = _focusName = true;
			_name[0] = '\0';
		}
		widgets::DescribeItem(i18n::Tr("Save as a style", "存为新风格"), i18n::Tr("Keeps the current color adjustments as a style of your own.", "把当前的调色参数保存成自己的风格。"));
		const auto current = std::ranges::find(styles, active, [](const auto& a_style) { return a_style.id; });
		if (current != styles.end() && !current->isBuiltin) {
			ImGui::SameLine(0.0f, 22.0f * s);
			if (widgets::ConfirmLink("##delete", i18n::Tr("Delete this style", "删除此风格"), i18n::Tr("Delete for good?", "确认删除？"))) {
				std::string error;
				if (post->DeleteCustomStyle(current->id, error))
					NativeOverlay::Get().AddToast(i18n::Tr("Style deleted", "风格已删除"), 2.4);
				else
					NativeOverlay::Get().AddToast(error, 3.5, NativeOverlay::ToastTone::kError);
			}
		}
	}

	bool StyleGallery::DrawStrip(ID3D11ShaderResourceView* a_atlas)
	{
		auto* post = ActivePostProcessing();
		if (!post)
			return false;
		const auto& ctx = widgets::GetFrameContext();
		const auto& m = ctx.metrics;
		const float s = m.scale;
		const bool zh = ctx.isChinese;
		widgets::DrawBottomBackdrop(ImGui::GetBackgroundDrawList(), 330.0f * s);

		const float margin = 40.0f * s;
		const float width = ctx.displaySize.x - margin * 2.0f;
		const float height = 306.0f * s;
		bool open = true;
		ImGui::SetNextWindowPos(ImVec2(0.0f, ctx.displaySize.y - height - 20.0f * s));
		ImGui::SetNextWindowSize(ImVec2(ctx.displaySize.x, height));
		if (ImGui::Begin("##cs_gallery", nullptr,
				ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse)) {
			const ImVec2 origin(margin, ImGui::GetWindowPos().y);
			const float top = origin.y + 26.0f * s;
			ImGui::SetCursorScreenPos(ImVec2(origin.x, top));
			const std::array<const char*, 4> filters{ i18n::Tr("All", "全部"), i18n::Tr("Grades", "调色"), i18n::Tr("Film", "胶片"), i18n::Tr("My styles", "我的") };
			for (int i = 0; i < static_cast<int>(filters.size()); ++i) {
				ImGui::PushID(i);
				if (widgets::Link("##filter", filters[static_cast<std::size_t>(i)], _filter == i, m.FontValue())) {
					_filter = i;
					_showActive = true;
				}
				ImGui::PopID();
				ImGui::SameLine(0.0f, 24.0f * s);
			}

			// Right side: strength, split compare, save, back.
			float x = origin.x + width;
			const auto place = [&](std::string_view a_label) {
				x -= widgets::Measure(ctx.sans, m.FontValue(), a_label).x + 4.0f * s;
				ImGui::SetCursorScreenPos(ImVec2(x, top));
				x -= 26.0f * s;
			};
			const char* back = i18n::Tr("Back to the panel", "返回面板");
			place(back);
			if (widgets::Link("##back", back, false, m.FontValue()))
				open = false;
			const char* save = i18n::Tr("Save as a style", "存为新风格");
			place(save);
			const ImVec2 saveAt = ImGui::GetCursorScreenPos();
			if (widgets::Link("##save", save, false, m.FontValue())) {
				_focusName = true;
				_name[0] = '\0';
				ImGui::OpenPopup("##name_popup");
			}
			const bool split = post->IsSplitCompareEnabled();
			const char* compare = i18n::Tr("Split compare", "分屏对比");
			place(compare);
			if (widgets::Link("##split", compare, split, m.FontValue()))
				post->SetSplitCompareEnabled(!split);
			const float sliderWidth = 220.0f * s;
			ImGui::SetCursorScreenPos(ImVec2(x - sliderWidth, top));
			float strength = post->CurrentSettings().styleStrength * 100.0f;
			if (const auto row = widgets::InlineSlider("##strength", i18n::Tr("Strength", "强度"), strength, 0.0f, 100.0f, "%.0f%%", sliderWidth); row.changed || row.completed)
				CommitStrength(*post, strength * 0.01f, row.completed);

			ImGui::SetNextWindowPos(ImVec2(saveAt.x - 190.0f * s, saveAt.y - 66.0f * s));
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * s, 14.0f * s));
			if (ImGui::BeginPopup("##name_popup", ImGuiWindowFlags_NoMove)) {
				const ImVec2 lo = ImGui::GetWindowPos();
				const ImVec2 size = ImGui::GetWindowSize();
				widgets::Plate(ImGui::GetWindowDrawList(), lo, ImVec2(lo.x + size.x, lo.y + size.y), 0.90f);
				_naming = true;
				DrawNaming(320.0f * s);
				if (!_naming)
					ImGui::CloseCurrentPopup();
				_naming = false;
				ImGui::EndPopup();
			}
			ImGui::PopStyleVar();

			// The stills share a baseline; the one in use is larger and rises above it.
			const float stripTop = 62.0f * s;
			const float stripHeight = height - stripTop;
			const float smallWidth = 228.0f * s;
			const float largeWidth = 320.0f * s;
			const float gap = 20.0f * s;
			const auto styles = post->GetColorStyles();
			const std::string active = post->CurrentSettings().colorStyle;
			std::vector<const std::remove_cvref_t<decltype(styles)>::value_type*> visible;
			float total = 0.0f;
			float centre = 0.0f;
			for (const auto& style : styles) {
				if (!Shows(style.isBuiltin, style.isLutBacked))
					continue;
				const float w = style.id == active ? largeWidth : smallWidth;
				total += visible.empty() ? 0.0f : gap;
				if (style.id == active)
					centre = total + w * 0.5f;
				total += w;
				visible.push_back(&style);
			}
			ImGui::SetCursorScreenPos(ImVec2(0.0f, origin.y + stripTop));
			ImGui::SetNextWindowContentSize(ImVec2(total + margin * 2.0f, 0.0f));
			if (ImGui::BeginChild("##stills", ImVec2(ctx.displaySize.x, stripHeight), ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse)) {
				if (const float wheel = ImGui::GetIO().MouseWheel; ImGui::IsWindowHovered() && wheel != 0.0f)
					ImGui::SetScrollX(ImGui::GetScrollX() - wheel * smallWidth * 0.8f);
				if (_showActive || _shownActive != active) {
					ImGui::SetScrollX(std::clamp(centre - width * 0.5f, 0.0f, (std::max)(total - width, 0.0f)));
					_showActive = false;
					_shownActive = active;
				}
				float at = margin + (std::max)((width - total) * 0.5f, 0.0f);
				for (const auto* style : visible) {
					const bool selected = style->id == active;
					const float w = selected ? largeWidth : smallWidth;
					const float h = std::floor(w * 9.0f / 16.0f);
					ImGui::SetCursorPos(ImVec2(at, stripHeight - 38.0f * s - h));
					const auto name = ShortName(style->id, zh, zh ? style->nameZh : style->nameEn);
					const auto tag = Tag(style->id, style->isLutBacked, style->preferredTonemapper);
					auto tile = Tile(style->id, a_atlas);
					tile.id = style->id.c_str();
					tile.title = name;
					tile.tag = tag;
					tile.size = ImVec2(w, h);
					tile.selected = selected;
					tile.lift = 6.0f * s;
					if (widgets::StyleCard(tile))
						Apply(*post, style->id);
					widgets::HoverTip((zh ? style->descZh : style->descEn).c_str());
					at += w + gap;
				}
				if (visible.empty()) {
					ImGui::SetCursorPos(ImVec2(margin, stripHeight * 0.45f));
					widgets::Note(i18n::Tr("Styles you save appear here.", "你保存的风格会显示在这里。"));
				}
				widgets::ScrollHandleAcross(margin);
			}
			ImGui::EndChild();
		}
		ImGui::End();
		return open;
	}
}
