#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace cs::baker
{
	struct DecodedTextureMipChain
	{
		std::uint32_t width = 0;
		std::uint32_t height = 0;
		std::uint32_t mipCount = 0;
		std::uint32_t dxgiFormat = 0;
		// Full valid DDS file bytes (including DX10 header) suitable for DirectXTex::LoadFromDDSMemory.
		std::vector<std::uint8_t> ddsBytes;
	};

	// Thread-safe Fallout 4 virtual file system supporting loose files + GNRL/DX10 BA2 archives (OG ver=1, AE ver=7/8).
	class VirtualFileSystem
	{
	public:
		VirtualFileSystem();
		~VirtualFileSystem();

		VirtualFileSystem(const VirtualFileSystem&) = delete;
		VirtualFileSystem& operator=(const VirtualFileSystem&) = delete;

		// Mounts loose directory + BA2 archives in active load-order priority (later overrides earlier; loose wins all).
		// Optional a_overlayDirs are stacked low-to-high on top of a_dataDir (matching MO2 USVFS mod priority).
		bool Mount(
			const std::filesystem::path& a_dataDir,
			const std::vector<std::string>& a_activePlugins,
			std::string& a_error,
			const std::vector<std::filesystem::path>& a_overlayDirs = {});

		// Resolves a plugin file (.esm/.esp/.esl) across dataDir + overlayDirs (highest-priority match wins).
		[[nodiscard]] std::filesystem::path ResolvePluginPath(std::string_view a_pluginName) const;

		// Normalizes a Bethesda asset path (strips drive/Data/ prefix, lowercases, uses backslash).
		[[nodiscard]] static std::string NormalizeAssetPath(std::string_view a_raw, std::string_view a_defaultRoot = {});

		[[nodiscard]] bool Exists(std::string_view a_relPath) const;

		// Thread-safe full file read (loose file or GNRL BA2; also reconstructs full DDS from DX10 BA2).
		[[nodiscard]] bool ReadFile(std::string_view a_relPath, std::vector<std::uint8_t>& a_out) const;

		// Thread-safe fast texture read: for DX10 BA2 textures, skips reading/decompressing mips larger than a_maxDim!
		[[nodiscard]] bool ReadTextureDDS(
			std::string_view a_relPath,
			std::uint32_t a_maxDim,
			DecodedTextureMipChain& a_out) const;

		// Computes deterministic XXH64 fingerprint of active plugins, BA2 headers, and loose PBR/mesh overrides.
		[[nodiscard]] std::uint64_t ComputeContentHash(
			const std::vector<std::string>& a_activePlugins,
			std::uint32_t a_worldFormId) const;

		[[nodiscard]] std::size_t MountedArchiveCount() const noexcept;
		[[nodiscard]] std::size_t IndexedFileCount() const noexcept;

	private:
		struct Impl;
		std::unique_ptr<Impl> _impl;
	};
}
