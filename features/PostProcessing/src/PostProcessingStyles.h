#pragma once

#include "PostProcessingSettings.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <toml++/toml.hpp>

namespace cs::features::post_processing
{
	// A curated or user-saved color grading style preset.
	// Applied on top of the neutral baseline in ACEScg / Oklch / SMH / SDR Lift-Gamma-Gain space,
	// baked into the 64^3 3D grading LUT (0.000 ms per-pixel runtime cost), optionally paired with
	// a curated open-license Creative LUT. Camera optics remain independent explicit sliders.
	struct ColorStylePreset
	{
		std::string id;
		std::string nameEn;
		std::string nameZh;
		std::string tagEn;
		std::string tagZh;
		std::string descEn;
		std::string descZh;
		std::string previewFile;  // File name under PostProcessing/Previews/ (optional)
		bool isBuiltin = true;
		bool isLutBacked = false;

		// -1 keeps the user's Look / tonemapper; >= 0 recommends a tonemapper index into kTonemappers
		// when the user is on the default Look (ACES) and styleWeight > 0.01.
		std::int32_t preferredTonemapper = -1;
		// Optional curve parameters for preferredTonemapper (all zero keeps the tonemapper's defaults; e.g. AgX Punchy).
		std::array<float, 8> preferredCurveParams{};
		// Base exposure adjustment (EV) baked into the 64^3 grading LUT so metering, local exposure and split-screen baseline stay untouched.
		float exposureOffsetEV = 0.0f;

		// Additive white balance offsets (temperature in hundreds of kelvin, tint green-magenta).
		float temperatureDelta = 0.0f;
		float tintDelta = 0.0f;

		// Multiplicative tonal & chroma scales (1.0 = neutral).
		float contrastMult = 1.0f;
		float saturationMult = 1.0f;
		float vibranceMult = 1.0f;
		float hueShift = 0.0f;  // Additive global Oklch hue shift (-0.5..0.5)

		// ACEScct log-space three-way gains (1.0 = neutral) and offsets (0.0 = neutral).
		settings::Float3 shadowsGain{ 1.0f, 1.0f, 1.0f };
		settings::Float3 midtonesGain{ 1.0f, 1.0f, 1.0f };
		settings::Float3 highlightsGain{ 1.0f, 1.0f, 1.0f };
		settings::Float3 shadowsOffset{ 0.0f, 0.0f, 0.0f };
		settings::Float3 midtonesOffset{ 0.0f, 0.0f, 0.0f };
		settings::Float3 highlightsOffset{ 0.0f, 0.0f, 0.0f };

		// Post-tonemap SDR Lift / Gamma / Gain (0.0 / 0.0 / 1.0 = neutral).
		settings::Float3 sdrLift{ 0.0f, 0.0f, 0.0f };
		settings::Float3 sdrGamma{ 0.0f, 0.0f, 0.0f };
		settings::Float3 sdrGain{ 1.0f, 1.0f, 1.0f };

		// Lightroom-style Oklch 7-band color mixer:
		// 0: Red, 1: Orange, 2: Yellow, 3: Green, 4: Cyan, 5: Blue, 6: Magenta
		// Each band is { hue (-1..1), vibrance (0..2, 1 neutral), luminance (-0.5..0.5) }.
		std::array<settings::Float3, 7> oklchMixer{ {
			{ 0.0f, 1.0f, 0.0f },
			{ 0.0f, 1.0f, 0.0f },
			{ 0.0f, 1.0f, 0.0f },
			{ 0.0f, 1.0f, 0.0f },
			{ 0.0f, 1.0f, 0.0f },
			{ 0.0f, 1.0f, 0.0f },
			{ 0.0f, 1.0f, 0.0f },
		} };

		// Optional bundled open-license Creative LUT file (under PostProcessing/LUTs/).
		std::string creativeLutFile;
		float creativeLutStrength = 0.0f;
	};

	inline constexpr std::string_view kDefaultStyleId = "natural_aces";
	inline constexpr auto kStylesFolder = L"Data\\F4SE\\Plugins\\FO4CommunityShaders\\PostProcessing\\Styles";
	inline constexpr auto kPreviewsFolder = L"Data\\F4SE\\Plugins\\FO4CommunityShaders\\PostProcessing\\Previews";
	inline constexpr auto kLutFolderRel = L"Data\\F4SE\\Plugins\\FO4CommunityShaders\\PostProcessing\\LUTs";

