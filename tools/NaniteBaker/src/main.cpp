#include "BakeRunner.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

namespace
{
	void PrintUsage()
	{
		std::cout
			<< "CWMeshBaker - Commonwealth Shaders Distant Mesh & Grass Cluster DAG Baker (Optional CLI)\n"
			<< "Usage: CWMeshBaker [options]\n"
			<< "  --data <dir>           Fallout 4 Data directory (default: auto-detect from executable path)\n"
			<< "  --output <dir>         Output NaniteCache dir (default: Data\\F4SE\\Plugins\\CommonwealthShaders\\NaniteCache)\n"
			<< "  --plugins <file>       Path to plugins.txt (default: auto-detect %LOCALAPPDATA%\\Fallout4\\plugins.txt)\n"
			<< "  --no-plugins-txt       Ignore plugins.txt (bake official masters + CC only)\n"
			<< "  --no-cc                Ignore Fallout4.ccc Creation Club list\n"
			<< "  --overlay-dir <dir>    Additional asset/plugin directory (repeatable, low-to-high priority)\n"
			<< "  --mo2-profile <dir>    Read-only MO2 profile directory (parses modlist.txt & plugins.txt)\n"
			<< "  --mo2-mods <dir>       MO2 mods root directory (used with --mo2-profile)\n"
			<< "  --mo2-overwrite <dir>  Optional MO2 overwrite directory (highest priority)\n"
			<< "  --world <hex>          WorldSpace FormID in hex (default: 0000003C Commonwealth)\n"
			<< "  --load-order-tag <hex> Explicit 8-hex load-order tag -> world_<World8>_<Tag8>.snan\n"
			<< "  --tagged               Auto-append computed 8-hex load-order tag to output filename\n"
			<< "  --incremental          Skip baking when existing .snan contentHash matches current Load Order\n"
			<< "  --force                Always re-bake even if cache matches\n"
			<< "  --atlas-size <px>      Texture2DArray square dimension (default: 256)\n"
			<< "  --max-slices <n>       Max slices per Albedo/Normal Texture2DArray (default: 512)\n"
			<< "  --min-radius <u>       Min bounding radius fallback for non-VWD objects (default: 650)\n"
			<< "  --max-l0-tris <n>      Max L0 triangles per unique distant mesh (default: 2048)\n"
			<< "  --threads <n>          Worker threads (default: hardware concurrency)\n";
	}

	// Reads MO2 modlist.txt (top=highest priority, bottom=lowest) into low-to-high overlay directory list (read-only).
	std::vector<std::filesystem::path> ParseMo2Modlist(
		const std::filesystem::path& a_profileDir,
		const std::filesystem::path& a_modsDir,
		const std::filesystem::path& a_overwriteDir)
	{
		std::vector<std::filesystem::path> highToLow;
		std::error_code ec;
		const auto modlistPath = a_profileDir / "modlist.txt";
		std::ifstream ifs(modlistPath);
		std::string line;
		while (std::getline(ifs, line)) {
			while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
				line.pop_back();
			}
			if (line.size() < 2 || line.front() != '+') {
				continue;
			}
			const std::string modName = line.substr(1);
			const auto* u8begin = reinterpret_cast<const char8_t*>(modName.data());
			const auto modPath = a_modsDir / std::filesystem::path(u8begin, u8begin + modName.size());
			if (std::filesystem::is_directory(modPath, ec)) {
				highToLow.push_back(modPath);
			}
		}
		std::vector<std::filesystem::path> lowToHigh(highToLow.rbegin(), highToLow.rend());
		if (!a_overwriteDir.empty() && std::filesystem::is_directory(a_overwriteDir, ec)) {
			lowToHigh.push_back(a_overwriteDir);
		}
		return lowToHigh;
	}
}

