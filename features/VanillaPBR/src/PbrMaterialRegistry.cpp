#include "PbrMaterialRegistry.h"

#include <d3d11.h>
#include <dxgiformat.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <sstream>

#include <nlohmann/json.hpp>
#include <spdlog/logger.h>

#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSLightingShaderMaterialEnvmap.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSRenderPass.h"
#include "RE/B/BSShaderProperty.h"
#include "RE/N/NiRTTI.h"
#include "RE/N/NiTexture.h"
#include "Render/Engine.h"
#include "Render/PrepassTechnique.h"
#include "Render/ShaderSubclassHooks.h"

namespace cs::features::vanilla_pbr
{
	namespace
	{
		[[nodiscard]] char AsciiLower(char a_ch) noexcept
		{
			return (a_ch >= 'A' && a_ch <= 'Z') ? static_cast<char>(a_ch - 'A' + 'a') : a_ch;
		}

		[[nodiscard]] bool EndsWithInsensitive(std::string_view a_str, std::string_view a_suffix) noexcept
		{
			if (a_str.size() < a_suffix.size())
				return false;
			const std::size_t offset = a_str.size() - a_suffix.size();
			for (std::size_t i = 0; i < a_suffix.size(); ++i) {
				if (AsciiLower(a_str[offset + i]) != AsciiLower(a_suffix[i]))
					return false;
			}
			return true;
		}

		[[nodiscard]] bool ContainsInsensitive(std::string_view a_haystack, std::string_view a_needle) noexcept
		{
			if (a_needle.empty() || a_haystack.size() < a_needle.size())
				return false;
			for (std::size_t i = 0; i + a_needle.size() <= a_haystack.size(); ++i) {
				bool match = true;
				for (std::size_t j = 0; j < a_needle.size(); ++j) {
					if (AsciiLower(a_haystack[i + j]) != AsciiLower(a_needle[j])) {
						match = false;
						break;
					}
				}
				if (match)
					return true;
			}
			return false;
		}

		[[nodiscard]] bool StartsWithInsensitive(std::string_view a_str, std::string_view a_prefix) noexcept
		{
			if (a_str.size() < a_prefix.size())
				return false;
			for (std::size_t i = 0; i < a_prefix.size(); ++i) {
				if (AsciiLower(a_str[i]) != AsciiLower(a_prefix[i]))
					return false;
			}
			return true;
		}

		// TruePBR ORM/PBR textures require at least 3 channels (R=Roughness, G=Metallic, B=AO); reject 2-channel BC5.
		[[nodiscard]] bool HasThreeOrFourChannels(DXGI_FORMAT a_format) noexcept
		{
			switch (a_format) {
			case DXGI_FORMAT_BC7_UNORM:
			case DXGI_FORMAT_BC7_UNORM_SRGB:
			case DXGI_FORMAT_BC1_UNORM:
			case DXGI_FORMAT_BC1_UNORM_SRGB:
			case DXGI_FORMAT_BC2_UNORM:
			case DXGI_FORMAT_BC2_UNORM_SRGB:
			case DXGI_FORMAT_BC3_UNORM:
			case DXGI_FORMAT_BC3_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			case DXGI_FORMAT_R16G16B16A16_UNORM:
			case DXGI_FORMAT_R16G16B16A16_FLOAT:
				return true;
			default:
				return false;
			}
		}

		[[nodiscard]] std::string NormalizePathSlashesLower(std::string_view a_path)
		{
			std::string out;
			out.reserve(a_path.size());
			for (char c : a_path) {
				if (c == '\\')
					c = '/';
				else
					c = AsciiLower(c);
				if (c == '/' && !out.empty() && out.back() == '/')
					continue;
				out.push_back(c);
			}
			while (!out.empty() && (out.front() == '/' || out.front() == '.')) {
				if (out.size() >= 2 && out[0] == '.' && out[1] == '/')
					out.erase(0, 2);
				else if (out[0] == '/')
					out.erase(0, 1);
				else
					break;
			}
			return out;
		}

