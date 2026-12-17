#ifndef FO4_GBUFFER_VIEWS_HLSLI
#define FO4_GBUFFER_VIEWS_HLSLI

// FO4: host-bound, since these stages do not own the G-buffer views.
// Remapped from upstream t69-t72 to t78-t81 to avoid Skin's t70-t74 block.
namespace FO4GBufferViews
{
	Texture2D<float4> Albedo : register(t78);
	Texture2D<float4> Normal : register(t79);
	Texture2D<float4> Material : register(t80);
	Texture2D<float4> Emissive : register(t81);
}
#endif