int main(int a_argc, char** a_argv)
{
	cs::baker::WorldBakeRequest req{};
	req.incremental = false;
	std::filesystem::path mo2ProfileDir;
	std::filesystem::path mo2ModsDir;
	std::filesystem::path mo2OverwriteDir;
	bool noPluginsTxt = false;

	for (int i = 1; i < a_argc; ++i) {
		const std::string arg = a_argv[i];
		auto needVal = [&](const char* a_opt) -> std::string {
			if (i + 1 >= a_argc) {
				std::cerr << "Missing value for " << a_opt << "\n";
				std::exit(2);
			}
			return a_argv[++i];
		};

		if (arg == "--help" || arg == "-h") {
			PrintUsage();
			return 0;
		} else if (arg == "--data") {
			req.dataDir = needVal("--data");
		} else if (arg == "--output") {
			req.outputDir = needVal("--output");
		} else if (arg == "--plugins") {
			req.pluginsTxt = needVal("--plugins");
		} else if (arg == "--no-plugins-txt") {
			noPluginsTxt = true;
		} else if (arg == "--no-cc") {
			req.includeCc = false;
		} else if (arg == "--overlay-dir") {
			req.overlayDirs.emplace_back(needVal("--overlay-dir"));
		} else if (arg == "--mo2-profile") {
			mo2ProfileDir = needVal("--mo2-profile");
		} else if (arg == "--mo2-mods") {
			mo2ModsDir = needVal("--mo2-mods");
		} else if (arg == "--mo2-overwrite") {
			mo2OverwriteDir = needVal("--mo2-overwrite");
		} else if (arg == "--world") {
			req.worldFormId = static_cast<std::uint32_t>(std::strtoul(needVal("--world").c_str(), nullptr, 16));
		} else if (arg == "--load-order-tag") {
			req.explicitLoadOrderTag = static_cast<std::uint32_t>(std::strtoul(needVal("--load-order-tag").c_str(), nullptr, 16));
			req.useTaggedName = (req.explicitLoadOrderTag != 0u);
		} else if (arg == "--tagged") {
			req.useTaggedName = true;
		} else if (arg == "--incremental") {
			req.incremental = true;
		} else if (arg == "--force") {
			req.force = true;
		} else if (arg == "--atlas-size") {
			req.bakeOptions.atlasSize = static_cast<std::uint16_t>(std::strtoul(needVal("--atlas-size").c_str(), nullptr, 10));
		} else if (arg == "--max-slices") {
			const auto n = static_cast<std::uint16_t>(std::strtoul(needVal("--max-slices").c_str(), nullptr, 10));
			req.bakeOptions.maxAlbedoSlices = n;
			req.bakeOptions.maxNormalSlices = n;
		} else if (arg == "--min-radius") {
			req.esmOptions.minRadiusUnits = std::strtof(needVal("--min-radius").c_str(), nullptr);
		} else if (arg == "--max-l0-tris") {
			req.bakeOptions.maxL0TrisPerMesh = static_cast<std::uint32_t>(std::strtoul(needVal("--max-l0-tris").c_str(), nullptr, 10));
		} else if (arg == "--threads") {
			req.bakeOptions.threadCount = static_cast<std::uint32_t>(std::strtoul(needVal("--threads").c_str(), nullptr, 10));
		}
	}

	if (req.dataDir.empty()) {
		const auto exeDir = std::filesystem::absolute(a_argv[0]).parent_path();
		const auto candidate = exeDir.parent_path().parent_path().parent_path();
		if (std::filesystem::exists(candidate / "Fallout4.esm")) {
			req.dataDir = candidate;
		} else if (std::filesystem::exists(std::filesystem::current_path() / "Data" / "Fallout4.esm")) {
			req.dataDir = std::filesystem::current_path() / "Data";
		} else {
			std::cerr << "[NaniteBaker] Could not auto-detect Fallout 4 Data directory; pass --data <dir>.\n";
			return 1;
		}
	}

	if (req.outputDir.empty()) {
		req.outputDir = req.dataDir / "F4SE" / "Plugins" / "CommonwealthShaders" / "NaniteCache";
	}

	if (!mo2ProfileDir.empty()) {
		if (req.pluginsTxt.empty() && !noPluginsTxt) {
			req.pluginsTxt = mo2ProfileDir / "plugins.txt";
		}
		if (!mo2ModsDir.empty()) {
			auto mo2Layers = ParseMo2Modlist(mo2ProfileDir, mo2ModsDir, mo2OverwriteDir);
			req.overlayDirs.insert(req.overlayDirs.begin(), mo2Layers.begin(), mo2Layers.end());
		}
	} else if (req.pluginsTxt.empty() && !noPluginsTxt) {
		if (const char* localApp = std::getenv("LOCALAPPDATA"); localApp && localApp[0] != '\0') {
			const auto cand = std::filesystem::path(localApp) / "Fallout4" / "plugins.txt";
			std::error_code ec;
			if (std::filesystem::is_regular_file(cand, ec)) {
				req.pluginsTxt = cand;
			}
		}
	}

	req.onLog = [](bool a_isError, std::string_view a_msg) {
		if (a_isError) {
			std::cerr << a_msg << "\n";
		} else {
			std::cout << a_msg << "\n";
		}
	};

	cs::baker::WorldBakeResult res{};
	if (!cs::baker::RunWorldBake(req, res)) {
		return 1;
	}
	if (!res.upToDate) {
		std::cout << std::fixed << std::setprecision(2)
				  << "  Output:     " << res.snanPath.string() << " ("
				  << (static_cast<double>(res.meshReport.snanFileBytes) / (1024.0 * 1024.0)) << " MiB LZ4)\n"
				  << "  Est. VRAM:  " << res.meshReport.estimatedGpuVramMiB << " MiB (budget <= 256 MiB)\n"
				  << "  Meshes:     " << res.meshReport.uniqueMeshes << " unique (" << res.meshReport.failedMeshes << " skipped)\n"
				  << "  DAG:        " << res.meshReport.totalGroups << " groups, " << res.meshReport.totalClusters << " clusters, "
				  << res.meshReport.totalVertices << " verts, " << (res.meshReport.totalTriIndexBytes / 3u) << " tris\n"
				  << "  Instances:  " << res.meshReport.totalInstances << "\n"
				  << "  Materials:  " << res.meshReport.totalMaterials << " (" << res.meshReport.albedoSlices << " albedo / "
				  << res.meshReport.normalSlices << " normal " << req.bakeOptions.atlasSize << "x" << req.bakeOptions.atlasSize << " slices)\n";
		if (res.grassOk) {
			std::cout << "  Grass+Land: " << res.sgrsPath.string() << " ("
					  << (static_cast<double>(res.grassReport.sgrsFileBytes) / (1024.0 * 1024.0))
					  << " MiB LZ4, " << res.grassReport.estimatedGpuVramMiB << " MiB VRAM, " << res.grassReport.bakeSeconds << "s)\n"
					  << "              " << res.grassReport.speciesCount << " species (" << res.grassReport.albedoSlices
					  << " atlas slices, " << res.grassReport.totalVertices << " verts, " << (res.grassReport.totalIndices / 3u)
					  << " tris), " << res.grassReport.gridWidth << "x" << res.grassReport.gridHeight << " grass grid ("
					  << res.grassReport.grassyTexels << " grassy texels), " << res.grassReport.terrainWidth << "x"
					  << res.grassReport.terrainHeight << " macro terrain (" << res.grassReport.terrainLtexResolved << " LTEX)\n";
		}
	}
	return 0;
}
