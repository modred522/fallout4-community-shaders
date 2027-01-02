#pragma once

#include "Render/ShaderInjectionTargets.h"
#include "Settings/SettingsMetadata.h"

#include <array>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

#include <toml++/toml.hpp>

namespace cs::feature_config
{
	inline constexpr char kConfigPath[] =
		"Data\\F4SE\\Plugins\\CommonwealthShaders\\CommonwealthShaders.toml";

	enum class FileLoadStatus
	{
		kMissing,
		kParsed,
		kParseError,
		kIoError
	};

	struct FileLoadResult
	{
		FileLoadStatus status{ FileLoadStatus::kMissing };
		toml::table table;
		std::string error;
	};

	FileLoadResult LoadFile(const std::filesystem::path& a_path);

	struct RefreshResult
	{
		toml::table root;
		FileLoadStatus status{ FileLoadStatus::kMissing };
		std::string error;
		std::vector<std::string> warnings;
	};

	// Erases values their field cannot read, warning for each; returns the count.
	std::size_t Sanitize(const settings::SchemaView& a_schema, toml::table& a_table, std::string_view a_path,
		std::vector<std::string>& a_warnings);
	std::string RenderDocument(const settings::Registry& a_registry, const toml::table& a_root);
	RefreshResult Initialize(settings::Registry a_registry);
	RefreshResult InitializeAt(const std::filesystem::path& a_path, settings::Registry a_registry);
	// A parse or I/O failure leaves the stored settings untouched.
	RefreshResult Reload();
	toml::table GetRoot();
	std::optional<toml::table> GetFeature(std::string_view a_key);
	// Values the last Initialize or Reload reset to their defaults.
	std::size_t ResetValueCount();

	struct ShaderOwnershipTargets
	{
		std::array<bool,
			static_cast<std::size_t>(engine::ShaderInjectionTarget::kCount)>
			enabled{};

		bool& operator[](engine::ShaderInjectionTarget a_target) noexcept
		{
			return enabled[static_cast<std::size_t>(a_target)];
		}

		bool operator[](engine::ShaderInjectionTarget a_target) const noexcept
		{
			return enabled[static_cast<std::size_t>(a_target)];
		}

		bool operator==(const ShaderOwnershipTargets&) const = default;
	};

	struct ShaderOwnershipConfig
	{
		bool enableShaders{ false };
		ShaderOwnershipTargets targets;

		bool operator==(const ShaderOwnershipConfig&) const = default;
	};

	struct ShaderOwnershipParseResult
	{
		ShaderOwnershipConfig config;
		bool valid{ true };
		std::string error;
	};

	ShaderOwnershipConfig DefaultShaderOwnership();
	// Invalid or missing values use a_base; error names an invalid one.
	ShaderOwnershipParseResult ParseShaderOwnership(const toml::table& a_root, const ShaderOwnershipConfig& a_base = DefaultShaderOwnership());

	struct WriteResult
	{
		bool success{ false };
		std::string error;

		explicit operator bool() const noexcept { return success; }
	};

	// kMerge leaves fields the value omits alone; kReplace resets them.
	enum class SectionWrite
	{
		kReplace,
		kMerge
	};

	// Merges onto the file as it is on disk; refuses when it does not parse.
	WriteResult UpdateOwnedSettings(
		std::span<const std::string_view> a_path,
		const toml::table& a_value,
		SectionWrite a_mode = SectionWrite::kReplace);
	WriteResult UpdateFeatureLoad(std::string_view a_featureKey, bool a_load);
	WriteResult UpdateFeatureEnabled(std::string_view a_featureKey, bool a_enabled);
	WriteResult UpdateTopLevelSection(
		std::string_view a_section,
		const toml::table& a_value,
		SectionWrite a_mode = SectionWrite::kReplace);

	enum class ScalarReadStatus
	{
		kMissing,
		kValid,
		kWrongType,
		kInvalidValue,
		kOutOfRange
	};

	ScalarReadStatus ReadBool(const toml::table& a_table, std::string_view a_key, bool& a_value);
	ScalarReadStatus ReadSignedInteger(
		const toml::table& a_table,
		std::string_view a_key,
		std::int64_t& a_value,
		std::int64_t a_min = std::numeric_limits<std::int64_t>::min(),
		std::int64_t a_max = std::numeric_limits<std::int64_t>::max());
	ScalarReadStatus ReadUnsignedInteger(
		const toml::table& a_table,
		std::string_view a_key,
		std::uint64_t& a_value,
		std::uint64_t a_min = std::numeric_limits<std::uint64_t>::min(),
		std::uint64_t a_max = std::numeric_limits<std::uint64_t>::max());
	// A float as the double of its shortest decimal (0.6f as 0.6, not 0.6000000238418579), so the file shows the value as
	// it was set; the float's own double where that decimal would not read back as the same float.
	[[nodiscard]] inline double TomlDouble(float a_value) noexcept
	{
		std::array<char, 32> buffer{};
		const auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), a_value);
		double shortest = 0.0;
		if (error == std::errc{} && std::from_chars(buffer.data(), end, shortest).ec == std::errc{} && static_cast<float>(shortest) == a_value)
			return shortest;
		return static_cast<double>(a_value);
	}
	[[nodiscard]] inline double TomlDouble(double a_value) noexcept { return a_value; }

	ScalarReadStatus ReadFloat(
		const toml::table& a_table,
		std::string_view a_key,
		float& a_value,
		float a_min = std::numeric_limits<float>::lowest(),
		float a_max = std::numeric_limits<float>::max());
	ScalarReadStatus ReadFloat(
		const toml::node& a_node,
		float& a_value,
		float a_min = std::numeric_limits<float>::lowest(),
		float a_max = std::numeric_limits<float>::max());
	ScalarReadStatus ReadDouble(
		const toml::table& a_table,
		std::string_view a_key,
		double& a_value,
		double a_min = std::numeric_limits<double>::lowest(),
		double a_max = std::numeric_limits<double>::max());
	ScalarReadStatus ReadString(const toml::table& a_table, std::string_view a_key, std::string& a_value);

	bool ParseActivation(const toml::table& a_table, bool a_defaultLoad = false);
}
