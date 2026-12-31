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
	class BSLightingShaderProperty;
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
	// 15.0 marks vanilla BGSMs whose authored envmap cubemap is an explicit dielectric/organic/glass cube
	// (e.g. *_dielectric.dds, *_dialectric.dds, eyecubemap, mudpond, outsideoldtownreflectcube, museumintcube).
	inline constexpr float kPbrLaneCodeVanillaDielectric = 15.0f;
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

	// Phase P3 Terrain PBR: matches DFPrepass TerrainPbrLayerDraw (register b11, 32 bytes, ABI-checked).
	struct alignas(16) TerrainPbrLayerCB
	{
		std::array<float, 4> LayerCodes{};
		std::array<float, 4> LayerHasHeight{};
	};
	static_assert(sizeof(TerrainPbrLayerCB) == 32);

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
		std::optional<bool> TwoSided;                            // "twoSided": force 2-pass CullFront->CullBack (true) or 1-pass (false)
		std::optional<float> FilmOpacity;                        // "filmOpacity": multiplier on L0/L1 surface film opacity [0..4]
		std::optional<float> FilmRoughness;                      // "filmRoughness": substrate dirt/paint roughness [0.04..1], decoupled from glass interface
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

	// True for Bethesda's authored dielectric/organic/glass envmap cubemaps (non-metal reflections).
	[[nodiscard]] bool IsDielectricCubemapPath(std::string_view a_envPath) noexcept;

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
		[[nodiscard]] std::uint64_t L1LandscapeLayers() const noexcept { return _l1LandscapeLayers.load(std::memory_order_relaxed); }
		[[nodiscard]] std::uint64_t L2LandscapeLayers() const noexcept { return _l2LandscapeLayers.load(std::memory_order_relaxed); }

		// PrepassDrawValueClassifier callback registered on PrepassLaneComponent::kW (worker & render thread safe).
		static float ClassifyDraw(cs::engine::PrepassDrawContext& a_draw) noexcept;

		// Direct BSLightingShaderProperty classification (shared by DFPrepass and SceneEngine GPU G-Buffer).
		[[nodiscard]] static float ClassifyProperty(const RE::BSLightingShaderProperty& a_property) noexcept;

		// Phase P3 Terrain PBR: classifies one landscape layer (0..3) into the exact same L0/L1/L2 lane codes.
		[[nodiscard]] static float ClassifyLandscapeLayer(const RE::NiTexture* a_specTex, const RE::NiTexture* a_diffTex) noexcept;

	private:
		struct LookupKey
		{
			std::string a;
			std::string b;
			std::string c;
		};
		struct LookupKeyView
		{
			std::string_view a;
			std::string_view b;
			std::string_view c;
		};
		struct LookupKeyHash
		{
			using is_transparent = void;
			[[nodiscard]] static std::size_t Combine(std::string_view a_a, std::string_view a_b, std::string_view a_c) noexcept
			{
				const std::hash<std::string_view> h{};
				std::size_t seed = h(a_a);
				seed ^= h(a_b) + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2);
				seed ^= h(a_c) + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2);
				return seed;
			}
			[[nodiscard]] std::size_t operator()(const LookupKey& a_k) const noexcept { return Combine(a_k.a, a_k.b, a_k.c); }
			[[nodiscard]] std::size_t operator()(const LookupKeyView& a_k) const noexcept { return Combine(a_k.a, a_k.b, a_k.c); }
		};
		struct LookupKeyEqual
		{
			using is_transparent = void;
			[[nodiscard]] bool operator()(const LookupKey& a_l, const LookupKey& a_r) const noexcept
			{
				return a_l.a == a_r.a && a_l.b == a_r.b && a_l.c == a_r.c;
			}
			[[nodiscard]] bool operator()(const LookupKey& a_l, const LookupKeyView& a_r) const noexcept
			{
				return a_l.a == a_r.a && a_l.b == a_r.b && a_l.c == a_r.c;
			}
			[[nodiscard]] bool operator()(const LookupKeyView& a_l, const LookupKey& a_r) const noexcept
			{
				return a_l.a == a_r.a && a_l.b == a_r.b && a_l.c == a_r.c;
			}
		};
		struct TransparentStringHash
		{
			using is_transparent = void;
			[[nodiscard]] std::size_t operator()(std::string_view a_s) const noexcept { return std::hash<std::string_view>{}(a_s); }
		};
		struct TransparentStringEqual
		{
			using is_transparent = void;
			[[nodiscard]] bool operator()(std::string_view a_l, std::string_view a_r) const noexcept { return a_l == a_r; }
		};

		PbrMaterialRegistry() = default;

		[[nodiscard]] float LookupOverrideSlotLocked(std::string_view a_bgsmPath, std::string_view a_specTexPath, std::string_view a_diffTexPath) const;
		[[nodiscard]] float LookupOverrideSlotCached(std::string_view a_bgsmPath, std::string_view a_specTexPath, std::string_view a_diffTexPath) const;
		[[nodiscard]] bool IsDielectricCubemapCached(std::string_view a_envPath) const;

		mutable std::shared_mutex _mutex;
		std::unordered_map<std::string, std::uint32_t> _keyToSlot;
		std::vector<PbrMaterialOverride> _overrides;
		std::vector<TranslucentBody> _bodies;  // by the same slots
		// Zero-allocation transparent caches for hot render-thread draw classification; cleared on ScanDirectory().
		mutable std::shared_mutex _cacheMutex;
		mutable std::unordered_map<LookupKey, float, LookupKeyHash, LookupKeyEqual> _slotCache;
		mutable std::unordered_map<std::string, bool, TransparentStringHash, TransparentStringEqual> _dielectricCubeCache;
		std::atomic_bool _scanned{ false };
		std::atomic_uint64_t _scanGeneration{ 1u };
		std::atomic_uint32_t _overrideCount{ 0u };
		std::atomic_bool _gpuDirty{ true };
		std::atomic_uint64_t _l1OrmDraws{ 0u };
		std::atomic_uint64_t _l2JsonDraws{ 0u };
		std::atomic_uint64_t _l1LandscapeLayers{ 0u };
		std::atomic_uint64_t _l2LandscapeLayers{ 0u };

		winrt::com_ptr<ID3D11Buffer> _buffer;
		winrt::com_ptr<ID3D11ShaderResourceView> _srv;
	};
}