		[[nodiscard]] float ClampFinite(float a_val, float a_min, float a_max, float a_fallback) noexcept
		{
			if (!std::isfinite(a_val))
				return a_fallback;
			return std::clamp(a_val, a_min, a_max);
		}
	}

	std::string NormalizePbrAssetKey(std::string_view a_path)
	{
		std::string s = NormalizePathSlashesLower(a_path);
		if (StartsWithInsensitive(s, "data/"))
			s.erase(0, 5);
		if (StartsWithInsensitive(s, "pbrmaterials/"))
			s.erase(0, 13);
		if (StartsWithInsensitive(s, "materials/"))
			s.erase(0, 10);
		else if (StartsWithInsensitive(s, "textures/"))
			s.erase(0, 9);

		if (EndsWithInsensitive(s, ".json"))
			s.erase(s.size() - 5);
		if (EndsWithInsensitive(s, ".bgsm"))
			s.erase(s.size() - 5);
		else if (EndsWithInsensitive(s, ".bgem"))
			s.erase(s.size() - 5);
		else if (EndsWithInsensitive(s, ".dds"))
			s.erase(s.size() - 4);
		return s;
	}

	bool HasTruePbrTextureSuffix(std::string_view a_texturePath) noexcept
	{
		return EndsWithInsensitive(a_texturePath, "_orm.dds") || EndsWithInsensitive(a_texturePath, "_pbr.dds");
	}

	bool IsTruePbrTexture(const RE::NiTexture* a_texture) noexcept
	{
		return a_texture && HasTruePbrTextureSuffix(a_texture->GetName()) && HasThreeOrFourChannels(cs::engine::GetTextureFormat(a_texture));
	}

	// Grounded in full Fallout4 - Materials.ba2 audit (2,348 envmap BGSMs):
	// Bethesda's renderer lacked a metallic channel, so artists authored explicit dielectric/organic/glass cubemaps
	// (*_dielectric / *_dialectric = 349 BGSMs; eye/mud/blood/glass/reflect/window/museum = ~120 BGSMs) for glossy non-metals.
	bool IsDielectricCubemapPath(std::string_view a_envPath) noexcept
	{
		if (a_envPath.empty())
			return false;
		static constexpr std::array<std::string_view, 12> kDielectricCubeTokens{
			"_dielectric",
			"_dialectric",
			"eyecubemap",
			"mipblur_eye",
			"shinyglass",
			"mudpond",
			"mudground",
			"bloodhighlight",
			"bloatfly",
			"outsideoldtownreflectcube",
			"roomwindowhighlightscube",
			"museumintcube"
		};
		for (const auto token : kDielectricCubeTokens) {
			if (ContainsInsensitive(a_envPath, token))
				return true;
		}
		return false;
	}

