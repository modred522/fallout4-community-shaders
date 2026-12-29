# Contributing

**English** | [简体中文](CONTRIBUTING.zh-CN.md)

Keep changes focused and preserve existing behavior. Rendering changes need in-game
validation as well as a successful build.

## Requirements

- Windows x64
- Visual Studio 2026 with the Desktop development with C++ workload
- [xmake](https://xmake.io)
- [vcpkg](https://github.com/microsoft/vcpkg) with `VCPKG_ROOT` set, checked out at or after the
  baseline pinned in `xmake.lua` (`git pull`, then `bootstrap-vcpkg.bat`)
- Deep checkout paths: set `XMAKE_PKG_LOCALDIR` to a short directory so vcpkg packages install
  outside `build\` and stay under the Windows path limit
- [Git](https://git-scm.com/) and [Git LFS](https://git-lfs.com/)
- PowerShell 7 (`pwsh`)

## Clone

```powershell
git lfs install
git clone https://github.com/modred522/fallout4-community-shaders.git
cd fallout4-community-shaders
pwsh scripts\fetch-submodules.ps1
```

Use this script instead of `--recursive`: it fetches `bethesda-devbench` shallow and non-recursively (only its `include/` API is
used), fetches CommonLibF4 recursively and Streamline without its unused nested FidelityFX-SDK, and pulls
LFS assets.

## Vendored shared shaders

A read-only pinned snapshot of the consumed `community-shaders-shared` files lives directly in
`vendor\community-shaders-shared` (with its upstream commit recorded in `vendor\community-shaders-shared\UPSTREAM_SNAPSHOT.md`).
Consume unchanged shared files through `xmake\shared.lua`;
FO4-specific host translations belong under `Shaders\FO4\` or `features\`.

## Stage SDK runtimes

SDK runtime binaries are staged, not committed. Run the staging script after cloning,
whenever `scripts\sdk-manifest.psd1` changes, and to pick up a newer Streamline build:

```powershell
pwsh scripts\fetch-sdks.ps1
```

Streamline comes from the latest `northaxosky/Streamline` release, which that fork
publishes on every `main` push. `extern\Streamline` supplies only the headers.
The script also stages the OG-era `d3dcompiler_47.dll` (6.3.9600.16384) into
`build\tools\` for the OG stock identity test; it is never packaged.

## Configure and build

Builds may install automatically. Use an isolated destination for development:

```powershell
Remove-Item Env:\XSE_FO4_MODS_PATH, Env:\XSE_FO4_GAME_PATH -ErrorAction SilentlyContinue
$env:INSTALLDIR = Join-Path $PWD 'build\isolated-install'
xmake f -m releasedbg -y
xmake build -y CommonwealthShaders CWMeshBaker
```

The DLL (`CommonwealthShaders.dll`) and offline baker (`CWMeshBaker.exe`) are written to `build\windows\x64\releasedbg\`.
To build the Nsight Perf GPU counter profiler (NVIDIA only), download the login-gated Nsight Perf SDK
and pass `--nvperf_sdk=<folder holding include\nvperf_host.h>` to `xmake f`. Its DLL is delay-loaded
and installed to `F4SE\Plugins\CommonwealthShaders\NvPerf`; leave the option unset for CI.
For clangd, generate a compile database with `pwsh scripts\gen-compile-commands.ps1`.

## Test

```powershell
xmake test --output-on-failure
```

Shader suites reuse compiled blobs from `.shader-test-cache` (override with
`FO4CS_SHADER_TEST_CACHE`); entries are revalidated against source, includes, and compiler on every hit.

Add regression tests for critical behavior and real failure modes, not implementation
details. Validate rendering and hook changes in game before claiming they work.

The stock shader identity tables in `tests\data\` are generated; don't edit them by hand.

## Format

```powershell
pwsh scripts\format.ps1
```

Format only your changes with `-Path <files>` (a full run takes ~30 minutes; avoid running clang-format on `tests/WeatherCoreTests.inl` or the large deferred shaders `DFPrepass.hlsl`, `DFLight.hlsl`, `DFComposite.hlsl`).
CI runs `scripts\format.ps1 -Check` on C++ and HLSL. Run
`git config blame.ignoreRevsFile .git-blame-ignore-revs` once to skip the bulk reformat in blame.

## Changelog

`CHANGELOG.md` is the only maintained release history. It feeds the in-game
**General > Changelog** page and stable release notes. Keep versions newest first.
The in-game parser reads only `## MAJOR.MINOR.PATCH` headings, single-line `- `
bullets, and `### Highlights` / `### Changes` (bullets before either belong to
Changes); everything else is ignored. A release that leads with 3-5 highlight
bullets puts them under `### Highlights`; Home shows the newest such release.
Builds embed the file directly in the DLL.

## Install or deploy

```powershell
python scripts\build_release_package.py
```

Release archives (`CommonwealthShaders_v*.zip` and optional `CommonwealthShaders_UpscalingRuntimes_v*.zip`) are written to `build\packages\` (override with `--out-dir`). Alternatively, run `xmake package CommonwealthShaders` for a minimal plugin package.

To deploy, set one destination before running `xmake install`:

- `XSE_FO4_MODS_PATH` installs to
  `%XSE_FO4_MODS_PATH%\CommonwealthShaders`.
- `XSE_FO4_GAME_PATH` installs to `%XSE_FO4_GAME_PATH%\Data`.

```powershell
xmake install
```

For development, `pwsh scripts\deploy-dev.ps1 [-Mod <folder>] [-Toml <file> | -Preset taa-all|dlss-all] [-NoRenderDoc] [-WhatIf]` builds, mirrors the isolated install into an MO2 mod folder, overwrites its settings TOML with the dev tools (RenderDoc, RemoteControl) always loaded, and verifies the DLL and PDB hashes.

Launch through MO2/F4SE. Enable only the features being tested in `Data\F4SE\Plugins\CommonwealthShaders\CommonwealthShaders.toml`, created on first launch.
