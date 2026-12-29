#include "UI/PanelCatalog.h"

#include <algorithm>
#include <array>
#include <map>

namespace cs::ui::catalog
{
	namespace
	{
		constexpr std::array kModules{
			Module{ "PostProcessing", { "Color Grading", "后期调色" }, "",
				{ "Color styles, adjustments and the tone curve; the last step of every frame.", "调色风格、色彩微调与色调曲线，画面的最后一道工序。" } },
			Module{ "TacticalOptics", { "Tactical Optics", "夜视与热成像" }, "NVG / IR",
				{ "Gen 3+ low-light night vision and LWIR thermal imaging replacing vanilla night vision.", "物理三代微光夜视与红外热成像，无缝替换原版夜视仪并支持热键切换。" } },
			Module{ "HDRDisplay", { "HDR Output", "HDR 输出" }, "HDR10",
				{ "Sends high brightness and wide color to an HDR display.", "向 HDR 显示器输出高亮度与广色域画面。" } },
			Module{ "Upscaling", { "Upscaling", "超分辨率" }, "DLSS / FSR",
				{ "Renders at a lower resolution and rebuilds the picture at the screen's.", "以较低分辨率渲染，再重建到屏幕分辨率。" } },
			Module{ "FrameGeneration", { "Frame Generation", "帧生成" }, "DLSS-G / FSR",
				{ "Adds generated frames between the rendered ones.", "在渲染帧之间插入生成的帧，画面更流畅。" } },
			Module{ "HighFpsPhysicsFix", { "High FPS Physics Fix", "高帧率物理与读图解锁" }, "60+ FPS",
				{ "Decouples game speed, Havok physics, rotation speeds and loading-screen FPS from the 60 Hz cap.", "解除 60 FPS 物理与游戏速度绑定，修复高帧率转速/布料缺陷并解锁读图帧率。" } },
			Module{ "GlobalIllumination", { "Global Illumination", "全局光照" }, "DDGI",
				{ "Light bounces through the scene and reaches what no lamp or sun hits.", "光线在场景中反弹，照亮阳光和灯具直接照不到的地方。" } },
			Module{ "ScreenSpaceGI", { "Ambient Occlusion", "环境光遮蔽" }, "VB-GTAO",
				{ "Darkens creases and the gaps where things touch.", "压暗缝隙与物体贴近处，增强体积感。" } },
			Module{ "Skylighting", { "Sky Occlusion", "天光遮蔽" }, "",
				{ "Less sky light where the sky cannot be seen, such as under roofs and bridges.", "屋檐、桥下等看不到天空的位置，天光随之减弱。" } },
			Module{ "ImageBasedLighting", { "Environment Light", "环境光照" }, "IBL",
				{ "Lights shaded surfaces from the sky and the reflections around them.", "用天空与周围反射为暗部提供有方向的环境光。" } },
			Module{ "PhysicalShadows", { "Physical Shadows", "物理阴影" }, "PCSS",
				{ "Shadows soften with distance from the object that casts them.", "离投影物体越远，阴影边缘越柔和。" } },
			Module{ "ScreenSpaceShadows", { "Contact Shadows", "接触阴影" }, "",
				{ "Fine shadows close to objects that shadow maps miss.", "补上阴影贴图漏掉的贴近处细小阴影。" } },
			Module{ "TerrainShadows", { "Terrain Shadows", "地形阴影" }, "",
				{ "Broad shadows from distant hills.", "远处山体投下的大范围阴影。" } },
			Module{ "ScreenSpaceReflections", { "Screen Reflections", "屏幕反射" }, "SSR",
				{ "Water and smooth floors reflect what is on screen.", "水面与光滑地面映出画面中的物体。" } },
			Module{ "DynamicCubemaps", { "Dynamic Cubemaps", "动态反射贴图" }, "",
				{ "Live surroundings for metal and glossy surfaces to reflect.", "为金属与光滑表面提供实时更新的周围环境。" } },
			Module{ "LightLimitFix", { "Local Lights", "局部光源" }, "",
				{ "Lifts the engine's limit on lights, with natural falloff and shadows.", "解除引擎的光源数量限制，灯光衰减更自然并能投影。" } },
			Module{ "Atmosphere", { "Sky & Clouds", "天空与云" }, "",
				{ "Physical sky, volumetric clouds, fog and light shafts.", "物理天空、体积云、雾与体积光。" } },
			Module{ "SkySync", { "Sun & Moon Sync", "日月同步" }, "",
				{ "Keeps the ground light in line with the sun and moon in the sky.", "让地面光照方向与天上的日月位置一致。" } },
			Module{ "WetnessEffects", { "Rain & Wetness", "雨与潮湿" }, "",
				{ "Rain streaks, splashes, wet surfaces and puddles.", "雨丝、溅射、潮湿表面与积水。" } },
			Module{ "WaterEffects", { "Seas & Rivers", "海面与河流" }, "",
				{ "Waves, river flow, foam, ripples and splashes.", "海浪、河流流动、泡沫、涟漪与水花。" } },
			Module{ "UnifiedWater", { "Distant Water", "远景水体" }, "",
				{ "Makes far water match the water nearby.", "让远处水面与近处保持一致。" } },
			Module{ "Foliage", { "Foliage", "植被" }, "",
				{ "Light through leaves, grass lighting, trampling and wind.", "草木透光、草地光照、踩踏交互与风。" } },
			Module{ "VanillaPBR", { "PBR & Parallax", "PBR 与视差材质" }, "",
				{ "Unified Metallic-Roughness PBR, sidecar JSON overrides, and 3D parallax height mapping for objects and terrain.", "统一金属度-粗糙度 PBR、JSON 材质覆盖与物体/地形 3D 视差高度贴图。" } },
			Module{ "Translucency", { "Glass & Translucency", "玻璃与透明材质" }, "",
				{ "Glass, bottles, clear plastic and sheer cloth with PBR lighting, reflections, colored transmission and refraction.", "玻璃、瓶子、透明塑料与薄纱使用统一的 PBR 光照，带反射、有色透光与折射。" } },
			Module{ "TerrainVariation", { "Terrain Variation", "地表防重复" }, "",
				{ "Hides the repeating pattern of ground and rock textures.", "消除地面与岩石贴图的重复平铺感。" } },
			Module{ "TerrainBlending", { "Terrain Blending", "地形过渡" }, "",
				{ "Height-modulated PBR terrain-to-object blending with crevice contact shadows and smooth distance fade.", "按高度图将地表与岩石、墙基自然过渡，带接缝接触暗化与远距平滑淡出。" } },
			Module{ "LODBlending", { "LOD Matching", "远景匹配" }, "",
				{ "Matches the brightness of far terrain and objects to the near ones.", "让远景地形与物体的亮度和近处衔接。" } },
			Module{ "Skin", { "Skin", "皮肤" }, "SSS",
				{ "Soft scattering, light through thin skin and a natural sheen.", "柔和的次表面散射、薄处透光与自然油光。" } },
			Module{ "HairSpecular", { "Hair", "头发" }, "",
				{ "Highlights that follow the strands, and self-shadowing.", "顺着发丝方向的高光与自阴影。" } },
			Module{ "SceneEngine", { "Scene Engine", "场景引擎" }, "GPU-Driven",
				{ "GPU-driven 64-triangle cluster Z-prepass, Unified PBR G-Buffer, 3-cascade sun shadows, shared Hi-Z, and Havok physics batching.", "GPU 驱动 64 三角形 Cluster 预深度、统一 PBR G-Buffer、太阳三联级联阴影、共享 Hi-Z 与 Havok 物理合批。" } },
			Module{ "RayTracing", { "Ray Tracing", "硬件光线追踪" }, "DXR 1.1",
				{ "Hardware DXR 1.1 sun and per-light shadows, multi-bounce RTGI radiance cache, and GGX specular reflections.", "基于 D3D12 DXR 1.1 的 2 km 太阳软阴影、逐灯局部阴影、多重反弹 RTGI 辐射缓存与 GGX 硬件反射。" } },
			Module{ "Screenshot", { "Screenshots", "截图" }, "",
				{ "Lossless captures saved in the background, with or without the game's interface.", "无损截图，在后台保存，可以去掉游戏界面。" } },
			Module{ "PerformanceOverlay", { "Cost Test", "性能对比" }, "",
				{ "Switches between two sets of settings by itself and measures the difference in frame time.", "在两套设置之间自动来回切换，测出每帧耗时的差别。" } },
			Module{ "RenderDoc", { "RenderDoc", "RenderDoc" }, "",
				{ "Frame captures for graphics debugging.", "用于图形调试的截帧工具。" } },
			Module{ "RemoteControl", { "Remote Control", "远程控制" }, "",
				{ "Lets outside tools drive the renderer through DevBench.", "允许外部工具通过 DevBench 控制渲染器。" } },
		};

