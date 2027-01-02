#pragma once

#include "Ba2Reader.h"
#include "EsmReader.h"

#include <cstdint>
#include <filesystem>
#include <string>

namespace cs::baker
{
	struct BakeOptions
	{
		std::uint16_t atlasSize = 256;
		std::uint16_t maxAlbedoSlices = 1024;
		std::uint16_t maxNormalSlices = 384;
		std::uint32_t maxL0TrisPerMesh = 2048;
		std::uint32_t threadCount = 0;    // 0 = hardware_concurrency
		bool lowPriorityWorkers = false;  // true when running in-process inside Fallout4.exe
		std::uint64_t contentHash = 0;
	};

	struct BakeReport
	{
		std::uint32_t uniqueMeshes = 0;
		std::uint32_t failedMeshes = 0;
		std::uint32_t totalGroups = 0;
		std::uint32_t totalClusters = 0;
		std::uint32_t totalVertices = 0;
		std::uint32_t totalTriIndexBytes = 0;
		std::uint32_t totalInstances = 0;
		std::uint32_t totalMaterials = 0;
		std::uint16_t albedoSlices = 0;
		std::uint16_t normalSlices = 0;
		std::uint64_t snanFileBytes = 0;
		double estimatedGpuVramMiB = 0.0;
		double meshBakeSeconds = 0.0;
		double atlasBakeSeconds = 0.0;
		double writeSeconds = 0.0;
	};

	// Bakes WorldSceneData into an LZ4-compressed .snan file with monotonic 64-tri Cluster DAGs
	// and VRAM-budgeted 256x256 BC3_UNORM_SRGB / BC5_UNORM Texture2DArray mip chains.
	bool BakeWorldToSnan(
		const VirtualFileSystem& a_vfs,
		const WorldSceneData& a_scene,
		const BakeOptions& a_options,
		const std::filesystem::path& a_snanOutputPath,
		BakeReport& a_report,
		std::string& a_error);
}
