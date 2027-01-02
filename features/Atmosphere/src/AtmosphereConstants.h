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
		std::uint32_t dims[4];             // Dims
		float placement[4];                // Placement
		float temporal[4];                 // Temporal
		float wind[4];                     // Wind
		float localLights[4];              // LocalLights
		float interiorParams[4];           // InteriorParams: x flags (asfloat), y airBounce, z skylightGain, w reserved
		std::int32_t giBrickOrigin[2][4];  // GiBrickOrigin: C0 & C1 voxel brick origins for anti-wall-leak occlusion
		float giVoxelSizes[4];             // GiVoxelSizes: x C0 voxel units, y C1 voxel units, zw unused
		float hizParams[4];                // HiZParams: x flags (asfloat: bit0=curr, bit1=prev), y mip, zw maxMipTexel
		float hizViewport[4];              // HiZViewport: xy activeRenderDim, z cellPx, w halfCellPx
	};
	static_assert(sizeof(FroxelConstants) == 176);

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
		float viewport[4];         // CloudViewport
		float shell[4];            // CloudShell
		float weather[4];          // CloudWeather: x coverage, y type, z extinction, w weather map tile (32 km)
		float wind[4];             // CloudWind: xy sheet drift (km, mod 256), zw volumetric cloud horizontal tile offset [0, 351)
		float volume[4];           // CloudVolume: x calibrated FinalDensity (0 if textures missing), y fixed reference scale (1.4/0.6), z Z-evolution, w vertical roll
		float volumeShape[4];      // CloudVolumeShape: x 3D erosion, y HF wisps, z floor variation scale, w macro variation
		float march[4];            // CloudMarch
		float camera[4];           // CloudCamera
		float phase[4];            // CloudPhase
		float lighting[4];         // CloudLighting: x ambient, y base sky share (0.5), z sky direction, w noise blur
		float shade[4];            // CloudShade: x ground albedo, y ambient AO, z deep tint, w light erosion
		float temporal[4];         // CloudTemporal
		float shadowMap[4];        // CloudShadowMapView
		float options[4];          // CloudOptions: x frame index, y temporal accumulation, z beam share, w low-sun shadows
		float sheets[4];           // CloudSheets: x altocumulus slice, y photo shading, z sheets active, w debug view
		float middleGenera[4];     // CloudMiddleGenera
		float highGenera[4];       // CloudHighGenera
		float upperGenera[4];      // CloudUpperGenera: xy cirrocumulus share/depth, z 4-bit variant bitmask into preloaded 8-slice UpperGeneraTextures
		float iceGenera[4];        // CloudIceGenera
		float particulateTint[4];  // CloudParticulateTint: rgb suspended particulate albedo tint ([1,1,1] neutral water), w reserved
	};
	static_assert(sizeof(CloudTraceConstants) == 320);

	// BeerShadow (b1), shared by CloudTraceCS.hlsl (CS_BeerShadowMap), AerialCS.hlsl (CS_AerialPerspectiveShafts) and
	// FroxelCS.hlsl (CS_FroxelInject): light-space orthographic Beer Shadow Map frame (UE 5.6 VolumetricCloudCommon.ush).
	struct alignas(16) BeerShadowConstants
	{
		float anchor[4];  // BsmAnchor: xyz camera-relative snapped anchor (km), w near-plane distance toward sun (km)
		float right[4];   // BsmRight: xyz unit horizontal light-right basis, w orthographic extent (km)
		float up[4];      // BsmUp: xyz unit light-up basis, w texel resolution (0 when inactive)
		float light[4];   // BsmLight: xyz unit sun direction (toward sun), w far-plane depth (km)
	};
	static_assert(sizeof(BeerShadowConstants) == 64);

	// LightningBoltCB (b0), FO4/Atmosphere/LightningBolt.hlsl.
	struct alignas(16) LightningBoltConstants
	{
		float light[4];     // BoltLight: rgb base plasma radiance (FO4 units), w trunkPulse
		float anim[4];      // BoltAnim: x branchPulse, y leaderProgress, z cloudBaseRelKm, w isCrawler
		float viewport[4];  // BoltViewport: xy viewport size (px), zw 1 / viewport size
		float motion[4];    // BoltMotion: x elapsedSec, y returnWave [0..1], z dartProgress [0..1], w seedNorm [0..1]
	};
	static_assert(sizeof(LightningBoltConstants) == 64);
}
