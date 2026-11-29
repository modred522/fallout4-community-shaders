// Skin transmission: sunlight through thin skin (ears, nostrils, the nose, fingers), added to the diffuse irradiance before
// the blur from the transmittance the focus-shadow pass measured (ThicknessCS.hlsl). The composite multiplies irradiance
// by albedo and three, so the light gets the three here: a transmittance of 1 matches a sun-facing surface.
// DEBUG: writes the transmittance into the main colour instead (bright orange thin, dark red thick, black none;
// teal where no focus map covers the skin).
#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/SharedData.hlsli"

cbuffer TransmissionCB : register(b0)
{
	float4 Params;  // x strength, y 1 when the transmittance holds diagnostics
	uint2 Origin;
	uint2 Pad;
};

Texture2D<float4> Transmission : register(t0);
Texture2D<float2> Mask : register(t1);

// Diffuse without albedo; the main colour under DEBUG.
RWTexture2D<float4> Output : register(u0);

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	const uint2 pixel = id + Origin;
	if (any(pixel >= uint2(SharedData::BufferDim.xy)) || !(Mask[pixel].x > 0.0))
		return;
	const float4 transmittance = Transmission[pixel];
#if defined(DEBUG)
	const float3 color = transmittance.a > 0.0 ? (Params.y > 0.5 ? transmittance.rgb : sqrt(saturate(transmittance.rgb * 2.0))) : float3(0.0, 0.25, 0.3);
	Output[pixel] = float4(ColorManagement::LinearToScene(color * 0.7), 1.0);
#else
	if (!(transmittance.a > 0.0))
		return;
	float4 color = Output[pixel];
	color.rgb += transmittance.rgb * SharedData::DirLightColor.rgb * (Params.x * 3.0);
	Output[pixel] = color;
#endif
}
