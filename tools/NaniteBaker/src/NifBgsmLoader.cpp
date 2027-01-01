#include "NifBgsmLoader.h"

#include <DirectXPackedVector.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <sstream>

namespace cs::baker
{
	namespace
	{
		struct Mat4
		{
			// Row-major 3x4 affine: out.x = m[0][0]*x + m[0][1]*y + m[0][2]*z + m[0][3]
			float m[3][4]{
				{ 1.0f, 0.0f, 0.0f, 0.0f },
				{ 0.0f, 1.0f, 0.0f, 0.0f },
				{ 0.0f, 0.0f, 1.0f, 0.0f },
			};
		};

		Mat4 Multiply(const Mat4& a_parent, const Mat4& a_child)
		{
			Mat4 r{};
			for (int i = 0; i < 3; ++i) {
				for (int j = 0; j < 3; ++j) {
					r.m[i][j] = a_parent.m[i][0] * a_child.m[0][j] +
					            a_parent.m[i][1] * a_child.m[1][j] +
					            a_parent.m[i][2] * a_child.m[2][j];
				}
				r.m[i][3] = a_parent.m[i][0] * a_child.m[0][3] +
				            a_parent.m[i][1] * a_child.m[1][3] +
				            a_parent.m[i][2] * a_child.m[2][3] +
				            a_parent.m[i][3];
			}
			return r;
		}

		float Determinant3x3(const Mat4& a_m)
		{
			const auto& m = a_m.m;
			return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
			       m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
			       m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
		}

		void TransformPoint(const Mat4& a_m, const float a_in[3], float a_out[3])
		{
			a_out[0] = a_m.m[0][0] * a_in[0] + a_m.m[0][1] * a_in[1] + a_m.m[0][2] * a_in[2] + a_m.m[0][3];
			a_out[1] = a_m.m[1][0] * a_in[0] + a_m.m[1][1] * a_in[1] + a_m.m[1][2] * a_in[2] + a_m.m[1][3];
			a_out[2] = a_m.m[2][0] * a_in[0] + a_m.m[2][1] * a_in[1] + a_m.m[2][2] * a_in[2] + a_m.m[2][3];
		}

		void TransformNormal(const Mat4& a_m, const float a_in[3], float a_out[3])
		{
			float x = a_m.m[0][0] * a_in[0] + a_m.m[0][1] * a_in[1] + a_m.m[0][2] * a_in[2];
			float y = a_m.m[1][0] * a_in[0] + a_m.m[1][1] * a_in[1] + a_m.m[1][2] * a_in[2];
			float z = a_m.m[2][0] * a_in[0] + a_m.m[2][1] * a_in[1] + a_m.m[2][2] * a_in[2];
			const float len = std::sqrt(x * x + y * y + z * z);
			if (len > 1e-6f) {
				x /= len;
				y /= len;
				z /= len;
			} else {
				x = 0.0f;
				y = 0.0f;
				z = 1.0f;
			}
			a_out[0] = x;
			a_out[1] = y;
			a_out[2] = z;
		}

		class ByteReader
		{
		public:
			ByteReader(const std::uint8_t* a_data, std::size_t a_size) : _data(a_data), _size(a_size) {}

			[[nodiscard]] std::size_t Remaining() const noexcept { return _pos <= _size ? (_size - _pos) : 0; }
			[[nodiscard]] std::size_t Pos() const noexcept { return _pos; }

			bool Skip(std::size_t a_n)
			{
				if (a_n > Remaining()) {
					return false;
				}
				_pos += a_n;
				return true;
			}

			template <class T>
			bool Read(T& a_out)
			{
				if (sizeof(T) > Remaining()) {
					return false;
				}
				std::memcpy(&a_out, _data + _pos, sizeof(T));
				_pos += sizeof(T);
				return true;
			}

			bool ReadShortString(std::string& a_out)
			{
				std::uint8_t len = 0;
				if (!Read(len) || len > Remaining()) {
					return false;
				}
				a_out.assign(reinterpret_cast<const char*>(_data + _pos), len);
				while (!a_out.empty() && a_out.back() == '\0') {
					a_out.pop_back();
				}
				_pos += len;
				return true;
			}

			bool ReadSizedString(std::string& a_out)
			{
				std::uint32_t len = 0;
				if (!Read(len) || len > 4096u || len > Remaining()) {
					return false;
				}
				a_out.assign(reinterpret_cast<const char*>(_data + _pos), len);
				while (!a_out.empty() && a_out.back() == '\0') {
					a_out.pop_back();
				}
				_pos += len;
				return true;
			}

			const std::uint8_t* Ptr() const noexcept { return _data + _pos; }

		private:
			const std::uint8_t* _data = nullptr;
			std::size_t _size = 0;
			std::size_t _pos = 0;
		};

		float HalfToFloat(std::uint16_t a_h)
		{
			return DirectX::PackedVector::XMConvertHalfToFloat(static_cast<DirectX::PackedVector::HALF>(a_h));
		}

		std::string ToLowerAscii(std::string_view a_s)
		{
			std::string out(a_s);
			for (char& c : out) {
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			}
			return out;
		}

