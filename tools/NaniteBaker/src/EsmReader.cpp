#include "EsmReader.h"
#include "Ba2Reader.h"
#include "Render/Scene/NaniteFormat.h"

#include "miniz.h"

#include <DirectXMath.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <set>

namespace cs::baker
{
	namespace
	{
		constexpr std::uint32_t MakeFourCC(char a, char b, char c, char d)
		{
			return static_cast<std::uint32_t>(static_cast<std::uint8_t>(a)) |
			       (static_cast<std::uint32_t>(static_cast<std::uint8_t>(b)) << 8) |
			       (static_cast<std::uint32_t>(static_cast<std::uint8_t>(c)) << 16) |
			       (static_cast<std::uint32_t>(static_cast<std::uint8_t>(d)) << 24);
		}

		constexpr std::uint32_t kGRUP = MakeFourCC('G', 'R', 'U', 'P');
		constexpr std::uint32_t kTES4 = MakeFourCC('T', 'E', 'S', '4');
		constexpr std::uint32_t kMSWP = MakeFourCC('M', 'S', 'W', 'P');
		constexpr std::uint32_t kSTAT = MakeFourCC('S', 'T', 'A', 'T');
		constexpr std::uint32_t kSCOL = MakeFourCC('S', 'C', 'O', 'L');
		constexpr std::uint32_t kMSTT = MakeFourCC('M', 'S', 'T', 'T');
		constexpr std::uint32_t kTREE = MakeFourCC('T', 'R', 'E', 'E');
		constexpr std::uint32_t kGRAS = MakeFourCC('G', 'R', 'A', 'S');
		constexpr std::uint32_t kTXST = MakeFourCC('T', 'X', 'S', 'T');
		constexpr std::uint32_t kLTEX = MakeFourCC('L', 'T', 'E', 'X');
		constexpr std::uint32_t kLAND = MakeFourCC('L', 'A', 'N', 'D');
		constexpr std::uint32_t kWRLD = MakeFourCC('W', 'R', 'L', 'D');
		constexpr std::uint32_t kCELL = MakeFourCC('C', 'E', 'L', 'L');
		constexpr std::uint32_t kREFR = MakeFourCC('R', 'E', 'F', 'R');

		constexpr std::uint32_t kEDID = MakeFourCC('E', 'D', 'I', 'D');
		constexpr std::uint32_t kMAST = MakeFourCC('M', 'A', 'S', 'T');
		constexpr std::uint32_t kMODL = MakeFourCC('M', 'O', 'D', 'L');
		constexpr std::uint32_t kMODS = MakeFourCC('M', 'O', 'D', 'S');
		constexpr std::uint32_t kMODC = MakeFourCC('M', 'O', 'D', 'C');
		constexpr std::uint32_t kCNAM = MakeFourCC('C', 'N', 'A', 'M');
		constexpr std::uint32_t kMNAM = MakeFourCC('M', 'N', 'A', 'M');
		constexpr std::uint32_t kTNAM = MakeFourCC('T', 'N', 'A', 'M');
		constexpr std::uint32_t kTX00 = MakeFourCC('T', 'X', '0', '0');
		constexpr std::uint32_t kTX01 = MakeFourCC('T', 'X', '0', '1');
		constexpr std::uint32_t kTX07 = MakeFourCC('T', 'X', '0', '7');
		constexpr std::uint32_t kOBND = MakeFourCC('O', 'B', 'N', 'D');
		constexpr std::uint32_t kONAM = MakeFourCC('O', 'N', 'A', 'M');
		constexpr std::uint32_t kDATA = MakeFourCC('D', 'A', 'T', 'A');
		constexpr std::uint32_t kDNAM = MakeFourCC('D', 'N', 'A', 'M');
		constexpr std::uint32_t kGNAM = MakeFourCC('G', 'N', 'A', 'M');
		constexpr std::uint32_t kBNAM = MakeFourCC('B', 'N', 'A', 'M');
		constexpr std::uint32_t kSNAM = MakeFourCC('S', 'N', 'A', 'M');
		constexpr std::uint32_t kXCLC = MakeFourCC('X', 'C', 'L', 'C');
		constexpr std::uint32_t kXCLW = MakeFourCC('X', 'C', 'L', 'W');
		constexpr std::uint32_t kVHGT = MakeFourCC('V', 'H', 'G', 'T');
		constexpr std::uint32_t kVNML = MakeFourCC('V', 'N', 'M', 'L');
		constexpr std::uint32_t kVCLR = MakeFourCC('V', 'C', 'L', 'R');
		constexpr std::uint32_t kBTXT = MakeFourCC('B', 'T', 'X', 'T');
		constexpr std::uint32_t kATXT = MakeFourCC('A', 'T', 'X', 'T');
		constexpr std::uint32_t kVTXT = MakeFourCC('V', 'T', 'X', 'T');
		constexpr std::uint32_t kNAME = MakeFourCC('N', 'A', 'M', 'E');
		constexpr std::uint32_t kXSCL = MakeFourCC('X', 'S', 'C', 'L');
		constexpr std::uint32_t kXMSP = MakeFourCC('X', 'M', 'S', 'P');
		constexpr std::uint32_t kXESP = MakeFourCC('X', 'E', 'S', 'P');
		constexpr std::uint32_t kXXXX = MakeFourCC('X', 'X', 'X', 'X');

		constexpr std::uint32_t kFlagMaster = 0x00000001u;
		constexpr std::uint32_t kFlagDeleted = 0x00000020u;
		constexpr std::uint32_t kFlagInitiallyDisabled = 0x00000800u;
		constexpr std::uint32_t kFlagVisibleWhenDistant = 0x00008000u;
		constexpr std::uint32_t kFlagCompressed = 0x00040000u;
		constexpr std::uint32_t kFlagEsl = 0x00000200u;
		constexpr std::uint32_t kPlayerRefFormId = 0x00000014u;

		std::string ToLowerAscii(std::string_view a_s)
		{
			std::string out(a_s);
			for (char& c : out) {
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			}
			return out;
		}

		std::uint32_t ReadU32(const std::uint8_t* a_p)
		{
			std::uint32_t v = 0;
			std::memcpy(&v, a_p, 4);
			return v;
		}

		std::int32_t ReadI32(const std::uint8_t* a_p)
		{
			std::int32_t v = 0;
			std::memcpy(&v, a_p, 4);
			return v;
		}

		std::uint16_t ReadU16(const std::uint8_t* a_p)
		{
			std::uint16_t v = 0;
			std::memcpy(&v, a_p, 2);
			return v;
		}

		std::int16_t ReadI16(const std::uint8_t* a_p)
		{
			std::int16_t v = 0;
			std::memcpy(&v, a_p, 2);
			return v;
		}

		float ReadF32(const std::uint8_t* a_p)
		{
			float v = 0.0f;
			std::memcpy(&v, a_p, 4);
			return v;
		}

		// Exact Fallout 4 NiMatrix3::FromEulerAnglesZXY(z, x, y) verified from f4_decomp (0x141B92840).
		// Returns row-vector rotation matrix kM such that v_world = XMVector3TransformNormal(v_local, kM).
		DirectX::XMMATRIX BuildFo4RotationMatrix(float a_rx, float a_ry, float a_rz)
		{
			const DirectX::XMMATRIX kX = DirectX::XMMatrixRotationX(-a_rx);
			const DirectX::XMMATRIX kY = DirectX::XMMatrixRotationY(-a_ry);
			const DirectX::XMMATRIX kZ = DirectX::XMMatrixRotationZ(-a_rz);
			return DirectX::XMMatrixMultiply(DirectX::XMMatrixMultiply(kY, kX), kZ);
		}

