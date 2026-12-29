#pragma once

#include "OpenDRTSettings.h"

#include <array>
#include <cstdint>

// The constant buffers Post Processing binds. The upstream passes' buffers keep upstream Post Processing's layouts field
// for field (the HLSL names in the comments where they differ); PostProcessTonemap is FO4's own
// (FO4/PostProcessing/Tonemap.hlsli). tests/ShaderABIChecks.cpp compares every member's offset and size with the
// compiled shader's.
namespace cs::features::post_processing
{
	using Float4 = std::array<float, 4>;

	// AutoExposureCB (b1), FO4/PostProcessing/HistogramCS.hlsl.
	struct alignas(16) AutoExposureConstants
	{
		float adaptArea[2];  // AdaptArea
		// Upstream's layout; the FO4 meter reads neither the range nor the compensation (the tonemap clamps the adapted
		// level and applies the compensation, PPExposure), which carry the frame's values for reference.
		float adaptationRange[2];    // AdaptationRange
		float adaptLerp;             // AdaptLerp
		float exposureCompensation;  // ExposureCompensation
		float purkinjeStartEV;       // PurkinjeStartEV
		float purkinjeMaxEV;         // PurkinjeMaxEV
		float purkinjeStrength;      // PurkinjeStrength
		float exposureTarget;        // ExposureTarget
		// Upstream's padding; the FO4 histogram reads its trimmed range here.
		float lowPercent;   // LowPercent
		float highPercent;  // HighPercent
		// FO4: the sky's share of a pixel's weight (1 weighs it as any pixel) and the lerp in stops toward a darker level
		// (adaptLerp is toward a brighter one).
		float skyWeight;        // SkyWeight
		float adaptLerpDarker;  // AdaptLerpDarker
		float reserved[2];      // Reserved (xy active render width/height in TexColor; 0 = full texture)
	};
	static_assert(sizeof(AutoExposureConstants) == 64);

	// LocalExposureCB (b1), PostProcessing/LocalExposure/localexposure.cs.hlsl.
	struct alignas(16) LocalExposureConstants
	{
		float manualExposure;              // ManualExposure
		float strength;                    // Strength
		float highlightContrast;           // HighlightContrast
		float shadowContrast;              // ShadowContrast
		float detailStrength;              // DetailStrength
		float baseBlend;                   // BaseBlend
		float blurRadius;                  // BlurRadius
		float middleGreyBias;              // MiddleGreyBias
		float highlightThreshold;          // HighlightThreshold
		float shadowThreshold;             // ShadowThreshold
		float highlightThresholdStrength;  // HighlightThresholdStrength
		float shadowThresholdStrength;     // ShadowThresholdStrength
		std::uint32_t inputWidth;          // InputWidth
		std::uint32_t inputHeight;         // InputHeight
		std::uint32_t blurredWidth;        // BlurredWidth
		std::uint32_t blurredHeight;       // BlurredHeight
		float logLuminanceMin;             // LogLuminanceMin
		float logLuminanceMax;             // LogLuminanceMax
		float padding[2];                  // Padding1
	};
	static_assert(sizeof(LocalExposureConstants) == 80);

	// ExposureFusionCB (b1), FO4/PostProcessing/ExposureFusionCS.hlsl (UE 5.6 Laplacian pyramid local exposure).
	struct alignas(16) ExposureFusionConstants
	{
		Float4 exposure;       // Exposure
		Float4 fusionParams;   // FusionParams
		Float4 sourceUvScale;  // SourceUvScale
	};
	static_assert(sizeof(ExposureFusionConstants) == 48);

	// BloomCB (b1), FO4/PostProcessing/BloomCS.hlsl.
	struct alignas(16) BloomConstants
	{
		float threshold;         // Threshold
		float upsampleRadius;    // UpsampleRadius
		float upsampleMult;      // UpsampleMult
		float currentMipMult;    // CurrentMipMult
		float sourceUvScale[4];  // SourceUvScale (xy active/alloc UV scale, zw clamped max UV)
		Float4 exposure;         // Exposure (x exposureScale, y darkest, z brightest, w 1 = autoExposure)
		Float4 localParams;      // LocalParams (x fusionStrength when Exposure Fusion active else 0, y nightCurveEV, zw unused)
	};
	static_assert(sizeof(BloomConstants) == 64);

	// ColorCB (b1 of the LUT generator), PostProcessing/ColorGrading/Apply.hlsli, same names.
	struct alignas(16) ColorConstants
	{
		Float4 asccdl[3];
		Float4 liftgammagain[3];
		Float4 inOutGamma;
		Float4 oklchSaturation;
		Float4 oklchColorMixer[7];
		Float4 contrast;
		Float4 pivot;
		Float4 exposureTemperatureTint;
		Float4 shadows;
		Float4 midtones;
		Float4 highlights;
		Float4 shadowsHighlightsRange;
		Float4 tonemapParams[2];
		Float4 inputToWorking[3];
		Float4 workingToTonemap[3];
		Float4 tonemapToOutput[3];
		Float4 workingToXYZ[3];
		Float4 xyzToWorking[3];
		Float4 workingWhitePoint;
		Float4 shadowsOffset;
		Float4 midtonesOffset;
		Float4 highlightsOffset;
		Float4 cinematic;
		Float4 fade;
		Float4 tint;
		std::uint32_t logType;
		std::uint32_t skipLDR;
		std::uint32_t skipLUT;
		std::uint32_t enableTonemap;
		std::uint32_t enableColorSpaceTransform;
		std::uint32_t enableHDR;
		float hdrPeakNits;
		float hdrPaperWhiteNits;
		OpenDRTSettings odrtConfig;
	};