		// Sections shown away from their module's home.
		constexpr std::array kExposure{
			SectionRef{ "post-processing-exposure" },
			SectionRef{ "post-processing-camera", true },
			SectionRef{ "post-processing-lens-flare", true },
			SectionRef{ "post-processing-dof", true },
			SectionRef{ "post-processing-optics", true },
			SectionRef{ "post-processing-motion-blur", true },
			SectionRef{ "post-processing-bloom", true },
			SectionRef{ "post-processing-periods" },
			SectionRef{ "post-processing-local-exposure" },
			SectionRef{ "post-processing-exposure-metering" }
		};
		constexpr std::array kInteriorAir{ SectionRef{ "atmosphere-interior" }, SectionRef{ "atmosphere-interior-advanced" } };
		constexpr std::array kInteriorLight{ SectionRef{ "gi-interior" } };
		constexpr std::array kFog{ SectionRef{ "atmosphere-fog" }, SectionRef{ "atmosphere-volumetric-quality", true } };
		constexpr std::array kStorm{ SectionRef{ "atmosphere-storm-dynamics", true } };

		constexpr std::array kColorBlocks{ Block{ "PostProcessing" } };
		constexpr std::array kExposureBlocks{ Block{ "PostProcessing", kExposure } };
		constexpr std::array kOpticsBlocks{ Block{ "TacticalOptics" } };
		constexpr std::array kDisplayBlocks{ Block{ "HDRDisplay" }, Block{ "Upscaling" }, Block{ "FrameGeneration" }, Block{ "HighFpsPhysicsFix" } };
		constexpr std::array kRayTracingBlocks{ Block{ "RayTracing" } };
		constexpr std::array kGiBlocks{ Block{ "GlobalIllumination" }, Block{ "ScreenSpaceGI" }, Block{ "Skylighting" }, Block{ "ImageBasedLighting" } };
		constexpr std::array kShadowBlocks{ Block{ "PhysicalShadows" }, Block{ "ScreenSpaceShadows" }, Block{ "TerrainShadows" } };
		constexpr std::array kReflectionBlocks{ Block{ "ScreenSpaceReflections" }, Block{ "DynamicCubemaps" } };
		constexpr std::array kInteriorBlocks{ Block{ "GlobalIllumination", kInteriorLight }, Block{ "Atmosphere", kInteriorAir }, Block{ "LightLimitFix" } };
		constexpr std::array kSkyBlocks{ Block{ "Atmosphere" }, Block{ "SkySync" } };
		constexpr std::array kFogBlocks{ Block{ "Atmosphere", kFog } };
		constexpr std::array kRainBlocks{ Block{ "WetnessEffects" }, Block{ "Atmosphere", kStorm } };
		constexpr std::array kWaterBlocks{ Block{ "WaterEffects" }, Block{ "UnifiedWater" } };
		constexpr std::array kFoliageBlocks{ Block{ "Foliage" } };
		constexpr std::array kGroundBlocks{ Block{ "VanillaPBR" }, Block{ "Translucency" }, Block{ "TerrainVariation" }, Block{ "TerrainBlending" }, Block{ "LODBlending" } };
		constexpr std::array kCharacterBlocks{ Block{ "Skin" }, Block{ "HairSpecular" } };
		constexpr std::array kSceneEngineBlocks{ Block{ "SceneEngine" } };
		constexpr std::array kToolBlocks{ Block{ "Screenshot" }, Block{ "PerformanceOverlay" } };
		constexpr std::array kDeveloperBlocks{ Block{ "RenderDoc" }, Block{ "RemoteControl" } };