		DirectX::XMMATRIX BuildFo4Transform(const float a_pos[3], const float a_rot[3], float a_scale)
		{
			const DirectX::XMMATRIX S = DirectX::XMMatrixScaling(a_scale, a_scale, a_scale);
			const DirectX::XMMATRIX R = BuildFo4RotationMatrix(a_rot[0], a_rot[1], a_rot[2]);
			const DirectX::XMMATRIX T = DirectX::XMMatrixTranslation(a_pos[0], a_pos[1], a_pos[2]);
			return DirectX::XMMatrixMultiply(DirectX::XMMatrixMultiply(S, R), T);
		}

		// Stores row-vector affine matrix M into 3x4 column-dot rows: out.x = dot(row0.xyz, v) + row0.w.
		void StoreAffineRows(const DirectX::XMMATRIX& a_m, float a_row0[4], float a_row1[4], float a_row2[4])
		{
			DirectX::XMFLOAT4X4 f{};
			DirectX::XMStoreFloat4x4(&f, a_m);
			a_row0[0] = f._11;
			a_row0[1] = f._21;
			a_row0[2] = f._31;
			a_row0[3] = f._41;
			a_row1[0] = f._12;
			a_row1[1] = f._22;
			a_row1[2] = f._32;
			a_row1[3] = f._42;
			a_row2[0] = f._13;
			a_row2[1] = f._23;
			a_row2[2] = f._33;
			a_row2[3] = f._43;
		}

		struct PluginSlot
		{
			std::string name;
			bool isLight = false;
			std::uint32_t loadOrderPrefix = 0;  // full: idx << 24; light: 0xFE000000 | (eslIdx << 12)
		};

		struct FormIdMapper
		{
			std::vector<std::uint32_t> masterPrefixes;
			std::uint32_t selfPrefix = 0;
			bool selfIsLight = false;

			std::uint32_t Resolve(std::uint32_t a_raw) const
			{
				if (a_raw == 0) {
					return 0;
				}
				const std::uint32_t idx = (a_raw >> 24) & 0xFFu;
				if (idx < masterPrefixes.size()) {
					const std::uint32_t pfx = masterPrefixes[idx];
					if ((pfx & 0xFF000000u) == 0xFE000000u) {
						return pfx | (a_raw & 0x00000FFFu);
					}
					return pfx | (a_raw & 0x00FFFFFFu);
				}
				if (selfIsLight) {
					return selfPrefix | (a_raw & 0x00000FFFu);
				}
				return selfPrefix | (a_raw & 0x00FFFFFFu);
			}
		};

		bool DecompressRecordBody(
			const std::uint8_t* a_raw,
			std::uint32_t a_rawSize,
			std::uint32_t a_flags,
			std::vector<std::uint8_t>& a_scratch,
			const std::uint8_t*& a_outPtr,
			std::size_t& a_outSize)
		{
			if ((a_flags & kFlagCompressed) == 0) {
				a_outPtr = a_raw;
				a_outSize = a_rawSize;
				return true;
			}
			if (a_rawSize < 4) {
				return false;
			}
			const std::uint32_t uncompressedSize = ReadU32(a_raw);
			if (uncompressedSize > 64u * 1024u * 1024u) {
				return false;
			}
			a_scratch.resize(uncompressedSize);
			mz_ulong destLen = uncompressedSize;
			const int rc = mz_uncompress(a_scratch.data(), &destLen, a_raw + 4, a_rawSize - 4);
			if (rc != MZ_OK || destLen != uncompressedSize) {
				return false;
			}
			a_outPtr = a_scratch.data();
			a_outSize = uncompressedSize;
			return true;
		}

		template <class Fn>
		void ForEachSubrecord(const std::uint8_t* a_body, std::size_t a_size, Fn&& a_fn)
		{
			std::size_t p = 0;
			std::uint32_t nextLargeSize = 0;
			while (p + 6 <= a_size) {
				const std::uint32_t sig = ReadU32(a_body + p);
				const std::uint16_t sz16 = ReadU16(a_body + p + 4);
				p += 6;
				std::uint32_t sz = sz16;
				if (sig == kXXXX && sz16 == 4 && p + 4 <= a_size) {
					nextLargeSize = ReadU32(a_body + p);
					p += 4;
					continue;
				}
				if (sz == 0 && nextLargeSize > 0) {
					sz = nextLargeSize;
					nextLargeSize = 0;
				}
				if (p + sz > a_size) {
					break;
				}
				a_fn(sig, a_body + p, sz);
				p += sz;
			}
		}

		bool IsExcludedMeshPath(const std::string& a_normPath)
		{
			if (a_normPath.empty()) {
				return true;
			}
			if (a_normPath.find("markers\\") != std::string::npos ||
				a_normPath.find("marker") != std::string::npos && a_normPath.find("editor") != std::string::npos ||
				a_normPath.find("\\effects\\") != std::string::npos ||
				a_normPath.find("\\fx\\") != std::string::npos ||
				a_normPath.find("waterplane") != std::string::npos ||
				a_normPath.find("collision") != std::string::npos ||
				a_normPath.find("\\sky\\") != std::string::npos) {
				return true;
			}
			return false;
		}

		struct EnableNode
		{
			bool deletedOrDisabled = false;
			std::uint32_t enableParentId = 0;
			std::uint32_t enableParentFlags = 0;  // bit 0 = SetEnableStateToOppositeOfParent
		};

		struct RawRefr
		{
			std::uint32_t refrFormId = 0;
			std::uint32_t baseFormId = 0;
			std::uint32_t materialSwapId = 0;
			std::uint32_t enableParentId = 0;
			std::uint32_t enableParentFlags = 0;
			std::int16_t cellX = 0;
			std::int16_t cellY = 0;
			float pos[3]{};
			float rot[3]{};
			float scale = 1.0f;
			bool deletedOrDisabled = false;
			bool isVwd = false;
			bool hasData = false;
		};

		std::filesystem::path ResolvePluginFile(
			const std::filesystem::path& a_dataDir,
			const std::vector<std::filesystem::path>& a_overlayDirs,
			std::string_view a_name)
		{
			std::error_code ec;
			for (auto it = a_overlayDirs.rbegin(); it != a_overlayDirs.rend(); ++it) {
				const auto cand = *it / a_name;
				if (std::filesystem::is_regular_file(cand, ec)) {
					return cand;
				}
			}
			return a_dataDir / a_name;
		}

		// Collects interior-cell REFR enable-parent states so cross-cell XESP links resolve identically to engine runtime.
		void ParseInteriorEnableStates(
			const std::uint8_t* a_buf,
			std::size_t a_begin,
			std::size_t a_end,
			const FormIdMapper& a_mapper,
			std::unordered_map<std::uint32_t, EnableNode>& a_enableNodes,
			std::vector<std::uint8_t>& a_scratch)
		{
			std::size_t p = a_begin;
			while (p + 24 <= a_end) {
				const std::uint32_t sig = ReadU32(a_buf + p);
				const std::uint32_t sz = ReadU32(a_buf + p + 4);
				if (sig == kGRUP) {
					if (sz < 24 || p + sz > a_end) {
						break;
					}
					ParseInteriorEnableStates(a_buf, p + 24, p + sz, a_mapper, a_enableNodes, a_scratch);
					p += sz;
				} else {
					const std::size_t nextP = p + 24 + sz;
					if (nextP > a_end) {
						break;
					}
					if (sig == kREFR) {
						const std::uint32_t flags = ReadU32(a_buf + p + 8);
						const std::uint32_t fid = a_mapper.Resolve(ReadU32(a_buf + p + 12));
						const bool dis = ((flags & (kFlagDeleted | kFlagInitiallyDisabled)) != 0);
						std::uint32_t parentId = 0;
						std::uint32_t parentFlags = 0;
						if (!dis) {
							const std::uint8_t* body = nullptr;
							std::size_t bodySize = 0;
							if (DecompressRecordBody(a_buf + p + 24, sz, flags, a_scratch, body, bodySize)) {
								ForEachSubrecord(body, bodySize, [&](std::uint32_t a_sub, const std::uint8_t* a_d, std::uint32_t a_l) {
									if (a_sub == kXESP && a_l >= 8) {
										parentId = a_mapper.Resolve(ReadU32(a_d + 0));
										parentFlags = ReadU32(a_d + 4);
									}
								});
							}
						}
						if (dis || parentId != 0) {
							a_enableNodes[fid] = EnableNode{ dis, parentId, parentFlags };
						} else if (auto it = a_enableNodes.find(fid); it != a_enableNodes.end()) {
							it->second = EnableNode{};
						}
					}
					p = nextP;
				}
			}
		}

