# 贡献与源码构建指南

[English](CONTRIBUTING.md) | **简体中文**

请保持每次改动聚焦并维持既有行为稳定。涉及渲染管线的修改除需通过编译与离线测试外，还应经过游戏内实机验证。

## 环境要求

- Windows x64
- Visual Studio 2026（含“使用 C++ 的桌面开发”工作负载）
- [xmake](https://xmake.io)
- [vcpkg](https://github.com/microsoft/vcpkg)（设置环境变量 `VCPKG_ROOT`，检出版本不早于 `xmake.lua` 锁定的基线，执行 `git pull` 后运行 `bootstrap-vcpkg.bat`）
- 避免路径超长：建议将 `XMAKE_PKG_LOCALDIR` 设为较短路径（如 `D:\xpkg`），使依赖包安装在 `build\` 外部以避开 Windows 路径长度上限
- [Git](https://git-scm.com/) 与 [Git LFS](https://git-lfs.com/)
- PowerShell 7（`pwsh`）

## 克隆仓库

```powershell
git lfs install
git clone https://github.com/modred522/fallout4-community-shaders.git
cd fallout4-community-shaders
pwsh scripts\fetch-submodules.ps1
```

请使用 `fetch-submodules.ps1` 而非 `--recursive`：该脚本会浅克隆 `bethesda-devbench`（仅用到其 `include/` 接口），递归拉取 `CommonLibF4`、拉取不含无用嵌套子模块的 `Streamline` 头文件，并同步全部 Git LFS 开源资产。

## 锁定版本的共享着色器

本项目消费的 `community-shaders-shared` 只读快照直接存放在 `vendor\community-shaders-shared` 目录中（对应上游提交记录见 `vendor\community-shaders-shared\UPSTREAM_SNAPSHOT.md`）。未修改的共享文件统一通过 `xmake\shared.lua` 接入；《辐射 4》专用宿主适配着色器统一放在 `Shaders\FO4\` 或 `features\` 下。

## 拉取可选 SDK 运行库

闭源厂商超分/帧生成运行库不提交到 Git 仓库。克隆后、每当 `scripts\sdk-manifest.psd1` 更新时，或需要拉取新版 Streamline 时，运行：

```powershell
pwsh scripts\fetch-sdks.ps1
```

Streamline 来自 `northaxosky/Streamline` 最新构建（`extern\Streamline` 仅包含头文件）。该脚本还会把 OG 时代编译器 `d3dcompiler_47.dll`（`6.3.9600.16384`）暂存到 `build\tools\`，仅用于 OG 原版着色器一致性测试，不会被打包进发布产物。

## 配置与编译

构建脚本可能触发自动安装，开发阶段建议显式指定隔离安装目录：

```powershell
Remove-Item Env:\XSE_FO4_MODS_PATH, Env:\XSE_FO4_GAME_PATH -ErrorAction SilentlyContinue
$env:INSTALLDIR = Join-Path $PWD 'build\isolated-install'
xmake f -m releasedbg -y
xmake build -y CommonwealthShaders CWMeshBaker
```

编译产物 `CommonwealthShaders.dll` 与离线烘焙器 `CWMeshBaker.exe` 输出至 `build\windows\x64\releasedbg\`。
如需启用 NVIDIA Nsight Perf GPU 硬件计数器分析，可自行下载 Nsight Perf SDK 并在 `xmake f` 时传入 `--nvperf_sdk=<包含 include\nvperf_host.h 的目录>`（延迟加载，CI 构建不启用）。
如需给 `clangd` 生成编译数据库，可运行 `pwsh scripts\gen-compile-commands.ps1`。

## 离线测试

```powershell
xmake test --output-on-failure
```

着色器测试套件会自动复用 `.shader-test-cache` 缓存（可通过环境变量 `FO4CS_SHADER_TEST_CACHE` 覆盖路径），每次命中都会按源码、头文件依赖与编译器身份重新校验。

新增功能请补充针对核心行为与真实故障模式的回归测试，而非紧耦合实现细节；任何渲染或引擎钩子改动都应在实机中验证。`tests\data\` 下的原版着色器身份表由工具生成，请勿手工修改。

## 代码格式化

```powershell
pwsh scripts\format.ps1
```

建议仅用 `-Path <文件列表>` 格式化自己改动的文件（全量格式化约耗时 30 分钟；请勿对 `tests/WeatherCoreTests.inl` 及超大型延迟着色器 `DFPrepass.hlsl`、`DFLight.hlsl`、`DFComposite.hlsl` 运行 `clang-format`）。
CI 会在 C++ 与 HLSL 文件上运行 `scripts\format.ps1 -Check`。可运行一次 `git config blame.ignoreRevsFile .git-blame-ignore-revs` 以在 `git blame` 中忽略历史批量格式化提交。

## 更新日志（`CHANGELOG.md`）

`CHANGELOG.md` 是唯一维护的发布历史，同时驱动游戏内 **概览 > 更新日志（General > Changelog）** 页面与发布说明，请保持最新版本置顶。游戏内解析器仅读取 `## MAJOR.MINOR.PATCH` 标题、单行 `- ` 列表以及 `### Highlights` / `### Changes` 小节，编译时会直接嵌入 DLL。

## 打包与开发部署

```powershell
python scripts\build_release_package.py
```

合规发布双包（`CommonwealthShaders_v*.zip` 与可选的 `CommonwealthShaders_UpscalingRuntimes_v*.zip`）默认输出至 `build\packages\`（可用 `--out-dir` 指定路径）；也可运行 `xmake package CommonwealthShaders` 生成最小化插件包。

如需通过 `xmake install` 直接部署，可事先设置目标环境变量二选一：

- `XSE_FO4_MODS_PATH`：安装至 `%XSE_FO4_MODS_PATH%\CommonwealthShaders`
- `XSE_FO4_GAME_PATH`：安装至 `%XSE_FO4_GAME_PATH%\Data`

```powershell
xmake install
```

日常开发可使用 `pwsh scripts\deploy-dev.ps1 [-Mod <目录>] [-Toml <文件> | -Preset taa-all|dlss-all] [-NoRenderDoc] [-WhatIf]`，自动编译、镜像部署至指定 MO2 Mod 目录（启用开发工具并校验 DLL/PDB 哈希）。通过 MO2/F4SE 启动游戏后，可在首次生成的 `Data\F4SE\Plugins\CommonwealthShaders\CommonwealthShaders.toml` 中按需开关待测模块。