	// Built-in parametric styles (zero external file dependency) plus curated open-license film/cinema LUT styles.
	// LUT-backed entries are shown in the catalog only when their backing LUT file is present on disk (graceful degradation).
	inline const std::vector<ColorStylePreset>& BuiltinColorStyles()
	{
		static const std::vector<ColorStylePreset> styles = [] {
			std::vector<ColorStylePreset> list;
			list.reserve(18);

			// 1. Natural ACES (Default - strictly identity against the signed-off baseline)
			list.push_back(ColorStylePreset{
				.id = "natural_aces",
				.nameEn = "Natural ACES (Default)",
				.nameZh = "自然写实 (默认 ACES)",
				.tagEn = "Neutral",
				.tagZh = "写实中性",
				.descEn = "Signed-off physically neutral ACES baseline with accurate skies, foliage and skin tones.",
				.descZh = "已签字的写实中性基准，精准还原天空、植被与人物肤色，零偏色。",
				.previewFile = "natural_aces.png",
			});

			// 2. Wasteland Cinema (Kodak 2383 inspired Hollywood teal-amber film print)
			{
				ColorStylePreset s{
					.id = "wasteland_cinema",
					.nameEn = "Wasteland Cinema",
					.nameZh = "废土电影",
					.tagEn = "Cinematic",
					.tagZh = "电影青橙",
					.descEn = "Rich filmic contrast with subtle cool teal shadows, warm amber highlights and restrained greens.",
					.descZh = "影院胶片质感：暗部微冷青灰、高光微暖琥珀，收敛杂乱亮绿并突出铁锈与肤色。",
					.previewFile = "wasteland_cinema.png",
					.temperatureDelta = 2.0f,
					.tintDelta = 0.01f,
					.contrastMult = 1.07f,
					.saturationMult = 0.96f,
					.vibranceMult = 1.06f,
					.shadowsGain = { 0.95f, 1.00f, 1.05f },
					.midtonesGain = { 1.01f, 1.00f, 0.98f },
					.highlightsGain = { 1.05f, 1.01f, 0.94f },
					.shadowsOffset = { -0.008f, -0.001f, 0.006f },
					.sdrLift = { -0.006f, 0.000f, 0.005f },
				};
				// Oklch 7-band: warm rust reds/oranges, calm greens, deep cinematic cyan/blue
				s.oklchMixer[0] = { 0.02f, 1.08f, -0.01f };   // Red
				s.oklchMixer[1] = { -0.03f, 1.06f, 0.01f };   // Orange (skin & rust)
				s.oklchMixer[2] = { -0.06f, 0.90f, 0.00f };   // Yellow
				s.oklchMixer[3] = { -0.08f, 0.80f, -0.02f };  // Green (restrain neon grass)
				s.oklchMixer[4] = { 0.04f, 1.06f, 0.00f };    // Cyan
				s.oklchMixer[5] = { -0.04f, 0.94f, -0.02f };  // Blue
				list.push_back(std::move(s));
			}

			// 3. Boston Autumn (OpenDRT smooth highlight rolloff with warm nostalgic autumn foliage)
			{
				ColorStylePreset s{
					.id = "boston_autumn",
					.nameEn = "Boston Autumn Film",
					.nameZh = "波士顿秋日胶片",
					.tagEn = "Warm Film",
					.tagZh = "暖调胶片",
					.descEn = "OpenDRT smooth highlight rolloff with grounded shadows and warm Portra-inspired autumn foliage.",
					.descZh = "OpenDRT 顺滑高光滚降搭配扎实暗部，还原温暖怀旧的波士顿秋叶与自然人像肤色。",
					.previewFile = "boston_autumn.png",
					.preferredTonemapper = 10,  // OpenDRT
					.exposureOffsetEV = -0.20f,
					.temperatureDelta = 4.5f,
					.tintDelta = 0.02f,
					.contrastMult = 1.04f,
					.saturationMult = 1.03f,
					.vibranceMult = 1.08f,
					.shadowsGain = { 1.01f, 0.99f, 0.96f },
					.midtonesGain = { 1.02f, 1.01f, 0.97f },
					.highlightsGain = { 1.04f, 1.01f, 0.96f },
					.sdrLift = { 0.004f, 0.003f, 0.002f },
				};
				s.oklchMixer[0] = { 0.03f, 1.08f, 0.00f };    // Red
				s.oklchMixer[1] = { 0.02f, 1.12f, 0.02f };    // Orange (autumn leaves)
				s.oklchMixer[2] = { -0.03f, 1.10f, 0.02f };   // Yellow
				s.oklchMixer[3] = { -0.10f, 0.88f, -0.01f };  // Green -> olive autumn
				s.oklchMixer[5] = { -0.02f, 1.02f, 0.01f };   // Keep sky blue clean
				list.push_back(std::move(s));
			}

			// 4. Bleach Bypass (Gritty Post-Apocalyptic / Silver Retention)
			{
				ColorStylePreset s{
					.id = "bleach_bypass",
					.nameEn = "Bleach Bypass",
					.nameZh = "银盐跳漂末世",
					.tagEn = "Gritty",
					.tagZh = "硬派冷峻",
					.descEn = "High-contrast silver-retention look: desaturated foliage and skies while preserving rust, blood and fire.",
					.descZh = "经典电影跳漂银盐工艺：高反差冷峻质感，压低绿蓝杂色同时保留铁锈与火光警示色。",
					.previewFile = "bleach_bypass.png",
					.temperatureDelta = -2.5f,
					.contrastMult = 1.14f,
					.saturationMult = 0.76f,
					.vibranceMult = 0.92f,
					.shadowsGain = { 0.96f, 0.98f, 1.02f },
					.highlightsGain = { 1.03f, 1.02f, 1.00f },
					.shadowsOffset = { -0.006f, -0.005f, -0.002f },
				};
				s.oklchMixer[0] = { 0.00f, 1.22f, -0.01f };   // Keep rust/blood accents
				s.oklchMixer[1] = { -0.02f, 1.12f, 0.00f };   // Keep fire/rust
				s.oklchMixer[2] = { -0.04f, 0.78f, -0.01f };  // Mute yellows
				s.oklchMixer[3] = { -0.06f, 0.62f, -0.03f };  // Heavy mute green
				s.oklchMixer[4] = { 0.00f, 0.75f, -0.01f };   // Mute cyan
				s.oklchMixer[5] = { 0.00f, 0.78f, -0.02f };   // Cold steel blue
				list.push_back(std::move(s));
			}

			// 5. Crisp Photography (Modern mirrorless / AgX Punchy true-to-life clarity)
			{
				ColorStylePreset s{
					.id = "crisp_photography",
					.nameEn = "Crisp Photography",
					.nameZh = "现代写实摄影",
					.tagEn = "Photoreal",
					.tagZh = "高通透直出",
					.descEn = "Clean modern camera look using AgX Punchy highlight rolloff with rich depth, true skies and crisp micro-contrast.",
					.descZh = "无反相机写实直出风格：采用 AgX Punchy 高光滚降，蓝天清澈通透、暗部扎实且云层灯光无色偏。",
					.previewFile = "crisp_photography.png",
					.preferredTonemapper = 1,  // AgX Minimal + Punchy look parameters
					.preferredCurveParams = { 1.0f, 1.0f, 1.32f, 0.0f, 1.30f, 0.0f, 0.0f, 0.0f },
					.exposureOffsetEV = -0.55f,
					.contrastMult = 1.02f,
					.saturationMult = 1.00f,
					.vibranceMult = 1.05f,
				};
				s.oklchMixer[3] = { -0.02f, 0.96f, 0.00f };
				s.oklchMixer[5] = { 0.00f, 1.04f, -0.01f };
				list.push_back(std::move(s));
			}

			// 6. Classic Commonwealth (Restrained FO3/NV nostalgic olive-amber)
			{
				ColorStylePreset s{
					.id = "classic_commonwealth",
					.nameEn = "Classic Commonwealth",
					.nameZh = "经典辐射复古",
					.tagEn = "Vintage FO",
					.tagZh = "辐射怀旧",
					.descEn = "Restrained homage to Fallout 3 & New Vegas olive-amber atmosphere while keeping modern PBR clarity.",
					.descZh = "克制致敬《辐射3/新维加斯》橄榄绿与琥珀废土氛围，同时保留现代 PBR 清晰黑位与自然肤色。",
					.previewFile = "classic_commonwealth.png",
					.temperatureDelta = 3.0f,
					.tintDelta = -0.08f,  // Subtle olive green bias
					.contrastMult = 1.05f,
					.saturationMult = 0.88f,
					.vibranceMult = 0.96f,
					.shadowsGain = { 0.95f, 1.02f, 0.94f },
					.midtonesGain = { 1.01f, 1.02f, 0.94f },
					.highlightsGain = { 1.04f, 1.02f, 0.92f },
				};
				s.oklchMixer[1] = { 0.04f, 1.04f, 0.01f };  // Protect skin warmth against green tint
				s.oklchMixer[2] = { -0.04f, 0.95f, 0.00f };
				s.oklchMixer[3] = { -0.05f, 0.85f, -0.02f };
				s.oklchMixer[5] = { -0.06f, 0.80f, -0.01f };
				list.push_back(std::move(s));
			}

			// 7. Nordic Overcast (Cool Moody Noir)
			{
				ColorStylePreset s{
					.id = "nordic_overcast",
					.nameEn = "Nordic Overcast",
					.nameZh = "北欧冷冽阴郁",
					.tagEn = "Cool Moody",
					.tagZh = "冷调氛围",
					.descEn = "Cool 6000K slate shadows with crisp silver highlights and restrained chroma, ideal for rain and mist.",
					.descZh = "6000K 微冷白平衡、冷岩灰暗部与银白通透高光，极适合雨雾与孤寂废土探索。",
					.previewFile = "nordic_overcast.png",
					.temperatureDelta = -5.0f,
					.tintDelta = -0.01f,
					.contrastMult = 1.06f,
					.saturationMult = 0.86f,
					.vibranceMult = 1.02f,
					.shadowsGain = { 0.94f, 0.99f, 1.06f },
					.midtonesGain = { 0.97f, 1.00f, 1.03f },
					.highlightsGain = { 1.00f, 1.01f, 1.02f },
					.sdrLift = { -0.004f, 0.000f, 0.006f },
				};
				s.oklchMixer[2] = { 0.00f, 0.84f, 0.00f };
				s.oklchMixer[3] = { 0.04f, 0.78f, -0.02f };
				s.oklchMixer[4] = { 0.02f, 1.08f, 0.00f };
				s.oklchMixer[5] = { 0.00f, 1.04f, -0.01f };
				list.push_back(std::move(s));
			}

			// 8. Vibrant Next-Gen (Clean AAA sunny pop)
			{
				ColorStylePreset s{
					.id = "vibrant_nextgen",
					.nameEn = "Vibrant Next-Gen",
					.nameZh = "鲜活次世代",
					.tagEn = "Vibrant",
					.tagZh = "明快通透",
					.descEn = "Open-world AAA vibrancy with deep azure skies, lively foliage and sparkling water without highlight clipping.",
					.descZh = "现代 3A 开放世界晴朗观感：增强蓝天、植被与水体鲜活通透度，同时严控高光不溢出。",
					.previewFile = "vibrant_nextgen.png",
					.temperatureDelta = 1.0f,
					.contrastMult = 1.05f,
					.saturationMult = 1.08f,
					.vibranceMult = 1.18f,
					.highlightsGain = { 1.01f, 1.01f, 1.00f },
				};
				s.oklchMixer[1] = { 0.00f, 1.06f, 0.01f };
				s.oklchMixer[3] = { -0.02f, 1.08f, 0.01f };
				s.oklchMixer[4] = { 0.00f, 1.12f, 0.01f };
				s.oklchMixer[5] = { 0.00f, 1.12f, -0.01f };
				list.push_back(std::move(s));
			}

			// 9..15. Curated Open-License Film & Cinema LUT Presets (MIT license; gracefully hidden if LUT files missing).
			// Calibrated directly on the signed-off ACES base with per-LUT exposure, contrast and black-floor anchoring
			// so every stock preserves grounded shadows and matched mid-grey without milky washout.
			struct LutStyleDef
			{
				const char* id;
				const char* nameEn;
				const char* nameZh;
				const char* tagEn;
				const char* tagZh;
				const char* descEn;
				const char* descZh;
				const char* file;
				float lutStrength;
				float contrastMult;
				float exposureOffsetEV;
				float blackAnchorLift;
			};
			constexpr std::array kLutDefs{
				LutStyleDef{ "lut_kodak_2383", "Film: Kodak 2383 Cinema", "胶片：柯达 2383 电影拷贝", "Cinema LUT", "电影胶片",
					"Open-source Kodak 2383 D65 print film emulation: classic cinema contrast with warm golden highlights and teal skies.",
					"开源柯达 2383 D65 院线拷贝胶片模拟：经典电影厚重反差，高光暖金、天空微青。",
					"Cinema_Kodak_2383_D65.png", 0.62f, 0.96f, -0.22f, 0.0f },
				LutStyleDef{ "lut_fuji_3513", "Film: Fujifilm 3513 Cinema", "胶片：富士 3513 电影拷贝", "Cinema LUT", "电影胶片",
					"Open-source Fujifilm 3513 print film emulation with refined emerald-cyan shadows and crisp cinematic skin tones.",
					"开源富士 3513 电影胶片模拟：标志性细腻青绿暗部过渡与温润自然肤色。",
					"Cinema_Fuji_3513_D65.png", 0.62f, 0.96f, -0.20f, 0.0f },
				LutStyleDef{ "lut_classic_chrome", "Film: Fuji Classic Chrome", "胶片：富士经典克罗姆", "Documentary LUT", "写实纪实",
					"Fujifilm X-Trans Classic Chrome open simulation: restrained documentary color with deep shadows and cyan-steel skies.",
					"开源富士 Classic Chrome 模拟：硬朗克制的纪实色彩、深邃阴影与清冷天空，极度契合废土质感。",
					"Film_Fuji_Classic_Chrome.png", 0.80f, 1.05f, -0.28f, 0.0f },
				LutStyleDef{ "lut_portra_400", "Film: Kodak Portra 400", "胶片：柯达 Portra 400", "Analog LUT", "人像负片",
					"Pat David / RawTherapee open film simulation: warm creamy analog highlights and natural portrait skin tones.",
					"开源经典负片模拟（RawTherapee/G'MIC）：奶油般柔和暖调高光与细腻人像肤色。",
					"Film_Kodak_Portra_400.png", 0.75f, 1.04f, -0.28f, -0.010f },
				LutStyleDef{ "lut_fuji_velvia", "Film: Fuji Velvia 50", "胶片：富士 Velvia 50", "Slide LUT", "浓郁风光",
					"Pat David / RawTherapee open slide film simulation: vivid jewel-toned landscape greens, deep azure skies and rich depth.",
					"开源传奇风光反转片：植被翠绿浓郁、天空深邃通透，极具大片光影张力。",
					"Film_Fuji_Velvia_50.png", 0.75f, 1.04f, 0.12f, 0.0f },
				LutStyleDef{ "lut_fuji_superia", "Film: Fuji Superia 400", "胶片：富士 Superia 400", "Analog LUT", "青绿胶片",
					"Pat David / RawTherapee open 35mm film simulation: signature Japanese cool emerald shadows and nostalgic warmth.",
					"开源经典 35mm 负片：标志性日系冷青绿暗部与浓郁胶片氛围。",
					"Film_Fuji_Superia_400.png", 0.75f, 1.08f, -0.32f, -0.018f },
				LutStyleDef{ "lut_trix_400", "Film: Kodak Tri-X 400 (B&W)", "胶片：柯达 Tri-X 400 (黑白)", "Monochrome", "黑白纪实",
					"Pat David / RawTherapee classic silver-gelatin monochrome film simulation for noir wasteland photography.",
					"开源传奇银盐黑白胶片模拟：扎实黑位与锐利明暗层次，适合黑色电影风废土摄影。",
					"Film_Kodak_TriX_400_BW.png", 1.00f, 1.14f, -0.32f, -0.038f },
			};
			for (const auto& def : kLutDefs) {
				list.push_back(ColorStylePreset{
					.id = def.id,
					.nameEn = def.nameEn,
					.nameZh = def.nameZh,
					.tagEn = def.tagEn,
					.tagZh = def.tagZh,
					.descEn = def.descEn,
					.descZh = def.descZh,
					.previewFile = std::string(def.id) + ".png",
					.isBuiltin = true,
					.isLutBacked = true,
					.preferredTonemapper = -1,
					.exposureOffsetEV = def.exposureOffsetEV,
					.contrastMult = def.contrastMult,
					.sdrLift = { def.blackAnchorLift, def.blackAnchorLift, def.blackAnchorLift },
					.creativeLutFile = def.file,
					.creativeLutStrength = def.lutStrength,
				});
			}
			return list;
		}();
		return styles;
	}