		constexpr std::array kPages{
			Page{ "overview", PageKind::kOverview, Group::kNone, { "Overview", "概览" },
				{ "Quality, presets, the color style and every module's switch in one place.", "画质档位、预设、调色风格和所有模块的开关，常用操作都在这里。" }, {}, "画质 档位 预设 开关 quality preset tier switch" },
			Page{ "weather", PageKind::kWeather, Group::kNone, { "Time & Weather", "时间与天气" },
				{ "Sets the hour and the weather of the running game, to see any light.", "直接调整游戏内的时刻与天气，查看不同光照下的画面。" }, {}, "时刻 流速 暂停 锁定 日出 日落 timescale pause lock" },
			Page{ "changed", PageKind::kChanged, Group::kNone, { "Changed", "已改动" },
				{ "Every setting that differs from its default. Click a gold mark to put it back.", "所有与默认值不同的设置，点金色标记即可恢复。" }, {}, "默认 恢复 重置 default reset modified" },

			Page{ "color", PageKind::kColor, Group::kPicture, { "Color", "调色" },
				{ "Pick a style, then fine-tune color and contrast.", "先选风格，再微调色彩与反差。" }, kColorBlocks },
			Page{ "exposure", PageKind::kModules, Group::kPicture, { "Exposure & Lens", "曝光与镜头" },
				{ "Brightness, metering, bloom and lens effects.", "画面亮度、测光、泛光与镜头效果。" }, kExposureBlocks },
			Page{ "optics", PageKind::kModules, Group::kPicture, { "Tactical Optics", "夜视与热成像" },
				{ "Gen 3+ low-light night vision, LWIR thermal imaging and vanilla night vision replacement.", "物理三代微光夜视、红外热成像与原版夜视仪自动替换。" }, kOpticsBlocks, "夜视 微光 热成像 红外 瞄准镜 战术光学 nvg ir thermal flir envg scope" },
			Page{ "display", PageKind::kModules, Group::kPicture, { "Display", "显示与超分" },
				{ "HDR output, upscaling, frame generation and high-FPS physics uncap.", "HDR 输出、超分辨率、帧生成与高帧率物理及读图解锁。" }, kDisplayBlocks, "hdr dlss fsr fg fps vsync physics loading speed 帧率 物理 读图 垂直同步 解锁 高刷 60" },

			Page{ "ray-tracing", PageKind::kModules, Group::kLight, { "Ray Tracing", "硬件光线追踪" },
				{ "Hardware DXR 1.1 sun/local soft shadows, multi-bounce RTGI, and GGX reflections.", "基于 D3D12 DXR 1.1 的太阳与逐灯软阴影、多重反弹 RTGI 与 GGX 硬件反射。" }, kRayTracingBlocks, "rt rtgi dxr ray tracing shadow reflection denoise cache 光追 光线追踪 硬件光追 阴影 反射 全局光照 降噪" },
			Page{ "gi", PageKind::kModules, Group::kLight, { "Indirect Light", "间接光照" },
				{ "Bounced light, occlusion and light from the surroundings.", "光线反弹、遮蔽与来自周围环境的光。" }, kGiBlocks },
			Page{ "shadows", PageKind::kModules, Group::kLight, { "Shadows", "阴影" },
				{ "Sun, moon and lamp shadows from close up to the horizon.", "太阳、月亮与灯光的阴影，从近处到远山。" }, kShadowBlocks },
			Page{ "reflections", PageKind::kModules, Group::kLight, { "Reflections", "反射" },
				{ "What water, metal and polished floors reflect.", "水面、金属与光滑地面映出的画面。" }, kReflectionBlocks },
			Page{ "interiors", PageKind::kModules, Group::kLight, { "Interiors", "室内与灯光" },
				{ "Interior light and air, and the behavior of lamps.", "室内的光照与空气感，以及灯具光源。" }, kInteriorBlocks },

			Page{ "sky", PageKind::kModules, Group::kSky, { "Sky & Clouds", "天空与云" },
				{ "The sky, the clouds, and the sun and moon.", "天空、云层与日月。" }, kSkyBlocks },
			Page{ "fog", PageKind::kModules, Group::kSky, { "Fog & Shafts", "雾与体积光" },
				{ "Outdoor fog, light shafts and cloud shadows.", "室外雾气、光束与云影。" }, kFogBlocks },
			Page{ "rain", PageKind::kModules, Group::kSky, { "Rain & Storms", "雨与雷暴" },
				{ "Rain, wet ground, lightning and gusts.", "雨、潮湿的地面、闪电与阵风。" }, kRainBlocks },

			Page{ "water", PageKind::kModules, Group::kWorld, { "Water", "水体" },
				{ "Seas, rivers, lakes and distant water.", "海洋、河流、湖泊与远景水面。" }, kWaterBlocks },
			Page{ "foliage", PageKind::kModules, Group::kWorld, { "Foliage", "植被" },
				{ "Trees, bushes and grass.", "树木、灌木与草地。" }, kFoliageBlocks },
			Page{ "materials", PageKind::kModules, Group::kWorld, { "Materials", "地形与材质" },
				{ "Surfaces of buildings, objects and the ground.", "建筑、物件与地面的表面质感。" }, kGroundBlocks },
			Page{ "characters", PageKind::kModules, Group::kWorld, { "Characters", "角色" },
				{ "Skin and hair.", "皮肤与头发。" }, kCharacterBlocks },
			Page{ "scene-engine", PageKind::kModules, Group::kWorld, { "Scene Engine", "场景引擎" },
				{ "GPU-driven static Z-prepass, Unified PBR G-Buffer, sun shadow cascades, shared Hi-Z, and Havok batching.", "GPU 驱动静态预深度、统一 PBR G-Buffer、太阳阴影级联、共享 Hi-Z 与 Havok 物理合批。" }, kSceneEngineBlocks, "nanite gpu cluster hiz shadow zprepass gbuffer pbr havok physics precombine previs drawcall 场景 引擎 静态合批 材质 物理 阴影 剔除 预深度" },
			Page{ "other", PageKind::kOther, Group::kWorld, { "Other", "其他" },
				{ "Modules without a page of their own.", "尚未归入其他页面的模块。" } },

			Page{ "tools", PageKind::kTools, Group::kTools, { "Capture & Stats", "截图与性能" },
				{ "Screenshots, the performance readout and cost tests.", "截图、性能读数与开销测试。" }, kToolBlocks, "fps 帧率 读数 监控 显存 f10 ab hud readout overlay" },
			Page{ "bug-report", PageKind::kBugReport, Group::kTools, { "Bug Report", "一键报障" },
				{ "Capture a clean screenshot, scene coordinates, telemetry, settings and log into one shareable folder.", "一键截取无面板干净画面并打包坐标、天气、配置、遥测与日志，便于反馈与排障。" }, {}, "bug report issue feedback diagnostic log screenshot 报障 反馈 报错 问题 诊断 截图 日志" },
			Page{ "settings", PageKind::kSettings, Group::kTools, { "Panel", "面板设置" },
				{ "Language, position, size and hotkey of this panel.", "本面板的语言、位置、大小与快捷键。" }, {}, "界面 语言 快捷键 背景 停靠 开发者 language hotkey dock size interface" },
			Page{ "dev", PageKind::kDeveloper, Group::kTools, { "Developer", "开发" },
				{ "Shader cache, pass timings and capture tools.", "着色器缓存、各阶段耗时与截帧工具。" }, kDeveloperBlocks, "gpu pass cache profiler" },
		};

