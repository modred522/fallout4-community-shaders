#ifndef FO4_FOG_CONSUMER
#define FO4_FOG_CONSUMER

#include "FO4/ImageBasedLightingConsumer.hlsli"

// Sky & Atmosphere: the aerial perspective and height fog replace the stock fog where the feature produced them.
#if defined(ATMOSPHERE) && defined(FO4CS_SUBSTRATE)
#	include "FO4/FO4ShaderData.hlsli"
#	include "FO4/ForwardPosition.hlsli"
#	include "FO4/Atmosphere/Fog.hlsli"
#	define FO4_ATMOSPHERE_FOG
#endif

// Fog sites compile away unless IBL tints them.
#ifdef IBL
#	define FO4_FOG_VANILLA_COLOR(color) FO4IBL::Fog(color)
#	define FO4_FOG_FORWARD_COLOR(color, screenPosition) FO4IBL::ForwardFog(color, screenPosition)
#else
#	define FO4_FOG_VANILLA_COLOR(color) (color)
#	define FO4_FOG_FORWARD_COLOR(color, screenPosition) (color)
#endif
#endif
