#include "BakeRunner.h"

#include "Ba2Reader.h"
#include "Render/Scene/NaniteFormat.h"

#include <chrono>
#include <cstdio>
#include <exception>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace cs::baker
{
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

		void WriteManifestJsonAtomic(
			const std::filesystem::path& a_manifestPath,
			std::uint32_t a_worldFormId,
			const std::string& a_worldEdid,
			std::uint64_t a_contentHash,
			const BakeReport& a_report)
		{
			std::error_code ec;
			std::filesystem::create_directories(a_manifestPath.parent_path(), ec);
			const auto tmpPath = a_manifestPath.wstring() + L".tmp";
			{
				std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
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
			std::filesystem::rename(tmpPath, a_manifestPath, ec);
			if (ec) {
				std::filesystem::remove(a_manifestPath, ec);
				std::filesystem::rename(tmpPath, a_manifestPath, ec);
			}
		}

		void EmitLog(const BakeLogCallback& a_cb, bool a_isError, const std::string& a_msg) noexcept
		{
			if (a_cb) {
				try {
					a_cb(a_isError, a_msg);
				} catch (...) {
				}
			}
		}
	}

	bool RunWorldBake(const WorldBakeRequest& a_req, WorldBakeResult& a_out) noexcept
	{
		a_out = {};
		try {
			const auto tTotalStart = std::chrono::steady_clock::now();

			std::vector<std::string> activePlugins = a_req.activePluginsOverride;
			if (activePlugins.empty()) {
				activePlugins = DiscoverActivePlugins(a_req.dataDir, a_req.pluginsTxt, a_req.overlayDirs, a_req.includeCc);
			}
			if (activePlugins.empty()) {
				a_out.error = "No Fallout 4 plugins found in " + a_req.dataDir.string();
				EmitLog(a_req.onLog, true, "[NaniteBaker] " + a_out.error);
				return false;
			}

			VirtualFileSystem vfs;
			std::string err;
			if (!vfs.Mount(a_req.dataDir, activePlugins, err, a_req.overlayDirs)) {
				a_out.error = "VFS mount failed: " + err;
				EmitLog(a_req.onLog, true, "[NaniteBaker] " + a_out.error);
				return false;
			}

			const std::uint32_t loadOrderTag =
				(a_req.explicitLoadOrderTag != 0u) ?
					a_req.explicitLoadOrderTag :
					ComputeActiveLoadOrderTag(a_req.dataDir, activePlugins, a_req.overlayDirs);
			const std::uint64_t contentHash = vfs.ComputeContentHash(activePlugins, a_req.worldFormId);
			const std::string tagSuffix =
				(a_req.useTaggedName && loadOrderTag != 0u) ? ("_" + FormatWorldHex(loadOrderTag)) : "";

			a_out.loadOrderTag = loadOrderTag;
			a_out.contentHash = contentHash;
			a_out.snanPath = a_req.outputDir / ("world_" + FormatWorldHex(a_req.worldFormId) + tagSuffix + ".snan");
			a_out.sgrsPath = a_req.outputDir / ("world_" + FormatWorldHex(a_req.worldFormId) + tagSuffix + ".sgrs");
			a_out.manifestPath = a_req.outputDir / ("manifest_" + FormatWorldHex(a_req.worldFormId) + tagSuffix + ".json");

			if (a_req.incremental && !a_req.force) {
				std::uint64_t existingSnanHash = 0;
				std::uint64_t existingSgrsHash = 0;
				if (ReadExistingSnanHash(a_out.snanPath, existingSnanHash) && existingSnanHash == contentHash &&
					ReadExistingSgrsHash(a_out.sgrsPath, existingSgrsHash) && existingSgrsHash == contentHash) {
					a_out.ok = true;
					a_out.upToDate = true;
					a_out.grassOk = true;
					a_out.totalSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - tTotalStart).count();
					EmitLog(
						a_req.onLog,
						false,
						"[NaniteBaker] Cache up-to-date (" + a_out.snanPath.filename().string() +
							" + .sgrs, hash=" + FormatHashHex(contentHash) + ").");
					return true;
				}
			}

			{
				std::ostringstream oss;
				oss << "[NaniteBaker] Mounted " << vfs.MountedArchiveCount() << " BA2 archives, "
					<< vfs.IndexedFileCount() << " indexed assets (" << a_req.overlayDirs.size() << " overlay dirs); parsing "
					<< activePlugins.size() << " plugins (tag=" << FormatWorldHex(loadOrderTag)
					<< ") for world 0x" << FormatWorldHex(a_req.worldFormId) << "...";
				EmitLog(a_req.onLog, false, oss.str());
			}

			EsmParseOptions esmOpt = a_req.esmOptions;
			esmOpt.targetWorldFormId = a_req.worldFormId;
			WorldSceneData scene;
			const auto tEsmStart = std::chrono::steady_clock::now();
			if (!ParseWorldSpaceFromPlugins(a_req.dataDir, activePlugins, esmOpt, scene, err, a_req.overlayDirs)) {
				a_out.error = "ESM parse failed: " + err;
				EmitLog(a_req.onLog, true, "[NaniteBaker] " + a_out.error);
				return false;
			}
			a_out.worldEdid = scene.worldEdid;
			const double esmSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - tEsmStart).count();
			{
				std::ostringstream oss;
				oss << "[NaniteBaker] Parsed " << scene.worldEdid << " in " << std::fixed << std::setprecision(2) << esmSec
					<< "s: " << scene.baseObjects.size() << " base records, " << scene.materialSwaps.size()
					<< " MSWPs, " << scene.placements.size() << " distant placements (cells ["
					<< scene.minCellX << ".." << scene.maxCellX << "] x [" << scene.minCellY << ".." << scene.maxCellY << "]).";
				EmitLog(a_req.onLog, false, oss.str());
			}

			BakeOptions bakeOpt = a_req.bakeOptions;
			bakeOpt.contentHash = contentHash;
			if (!BakeWorldToSnan(vfs, scene, bakeOpt, a_out.snanPath, a_out.meshReport, err)) {
				a_out.error = "Bake failed: " + err;
				EmitLog(a_req.onLog, true, "[NaniteBaker] " + a_out.error);
				return false;
			}
			WriteManifestJsonAtomic(a_out.manifestPath, a_req.worldFormId, scene.worldEdid, contentHash, a_out.meshReport);

			GrassBakeOptions grassOpt{};
			grassOpt.atlasSize = bakeOpt.atlasSize;
			grassOpt.contentHash = contentHash;
			std::string grassErr;
			a_out.grassOk = BakeWorldToSgrs(vfs, scene, grassOpt, a_out.sgrsPath, a_out.grassReport, grassErr);

			a_out.totalSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - tTotalStart).count();
			a_out.ok = true;
			{
				std::ostringstream oss;
				oss << "[NaniteBaker] DONE in " << std::fixed << std::setprecision(2) << a_out.totalSeconds << "s "
					<< "(mesh=" << a_out.meshReport.meshBakeSeconds << "s, atlas=" << a_out.meshReport.atlasBakeSeconds
					<< "s, write=" << a_out.meshReport.writeSeconds << "s) -> " << a_out.snanPath.filename().string()
					<< " (" << (static_cast<double>(a_out.meshReport.snanFileBytes) / (1024.0 * 1024.0)) << " MiB LZ4, "
					<< a_out.meshReport.uniqueMeshes << " meshes, " << a_out.meshReport.totalInstances << " inst)";
				if (a_out.grassOk) {
					oss << " + " << a_out.sgrsPath.filename().string() << " ("
						<< (static_cast<double>(a_out.grassReport.sgrsFileBytes) / (1024.0 * 1024.0)) << " MiB LZ4, "
						<< a_out.grassReport.speciesCount << " grass species)";
				} else if (!grassErr.empty()) {
					oss << " [grass skipped: " << grassErr << "]";
				}
				EmitLog(a_req.onLog, false, oss.str());
			}
			return true;
		} catch (const std::exception& e) {
			a_out.error = std::string("Unhandled exception: ") + e.what();
			EmitLog(a_req.onLog, true, "[NaniteBaker] " + a_out.error);
			return false;
		} catch (...) {
			a_out.error = "Unhandled unknown exception during world bake.";
			EmitLog(a_req.onLog, true, "[NaniteBaker] " + a_out.error);
			return false;
		}
	}
}