	inline bool HasBundledLutFile(std::string_view a_fileName, const std::filesystem::path& a_lutFolder = kLutFolderRel)
	{
		if (a_fileName.empty())
			return false;
		std::error_code ec;
		return std::filesystem::is_regular_file(a_lutFolder / std::filesystem::path(a_fileName).filename(), ec);
	}

	inline settings::Float3 ReadFloat3(const toml::table& a_tbl, std::string_view a_key, settings::Float3 a_default)
	{
		if (const auto* arr = a_tbl[a_key].as_array(); arr && arr->size() >= 3) {
			settings::Float3 out = a_default;
			for (std::size_t i = 0; i < 3; ++i) {
				if (auto v = (*arr)[i].value<double>())
					out[i] = static_cast<float>(*v);
			}
			return out;
		}
		return a_default;
	}

	inline toml::array WriteFloat3(const settings::Float3& a_v)
	{
		toml::array arr;
		arr.push_back(static_cast<double>(a_v[0]));
		arr.push_back(static_cast<double>(a_v[1]));
		arr.push_back(static_cast<double>(a_v[2]));
		return arr;
	}

	inline std::optional<ColorStylePreset> LoadUserStyleFile(const std::filesystem::path& a_path)
	{
		try {
			const auto tbl = toml::parse_file(a_path.c_str());
			ColorStylePreset s;
			s.isBuiltin = false;
			s.id = a_path.stem().string();
			s.nameEn = tbl["name_en"].value_or(tbl["name"].value_or(s.id));
			s.nameZh = tbl["name_zh"].value_or(s.nameEn);
			s.tagEn = tbl["tag_en"].value_or(std::string("Custom"));
			s.tagZh = tbl["tag_zh"].value_or(std::string("自定义"));
			s.descEn = tbl["desc_en"].value_or(std::string("User-saved color style preset."));
			s.descZh = tbl["desc_zh"].value_or(std::string("玩家自定义保存的调色风格预设。"));
			s.previewFile = tbl["preview"].value_or(s.id + ".png");
			s.preferredTonemapper = static_cast<std::int32_t>(tbl["preferred_tonemapper"].value_or(-1));
			s.exposureOffsetEV = static_cast<float>(tbl["exposure_offset_ev"].value_or(0.0));
			s.temperatureDelta = static_cast<float>(tbl["temperature_delta"].value_or(0.0));
			s.tintDelta = static_cast<float>(tbl["tint_delta"].value_or(0.0));
			s.contrastMult = static_cast<float>(tbl["contrast_mult"].value_or(1.0));
			s.saturationMult = static_cast<float>(tbl["saturation_mult"].value_or(1.0));
			s.vibranceMult = static_cast<float>(tbl["vibrance_mult"].value_or(1.0));
			s.hueShift = static_cast<float>(tbl["hue_shift"].value_or(0.0));
			s.shadowsGain = ReadFloat3(tbl, "shadows_gain", s.shadowsGain);
			s.midtonesGain = ReadFloat3(tbl, "midtones_gain", s.midtonesGain);
			s.highlightsGain = ReadFloat3(tbl, "highlights_gain", s.highlightsGain);
			s.shadowsOffset = ReadFloat3(tbl, "shadows_offset", s.shadowsOffset);
			s.midtonesOffset = ReadFloat3(tbl, "midtones_offset", s.midtonesOffset);
			s.highlightsOffset = ReadFloat3(tbl, "highlights_offset", s.highlightsOffset);
			s.sdrLift = ReadFloat3(tbl, "sdr_lift", s.sdrLift);
			s.sdrGamma = ReadFloat3(tbl, "sdr_gamma", s.sdrGamma);
			s.sdrGain = ReadFloat3(tbl, "sdr_gain", s.sdrGain);
			static constexpr std::array<std::string_view, 7> kBandKeys{
				"oklch_red", "oklch_orange", "oklch_yellow", "oklch_green", "oklch_cyan", "oklch_blue", "oklch_magenta"
			};
			for (std::size_t i = 0; i < 7; ++i)
				s.oklchMixer[i] = ReadFloat3(tbl, kBandKeys[i], s.oklchMixer[i]);
			s.creativeLutFile = tbl["creative_lut"].value_or(std::string{});
			s.creativeLutStrength = static_cast<float>(tbl["creative_lut_strength"].value_or(0.0));
			s.isLutBacked = !s.creativeLutFile.empty();
			return s;
		} catch (...) {
			return std::nullopt;
		}
	}

