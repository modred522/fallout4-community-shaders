// The translucent draws of the unified PBR pipeline. Runs in place of the engine's effect pixel shader where the material is
// glass; the vertex shader, textures and constants stay the engine's, and what an effect variant decides at compile time
// arrives as a flag. It reads the draw as one of the three material entries and leaves the rest to FO4/Translucency.hlsli.
#include "FO4/FogConsumer.hlsli"
#include "FO4/Translucency.hlsli"

// The slots and blocks of Effect.hlsl.
Texture2D<float4> BaseTexture : register(t0);
Texture2D<float4> NormalTexture : register(t1);
Texture2D<float4> DepthTexture : register(t3);
Texture2D<float4> PaletteTexture : register(t4);
TextureCube<float4> AuthoredCube : register(t5);
Texture2D<float4> MaskTexture : register(t7);
SamplerState BaseSampler : register(s0);
SamplerState NormalSampler : register(s1);
SamplerState PaletteSampler : register(s4);
SamplerState AuthoredCubeSampler : register(s5);
SamplerState MaskSampler : register(s7);

// Bound for soft edges only.
cbuffer CameraData : register(b0)
{
	float4 CameraData_row0;
};

cbuffer PerMaterial : register(b1)
{
	float4 BaseColor;
	float4 BaseColorScale;
	float4 LightingInfluence;
	float4 EnvmapScale_row0;
};

cbuffer PerGeometry : register(b2)
{
	float4 NativeLights[13];
	float4 PropertyColor;
	float4 AlphaTestRef;
};

// The vertex shader writes more after these where the variant asks for it.
struct PSInput
{
	float4 Position: SV_POSITION0;
	float4 TexCoord0: TEXCOORD0;
	float4 EyeVector: TEXCOORD4;
	float3 Tangent: TEXCOORD7;
	float3 Bitangent: TEXCOORD8;
	float3 Normal: TEXCOORD9;
#if defined(VC)
	float4 Color: COLOR0;
#endif
	float4 FogParam: COLOR1;
};

// The two sources of the dual-source blend.
struct PSOutput
{
	float4 Color: SV_Target0;
	float4 Transmittance: SV_Target1;
};

namespace FO4Translucency
{
	// Fades where the surface comes near the scene behind it or the camera.
	float GetSoftFade(float4 position)
	{
		const float scene = DepthTexture.Load(int3(position.xy, 0)).x;
		// Scene, surface and near plane, in soft depths.
		const float3 distance = LightingInfluence.y / (float3(1.0 - scene, 1.0 - position.z, CameraData_row0.y) * CameraData_row0.z + CameraData_row0.y);
		return saturate(distance.x - distance.y) * smoothstep(0.075, 0.5, saturate(distance.y - distance.z));
	}

	PSOutput Draw(PSInput input)
	{
		const float2 uv = input.TexCoord0.xy;
		const float4 texel = BaseTexture.Sample(BaseSampler, uv);
		const float4 mask = MaskTexture.Sample(MaskSampler, uv);
		const float3 normalTexel = NormalTexture.Sample(NormalSampler, uv).xyw;
		const Geometry geometry = GetGeometry(input.Position, input.Tangent, input.Bitangent, input.Normal, normalTexel.xy * 2.0 - 1.0, input.EyeVector.xyz);

		// The effect shader's color and alpha, without the fades. Its colors are gamma 2.2.
		float4 vertexColor = 1.0;
#if defined(VC)
		vertexColor = input.Color;
#endif
		// Fresnel and the path length through the body replace a falloff that only imitates them.
		const float falloff = HasFlag(kFlagFresnelFalloff) ? FacingOpacity : input.TexCoord0.z;
		const float4 paint = (HasFlag(kFlagBaseTexture) ? texel : 1.0) * pow(vertexColor, 2.2);
		float4 film = paint * BaseColor * float4((HasFlag(kFlagColorFalloff) ? falloff : 1.0).xxx, HasFlag(kFlagAlphaFalloff) ? falloff : 1.0);
		film.a *= MaterialAlpha;
		float presence = paint.a;
		[branch] if (HasFlag(kFlagPaletteColor | kFlagPaletteAlpha))
		{
			const float4 row = pow(BaseColor, 1.0 / 2.2) * vertexColor * falloff;
			if (HasFlag(kFlagPaletteColor))
				film.rgb = PaletteTexture.Sample(PaletteSampler, float2(pow(texel.y, 1.0 / 2.2), row.x)).xyz * BaseColorScale.x;
			if (HasFlag(kFlagPaletteAlpha))
				presence = film.a = PaletteTexture.Sample(PaletteSampler, float2(texel.w, row.w * pow(MaterialAlpha, 1.0 / 2.2))).w;
		}

		// The object's own fade, and the soft one at intersections, take the surface away as a whole.
		float fade = saturate(PropertyColor.w / MaterialAlpha);
		[branch] if (HasFlag(kFlagSoftEdges))
			fade *= GetSoftFade(input.Position);
		// An ORM texture has its own alpha for holes; the color's is paint on the glass.
		if (!HasFlag(kFlagPbrTexture))
			clip(film.a * fade - AlphaTestRef.x);
		if (AlphaTestRef.y < 1.0)
			clip(AlphaTestRef.y - texel.w);

		Material material;
		[branch] if (HasFlag(kFlagPbrTexture))
			material = GetPbrMaterial(paint.rgb, saturate(paint.a * BaseColor.w * MaterialAlpha), saturate(BaseColor.rgb), mask);
		else
		{
			uint width, height, levels;
			MaskTexture.GetDimensions(0, width, height, levels);
			const float maskMean = MaskTexture.SampleLevel(MaskSampler, uv, float(levels - 1)).x;
			const float3 cube = GetCubeMean(AuthoredCube, AuthoredCubeSampler);
			const float3 painted = cube * (EnvmapScale_row0.x * normalTexel.z * mask.x);
			material = GetVanillaMaterial(film.rgb, saturate(film.a), painted, cube, mask.xy, maskMean, normalTexel.z);
			// The texture's holes hold no glass; its clean glass keeps an alpha of a few hundredths.
			material.coverage = smoothstep(0.004, 0.02, presence);
			material.lit = HasFlag(kFlagLit) ? LightingInfluence.x : 0.0;
			if (!HasFlag(kFlagLit))
				material.unlit *= lerp(1.0, PropertyColor.rgb, LightingInfluence.x);
		}
		material.coverage *= fade;
		clip(material.coverage - 1.0 / 1024.0);

		float4 fog = float4(FO4_FOG_FORWARD_COLOR(input.FogParam.xyz, input.Position.xyz), input.FogParam.w);
#if defined(FO4_ATMOSPHERE_FOG)
		[branch] if (Atmosphere::FogActive())
			fog = Atmosphere::Layer(geometry.positionWS, FO4Forward::ScreenUV(input.Position.xyz), input.FogParam.xyz, fog.rgb, fog.a);
#endif
		PSOutput output;
		Shade(material, geometry, input.Position, fog, output.Color, output.Transmittance);
		return output;
	}
}

PSOutput main(PSInput input)
{
	return FO4Translucency::Draw(input);
}
