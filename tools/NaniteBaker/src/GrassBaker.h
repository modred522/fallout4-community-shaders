#pragma once

#include "Ba2Reader.h"
#include "EsmReader.h"

#include <cstdint>
#include <filesystem>
#include <string>

namespace cs::baker
{
	struct GrassBakeOptions
	{
		std::uint16_t atlasSize = 256;
		std::uint32_t maxSpecies = 128;
		std::uint32_t maxSpeciesTris = 24;
		std::uint64_t contentHash = 0;
	};

	struct GrassBakeReport
	{
		std::uint32_t gridWidth = 0;
		std::uint32_t gridHeight = 0;
		std::uint32_t terrainWidth = 0;
		std::uint32_t terrainHeight = 0;
		std::uint32_t terrainLtexResolved = 0;
		std::uint32_t speciesCount = 0;
		std::uint32_t totalVertices = 0;
		std::uint32_t totalIndices = 0;
		std::uint32_t albedoSlices = 0;
		std::uint32_t grassyTexels = 0;
		std::uint64_t sgrsFileBytes = 0;
		double estimatedGpuVramMiB = 0.0;
		double bakeSeconds = 0.0;
	};

	// Bakes active load-order GRAS species (real simplified <= 24-tri meshes + alpha-coverage-preserved
	// 256x256 BC3_UNORM_SRGB atlas) and world LAND/LTEX/VCLR height & biome maps into LZ4-compressed .sgrs.
	bool BakeWorldToSgrs(
		const VirtualFileSystem& a_vfs,
		const WorldSceneData& a_scene,
		const GrassBakeOptions& a_options,
		const std::filesystem::path& a_outputSgrsPath,
		GrassBakeReport& a_outReport,
		std::string& a_error);
}
