// Copies the region of the near sun cascade around the skin right after the cascades render, before FO4's focus shadow
// maps reuse the array; the transmission pass tests entry points against it for environment shade.
cbuffer EnvCopyCB : register(b0)
{
	uint4 Box;  // xy origin, zw size (texels)
	uint4 Slice;
};

Texture2DArray<float> Source : register(t0);
RWTexture2D<float> Copy : register(u0);

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(id >= Box.zw))
		return;
	Copy[id] = Source.Load(int4(Box.xy + id, Slice.x, 0));
}