	bool ParsePbrSidecarJson(std::string_view a_jsonText, PbrSidecar& a_sidecar, std::string& a_error)
	{
		a_sidecar = {};
		auto& a_out = a_sidecar.Surface;
		a_error.clear();

		nlohmann::json doc;
		try {
			doc = nlohmann::json::parse(a_jsonText);
		} catch (const std::exception& e) {
			a_error = e.what();
			return false;
		}

		if (!doc.is_object()) {
			a_error = "PBR sidecar JSON root must be an object";
			return false;
		}

		if (const auto it = doc.find("model"); it != doc.end() && it->is_string()) {
			const std::string m = NormalizePathSlashesLower(it->get<std::string>());
			if (m == "clearcoat" || m == "clear_coat")
				a_out.ShadingModel = 1u;
			else if (m == "fuzz" || m == "cloth" || m == "velvet")
				a_out.ShadingModel = 2u;
			else if (m == "subsurface" || m == "sss")
				a_out.ShadingModel = 3u;
			else
				a_out.ShadingModel = 0u;
		}

		if (const auto it = doc.find("packing"); it != doc.end() && it->is_string()) {
			const std::string p = NormalizePathSlashesLower(it->get<std::string>());
			if (p == "orm" || p == "pbr" || p == "rmo" || p == "rma")
				a_out.Flags |= kPbrOverrideFlagUseOrm;
			else if (p == "gltf" || p == "ue" || p == "arm" || p == "aorm")
				a_out.Flags |= kPbrOverrideFlagUseOrm | kPbrOverrideFlagPackGltfOrm;
			else if (p == "mro")
				a_out.Flags |= kPbrOverrideFlagUseOrm | kPbrOverrideFlagPackMro;
			else if (p == "vanilla")
				a_out.Flags |= kPbrOverrideFlagForceVanilla;
		}

		if (const auto it = doc.find("roughness"); it != doc.end() && it->is_number()) {
			a_out.RoughnessScale = ClampFinite(it->get<float>(), 0.04f, 1.0f, 0.5f);
			a_out.Flags |= kPbrOverrideFlagOverrideRoughness;
		} else if (const auto itScale = doc.find("roughnessScale"); itScale != doc.end() && itScale->is_number()) {
			a_out.RoughnessScale = ClampFinite(itScale->get<float>(), 0.05f, 4.0f, 1.0f);
		}

		if (const auto it = doc.find("metallic"); it != doc.end() && it->is_number()) {
			a_out.MetallicScale = ClampFinite(it->get<float>(), 0.0f, 1.0f, 0.0f);
			a_out.Flags |= kPbrOverrideFlagOverrideMetallic;
		} else if (const auto itScale = doc.find("metallicScale"); itScale != doc.end() && itScale->is_number()) {
			a_out.MetallicScale = ClampFinite(itScale->get<float>(), 0.0f, 4.0f, 1.0f);
		}

		if (const auto it = doc.find("dielectricF0"); it != doc.end() && it->is_number()) {
			a_out.DielectricF0 = ClampFinite(it->get<float>(), 0.0f, 0.16f, 0.04f);
			a_out.Flags |= kPbrOverrideFlagOverrideF0;
		}

		if (const auto it = doc.find("coatStrength"); it != doc.end() && it->is_number())
			a_out.CoatStrength = ClampFinite(it->get<float>(), 0.0f, 1.0f, 0.0f);
		if (const auto it = doc.find("coatRoughness"); it != doc.end() && it->is_number())
			a_out.CoatRoughness = ClampFinite(it->get<float>(), 0.04f, 1.0f, 0.08f);

		if (const auto it = doc.find("fuzzWeight"); it != doc.end() && it->is_number())
			a_out.AuxWeight = ClampFinite(it->get<float>(), 0.0f, 1.0f, 0.0f);
		if (const auto it = doc.find("fuzzRoughness"); it != doc.end() && it->is_number())
			a_out.AuxRoughness = ClampFinite(it->get<float>(), 0.05f, 1.0f, 0.5f);
		if (const auto it = doc.find("subsurfaceWrap"); it != doc.end() && it->is_number())
			a_out.AuxRoughness = ClampFinite(it->get<float>(), 0.05f, 1.0f, 0.5f);
		if (const auto it = doc.find("subsurfaceThickness"); it != doc.end() && it->is_number())
			a_out.AuxWeight = ClampFinite(it->get<float>(), 0.0f, 1.0f, 0.0f);
		if (const auto it = doc.find("aoStrength"); it != doc.end() && it->is_number())
			a_out.AoStrength = ClampFinite(it->get<float>(), 0.0f, 2.0f, 1.0f);
		if (const auto it = doc.find("parallaxScale"); it != doc.end() && it->is_number())
			a_out.ParallaxScale = ClampFinite(it->get<float>(), 0.0f, 4.0f, 1.0f);

		const auto readColor = [&](const char* a_key) -> std::optional<std::array<float, 3>> {
			const auto it = doc.find(a_key);
			if (it == doc.end() || !it->is_array() || it->size() < 3 || !(*it)[0].is_number() || !(*it)[1].is_number() || !(*it)[2].is_number())
				return std::nullopt;
			std::array<float, 3> color;
			for (std::size_t i = 0; i < 3; ++i)
				color[i] = ClampFinite((*it)[i].get<float>(), 0.0f, 1.0f, 1.0f);
			return color;
		};
		for (const char* key : { "fuzzColor", "subsurfaceColor" }) {
			if (const auto color = readColor(key))
				std::ranges::copy(*color, a_out.AuxColor);
		}

		auto& body = a_sidecar.Body;
		if (const auto it = doc.find("translucent"); it != doc.end() && it->is_string()) {
			const std::string t = NormalizePathSlashesLower(it->get<std::string>());
			body.Model = t == "thin" ? TranslucentModel::kThin : t == "solid" ? TranslucentModel::kSolid :
			                                                 t == "fabric"    ? TranslucentModel::kFabric :
			                                                 t == "none"      ? TranslucentModel::kNone :
			                                                                    TranslucentModel::kUnstated;
			if (body.Model == TranslucentModel::kUnstated) {
				a_error = "\"translucent\" must be thin, solid, fabric or none";
				return false;
			}
		}
		if (const auto it = doc.find("ior"); it != doc.end() && it->is_number()) {
			const float n = ClampFinite(it->get<float>(), 1.0f, 2.5f, 1.5f);
			body.IndexOfRefraction = n;
			if ((a_out.Flags & kPbrOverrideFlagOverrideF0) == 0u) {
				a_out.DielectricF0 = (std::min)(((n - 1.0f) / (n + 1.0f)) * ((n - 1.0f) / (n + 1.0f)), 0.16f);
				a_out.Flags |= kPbrOverrideFlagOverrideF0;
			}
		}
		if (const auto it = doc.find("dispersion"); it != doc.end() && it->is_number())
			body.Dispersion = ClampFinite(it->get<float>(), 0.0f, 2.0f, 0.0f);
		if (const auto it = doc.find("thickness"); it != doc.end() && it->is_number())
			body.Thickness = ClampFinite(it->get<float>(), 0.01f, 1000.0f, 1.0f);
		body.TransmittanceColor = readColor("transmittanceColor");
		if (const auto it = doc.find("twoSided"); it != doc.end() && it->is_boolean())
			body.TwoSided = it->get<bool>();
		if (const auto it = doc.find("filmOpacity"); it != doc.end() && it->is_number())
			body.FilmOpacity = ClampFinite(it->get<float>(), 0.0f, 4.0f, 1.0f);
		if (const auto it = doc.find("filmRoughness"); it != doc.end() && it->is_number())
			body.FilmRoughness = ClampFinite(it->get<float>(), 0.04f, 1.0f, 0.72f);
		return true;
	}

