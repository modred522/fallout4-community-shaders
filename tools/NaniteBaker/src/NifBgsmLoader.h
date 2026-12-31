#pragma once

#include "Ba2Reader.h"
#include "EsmReader.h"

#include <cstdint>
#include <string>
#include <vector>

namespace cs::baker
{
	struct ResolvedMaterialDesc
	{
		std::string key;  // canonical dedup key
		std::string diffuseTex;
		std::string normalTex;
		std::string ormTex;
		std::string greyscaleTex;
		float uvScale[2]{ 1.0f, 1.0f };
		float uvOffset[2]{ 0.0f, 0.0f };
		float baseTint[3]{ 1.0f, 1.0f, 1.0f };
		float roughness = 0.78f;
		float metallic = 0.0f;
		float ao = 1.0f;
		float alphaTestRef = 0.5f;
		float foliageSubsurface = 0.0f;
		float grayscaleToPaletteScale = 0.5f;
		bool grayscaleToPaletteColor = false;
		bool twoSided = false;
		bool alphaTest = false;
		bool isFoliage = false;
		bool isEmissive = false;
		bool castShadow = true;
	};

	struct MeshVertex
	{
		float pos[3]{};
		float normal[3]{ 0.0f, 0.0f, 1.0f };
		float uv[2]{};
		std::uint8_t color[4]{ 255, 255, 255, 255 };
	};

	struct LoadedSubMesh
	{
		ResolvedMaterialDesc material;
		std::vector<MeshVertex> vertices;
		std::vector<std::uint32_t> indices;
		float surfaceArea = 0.0f;
	};

	struct LoadedNifMesh
	{
		std::vector<LoadedSubMesh> subMeshes;
		float boundCenter[3]{};
		float boundRadius = 0.0f;
	};

	// Loads a FO4 NIF (ver 20.2.0.7, bs 130/155) from the VFS, transforming all visible static TriShapes
	// into root NIF space and resolving BGSM + MaterialSwap + Data\PBRMaterials\*.json properties.
	bool LoadFo4NifMesh(
		const VirtualFileSystem& a_vfs,
		const std::string& a_nifPath,
		const MaterialSwapTable* a_mswp,
		bool a_hintFoliage,
		LoadedNifMesh& a_out,
		float a_colorRemapIndex = -1.0f);
}
