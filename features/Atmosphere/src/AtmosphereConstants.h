#pragma once

// The parameter rows the shaders read (ATMOSPHERE_ROW_*), one definition for both sides.
#include "../Shaders/FO4/Atmosphere/Rows.hlsli"

#include <DirectXMath.h>

#include <cstdint>

// The constant buffers of Sky & Atmosphere's own passes. Each mirrors the HLSL cbuffer named above it, member for member
// in the same order (the HLSL names in the comments); tests/ShaderABIChecks.cpp compares every member's offset and size
// with the compiled shader's.
namespace cs::features::atmosphere
{
	// AtmosphereLut (b0), FO4/Atmosphere/LutCS.hlsl.
	struct alignas(16) LutConstants
	{
		DirectX::XMFLOAT4 atmosphere[ATMOSPHERE_ROW_COUNT];  // AtmosphereData
		std::uint32_t lutSize[4];                            // LutSize
		std::uint32_t skyViewInfo[4];                        // SkyViewInfo
	};
	static_assert(sizeof(LutConstants) == 480);

	// Froxel (b0), FO4/Atmosphere/FroxelCS.hlsl.
	struct alignas(16) FroxelConstants
	{
		std::uint32_t dims[4];  // Dims
		float placement[4];     // Placement
		float temporal[4];      // Temporal
		float wind[4];          // Wind
		float localLights[4];   // LocalLights
	};
	static_assert(sizeof(FroxelConstants) == 80);

	// SkyFogCube (b0), FO4/Atmosphere/SkyFogCS.hlsl.
	struct alignas(16) SkyFogConstants
	{
		float params[4];  // Params
	};
	static_assert(sizeof(SkyFogConstants) == 16);

	// CelestialSources (b0), FO4/Atmosphere/CelestialCS.hlsl.
	struct alignas(16) CelestialSourceConstants
	{
		DirectX::XMFLOAT4 source[2];       // Source
		DirectX::XMFLOAT4 sourceLight[2];  // SourceLight
		DirectX::XMFLOAT4 options;         // Options
	};
	static_assert(sizeof(CelestialSourceConstants) == 80);

	// CloudMap (b0), FO4/Atmosphere/CloudsCS.hlsl: the 2D layers' shadow map.
	struct alignas(16) CloudLayerShadowConstants
	{
		float map[4];    // Map
		float slice[4];  // Slice
		float sun[4];    // Sun
	};
	static_assert(sizeof(CloudLayerShadowConstants) == 48);

	// CloudMean (b1), FO4/Atmosphere/CloudsCS.hlsl CS_CloudOcclusionMean (Sky & Atmosphere's CloudLitSun).
	struct alignas(16) CloudMeanConstants
	{
		float sun[4];  // MeanSun: xyz unit direction to the sun, w the square's side (world units)
	};
	static_assert(sizeof(CloudMeanConstants) == 16);

	// CloudNoise (b0), FO4/Atmosphere/CloudNoiseCS.hlsl.
	struct alignas(16) CloudNoiseConstants
	{
		float params[4];  // Params
	};
	static_assert(sizeof(CloudNoiseConstants) == 16);

	// VolumetricClouds (b0), FO4/Atmosphere/VolumetricClouds.hlsli (every CloudTraceCS.hlsl pass); the members' meaning
	// is documented there.
	struct alignas(16) CloudTraceConstants
	{
		float viewport[4];      // CloudViewport
		float shell[4];         // CloudShell
		float weather[4];       // CloudWeather: x coverage, y type, z extinction, w the weather map's tile (32 km, fixed)
		float wind[4];          // CloudWind
		float noise[4];         // CloudNoise
		float march[4];         // CloudMarch
		float camera[4];        // CloudCamera
		float phase[4];         // CloudPhase
		float lighting[4];      // CloudLighting: x ambient, y the sky light's share at the base (0.5, fixed), z layer pull, w noise blur
		float temporal[4];      // CloudTemporal
		float shadowMap[4];     // CloudShadowMapView
		float shape[4];         // CloudShape
		float types[4];         // CloudTypes
		float high[4];          // CloudHigh
		float detail[4];        // CloudDetail
		float shade[4];         // CloudShade
		float detail2[4];       // CloudDetail2
		float detail3[4];       // CloudDetail3
		float middleGenera[4];  // CloudMiddleGenera
		float highGenera[4];    // CloudHighGenera
		float upperGenera[4];   // CloudUpperGenera
		float iceGenera[4];     // CloudIceGenera
	};
	static_assert(sizeof(CloudTraceConstants) == 352);
}
