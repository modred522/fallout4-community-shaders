# SPDX-License-Identifier: GPL-3.0-or-later
"""Minimal, deterministic DX10 DDS writer/reader for 2D, 2D-Array, and 3D textures.

Supports exact DirectX 10 headers compatible with DirectXTex::LoadFromDDSFile:
  - DXGI_FORMAT_R8G8B8A8_UNORM (28)
  - DXGI_FORMAT_R8G8_UNORM     (49)
  - DXGI_FORMAT_R16_UNORM      (56)
  - DXGI_FORMAT_R8_UNORM       (61)
Includes periodic box-filter mipmap chains for both 2D and 3D textures.
"""
from __future__ import annotations

import pathlib
import struct
import numpy as np

DXGI_FORMAT_R8G8B8A8_UNORM = 28
DXGI_FORMAT_R8G8_UNORM = 49
DXGI_FORMAT_R16_UNORM = 56
DXGI_FORMAT_R8_UNORM = 61

_FMT_INFO = {
    DXGI_FORMAT_R8G8B8A8_UNORM: (4, np.uint8, 4),
    DXGI_FORMAT_R8G8_UNORM: (2, np.uint8, 2),
    DXGI_FORMAT_R16_UNORM: (2, np.uint16, 1),
    DXGI_FORMAT_R8_UNORM: (1, np.uint8, 1),
}

DDSD_CAPS = 0x1
DDSD_HEIGHT = 0x2
DDSD_WIDTH = 0x4
DDSD_PITCH = 0x8
DDSD_PIXELFORMAT = 0x1000
DDSD_MIPMAPCOUNT = 0x20000
DDSD_DEPTH = 0x800000

DDPF_FOURCC = 0x4

DDSCAPS_COMPLEX = 0x8
DDSCAPS_TEXTURE = 0x1000
DDSCAPS_MIPMAP = 0x400000
DDSCAPS2_VOLUME = 0x200000

D3D10_RESOURCE_DIMENSION_TEXTURE2D = 3
D3D10_RESOURCE_DIMENSION_TEXTURE3D = 4


