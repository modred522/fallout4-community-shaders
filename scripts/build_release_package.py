#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build GPL-3.0-compliant release packages for Commonwealth Shaders (OG / NG / AE).

Produces two standard Data-root archives ready for MO2 / Vortex:
  1. CommonwealthShaders_v<version>_<short_hash>.zip
     Pure open-license main release (GPL-3.0-or-later + EXCEPTIONS.md + MIT/OFL/CC0/CC-BY assets):
       - F4SE/Plugins/CommonwealthShaders.dll
       - F4SE/Plugins/CommonwealthShaders/FO4CommunityShaders.dll (private legacy module-name compat marker for TTS/FTS)
       - F4SE/Plugins/CommonwealthShaders/CWMeshBaker.exe
       - F4SE/Plugins/CommonwealthShaders/CommonwealthShaders.toml (playable signed-off defaults)
       - package/** (fonts, creative LUTs, presets, 6 weather packs, translations, UnifiedWater NIF, heightmaps)
       - build/ShaderStage/Shaders/** (all FO4 + vendored shared shaders + 27 bundled open-source DDS assets)
       - Optional HighClouds overlay (12 PNG + CREDITS.md; omit with --no-highclouds)
       - Full license & attribution suite (LICENSE, EXCEPTIONS.md, ATTRIBUTION.md, Licenses/*)
     Strictly excludes proprietary vendor DLLs (Streamline/DLSS/FSR/AgilitySDK), debug PDBs, DevBench,
     third-party ESP/BA2 plugins, pre-baked geometry caches (.snan/.sgrs), ShaderCache, and top-level conflicting FO4CommunityShaders files.

  2. CommonwealthShaders_UpscalingRuntimes_v<version>.zip (unless --skip-upscaling-pack)
     Separate optional runtime pack containing staged proprietary NVIDIA Streamline / DLSS / Reflex,
     AMD FidelityFX SDK, and Microsoft D3D12 Agility SDK binaries alongside all 7 original vendor license files.

Automated compliance & integrity gates run before exit (failing hard on any violation):
  - Blacklist pattern sweep across every archive member
  - Required payload presence & SHA-256 verification against build outputs
  - Full CRC verification via zipfile.testzip()
  - Writes JSON manifest (<archive>.manifest.json) with member count, size, and binary SHA-256 hashes.
"""
from __future__ import annotations

import argparse
import fnmatch
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tomllib
import zipfile
from datetime import datetime, timezone
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_OUT_DIR = REPO_ROOT / "build" / "packages"

# Clean install-and-play defaults: all 30 signed-off visual/engine/gameplay features loaded (ShaderFixes loads automatically;
# RayTracing loads cleanly with enabled=false / 0 MiB VRAM until toggled ON or the Ultra preset is selected).
# Developer/debug tools (RemoteControl, RenderDoc, PerformanceOverlay, debug channels, periodic telemetry) stay OFF.
# Hardware/display-dependent modules (Upscaling, FrameGeneration, HDRDisplay) stay OFF until enabled in Shift+F2.
PLAYABLE_FEATURES = [
    "ScreenSpaceGI",
    "GlobalIllumination",
    "Skin",
    "HairSpecular",
    "Foliage",
    "Skylighting",
    "LightLimitFix",
    "VanillaPBR",
    "Translucency",
    "DynamicCubemaps",
    "ImageBasedLighting",
    "WaterEffects",
    "UnifiedWater",
    "WetnessEffects",
    "ScreenSpaceReflections",
    "ScreenSpaceShadows",
    "PhysicalShadows",
    "TerrainShadows",
    "SkySync",
    "Atmosphere",
    "LODBlending",
    "TerrainVariation",
    "TerrainBlending",
    "MotionVectorFixes",
    "HighFpsPhysicsFix",
    "PostProcessing",
    "TacticalOptics",
    "SceneEngine",
    "RayTracing",
    "Screenshot",
]

# Strict blacklist for the GPL-3.0 main archive (case-insensitive substring or glob checks).
MAIN_FORBIDDEN_EXTS = {
    ".pdb", ".lib", ".exp", ".obj", ".ilk", ".idb",
    ".snan", ".sgrs",
    ".esp", ".esm", ".esl", ".ba2",
    ".bak", ".backup", ".log", ".rdc", ".tmp",
}

MAIN_FORBIDDEN_NAMES = {
    "meta.ini", ".gitkeep", "thumbs.db", ".ds_store",
    "devbench.dll", "d3dcompiler_47.dll", "d3d12core.dll",
}

MAIN_FORBIDDEN_SUBSTRINGS = [
    "fo4communityshaders",
    "nanitecache",
    "shadercache",
    "devbench",
    "streamline/",
    "fidelityfx/",
    "xess/",
    "nvperf",
    "nac.esp",
    "nac - ",
    "m8rnacxmcm",
]

MAIN_FORBIDDEN_DLL_GLOBS = [
    "sl.*.dll",
    "nvngx_*.dll",
    "amd_fidelityfx_*.dll",
    "cs_fidelityfx_*.dll",
    "nvperf_*.dll",
]

COMPAT_MARKER_ARC = "F4SE/Plugins/CommonwealthShaders/FO4CommunityShaders.dll"
ALLOWED_MAIN_DLLS = {
    "f4se/plugins/commonwealthshaders.dll",
    COMPAT_MARKER_ARC.lower(),
}

REQUIRED_MAIN_FILES = [
    "LICENSE",
    "EXCEPTIONS.md",
    "ATTRIBUTION.md",
    "F4SE/Plugins/CommonwealthShaders.dll",
    COMPAT_MARKER_ARC,
    "F4SE/Plugins/CommonwealthShaders/CWMeshBaker.exe",
    "F4SE/Plugins/CommonwealthShaders/CommonwealthShaders.toml",
    "F4SE/Plugins/CommonwealthShaders/Fonts/PanelSans.ttf",
    "F4SE/Plugins/CommonwealthShaders/Fonts/PanelSerif.ttf",
    "F4SE/Plugins/CommonwealthShaders/Fonts/OFL.txt",
    "F4SE/Plugins/CommonwealthShaders/Licenses/LICENSE-SebH-MIT.txt",
    "F4SE/Plugins/CommonwealthShaders/Licenses/RenoDX.MIT.LICENSE",
    "F4SE/Plugins/CommonwealthShaders/Licenses/LICENSE-AMD-AntiLag2-MIT.txt",
    "F4SE/Plugins/CommonwealthShaders/Licenses/sk_hdr_png-LICENSE.txt",
    "F4SE/Plugins/CommonwealthShaders/Licenses/community-shaders-shared-COPYING.txt",
    "F4SE/Plugins/CommonwealthShaders/Licenses/WaterAssets-SOURCES.md",
    "F4SE/Plugins/CommonwealthShaders/PostProcessing/LUTs/LICENSES.md",
    "F4SE/Plugins/CommonwealthShaders/Presets/Builtin/High.toml",
    "F4SE/Plugins/CommonwealthShaders/Presets/Builtin/Performance.toml",
    "F4SE/Plugins/CommonwealthShaders/Presets/Builtin/Ultra.toml",
    "Interface/Translations/CommonwealthShaders_cn.txt",
    "Interface/Translations/CommonwealthShaders_en.txt",
    "Meshes/Water/FO4UnifiedWater.nif",
    "Shaders/FO4/Skin/SkinMicroNormal.dds",
    # 4 Volumetric Cloud Volumes
    "Shaders/FO4/Atmosphere/CloudVolumes/cloud_detail_32.dds",
    "Shaders/FO4/Atmosphere/CloudVolumes/cloud_formation.dds",
    "Shaders/FO4/Atmosphere/CloudVolumes/cloud_profile.dds",
    "Shaders/FO4/Atmosphere/CloudVolumes/cloud_shape_128.dds",
    # 11 Precipitation & Puddle Assets
    "Shaders/FO4/WetnessEffects/Assets/curtain_mask.dds",
    "Shaders/FO4/WetnessEffects/Assets/curtain_noise_128.dds",
    "Shaders/FO4/WetnessEffects/Assets/glimmer_32.dds",
    "Shaders/FO4/WetnessEffects/Assets/puddle_mask.dds",
    "Shaders/FO4/WetnessEffects/Assets/puddle_rain_ripple.dds",
    "Shaders/FO4/WetnessEffects/Assets/puddle_wind.dds",
    "Shaders/FO4/WetnessEffects/Assets/rain_focus.dds",
    "Shaders/FO4/WetnessEffects/Assets/rain_outfocus.dds",
    "Shaders/FO4/WetnessEffects/Assets/splash_dot.dds",
    "Shaders/FO4/WetnessEffects/Assets/splash_droplets.dds",
    "Shaders/FO4/WetnessEffects/Assets/splash_scale.dds",
    # 12 Water Surface, Foam, Caustics, Splashes & LUTs
    "Shaders/FO4/WaterEffects/Assets/WaterCausticsEW.dds",
    "Shaders/FO4/WaterEffects/Assets/WaterCnoidalLut.dds",
    "Shaders/FO4/WaterEffects/Assets/WaterDetailNormals.dds",
    "Shaders/FO4/WaterEffects/Assets/WaterFoamTile.dds",
    "Shaders/FO4/WaterEffects/Assets/WaterRiverDetailWave.dds",
    "Shaders/FO4/WaterEffects/Assets/WaterRiverFoamNSH.dds",
    "Shaders/FO4/WaterEffects/Assets/WaterSeaCurrentNoise.dds",
    "Shaders/FO4/WaterEffects/Assets/WaterSplashDrop.dds",
    "Shaders/FO4/WaterEffects/Assets/WaterSplashFlipbook.dds",
    "Shaders/FO4/WaterEffects/Assets/WaterSplashFoam.dds",
    "Shaders/FO4/WaterEffects/Assets/WaterVoronoiLut.dds",
    "Shaders/FO4/WaterEffects/Assets/WaterWindNoise.dds",
]

REQUIRED_WEATHER_PACKS = [
    "DLCCoast.toml",
    "DLCNukaWorld.toml",
    "Fallout4.toml",
    "NAC.toml",
    "Review.toml",
    "Templates.toml",
]

REQUIRED_HEIGHTMAPS = [
    "Commonwealth.Terrain.HeightMap.-96.-96.95.95.-1040.5609.dds",
    "DLC03FarHarbor.Terrain.HeightMap.-29.-22.20.31.-197.1027.dds",
    "DiamondCity.Terrain.HeightMap.-1.-2.9.7.-263.-256.dds",
    "NukaWorld.Terrain.HeightMap.-32.-32.32.32.-5.1861.dds",
    "SanctuaryHillsWorld.Terrain.HeightMap.-25.-9.2.25.0.1311.dds",
]

REQUIRED_UPSCALING_LICENSES = [
    "Shaders/Upscaling/Streamline/license.txt",
    "Shaders/Upscaling/Streamline/3rd-party-licenses.md",
    "Shaders/Upscaling/Streamline/nvngx_dlss.license.txt",
    "Shaders/Upscaling/Streamline/reflex.license.txt",
    "Shaders/Upscaling/Streamline/amd-fidelityfx-license.md",
    "Shaders/Upscaling/Streamline/amd-fidelityfx-third-party-notices.md",
    "Shaders/Upscaling/Streamline/D3D12/LICENSE.txt",
]


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def parse_version_and_hash() -> tuple[str, str]:
    xmake_txt = (REPO_ROOT / "xmake.lua").read_text(encoding="utf-8")
    m = re.search(r'local\s+plugin_version\s*=\s*"([^"]+)"', xmake_txt)
    if not m:
        raise RuntimeError("Could not parse plugin_version from xmake.lua")
    version = m.group(1)
    short_hash = subprocess.check_output(
        ["git", "-C", str(REPO_ROOT), "rev-parse", "--short=8", "HEAD"],
        text=True,
    ).strip()
    return version, short_hash


def run_shader_stage() -> None:
    env = os.environ.copy()
    xmake_dir = r"D:\Coding\Tools\xmake"
    if os.path.isdir(xmake_dir) and xmake_dir.lower() not in env.get("PATH", "").lower():
        env["PATH"] = xmake_dir + os.pathsep + env.get("PATH", "")
    env.pop("XSE_FO4_GAME_PATH", None)
    env.pop("XSE_FO4_MODS_PATH", None)
    xmake_exe = shutil.which("xmake", path=env.get("PATH")) or r"D:\Coding\Tools\xmake\xmake.exe"
    print("[stage] Running xmake build -y ShaderStage ...", flush=True)
    subprocess.check_call([xmake_exe, "build", "-y", "ShaderStage"], cwd=str(REPO_ROOT), env=env)


def build_default_toml(version: str, short_hash: str) -> bytes:
    lines = [
        f"# Commonwealth Shaders v{version} ({short_hash}) - Default Release Configuration (OG / NG / AE)",
        "# Press Shift+F2 in-game to open the built-in panel and customize settings.",
        "# All signed-off visual and engine features are enabled; ShaderFixes loads automatically.",
        "# Developer/debug tools (RemoteControl, RenderDoc, PerformanceOverlay, debug channels, telemetry) are OFF.",
        "# Optional hardware/display features (Upscaling, FrameGeneration, HDRDisplay) can be enabled",
        "# in-game via Shift+F2 (install the optional Upscaling Runtimes pack for DLSS / FSR 3 / FSR 4 / Frame Gen).",
        "",
        "[logging]",
        'level = "info"',
        "",
    ]
    for feat in PLAYABLE_FEATURES:
        lines.append(f"[features.{feat}]")
        lines.append("load = true")
        lines.append("")
    return ("\r\n".join(lines)).encode("utf-8")


def audit_main_archive(
    zip_path: Path,
    dll_path: Path,
    compat_marker_path: Path,
    baker_path: Path,
    include_highclouds: bool,
) -> dict:
    violations: list[str] = []
    members: dict[str, zipfile.ZipInfo] = {}
    with zipfile.ZipFile(zip_path, "r") as zf:
        bad_member = zf.testzip()
        if bad_member is not None:
            raise RuntimeError(f"CRC check failed on {zip_path.name}: corrupt member '{bad_member}'")

        for info in zf.infolist():
            if info.is_dir():
                continue
            arc = info.filename.replace("\\", "/")
            low = arc.lower()
            base = os.path.basename(low)
            ext = os.path.splitext(base)[1]
            if low in members:
                violations.append(f"DUPLICATE member: {arc}")
            members[low] = info

            if ext in MAIN_FORBIDDEN_EXTS:
                violations.append(f"FORBIDDEN ext ({ext}): {arc}")
            if base in MAIN_FORBIDDEN_NAMES:
                violations.append(f"FORBIDDEN filename: {arc}")
            for sub in MAIN_FORBIDDEN_SUBSTRINGS:
                if sub == "fo4communityshaders" and low == COMPAT_MARKER_ARC.lower():
                    continue
                if sub in low:
                    violations.append(f"FORBIDDEN substring ({sub}): {arc}")
            for pat in MAIN_FORBIDDEN_DLL_GLOBS:
                if fnmatch.fnmatch(base, pat):
                    violations.append(f"FORBIDDEN vendor DLL ({pat}): {arc}")
            # Only CommonwealthShaders.dll and its private TTS/FTS compat marker are allowed inside the GPL main package.
            if ext == ".dll" and low not in ALLOWED_MAIN_DLLS:
                violations.append(f"UNEXPECTED DLL in GPL main package: {arc}")

        required = list(REQUIRED_MAIN_FILES)
        required.extend(f"F4SE/Plugins/CommonwealthShaders/Weather/{w}" for w in REQUIRED_WEATHER_PACKS)
        required.extend(f"Textures/Terrain/HeightMaps/{h}" for h in REQUIRED_HEIGHTMAPS)
        if include_highclouds:
            required.append("Shaders/FO4/Atmosphere/HighClouds/CREDITS.md")
            hc_count = sum(1 for k in members if k.startswith("shaders/fo4/atmosphere/highclouds/") and k.endswith(".png"))
            if hc_count != 12:
                violations.append(f"Expected 12 HighClouds PNGs, found {hc_count}")

        for req in required:
            if req.lower() not in members:
                violations.append(f"MISSING required file: {req}")

        # Verify exact binary SHA-256 against compiled outputs
        dll_sha_disk = sha256_file(dll_path)
        dll_sha_zip = sha256_bytes(zf.read("F4SE/Plugins/CommonwealthShaders.dll"))
        if dll_sha_disk != dll_sha_zip:
            violations.append(f"DLL SHA-256 mismatch: disk={dll_sha_disk} zip={dll_sha_zip}")

        compat_sha_disk = sha256_file(compat_marker_path)
        compat_sha_zip = sha256_bytes(zf.read(COMPAT_MARKER_ARC))
        if compat_sha_disk != compat_sha_zip:
            violations.append(f"CompatMarker DLL SHA-256 mismatch: disk={compat_sha_disk} zip={compat_sha_zip}")

        baker_sha_disk = sha256_file(baker_path)
        baker_sha_zip = sha256_bytes(zf.read("F4SE/Plugins/CommonwealthShaders/CWMeshBaker.exe"))
        if baker_sha_disk != baker_sha_zip:
            violations.append(f"CWMeshBaker SHA-256 mismatch: disk={baker_sha_disk} zip={baker_sha_zip}")

        # Verify release TOML parses cleanly (no \r\r\n corruption) and has zero dev tools enabled
        toml_raw = zf.read("F4SE/Plugins/CommonwealthShaders/CommonwealthShaders.toml")
        if b"\r\r" in toml_raw:
            violations.append("Corrupt CRCR (\\r\\r) line endings in release TOML")
        toml_txt = toml_raw.decode("utf-8")
        try:
            tomllib.loads(toml_txt)
        except Exception as exc:
            violations.append(f"Release TOML failed tomllib.loads(): {exc}")
        for forbidden_sec in ("[features.RemoteControl]", "[features.RenderDoc]", "[features.PerformanceOverlay]", "[logging.channels]", "telemetry = true"):
            if forbidden_sec in toml_txt:
                violations.append(f"FORBIDDEN dev config entry in release TOML: {forbidden_sec}")

    if violations:
        raise RuntimeError("Main archive compliance audit FAILED:\n  - " + "\n  - ".join(violations))

    return {
        "archive": zip_path.name,
        "size_bytes": zip_path.stat().st_size,
        "sha256": sha256_file(zip_path),
        "file_count": len(members),
        "dll_sha256": dll_sha_disk,
        "compat_marker_sha256": compat_sha_disk,
        "baker_sha256": baker_sha_disk,
        "highclouds_included": include_highclouds,
    }


def build_main_archive(
    out_path: Path,
    version: str,
    short_hash: str,
    dll_path: Path,
    compat_marker_path: Path,
    baker_path: Path,
    include_highclouds: bool,
) -> dict:
    entries: dict[str, Path | bytes] = {}

    def add_file(arc_path: str, src: Path) -> None:
        arc = arc_path.replace("\\", "/")
        if not src.is_file():
            raise FileNotFoundError(f"Required source missing: {src}")
        key = arc.lower()
        if key in entries:
            raise RuntimeError(f"Duplicate archive destination: {arc}")
        entries[arc] = src

    def add_bytes(arc_path: str, data: bytes) -> None:
        arc = arc_path.replace("\\", "/")
        if arc.lower() in {k.lower() for k in entries}:
            raise RuntimeError(f"Duplicate archive destination: {arc}")
        entries[arc] = data

    # 1. Core binaries & playable release config
    add_file("F4SE/Plugins/CommonwealthShaders.dll", dll_path)
    add_file(COMPAT_MARKER_ARC, compat_marker_path)
    add_file("F4SE/Plugins/CommonwealthShaders/CWMeshBaker.exe", baker_path)
    add_bytes("F4SE/Plugins/CommonwealthShaders/CommonwealthShaders.toml", build_default_toml(version, short_hash))

    # 2. Root license & attribution files + component licenses
    add_file("LICENSE", REPO_ROOT / "LICENSE")
    add_file("EXCEPTIONS.md", REPO_ROOT / "EXCEPTIONS.md")
    add_file("ATTRIBUTION.md", REPO_ROOT / "ATTRIBUTION.md")
    lic_map = {
        "F4SE/Plugins/CommonwealthShaders/Licenses/LICENSE-SebH-MIT.txt":
            REPO_ROOT / "vendor/community-shaders-shared/package/SKSE/Plugins/CommunityShaders/Licenses/LICENSE-SebH-MIT.txt",
        "F4SE/Plugins/CommonwealthShaders/Licenses/RenoDX.MIT.LICENSE":
            REPO_ROOT / "vendor/community-shaders-shared/features/Post Processing/Shaders/PostProcessing/ColorGrading/Include/RenoDX.MIT.LICENSE",
        "F4SE/Plugins/CommonwealthShaders/Licenses/LICENSE-AMD-AntiLag2-MIT.txt":
            REPO_ROOT / "extern/AntiLag2-SDK/LICENSE-AMD-AntiLag2-MIT.txt",
        "F4SE/Plugins/CommonwealthShaders/Licenses/sk_hdr_png-LICENSE.txt":
            REPO_ROOT / "vendor/community-shaders-shared/extern/sk_hdr_png/LICENSE",
        "F4SE/Plugins/CommonwealthShaders/Licenses/community-shaders-shared-COPYING.txt":
            REPO_ROOT / "vendor/community-shaders-shared/COPYING.txt",
        "F4SE/Plugins/CommonwealthShaders/Licenses/WaterAssets-SOURCES.md":
            REPO_ROOT / "scripts/assets/water/SOURCES.md",
    }
    for arc, src in lic_map.items():
        add_file(arc, src)

    # 3. package/** (excluding package/Shaders/** and .gitkeep)
    pkg_root = REPO_ROOT / "package"
    for src in sorted(pkg_root.rglob("*")):
        if not src.is_file():
            continue
        rel = src.relative_to(pkg_root).as_posix()
        if rel.startswith("Shaders/"):
            continue
        if src.name.lower() in MAIN_FORBIDDEN_NAMES or src.suffix.lower() in MAIN_FORBIDDEN_EXTS:
            continue
        add_file(rel, src)

    # 4. build/ShaderStage/Shaders/** (handles shared.shadowed + excludes Streamline/FidelityFX/XeSS)
    stage_root = REPO_ROOT / "build/ShaderStage/Shaders"
    if not stage_root.is_dir():
        raise RuntimeError(f"ShaderStage directory missing: {stage_root}")
    for src in sorted(stage_root.rglob("*")):
        if not src.is_file():
            continue
        rel = "Shaders/" + src.relative_to(stage_root).as_posix()
        low = rel.lower()
        if low.startswith("shaders/fo4/atmosphere/highclouds/"):
            continue  # controlled explicitly via --no-highclouds below
        if src.name.lower() in MAIN_FORBIDDEN_NAMES or src.suffix.lower() in MAIN_FORBIDDEN_EXTS:
            continue
        add_file(rel, src)

    # 5. Optional HighClouds overlay (CC0/CC-BY + Seedream AI with CREDITS.md)
    if include_highclouds:
        hc_root = REPO_ROOT / "features/Atmosphere/Shaders/FO4/Atmosphere/HighClouds"
        if not hc_root.is_dir():
            raise RuntimeError(f"HighClouds directory missing (pass --no-highclouds to omit): {hc_root}")
        for src in sorted(hc_root.iterdir()):
            if src.is_file() and (src.suffix.lower() == ".png" or src.name == "CREDITS.md"):
                add_file(f"Shaders/FO4/Atmosphere/HighClouds/{src.name}", src)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out_path.with_suffix(".zip.tmp")
    with zipfile.ZipFile(tmp_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        for arc in sorted(entries):
            val = entries[arc]
            if isinstance(val, bytes):
                zf.writestr(arc, val)
            else:
                zf.write(val, arcname=arc)
    if out_path.exists():
        out_path.unlink()
    tmp_path.rename(out_path)
    return audit_main_archive(out_path, dll_path, compat_marker_path, baker_path, include_highclouds)


def build_upscaling_pack(out_path: Path, version: str) -> dict:
    sl_root = REPO_ROOT / "features/Upscaling/Shaders/Upscaling/Streamline"
    if not sl_root.is_dir():
        raise RuntimeError(f"Staged Streamline directory missing: {sl_root} (run scripts/fetch-sdks.ps1 first)")

    readme = (
        f"Commonwealth Shaders v{version} — Optional Upscaling & Frame Generation Runtime Pack\r\n"
        "====================================================================================\r\n"
        "\r\n"
        "This optional add-on installs proprietary vendor binaries required for NVIDIA DLSS / DLSS-G /\r\n"
        "Reflex, AMD FSR 3 / FSR 4 / Frame Generation, and the Microsoft DirectX 12 Agility SDK.\r\n"
        "They are distributed separately from the main GPL-3.0 Commonwealth Shaders archive to keep\r\n"
        "the core release 100% open-license.\r\n"
        "\r\n"
        "Install alongside Commonwealth Shaders with MO2 or Vortex, then enable Upscaling / Frame\r\n"
        "Generation inside the in-game Shift+F2 panel (requires borderless windowed mode).\r\n"
        "\r\n"
        "All 7 original vendor license files are preserved verbatim under Shaders\\Upscaling\\Streamline\\.\r\n"
    ).encode("utf-8")

    files = sorted(p for p in sl_root.rglob("*") if p.is_file())
    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out_path.with_suffix(".zip.tmp")
    with zipfile.ZipFile(tmp_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        zf.writestr("README_UPSCALING_RUNTIMES.txt", readme)
        for src in files:
            arc = "Shaders/Upscaling/Streamline/" + src.relative_to(sl_root).as_posix()
            zf.write(src, arcname=arc)
    if out_path.exists():
        out_path.unlink()
    tmp_path.rename(out_path)

    with zipfile.ZipFile(out_path, "r") as zf:
        bad = zf.testzip()
        if bad is not None:
            raise RuntimeError(f"CRC check failed on {out_path.name}: {bad}")
        names = {n.replace("\\", "/").lower() for n in zf.namelist()}
        missing_lic = [r for r in REQUIRED_UPSCALING_LICENSES if r.lower() not in names]
        if missing_lic:
            raise RuntimeError(f"Missing vendor licenses in upscaling pack: {missing_lic}")
        dll_count = sum(1 for n in names if n.endswith(".dll"))
        if dll_count < 15:
            raise RuntimeError(f"Expected >= 15 upscaling DLLs, found {dll_count}")

    return {
        "archive": out_path.name,
        "size_bytes": out_path.stat().st_size,
        "sha256": sha256_file(out_path),
        "file_count": len(files) + 1,
        "dll_count": dll_count,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Build GPL-3.0-compliant Commonwealth Shaders release archives.")
    ap.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR, help="Output directory for zip archives")
    ap.add_argument("--no-stage", action="store_true", help="Skip running `xmake build -y ShaderStage`")
    ap.add_argument("--no-highclouds", action="store_true", help="Omit optional local HighClouds PNG overlay")
    ap.add_argument("--skip-upscaling-pack", action="store_true", help="Skip building the optional Upscaling Runtimes zip")
    args = ap.parse_args()

    version, short_hash = parse_version_and_hash()
    dll_path = REPO_ROOT / "build/windows/x64/releasedbg/CommonwealthShaders.dll"
    compat_marker_path = REPO_ROOT / "build/windows/x64/releasedbg/CompatMarker/FO4CommunityShaders.dll"
    baker_path = REPO_ROOT / "build/windows/x64/releasedbg/CWMeshBaker.exe"
    if not dll_path.is_file() or not compat_marker_path.is_file() or not baker_path.is_file():
        raise RuntimeError(
            f"Missing compiled binaries ({dll_path} / {compat_marker_path} / {baker_path}); "
            "run `xmake build -y CommonwealthShaders FO4CommunityShadersCompat CWMeshBaker` first."
        )

    if not args.no_stage:
        run_shader_stage()

    main_zip = args.out_dir / f"CommonwealthShaders_v{version}_{short_hash}.zip"
    print(f"[pack] Building GPL-3.0 main release: {main_zip}", flush=True)
    main_info = build_main_archive(
        main_zip,
        version=version,
        short_hash=short_hash,
        dll_path=dll_path,
        compat_marker_path=compat_marker_path,
        baker_path=baker_path,
        include_highclouds=not args.no_highclouds,
    )
    print(
        f"[OK] Main archive: {main_info['archive']} | {main_info['file_count']} files | "
        f"{main_info['size_bytes'] / (1024 * 1024):.2f} MiB | sha256={main_info['sha256'][:16]}",
        flush=True,
    )

    manifest = {
        "generated_utc": datetime.now(timezone.utc).isoformat(),
        "version": version,
        "git_short_hash": short_hash,
        "main_package": main_info,
    }

    if not args.skip_upscaling_pack:
        up_zip = args.out_dir / f"CommonwealthShaders_UpscalingRuntimes_v{version}.zip"
        print(f"[pack] Building optional Upscaling Runtimes pack: {up_zip}", flush=True)
        up_info = build_upscaling_pack(up_zip, version=version)
        manifest["upscaling_runtime_pack"] = up_info
        print(
            f"[OK] Upscaling pack: {up_info['archive']} | {up_info['file_count']} files ({up_info['dll_count']} DLLs) | "
            f"{up_info['size_bytes'] / (1024 * 1024):.2f} MiB | sha256={up_info['sha256'][:16]}",
            flush=True,
        )

    manifest_path = args.out_dir / f"CommonwealthShaders_v{version}_{short_hash}.manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"[OK] Manifest written: {manifest_path}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