	PbrMaterialRegistry* PbrMaterialRegistry::GetSingleton() noexcept
	{
		static PbrMaterialRegistry instance;
		return &instance;
	}

	std::uint32_t PbrMaterialRegistry::ScanDirectory(const std::filesystem::path& a_root, spdlog::logger* a_log)
	{
		std::unordered_map<std::string, std::uint32_t> newMap;
		std::vector<PbrMaterialOverride> newEntries;
		std::vector<TranslucentBody> newBodies;

		std::error_code ec;
		if (std::filesystem::exists(a_root, ec) && std::filesystem::is_directory(a_root, ec)) {
			std::vector<std::filesystem::path> files;
			for (const auto& entry : std::filesystem::recursive_directory_iterator(
					 a_root, std::filesystem::directory_options::skip_permission_denied, ec)) {
				if (!entry.is_regular_file(ec))
					continue;
				const auto ext = entry.path().extension().string();
				if (EndsWithInsensitive(ext, ".json"))
					files.push_back(entry.path());
			}
			std::sort(files.begin(), files.end());

			for (const auto& filePath : files) {
				std::ifstream ifs(filePath, std::ios::binary);
				if (!ifs)
					continue;
				std::ostringstream oss;
				oss << ifs.rdbuf();

				PbrSidecar parsed;
				std::string err;
				if (!ParsePbrSidecarJson(oss.str(), parsed, err)) {
					if (a_log)
						a_log->warn("PBR sidecar JSON skipped ({}): {}", filePath.string(), err);
					continue;
				}
				const auto rel = std::filesystem::relative(filePath, a_root, ec).generic_string();
				const std::string key = NormalizePbrAssetKey(rel);
				if (key.empty())
					continue;
				const auto slot = static_cast<std::uint32_t>(newEntries.size());
				newEntries.push_back(parsed.Surface);
				newBodies.push_back(parsed.Body);
				newMap[key] = slot;
			}
		}

		const auto count = static_cast<std::uint32_t>(newEntries.size());
		{
			std::unique_lock lock(_mutex);
			_keyToSlot = std::move(newMap);
			_overrides = std::move(newEntries);
			_bodies = std::move(newBodies);
			_scanned.store(true, std::memory_order_release);
			_overrideCount.store(count, std::memory_order_release);
			_gpuDirty.store(true, std::memory_order_release);
		}
		{
			std::unique_lock cacheLock(_cacheMutex);
			_slotCache.clear();
		}
		_scanGeneration.fetch_add(1u, std::memory_order_release);
		if (a_log && count > 0u)
			a_log->info("Unified PBR: loaded {} sidecar JSON material overrides from {}", count, a_root.string());
		return count;
	}

