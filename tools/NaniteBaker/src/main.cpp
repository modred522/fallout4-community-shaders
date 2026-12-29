#include "Ba2Reader.h"
#include "DagBaker.h"
#include "EsmReader.h"
#include "GrassBaker.h"
#include "Render/Scene/NaniteFormat.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace
{
	std::string FormatWorldHex(std::uint32_t a_formId)
	{
		char buf[16]{};
		std::snprintf(buf, sizeof(buf), "%08X", a_formId);
		return buf;
	}

	std::string FormatHashHex(std::uint64_t a_hash)
	{
		char buf[24]{};
		std::snprintf(buf, sizeof(buf), "%016llX", static_cast<unsigned long long>(a_hash));
		return buf;
	}

	bool ReadExistingSnanHash(const std::filesystem::path& a_snanPath, std::uint64_t& a_outHash)
	{
		std::ifstream ifs(a_snanPath, std::ios::binary);
		if (!ifs) {
			return false;
		}
		cs::nanite::SnanHeader hdr{};
		if (!ifs.read(reinterpret_cast<char*>(&hdr), sizeof(hdr))) {
			return false;
		}
		if (hdr.magic != cs::nanite::kSnanMagic || hdr.version != cs::nanite::kSnanVersion) {
			return false;
		}
		a_outHash = hdr.contentHash;
		return true;
	}

	bool ReadExistingSgrsHash(const std::filesystem::path& a_sgrsPath, std::uint64_t& a_outHash)
	{
		std::ifstream ifs(a_sgrsPath, std::ios::binary);
		if (!ifs) {
			return false;
		}
		cs::nanite::SgrsHeader hdr{};
		if (!ifs.read(reinterpret_cast<char*>(&hdr), sizeof(hdr))) {
			return false;
		}
		if (hdr.magic != cs::nanite::kSgrsMagic || hdr.version != cs::nanite::kSgrsVersion) {
			return false;
		}
		a_outHash = hdr.contentHash;
		return true;
	}

	void WriteManifestJson(
		const std::filesystem::path& a_manifestPath,
		std::uint32_t a_worldFormId,
		const std::string& a_worldEdid,
		std::uint64_t a_contentHash,
		const cs::baker::BakeReport& a_report)
	{
		std::ofstream ofs(a_manifestPath, std::ios::binary | std::ios::trunc);
		if (!ofs) {
			return;
		}
		ofs << "{\n"
			<< "  \"formatVersion\": " << cs::nanite::kSnanVersion << ",\n"
			<< "  \"worldFormId\": \"0x" << FormatWorldHex(a_worldFormId) << "\",\n"
			<< "  \"worldEdid\": \"" << a_worldEdid << "\",\n"
			<< "  \"contentHash\": \"" << FormatHashHex(a_contentHash) << "\",\n"
			<< "  \"uniqueMeshes\": " << a_report.uniqueMeshes << ",\n"
			<< "  \"failedMeshes\": " << a_report.failedMeshes << ",\n"
			<< "  \"groups\": " << a_report.totalGroups << ",\n"
			<< "  \"clusters\": " << a_report.totalClusters << ",\n"
			<< "  \"vertices\": " << a_report.totalVertices << ",\n"
			<< "  \"instances\": " << a_report.totalInstances << ",\n"
			<< "  \"materials\": " << a_report.totalMaterials << ",\n"
			<< "  \"albedoSlices\": " << a_report.albedoSlices << ",\n"
			<< "  \"normalSlices\": " << a_report.normalSlices << ",\n"
			<< "  \"snanBytes\": " << a_report.snanFileBytes << ",\n"
			<< "  \"estimatedGpuVramMiB\": " << std::fixed << std::setprecision(2) << a_report.estimatedGpuVramMiB << "\n"
			<< "}\n";
	}

	void PrintUsage()
	{
		std::cout
			<< "CWMeshBaker - Commonwealth Shaders Distant Mesh & Grass Cluster DAG Baker\n"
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
			<< "  --max-l0-tris <n>      Max L0 triangles per unique distant mesh (default: 6144)\n"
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
	std::filesystem::path dataDir;
	std::filesystem::path outputDir;
	std::filesystem::path pluginsTxt;
	std::filesystem::path mo2ProfileDir;
	std::filesystem::path mo2ModsDir;
	std::filesystem::path mo2OverwriteDir;
	std::vector<std::filesystem::path> overlayDirs;
	std::uint32_t worldFormId = 0x0000003Cu;  // Commonwealth
	std::uint32_t explicitLoadOrderTag = 0;
	bool useTaggedName = false;
	bool noPluginsTxt = false;
	bool includeCc = true;
	bool incremental = false;
	bool force = false;
	cs::baker::BakeOptions bakeOpt{};
	cs::baker::EsmParseOptions esmOpt{};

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
			dataDir = needVal("--data");
		} else if (arg == "--output") {
			outputDir = needVal("--output");
		} else if (arg == "--plugins") {
			pluginsTxt = needVal("--plugins");
		} else if (arg == "--no-plugins-txt") {
			noPluginsTxt = true;
		} else if (arg == "--no-cc") {
			includeCc = false;
		} else if (arg == "--overlay-dir") {
			overlayDirs.emplace_back(needVal("--overlay-dir"));
		} else if (arg == "--mo2-profile") {
			mo2ProfileDir = needVal("--mo2-profile");
		} else if (arg == "--mo2-mods") {
			mo2ModsDir = needVal("--mo2-mods");
		} else if (arg == "--mo2-overwrite") {
			mo2OverwriteDir = needVal("--mo2-overwrite");
		} else if (arg == "--world") {
			worldFormId = static_cast<std::uint32_t>(std::strtoul(needVal("--world").c_str(), nullptr, 16));
		} else if (arg == "--load-order-tag") {
			explicitLoadOrderTag = static_cast<std::uint32_t>(std::strtoul(needVal("--load-order-tag").c_str(), nullptr, 16));
			useTaggedName = (explicitLoadOrderTag != 0u);
		} else if (arg == "--tagged") {
			useTaggedName = true;
		} else if (arg == "--incremental") {
			incremental = true;
		} else if (arg == "--force") {
			force = true;
		} else if (arg == "--atlas-size") {
			bakeOpt.atlasSize = static_cast<std::uint16_t>(std::strtoul(needVal("--atlas-size").c_str(), nullptr, 10));
		} else if (arg == "--max-slices") {
			const auto n = static_cast<std::uint16_t>(std::strtoul(needVal("--max-slices").c_str(), nullptr, 10));
			bakeOpt.maxAlbedoSlices = n;
			bakeOpt.maxNormalSlices = n;
		} else if (arg == "--min-radius") {
			esmOpt.minRadiusUnits = std::strtof(needVal("--min-radius").c_str(), nullptr);
		} else if (arg == "--max-l0-tris") {
			bakeOpt.maxL0TrisPerMesh = static_cast<std::uint32_t>(std::strtoul(needVal("--max-l0-tris").c_str(), nullptr, 10));
		} else if (arg == "--threads") {
			bakeOpt.threadCount = static_cast<std::uint32_t>(std::strtoul(needVal("--threads").c_str(), nullptr, 10));
		}
	}

	// Default Data path: when installed under Data\F4SE\Plugins\CommonwealthShaders\, walk up 3 levels.
	if (dataDir.empty()) {
		const auto exeDir = std::filesystem::absolute(a_argv[0]).parent_path();
		const auto candidate = exeDir.parent_path().parent_path().parent_path();
		if (std::filesystem::exists(candidate / "Fallout4.esm")) {
			dataDir = candidate;
		} else if (std::filesystem::exists(std::filesystem::current_path() / "Data" / "Fallout4.esm")) {
			dataDir = std::filesystem::current_path() / "Data";
		} else {
			std::cerr << "[NaniteBaker] Could not auto-detect Fallout 4 Data directory; pass --data <dir>.\n";
			return 1;
		}
	}

	// Hard contract: relative Data\F4SE\Plugins\CommonwealthShaders\NaniteCache\ (MO2 Overwrite friendly!).
	if (outputDir.empty()) {
		outputDir = dataDir / "F4SE" / "Plugins" / "CommonwealthShaders" / "NaniteCache";
	}

	// Optional read-only MO2 profile stacking (lets offline CLI bake any MO2 profile without touching MO2).
	if (!mo2ProfileDir.empty()) {
		if (pluginsTxt.empty() && !noPluginsTxt) {
			pluginsTxt = mo2ProfileDir / "plugins.txt";
		}
		if (!mo2ModsDir.empty()) {
			auto mo2Layers = ParseMo2Modlist(mo2ProfileDir, mo2ModsDir, mo2OverwriteDir);
			overlayDirs.insert(overlayDirs.begin(), mo2Layers.begin(), mo2Layers.end());
		}
	} else if (pluginsTxt.empty() && !noPluginsTxt) {
		if (const char* localApp = std::getenv("LOCALAPPDATA"); localApp && localApp[0] != '\0') {
			const auto cand = std::filesystem::path(localApp) / "Fallout4" / "plugins.txt";
			std::error_code ec;
			if (std::filesystem::is_regular_file(cand, ec)) {
				pluginsTxt = cand;
			}
		}
	}

	const auto tTotalStart = std::chrono::steady_clock::now();
	const auto activePlugins = cs::baker::DiscoverActivePlugins(dataDir, pluginsTxt, overlayDirs, includeCc);
	if (activePlugins.empty()) {
		std::cerr << "[NaniteBaker] No Fallout 4 plugins found in " << dataDir.string() << "\n";
		return 1;
	}

	cs::baker::VirtualFileSystem vfs;
	std::string err;
	if (!vfs.Mount(dataDir, activePlugins, err, overlayDirs)) {
		std::cerr << "[NaniteBaker] VFS mount failed: " << err << "\n";
		return 1;
	}

	const std::uint32_t loadOrderTag = (explicitLoadOrderTag != 0u) ? explicitLoadOrderTag : cs::baker::ComputeActiveLoadOrderTag(dataDir, activePlugins, overlayDirs);
	const std::uint64_t contentHash = vfs.ComputeContentHash(activePlugins, worldFormId);
	const std::string tagSuffix = (useTaggedName && loadOrderTag != 0u) ? ("_" + FormatWorldHex(loadOrderTag)) : "";
	const auto snanPath = outputDir / ("world_" + FormatWorldHex(worldFormId) + tagSuffix + ".snan");
	const auto sgrsPath = outputDir / ("world_" + FormatWorldHex(worldFormId) + tagSuffix + ".sgrs");
	const auto manifestPath = outputDir / ("manifest_" + FormatWorldHex(worldFormId) + tagSuffix + ".json");

	if (incremental && !force) {
		std::uint64_t existingSnanHash = 0;
		std::uint64_t existingSgrsHash = 0;
		if (ReadExistingSnanHash(snanPath, existingSnanHash) && existingSnanHash == contentHash &&
			ReadExistingSgrsHash(sgrsPath, existingSgrsHash) && existingSgrsHash == contentHash) {
			std::cout << "[NaniteBaker] Cache up-to-date (" << snanPath.filename().string()
					  << " + .sgrs, hash=" << FormatHashHex(contentHash) << ").\n";
			return 0;
		}
	}

	std::cout << "[NaniteBaker] Mounted " << vfs.MountedArchiveCount() << " BA2 archives, "
			  << vfs.IndexedFileCount() << " indexed assets (" << overlayDirs.size() << " overlay dirs); parsing "
			  << activePlugins.size() << " plugins (tag=" << FormatWorldHex(loadOrderTag)
			  << ") for world 0x" << FormatWorldHex(worldFormId) << "...\n";

	esmOpt.targetWorldFormId = worldFormId;
	cs::baker::WorldSceneData scene;
	const auto tEsmStart = std::chrono::steady_clock::now();
	if (!cs::baker::ParseWorldSpaceFromPlugins(dataDir, activePlugins, esmOpt, scene, err, overlayDirs)) {
		std::cerr << "[NaniteBaker] ESM parse failed: " << err << "\n";
		return 1;
	}
	const double esmSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tEsmStart).count();
	std::cout << "[NaniteBaker] Parsed " << scene.worldEdid << " in " << std::fixed << std::setprecision(2) << esmSec
			  << "s: " << scene.baseObjects.size() << " base records, " << scene.materialSwaps.size()
			  << " MSWPs, " << scene.placements.size() << " distant placements (cells ["
			  << scene.minCellX << ".." << scene.maxCellX << "] x [" << scene.minCellY << ".." << scene.maxCellY << "]).\n";

	bakeOpt.contentHash = contentHash;
	cs::baker::BakeReport report;
	if (!cs::baker::BakeWorldToSnan(vfs, scene, bakeOpt, snanPath, report, err)) {
		std::cerr << "[NaniteBaker] Bake failed: " << err << "\n";
		return 1;
	}
	WriteManifestJson(manifestPath, worldFormId, scene.worldEdid, contentHash, report);

	cs::baker::GrassBakeOptions grassOpt{};
	grassOpt.atlasSize = bakeOpt.atlasSize;
	grassOpt.contentHash = contentHash;
	cs::baker::GrassBakeReport grassReport{};
	std::string grassErr;
	const bool grassOk = cs::baker::BakeWorldToSgrs(vfs, scene, grassOpt, sgrsPath, grassReport, grassErr);

	const double totalSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tTotalStart).count();
	std::cout << "[NaniteBaker] DONE in " << std::fixed << std::setprecision(2) << totalSec << "s "
			  << "(mesh=" << report.meshBakeSeconds << "s, atlas=" << report.atlasBakeSeconds
			  << "s, write=" << report.writeSeconds << "s)\n"
			  << "  Output:     " << snanPath.string() << " (" << (static_cast<double>(report.snanFileBytes) / (1024.0 * 1024.0)) << " MiB LZ4)\n"
			  << "  Est. VRAM:  " << report.estimatedGpuVramMiB << " MiB (budget <= 256 MiB)\n"
			  << "  Meshes:     " << report.uniqueMeshes << " unique (" << report.failedMeshes << " skipped)\n"
			  << "  DAG:        " << report.totalGroups << " groups, " << report.totalClusters << " clusters, "
			  << report.totalVertices << " verts, " << (report.totalTriIndexBytes / 3u) << " tris\n"
			  << "  Instances:  " << report.totalInstances << "\n"
			  << "  Materials:  " << report.totalMaterials << " (" << report.albedoSlices << " albedo / "
			  << report.normalSlices << " normal " << bakeOpt.atlasSize << "x" << bakeOpt.atlasSize << " slices)\n";
	if (grassOk) {
		std::cout << "  Grass+Land: " << sgrsPath.string() << " (" << (static_cast<double>(grassReport.sgrsFileBytes) / (1024.0 * 1024.0))
				  << " MiB LZ4, " << grassReport.estimatedGpuVramMiB << " MiB VRAM, " << grassReport.bakeSeconds << "s)\n"
				  << "              " << grassReport.speciesCount << " species (" << grassReport.albedoSlices << " atlas slices, "
				  << grassReport.totalVertices << " verts, " << (grassReport.totalIndices / 3u) << " tris), "
				  << grassReport.gridWidth << "x" << grassReport.gridHeight << " grass grid (" << grassReport.grassyTexels << " grassy texels), "
				  << grassReport.terrainWidth << "x" << grassReport.terrainHeight << " macro terrain (" << grassReport.terrainLtexResolved << " LTEX)\n";
	} else if (!grassErr.empty()) {
		std::cout << "  Grass:      skipped (" << grassErr << ")\n";
	}
	return 0;
}
