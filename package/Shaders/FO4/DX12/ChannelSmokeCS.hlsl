// Phase D0 SM6.6 Bindless Channel Smoke Compute Shader.
// Reads a shared input Texture2D via ResourceDescriptorHeap[] and writes a deterministic
// bit-verifiable transform to a shared output RWTexture2D via ResourceDescriptorHeap[].

struct SmokeRootConstants
{
	uint srcSrvIndex;
	uint dstUavIndex;
	uint width;
	uint height;
};

ConstantBuffer<SmokeRootConstants> g_rc : register(b0, space0);

[numthreads(8, 8, 1)]
void main(uint3 a_dtid : SV_DispatchThreadID)
{
	if (a_dtid.x >= g_rc.width || a_dtid.y >= g_rc.height) {
		return;
	}

	Texture2D<float4> srcTex = ResourceDescriptorHeap[g_rc.srcSrvIndex];
	RWTexture2D<float4> dstTex = ResourceDescriptorHeap[g_rc.dstUavIndex];

	float4 v = srcTex.Load(int3(a_dtid.xy, 0));
	float4 outVal = float4(
		v.r * 0.5f + 0.25f,
		v.g * 0.25f + 0.5f,
		v.b + 0.125f,
		1.0f);
	dstTex[a_dtid.xy] = outVal;
}