	void PbrMaterialRegistry::EnsureScanned(const std::filesystem::path& a_root, spdlog::logger* a_log)
	{
		if (!_scanned.load(std::memory_order_acquire))
			ScanDirectory(a_root, a_log);
	}

	std::optional<PbrSidecar> PbrMaterialRegistry::Find(std::string_view a_materialPath, std::string_view a_mapPath, std::string_view a_colorPath) const
	{
		if (_overrideCount.load(std::memory_order_acquire) == 0u)
			return std::nullopt;
		const float lane = LookupOverrideSlotCached(a_materialPath, a_mapPath, a_colorPath);
		if (lane < kPbrLaneCodeJsonBase)
			return std::nullopt;
		std::shared_lock lock(_mutex);
		const auto slot = static_cast<std::size_t>(lane - kPbrLaneCodeJsonBase);
		if (slot >= _overrides.size() || slot >= _bodies.size())
			return std::nullopt;
		return PbrSidecar{ _overrides[slot], _bodies[slot] };
	}

	bool PbrMaterialRegistry::EnsureGpuBuffer(ID3D11Device* a_device, spdlog::logger* a_log)
	{
		if (!a_device)
			return false;
		if (!_gpuDirty.load(std::memory_order_acquire) && _srv)
			return true;

		std::vector<PbrMaterialOverride> uploadData;
		{
			std::shared_lock lock(_mutex);
			uploadData = _overrides;
		}
		if (uploadData.empty())
			uploadData.emplace_back();  // Always keep 1 default entry so t44 SRV is valid.

		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = static_cast<UINT>(uploadData.size() * sizeof(PbrMaterialOverride));
		desc.Usage = D3D11_USAGE_IMMUTABLE;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		desc.StructureByteStride = sizeof(PbrMaterialOverride);

		D3D11_SUBRESOURCE_DATA init{};
		init.pSysMem = uploadData.data();

		winrt::com_ptr<ID3D11Buffer> buf;
		if (FAILED(a_device->CreateBuffer(&desc, &init, buf.put()))) {
			if (a_log)
				a_log->warn("Unified PBR: failed to create PbrMaterialOverrides StructuredBuffer.");
			return false;
		}

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0u;
		srvDesc.Buffer.NumElements = static_cast<UINT>(uploadData.size());

		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		if (FAILED(a_device->CreateShaderResourceView(buf.get(), &srvDesc, srv.put()))) {
			if (a_log)
				a_log->warn("Unified PBR: failed to create PbrMaterialOverrides SRV.");
			return false;
		}

		_buffer = std::move(buf);
		_srv = std::move(srv);
		_gpuDirty.store(false, std::memory_order_release);
		return true;
	}

