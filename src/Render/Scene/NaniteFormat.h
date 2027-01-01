#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace cs::nanite
{
	inline constexpr std::uint32_t kSnanMagic = 0x4E414E53u;  // 'SNAN'
	inline constexpr std::uint32_t kSnanVersion = 3u;
	inline constexpr std::uint32_t kMaxClusterTris = 64u;
	inline constexpr std::uint32_t kMaxClusterVerts = 128u;  // Fits uint8 TriIndices (0..255) & SM6.6 Mesh Shader 128v/64t payload (3.5 KB); avoids premature splits on hard-normal/leaf-card meshes
	inline constexpr std::uint32_t kInvalidAtlasSlice = 0xFFFFu;
	inline constexpr std::uint32_t kCellGridOrigin = 128u;  // biases int16 cell coords [-128..+127] into [0..255]
	inline constexpr std::uint32_t kCellGridDim = 256u;     // 256x256 bitset = 8 KiB on GPU

	// Deterministic 32-bit FNV-1a fingerprint of ordered active plugin filenames (full masters/ESPs then ESLs).
	// Shared identically between CWMeshBaker.exe and runtime DistantNanitePass so every MO2 profile / load order
	// binds its own world_<WorldFormID8>_<LoadOrderTag8>.snan cache with zero cross-profile contamination.
	[[nodiscard]] inline std::uint32_t ComputePluginListHash32(const std::vector<std::string>& a_plugins) noexcept
	{
		if (a_plugins.empty()) {
			return 0u;
		}
		std::uint64_t h = 14695981039346656037ull;
		for (const auto& name : a_plugins) {
			for (unsigned char ch : name) {
				const auto low = static_cast<std::uint8_t>(std::tolower(ch));
				h ^= low;
				h *= 1099511628211ull;
			}
			h ^= static_cast<std::uint8_t>('\n');
			h *= 1099511628211ull;
		}
		const std::uint32_t folded = static_cast<std::uint32_t>((h >> 32) ^ (h & 0xFFFFFFFFull));
		return folded != 0u ? folded : 1u;
	}

	enum MaterialFlags : std::uint16_t
	{
		kMatNone = 0u,
		kMatTwoSided = 1u << 0,
		kMatAlphaTest = 1u << 1,
		kMatFoliage = 1u << 2,
		kMatEmissive = 1u << 3,
		kMatHasNormalMap = 1u << 4,
		kMatHasOrmMap = 1u << 5,
	};

	enum ClusterFlags : std::uint8_t
	{
		kClusterNone = 0u,
		kClusterTwoSided = 1u << 0,
		kClusterAlphaTest = 1u << 1,
		kClusterFoliage = 1u << 2,
		kClusterCastShadow = 1u << 3,
	};

	enum InstanceFlags : std::uint32_t
	{
		kInstNone = 0u,
		kInstFoliage = 1u << 0,
		kInstSkylinePriority = 1u << 1,
		kInstNoShadow = 1u << 2,
		kInstFromVwd = 1u << 3,
	};

	struct SnanSection
	{
		std::uint64_t fileOffset = 0;
		std::uint64_t compressedBytes = 0;
		std::uint64_t uncompressedBytes = 0;
	};
	static_assert(sizeof(SnanSection) == 24);

	// Binary file header for Data\F4SE\Plugins\CommonwealthShaders\NaniteCache\world_<FormID8>.snan
	struct SnanHeader
	{
		std::uint32_t magic = kSnanMagic;
		std::uint32_t version = kSnanVersion;
		std::uint32_t worldFormId = 0;
		std::uint32_t flags = 0;
		std::uint64_t contentHash = 0;
		char worldEdid[64]{};

		std::int16_t minCellX = 0;
		std::int16_t minCellY = 0;
		std::int16_t maxCellX = 0;
		std::int16_t maxCellY = 0;

		std::uint32_t meshCount = 0;
		std::uint32_t groupCount = 0;
		std::uint32_t clusterCount = 0;
		std::uint32_t vertexCount = 0;
		std::uint32_t triIndexByteCount = 0;
		std::uint32_t instanceCount = 0;
		std::uint32_t materialCount = 0;
		std::uint32_t pad0 = 0;

		std::uint16_t atlasSize = 256;       // square texel dim (e.g. 256x256)
		std::uint16_t atlasMipCount = 9;     // full mip chain down to 1x1
		std::uint16_t albedoSliceCount = 0;  // DXGI_FORMAT_BC7_UNORM_SRGB or BC1_UNORM_SRGB
		std::uint16_t normalSliceCount = 0;  // DXGI_FORMAT_BC5_UNORM
		std::uint32_t albedoDxgiFormat = 0;
		std::uint32_t normalDxgiFormat = 0;

		SnanSection secMeshes{};
		SnanSection secGroups{};
		SnanSection secClusters{};
		SnanSection secVertices{};
		SnanSection secTriIndices{};
		SnanSection secInstances{};
		SnanSection secMaterials{};
		SnanSection secAlbedoAtlas{};
		SnanSection secNormalAtlas{};
	};
	static_assert(sizeof(SnanHeader) == 360);

	// Per-unique-asset mesh DAG entry (16 bytes).
	struct alignas(16) SnanMesh
	{
		float localSphere[4]{};  // xyz = center, w = radius
		std::uint32_t firstGroup = 0;
		std::uint32_t groupCount = 0;
		std::uint32_t flags = 0;
		std::uint32_t pad0 = 0;
	};
	static_assert(sizeof(SnanMesh) == 32);

	// Monotonic LOD group inside a mesh DAG (32 bytes).
	// Cut condition on GPU: projected(clusterError) <= threshold && projected(parentError) > threshold.
	struct alignas(16) SnanClusterGroup
	{
		float boundSphere[4]{};     // mesh-monotonic enclosing sphere (guarantees watertight single LOD cut)
		float clusterError = 0.0f;  // max geometric error of clusters in this group (0 for finest level)
		float parentError = 1e30f;  // geometric error of parent coarser level (1e30f for coarsest root)
		std::uint32_t firstCluster = 0;
		std::uint32_t clusterCount = 0;
	};
	static_assert(sizeof(SnanClusterGroup) == 32);

	// 64-triangle meshlet cluster (32 bytes, mirrors GPU StructuredBuffer<SnanCluster>).
	struct alignas(16) SnanCluster
	{
		float boundSphere[4]{};              // tight cluster-local sphere
		std::uint32_t packedCone = 0;        // normal cone axis (snorm8x3) + cutoff (uint8; 255 = degenerate)
		std::uint32_t firstVertex = 0;       // base vertex index in SnanVertex[]
		std::uint32_t firstTriByte = 0;      // byte offset in ByteAddressBuffer TriIndices (3 uint8 local verts per tri)
		std::uint32_t triCountMatFlags = 0;  // [0..7]=triCount, [8..15]=ClusterFlags, [16..31]=materialId
	};
	static_assert(sizeof(SnanCluster) == 32);

	// Compact cluster-local quantized vertex (16 bytes, single Load4 on GPU).
	// Position is UNORM16x3 inside cluster's local boundSphere cube [center - r, center + r] (< 1 mm precision!).
	struct SnanVertex
	{
		std::uint32_t posXY = 0;          // low 16 = unorm16 X, high 16 = unorm16 Y
		std::uint32_t posZAndNormal = 0;  // low 16 = unorm16 Z, bits [16..23]=octX snorm8, bits [24..31]=octY snorm8
		std::uint32_t packedUV = 0;       // half2 (preserves tiling UVs > 1.0 for hardware WRAP!)
		std::uint32_t colorAndFlags = 0;  // RGBA8 linear vertex tint / AO
	};
	static_assert(sizeof(SnanVertex) == 16);

	// Distant PBR material record (32 bytes, GPU StructuredBuffer<SnanMaterial>).
	struct alignas(16) SnanMaterial
	{
		float baseColor[4]{ 0.5f, 0.5f, 0.5f, 0.5f };  // xyz = linear tint/fallback albedo, w = alphaTestRef
		float roughness = 0.75f;
		float metallic = 0.0f;
		float ao = 1.0f;
		float foliageSubsurface = 0.0f;
		std::uint16_t albedoSlice = kInvalidAtlasSlice;
		std::uint16_t normalSlice = kInvalidAtlasSlice;
		std::uint16_t flags = kMatNone;
		std::uint16_t pad0 = 0;
		float uvScale[2]{ 1.0f, 1.0f };
	};
	static_assert(sizeof(SnanMaterial) == 48);

	// Worldspace placement instance (64 bytes, GPU StructuredBuffer<SnanInstance>).
	struct alignas(16) SnanInstance
	{
		float row0[4]{ 1.0f, 0.0f, 0.0f, 0.0f };  // world affine row 0 (xyz = rotX, w = tx)
		float row1[4]{ 0.0f, 1.0f, 0.0f, 0.0f };  // world affine row 1 (xyz = rotY, w = ty)
		float row2[4]{ 0.0f, 0.0f, 1.0f, 0.0f };  // world affine row 2 (xyz = rotZ, w = tz)
		float worldSphere[4]{};                   // xyz = world center, w = world radius
		std::uint32_t meshId = 0;
		std::uint32_t cellPacked = 0;  // low 16 = cellX + 128, high 16 = cellY + 128
		float uniformScale = 1.0f;
		std::uint32_t flags = kInstNone;
	};
	static_assert(sizeof(SnanInstance) == 80);

	// =========================================================================
	// Phase G3b: Companion Distant GPU Grass Cache (world_<World8>_<Tag8>.sgrs)
	// =========================================================================
	inline constexpr std::uint32_t kSgrsMagic = 0x53524753u;  // 'SGRS'
	inline constexpr std::uint32_t kSgrsVersion = 2u;
	inline constexpr std::uint32_t kSgrsMaxSpecies = 128u;
	inline constexpr std::uint32_t kSgrsMaxSpeciesTris = 24u;
	inline constexpr std::uint32_t kSgrsTexelsPerCell = 8u;          // 512 FO4 units (~7.3 m) per baked world grass texel
	inline constexpr std::uint32_t kSgrsTerrainTexelsPerCell = 16u;  // 256 FO4 units (~3.66 m) per baked world terrain macro texel

	enum SgrsSpeciesFlags : std::uint32_t
	{
		kGrassFlagNone = 0u,
		kGrassFlagFitToSlope = 1u << 0,
		kGrassFlagUniformScale = 1u << 1,
		kGrassFlagVertexLighting = 1u << 2,
		kGrassFlagAlphaTest = 1u << 3,
	};

	struct SgrsHeader
	{
		std::uint32_t magic = kSgrsMagic;
		std::uint32_t version = kSgrsVersion;
		std::uint32_t worldFormId = 0;
		std::uint32_t flags = 0;
		std::uint64_t contentHash = 0;
		char worldEdid[64]{};

		std::int16_t minCellX = 0;
		std::int16_t minCellY = 0;
		std::int16_t maxCellX = 0;
		std::int16_t maxCellY = 0;
		std::uint32_t gridWidth = 0;   // (maxCellX - minCellX + 1) * kSgrsTexelsPerCell
		std::uint32_t gridHeight = 0;  // (maxCellY - minCellY + 1) * kSgrsTexelsPerCell
		float defaultWaterHeight = 0.0f;
		std::uint32_t pad0 = 0;

		std::uint32_t speciesCount = 0;
		std::uint32_t vertexCount = 0;
		std::uint32_t indexCount = 0;
		std::uint16_t atlasSize = 256;
		std::uint16_t atlasMipCount = 9;
		std::uint16_t albedoSliceCount = 0;
		std::uint16_t pad1 = 0;
		std::uint32_t albedoDxgiFormat = 0;  // DXGI_FORMAT_BC3_UNORM_SRGB
		std::uint16_t terrainWidth = 0;      // 16x16 per cell (multiples of 4 for BC3_UNORM_SRGB)
		std::uint16_t terrainHeight = 0;
		std::uint16_t terrainMipCount = 0;
		std::uint16_t terrainPad = 0;

		SnanSection secSpecies{};             // SgrsSpecies[speciesCount]
		SnanSection secVertices{};            // SgrsVertex[vertexCount]
		SnanSection secIndices{};             // uint32_t[indexCount]
		SnanSection secHeightMap{};           // float[gridWidth * gridHeight] (R32_FLOAT world Z)
		SnanSection secBiomeMap{};            // uint32_t[gridWidth * gridHeight] (RGBA8_UINT: sp0, sp1, dens0, dens1)
		SnanSection secTintSlopeMap{};        // uint32_t[gridWidth * gridHeight] (RGBA8_UNORM: vclr.rgb, normalZ)
		SnanSection secAlbedoAtlas{};         // BC3_UNORM_SRGB Texture2DArray (albedoSliceCount x atlasSize^2 full mips)
		SnanSection secTerrainMacroAlbedo{};  // BC3_UNORM_SRGB 2D (terrainWidth x terrainHeight full mips; RGB=LTEX*VCLR, A=roughness)
	};
	static_assert(sizeof(SgrsHeader) == 336);

	// GPU StructuredBuffer<SgrsSpecies> (64 bytes).
	struct alignas(16) SgrsSpecies
	{
		float baseColorAndAlphaRef[4]{ 0.20f, 0.25f, 0.10f, 0.45f };  // xyz = linear fallback albedo, w = alphaTestRef
		float sizeAndRange[4]{ 48.0f, 36.0f, 0.25f, 0.20f };          // x = widthU, y = heightU, z = heightRange, w = colorRange
		float slopeAndWater[4]{ 0.65f, 1.0f, 0.0f, 1.0f };            // x = minNormalZ (cos maxSlope), y = maxNormalZ (cos minSlope), z = distFromWater, w = wavePeriod
		std::uint32_t firstIndex = 0;
		std::uint32_t triCount = 0;
		std::uint32_t vertexOffset = 0;
		std::uint32_t sliceAndFlags = 0;  // low16 = albedoSlice, high16 = SgrsSpeciesFlags
	};
	static_assert(sizeof(SgrsSpecies) == 64);

	// GPU StructuredBuffer<SgrsVertex> (24 bytes).
	struct SgrsVertex
	{
		float pos[3]{};                  // local clump coordinates in FO4 units (grounded at Z = 0)
		std::uint32_t packedUV = 0;      // half2
		std::uint32_t normalAndTip = 0;  // [0..7]=octX snorm8, [8..15]=octY snorm8, [16..23]=tipWeight unorm8, [24..31]=ao unorm8
		std::uint32_t colorRgba = 0xFFFFFFFFu;
	};
	static_assert(sizeof(SgrsVertex) == 24);
}
