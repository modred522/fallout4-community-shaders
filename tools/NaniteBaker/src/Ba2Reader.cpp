#include "Ba2Reader.h"

#include "miniz.h"
#include "xxhash.h"

#ifndef NOMINMAX
#	define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#	define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <dxgiformat.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <fstream>
#include <iostream>
#include <set>

namespace cs::baker
{
	namespace
	{
		struct ArchiveHandle
		{
			HANDLE file = INVALID_HANDLE_VALUE;
			std::filesystem::path path;
			std::uint32_t version = 0;
			bool isDx10 = false;

			~ArchiveHandle()
			{
				if (file != INVALID_HANDLE_VALUE) {
					CloseHandle(file);
				}
			}

			ArchiveHandle() = default;
			ArchiveHandle(const ArchiveHandle&) = delete;
			ArchiveHandle& operator=(const ArchiveHandle&) = delete;
		};

		struct Dx10Chunk
		{
			std::uint64_t offset = 0;
			std::uint32_t packedSize = 0;
			std::uint32_t unpackedSize = 0;
			std::uint16_t startMip = 0;
			std::uint16_t endMip = 0;
		};

		struct FileEntry
		{
			bool isLoose = false;
			bool isDx10 = false;
			std::uint32_t archiveIndex = 0;
			std::filesystem::path loosePath;

			// GNRL fields
			std::uint64_t offset = 0;
			std::uint32_t packedSize = 0;
			std::uint32_t unpackedSize = 0;

			// DX10 fields
			std::uint16_t width = 0;
			std::uint16_t height = 0;
			std::uint8_t numMips = 0;
			std::uint8_t dxgiFormat = 0;
			std::uint8_t isCubemap = 0;
			std::uint32_t firstChunk = 0;
			std::uint16_t chunkCount = 0;
		};