	void PbrMaterialRegistry::ReleaseGpu() noexcept
	{
		_srv = nullptr;
		_buffer = nullptr;
		_gpuDirty.store(true, std::memory_order_release);
	}

	float PbrMaterialRegistry::LookupOverrideSlotLocked(
		std::string_view a_bgsmPath,
		std::string_view a_specTexPath,
		std::string_view a_diffTexPath) const
	{
		const auto tryPath = [this](std::string_view a_raw) -> float {
			if (a_raw.empty())
				return 0.0f;
			const std::string key = NormalizePbrAssetKey(a_raw);
			if (const auto it = _keyToSlot.find(key); it != _keyToSlot.end())
				return kPbrLaneCodeJsonBase + static_cast<float>(it->second);
			return 0.0f;
		};

		if (const float slot = tryPath(a_bgsmPath); slot > 0.0f)
			return slot;
		if (const float slot = tryPath(a_specTexPath); slot > 0.0f)
			return slot;
		if (const float slot = tryPath(a_diffTexPath); slot > 0.0f)
			return slot;
		return 0.0f;
	}

	float PbrMaterialRegistry::LookupOverrideSlotCached(
		std::string_view a_bgsmPath,
		std::string_view a_specTexPath,
		std::string_view a_diffTexPath) const
	{
		const LookupKeyView view{ a_bgsmPath, a_specTexPath, a_diffTexPath };
		{
			std::shared_lock cacheLock(_cacheMutex);
			if (const auto it = _slotCache.find(view); it != _slotCache.end())
				return it->second;
		}
		float resolved = 0.0f;
		{
			std::shared_lock lock(_mutex);
			resolved = LookupOverrideSlotLocked(a_bgsmPath, a_specTexPath, a_diffTexPath);
		}
		{
			std::unique_lock cacheLock(_cacheMutex);
			if (_slotCache.size() < 16384u)
				_slotCache.emplace(LookupKey{ std::string(a_bgsmPath), std::string(a_specTexPath), std::string(a_diffTexPath) }, resolved);
		}
		return resolved;
	}

	bool PbrMaterialRegistry::IsDielectricCubemapCached(std::string_view a_envPath) const
	{
		if (a_envPath.empty())
			return false;
		{
			std::shared_lock cacheLock(_cacheMutex);
			if (const auto it = _dielectricCubeCache.find(a_envPath); it != _dielectricCubeCache.end())
				return it->second;
		}
		const bool result = IsDielectricCubemapPath(a_envPath);
		{
			std::unique_lock cacheLock(_cacheMutex);
			if (_dielectricCubeCache.size() < 2048u)
				_dielectricCubeCache.emplace(std::string(a_envPath), result);
		}
		return result;
	}

	float PbrMaterialRegistry::ClassifyProperty(const RE::BSLightingShaderProperty& a_property) noexcept
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (a_property.flags.any(Flag::kDecal, Flag::kDynamicDecal, Flag::kLODLandscape,
				Flag::kFace, Flag::kHairTint, Flag::kEyeReflect, Flag::kPipboyScreen, Flag::kMenuScreen))
			return 0.0f;

		auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(a_property.material);
		if (!material)
			return 0.0f;