		// Lightweight JSON float/bool extractor for Data\PBRMaterials\*.json overrides (no heavy DOM cost).
		bool ExtractJsonFloat(std::string_view a_json, std::string_view a_key, float& a_out)
		{
			const std::string needle = "\"" + std::string(a_key) + "\"";
			const auto pos = a_json.find(needle);
			if (pos == std::string_view::npos) {
				return false;
			}
			const auto colon = a_json.find(':', pos + needle.size());
			if (colon == std::string_view::npos) {
				return false;
			}
			std::size_t p = colon + 1;
			while (p < a_json.size() && (a_json[p] == ' ' || a_json[p] == '\t' || a_json[p] == '\r' || a_json[p] == '\n')) {
				++p;
			}
			char* endPtr = nullptr;
			const float val = std::strtof(a_json.data() + p, &endPtr);
			if (endPtr == a_json.data() + p || !std::isfinite(val)) {
				return false;
			}
			a_out = val;
			return true;
		}

		bool ExtractJsonBool(std::string_view a_json, std::string_view a_key, bool& a_out)
		{
			const std::string needle = "\"" + std::string(a_key) + "\"";
			const auto pos = a_json.find(needle);
			if (pos == std::string_view::npos) {
				return false;
			}
			const auto colon = a_json.find(':', pos + needle.size());
			if (colon == std::string_view::npos) {
				return false;
			}
			std::size_t p = colon + 1;
			while (p < a_json.size() && (a_json[p] == ' ' || a_json[p] == '\t')) {
				++p;
			}
			if (a_json.substr(p, 4) == "true") {
				a_out = true;
				return true;
			}
			if (a_json.substr(p, 5) == "false") {
				a_out = false;
				return true;
			}
			return false;
		}

		// Parses Fallout 4 BGSM v2 binary material file.
		bool ParseBgsmV2(
			const std::vector<std::uint8_t>& a_bytes,
			ResolvedMaterialDesc& a_mat,
			bool& a_outPureAlphaBlend,
			bool& a_outIsDecal)
		{
			a_outPureAlphaBlend = false;
			a_outIsDecal = false;
			if (a_bytes.size() < 72 || std::memcmp(a_bytes.data(), "BGSM", 4) != 0) {
				return false;
			}
			ByteReader r(a_bytes.data(), a_bytes.size());
			r.Skip(4);
			std::uint32_t ver = 0;
			std::uint32_t tileFlags = 0;
			float uvOff[2]{}, uvScale[2]{}, alpha = 1.0f;
			std::uint8_t blend0 = 0;
			std::uint32_t blend1 = 0, blend2 = 0;
			std::uint8_t alphaTestRef = 128, alphaTest = 0, zWrite = 1, zTest = 1;
			std::uint8_t ssr = 0, wetSsr = 0, decal = 0, twoSided = 0, decalNoFade = 0, nonOccluder = 0;
			std::uint8_t refr = 0, refrFall = 0;
			float refrPow = 0.0f;
			std::uint8_t envMap = 0;
			float envScale = 1.0f;
			std::uint8_t grayscaleToPaletteColor = 0;

			if (!r.Read(ver) || !r.Read(tileFlags) || !r.Read(uvOff) || !r.Read(uvScale) || !r.Read(alpha) ||
				!r.Read(blend0) || !r.Read(blend1) || !r.Read(blend2) || !r.Read(alphaTestRef) || !r.Read(alphaTest) ||
				!r.Read(zWrite) || !r.Read(zTest) || !r.Read(ssr) || !r.Read(wetSsr) || !r.Read(decal) ||
				!r.Read(twoSided) || !r.Read(decalNoFade) || !r.Read(nonOccluder) || !r.Read(refr) ||
				!r.Read(refrFall) || !r.Read(refrPow) || !r.Read(envMap) || !r.Read(envScale) || !r.Read(grayscaleToPaletteColor)) {
				return false;
			}

			// Skip pure translucent glass, refractive surfaces, non-zwrite overlays, and alpha-blended decals;
			// keep opaque/alpha-tested zWrite architectural decals (e.g. WindowSheetDeco01/03, WindowFrameDecal01/02/03,
			// HitTechGlass_01, brick edges, signage) so distant skyscrapers retain windows and facade trim!
			if ((blend0 != 0 && alphaTest == 0) || (decal != 0 && blend0 != 0) || refr != 0 || zWrite == 0 || alpha < 0.2f) {
				a_outPureAlphaBlend = true;
			}
			a_outIsDecal = (decal != 0);

			a_mat.uvOffset[0] = uvOff[0];
			a_mat.uvOffset[1] = uvOff[1];
			a_mat.uvScale[0] = (std::fabs(uvScale[0]) > 1e-4f) ? uvScale[0] : 1.0f;
			a_mat.uvScale[1] = (std::fabs(uvScale[1]) > 1e-4f) ? uvScale[1] : 1.0f;
			a_mat.alphaTest = (alphaTest != 0);
			a_mat.alphaTestRef = std::clamp(static_cast<float>(alphaTestRef) / 255.0f, 1.0f / 255.0f, 0.98f);
			a_mat.twoSided = (twoSided != 0);
			a_mat.grayscaleToPaletteColor = (grayscaleToPaletteColor != 0);

			std::array<std::string, 9> tex{};
			for (std::size_t i = 0; i < 9; ++i) {
				if (!r.ReadSizedString(tex[i])) {
					break;
				}
			}
			if (!tex[0].empty()) {
				a_mat.diffuseTex = VirtualFileSystem::NormalizeAssetPath(tex[0], "textures");
			}
			if (!tex[1].empty()) {
				a_mat.normalTex = VirtualFileSystem::NormalizeAssetPath(tex[1], "textures");
			}
			if (!tex[3].empty()) {
				a_mat.greyscaleTex = VirtualFileSystem::NormalizeAssetPath(tex[3], "textures");
			}

			// Exact BGSM v2 tail layout (byte-verified against all 6,616 BGSMs in Fallout4 - Materials.ba2).
			std::uint8_t editorAlpha = 0, rim = 0, sss = 0, specEn = 0;
			float rimPow = 0.0f, backPow = 0.0f, sssRoll = 0.0f;
			float specCol[3]{ 1.0f, 1.0f, 1.0f };
			float specMult = 1.0f, smoothness = 0.25f, fresnel = 5.0f;
			if (r.Read(editorAlpha) && r.Read(rim) && r.Read(rimPow) && r.Read(backPow) &&
				r.Read(sss) && r.Read(sssRoll) && r.Read(specEn) && r.Read(specCol) &&
				r.Read(specMult) && r.Read(smoothness) && r.Read(fresnel)) {
				const float gloss = std::clamp(smoothness, 0.0f, 1.0f);
				a_mat.roughness = std::clamp(1.0f - gloss * 0.72f, 0.14f, 0.95f);
				if (sss != 0) {
					a_mat.foliageSubsurface = std::max(a_mat.foliageSubsurface, 0.35f);
				}
				float wet[6]{};
				std::string rootMat;
				std::uint8_t aniso = 0, emitEn = 0;
				if (r.Read(wet) && r.ReadSizedString(rootMat) && r.Read(aniso) && r.Read(emitEn)) {
					if (emitEn != 0) {
						float emitCol[3]{};
						r.Read(emitCol);
						a_mat.isEmissive = true;
					}
					float emitMult = 0.0f;
					std::uint8_t msn = 0, extEmit = 0, backLight = 0, recvShad = 1, hideSec = 0, castShad = 1;
					std::uint8_t dissolve = 0, assumeSm = 0, glowmap = 0, envWin = 0, envEye = 0, hair = 0;
					float hairTint[3]{};
					std::uint8_t tree = 0, facegen = 0, skinTint = 0, tess = 0;
					float dispTess[5]{};
					float gsScale = 0.5f;
					std::uint8_t skewSpecAlpha = 0;
					if (r.Read(emitMult) && r.Read(msn) && r.Read(extEmit) && r.Read(backLight) &&
						r.Read(recvShad) && r.Read(hideSec) && r.Read(castShad) && r.Read(dissolve) &&
						r.Read(assumeSm) && r.Read(glowmap) && r.Read(envWin) && r.Read(envEye) &&
						r.Read(hair) && r.Read(hairTint) && r.Read(tree) && r.Read(facegen) &&
						r.Read(skinTint) && r.Read(tess) && r.Read(dispTess) && r.Read(gsScale) && r.Read(skewSpecAlpha)) {
						a_mat.castShadow = (castShad != 0);
						if (std::isfinite(gsScale)) {
							a_mat.grayscaleToPaletteScale = std::clamp(gsScale, 0.0f, 1.0f);
						}
						if (tree != 0) {
							a_mat.isFoliage = true;
							a_mat.foliageSubsurface = std::max(a_mat.foliageSubsurface, 0.45f);
						}
					}
				}
			}

			return true;
		}