	inline bool SaveUserStyleFile(const std::filesystem::path& a_dir, const ColorStylePreset& a_style, std::string& a_error)
	{
		try {
			std::error_code ec;
			std::filesystem::create_directories(a_dir, ec);
			toml::table tbl;
			tbl.insert("name_en", a_style.nameEn);
			tbl.insert("name_zh", a_style.nameZh);
			tbl.insert("tag_en", a_style.tagEn);
			tbl.insert("tag_zh", a_style.tagZh);
			tbl.insert("desc_en", a_style.descEn);
			tbl.insert("desc_zh", a_style.descZh);
			if (!a_style.previewFile.empty())
				tbl.insert("preview", a_style.previewFile);
			tbl.insert("preferred_tonemapper", static_cast<std::int64_t>(a_style.preferredTonemapper));
			tbl.insert("exposure_offset_ev", static_cast<double>(a_style.exposureOffsetEV));
			tbl.insert("temperature_delta", static_cast<double>(a_style.temperatureDelta));
			tbl.insert("tint_delta", static_cast<double>(a_style.tintDelta));
			tbl.insert("contrast_mult", static_cast<double>(a_style.contrastMult));
			tbl.insert("saturation_mult", static_cast<double>(a_style.saturationMult));
			tbl.insert("vibrance_mult", static_cast<double>(a_style.vibranceMult));
			tbl.insert("hue_shift", static_cast<double>(a_style.hueShift));
			tbl.insert("shadows_gain", WriteFloat3(a_style.shadowsGain));
			tbl.insert("midtones_gain", WriteFloat3(a_style.midtonesGain));
			tbl.insert("highlights_gain", WriteFloat3(a_style.highlightsGain));
			tbl.insert("shadows_offset", WriteFloat3(a_style.shadowsOffset));
			tbl.insert("midtones_offset", WriteFloat3(a_style.midtonesOffset));
			tbl.insert("highlights_offset", WriteFloat3(a_style.highlightsOffset));
			tbl.insert("sdr_lift", WriteFloat3(a_style.sdrLift));
			tbl.insert("sdr_gamma", WriteFloat3(a_style.sdrGamma));
			tbl.insert("sdr_gain", WriteFloat3(a_style.sdrGain));
			static constexpr std::array<std::string_view, 7> kBandKeys{
				"oklch_red", "oklch_orange", "oklch_yellow", "oklch_green", "oklch_cyan", "oklch_blue", "oklch_magenta"
			};
			for (std::size_t i = 0; i < 7; ++i)
				tbl.insert(kBandKeys[i], WriteFloat3(a_style.oklchMixer[i]));
			tbl.insert("creative_lut", a_style.creativeLutFile);
			tbl.insert("creative_lut_strength", static_cast<double>(a_style.creativeLutStrength));

			const auto path = a_dir / (a_style.id + ".toml");
			std::ofstream out(path, std::ios::binary | std::ios::trunc);
			if (!out) {
				a_error = "cannot write style file";
				return false;
			}
			out << tbl << "\n";
			return out.good();
		} catch (const std::exception& e) {
			a_error = e.what();
			return false;
		}
	}