		const bool isAlphaTest = a_property.flags.any(Flag::kAlphaTest);
		const bool isTreeAnim = a_property.flags.any(Flag::kTreeAnim);
		const bool isTwoSidedBacklitLeaf =
			isAlphaTest && a_property.flags.any(Flag::kTwoSided) &&
			(material->subSurfaceLightRolloff > 0.01f || material->backLightPower > 0.01f);
		if ((isTreeAnim && isAlphaTest) || isTwoSidedBacklitLeaf)
			return 0.0f;

		auto* reg = GetSingleton();
		const auto* specTex = material->smoothnessSpecMaskTexture.get();
		const auto* diffTex = material->diffuseTexture.get();
		const auto feat = material->GetFeature();
		const RE::NiTexture* envTex =
			(feat == RE::BSShaderMaterial::Feature::kEnvmap) ?
				static_cast<const RE::BSLightingShaderMaterialEnvmap*>(material)->envTexture.get() :
				nullptr;

		// Phase P5-B (C-9): Lock-free thread-local direct-mapped cache keyed by (material*, bgsm ptr, texture ptrs,
		// scan generation) avoids per-draw mutexes, string hashing, ContainsInsensitive, and GetTextureFormat().
		struct ClassifyCacheEntry
		{
			std::uint64_t generation = 0u;
			const void* material = nullptr;
			const char* bgsmPtr = nullptr;
			const void* specTex = nullptr;
			const void* diffTex = nullptr;
			const void* envTex = nullptr;
			float laneCode = 0.0f;
			std::uint8_t counterKind = 0u;  // 0=none, 1=L1 ORM, 2=L2 JSON
		};
		constexpr std::size_t kClassifyCacheSize = 1024u;
		thread_local std::array<ClassifyCacheEntry, kClassifyCacheSize> t_classifyCache{};

		const std::uint64_t gen = reg->_scanGeneration.load(std::memory_order_acquire);
		const char* bgsmPtr = !a_property.rootName.empty() ? a_property.rootName.c_str() : a_property.name.c_str();
		const std::uintptr_t h =
			(reinterpret_cast<std::uintptr_t>(material) >> 4) ^
			(reinterpret_cast<std::uintptr_t>(specTex) >> 3) ^
			(reinterpret_cast<std::uintptr_t>(diffTex) >> 5) ^
			(reinterpret_cast<std::uintptr_t>(envTex) >> 4);
		auto& slot = t_classifyCache[(h * 0x9e3779b97f4a7c15ULL >> 54) & (kClassifyCacheSize - 1u)];
		if (slot.generation == gen &&
			slot.material == material &&
			slot.bgsmPtr == bgsmPtr &&
			slot.specTex == specTex &&
			slot.diffTex == diffTex &&
			slot.envTex == envTex) {
			if (slot.counterKind == 1u)
				reg->_l1OrmDraws.fetch_add(1u, std::memory_order_relaxed);
			else if (slot.counterKind == 2u)
				reg->_l2JsonDraws.fetch_add(1u, std::memory_order_relaxed);
			return slot.laneCode;
		}

		const std::string_view specName = specTex ? specTex->GetName() : std::string_view{};
		const std::string_view diffName = diffTex ? diffTex->GetName() : std::string_view{};
		const bool isDirectOrm = IsTruePbrTexture(specTex);

		float resolvedLane = 0.0f;
		std::uint8_t counterKind = 0u;
		if (reg->_overrideCount.load(std::memory_order_acquire) > 0u) {
			const std::string_view bgsmName = !a_property.rootName.empty() ? std::string_view(a_property.rootName) : std::string_view(a_property.name);
			if (const float jsonLane = reg->LookupOverrideSlotCached(bgsmName, specName, diffName); jsonLane >= kPbrLaneCodeJsonBase) {
				reg->_l2JsonDraws.fetch_add(1u, std::memory_order_relaxed);
				resolvedLane = isDirectOrm ? (kPbrLaneCodeJsonOrmBase + (jsonLane - kPbrLaneCodeJsonBase)) : jsonLane;
				counterKind = 2u;
			}
		}