	// LensFlareCB (b1), FO4/PostProcessing/LensFlareCS.hlsl (1/4-res ghosts, halo, aperture starburst, anamorphic streak).
	struct alignas(16) LensFlareConstants
	{
		// xy quarter-res output dims, zw inverse quarter-res output dims.
		Float4 dims;
		// x linear highlight threshold (in exposed units), y soft knee width, z ghost intensity, w ghost chroma dispersion.
		Float4 threshold;
		// x halo intensity, y halo radius, z halo width, w halo fisheye compression.
		Float4 halo;
		// x starburst intensity, y starburst length, z aperture blades, w aperture rotation (radians).
		Float4 starburst;
		// x anamorphic intensity, y anamorphic length, z f-number diffraction scale, w viewport aspect ratio (W/H).
		Float4 anamorphic;
		// xyz anamorphic streak tint, w overall lens flare master intensity.
		Float4 anamorphicTint;
		// xy streak unit axis direction (UV space aspect-corrected), z pass step scale, w per-tap attenuation.
		Float4 passParam;
		// x exposureScale (kExposureTarget * comp or manual), y darkest, z brightest, w 1 = autoExposure.
		Float4 exposure;
		// x nightExposureCurveEV, y dirtModulation (0..1), zw reserved.
		Float4 extras;
	};
	static_assert(sizeof(LensFlareConstants) == 144);

	// DepthOfFieldCB (b1), FO4/PostProcessing/DepthOfFieldCS.hlsl (linear HDR physical diaphragm DoF).
	struct alignas(16) DepthOfFieldConstants
	{
		// xy full active dims, zw inv full active dims.
		Float4 fullDims;
		// xy half active dims, zw inv half active dims.
		Float4 halfDims;
		// xy tile dims (16x16 full-res tiles), zw allocated texture dims (full).
		Float4 tileAndAllocDims;
		// x focalLengthMM, y fNumber, z effectiveSensorWidthMM, w transitionAlpha (0..1 per frame).
		Float4 optics;
		// x manualFocusMeters, yz focusCoordUV, w focusMode (0=SmartAuto, 1=DialogueTarget, 2=Manual).
		Float4 focus;
		// x targetActive (0/1), y targetProjected (0/1), z targetDistanceMeters, w gameplayFade (0..1).
		Float4 target;
		// x farBlurScale, y nearBlurScale, z maxCoCRadius (screen-width fraction), w firstPersonProtection (0..1).
		Float4 blur;
		// x catEyeVignetting (0..1), y petzvalSwirl (0..1), z highlightBoost (0..1), w apertureRotationRad.
		Float4 bokeh;
		// x cameraDepthFarZ, y cameraDepthNearZ, z farZ-nearZ, w farZ*nearZ (FO4 units, 70u = 1m).
		Float4 depthParams;
		// x splitDividerX, y splitActive (0/1), z tileDilateRadius (tiles), w nearMaxReachPx.
		Float4 control;
		// x activeWidth/allocWidth, y activeHeight/allocHeight, z maxU, w maxV.
		Float4 uvClamp;
	};
	static_assert(sizeof(DepthOfFieldConstants) == 176);

	// MotionBlurCB (b1), FO4/PostProcessing/MotionBlurCS.hlsl (shutter-angle tile neighbor-max depth-aware motion blur).
	struct alignas(16) MotionBlurConstants
	{
		// xy full active dims, zw inv full active dims.
		Float4 dims;
		// xy tile dims (20px scaled tiles), z tileSizePx, w colorAllocWidth.
		Float4 tileAndAllocDims;
		// x velocityScale (shutterAngle/180 * intensity), y maxRadiusPx (resolution-scaled), z sampleCount, w excludeFirstPerson (0/1).
		Float4 params;
		// x cameraDepthFarZ, y cameraDepthNearZ, z farZ-nearZ, w farZ*nearZ.
		Float4 depthParams;
		// x splitDividerX, y splitActive (0/1), z colorActiveW/colorAllocW, w colorActiveH/colorAllocH.
		Float4 control;
		// x depthActiveW/depthAllocW, y depthActiveH/depthAllocH, z depthMaxU, w depthMaxV.
		Float4 depthUvClamp;
	};
	static_assert(sizeof(MotionBlurConstants) == 96);

	// PostProcessTonemap (b8, ISHDR's tonemap), FO4/PostProcessing/Tonemap.hlsli; the members' meaning is documented
	// there.
	struct alignas(16) TonemapConstants
	{
		Float4 exposure;        // PPExposure
		Float4 bloom;           // PPBloom
		Float4 game;            // PPGame
		Float4 creative;        // PPCreative
		Float4 night;           // PPNight
		Float4 nightTint;       // PPNightTint
		Float4 local0;          // PPLocal0
		Float4 local1;          // PPLocal1
		Float4 local2;          // PPLocal2
		Float4 local3;          // PPLocal3
		Float4 glare;           // PPGlare
		Float4 glareView;       // PPGlareView
		Float4 glareSource[2];  // PPGlareSource
		Float4 camera0;         // PPCamera0
		Float4 camera1;         // PPCamera1
		Float4 camera2;         // PPCamera2
		Float4 camera3;         // PPCamera3
		Float4 split;           // PPSplit
		bool operator==(const TonemapConstants&) const = default;
	};
	static_assert(sizeof(TonemapConstants) == 304);
}
