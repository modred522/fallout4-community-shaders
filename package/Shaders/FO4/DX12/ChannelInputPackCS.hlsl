// @dxc-skip (D3D11 SM5.0 fallback input packer compiled via FXC/RuntimeShaderTests)
// Unified single-pass G-Buffer input packer for D3D11 -> D3D12 shared channel fallback
// (used when a driver or third-party hook rejects SHARED_NTHANDLE adoption on engine color MRTs).

cbuffer ChannelInputPackCB : register(b0)
{
	uint4 g_dims;  // xy = active render extent, zw = target extent
};

Texture2D<float4> g_inAlbedoSpec : register(t0);
Texture2D<float4> g_inNormal : register(t1);
Texture2D<float2> g_inMotion : register(t2);

RWTexture2D<float4> g_outAlbedoRough : register(u0);
RWTexture2D<float4> g_outNormalMotion : register(u1);

[numthreads(8, 8, 1)]
void main(uint3 a_dtid : SV_DispatchThreadID)
{
	if (a_dtid.x >= g_dims.x || a_dtid.y >= g_dims.y) {
		return;
	}

	int3 coord = int3(a_dtid.xy, 0);
	float4 albedoSpec = g_inAlbedoSpec.Load(coord);
	float4 normalRaw = g_inNormal.Load(coord);
	float2 motion = g_inMotion.Load(coord);

	g_outAlbedoRough[a_dtid.xy] = albedoSpec;
	g_outNormalMotion[a_dtid.xy] = float4(normalRaw.xy, motion.xy);
}