		// Thread-safe positional read on Windows HANDLE using OVERLAPPED (no file-pointer races).
		bool ReadAtOffset(HANDLE a_file, std::uint64_t a_offset, void* a_dst, std::size_t a_size)
		{
			auto* out = static_cast<std::uint8_t*>(a_dst);
			std::size_t remaining = a_size;
			std::uint64_t curOffset = a_offset;
			while (remaining > 0) {
				const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, 16u * 1024u * 1024u));
				OVERLAPPED ov{};
				ov.Offset = static_cast<DWORD>(curOffset & 0xFFFFFFFFull);
				ov.OffsetHigh = static_cast<DWORD>(curOffset >> 32);
				DWORD bytesRead = 0;
				if (!::ReadFile(a_file, out, chunk, &bytesRead, &ov) || bytesRead == 0) {
					return false;
				}
				out += bytesRead;
				curOffset += bytesRead;
				remaining -= bytesRead;
			}
			return true;
		}

		bool InflateBuffer(const std::uint8_t* a_src, std::size_t a_srcSize, std::uint8_t* a_dst, std::size_t a_dstSize)
		{
			mz_ulong destLen = static_cast<mz_ulong>(a_dstSize);
			const int rc = mz_uncompress(a_dst, &destLen, a_src, static_cast<mz_ulong>(a_srcSize));
			return rc == MZ_OK && destLen == a_dstSize;
		}

		bool IsBlockCompressedFormat(std::uint32_t a_fmt)
		{
			switch (a_fmt) {
			case DXGI_FORMAT_BC1_TYPELESS:
			case DXGI_FORMAT_BC1_UNORM:
			case DXGI_FORMAT_BC1_UNORM_SRGB:
			case DXGI_FORMAT_BC2_TYPELESS:
			case DXGI_FORMAT_BC2_UNORM:
			case DXGI_FORMAT_BC2_UNORM_SRGB:
			case DXGI_FORMAT_BC3_TYPELESS:
			case DXGI_FORMAT_BC3_UNORM:
			case DXGI_FORMAT_BC3_UNORM_SRGB:
			case DXGI_FORMAT_BC4_TYPELESS:
			case DXGI_FORMAT_BC4_UNORM:
			case DXGI_FORMAT_BC4_SNORM:
			case DXGI_FORMAT_BC5_TYPELESS:
			case DXGI_FORMAT_BC5_UNORM:
			case DXGI_FORMAT_BC5_SNORM:
			case DXGI_FORMAT_BC6H_TYPELESS:
			case DXGI_FORMAT_BC6H_UF16:
			case DXGI_FORMAT_BC6H_SF16:
			case DXGI_FORMAT_BC7_TYPELESS:
			case DXGI_FORMAT_BC7_UNORM:
			case DXGI_FORMAT_BC7_UNORM_SRGB:
				return true;
			default:
				return false;
			}
		}

		std::uint32_t BytesPerBlockOrPixel(std::uint32_t a_fmt)
		{
			switch (a_fmt) {
			case DXGI_FORMAT_BC1_TYPELESS:
			case DXGI_FORMAT_BC1_UNORM:
			case DXGI_FORMAT_BC1_UNORM_SRGB:
			case DXGI_FORMAT_BC4_TYPELESS:
			case DXGI_FORMAT_BC4_UNORM:
			case DXGI_FORMAT_BC4_SNORM:
				return 8;
			case DXGI_FORMAT_BC2_TYPELESS:
			case DXGI_FORMAT_BC2_UNORM:
			case DXGI_FORMAT_BC2_UNORM_SRGB:
			case DXGI_FORMAT_BC3_TYPELESS:
			case DXGI_FORMAT_BC3_UNORM:
			case DXGI_FORMAT_BC3_UNORM_SRGB:
			case DXGI_FORMAT_BC5_TYPELESS:
			case DXGI_FORMAT_BC5_UNORM:
			case DXGI_FORMAT_BC5_SNORM:
			case DXGI_FORMAT_BC6H_TYPELESS:
			case DXGI_FORMAT_BC6H_UF16:
			case DXGI_FORMAT_BC6H_SF16:
			case DXGI_FORMAT_BC7_TYPELESS:
			case DXGI_FORMAT_BC7_UNORM:
			case DXGI_FORMAT_BC7_UNORM_SRGB:
				return 16;
			case DXGI_FORMAT_R8_UNORM:
			case DXGI_FORMAT_A8_UNORM:
				return 1;
			case DXGI_FORMAT_R8G8_UNORM:
			case DXGI_FORMAT_R16_FLOAT:
				return 2;
			default:
				return 4;
			}
		}

		// Writes a standard 148-byte DDS + DX10 header.
		void AppendDdsDx10Header(
			std::vector<std::uint8_t>& a_out,
			std::uint32_t a_width,
			std::uint32_t a_height,
			std::uint32_t a_mipCount,
			std::uint32_t a_dxgiFormat,
			bool a_isCubemap)
		{
			std::array<std::uint8_t, 148> hdr{};
			auto putU32 = [&](std::size_t a_off, std::uint32_t a_v) {
				std::memcpy(hdr.data() + a_off, &a_v, 4);
			};

			// Magic "DDS "
			std::memcpy(hdr.data() + 0, "DDS ", 4);
			putU32(4, 124u);  // dwSize
			const bool bc = IsBlockCompressedFormat(a_dxgiFormat);
			const std::uint32_t bpp = BytesPerBlockOrPixel(a_dxgiFormat);
			std::uint32_t flags = 0x1u | 0x2u | 0x4u | 0x1000u | 0x20000u;  // CAPS|HEIGHT|WIDTH|PIXELFORMAT|MIPMAPCOUNT
			flags |= bc ? 0x80000u : 0x8u;                                  // LINEARSIZE vs PITCH
			putU32(8, flags);
			putU32(12, a_height);
			putU32(16, a_width);
			if (bc) {
				const std::uint32_t bw = std::max(1u, (a_width + 3u) / 4u);
				const std::uint32_t bh = std::max(1u, (a_height + 3u) / 4u);
				putU32(20, bw * bh * bpp);
			} else {
				putU32(20, a_width * bpp);
			}
			putU32(24, 1u);  // dwDepth
			putU32(28, std::max(1u, a_mipCount));

			// DDS_PIXELFORMAT at offset 76 (32 bytes)
			putU32(76, 32u);
			putU32(80, 0x4u);  // DDPF_FOURCC
			std::memcpy(hdr.data() + 84, "DX10", 4);

			// dwCaps at offset 108
			std::uint32_t caps = 0x1000u;  // DDSCAPS_TEXTURE
			if (a_mipCount > 1 || a_isCubemap) {
				caps |= 0x8u | 0x400000u;  // COMPLEX | MIPMAP
			}
			putU32(108, caps);
			if (a_isCubemap) {
				putU32(112, 0xFE00u);  // DDSCAPS2_CUBEMAP | ALLFACES
			}

			// DDS_HEADER_DXT10 at offset 128 (20 bytes)
			putU32(128, a_dxgiFormat);
			putU32(132, 3u);  // D3D11_RESOURCE_DIMENSION_TEXTURE2D
			putU32(136, a_isCubemap ? 0x4u : 0u);
			putU32(140, 1u);  // arraySize
			putU32(144, 0u);  // miscFlags2

			a_out.insert(a_out.end(), hdr.begin(), hdr.end());
		}

		std::string ToLowerAscii(std::string_view a_s)
		{
			std::string out(a_s);
			for (char& c : out) {
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			}
			return out;
		}
	}

	struct VirtualFileSystem::Impl
	{
		std::filesystem::path dataDir;
		std::vector<std::filesystem::path> rootDirs;  // low-to-high priority: [dataDir, overlay0, ..., overlayN]
		std::vector<std::unique_ptr<ArchiveHandle>> archives;
		std::vector<Dx10Chunk> dx10Chunks;
		std::unordered_map<std::string, FileEntry> files;

		bool IndexBa2(const std::filesystem::path& a_path, std::string& a_error)
		{
			HANDLE h = ::CreateFileW(
				a_path.c_str(),
				GENERIC_READ,
				FILE_SHARE_READ | FILE_SHARE_WRITE,
				nullptr,
				OPEN_EXISTING,
				FILE_ATTRIBUTE_NORMAL,
				nullptr);
			if (h == INVALID_HANDLE_VALUE) {
				return false;
			}

			std::array<std::uint8_t, 24> hdr{};
			if (!ReadAtOffset(h, 0, hdr.data(), hdr.size())) {
				CloseHandle(h);
				return false;
			}
			if (std::memcmp(hdr.data(), "BTDX", 4) != 0) {
				CloseHandle(h);
				return false;
			}

			std::uint32_t version = 0;
			std::uint32_t numFiles = 0;
			std::uint64_t nameTableOffset = 0;
			std::memcpy(&version, hdr.data() + 4, 4);
			std::memcpy(&numFiles, hdr.data() + 12, 4);
			std::memcpy(&nameTableOffset, hdr.data() + 16, 8);

			const bool isGnrl = std::memcmp(hdr.data() + 8, "GNRL", 4) == 0;
			const bool isDx10 = std::memcmp(hdr.data() + 8, "DX10", 4) == 0;
			if ((!isGnrl && !isDx10) || (version != 1u && version != 7u && version != 8u)) {
				CloseHandle(h);
				return false;
			}
			if (numFiles == 0 || nameTableOffset == 0) {
				CloseHandle(h);
				return true;
			}

			LARGE_INTEGER fileSizeLi{};
			if (!::GetFileSizeEx(h, &fileSizeLi)) {
				CloseHandle(h);
				return false;
			}
			const std::uint64_t fileSize = static_cast<std::uint64_t>(fileSizeLi.QuadPart);
			if (nameTableOffset >= fileSize) {
				CloseHandle(h);
				a_error = "Invalid BA2 name table offset in " + a_path.string();
				return false;
			}

			// Read the entire name table in a single I/O call.
			const std::size_t nameBytes = static_cast<std::size_t>(fileSize - nameTableOffset);
			std::vector<std::uint8_t> nameBuf(nameBytes);
			if (!ReadAtOffset(h, nameTableOffset, nameBuf.data(), nameBytes)) {
				CloseHandle(h);
				return false;
			}

			std::vector<std::string> names;
			names.reserve(numFiles);
			std::size_t np = 0;
			for (std::uint32_t i = 0; i < numFiles; ++i) {
				if (np + 2 > nameBuf.size()) {
					CloseHandle(h);
					return false;
				}
				std::uint16_t len = 0;
				std::memcpy(&len, nameBuf.data() + np, 2);
				np += 2;
				if (np + len > nameBuf.size()) {
					CloseHandle(h);
					return false;
				}
				std::string_view rawName(reinterpret_cast<const char*>(nameBuf.data() + np), len);
				np += len;
				names.push_back(NormalizeAssetPath(rawName));
			}

			auto arch = std::make_unique<ArchiveHandle>();
			arch->file = h;
			arch->path = a_path;
			arch->version = version;
			arch->isDx10 = isDx10;
			const std::uint32_t archIdx = static_cast<std::uint32_t>(archives.size());
			archives.push_back(std::move(arch));

			if (isGnrl) {
				const std::size_t tableBytes = static_cast<std::size_t>(numFiles) * 36u;
				std::vector<std::uint8_t> table(tableBytes);
				if (!ReadAtOffset(h, 24, table.data(), tableBytes)) {
					return false;
				}
				for (std::uint32_t i = 0; i < numFiles; ++i) {
					const std::uint8_t* e = table.data() + static_cast<std::size_t>(i) * 36u;
					FileEntry fe{};
					fe.isLoose = false;
					fe.isDx10 = false;
					fe.archiveIndex = archIdx;
					std::memcpy(&fe.offset, e + 16, 8);
					std::memcpy(&fe.packedSize, e + 24, 4);
					std::memcpy(&fe.unpackedSize, e + 28, 4);
					files[names[i]] = std::move(fe);
				}
			} else {
				// DX10 entry table sits between offset 24 and the first chunk data offset;
				// read conservatively in buffered chunks (each entry is 24 + numChunks*24 bytes).
				// Peak size of a DX10 entry table is typically < 1.5 MiB.
				std::uint64_t pos = 24;
				std::array<std::uint8_t, 24> entryHdr{};
				std::vector<std::uint8_t> chunkBuf;
				for (std::uint32_t i = 0; i < numFiles; ++i) {
					if (!ReadAtOffset(h, pos, entryHdr.data(), 24)) {
						return false;
					}
					pos += 24;
					const std::uint8_t numChunks = entryHdr[13];
					std::uint16_t chunkHdrSize = 0;
					std::uint16_t height = 0;
					std::uint16_t width = 0;
					std::memcpy(&chunkHdrSize, entryHdr.data() + 14, 2);
					std::memcpy(&height, entryHdr.data() + 16, 2);
					std::memcpy(&width, entryHdr.data() + 18, 2);
					const std::uint8_t numMips = entryHdr[20];
					const std::uint8_t dxgiFormat = entryHdr[21];
					const std::uint8_t isCubemap = entryHdr[22];

					const std::size_t stride = chunkHdrSize >= 24 ? chunkHdrSize : 24u;
					const std::size_t chunksBytes = static_cast<std::size_t>(numChunks) * stride;
					chunkBuf.resize(chunksBytes);
					if (chunksBytes > 0 && !ReadAtOffset(h, pos, chunkBuf.data(), chunksBytes)) {
						return false;
					}
					pos += chunksBytes;

					FileEntry fe{};
					fe.isLoose = false;
					fe.isDx10 = true;
					fe.archiveIndex = archIdx;
					fe.width = width;
					fe.height = height;
					fe.numMips = numMips;
					fe.dxgiFormat = dxgiFormat;
					fe.isCubemap = isCubemap;
					fe.firstChunk = static_cast<std::uint32_t>(dx10Chunks.size());
					fe.chunkCount = numChunks;

					for (std::uint8_t c = 0; c < numChunks; ++c) {
						const std::uint8_t* ce = chunkBuf.data() + static_cast<std::size_t>(c) * stride;
						Dx10Chunk ch{};
						std::memcpy(&ch.offset, ce + 0, 8);
						std::memcpy(&ch.packedSize, ce + 8, 4);
						std::memcpy(&ch.unpackedSize, ce + 12, 4);
						std::memcpy(&ch.startMip, ce + 16, 2);
						std::memcpy(&ch.endMip, ce + 18, 2);
						dx10Chunks.push_back(ch);
					}
					files[names[i]] = std::move(fe);
				}
			}
			return true;
		}
	};

	VirtualFileSystem::VirtualFileSystem() : _impl(std::make_unique<Impl>()) {}
	VirtualFileSystem::~VirtualFileSystem() = default;

	std::string VirtualFileSystem::NormalizeAssetPath(std::string_view a_raw, std::string_view a_defaultRoot)
	{
		std::string s;
		s.reserve(a_raw.size() + a_defaultRoot.size() + 2);
		for (char c : a_raw) {
			if (c == '\0') {
				break;
			}
			if (c == '/') {
				s.push_back('\\');
			} else {
				s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
			}
		}
		// Trim leading/trailing whitespace and leading slashes.
		while (!s.empty() && (s.front() == ' ' || s.front() == '\\' || s.front() == '.')) {
			if (s.front() == '.' && s.size() >= 2 && s[1] == '\\') {
				s.erase(0, 2);
			} else if (s.front() == '\\' || s.front() == ' ') {
				s.erase(0, 1);
			} else {
				break;
			}
		}
		while (!s.empty() && (s.back() == ' ' || s.back() == '\r' || s.back() == '\n')) {
			s.pop_back();
		}
		// Strip embedded absolute paths like "c:\projects\fallout4\build\pc\data\materials\..."
		if (const auto pos = s.rfind("\\data\\"); pos != std::string::npos) {
			s.erase(0, pos + 6);
		} else if (s.rfind("data\\", 0) == 0) {
			s.erase(0, 5);
		} else {
			for (std::string_view anchor : { "\\meshes\\", "\\materials\\", "\\textures\\" }) {
				if (const auto anchorPos = s.rfind(anchor); anchorPos != std::string::npos) {
					s.erase(0, anchorPos + 1);
					break;
				}
			}
		}
		if (!a_defaultRoot.empty() && !s.empty()) {
			const std::string rootLower = ToLowerAscii(a_defaultRoot) + "\\";
			if (s.rfind(rootLower, 0) != 0 &&
				s.rfind("meshes\\", 0) != 0 &&
				s.rfind("materials\\", 0) != 0 &&
				s.rfind("textures\\", 0) != 0) {
				s = rootLower + s;
			}
		}
		return s;
	}

	bool VirtualFileSystem::Mount(
		const std::filesystem::path& a_dataDir,
		const std::vector<std::string>& a_activePlugins,
		std::string& a_error,
		const std::vector<std::filesystem::path>& a_overlayDirs)
	{
		_impl->dataDir = a_dataDir;
		_impl->rootDirs.clear();
		_impl->archives.clear();
		_impl->dx10Chunks.clear();
		_impl->files.clear();

		if (!std::filesystem::is_directory(a_dataDir)) {
			a_error = "Data directory not found: " + a_dataDir.string();
			return false;
		}

		std::error_code ec;
		_impl->rootDirs.push_back(a_dataDir);
		for (const auto& ov : a_overlayDirs) {
			if (!ov.empty() && std::filesystem::is_directory(ov, ec)) {
				_impl->rootDirs.push_back(ov);
			}
		}

		// Build ordered BA2 list: core Fallout4 BA2s first, then per-plugin BA2s in load order across rootDirs.
		std::vector<std::filesystem::path> orderedBa2s;
		std::set<std::string> seenLower;
		auto tryAddBa2 = [&](const std::filesystem::path& a_p) {
			if (!std::filesystem::is_regular_file(a_p, ec)) {
				return;
			}
			const std::string key = ToLowerAscii(a_p.filename().string());
			if (seenLower.insert(key).second) {
				orderedBa2s.push_back(a_p);
			}
		};

		// Official base archives
		static constexpr std::array<const char*, 12> kCoreArchives = {
			"Fallout4 - Meshes.ba2",
			"Fallout4 - MeshesExtra.ba2",
			"Fallout4 - Materials.ba2",
			"Fallout4 - Textures1.ba2",
			"Fallout4 - Textures2.ba2",
			"Fallout4 - Textures3.ba2",
			"Fallout4 - Textures4.ba2",
			"Fallout4 - Textures5.ba2",
			"Fallout4 - Textures6.ba2",
			"Fallout4 - Textures7.ba2",
			"Fallout4 - Textures8.ba2",
			"Fallout4 - Textures9.ba2",
		};
		for (const char* name : kCoreArchives) {
			// Highest-priority root holding this archive wins (e.g. texture/mesh replacer BA2).
			for (auto it = _impl->rootDirs.rbegin(); it != _impl->rootDirs.rend(); ++it) {
				if (std::filesystem::is_regular_file(*it / name, ec)) {
					tryAddBa2(*it / name);
					break;
				}
			}
		}

		// Scan all BA2s across rootDirs (high-to-low so higher-priority mod BA2s shadow same-named lower ones).
		std::unordered_map<std::string, std::filesystem::path> ba2ByLowerName;
		for (const auto& root : _impl->rootDirs) {
			for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
				if (entry.is_regular_file(ec)) {
					const auto ext = ToLowerAscii(entry.path().extension().string());
					if (ext == ".ba2") {
						ba2ByLowerName[ToLowerAscii(entry.path().filename().string())] = entry.path();
					}
				}
			}
		}
		std::vector<std::pair<std::string, std::filesystem::path>> allBa2s(ba2ByLowerName.begin(), ba2ByLowerName.end());
		std::sort(allBa2s.begin(), allBa2s.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

		for (const auto& plugin : a_activePlugins) {
			const std::string stemLower = ToLowerAscii(std::filesystem::path(plugin).stem().string());
			if (stemLower.empty()) {
				continue;
			}
			const std::string prefix = stemLower + " - ";
			for (const auto& [fn, ba2] : allBa2s) {
				if (fn.rfind(prefix, 0) == 0) {
					// Skip voice/sound/interface/video archives to save index time.
					if (fn.find("voices") != std::string::npos ||
						fn.find("sounds") != std::string::npos ||
						fn.find("startup") != std::string::npos ||
						fn.find("animations") != std::string::npos ||
						fn.find("interface") != std::string::npos) {
						continue;
					}
					tryAddBa2(ba2);
				}
			}
		}

		for (const auto& ba2 : orderedBa2s) {
			std::string err;
			if (!_impl->IndexBa2(ba2, err)) {
				std::cerr << "[NaniteBaker] Warning: skipped BA2 " << ba2.filename().string() << ": " << err << "\n";
			}
		}

		// Index loose files low-to-high across rootDirs under Meshes/, Materials/, Textures/, PBRMaterials/ (always override BA2s!).
		for (const auto& root : _impl->rootDirs) {
			for (const char* sub : { "Meshes", "Materials", "Textures", "PBRMaterials" }) {
				const auto dir = root / sub;
				if (!std::filesystem::is_directory(dir, ec)) {
					continue;
				}
				for (const auto& entry : std::filesystem::recursive_directory_iterator(
						 dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
					if (!entry.is_regular_file(ec)) {
						continue;
					}
					const auto rel = std::filesystem::relative(entry.path(), root, ec);
					if (ec) {
						continue;
					}
					FileEntry fe{};
					fe.isLoose = true;
					fe.loosePath = entry.path();
					_impl->files[NormalizeAssetPath(rel.string())] = std::move(fe);
				}
			}
		}

		return true;
	}

	std::filesystem::path VirtualFileSystem::ResolvePluginPath(std::string_view a_pluginName) const
	{
		std::error_code ec;
		for (auto it = _impl->rootDirs.rbegin(); it != _impl->rootDirs.rend(); ++it) {
			const auto p = *it / a_pluginName;
			if (std::filesystem::is_regular_file(p, ec)) {
				return p;
			}
		}
		return _impl->dataDir / a_pluginName;
	}

	bool VirtualFileSystem::Exists(std::string_view a_relPath) const
	{
		const std::string key = NormalizeAssetPath(a_relPath);
		return _impl->files.find(key) != _impl->files.end();
	}

	bool VirtualFileSystem::ReadFile(std::string_view a_relPath, std::vector<std::uint8_t>& a_out) const
	{
		a_out.clear();
		const std::string key = NormalizeAssetPath(a_relPath);
		const auto it = _impl->files.find(key);
		if (it == _impl->files.end()) {
			return false;
		}
		const FileEntry& fe = it->second;
		if (fe.isLoose) {
			std::ifstream ifs(fe.loosePath, std::ios::binary | std::ios::ate);
			if (!ifs) {
				return false;
			}
			const auto sz = ifs.tellg();
			if (sz <= 0) {
				return false;
			}
			a_out.resize(static_cast<std::size_t>(sz));
			ifs.seekg(0, std::ios::beg);
			return static_cast<bool>(ifs.read(reinterpret_cast<char*>(a_out.data()), sz));
		}

		if (fe.isDx10) {
			DecodedTextureMipChain chain;
			if (!ReadTextureDDS(key, 16384u, chain)) {
				return false;
			}
			a_out = std::move(chain.ddsBytes);
			return !a_out.empty();
		}

		HANDLE h = _impl->archives[fe.archiveIndex]->file;
		if (fe.packedSize > 0) {
			std::vector<std::uint8_t> packed(fe.packedSize);
			if (!ReadAtOffset(h, fe.offset, packed.data(), packed.size())) {
				return false;
			}
			a_out.resize(fe.unpackedSize);
			return InflateBuffer(packed.data(), packed.size(), a_out.data(), a_out.size());
		}
		a_out.resize(fe.unpackedSize);
		return ReadAtOffset(h, fe.offset, a_out.data(), a_out.size());
	}

	bool VirtualFileSystem::ReadTextureDDS(
		std::string_view a_relPath,
		std::uint32_t a_maxDim,
		DecodedTextureMipChain& a_out) const
	{
		a_out = {};
		const std::string key = NormalizeAssetPath(a_relPath, "textures");
		const auto it = _impl->files.find(key);
		if (it == _impl->files.end()) {
			return false;
		}
		const FileEntry& fe = it->second;
		if (fe.isLoose || !fe.isDx10) {
			return ReadFile(key, a_out.ddsBytes);
		}
		if (fe.width == 0 || fe.height == 0 || fe.chunkCount == 0 || fe.isCubemap != 0) {
			return false;
		}

		// Pick the first chunk whose startMip gives dimensions <= a_maxDim (or fallback to the last chunk).
		std::uint16_t startChunk = 0;
		for (std::uint16_t c = 0; c < fe.chunkCount; ++c) {
			const Dx10Chunk& ch = _impl->dx10Chunks[fe.firstChunk + c];
			const std::uint32_t mw = std::max(1u, static_cast<std::uint32_t>(fe.width) >> ch.startMip);
			const std::uint32_t mh = std::max(1u, static_cast<std::uint32_t>(fe.height) >> ch.startMip);
			startChunk = c;
			if (mw <= a_maxDim && mh <= a_maxDim) {
				break;
			}
		}

		const std::uint16_t firstMip = _impl->dx10Chunks[fe.firstChunk + startChunk].startMip;
		const std::uint32_t outW = std::max(1u, static_cast<std::uint32_t>(fe.width) >> firstMip);
		const std::uint32_t outH = std::max(1u, static_cast<std::uint32_t>(fe.height) >> firstMip);
		const std::uint32_t outMips = (fe.numMips > firstMip) ? static_cast<std::uint32_t>(fe.numMips - firstMip) : 1u;

		std::size_t totalPayload = 0;
		for (std::uint16_t c = startChunk; c < fe.chunkCount; ++c) {
			totalPayload += _impl->dx10Chunks[fe.firstChunk + c].unpackedSize;
		}
		if (totalPayload == 0) {
			return false;
		}

		a_out.width = outW;
		a_out.height = outH;
		a_out.mipCount = outMips;
		a_out.dxgiFormat = fe.dxgiFormat;
		a_out.ddsBytes.reserve(148u + totalPayload);
		AppendDdsDx10Header(a_out.ddsBytes, outW, outH, outMips, fe.dxgiFormat, false);

		HANDLE h = _impl->archives[fe.archiveIndex]->file;
		std::vector<std::uint8_t> packed;
		for (std::uint16_t c = startChunk; c < fe.chunkCount; ++c) {
			const Dx10Chunk& ch = _impl->dx10Chunks[fe.firstChunk + c];
			const std::size_t dstOff = a_out.ddsBytes.size();
			a_out.ddsBytes.resize(dstOff + ch.unpackedSize);
			if (ch.packedSize > 0) {
				packed.resize(ch.packedSize);
				if (!ReadAtOffset(h, ch.offset, packed.data(), packed.size())) {
					return false;
				}
				if (!InflateBuffer(packed.data(), packed.size(), a_out.ddsBytes.data() + dstOff, ch.unpackedSize)) {
					return false;
				}
			} else {
				if (!ReadAtOffset(h, ch.offset, a_out.ddsBytes.data() + dstOff, ch.unpackedSize)) {
					return false;
				}
			}
		}
		return true;
	}

	std::uint64_t VirtualFileSystem::ComputeContentHash(
		const std::vector<std::string>& a_activePlugins,
		std::uint32_t a_worldFormId) const
	{
		XXH64_state_t* st = XXH64_createState();
		XXH64_reset(st, 0x464F344E414E4954ull);
		XXH64_update(st, &a_worldFormId, sizeof(a_worldFormId));

		std::error_code ec;
		for (const auto& plug : a_activePlugins) {
			const std::string lower = ToLowerAscii(plug);
			XXH64_update(st, lower.data(), lower.size());
			const auto p = ResolvePluginPath(plug);
			if (std::filesystem::is_regular_file(p, ec)) {
				const auto sz = std::filesystem::file_size(p, ec);
				const auto mt = std::filesystem::last_write_time(p, ec).time_since_epoch().count();
				XXH64_update(st, &sz, sizeof(sz));
				XXH64_update(st, &mt, sizeof(mt));
			}
		}

		for (const auto& arch : _impl->archives) {
			const std::string lower = ToLowerAscii(arch->path.filename().string());
			XXH64_update(st, lower.data(), lower.size());
			const auto sz = std::filesystem::file_size(arch->path, ec);
			const auto mt = std::filesystem::last_write_time(arch->path, ec).time_since_epoch().count();
			XXH64_update(st, &sz, sizeof(sz));
			XXH64_update(st, &mt, sizeof(mt));
		}

		// Hash loose override count + deterministic sorted loose paths & mtimes.
		std::vector<std::pair<std::string, std::filesystem::path>> loose;
		for (const auto& [k, fe] : _impl->files) {
			if (fe.isLoose) {
				loose.emplace_back(k, fe.loosePath);
			}
		}
		std::sort(loose.begin(), loose.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
		for (const auto& [k, lp] : loose) {
			XXH64_update(st, k.data(), k.size());
			const auto sz = std::filesystem::file_size(lp, ec);
			const auto mt = std::filesystem::last_write_time(lp, ec).time_since_epoch().count();
			XXH64_update(st, &sz, sizeof(sz));
			XXH64_update(st, &mt, sizeof(mt));
		}

		const std::uint64_t digest = XXH64_digest(st);
		XXH64_freeState(st);
		return digest;
	}

	std::size_t VirtualFileSystem::MountedArchiveCount() const noexcept { return _impl->archives.size(); }
	std::size_t VirtualFileSystem::IndexedFileCount() const noexcept { return _impl->files.size(); }
}
