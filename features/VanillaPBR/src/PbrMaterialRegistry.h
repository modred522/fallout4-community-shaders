#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <winrt/base.h>

struct ID3D11Buffer;
struct ID3D11Device;
struct ID3D11ShaderResourceView;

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

	// Normalizes a BGSM, DDS, or sidecar JSON path to a canonical lowercase slash-separated stem.
	[[nodiscard]] std::string NormalizePbrAssetKey(std::string_view a_path);

	// True if texture filename ends with _orm.dds or _pbr.dds (case-insensitive).
	[[nodiscard]] bool HasTruePbrTextureSuffix(std::string_view a_texturePath) noexcept;

	// Parses one minimal sidecar JSON object into PbrMaterialOverride.
	[[nodiscard]] bool ParsePbrOverrideJson(std::string_view a_jsonText, PbrMaterialOverride& a_out, std::string& a_error);

	// Manages L1 (_orm.dds/_pbr.dds zero-JSON) and L2 (Data\PBRMaterials\*.json) classification & GPU buffer.
	class PbrMaterialRegistry
	{
	public:
		static PbrMaterialRegistry* GetSingleton() noexcept;

		// Scans Data\PBRMaterials\**\*.json and stages overrides for GPU upload. Safe to call on Load or live reload.
		std::uint32_t ScanDirectory(const std::filesystem::path& a_root, spdlog::logger* a_log = nullptr);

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
		std::atomic_uint32_t _overrideCount{ 0u };
		std::atomic_bool _gpuDirty{ true };
		std::atomic_uint64_t _l1OrmDraws{ 0u };
		std::atomic_uint64_t _l2JsonDraws{ 0u };

		winrt::com_ptr<ID3D11Buffer> _buffer;
		winrt::com_ptr<ID3D11ShaderResourceView> _srv;
	};
}