		struct Alias
		{
			std::string_view from;
			std::string_view to;
		};

		// Ids the remote control tool and older scripts use.
		constexpr std::array kAliases{
			Alias{ "home", "overview" },
			Alias{ "time", "weather" },
			Alias{ "climate", "weather" },
			Alias{ "modified", "changed" },
			Alias{ "graphics", "gi" },
			Alias{ "features", "gi" },
			Alias{ "advanced", "settings" },
			Alias{ "developer", "dev" },
			Alias{ "profiling", "dev" },
			Alias{ "nvg", "optics" },
			Alias{ "thermal", "optics" },
			Alias{ "rt", "ray-tracing" },
			Alias{ "dxr", "ray-tracing" },
			Alias{ "raytracing", "ray-tracing" },
			Alias{ "bug", "bug-report" },
			Alias{ "report", "bug-report" },
			Alias{ "feedback", "bug-report" },
			Alias{ "SubsurfaceScattering", "characters" },
		};
	}

	std::span<const Module> Modules() noexcept { return kModules; }
	std::span<const Page> Pages() noexcept { return kPages; }

	Text GroupName(Group a_group) noexcept
	{
		switch (a_group) {
		case Group::kPicture:
			return { "Picture", "画面" };
		case Group::kLight:
			return { "Light", "光影" };
		case Group::kSky:
			return { "Sky", "天空" };
		case Group::kWorld:
			return { "World", "世界" };
		case Group::kTools:
			return { "Tools", "工具" };
		case Group::kNone:
		default:
			return {};
		}
	}