	inline std::vector<ColorStylePreset> BuildColorStyleCatalog(
		const std::filesystem::path& a_stylesDir = kStylesFolder,
		const std::filesystem::path& a_lutDir = kLutFolderRel)
	{
		std::vector<ColorStylePreset> catalog;
		for (const auto& s : BuiltinColorStyles()) {
			if (s.isLutBacked && !HasBundledLutFile(s.creativeLutFile, a_lutDir))
				continue;
			catalog.push_back(s);
		}
		std::error_code ec;
		if (std::filesystem::is_directory(a_stylesDir, ec)) {
			std::vector<std::filesystem::path> files;
			for (const auto& entry : std::filesystem::directory_iterator(a_stylesDir, ec)) {
				if (entry.is_regular_file(ec) && entry.path().extension() == ".toml")
					files.push_back(entry.path());
			}
			std::ranges::sort(files);
			for (const auto& p : files) {
				if (auto userStyle = LoadUserStyleFile(p))
					catalog.push_back(std::move(*userStyle));
			}
		}
		return catalog;
	}

	inline const ColorStylePreset* FindColorStyle(const std::vector<ColorStylePreset>& a_catalog, std::string_view a_id)
	{
		if (a_id.empty())
			return a_catalog.empty() ? nullptr : &a_catalog.front();
		for (const auto& s : a_catalog) {
			if (s.id == a_id)
				return &s;
		}
		return a_catalog.empty() ? nullptr : &a_catalog.front();
	}