		// Checks Data\PBRMaterials\*.json (L2 PBR contract) to harmonize distant roughness/metallic/foliage.
		void ApplyOptionalPbrJsonOverride(
			const VirtualFileSystem& a_vfs,
			const std::string& a_bgsmPath,
			ResolvedMaterialDesc& a_mat)
		{
			if (a_bgsmPath.empty()) {
				return;
			}
			std::string rel = a_bgsmPath;
			if (rel.rfind("materials\\", 0) == 0) {
				rel.erase(0, 10);
			}
			if (const auto dot = rel.rfind('.'); dot != std::string::npos) {
				rel.resize(dot);
			}
			const std::string jsonPath = "pbrmaterials\\" + rel + ".json";
			std::vector<std::uint8_t> bytes;
			if (!a_vfs.ReadFile(jsonPath, bytes) || bytes.empty()) {
				return;
			}
			const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
			float roughScale = 1.0f;
			if (ExtractJsonFloat(text, "roughness_scale", roughScale) ||
				ExtractJsonFloat(text, "roughness", roughScale)) {
				a_mat.roughness = std::clamp(roughScale, 0.05f, 0.98f);
			}
			float metal = 0.0f;
			if (ExtractJsonFloat(text, "metallic", metal) || ExtractJsonFloat(text, "metallic_scale", metal)) {
				a_mat.metallic = std::clamp(metal, 0.0f, 1.0f);
			}
			bool foliage = false;
			if (ExtractJsonBool(text, "foliage", foliage) && foliage) {
				a_mat.isFoliage = true;
				a_mat.foliageSubsurface = std::max(a_mat.foliageSubsurface, 0.45f);
			}
		}

		struct ParsedNode
		{
			std::string name;
			std::uint32_t flags = 0;
			Mat4 local;
			std::vector<std::int32_t> children;
		};

