#include "Compat/PluginScan.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <system_error>

#include <Windows.h>

#include "F4SE/Interfaces.h"

namespace cs::compat
{
	namespace
	{
		const std::uint8_t* Bounded(const std::uint8_t* a_base, std::size_t a_imageSize, std::uint64_t a_rva, std::uint64_t a_size)
		{
			return a_rva <= a_imageSize && a_size <= a_imageSize - a_rva ? a_base + a_rva : nullptr;
		}

		struct ExportInfo
		{
			const F4SE::PluginVersionData* versionData = nullptr;
			bool hasLegacyQuery = false;
		};

		ExportInfo InspectExports(const std::uint8_t* a_base)
		{
			ExportInfo result{};
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(a_base);
			if (dos->e_magic != IMAGE_DOS_SIGNATURE)
				return result;
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(a_base + dos->e_lfanew);
			if (nt->Signature != IMAGE_NT_SIGNATURE ||
				nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
				nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
				return result;

			const std::size_t imageSize = nt->OptionalHeader.SizeOfImage;
			const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
			const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(
				Bounded(a_base, imageSize, dir.VirtualAddress, sizeof(IMAGE_EXPORT_DIRECTORY)));
			if (!dir.Size || !exports)
				return result;

			const auto* names = reinterpret_cast<const std::uint32_t*>(
				Bounded(a_base, imageSize, exports->AddressOfNames, std::uint64_t{ exports->NumberOfNames } * sizeof(std::uint32_t)));
			const auto* ordinals = reinterpret_cast<const std::uint16_t*>(
				Bounded(a_base, imageSize, exports->AddressOfNameOrdinals, std::uint64_t{ exports->NumberOfNames } * sizeof(std::uint16_t)));
			const auto* functions = reinterpret_cast<const std::uint32_t*>(
				Bounded(a_base, imageSize, exports->AddressOfFunctions, std::uint64_t{ exports->NumberOfFunctions } * sizeof(std::uint32_t)));
			if (!names || !ordinals || !functions)
				return result;

			constexpr std::string_view kVersionExport = "F4SEPlugin_Version";
			constexpr std::string_view kQueryExport = "F4SEPlugin_Query";
			constexpr std::string_view kLoadExport = "F4SEPlugin_Load";
			auto matchesExport = [&](std::uint32_t a_rva, std::string_view a_expected) {
				if (a_rva >= imageSize)
					return false;
				const auto* name = reinterpret_cast<const char*>(a_base + a_rva);
				const auto room = std::min<std::size_t>(imageSize - a_rva, a_expected.size() + 1);
				return room > a_expected.size() && std::strncmp(name, a_expected.data(), room) == 0;
			};

			for (std::uint32_t i = 0; i < exports->NumberOfNames; ++i) {
				if (matchesExport(names[i], kVersionExport)) {
					if (ordinals[i] < exports->NumberOfFunctions) {
						result.versionData = reinterpret_cast<const F4SE::PluginVersionData*>(
							Bounded(a_base, imageSize, functions[ordinals[i]], sizeof(F4SE::PluginVersionData)));
					}
				} else if (matchesExport(names[i], kQueryExport) || matchesExport(names[i], kLoadExport)) {
					result.hasLegacyQuery = true;
				}
			}
			return result;
		}

		bool Read(const std::filesystem::path& a_file, ScannedPlugin& a_out)
		{
			// Image-resource mapping never runs DllMain or resolves imports.
			const auto handle = ::LoadLibraryExW(a_file.c_str(), nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE);
			if (!handle)
				return false;
			// The low bits of an image-resource handle are flags, not address.
			const auto* base = reinterpret_cast<const std::uint8_t*>(reinterpret_cast<std::uintptr_t>(handle) & ~std::uintptr_t{ 3 });
			bool found = false;
			const auto inspected = InspectExports(base);
			if (inspected.versionData && inspected.versionData->dataVersion == F4SE::PluginVersionData::kVersion) {
				const auto* end = static_cast<const char*>(
					std::memchr(inspected.versionData->pluginName, '\0', sizeof(inspected.versionData->pluginName)));
				if (end && end != inspected.versionData->pluginName) {
					a_out.name.assign(inspected.versionData->pluginName, end);
					a_out.version = inspected.versionData->GetPluginVersion();
					a_out.file = a_file;
					a_out.legacyQueryOnly = false;
					found = true;
				}
			} else if (inspected.hasLegacyQuery) {
				// OG 1.10.163 plugins export F4SEPlugin_Query without F4SEPlugin_Version.
				a_out.name = a_file.stem().string();
				a_out.version = REL::Version{};
				a_out.file = a_file;
				a_out.legacyQueryOnly = true;
				found = !a_out.name.empty();
			}
			::FreeLibrary(handle);
			return found;
		}
	}

	std::vector<ScannedPlugin> ScanF4SEPlugins(const std::filesystem::path& a_directory)
	{
		std::vector<ScannedPlugin> plugins;
		std::error_code ec;
		for (std::filesystem::directory_iterator it(a_directory, ec), end; !ec && it != end; it.increment(ec)) {
			if (!it->is_regular_file(ec) || _wcsicmp(it->path().extension().c_str(), L".dll") != 0)
				continue;
			ScannedPlugin plugin;
			if (Read(it->path(), plugin))
				plugins.push_back(std::move(plugin));
		}
		return plugins;
	}
}