	// Compose a ColorStylePreset onto resolved frame Settings with effective weight a_weight in [0, 1].
	// Strictly identity when a_weight <= 0 or on Natural ACES (default).
	// Exposure calibration is baked into gradingExposure (inside the 64^3 3D LUT) so metering, local exposure
	// and the split-screen baseline LUT remain completely unperturbed.
	inline void ApplyColorStyle(Settings& a_values, float& a_creativeLutStrength,
		const ColorStylePreset& a_style, float a_weight, bool a_allowTonemapperOverride)
	{
		const float w = std::clamp(a_weight, 0.0f, 1.0f);
		if (w <= 1e-5f || a_style.id == kDefaultStyleId)
			return;

		if (a_allowTonemapperOverride && a_style.preferredTonemapper >= 0 &&
			static_cast<std::size_t>(a_style.preferredTonemapper) < kTonemappers.size() && w > 0.01f) {
			a_values.tonemapper = static_cast<std::uint32_t>(a_style.preferredTonemapper);
			if (a_style.preferredCurveParams != std::array<float, 8>{}) {
				a_values.curveParameters = { a_style.preferredCurveParams[0], a_style.preferredCurveParams[1], a_style.preferredCurveParams[2], a_style.preferredCurveParams[3] };
				a_values.curveParameters2 = { a_style.preferredCurveParams[4], a_style.preferredCurveParams[5], a_style.preferredCurveParams[6], a_style.preferredCurveParams[7] };
			} else {
				a_values.curveParameters = {};
				a_values.curveParameters2 = {};
			}
			a_values.gradingExposure = std::clamp(a_values.gradingExposure + a_style.exposureOffsetEV, -8.0f, 8.0f);
		} else {
			a_values.gradingExposure = std::clamp(a_values.gradingExposure + a_style.exposureOffsetEV * w, -8.0f, 8.0f);
		}

		a_values.temperature = std::clamp(a_values.temperature + a_style.temperatureDelta * w, 15.0f, 200.0f);
		a_values.tint = std::clamp(a_values.tint + a_style.tintDelta * w, -2.0f, 2.0f);
		a_values.contrast = std::clamp(a_values.contrast * std::lerp(1.0f, a_style.contrastMult, w), 0.0f, 4.0f);
		a_values.saturation = std::clamp(a_values.saturation * std::lerp(1.0f, a_style.saturationMult, w), 0.0f, 4.0f);
		a_values.vibrance = std::clamp(a_values.vibrance * std::lerp(1.0f, a_style.vibranceMult, w), 0.0f, 4.0f);
		a_values.hueShift = std::clamp(a_values.hueShift + a_style.hueShift * w, -0.5f, 0.5f);

		for (std::size_t i = 0; i < 3; ++i) {
			a_values.shadowsGain[i] = std::clamp(a_values.shadowsGain[i] * std::lerp(1.0f, a_style.shadowsGain[i], w), 0.05f, 4.0f);
			a_values.midtonesGain[i] = std::clamp(a_values.midtonesGain[i] * std::lerp(1.0f, a_style.midtonesGain[i], w), 0.05f, 4.0f);
			a_values.highlightsGain[i] = std::clamp(a_values.highlightsGain[i] * std::lerp(1.0f, a_style.highlightsGain[i], w), 0.05f, 4.0f);
			a_values.shadowsOffset[i] = std::clamp(a_values.shadowsOffset[i] + a_style.shadowsOffset[i] * w, -0.5f, 0.5f);
			a_values.midtonesOffset[i] = std::clamp(a_values.midtonesOffset[i] + a_style.midtonesOffset[i] * w, -0.5f, 0.5f);
			a_values.highlightsOffset[i] = std::clamp(a_values.highlightsOffset[i] + a_style.highlightsOffset[i] * w, -0.5f, 0.5f);
			a_values.sdrLift[i] = std::clamp(a_values.sdrLift[i] + a_style.sdrLift[i] * w, -0.25f, 0.25f);
			a_values.sdrGamma[i] = std::clamp(a_values.sdrGamma[i] + a_style.sdrGamma[i] * w, -0.5f, 0.5f);
			a_values.sdrGain[i] = std::clamp(a_values.sdrGain[i] * std::lerp(1.0f, a_style.sdrGain[i], w), 0.2f, 2.0f);
		}

		std::array<settings::Float3*, 7> dstBands{
			&a_values.oklchRed, &a_values.oklchOrange, &a_values.oklchYellow,
			&a_values.oklchGreen, &a_values.oklchCyan, &a_values.oklchBlue, &a_values.oklchMagenta
		};
		for (std::size_t b = 0; b < 7; ++b) {
			(*dstBands[b])[0] = std::clamp((*dstBands[b])[0] + a_style.oklchMixer[b][0] * w, -1.0f, 1.0f);
			(*dstBands[b])[1] = std::clamp((*dstBands[b])[1] * std::lerp(1.0f, a_style.oklchMixer[b][1], w), 0.0f, 2.0f);
			(*dstBands[b])[2] = std::clamp((*dstBands[b])[2] + a_style.oklchMixer[b][2] * w, -0.5f, 0.5f);
		}

		// If the user has not explicitly picked a manual Creative LUT, use the style's bundled LUT.
		if (a_values.creativeLut.empty() && !a_style.creativeLutFile.empty() && a_style.creativeLutStrength > 0.0f) {
			a_values.creativeLut = a_style.creativeLutFile;
			a_creativeLutStrength = std::clamp(a_style.creativeLutStrength * w, 0.0f, 1.0f);
		}
	}
}