def _downsample_2d(img: np.ndarray, normalize_rg: bool = False, normalize_rgb: bool = False) -> np.ndarray:
    """Box-filter 2D image (H, W, C) float32 by 2x along each dimension >= 2."""
    h, w, c = img.shape
    nh = max(1, h // 2)
    nw = max(1, w // 2)
    if nh * 2 == h and nw * 2 == w:
        out = img.reshape(nh, 2, nw, 2, c).mean(axis=(1, 3))
    elif nh * 2 == h:
        out = img.reshape(nh, 2, nw, c).mean(axis=1)
    elif nw * 2 == w:
        out = img.reshape(nh, nw, 2, c).mean(axis=2)
    else:
        out = img.copy()

    if normalize_rgb and c >= 3:
        n = out[..., :3] * 2.0 - 1.0
        ln = np.sqrt(np.maximum(np.sum(n * n, axis=-1, keepdims=True), 1e-8))
        out[..., :3] = np.clip(n / ln * 0.5 + 0.5, 0.0, 1.0)
    elif normalize_rg and c >= 2:
        nxy = out[..., :2] * 2.0 - 1.0
        nz = np.sqrt(np.maximum(1.0 - np.sum(nxy * nxy, axis=-1, keepdims=True), 1e-4))
        n = np.concatenate([nxy, nz], axis=-1)
        ln = np.sqrt(np.maximum(np.sum(n * n, axis=-1, keepdims=True), 1e-8))
        out[..., :2] = np.clip((n[..., :2] / ln) * 0.5 + 0.5, 0.0, 1.0)
    return out.astype(np.float32)


def _downsample_3d(vol: np.ndarray) -> np.ndarray:
    """Box-filter 3D volume (D, H, W, C) float32 by 2x along each dimension >= 2."""
    d, h, w, c = vol.shape
    nd = max(1, d // 2)
    nh = max(1, h // 2)
    nw = max(1, w // 2)
    out = vol
    if nd * 2 == d:
        out = out.reshape(nd, 2, h, w, c).mean(axis=1)
    if nh * 2 == h:
        out = out.reshape(nd, nh, 2, w, c).mean(axis=2)
    if nw * 2 == w:
        out = out.reshape(nd, nh, nw, 2, c).mean(axis=3)
    return out.astype(np.float32)


def _quantize(arr: np.ndarray, dxgi_format: int) -> bytes:
    _, dtype, ch = _FMT_INFO[dxgi_format]
    if arr.ndim == 2:
        arr = arr[..., None]
    assert arr.shape[-1] == ch, f"Expected {ch} channels for DXGI {dxgi_format}, got {arr.shape[-1]}"
    if dtype == np.uint8:
        q = np.clip(np.rint(arr * 255.0), 0, 255).astype(np.uint8)
    elif dtype == np.uint16:
        q = np.clip(np.rint(arr * 65535.0), 0, 65535).astype(np.uint16)
    else:
        raise ValueError(f"Unsupported dtype {dtype}")
    return np.ascontiguousarray(q).tobytes()


def _pack_dx10_header(
    width: int,
    height: int,
    depth: int,
    mip_count: int,
    array_size: int,
    dxgi_format: int,
    is_3d: bool,
) -> bytes:
    bpp, _, _ = _FMT_INFO[dxgi_format]
    flags = DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PIXELFORMAT | DDSD_PITCH
    if mip_count > 1:
        flags |= DDSD_MIPMAPCOUNT
    if is_3d:
        flags |= DDSD_DEPTH

    caps = DDSCAPS_TEXTURE
    if mip_count > 1 or array_size > 1 or is_3d:
        caps |= DDSCAPS_COMPLEX
    if mip_count > 1:
        caps |= DDSCAPS_MIPMAP
    caps2 = DDSCAPS2_VOLUME if is_3d else 0

    pitch = width * bpp
    # 128-byte DDS header (magic + 124-byte DDS_HEADER)
    hdr = bytearray()
    hdr += b"DDS "
    hdr += struct.pack(
        "<7I",
        124,
        flags,
        height,
        width,
        pitch,
        depth if is_3d else 1,
        mip_count,
    )
    hdr += b"\x00" * (11 * 4)  # dwReserved1[11]
    # DDS_PIXELFORMAT (32 bytes): DX10 FourCC
    hdr += struct.pack("<2I4s5I", 32, DDPF_FOURCC, b"DX10", 0, 0, 0, 0, 0)
    hdr += struct.pack("<5I", caps, caps2, 0, 0, 0)
    # 20-byte DDS_HEADER_DXT10
    dim = D3D10_RESOURCE_DIMENSION_TEXTURE3D if is_3d else D3D10_RESOURCE_DIMENSION_TEXTURE2D
    hdr += struct.pack("<5I", dxgi_format, dim, 0, array_size, 0)
    assert len(hdr) == 148
    return bytes(hdr)


def write_dds_2d(
    path: pathlib.Path,
    image: np.ndarray,
    dxgi_format: int,
    generate_mips: bool = True,
    normalize_rg: bool = False,
    normalize_rgb: bool = False,
) -> int:
    """Write a 2D (H, W, C) or 2D-Array (N, H, W, C) float32 [0, 1] array to DX10 DDS."""
    arr = np.asarray(image, dtype=np.float32)
    if arr.ndim == 2:
        arr = arr[None, ..., None]
    elif arr.ndim == 3:
        arr = arr[None, ...]
    assert arr.ndim == 4, f"Expected (H,W,C) or (N,H,W,C), got {arr.shape}"
    array_size, height, width, _ = arr.shape

    mip_count = 1
    if generate_mips:
        s = max(width, height)
        while s > 1:
            s //= 2
            mip_count += 1

    payload = bytearray()
    for sl in range(array_size):
        cur = arr[sl]
        payload += _quantize(cur, dxgi_format)
        for _ in range(1, mip_count):
            cur = _downsample_2d(cur, normalize_rg=normalize_rg, normalize_rgb=normalize_rgb)
            payload += _quantize(cur, dxgi_format)

    path.parent.mkdir(parents=True, exist_ok=True)
    header = _pack_dx10_header(width, height, 1, mip_count, array_size, dxgi_format, is_3d=False)
    path.write_bytes(header + bytes(payload))
    return mip_count


def write_dds_3d(
    path: pathlib.Path,
    volume: np.ndarray,
    dxgi_format: int,
    generate_mips: bool = True,
) -> int:
    """Write a 3D (D, H, W, C) or (D, H, W) float32 [0, 1] volume to DX10 Texture3D DDS."""
    vol = np.asarray(volume, dtype=np.float32)
    if vol.ndim == 3:
        vol = vol[..., None]
    assert vol.ndim == 4, f"Expected (D,H,W,C), got {vol.shape}"
    depth, height, width, _ = vol.shape

    mip_count = 1
    if generate_mips:
        s = max(width, height, depth)
        while s > 1:
            s //= 2
            mip_count += 1

    payload = bytearray()
    cur = vol
    payload += _quantize(cur, dxgi_format)
    for _ in range(1, mip_count):
        cur = _downsample_3d(cur)
        payload += _quantize(cur, dxgi_format)

    path.parent.mkdir(parents=True, exist_ok=True)
    header = _pack_dx10_header(width, height, depth, mip_count, 1, dxgi_format, is_3d=True)
    path.write_bytes(header + bytes(payload))
    return mip_count
