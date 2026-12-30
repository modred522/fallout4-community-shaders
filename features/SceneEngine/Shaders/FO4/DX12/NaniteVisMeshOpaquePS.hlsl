// SPDX-License-Identifier: GPL-3.0-only
// @dxc-target: ps_6_6
// @dxc-entry: main
// Phase O2-3: 1-instruction Opaque Mesh-Shader Visibility Buffer PS (full hardware Early-Z + Hi-Z, 4 B/px ROP).

#include "NaniteVisCommon.hlsli"

[earlydepthstencil] uint main(VisMeshVertOut vertIn, VisMeshPrimOut primIn) : SV_Target0
{
	return primIn.Payload;
}
