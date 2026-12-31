#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace cs::baker
{
	struct MaterialSwapEntry
	{
		std::string replacementPath;
		float colorRemapIndex = -1.0f;  // optional CNAM override in [0..1]; < 0 means unset
	};

	struct MaterialSwapTable
	{
		// Normalized original .bgsm/.bgem path -> replacement path & optional CNAM color remap index.
		std::unordered_map<std::string, MaterialSwapEntry> replacements;
	};

	struct StaticPartPlacement
	{
		std::uint32_t baseFormId = 0;
		float pos[3]{};
		float rot[3]{};  // radians (Fallout 4 ZXY convention)
		float scale = 1.0f;
	};

	struct BaseObjectRecord
	{
		std::uint32_t formId = 0;
		std::uint32_t recordType = 0;  // 'STAT', 'SCOL', 'MSTT', 'TREE'
		std::uint32_t flags = 0;
		std::string modelPath;
		std::uint32_t materialSwapId = 0;
		float colorRemapIndex = -1.0f;  // optional MODC float in [0..1]; < 0 means unset
		bool hasMnamLod = false;
		bool isVisibleWhenDistant = false;
		float obndMin[3]{};
		float obndMax[3]{};
		float obndRadius = 0.0f;
		// For SCOL static collections, sub-parts expanded from ONAM + DATA.
		std::vector<StaticPartPlacement> scolParts;
	};

	struct WorldPlacement
	{
		std::uint32_t refrFormId = 0;
		std::uint32_t baseFormId = 0;
		std::uint32_t materialSwapId = 0;  // REFR XMSP override or base MODS
		float colorRemapIndex = -1.0f;     // base MODC grayscale-to-palette index override
		std::int16_t cellX = 0;
		std::int16_t cellY = 0;
		float row0[4]{};
		float row1[4]{};
		float row2[4]{};
		float uniformScale = 1.0f;
		bool isTree = false;
		bool isVwd = false;
		bool isLandmark = false;
	};

	struct GrassFormRecord
	{
		std::uint32_t formId = 0;
		std::string edid;
		std::string modelPath;
		std::uint8_t density = 0;
		std::uint8_t minSlopeDeg = 0;
		std::uint8_t maxSlopeDeg = 60;
		std::uint16_t distFromWater = 0;
		std::int32_t underwaterState = 0;
		float positionRange = 0.0f;
		float heightRange = 0.25f;
		float colorRange = 0.20f;
		float wavePeriod = 1.0f;
		std::uint8_t flags = 0;
	};

	struct TextureSetRecord
	{
		std::uint32_t formId = 0;
		std::string diffuseTex;    // TX00 (normalized under textures/)
		std::string normalTex;     // TX01
		std::string specularTex;   // TX07
		std::string materialBgsm;  // MNAM (optional .bgsm under materials/)
	};

	struct LandTextureRecord
	{
		std::uint32_t formId = 0;
		std::uint32_t textureSetId = 0;  // TNAM -> TXST FormID
		std::uint8_t specExponent = 30;  // SNAM
		std::vector<std::uint32_t> grassFormIds;
	};

	struct CellLandGrid
	{
		std::int16_t cellX = 0;
		std::int16_t cellY = 0;
		float waterHeight = 0.0f;
		bool hasWaterHeight = false;
		// 8x8 samples per cell (512 FO4 units = ~7.3 m spacing) for grass height/biome/normal.
		float height[64]{};
		std::uint8_t normalZ[64]{};  // [0..255] mapping normal.z in [0..1]
		std::uint8_t vclr[64][3]{};  // landscape vertex RGB [0..255]
		std::uint32_t ltex0[64]{};
		std::uint32_t ltex1[64]{};
		std::uint8_t weight0[64]{};
		std::uint8_t weight1[64]{};
		// 16x16 samples per cell (256 FO4 units = ~3.66 m spacing) for unified distant terrain macro PBR map.
		std::uint8_t macroVclr[256][3]{};
		std::uint32_t macroLtex0[256]{};
		std::uint32_t macroLtex1[256]{};
		std::uint8_t macroWeight0[256]{};
		std::uint8_t macroWeight1[256]{};
	};

	struct WorldSceneData
	{
		std::uint32_t worldFormId = 0;
		std::string worldEdid;
		float defaultWaterHeight = 0.0f;
		std::int16_t minCellX = 0;
		std::int16_t minCellY = 0;
		std::int16_t maxCellX = 0;
		std::int16_t maxCellY = 0;

		std::unordered_map<std::uint32_t, BaseObjectRecord> baseObjects;
		std::unordered_map<std::uint32_t, MaterialSwapTable> materialSwaps;
		std::vector<WorldPlacement> placements;

		// Phase G3b: Grass & unified distant terrain distribution data parsed in the exact same ESM pass.
		std::unordered_map<std::uint32_t, GrassFormRecord> grassForms;
		std::unordered_map<std::uint32_t, TextureSetRecord> textureSets;
		std::unordered_map<std::uint32_t, LandTextureRecord> landTextures;
		std::unordered_map<std::uint64_t, CellLandGrid> landCells;  // key = (uint32(cellX) << 32) | uint32(cellY)
	};

	struct EsmParseOptions
	{
		std::uint32_t targetWorldFormId = 0x0000003Cu;  // Commonwealth
		float minRadiusUnits = 650.0f;                  // ~9.3 m fallback for non-VWD/non-MNAM large architecture/mods
		bool includeTrees = true;
	};

	// Discovers active Fallout 4 plugin load order (official masters + Fallout4.ccc + plugins.txt).
	std::vector<std::string> DiscoverActivePlugins(
		const std::filesystem::path& a_dataDir,
		const std::filesystem::path& a_pluginsTxtPath,
		const std::vector<std::filesystem::path>& a_overlayDirs = {},
		bool a_includeCreationClub = true);

	// Computes runtime-matching 32-bit load-order tag (full plugins in load order, then ESLs in load order).
	[[nodiscard]] std::uint32_t ComputeActiveLoadOrderTag(
		const std::filesystem::path& a_dataDir,
		const std::vector<std::string>& a_activePlugins,
		const std::vector<std::filesystem::path>& a_overlayDirs = {});

	// Parses active ESM/ESP/ESL files in load order for the requested exterior WorldSpace.
	bool ParseWorldSpaceFromPlugins(
		const std::filesystem::path& a_dataDir,
		const std::vector<std::string>& a_activePlugins,
		const EsmParseOptions& a_options,
		WorldSceneData& a_out,
		std::string& a_error,
		const std::vector<std::filesystem::path>& a_overlayDirs = {});
}
