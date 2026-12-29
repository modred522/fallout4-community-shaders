# Vendored Snapshot of `community-shaders-shared`

This directory is a pinned, read-only subset snapshot of the upstream shared shaders,
utility C++ sources, and license notices originally referenced as a Git submodule at
`extern/community-shaders-shared`.

- **Upstream Repository**: https://github.com/community-shaders/skyrim-community-shaders
  (mirrored via https://github.com/northaxosky/community-shaders-shared)
- **Pinned Commit**: `9bc9f948e549d88b3d8e58b15cd4192ae62a55a8`
- **License**: GNU General Public License v3.0 or later (`COPYING.txt`), plus component
  MIT/Unlicense notices preserved verbatim (`LICENSE-SebH-MIT.txt`, `RenoDX.MIT.LICENSE`,
  `extern/sk_hdr_png/LICENSE`).
- **Scope**: Exactly the 127 files actively consumed by `xmake/shared.lua`
  and `scripts/convert-water-mesh.py` (excluding unrelated Skyrim-only assets).
- **Local Overrides**: Any Commonwealth Shaders divergence is kept outside this folder
  and verified by SHA-256 hash guards in `xmake/shared.lua`.
