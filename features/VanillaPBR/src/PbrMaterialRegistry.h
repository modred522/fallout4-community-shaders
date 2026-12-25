#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <winrt/base.h>

struct ID3D11Buffer;
struct ID3D11Device;
struct ID3D11ShaderResourceView;

namespace RE
{
	class NiTexture;
}

namespace cs::engine
{
	class PrepassDrawContext;
}

namespace spdlog
{
	class logger;
}

namespace cs::features::vanilla_pbr
{
	// PrepassFeatureLane.w disjoint codes for Unified PBR (Skin uses 1..2, Foliage uses -2..-1).
	inline constexpr float kPbrLaneCodeTruePbrOrm = 16.0f;
	inline constexpr float kPbrLaneCodeJsonBase = 17.0f;
	// JSON override whose specular texture is also an auto-detected 3/4-channel *_orm.dds / *_pbr.dds:
	// lets modders add ClearCoat/Fuzz/Subsurface/parallaxScale JSON without redundantly repeating "packing": "orm".
	inline constexpr float kPbrLaneCodeJsonOrmBase = 65536.0f;

	inline constexpr std::uint32_t kPbrOverrideFlagUseOrm = 1u << 0;
	inline constexpr std::uint32_t kPbrOverrideFlagOverrideRoughness = 1u << 1;
	inline constexpr std::uint32_t kPbrOverrideFlagOverrideMetallic = 1u << 2;
	inline constexpr std::uint32_t kPbrOverrideFlagOverrideF0 = 1u << 3;
	inline constexpr std::uint32_t kPbrOverrideFlagPackGltfOrm = 1u << 4;
	inline constexpr std::uint32_t kPbrOverrideFlagPackMro = 1u << 5;
	inline constexpr std::uint32_t kPbrOverrideFlagForceVanilla = 1u << 6;

	// Matches FO4/PBR.hlsli PbrMaterialOverride 1:1 (verified in tests/ShaderABIChecks.cpp).
	struct alignas(16) PbrMaterialOverride
	{
		std::uint32_t Flags = 0u;
		std::uint32_t ShadingModel = 0u;  // 0=DefaultLit(240), 1=ClearCoat(241), 2=Fuzz(242), 3=Subsurface(243)
		float RoughnessScale = 1.0f;
		float MetallicScale = 1.0f;

		float DielectricF0 = 0.04f;
		float CoatStrength = 0.0f;
		float CoatRoughness = 0.08f;
		float AuxWeight = 0.0f;

		float AuxColor[3]{ 1.0f, 1.0f, 1.0f };
		float AuxRoughness = 0.5f;

		float AoStrength = 1.0f;
		float ParallaxScale = 1.0f;
		float Pad[2]{ 0.0f, 0.0f };
	};
	static_assert(sizeof(PbrMaterialOverride) == 64);

	// "translucent" in a sidecar: how the body under the override's surface passes light. The Translucency feature draws it.
	enum class TranslucentModel : std::uint32_t
	{
		kUnstated = 0,
		kNone,    // "none": keeps the engine's look
		kThin,    // "thin": a sheet
		kSolid,   // "solid": a full body, refracts
		kFabric,  // "fabric": threads with gaps
	};

	struct TranslucentBody
	{
		TranslucentModel Model = TranslucentModel::kUnstated;
		float IndexOfRefraction = 1.5f;                          // "ior"; states the surface's F0 too
		float Dispersion = 0.0f;                                 // "dispersion": 20 / Abbe number, as in KHR_materials_dispersion
		std::optional<float> Thickness;                          // "thickness" of a solid body, in cm
		std::optional<std::array<float, 3>> TransmittanceColor;  // "transmittanceColor" at normal incidence
	};

	// One sidecar: the surface, shared by opaque and translucent materials, and the body under it.
	struct PbrSidecar
	{
		PbrMaterialOverride Surface;
		TranslucentBody Body;
	};

	// Normalizes a BGSM, DDS, or sidecar JSON path to a canonical lowercase slash-separated stem.
	[[nodiscard]] std::string NormalizePbrAssetKey(std::string_view a_path);

	// True if texture filename ends with _orm.dds or _pbr.dds (case-insensitive).
	[[nodiscard]] bool HasTruePbrTextureSuffix(std::string_view a_texturePath) noexcept;

	// True for a texture with that suffix and the channels of an ORM set (3 or 4).
	[[nodiscard]] bool IsTruePbrTexture(const RE::NiTexture* a_texture) noexcept;

	// Parses one sidecar JSON object.
	[[nodiscard]] bool ParsePbrSidecarJson(std::string_view a_jsonText, PbrSidecar& a_out, std::string& a_error);

	// Manages L1 (_orm.dds/_pbr.dds zero-JSON) and L2 (Data\PBRMaterials\*.json) classification & GPU buffer.
	class PbrMaterialRegistry
	{
	public:
		static PbrMaterialRegistry* GetSingleton() noexcept;

		// Scans Data\PBRMaterials\**\*.json and stages overrides for GPU upload. Safe to call on Load or live reload.
		std::uint32_t ScanDirectory(const std::filesystem::path& a_root, spdlog::logger* a_log = nullptr);

		// Scans once for a feature that loads without Unified PBR.
		void EnsureScanned(const std::filesystem::path& a_root, spdlog::logger* a_log = nullptr);

		// The sidecar of a material by its .bgsm or .bgem path, or by the names of its material map or color texture.
		[[nodiscard]] std::optional<PbrSidecar> Find(std::string_view a_materialPath, std::string_view a_mapPath, std::string_view a_colorPath) const;

		// Uploads staged overrides to the D3D11 StructuredBuffer<PbrMaterialOverride> (at least 1 identity entry).
		bool EnsureGpuBuffer(ID3D11Device* a_device, spdlog::logger* a_log = nullptr);

		// Releases GPU resources on disable/shutdown.
		void ReleaseGpu() noexcept;

		[[nodiscard]] ID3D11ShaderResourceView* GetSRV() const noexcept { return _srv.get(); }
		[[nodiscard]] std::uint32_t OverrideCount() const noexcept { return _overrideCount.load(std::memory_order_acquire); }
		[[nodiscard]] std::uint64_t L1OrmDraws() const noexcept { return _l1OrmDraws.load(std::memory_order_relaxed); }
		[[nodiscard]] std::uint64_t L2JsonDraws() const noexcept { return _l2JsonDraws.load(std::memory_order_relaxed); }

		// PrepassDrawValueClassifier callback registered on PrepassLaneComponent::kW (worker & render thread safe).
		static float ClassifyDraw(cs::engine::PrepassDrawContext& a_draw) noexcept;

	private:
		PbrMaterialRegistry() = default;

		[[nodiscard]] float LookupOverrideSlotLocked(std::string_view a_bgsmPath, std::string_view a_specTexPath, std::string_view a_diffTexPath) const;

		mutable std::shared_mutex _mutex;
		std::unordered_map<std::string, std::uint32_t> _keyToSlot;
		std::vector<PbrMaterialOverride> _overrides;
		std::vector<TranslucentBody> _bodies;  // by the same slots
		std::atomic_bool _scanned{ false };
		std::atomic_uint32_t _overrideCount{ 0u };
		std::atomic_bool _gpuDirty{ true };
		std::atomic_uint64_t _l1OrmDraws{ 0u };
		std::atomic_uint64_t _l2JsonDraws{ 0u };

		winrt::com_ptr<ID3D11Buffer> _buffer;
		winrt::com_ptr<ID3D11ShaderResourceView> _srv;
	};
}
