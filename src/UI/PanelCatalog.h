#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

// Where every module and section sits in the panel, and how the panel names them.
namespace cs::ui::catalog
{
	struct Text
	{
		const char* en = "";
		const char* zh = "";

		[[nodiscard]] const char* In(bool a_zh) const noexcept { return a_zh ? zh : en; }
	};

	struct Module
	{
		std::string_view feature;
		Text name;
		// The technique's own name, beside the module's.
		const char* tag = "";
		Text description;
	};

	struct SectionRef
	{
		std::string_view id;
		// Shown opened, though the module folds it by default.
		bool open = false;
	};

	// Part of a page: a whole module, or the listed sections of one that has its home on another page. The home block
	// shows whatever no other block lists, so a new section always appears somewhere.
	struct Block
	{
		std::string_view feature;
		std::span<const SectionRef> sections{};
	};

	enum class PageKind : std::uint8_t
	{
		kModules,
		kOverview,
		kWeather,
		kChanged,
		kColor,
		kTools,
		kBugReport,
		kSettings,
		kDeveloper,
		// Modules the catalogue does not know.
		kOther,
	};

	enum class Group : std::uint8_t
	{
		kNone,
		kPicture,
		kLight,
		kSky,
		kWorld,
		kTools,
	};

	struct Page
	{
		std::string_view id;
		PageKind kind = PageKind::kModules;
		Group group = Group::kNone;
		Text name;
		Text description;
		std::span<const Block> blocks{};
		// More words the search finds the page by.
		const char* keywords = "";
	};

	[[nodiscard]] std::span<const Module> Modules() noexcept;
	[[nodiscard]] std::span<const Page> Pages() noexcept;
	[[nodiscard]] Text GroupName(Group a_group) noexcept;

	[[nodiscard]] const Module* FindModule(std::string_view a_feature) noexcept;
	// The page holding a module's home block, or the block that lists the section.
	[[nodiscard]] const Page* PageOf(std::string_view a_feature, std::string_view a_section = {}) noexcept;
	// Sections of a module that blocks other than its home list.
	[[nodiscard]] const std::vector<std::string_view>& SectionsElsewhere(std::string_view a_feature);
	// Accepts page ids, module names and the page ids of earlier versions.
	[[nodiscard]] const Page* FindPage(std::string_view a_id) noexcept;
}