		if (counterKind == 0u && isDirectOrm) {
			reg->_l1OrmDraws.fetch_add(1u, std::memory_order_relaxed);
			resolvedLane = kPbrLaneCodeTruePbrOrm;
			counterKind = 1u;
		}

		if (counterKind == 0u && feat == RE::BSShaderMaterial::Feature::kEnvmap) {
			if (envTex && reg->IsDielectricCubemapCached(envTex->GetName())) {
				resolvedLane = kPbrLaneCodeVanillaDielectric;
			} else if ((!specName.empty() && ContainsInsensitive(specName, "glass")) ||
					   (!diffName.empty() && ContainsInsensitive(diffName, "pipboyscreen"))) {
				// Phase PBR-L0b: Protect opaque glass/lens/terminal screen materials (SolidGlass01, HitTechGlass_01,
				// PipScreenTerminals, ReflexGlass, etc., envScale=2..5) from high-envScale chrome conductor lift.
				resolvedLane = kPbrLaneCodeVanillaDielectric;
			}
		}

		slot = { gen, material, bgsmPtr, specTex, diffTex, envTex, resolvedLane, counterKind };
		return resolvedLane;
	}

	float PbrMaterialRegistry::ClassifyDraw(cs::engine::PrepassDrawContext& a_draw) noexcept
	{
		namespace pt = cs::engine::prepass_technique;
		auto* pass = a_draw.pass;
		if (!pass)
			return 0.0f;

		const std::uint32_t e = pass->passEnum;
		// Order-independent strict disjointness with Skin (kFace/kSkinTint), Foliage (kGrass/kTreeAnim+kAlphaTest),
		// Hair, Eye, PipBoy, Landscape, and Blend decals.
		constexpr std::uint32_t kExcludedBits =
			pt::kBlend | pt::kLandscape | pt::kLodLandscape | pt::kFace | pt::kSkinTint |
			pt::kHair | pt::kEye | pt::kPipboyScreen | pt::kMenuScreen | pt::kGrass;
		if ((e & kExcludedBits) != 0u)
			return 0.0f;

		const auto* property = netimmerse_cast<RE::BSLightingShaderProperty*>(pass->GetShaderProperty());
		if (!property)
			return 0.0f;

		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		const bool isAlphaTest = (e & pt::kAlphaTest) != 0u || property->flags.any(Flag::kAlphaTest);
		const bool isTreeAnim = (e & pt::kTreeAnim) != 0u || property->flags.any(Flag::kTreeAnim);
		if (isTreeAnim && isAlphaTest)
			return 0.0f;

		return ClassifyProperty(*property);
	}

	float PbrMaterialRegistry::ClassifyLandscapeLayer(const RE::NiTexture* a_specTex, const RE::NiTexture* a_diffTex) noexcept
	{
		if (!a_specTex && !a_diffTex)
			return 0.0f;

		const std::string_view specName = a_specTex ? a_specTex->GetName() : std::string_view{};
		const bool isDirectOrm = IsTruePbrTexture(a_specTex);

		auto* reg = GetSingleton();
		if (reg->_overrideCount.load(std::memory_order_acquire) > 0u) {
			const std::string_view diffName = a_diffTex ? a_diffTex->GetName() : std::string_view{};
			if (const float jsonLane = reg->LookupOverrideSlotCached({}, specName, diffName); jsonLane >= kPbrLaneCodeJsonBase) {
				reg->_l2LandscapeLayers.fetch_add(1u, std::memory_order_relaxed);
				return isDirectOrm ? (kPbrLaneCodeJsonOrmBase + (jsonLane - kPbrLaneCodeJsonBase)) : jsonLane;
			}
		}

		if (isDirectOrm) {
			reg->_l1LandscapeLayers.fetch_add(1u, std::memory_order_relaxed);
			return kPbrLaneCodeTruePbrOrm;
		}
		return 0.0f;
	}
}