		struct ParsedShaderProp
		{
			std::string materialPath;
			std::uint32_t sf1 = 0;
			std::uint32_t sf2 = 0;
			float uvOff[2]{};
			float uvScale[2]{ 1.0f, 1.0f };
			std::int32_t texSetRef = -1;
		};

		struct ParsedAlphaProp
		{
			bool alphaBlend = false;
			bool alphaTest = false;
			float alphaTestRef = 0.5f;
		};

		struct ParsedTexSet
		{
			std::string diffuse;
			std::string normal;
		};

		struct ParsedTriShape
		{
			std::string name;
			std::uint32_t flags = 0;
			Mat4 local;
			std::int32_t skinRef = -1;
			std::int32_t shaderRef = -1;
			std::int32_t alphaRef = -1;
			std::uint64_t vertexDesc = 0;
			std::uint32_t numTris = 0;
			std::uint16_t numVerts = 0;
			const std::uint8_t* dataPtr = nullptr;
			std::uint32_t dataSize = 0;
		};

		bool ReadNiAvObjectPrefix(
			ByteReader& a_r,
			const std::vector<std::string>& a_strings,
			std::string& a_name,
			std::uint32_t& a_flags,
			Mat4& a_local)
		{
			std::int32_t nameIdx = -1;
			std::uint32_t numExtra = 0;
			std::int32_t ctrl = -1;
			if (!a_r.Read(nameIdx) || !a_r.Read(numExtra)) {
				return false;
			}
			if (numExtra > 256u || !a_r.Skip(static_cast<std::size_t>(numExtra) * 4u) || !a_r.Read(ctrl)) {
				return false;
			}
			if (nameIdx >= 0 && static_cast<std::size_t>(nameIdx) < a_strings.size()) {
				a_name = a_strings[static_cast<std::size_t>(nameIdx)];
			}
			float trans[3]{};
			float rot[9]{};
			float scale = 1.0f;
			std::int32_t colObj = -1;
			if (!a_r.Read(a_flags) || !a_r.Read(trans) || !a_r.Read(rot) || !a_r.Read(scale) || !a_r.Read(colObj)) {
				return false;
			}
			if (!std::isfinite(scale) || std::fabs(scale) < 1e-5f) {
				scale = 1.0f;
			}
			for (int i = 0; i < 3; ++i) {
				a_local.m[i][0] = rot[i * 3 + 0] * scale;
				a_local.m[i][1] = rot[i * 3 + 1] * scale;
				a_local.m[i][2] = rot[i * 3 + 2] * scale;
				a_local.m[i][3] = trans[i];
			}
			return true;
		}

		bool IsSkippableNodeName(const std::string& a_name)
		{
			const std::string low = ToLowerAscii(a_name);
			return low.find("editormarker") != std::string::npos ||
			       low.find("collision") != std::string::npos ||
			       low.find("navcut") != std::string::npos ||
			       low.find("marker") != std::string::npos && low.find("furniture") != std::string::npos;
		}
	}

