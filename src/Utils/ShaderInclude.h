#pragma once

#include <filesystem>

namespace cs::util
{
	inline constexpr auto kDefaultShaderRoot = L"Data\\Shaders";

	inline std::filesystem::path ResolveShaderInclude(
		const std::filesystem::path& a_root,
		const std::filesystem::path& a_name)
	{
		// Keep virtual relative paths intact (never call weakly_canonical, which pierces MO2 USVFS
		// down to physical mod version folders and invalidates the entire shader cache on upgrades).
		return (a_root / a_name).lexically_normal();
	}
}
