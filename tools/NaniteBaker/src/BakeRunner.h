#pragma once

#include "DagBaker.h"
#include "EsmReader.h"
#include "GrassBaker.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace cs::baker
{
	using BakeLogCallback = std::function<void(bool a_isError, std::string_view a_message)>;

	struct WorldBakeRequest
	{
		std::filesystem::path dataDir;
		std::filesystem::path outputDir;
		std::filesystem::path pluginsTxt;                // optional when activePluginsOverride is non-empty
		std::vector<std::filesystem::path> overlayDirs;  // optional low-to-high asset/plugin overlay layers
		std::vector<std::string> activePluginsOverride;  // non-empty = use live in-game active plugin list directly
		std::uint32_t worldFormId = 0x0000003Cu;         // default: Commonwealth
		std::uint32_t explicitLoadOrderTag = 0;          // 0 = auto-compute
		bool useTaggedName = false;
		bool includeCc = true;
		bool incremental = true;
		bool force = false;
		BakeOptions bakeOptions{};
		EsmParseOptions esmOptions{};
		BakeLogCallback onLog;
	};

	struct WorldBakeResult
	{
		bool ok = false;
		bool upToDate = false;
		bool grassOk = false;
		std::uint32_t loadOrderTag = 0;
		std::uint64_t contentHash = 0;
		std::filesystem::path snanPath;
		std::filesystem::path sgrsPath;
		std::filesystem::path manifestPath;
		std::string worldEdid;
		BakeReport meshReport{};
		GrassBakeReport grassReport{};
		double totalSeconds = 0.0;
		std::string error;
	};

	// Runs a complete worldspace bake (.snan distant Cluster DAG + .sgrs grass/terrain macro map + manifest.json).
	// Safe to invoke from either the standalone CWMeshBaker CLI or a background thread inside CommonwealthShaders.dll.
	bool RunWorldBake(const WorldBakeRequest& a_req, WorldBakeResult& a_out) noexcept;
}