	const Module* FindModule(std::string_view a_feature) noexcept
	{
		const auto found = std::ranges::find(kModules, a_feature, &Module::feature);
		return found != kModules.end() ? &*found : nullptr;
	}

	const Page* PageOf(std::string_view a_feature, std::string_view a_section) noexcept
	{
		const Page* home = nullptr;
		const Page* other = nullptr;
		for (const auto& page : kPages) {
			for (const auto& block : page.blocks) {
				if (block.feature != a_feature)
					continue;
				if (block.sections.empty())
					home = &page;
				else if (!a_section.empty() && std::ranges::find(block.sections, a_section, &SectionRef::id) != block.sections.end())
					other = &page;
			}
			if (page.kind == PageKind::kOther && !home && !FindModule(a_feature))
				home = &page;
		}
		return other ? other : home;
	}

	const std::vector<std::string_view>& SectionsElsewhere(std::string_view a_feature)
	{
		static const auto all = [] {
			std::map<std::string_view, std::vector<std::string_view>> sections;
			for (const auto& page : kPages)
				for (const auto& block : page.blocks)
					for (const auto& section : block.sections)
						sections[block.feature].push_back(section.id);
			return sections;
		}();
		static const std::vector<std::string_view> none;
		const auto found = all.find(a_feature);
		return found != all.end() ? found->second : none;
	}

	const Page* FindPage(std::string_view a_id) noexcept
	{
		const auto page = [](std::string_view a_name) -> const Page* {
			const auto found = std::ranges::find(kPages, a_name, &Page::id);
			return found != kPages.end() ? &*found : nullptr;
		};
		if (const auto* direct = page(a_id))
			return direct;
		if (const auto alias = std::ranges::find(kAliases, a_id, &Alias::from); alias != kAliases.end())
			return page(alias->to);
		return FindModule(a_id) ? PageOf(a_id) : nullptr;
	}
}