	bool LoadFo4NifMesh(
		const VirtualFileSystem& a_vfs,
		const std::string& a_nifPath,
		const MaterialSwapTable* a_mswp,
		bool a_hintFoliage,
		LoadedNifMesh& a_out,
		float a_colorRemapIndex)
	{
		a_out = {};
		std::vector<std::uint8_t> bytes;
		if (!a_vfs.ReadFile(a_nifPath, bytes) || bytes.size() < 64) {
			return false;
		}

		// Locate end of ASCII header line.
		std::size_t nl = 0;
		while (nl < std::min<std::size_t>(bytes.size(), 96u) && bytes[nl] != '\n') {
			++nl;
		}
		if (nl >= bytes.size() || bytes[nl] != '\n') {
			return false;
		}

		ByteReader r(bytes.data() + nl + 1, bytes.size() - (nl + 1));
		std::uint32_t ver = 0, userVer = 0, numBlocks = 0, bsVer = 0;
		std::uint8_t endian = 1;
		if (!r.Read(ver) || !r.Read(endian) || !r.Read(userVer) || !r.Read(numBlocks) || !r.Read(bsVer)) {
			return false;
		}
		if (ver != 0x14020007u || numBlocks == 0 || numBlocks > 8192u) {
			return false;
		}

		const int hdrStrings = (bsVer >= 130u) ? 4 : 3;
		std::string tmpStr;
		for (int i = 0; i < hdrStrings; ++i) {
			if (!r.ReadShortString(tmpStr)) {
				return false;
			}
		}

		std::uint16_t numTypes = 0;
		if (!r.Read(numTypes) || numTypes == 0 || numTypes > 1024u) {
			return false;
		}
		std::vector<std::string> blockTypes(numTypes);
		for (std::uint16_t i = 0; i < numTypes; ++i) {
			if (!r.ReadSizedString(blockTypes[i])) {
				return false;
			}
		}

		std::vector<std::uint16_t> blockTypeIdx(numBlocks);
		for (std::uint32_t i = 0; i < numBlocks; ++i) {
			if (!r.Read(blockTypeIdx[i]) || blockTypeIdx[i] >= numTypes) {
				return false;
			}
		}

		std::vector<std::uint32_t> blockSizes(numBlocks);
		for (std::uint32_t i = 0; i < numBlocks; ++i) {
			if (!r.Read(blockSizes[i])) {
				return false;
			}
		}

		std::uint32_t numStrings = 0, maxStrLen = 0;
		if (!r.Read(numStrings) || !r.Read(maxStrLen) || numStrings > 65536u) {
			return false;
		}
		std::vector<std::string> strings(numStrings);
		for (std::uint32_t i = 0; i < numStrings; ++i) {
			if (!r.ReadSizedString(strings[i])) {
				return false;
			}
		}

		std::uint32_t numGroups = 0;
		if (!r.Read(numGroups) || !r.Skip(static_cast<std::size_t>(numGroups) * 4u)) {
			return false;
		}

		std::unordered_map<std::int32_t, ParsedNode> nodes;
		std::unordered_map<std::int32_t, ParsedTriShape> shapes;
		std::unordered_map<std::int32_t, ParsedShaderProp> shaders;
		std::unordered_map<std::int32_t, ParsedAlphaProp> alphas;
		std::unordered_map<std::int32_t, ParsedTexSet> texSets;

		for (std::uint32_t bi = 0; bi < numBlocks; ++bi) {
			const std::uint32_t sz = blockSizes[bi];
			if (sz > r.Remaining()) {
				return false;
			}
			const std::uint8_t* blockPtr = r.Ptr();
			r.Skip(sz);

			const std::string& bt = blockTypes[blockTypeIdx[bi]];
			ByteReader br(blockPtr, sz);

			if (bt == "NiNode" || bt == "BSFadeNode" || bt == "BSOrderedNode" ||
				bt == "BSMultiBoundNode" || bt == "BSValueNode" || bt == "NiSwitchNode") {
				ParsedNode node{};
				if (ReadNiAvObjectPrefix(br, strings, node.name, node.flags, node.local)) {
					std::uint32_t numChildren = 0;
					if (br.Read(numChildren) && numChildren <= 4096u) {
						node.children.resize(numChildren);
						for (std::uint32_t ci = 0; ci < numChildren; ++ci) {
							if (!br.Read(node.children[ci])) {
								node.children.resize(ci);
								break;
							}
						}
						nodes[static_cast<std::int32_t>(bi)] = std::move(node);
					}
				}
			} else if (bt == "BSTriShape" || bt == "BSSubIndexTriShape" || bt == "BSMeshLODTriShape") {
				ParsedTriShape sh{};
				if (ReadNiAvObjectPrefix(br, strings, sh.name, sh.flags, sh.local)) {
					float boundSphere[4]{};
					if (br.Read(boundSphere) && br.Read(sh.skinRef) && br.Read(sh.shaderRef) && br.Read(sh.alphaRef) &&
						br.Read(sh.vertexDesc) && br.Read(sh.numTris) && br.Read(sh.numVerts) && br.Read(sh.dataSize)) {
						if (sh.dataSize <= br.Remaining() && sh.numVerts > 0 && sh.numTris > 0) {
							sh.dataPtr = br.Ptr();
							// For BSMeshLODTriShape, clamp numTris to LOD 0 count stored immediately after dataSize!
							if (bt == "BSMeshLODTriShape" && br.Skip(sh.dataSize)) {
								std::uint32_t lod0 = 0;
								if (br.Read(lod0) && lod0 > 0 && lod0 <= sh.numTris) {
									sh.numTris = lod0;
								}
							}
							shapes[static_cast<std::int32_t>(bi)] = sh;
						}
					}
				}
			} else if (bt == "BSLightingShaderProperty") {
				ParsedShaderProp sp{};
				std::uint32_t shaderType = 0;
				std::int32_t nameIdx = -1;
				std::uint32_t numExtra = 0;
				std::int32_t ctrl = -1;
				if (br.Read(shaderType) && br.Read(nameIdx) && br.Read(numExtra) &&
					numExtra <= 64u && br.Skip(static_cast<std::size_t>(numExtra) * 4u) &&
					br.Read(ctrl) && br.Read(sp.sf1) && br.Read(sp.sf2) &&
					br.Read(sp.uvOff) && br.Read(sp.uvScale) && br.Read(sp.texSetRef)) {
					if (nameIdx >= 0 && static_cast<std::size_t>(nameIdx) < strings.size()) {
						sp.materialPath = strings[static_cast<std::size_t>(nameIdx)];
					}
					shaders[static_cast<std::int32_t>(bi)] = std::move(sp);
				}
			} else if (bt == "NiAlphaProperty") {
				ParsedAlphaProp ap{};
				std::int32_t nameIdx = -1;
				std::uint32_t numExtra = 0;
				std::int32_t ctrl = -1;
				std::uint16_t aflags = 0;
				std::uint8_t thresh = 128;
				if (br.Read(nameIdx) && br.Read(numExtra) && numExtra <= 64u &&
					br.Skip(static_cast<std::size_t>(numExtra) * 4u) && br.Read(ctrl) &&
					br.Read(aflags) && br.Read(thresh)) {
					ap.alphaBlend = ((aflags & 1u) != 0);
					ap.alphaTest = ((aflags & (1u << 9)) != 0);
					ap.alphaTestRef = std::clamp(static_cast<float>(thresh) / 255.0f, 0.05f, 0.95f);
					alphas[static_cast<std::int32_t>(bi)] = ap;
				}
			} else if (bt == "BSShaderTextureSet") {
				ParsedTexSet ts{};
				std::uint32_t numTex = 0;
				if (br.Read(numTex) && numTex <= 16u) {
					for (std::uint32_t ti = 0; ti < numTex; ++ti) {
						std::string s;
						if (!br.ReadSizedString(s)) {
							break;
						}
						if (ti == 0 && !s.empty()) {
							ts.diffuse = VirtualFileSystem::NormalizeAssetPath(s, "textures");
						} else if (ti == 1 && !s.empty()) {
							ts.normal = VirtualFileSystem::NormalizeAssetPath(s, "textures");
						}
					}
					texSets[static_cast<std::int32_t>(bi)] = std::move(ts);
				}
			}
		}

		// Accumulate shapes by canonical material key while traversing scene graph from root block 0.
		std::unordered_map<std::string, std::size_t> subMeshByMat;
		float minB[3]{ 1e30f, 1e30f, 1e30f };
		float maxB[3]{ -1e30f, -1e30f, -1e30f };

		auto emitShape = [&](const ParsedTriShape& a_sh, const Mat4& a_worldMat) {
			if ((a_sh.flags & 1u) != 0 || IsSkippableNodeName(a_sh.name)) {
				return;
			}
			// Decode VertexDesc matching RE::BSGraphics::VertexDesc (BSGraphics.h:922-983).
			const std::uint32_t vertSize = static_cast<std::uint32_t>(a_sh.vertexDesc & 0xFu) * 4u;
			const std::uint32_t vf = static_cast<std::uint32_t>((a_sh.vertexDesc >> 44) & 0xFFFFu);
			const bool hasPos = (vf & (1u << 0)) != 0;
			const bool hasUv = (vf & (1u << 1)) != 0;
			const bool hasNormal = (vf & (1u << 3)) != 0;
			const bool hasColor = (vf & (1u << 5)) != 0;
			const bool fullPrec = (vf & 0x400u) != 0;

			if (!hasPos || vertSize < 8u) {
				return;
			}
			const std::size_t vBytes = static_cast<std::size_t>(a_sh.numVerts) * vertSize;
			const std::size_t iBytes = static_cast<std::size_t>(a_sh.numTris) * 6u;
			if (vBytes + iBytes > a_sh.dataSize) {
				return;
			}

			// Resolve material (BSLightingShaderProperty -> BGSM -> MaterialSwap -> PBR JSON -> NiAlphaProperty).
			ResolvedMaterialDesc mat{};
			mat.isFoliage = a_hintFoliage;
			bool pureAlphaBlend = false;
			bool isDecalShape = false;

			if (const auto ait = alphas.find(a_sh.alphaRef); ait != alphas.end()) {
				if (ait->second.alphaBlend && !ait->second.alphaTest) {
					pureAlphaBlend = true;
				}
				if (ait->second.alphaTest) {
					mat.alphaTest = true;
					mat.alphaTestRef = ait->second.alphaTestRef;
				}
			}

			// Skip shapes without a BSLightingShaderProperty (e.g. BSEffectShaderProperty water foam/ripple/smoke cards,
			// BSWaterShaderProperty, or shaderless collision/helper shapes).
			const auto sit = shaders.find(a_sh.shaderRef);
			if (sit == shaders.end()) {
				return;
			}
			const ParsedShaderProp& sp = sit->second;
			const bool shaderUsesVertexColors = ((sp.sf2 & (1u << 5)) != 0);
			std::string resolvedBgsm;
			float mswpColorRemap = -1.0f;
			{
				if ((sp.sf2 & (1u << 4)) != 0) {
					mat.twoSided = true;
				}
				if ((sp.sf2 & (1u << 1)) != 0) {
					mat.isFoliage = true;
				}
				if ((sp.sf1 & (1u << 3)) != 0) {
					mat.grayscaleToPaletteColor = true;
				}
				if (std::fabs(sp.uvScale[0]) > 1e-4f) {
					mat.uvScale[0] = sp.uvScale[0];
				}
				if (std::fabs(sp.uvScale[1]) > 1e-4f) {
					mat.uvScale[1] = sp.uvScale[1];
				}
				mat.uvOffset[0] = sp.uvOff[0];
				mat.uvOffset[1] = sp.uvOff[1];

				if (!sp.materialPath.empty()) {
					std::string normMat = VirtualFileSystem::NormalizeAssetPath(sp.materialPath, "materials");
					if (a_mswp) {
						if (const auto rIt = a_mswp->replacements.find(normMat); rIt != a_mswp->replacements.end()) {
							if (!rIt->second.replacementPath.empty()) {
								normMat = rIt->second.replacementPath;
							}
							if (rIt->second.colorRemapIndex >= 0.0f) {
								mswpColorRemap = rIt->second.colorRemapIndex;
							}
						}
					}
					resolvedBgsm = normMat;
					// Skip pure BGEM effect materials (glowing fog/decals/water effects).
					if (normMat.size() >= 5 && normMat.substr(normMat.size() - 5) == ".bgem") {
						return;
					}
					std::vector<std::uint8_t> bgsmBytes;
					if (a_vfs.ReadFile(normMat, bgsmBytes)) {
						bool bgsmBlend = false;
						bool bgsmDecal = false;
						ParseBgsmV2(bgsmBytes, mat, bgsmBlend, bgsmDecal);
						if (bgsmBlend) {
							pureAlphaBlend = true;
						}
						if (bgsmDecal) {
							isDecalShape = true;
						}
					}
				}
				if (mswpColorRemap >= 0.0f) {
					mat.grayscaleToPaletteScale = std::clamp(mswpColorRemap, 0.0f, 1.0f);
				} else if (a_colorRemapIndex >= 0.0f) {
					mat.grayscaleToPaletteScale = std::clamp(a_colorRemapIndex, 0.0f, 1.0f);
				}
				if (mat.diffuseTex.empty() && sp.texSetRef >= 0) {
					if (const auto tit = texSets.find(sp.texSetRef); tit != texSets.end()) {
						mat.diffuseTex = tit->second.diffuse;
						if (mat.normalTex.empty()) {
							mat.normalTex = tit->second.normal;
						}
					}
				}
			}

			if (pureAlphaBlend) {
				return;
			}
			ApplyOptionalPbrJsonOverride(a_vfs, resolvedBgsm, mat);
			// Phase FL1b: Solid opaque bark trunks & major branches (!alphaTest) must stay true solid PBR wood
			// (matching near-field Foliage.cpp:150), never misclassified as translucent leaf foliage!
			if (!mat.alphaTest) {
				mat.isFoliage = false;
				mat.foliageSubsurface = 0.0f;
			} else if (mat.isFoliage) {
				mat.foliageSubsurface = std::max(mat.foliageSubsurface, 0.45f);
			}
			const bool useVertexColorTint = hasColor && shaderUsesVertexColors && !mat.grayscaleToPaletteColor;

			// Canonical dedup key (includes GreyscaleToPalette so distinct brick/concrete palettes get distinct baked slices!)
			std::ostringstream keySs;
			keySs << mat.diffuseTex << '|' << mat.normalTex << '|'
				  << (mat.grayscaleToPaletteColor ? mat.greyscaleTex : std::string{}) << '|'
				  << (mat.grayscaleToPaletteColor ? static_cast<int>(std::round(mat.grayscaleToPaletteScale * 1000.0f)) : -1) << '|'
				  << (mat.twoSided ? '1' : '0') << (mat.alphaTest ? '1' : '0')
				  << (mat.isFoliage ? '1' : '0') << (mat.castShadow ? '1' : '0')
				  << '|' << static_cast<int>(mat.roughness * 100.0f)
				  << '|' << static_cast<int>(mat.metallic * 100.0f);
			mat.key = keySs.str();

			std::size_t subIdx = 0;
			if (const auto mit = subMeshByMat.find(mat.key); mit != subMeshByMat.end()) {
				subIdx = mit->second;
			} else {
				subIdx = a_out.subMeshes.size();
				subMeshByMat[mat.key] = subIdx;
				LoadedSubMesh sm{};
				sm.material = std::move(mat);
				a_out.subMeshes.push_back(std::move(sm));
			}

			LoadedSubMesh& dst = a_out.subMeshes[subIdx];
			const std::uint32_t uvOff = static_cast<std::uint32_t>((a_sh.vertexDesc >> (4 * 1 + 2)) & 0x3Cu);
			const std::uint32_t normOff = static_cast<std::uint32_t>((a_sh.vertexDesc >> (4 * 3 + 2)) & 0x3Cu);
			const std::uint32_t colOff = static_cast<std::uint32_t>((a_sh.vertexDesc >> (4 * 5 + 2)) & 0x3Cu);

			const std::uint32_t baseVert = static_cast<std::uint32_t>(dst.vertices.size());
			dst.vertices.resize(baseVert + a_sh.numVerts);

			for (std::uint32_t vi = 0; vi < a_sh.numVerts; ++vi) {
				const std::uint8_t* vp = a_sh.dataPtr + static_cast<std::size_t>(vi) * vertSize;
				float lp[3]{};
				if (fullPrec) {
					std::memcpy(lp, vp, 12);
				} else {
					std::uint16_t h[3]{};
					std::memcpy(h, vp, 6);
					lp[0] = HalfToFloat(h[0]);
					lp[1] = HalfToFloat(h[1]);
					lp[2] = HalfToFloat(h[2]);
				}
				if (!std::isfinite(lp[0]) || !std::isfinite(lp[1]) || !std::isfinite(lp[2])) {
					lp[0] = lp[1] = lp[2] = 0.0f;
				}

				MeshVertex mv{};
				TransformPoint(a_worldMat, lp, mv.pos);

				if (hasNormal && normOff + 3 <= vertSize) {
					const float ln[3]{
						(static_cast<float>(vp[normOff + 0]) / 255.0f) * 2.0f - 1.0f,
						(static_cast<float>(vp[normOff + 1]) / 255.0f) * 2.0f - 1.0f,
						(static_cast<float>(vp[normOff + 2]) / 255.0f) * 2.0f - 1.0f,
					};
					TransformNormal(a_worldMat, ln, mv.normal);
					// Architectural cutout decals (e.g. WindowSheetDeco/WindowFrameDecal/HitTechGlass) sit coplanar with
					// walls and rely on DFPrepass DepthBias; nudge 0.8 FO4 units (~1.1 cm) outward so distant Reverse-Z
					// & UNORM16 cluster quantization never Z-fight the underlying wall.
					if (isDecalShape) {
						constexpr float kDecalNormalBiasUnits = 0.8f;
						mv.pos[0] += mv.normal[0] * kDecalNormalBiasUnits;
						mv.pos[1] += mv.normal[1] * kDecalNormalBiasUnits;
						mv.pos[2] += mv.normal[2] * kDecalNormalBiasUnits;
					}
				}

				for (int k = 0; k < 3; ++k) {
					minB[k] = std::min(minB[k], mv.pos[k]);
					maxB[k] = std::max(maxB[k], mv.pos[k]);
				}

				if (hasUv && uvOff + 4 <= vertSize) {
					std::uint16_t hu[2]{};
					std::memcpy(hu, vp + uvOff, 4);
					const float u = HalfToFloat(hu[0]);
					const float v = HalfToFloat(hu[1]);
					if (std::isfinite(u) && std::isfinite(v)) {
						mv.uv[0] = u * dst.material.uvScale[0] + dst.material.uvOffset[0];
						mv.uv[1] = v * dst.material.uvScale[1] + dst.material.uvOffset[1];
					}
				}

				if (useVertexColorTint && colOff + 4 <= vertSize) {
					std::memcpy(mv.color, vp + colOff, 4);
				}

				dst.vertices[baseVert + vi] = mv;
			}

			const std::uint8_t* idxPtr = a_sh.dataPtr + vBytes;
			const bool flipWinding = (Determinant3x3(a_worldMat) < 0.0f);
			dst.indices.reserve(dst.indices.size() + static_cast<std::size_t>(a_sh.numTris) * 3u);
			for (std::uint32_t ti = 0; ti < a_sh.numTris; ++ti) {
				std::uint16_t tri[3]{};
				std::memcpy(tri, idxPtr + static_cast<std::size_t>(ti) * 6u, 6);
				if (tri[0] >= a_sh.numVerts || tri[1] >= a_sh.numVerts || tri[2] >= a_sh.numVerts ||
					tri[0] == tri[1] || tri[1] == tri[2] || tri[2] == tri[0]) {
					continue;
				}
				const std::uint32_t i0 = baseVert + tri[0];
				const std::uint32_t i1 = baseVert + (flipWinding ? tri[2] : tri[1]);
				const std::uint32_t i2 = baseVert + (flipWinding ? tri[1] : tri[2]);
				dst.indices.push_back(i0);
				dst.indices.push_back(i1);
				dst.indices.push_back(i2);

				// Accumulate triangle surface area for material importance ranking.
				const auto& p0 = dst.vertices[i0].pos;
				const auto& p1 = dst.vertices[i1].pos;
				const auto& p2 = dst.vertices[i2].pos;
				const float e1[3]{ p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] };
				const float e2[3]{ p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2] };
				const float cx = e1[1] * e2[2] - e1[2] * e2[1];
				const float cy = e1[2] * e2[0] - e1[0] * e2[2];
				const float cz = e1[0] * e2[1] - e1[1] * e2[0];
				dst.surfaceArea += 0.5f * std::sqrt(cx * cx + cy * cy + cz * cz);
			}
		};

		// Depth-limited scene graph traversal from root block 0 (handles cycles cleanly).
		auto walkNode = [&](auto&& a_self, std::int32_t a_blockId, const Mat4& a_parentMat, int a_depth) -> void {
			if (a_blockId < 0 || a_depth > 24) {
				return;
			}
			if (const auto nit = nodes.find(a_blockId); nit != nodes.end()) {
				const ParsedNode& nd = nit->second;
				if ((nd.flags & 1u) != 0 || IsSkippableNodeName(nd.name)) {
					return;
				}
				const Mat4 cur = Multiply(a_parentMat, nd.local);
				for (const std::int32_t ch : nd.children) {
					a_self(a_self, ch, cur, a_depth + 1);
				}
				return;
			}
			if (const auto sit = shapes.find(a_blockId); sit != shapes.end()) {
				const Mat4 cur = Multiply(a_parentMat, sit->second.local);
				emitShape(sit->second, cur);
			}
		};

		const Mat4 identity{};
		if (nodes.count(0) != 0 || shapes.count(0) != 0) {
			walkNode(walkNode, 0, identity, 0);
		} else {
			for (const auto& [id, sh] : shapes) {
				emitShape(sh, sh.local);
			}
		}

		// Prune empty submeshes.
		a_out.subMeshes.erase(
			std::remove_if(a_out.subMeshes.begin(), a_out.subMeshes.end(),
				[](const LoadedSubMesh& a_sm) { return a_sm.indices.size() < 3 || a_sm.vertices.empty(); }),
			a_out.subMeshes.end());

		if (a_out.subMeshes.empty() || minB[0] > maxB[0]) {
			return false;
		}

		a_out.boundCenter[0] = 0.5f * (minB[0] + maxB[0]);
		a_out.boundCenter[1] = 0.5f * (minB[1] + maxB[1]);
		a_out.boundCenter[2] = 0.5f * (minB[2] + maxB[2]);
		float maxR2 = 0.0f;
		for (const auto& sm : a_out.subMeshes) {
			for (const auto& v : sm.vertices) {
				const float dx = v.pos[0] - a_out.boundCenter[0];
				const float dy = v.pos[1] - a_out.boundCenter[1];
				const float dz = v.pos[2] - a_out.boundCenter[2];
				maxR2 = std::max(maxR2, dx * dx + dy * dy + dz * dz);
			}
		}
		a_out.boundRadius = std::max(1.0f, std::sqrt(maxR2));
		return true;
	}
}
