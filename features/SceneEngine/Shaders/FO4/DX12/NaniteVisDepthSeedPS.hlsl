// SPDX-License-Identifier: GPL-3.0-only
// @dxc-target: ps_6_6
// @dxc-entry: main
// Phase D3-A: Seeds internal D32_FLOAT Reverse-Z DSV from NearRevZ to build full hardware Hi-Z.

#include "NaniteVisCommon.hlsli"

float main(VisVSOut input) : SV_Depth
{
	Texture2D<float> nearRevZ = ResourceDescriptorHeap[SrvIndices2.y];
	return nearRevZ.Load(int3(int2(input.Position.xy), 0));
}
