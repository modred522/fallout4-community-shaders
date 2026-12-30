// SPDX-License-Identifier: GPL-3.0-only
// @dxc-target: ps_6_6
// @dxc-entry: main
// Phase D3-A: 1-instruction Opaque Hardware Visibility Buffer PS (full hardware Early-Z + Hi-Z, 4 B/px ROP).

#include "NaniteVisCommon.hlsli"

[earlydepthstencil] uint main(VisVSOut input) : SV_Target0
{
	return input.Payload;
}
