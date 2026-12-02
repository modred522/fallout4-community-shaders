#ifndef FO4_PERMUTATION_HLSLI
#define FO4_PERMUTATION_HLSLI

// FO4: b4 is PerFrame, so the per-draw descriptor uses b8.
namespace Permutation
{
	namespace ExtraFlags
	{
		static const uint InWorld = (1 << 0);
		// Sky draws only (Render/ForwardDraw.h): the host's sky reflection cube capture, the sun's disc billboard and the
		// moons' billboards.
		static const uint InReflection = (1 << 1);
		static const uint IsSun = (1 << 4);
		static const uint SuppressExternalEmittance = (1 << 5);
		static const uint IsMoon = (1 << 11);
	}

	cbuffer PerShader : register(b8)
	{
		uint ExtraShaderDescriptor;
		float EffectRadius;
		uint2 PerShaderPad;
	};
}
#endif