		std::uint64_t MakeCellLandKey(std::int16_t a_x, std::int16_t a_y)
		{
			return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(static_cast<std::int32_t>(a_x))) << 32) |
			       static_cast<std::uint64_t>(static_cast<std::uint32_t>(static_cast<std::int32_t>(a_y)));
		}

		void ParseLandRecord(
			const std::uint8_t* a_body,
			std::size_t a_bodySize,
			const FormIdMapper& a_mapper,
			std::int16_t a_cellX,
			std::int16_t a_cellY,
			float a_waterHeight,
			bool a_hasWaterHeight,
			std::unordered_map<std::uint64_t, CellLandGrid>& a_landCells)
		{
			if (a_cellX < -64 || a_cellX > 63 || a_cellY < -64 || a_cellY > 63) {
				return;
			}
			auto& grid = a_landCells[MakeCellLandKey(a_cellX, a_cellY)];
			grid.cellX = a_cellX;
			grid.cellY = a_cellY;
			if (a_hasWaterHeight) {
				grid.waterHeight = a_waterHeight;
				grid.hasWaterHeight = true;
			}

			bool hasVhgt = false;
			bool hasVnml = false;
			bool hasVclr = false;
			std::array<float, 1089> fullH{};
			std::array<std::uint8_t, 1089> fullNz{};
			fullNz.fill(255u);
			std::array<std::uint8_t, 1089 * 3> fullClr{};
			fullClr.fill(255u);

			std::array<std::uint32_t, 4> baseLtex{};
			struct OverlayLayer
			{
				std::uint32_t ltexId = 0;
				std::uint8_t quad = 0;
				std::uint16_t layer = 0;
				std::array<float, 289> weights{};
			};
			std::vector<OverlayLayer> overlays;
			overlays.reserve(16);

			ForEachSubrecord(a_body, a_bodySize, [&](std::uint32_t a_sub, const std::uint8_t* a_d, std::uint32_t a_l) {
				if (a_sub == kVHGT && a_l >= 1093u) {
					float rowH = ReadF32(a_d);
					const auto* deltas = reinterpret_cast<const std::int8_t*>(a_d + 4);
					for (int y = 0; y < 33; ++y) {
						rowH += static_cast<float>(deltas[y * 33]);
						float colH = rowH;
						fullH[static_cast<std::size_t>(y * 33)] = colH * 8.0f;
						for (int x = 1; x < 33; ++x) {
							colH += static_cast<float>(deltas[y * 33 + x]);
							fullH[static_cast<std::size_t>(y * 33 + x)] = colH * 8.0f;
						}
					}
					hasVhgt = true;
				} else if (a_sub == kVNML && a_l >= 3267u) {
					const auto* n = reinterpret_cast<const std::int8_t*>(a_d);
					for (std::size_t i = 0; i < 1089u; ++i) {
						const float nx = static_cast<float>(n[i * 3 + 0]);
						const float ny = static_cast<float>(n[i * 3 + 1]);
						const float nz = static_cast<float>(n[i * 3 + 2]);
						const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
						const float unitZ = (len > 1e-3f) ? std::clamp(nz / len, 0.0f, 1.0f) : 1.0f;
						fullNz[i] = static_cast<std::uint8_t>(std::round(unitZ * 255.0f));
					}
					hasVnml = true;
				} else if (a_sub == kVCLR && a_l >= 3267u) {
					std::memcpy(fullClr.data(), a_d, 3267u);
					hasVclr = true;
				} else if (a_sub == kBTXT && a_l >= 8u) {
					const std::uint32_t tid = a_mapper.Resolve(ReadU32(a_d));
					const std::uint8_t quad = a_d[4];
					if (quad < 4u) {
						baseLtex[quad] = tid;
					}
				} else if (a_sub == kATXT && a_l >= 8u) {
					OverlayLayer ov{};
					ov.ltexId = a_mapper.Resolve(ReadU32(a_d));
					ov.quad = a_d[4];
					ov.layer = ReadU16(a_d + 6);
					overlays.push_back(ov);
				} else if (a_sub == kVTXT && a_l >= 8u && !overlays.empty()) {
					auto& ov = overlays.back();
					const std::size_t count = a_l / 8u;
					for (std::size_t k = 0; k < count; ++k) {
						const std::uint16_t vpos = ReadU16(a_d + k * 8u);
						const float op = std::clamp(ReadF32(a_d + k * 8u + 4u), 0.0f, 1.0f);
						if (vpos < 289u) {
							ov.weights[vpos] = op;
						}
					}
				}
			});

			if (!hasVhgt) {
				return;
			}
			std::stable_sort(overlays.begin(), overlays.end(), [](const OverlayLayer& a, const OverlayLayer& b) {
				return a.layer < b.layer;
			});

			auto sampleLayerAt = [&](int a_vx, int a_vy, std::uint32_t& a_b0, std::uint32_t& a_b1, std::uint8_t& a_w0, std::uint8_t& a_w1) -> bool {
				const std::uint8_t quad = static_cast<std::uint8_t>((a_vx >= 16 ? 1 : 0) + (a_vy >= 16 ? 2 : 0));
				const int lx = (a_vx >= 16) ? (a_vx - 16) : a_vx;
				const int ly = (a_vy >= 16) ? (a_vy - 16) : a_vy;
				const std::size_t qVert = static_cast<std::size_t>(ly * 17 + lx);

				std::uint32_t best0 = 0, best1 = 0;
				float w0 = 0.0f, w1 = 0.0f;
				auto consider = [&](std::uint32_t a_id, float a_w) {
					if (a_id == 0 || a_w <= 0.04f) {
						return;
					}
					if (a_id == best0) {
						w0 = std::min(1.0f, w0 + a_w);
						return;
					}
					if (a_id == best1) {
						w1 = std::min(1.0f, w1 + a_w);
						if (w1 > w0) {
							std::swap(best0, best1);
							std::swap(w0, w1);
						}
						return;
					}
					if (a_w > w0) {
						best1 = best0;
						w1 = w0;
						best0 = a_id;
						w0 = a_w;
					} else if (a_w > w1) {
						best1 = a_id;
						w1 = a_w;
					}
				};

				float rem = 1.0f;
				for (int oi = static_cast<int>(overlays.size()) - 1; oi >= 0; --oi) {
					const auto& ov = overlays[static_cast<std::size_t>(oi)];
					if (ov.quad != quad) {
						continue;
					}
					const float ow = std::clamp(ov.weights[qVert], 0.0f, 1.0f);
					if (ow > 0.01f) {
						const float effW = ow * rem;
						rem *= (1.0f - ow);
						consider(ov.ltexId, effW);
					}
				}
				const float baseW = std::clamp(rem, 0.0f, 1.0f);
				if (baseLtex[quad] != 0 && baseW > 0.04f) {
					consider(baseLtex[quad], baseW);
				}
				if (best0 == 0 && overlays.empty() && baseLtex[quad] == 0) {
					return false;
				}
				a_b0 = best0;
				a_b1 = best1;
				a_w0 = static_cast<std::uint8_t>(std::clamp(std::round(w0 * 255.0f), 0.0f, 255.0f));
				a_w1 = static_cast<std::uint8_t>(std::clamp(std::round(w1 * 255.0f), 0.0f, 255.0f));
				return true;
			};

			for (int sy = 0; sy < 8; ++sy) {
				const int vy = sy * 4 + 2;
				for (int sx = 0; sx < 8; ++sx) {
					const int vx = sx * 4 + 2;
					const std::size_t si = static_cast<std::size_t>(sy * 8 + sx);
					const std::size_t vi = static_cast<std::size_t>(vy * 33 + vx);
					grid.height[si] = fullH[vi];
					grid.normalZ[si] = hasVnml ? fullNz[vi] : 255u;
					if (hasVclr) {
						grid.vclr[si][0] = fullClr[vi * 3 + 0];
						grid.vclr[si][1] = fullClr[vi * 3 + 1];
						grid.vclr[si][2] = fullClr[vi * 3 + 2];
					} else {
						grid.vclr[si][0] = 255u;
						grid.vclr[si][1] = 255u;
						grid.vclr[si][2] = 255u;
					}
					(void)sampleLayerAt(vx, vy, grid.ltex0[si], grid.ltex1[si], grid.weight0[si], grid.weight1[si]);
				}
			}

			// 16x16 per-cell sampling (3.66 m/texel) for unified distant terrain macro PBR albedo/roughness map.
			for (int my = 0; my < 16; ++my) {
				const int vy = my * 2 + 1;
				for (int mx = 0; mx < 16; ++mx) {
					const int vx = mx * 2 + 1;
					const std::size_t mi = static_cast<std::size_t>(my * 16 + mx);
					const std::size_t vi = static_cast<std::size_t>(vy * 33 + vx);
					if (hasVclr) {
						grid.macroVclr[mi][0] = fullClr[vi * 3 + 0];
						grid.macroVclr[mi][1] = fullClr[vi * 3 + 1];
						grid.macroVclr[mi][2] = fullClr[vi * 3 + 2];
					} else {
						grid.macroVclr[mi][0] = 255u;
						grid.macroVclr[mi][1] = 255u;
						grid.macroVclr[mi][2] = 255u;
					}
					(void)sampleLayerAt(vx, vy, grid.macroLtex0[mi], grid.macroLtex1[mi], grid.macroWeight0[mi], grid.macroWeight1[mi]);
				}
			}
		}

		void ParseWorldChildren(
			const std::uint8_t* a_buf,
			std::size_t a_begin,
			std::size_t a_end,
			const FormIdMapper& a_mapper,
			std::int16_t a_curCellX,
			std::int16_t a_curCellY,
			float a_curWaterHeight,
			bool a_hasWaterHeight,
			bool a_inPersistent,
			std::unordered_map<std::uint32_t, RawRefr>& a_refrs,
			std::unordered_map<std::uint32_t, EnableNode>& a_enableNodes,
			std::unordered_map<std::uint64_t, CellLandGrid>& a_landCells,
			std::vector<std::uint8_t>& a_scratch)
		{
			std::size_t p = a_begin;
			while (p + 24 <= a_end) {
				const std::uint32_t sig = ReadU32(a_buf + p);
				const std::uint32_t sz = ReadU32(a_buf + p + 4);
				if (sig == kGRUP) {
					if (sz < 24 || p + sz > a_end) {
						break;
					}
					const std::uint32_t groupType = ReadU32(a_buf + p + 12);
					// groupType: 1=WorldChildren, 4=ExtCellBlock, 5=ExtCellSubBlock, 6=CellChildren, 8=CellPersistent, 9=CellTemporary
					const bool childPersistent = a_inPersistent || (groupType == 8u);
					ParseWorldChildren(
						a_buf, p + 24, p + sz, a_mapper, a_curCellX, a_curCellY, a_curWaterHeight, a_hasWaterHeight,
						childPersistent, a_refrs, a_enableNodes, a_landCells, a_scratch);
					p += sz;
				} else {
					const std::uint32_t flags = ReadU32(a_buf + p + 8);
					const std::uint32_t rawFid = ReadU32(a_buf + p + 12);
					const std::size_t nextP = p + 24 + sz;
					if (nextP > a_end) {
						break;
					}
					if (sig == kCELL) {
						a_hasWaterHeight = false;
						a_curWaterHeight = 0.0f;
						const std::uint8_t* body = nullptr;
						std::size_t bodySize = 0;
						if (DecompressRecordBody(a_buf + p + 24, sz, flags, a_scratch, body, bodySize)) {
							ForEachSubrecord(body, bodySize, [&](std::uint32_t a_sub, const std::uint8_t* a_d, std::uint32_t a_l) {
								if (a_sub == kXCLC && a_l >= 8) {
									a_curCellX = static_cast<std::int16_t>(ReadI32(a_d + 0));
									a_curCellY = static_cast<std::int16_t>(ReadI32(a_d + 4));
								} else if (a_sub == kXCLW && a_l >= 4) {
									const float wh = ReadF32(a_d);
									if (std::isfinite(wh) && std::abs(wh) < 1.0e7f) {
										a_curWaterHeight = wh;
										a_hasWaterHeight = true;
									}
								}
							});
						}
					} else if (sig == kLAND && (flags & kFlagDeleted) == 0) {
						const std::uint8_t* body = nullptr;
						std::size_t bodySize = 0;
						if (DecompressRecordBody(a_buf + p + 24, sz, flags, a_scratch, body, bodySize)) {
							ParseLandRecord(
								body, bodySize, a_mapper, a_curCellX, a_curCellY, a_curWaterHeight, a_hasWaterHeight, a_landCells);
						}
					} else if (sig == kREFR) {
						const std::uint32_t fid = a_mapper.Resolve(rawFid);
						RawRefr& r = a_refrs[fid];
						r.refrFormId = fid;
						r.deletedOrDisabled = ((flags & (kFlagDeleted | kFlagInitiallyDisabled)) != 0);
						r.isVwd = ((flags & kFlagVisibleWhenDistant) != 0);
						r.enableParentId = 0;
						r.enableParentFlags = 0;
						if (!r.deletedOrDisabled) {
							const std::uint8_t* body = nullptr;
							std::size_t bodySize = 0;
							if (DecompressRecordBody(a_buf + p + 24, sz, flags, a_scratch, body, bodySize)) {
								ForEachSubrecord(body, bodySize, [&](std::uint32_t a_sub, const std::uint8_t* a_d, std::uint32_t a_l) {
									if (a_sub == kNAME && a_l >= 4) {
										r.baseFormId = a_mapper.Resolve(ReadU32(a_d));
									} else if (a_sub == kDATA && a_l >= 24) {
										r.pos[0] = ReadF32(a_d + 0);
										r.pos[1] = ReadF32(a_d + 4);
										r.pos[2] = ReadF32(a_d + 8);
										r.rot[0] = ReadF32(a_d + 12);
										r.rot[1] = ReadF32(a_d + 16);
										r.rot[2] = ReadF32(a_d + 20);
										r.hasData = true;
									} else if (a_sub == kXSCL && a_l >= 4) {
										const float sc = ReadF32(a_d);
										if (std::isfinite(sc) && sc > 0.01f && sc < 100.0f) {
											r.scale = sc;
										}
									} else if (a_sub == kXMSP && a_l >= 4) {
										r.materialSwapId = a_mapper.Resolve(ReadU32(a_d));
									} else if (a_sub == kXESP && a_l >= 8) {
										r.enableParentId = a_mapper.Resolve(ReadU32(a_d + 0));
										r.enableParentFlags = ReadU32(a_d + 4);
									}
								});
							}
							// Persistent cell refs sit at any world pos; derive true exterior grid cell from pos / 4096.
							if (r.hasData) {
								r.cellX = static_cast<std::int16_t>(std::floor(r.pos[0] / 4096.0f));
								r.cellY = static_cast<std::int16_t>(std::floor(r.pos[1] / 4096.0f));
							} else {
								r.cellX = a_curCellX;
								r.cellY = a_curCellY;
							}
						}
						if (r.deletedOrDisabled || r.enableParentId != 0) {
							a_enableNodes[fid] = EnableNode{ r.deletedOrDisabled, r.enableParentId, r.enableParentFlags };
						} else if (auto it = a_enableNodes.find(fid); it != a_enableNodes.end()) {
							it->second = EnableNode{};
						}
					}
					p = nextP;
				}
			}
		}

		// Inspects TES4 headers to build ordered plugin slots matching TESDataHandler::compiledFileCollection
		// (full plugins in load order, then light/ESL plugins in load order).
		std::vector<PluginSlot> BuildOrderedPluginSlots(
			const std::filesystem::path& a_dataDir,
			const std::vector<std::string>& a_activePlugins,
			const std::vector<std::filesystem::path>& a_overlayDirs,
			std::vector<std::string>* a_outCompiledNames = nullptr)
		{
			struct ParsedSlot
			{
				std::string name;
				bool isMaster = false;
				bool isLight = false;
			};
			std::vector<ParsedSlot> raw;
			raw.reserve(a_activePlugins.size());

			for (const auto& name : a_activePlugins) {
				const auto fullPath = ResolvePluginFile(a_dataDir, a_overlayDirs, name);
				std::ifstream ifs(fullPath, std::ios::binary);
				if (!ifs) {
					continue;
				}
				std::array<std::uint8_t, 24> hdr{};
				if (!ifs.read(reinterpret_cast<char*>(hdr.data()), 24) || ReadU32(hdr.data()) != kTES4) {
					continue;
				}
				const std::uint32_t flags = ReadU32(hdr.data() + 8);
				const std::string extLower = ToLowerAscii(fullPath.extension().string());
				const bool isLight = ((flags & kFlagEsl) != 0) || (extLower == ".esl");
				const bool isMaster = ((flags & kFlagMaster) != 0) || (extLower == ".esm") || (extLower == ".esl");
				raw.push_back(ParsedSlot{ name, isMaster, isLight });
			}

			// Masters load before non-masters while preserving relative load order (engine TESDataHandler contract).
			std::vector<PluginSlot> fullSlots;
			std::vector<PluginSlot> eslSlots;
			auto appendGroup = [&](bool a_masterOnly) {
				for (const auto& ps : raw) {
					if (ps.isMaster != a_masterOnly) {
						continue;
					}
					PluginSlot slot{};
					slot.name = ps.name;
					slot.isLight = ps.isLight;
					if (ps.isLight && eslSlots.size() < 4096u) {
						slot.loadOrderPrefix = 0xFE000000u | (static_cast<std::uint32_t>(eslSlots.size()) << 12);
						eslSlots.push_back(std::move(slot));
					} else {
						slot.loadOrderPrefix = static_cast<std::uint32_t>(fullSlots.size()) << 24;
						fullSlots.push_back(std::move(slot));
					}
				}
			};
			appendGroup(true);
			appendGroup(false);

			if (a_outCompiledNames) {
				a_outCompiledNames->clear();
				a_outCompiledNames->reserve(fullSlots.size() + eslSlots.size());
				for (const auto& s : fullSlots) {
					a_outCompiledNames->push_back(s.name);
				}
				for (const auto& s : eslSlots) {
					a_outCompiledNames->push_back(s.name);
				}
			}

			// Return in record-override application order (masters first, then plugins, preserving relative priority).
			std::vector<PluginSlot> combined;
			combined.reserve(fullSlots.size() + eslSlots.size());
			std::unordered_map<std::string, PluginSlot> byLower;
			for (const auto& s : fullSlots) {
				byLower[ToLowerAscii(s.name)] = s;
			}
			for (const auto& s : eslSlots) {
				byLower[ToLowerAscii(s.name)] = s;
			}
			for (bool masterOnly : { true, false }) {
				for (const auto& ps : raw) {
					if (ps.isMaster != masterOnly) {
						continue;
					}
					if (auto it = byLower.find(ToLowerAscii(ps.name)); it != byLower.end()) {
						combined.push_back(it->second);
					}
				}
			}
			return combined;
		}
	}

	std::vector<std::string> DiscoverActivePlugins(
		const std::filesystem::path& a_dataDir,
		const std::filesystem::path& a_pluginsTxtPath,
		const std::vector<std::filesystem::path>& a_overlayDirs,
		bool a_includeCreationClub)
	{
		std::vector<std::string> out;
		std::set<std::string> seen;
		std::error_code ec;

		auto tryAdd = [&](std::string_view a_name) {
			std::string s(a_name);
			while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) {
				s.pop_back();
			}
			if (s.empty() || s.front() == '#') {
				return;
			}
			const std::string low = ToLowerAscii(s);
			if (seen.count(low) != 0) {
				return;
			}
			const auto resolved = ResolvePluginFile(a_dataDir, a_overlayDirs, s);
			if (std::filesystem::is_regular_file(resolved, ec)) {
				seen.insert(low);
				out.push_back(std::move(s));
			}
		};

		// Official masters always load first in fixed Fallout 4 order.
		static constexpr std::array<const char*, 7> kOfficial = {
			"Fallout4.esm",
			"DLCRobot.esm",
			"DLCworkshop01.esm",
			"DLCCoast.esm",
			"DLCworkshop02.esm",
			"DLCworkshop03.esm",
			"DLCNukaWorld.esm",
		};
		for (const char* m : kOfficial) {
			tryAdd(m);
		}

		// AE / NG auto-loaded Creation Club list (Fallout4.ccc sitting next to Fallout4.exe).
		if (a_includeCreationClub) {
			const auto cccPath = a_dataDir.parent_path() / "Fallout4.ccc";
			if (std::filesystem::is_regular_file(cccPath, ec)) {
				std::ifstream ifs(cccPath);
				std::string line;
				while (std::getline(ifs, line)) {
					tryAdd(line);
				}
			}
		}

		// Parse plugins.txt if provided (lines starting with '*' are enabled in FO4).
		if (!a_pluginsTxtPath.empty() && std::filesystem::is_regular_file(a_pluginsTxtPath, ec)) {
			std::ifstream ifs(a_pluginsTxtPath);
			std::string line;
			while (std::getline(ifs, line)) {
				while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
					line.erase(0, 1);
				}
				if (line.empty() || line.front() == '#') {
					continue;
				}
				if (line.front() == '*') {
					line.erase(0, 1);
					tryAdd(line);
				}
			}
		}

		return out;
	}

	std::uint32_t ComputeActiveLoadOrderTag(
		const std::filesystem::path& a_dataDir,
		const std::vector<std::string>& a_activePlugins,
		const std::vector<std::filesystem::path>& a_overlayDirs)
	{
		std::vector<std::string> compiledOrder;
		(void)BuildOrderedPluginSlots(a_dataDir, a_activePlugins, a_overlayDirs, &compiledOrder);
		return cs::nanite::ComputePluginListHash32(compiledOrder);
	}

	bool ParseWorldSpaceFromPlugins(
		const std::filesystem::path& a_dataDir,
		const std::vector<std::string>& a_activePlugins,
		const EsmParseOptions& a_options,
		WorldSceneData& a_out,
		std::string& a_error,
		const std::vector<std::filesystem::path>& a_overlayDirs)
	{
		a_out = {};
		a_out.worldFormId = a_options.targetWorldFormId;

		const auto slots = BuildOrderedPluginSlots(a_dataDir, a_activePlugins, a_overlayDirs);
		std::unordered_map<std::string, std::uint32_t> pluginPrefixMap;
		for (const auto& slot : slots) {
			pluginPrefixMap[ToLowerAscii(slot.name)] = slot.loadOrderPrefix;
		}

		if (slots.empty()) {
			a_error = "No readable Fallout 4 plugins found in " + a_dataDir.string();
			return false;
		}

		std::unordered_map<std::uint32_t, RawRefr> allRefrs;
		allRefrs.reserve(655360);
		std::unordered_map<std::uint32_t, EnableNode> enableNodes;
		enableNodes.reserve(65536);
		std::vector<std::uint8_t> scratch;
		std::vector<std::uint8_t> fileBuf;

		for (const auto& slot : slots) {
			const auto fullPath = ResolvePluginFile(a_dataDir, a_overlayDirs, slot.name);
			std::ifstream ifs(fullPath, std::ios::binary | std::ios::ate);
			if (!ifs) {
				continue;
			}
			const auto fileSize = static_cast<std::size_t>(ifs.tellg());
			if (fileSize < 24) {
				continue;
			}
			fileBuf.resize(fileSize);
			ifs.seekg(0, std::ios::beg);
			if (!ifs.read(reinterpret_cast<char*>(fileBuf.data()), static_cast<std::streamsize>(fileSize))) {
				continue;
			}

			// Parse TES4 header to build per-file master prefix remap table.
			const std::uint32_t tes4Sz = ReadU32(fileBuf.data() + 4);
			FormIdMapper mapper{};
			mapper.selfPrefix = slot.loadOrderPrefix;
			mapper.selfIsLight = slot.isLight;
			if (24u + tes4Sz <= fileSize) {
				ForEachSubrecord(fileBuf.data() + 24, tes4Sz, [&](std::uint32_t a_sub, const std::uint8_t* a_d, std::uint32_t a_l) {
					if (a_sub == kMAST && a_l > 0) {
						std::string mast(reinterpret_cast<const char*>(a_d), a_l);
						while (!mast.empty() && mast.back() == '\0') {
							mast.pop_back();
						}
						const auto it = pluginPrefixMap.find(ToLowerAscii(mast));
						mapper.masterPrefixes.push_back(it != pluginPrefixMap.end() ? it->second : 0xFF000000u);
					}
				});
			}

			// Walk top-level GRUPs.
			std::size_t pos = 24u + tes4Sz;
			while (pos + 24 <= fileSize) {
				const std::uint32_t sig = ReadU32(fileBuf.data() + pos);
				const std::uint32_t sz = ReadU32(fileBuf.data() + pos + 4);
				if (sig != kGRUP) {
					if (pos + 24 + sz > fileSize) {
						break;
					}
					pos += 24 + sz;
					continue;
				}
				if (sz < 24 || pos + sz > fileSize) {
					break;
				}
				const std::uint32_t lbl = ReadU32(fileBuf.data() + pos + 8);
				const std::size_t grupEnd = pos + sz;

				if (lbl == kMSWP) {
					std::size_t p = pos + 24;
					while (p + 24 <= grupEnd) {
						const std::uint32_t rsig = ReadU32(fileBuf.data() + p);
						const std::uint32_t rsz = ReadU32(fileBuf.data() + p + 4);
						const std::uint32_t rflags = ReadU32(fileBuf.data() + p + 8);
						const std::uint32_t rfid = mapper.Resolve(ReadU32(fileBuf.data() + p + 12));
						if (rsig == kMSWP && p + 24 + rsz <= grupEnd) {
							const std::uint8_t* body = nullptr;
							std::size_t bodySz = 0;
							if (DecompressRecordBody(fileBuf.data() + p + 24, rsz, rflags, scratch, body, bodySz)) {
								MaterialSwapTable tbl{};
								std::string curOrig;
								ForEachSubrecord(body, bodySz, [&](std::uint32_t a_sub, const std::uint8_t* a_d, std::uint32_t a_l) {
									if (a_sub == kBNAM && a_l > 0) {
										curOrig = VirtualFileSystem::NormalizeAssetPath(
											std::string_view(reinterpret_cast<const char*>(a_d), a_l), "materials");
									} else if (a_sub == kSNAM && a_l > 0 && !curOrig.empty()) {
										std::string repl = VirtualFileSystem::NormalizeAssetPath(
											std::string_view(reinterpret_cast<const char*>(a_d), a_l), "materials");
										if (!repl.empty()) {
											tbl.replacements[curOrig].replacementPath = std::move(repl);
										}
									} else if (a_sub == kCNAM && a_l >= 4 && !curOrig.empty()) {
										const float remap = ReadF32(a_d);
										if (std::isfinite(remap) && remap >= 0.0f && remap <= 1.0f) {
											tbl.replacements[curOrig].colorRemapIndex = remap;
										}
									}
								});
								if (!tbl.replacements.empty()) {
									a_out.materialSwaps[rfid] = std::move(tbl);
								}
							}
						}
						p += 24 + rsz;
					}
				} else if (lbl == kSTAT || lbl == kSCOL || lbl == kMSTT || lbl == kTREE) {
					std::size_t p = pos + 24;
					while (p + 24 <= grupEnd) {
						const std::uint32_t rsig = ReadU32(fileBuf.data() + p);
						const std::uint32_t rsz = ReadU32(fileBuf.data() + p + 4);
						const std::uint32_t rflags = ReadU32(fileBuf.data() + p + 8);
						const std::uint32_t rfid = mapper.Resolve(ReadU32(fileBuf.data() + p + 12));
						if (p + 24 + rsz > grupEnd) {
							break;
						}
						if (rsig == lbl && (rflags & kFlagDeleted) == 0) {
							const std::uint8_t* body = nullptr;
							std::size_t bodySz = 0;
							if (DecompressRecordBody(fileBuf.data() + p + 24, rsz, rflags, scratch, body, bodySz)) {
								BaseObjectRecord rec{};
								rec.formId = rfid;
								rec.recordType = rsig;
								rec.flags = rflags;
								rec.isVisibleWhenDistant = ((rflags & kFlagVisibleWhenDistant) != 0);
								std::uint32_t curOnam = 0;
								ForEachSubrecord(body, bodySz, [&](std::uint32_t a_sub, const std::uint8_t* a_d, std::uint32_t a_l) {
									if (a_sub == kMODL && a_l > 0) {
										rec.modelPath = VirtualFileSystem::NormalizeAssetPath(
											std::string_view(reinterpret_cast<const char*>(a_d), a_l), "meshes");
									} else if (a_sub == kMODS && a_l >= 4) {
										rec.materialSwapId = mapper.Resolve(ReadU32(a_d));
									} else if (a_sub == kMODC && a_l >= 4) {
										const float remap = ReadF32(a_d);
										if (std::isfinite(remap) && remap >= 0.0f && remap <= 1.0f) {
											rec.colorRemapIndex = remap;
										}
									} else if (a_sub == kMNAM && a_l > 0) {
										// MNAM carries 4x260B LOD model filenames; non-empty first slot indicates LOD asset.
										if (a_d[0] != '\0') {
											rec.hasMnamLod = true;
										}
									} else if (a_sub == kOBND && a_l >= 12) {
										rec.obndMin[0] = static_cast<float>(ReadI16(a_d + 0));
										rec.obndMin[1] = static_cast<float>(ReadI16(a_d + 2));
										rec.obndMin[2] = static_cast<float>(ReadI16(a_d + 4));
										rec.obndMax[0] = static_cast<float>(ReadI16(a_d + 6));
										rec.obndMax[1] = static_cast<float>(ReadI16(a_d + 8));
										rec.obndMax[2] = static_cast<float>(ReadI16(a_d + 10));
										const float dx = 0.5f * (rec.obndMax[0] - rec.obndMin[0]);
										const float dy = 0.5f * (rec.obndMax[1] - rec.obndMin[1]);
										const float dz = 0.5f * (rec.obndMax[2] - rec.obndMin[2]);
										rec.obndRadius = std::sqrt(dx * dx + dy * dy + dz * dz);
									} else if (rsig == kSCOL && a_sub == kONAM && a_l >= 4) {
										curOnam = mapper.Resolve(ReadU32(a_d));
									} else if (rsig == kSCOL && a_sub == kDATA && curOnam != 0 && a_l >= 28) {
										const std::size_t count = a_l / 28u;
										for (std::size_t ci = 0; ci < count; ++ci) {
											const std::uint8_t* e = a_d + ci * 28u;
											StaticPartPlacement sp{};
											sp.baseFormId = curOnam;
											sp.pos[0] = ReadF32(e + 0);
											sp.pos[1] = ReadF32(e + 4);
											sp.pos[2] = ReadF32(e + 8);
											sp.rot[0] = ReadF32(e + 12);
											sp.rot[1] = ReadF32(e + 16);
											sp.rot[2] = ReadF32(e + 20);
											sp.scale = ReadF32(e + 24);
											if (!std::isfinite(sp.scale) || sp.scale <= 0.001f || sp.scale > 100.0f) {
												sp.scale = 1.0f;
											}
											rec.scolParts.push_back(sp);
										}
									}
								});
								a_out.baseObjects[rfid] = std::move(rec);
							}
						}
						p += 24 + rsz;
					}
				} else if (lbl == kGRAS) {
					std::size_t p = pos + 24;
					while (p + 24 <= grupEnd) {
						const std::uint32_t rsig = ReadU32(fileBuf.data() + p);
						const std::uint32_t rsz = ReadU32(fileBuf.data() + p + 4);
						const std::uint32_t rflags = ReadU32(fileBuf.data() + p + 8);
						const std::uint32_t rfid = mapper.Resolve(ReadU32(fileBuf.data() + p + 12));
						if (p + 24 + rsz > grupEnd) {
							break;
						}
						if (rsig == kGRAS && (rflags & kFlagDeleted) == 0) {
							const std::uint8_t* body = nullptr;
							std::size_t bodySz = 0;
							if (DecompressRecordBody(fileBuf.data() + p + 24, rsz, rflags, scratch, body, bodySz)) {
								GrassFormRecord gr{};
								gr.formId = rfid;
								ForEachSubrecord(body, bodySz, [&](std::uint32_t a_sub, const std::uint8_t* a_d, std::uint32_t a_l) {
									if (a_sub == kEDID && a_l > 0) {
										gr.edid.assign(reinterpret_cast<const char*>(a_d), a_l);
										while (!gr.edid.empty() && gr.edid.back() == '\0') {
											gr.edid.pop_back();
										}
									} else if (a_sub == kMODL && a_l > 0) {
										gr.modelPath = VirtualFileSystem::NormalizeAssetPath(
											std::string_view(reinterpret_cast<const char*>(a_d), a_l), "meshes");
									} else if (a_sub == kDATA && a_l >= 29u) {
										gr.density = a_d[0];
										gr.minSlopeDeg = a_d[1];
										gr.maxSlopeDeg = a_d[2];
										gr.distFromWater = ReadU16(a_d + 4);
										gr.underwaterState = ReadI32(a_d + 8);
										gr.positionRange = ReadF32(a_d + 12);
										gr.heightRange = ReadF32(a_d + 16);
										gr.colorRange = ReadF32(a_d + 20);
										gr.wavePeriod = ReadF32(a_d + 24);
										gr.flags = a_d[28];
									}
								});
								a_out.grassForms[rfid] = std::move(gr);
							}
						}
						p += 24 + rsz;
					}
				} else if (lbl == kTXST) {
					std::size_t p = pos + 24;
					while (p + 24 <= grupEnd) {
						const std::uint32_t rsig = ReadU32(fileBuf.data() + p);
						const std::uint32_t rsz = ReadU32(fileBuf.data() + p + 4);
						const std::uint32_t rflags = ReadU32(fileBuf.data() + p + 8);
						const std::uint32_t rfid = mapper.Resolve(ReadU32(fileBuf.data() + p + 12));
						if (p + 24 + rsz > grupEnd) {
							break;
						}
						if (rsig == kTXST && (rflags & kFlagDeleted) == 0) {
							const std::uint8_t* body = nullptr;
							std::size_t bodySz = 0;
							if (DecompressRecordBody(fileBuf.data() + p + 24, rsz, rflags, scratch, body, bodySz)) {
								TextureSetRecord ts{};
								ts.formId = rfid;
								ForEachSubrecord(body, bodySz, [&](std::uint32_t a_sub, const std::uint8_t* a_d, std::uint32_t a_l) {
									if (a_sub == kTX00 && a_l > 0) {
										ts.diffuseTex = VirtualFileSystem::NormalizeAssetPath(
											std::string_view(reinterpret_cast<const char*>(a_d), a_l), "textures");
									} else if (a_sub == kTX01 && a_l > 0) {
										ts.normalTex = VirtualFileSystem::NormalizeAssetPath(
											std::string_view(reinterpret_cast<const char*>(a_d), a_l), "textures");
									} else if (a_sub == kTX07 && a_l > 0) {
										ts.specularTex = VirtualFileSystem::NormalizeAssetPath(
											std::string_view(reinterpret_cast<const char*>(a_d), a_l), "textures");
									} else if (a_sub == kMNAM && a_l > 0) {
										ts.materialBgsm = VirtualFileSystem::NormalizeAssetPath(
											std::string_view(reinterpret_cast<const char*>(a_d), a_l), "materials");
									}
								});
								a_out.textureSets[rfid] = std::move(ts);
							}
						}
						p += 24 + rsz;
					}
				} else if (lbl == kLTEX) {
					std::size_t p = pos + 24;
					while (p + 24 <= grupEnd) {
						const std::uint32_t rsig = ReadU32(fileBuf.data() + p);
						const std::uint32_t rsz = ReadU32(fileBuf.data() + p + 4);
						const std::uint32_t rflags = ReadU32(fileBuf.data() + p + 8);
						const std::uint32_t rfid = mapper.Resolve(ReadU32(fileBuf.data() + p + 12));
						if (p + 24 + rsz > grupEnd) {
							break;
						}
						if (rsig == kLTEX && (rflags & kFlagDeleted) == 0) {
							const std::uint8_t* body = nullptr;
							std::size_t bodySz = 0;
							if (DecompressRecordBody(fileBuf.data() + p + 24, rsz, rflags, scratch, body, bodySz)) {
								LandTextureRecord lt{};
								lt.formId = rfid;
								ForEachSubrecord(body, bodySz, [&](std::uint32_t a_sub, const std::uint8_t* a_d, std::uint32_t a_l) {
									if (a_sub == kTNAM && a_l >= 4u) {
										lt.textureSetId = mapper.Resolve(ReadU32(a_d));
									} else if (a_sub == kSNAM && a_l >= 1u) {
										lt.specExponent = a_d[0];
									} else if (a_sub == kGNAM && a_l >= 4u) {
										lt.grassFormIds.push_back(mapper.Resolve(ReadU32(a_d)));
									}
								});
								a_out.landTextures[rfid] = std::move(lt);
							}
						}
						p += 24 + rsz;
					}
				} else if (lbl == kCELL) {
					ParseInteriorEnableStates(fileBuf.data(), pos + 24, grupEnd, mapper, enableNodes, scratch);
				} else if (lbl == kWRLD) {
					std::size_t p = pos + 24;
					std::uint32_t lastWorldFid = 0;
					while (p + 24 <= grupEnd) {
						const std::uint32_t rsig = ReadU32(fileBuf.data() + p);
						const std::uint32_t rsz = ReadU32(fileBuf.data() + p + 4);
						if (rsig == kWRLD) {
							const std::uint32_t rflags = ReadU32(fileBuf.data() + p + 8);
							lastWorldFid = mapper.Resolve(ReadU32(fileBuf.data() + p + 12));
							if (lastWorldFid == a_options.targetWorldFormId) {
								const std::uint8_t* body = nullptr;
								std::size_t bodySz = 0;
								if (DecompressRecordBody(fileBuf.data() + p + 24, rsz, rflags, scratch, body, bodySz)) {
									ForEachSubrecord(body, bodySz, [&](std::uint32_t a_sub, const std::uint8_t* a_d, std::uint32_t a_l) {
										if (a_sub == kEDID && a_l > 0 && a_out.worldEdid.empty()) {
											a_out.worldEdid.assign(reinterpret_cast<const char*>(a_d), a_l);
											while (!a_out.worldEdid.empty() && a_out.worldEdid.back() == '\0') {
												a_out.worldEdid.pop_back();
											}
										} else if (a_sub == kDNAM && a_l >= 8u) {
											const float wh = ReadF32(a_d + 4u);
											if (std::isfinite(wh) && std::abs(wh) < 1.0e7f) {
												a_out.defaultWaterHeight = wh;
											}
										}
									});
								}
							}
							p += 24 + rsz;
						} else if (rsig == kGRUP) {
							if (rsz < 24 || p + rsz > grupEnd) {
								break;
							}
							const std::uint32_t groupType = ReadU32(fileBuf.data() + p + 12);
							const std::uint32_t parentFid = mapper.Resolve(ReadU32(fileBuf.data() + p + 8));
							if (groupType == 1u &&
								(parentFid == a_options.targetWorldFormId || lastWorldFid == a_options.targetWorldFormId)) {
								ParseWorldChildren(
									fileBuf.data(), p + 24, p + rsz, mapper, 0, 0, 0.0f, false, false,
									allRefrs, enableNodes, a_out.landCells, scratch);
							}
							p += rsz;
						} else {
							p += 24 + rsz;
						}
					}
				}

				pos = grupEnd;
			}
		}

		// Recursive Bethesda XESP EnableParent resolver (eliminates Act-2 Prydwen, destroyed wrecks, CIT crater, etc.).
		auto isEffectivelyDisabled = [&](auto&& a_self, std::uint32_t a_fid, int a_depth) -> bool {
			if (a_depth > 16 || a_fid == 0 || a_fid == kPlayerRefFormId) {
				return false;
			}
			const auto it = enableNodes.find(a_fid);
			if (it == enableNodes.end()) {
				return false;
			}
			const EnableNode& node = it->second;
			if (node.deletedOrDisabled) {
				return true;
			}
			if (node.enableParentId != 0) {
				const bool parentDis = (node.enableParentId == kPlayerRefFormId) ? false : a_self(a_self, node.enableParentId, a_depth + 1);
				const bool opposite = (node.enableParentFlags & 1u) != 0u;
				return opposite ? !parentDis : parentDis;
			}
			return false;
		};

		// Filter active REFRs into distant WorldPlacements (expanding SCOL parts cleanly).
		std::int16_t minX = 32767, minY = 32767, maxX = -32768, maxY = -32768;
		a_out.placements.reserve(140000);

		for (const auto& [fid, refr] : allRefrs) {
			if (refr.deletedOrDisabled || !refr.hasData || refr.baseFormId == 0) {
				continue;
			}
			if (refr.enableParentId != 0 && isEffectivelyDisabled(isEffectivelyDisabled, fid, 0)) {
				continue;
			}
			// Clamp cell coordinates to valid 256x256 GPU LoadedCellMask range [-127..+126].
			if (refr.cellX < -127 || refr.cellX > 126 || refr.cellY < -127 || refr.cellY > 126) {
				continue;
			}
			const auto bit = a_out.baseObjects.find(refr.baseFormId);
			if (bit == a_out.baseObjects.end()) {
				continue;
			}
			const BaseObjectRecord& base = bit->second;
			const float effRadius = base.obndRadius * refr.scale;
			const bool isTerrainRockClutter =
				(base.modelPath.find("\\rocks\\") != std::string::npos) ||
				(base.modelPath.find("\\cliffs\\") != std::string::npos) ||
				(base.modelPath.find("\\rubble\\") != std::string::npos) ||
				(base.modelPath.find("\\debris\\") != std::string::npos) ||
				(base.modelPath.find("landscape\\ground") != std::string::npos);
			const bool isSmallFoliageClutter =
				(base.modelPath.find("stump") != std::string::npos) ||
				(base.modelPath.find("log") != std::string::npos) ||
				(base.modelPath.find("root") != std::string::npos) ||
				(base.modelPath.find("branch") != std::string::npos) ||
				(base.modelPath.find("shrub") != std::string::npos) ||
				(base.modelPath.find("bush") != std::string::npos) ||
				(base.modelPath.find("grass") != std::string::npos) ||
				(base.modelPath.find("fern") != std::string::npos) ||
				(base.modelPath.find("leafpile") != std::string::npos) ||
				(base.modelPath.find("deadwood") != std::string::npos);
			const bool isTree = (base.recordType == kTREE) ||
			                    (!isSmallFoliageClutter && !isTerrainRockClutter &&
									((base.modelPath.find("\\trees\\") != std::string::npos) ||
										(base.modelPath.find("foliage") != std::string::npos) ||
										(base.modelPath.find("tree") != std::string::npos)));
			const bool isVwd = refr.isVwd || base.isVisibleWhenDistant;
			const bool keep = isVwd || base.hasMnamLod ||
			                  (a_options.includeTrees && isTree && effRadius >= 200.0f) ||
			                  (!isTerrainRockClutter && effRadius >= a_options.minRadiusUnits);
			if (!keep) {
				continue;
			}

			const DirectX::XMMATRIX refrMat = BuildFo4Transform(refr.pos, refr.rot, refr.scale);
			const std::uint32_t refrMswp = refr.materialSwapId != 0 ? refr.materialSwapId : base.materialSwapId;

			auto emitOne = [&](std::uint32_t a_targetBaseId,
							   std::uint32_t a_mswpId,
							   const DirectX::XMMATRIX& a_worldMat,
							   float a_uniformScale,
							   bool a_partTree,
							   bool a_partLandmark) {
				const auto tIt = a_out.baseObjects.find(a_targetBaseId);
				if (tIt == a_out.baseObjects.end() || IsExcludedMeshPath(tIt->second.modelPath)) {
					return;
				}
				WorldPlacement wp{};
				wp.refrFormId = refr.refrFormId;
				wp.baseFormId = a_targetBaseId;
				wp.materialSwapId = a_mswpId != 0 ? a_mswpId : tIt->second.materialSwapId;
				wp.colorRemapIndex = (tIt->second.colorRemapIndex >= 0.0f) ? tIt->second.colorRemapIndex : base.colorRemapIndex;
				wp.cellX = refr.cellX;
				wp.cellY = refr.cellY;
				StoreAffineRows(a_worldMat, wp.row0, wp.row1, wp.row2);
				wp.uniformScale = a_uniformScale;
				wp.isTree = a_partTree || (tIt->second.recordType == kTREE);
				wp.isVwd = isVwd;
				wp.isLandmark = a_partLandmark || (tIt->second.obndRadius * a_uniformScale >= 900.0f);
				a_out.placements.push_back(wp);

				minX = std::min(minX, wp.cellX);
				minY = std::min(minY, wp.cellY);
				maxX = std::max(maxX, wp.cellX);
				maxY = std::max(maxY, wp.cellY);
			};

			if (base.recordType == kSCOL && !base.scolParts.empty()) {
				// Expand SCOL into shared STAT parts (filtering out tiny interior-grade sub-props).
				for (const auto& sp : base.scolParts) {
					const auto pit = a_out.baseObjects.find(sp.baseFormId);
					if (pit == a_out.baseObjects.end()) {
						continue;
					}
					const float partScale = refr.scale * sp.scale;
					const float partRad = pit->second.obndRadius * partScale;
					if (partRad < 220.0f && !pit->second.hasMnamLod && !pit->second.isVisibleWhenDistant) {
						continue;
					}
					const DirectX::XMMATRIX localMat = BuildFo4Transform(sp.pos, sp.rot, sp.scale);
					const DirectX::XMMATRIX worldMat = DirectX::XMMatrixMultiply(localMat, refrMat);
					emitOne(sp.baseFormId, refrMswp, worldMat, partScale, isTree, effRadius >= 900.0f);
				}
			} else if (!base.modelPath.empty()) {
				emitOne(base.formId, refrMswp, refrMat, refr.scale, isTree, effRadius >= 900.0f);
			}
		}

		if (a_out.placements.empty()) {
			minX = minY = maxX = maxY = 0;
		}
		a_out.minCellX = minX;
		a_out.minCellY = minY;
		a_out.maxCellX = maxX;
		a_out.maxCellY = maxY;
		if (a_out.worldEdid.empty()) {
			a_out.worldEdid = "Worldspace";
		}
		return true;
	}
}
