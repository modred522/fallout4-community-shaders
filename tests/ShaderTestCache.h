#pragma once

#ifndef NOMINMAX
#	define NOMINMAX
#endif
#include <Windows.h>

#include "Utils/ShaderCache/RevalidationContext.h"
#include "Utils/ShaderCache/ShaderCache.h"
#include "Utils/ShaderCache/SourceCompile.h"
#include "Utils/ShaderCompile.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// Test compiles use the runtime shader cache when this names a directory.
namespace cs::shader_test
{
	inline std::optional<std::filesystem::path> EnvironmentPath(const wchar_t* a_name)
	{
		std::wstring value(MAX_PATH, L'\0');
		const auto length = GetEnvironmentVariableW(a_name, value.data(), static_cast<DWORD>(value.size()));
		if (length > value.size()) {
			value.resize(length);
			GetEnvironmentVariableW(a_name, value.data(), static_cast<DWORD>(value.size()));
		}
		value.resize(length < value.size() ? length : value.size() - 1);
		return value.empty() ? std::optional<std::filesystem::path>{} : std::optional(std::filesystem::path(value));
	}

	inline std::optional<std::filesystem::path> CacheRoot()
	{
		static const auto root = EnvironmentPath(L"FO4CS_SHADER_TEST_CACHE");
		return root;
	}

	// When FO4CS_SHADER_TEST_DIGESTS names a folder, the shader tests write one line per variant there with the digest
	// of its code, so a refactor can be shown to compile to the same code: diff two runs' files.
	inline std::optional<std::filesystem::path> DigestRoot()
	{
		static const auto root = EnvironmentPath(L"FO4CS_SHADER_TEST_DIGESTS");
		return root;
	}

	// To see why two runs' digests differ: FO4CS_SHADER_TEST_ONLY limits the stock corpus to the listed rows
	// ("<target>:<descriptor>", comma-separated, as the digest files print them) and FO4CS_SHADER_TEST_DISASM names a
	// folder for their disassembly; the runtime shaders write every variant's there.
	inline std::optional<std::filesystem::path> DisassemblyRoot()
	{
		static const auto root = EnvironmentPath(L"FO4CS_SHADER_TEST_DISASM");
		return root;
	}

	inline std::string OnlyRows()
	{
		static const auto rows = [] {
			const auto value = EnvironmentPath(L"FO4CS_SHADER_TEST_ONLY");
			return value ? "," + value->string() + "," : std::string{};
		}();
		return rows;
	}

	inline void WriteDisassembly(const std::filesystem::path& a_file, const void* a_bytecode, std::size_t a_size)
	{
		Microsoft::WRL::ComPtr<ID3DBlob> text;
		if (FAILED(D3DDisassemble(a_bytecode, a_size, 0, nullptr, &text)))
			return;
		std::filesystem::create_directories(a_file.parent_path());
		if (std::FILE* file = nullptr; _wfopen_s(&file, a_file.c_str(), L"wb") == 0 && file) {
			std::fwrite(text->GetBufferPointer(), 1, text->GetBufferSize() > 0 ? text->GetBufferSize() - 1 : 0, file);
			std::fclose(file);
		}
	}

	// The checksum of the reflection-stripped DXBC container (its bytes 4-19).
	inline std::string CodeDigest(const void* a_bytecode, std::size_t a_size)
	{
		Microsoft::WRL::ComPtr<ID3DBlob> stripped;
		if (FAILED(D3DStripShader(a_bytecode, a_size, D3DCOMPILER_STRIP_REFLECTION_DATA, &stripped)) || stripped->GetBufferSize() < 20)
			return "strip-error";
		const auto* bytes = static_cast<const unsigned char*>(stripped->GetBufferPointer());
		std::string digest;
		for (std::size_t i = 4; i < 20; ++i) {
			char hex[3];
			std::snprintf(hex, sizeof(hex), "%02x", bytes[i]);
			digest += hex;
		}
		return digest;
	}

	// Hits are revalidated against the include trace; only D3DCompile is skipped.
	inline shader_cache::ShaderCacheOutcome Compile(const shader_cache::ShaderRecipe& a_recipe)
	{
		const auto root = CacheRoot();
		if (!root) {
			auto compiled = shader_cache::CompileSourceWithManifest(a_recipe);
			shader_cache::ShaderCacheOutcome outcome;
			outcome.succeeded = compiled.succeeded;
			outcome.bytecode = std::move(compiled.bytecode);
			outcome.error = std::move(compiled.error);
			return outcome;
		}
		static shader_cache::RevalidationContext revalidation;
		return shader_cache::LoadOrCompileShader(a_recipe, { .cacheRoot = *root, .revalidation = &revalidation });
	}

	// cs::util::CompileShaderToBlob semantics, served from the shared test cache.
	inline Microsoft::WRL::ComPtr<ID3DBlob> CompileToBlob(
		const std::filesystem::path& a_file,
		const std::vector<std::pair<const char*, const char*>>& a_defines,
		const char* a_profile,
		std::string* a_outError,
		const std::filesystem::path& a_shaderRoot,
		const char* a_entry = "main")
	{
		const auto recipe = util::BuildUtilityShaderRecipe(
			a_file, a_defines, a_profile, a_entry, a_shaderRoot, util::kUtilityCompileFlags1);
		if (!recipe)
			return util::CompileShaderToBlob(a_file.c_str(), a_defines, a_profile, a_entry, a_outError, a_shaderRoot);
		const auto outcome = Compile(*recipe);
		if (a_outError)
			*a_outError = outcome.error;
		if (!outcome.succeeded)
			return {};
		return util::MakeBlob(outcome.bytecode, a_outError);
	}
	inline void ReportCache()
	{
		if (!CacheRoot())
			return;
		const auto counters = shader_cache::GetShaderCacheCounters();
		std::printf("Shader cache: %llu hit, %llu absent, %llu stale, %llu rejected, %llu written\n",
			counters.hit, counters.absent, counters.stale, counters.rejected, counters.written);
	}
}
