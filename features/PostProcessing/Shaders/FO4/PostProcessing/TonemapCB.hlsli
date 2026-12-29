#ifndef FO4_POST_PROCESSING_TONEMAP_CB_HLSLI
#define FO4_POST_PROCESSING_TONEMAP_CB_HLSLI

// b8 is per draw on kImageSpace (ISHDR and ISGamma); shared by no forward or overlay draw.
cbuffer PostProcessTonemap : register(b8)
{
	// x exposure scale (metering target times compensation), yz adapted luminance limits, w 1 = auto exposure.
	float4 PPExposure;
	// x intensity, y tent radius in output texels, z 1 = bloom, w produced marker.
	float4 PPBloom;
	// x imagespace cinematic, y tint, z fade blends; w produced marker.
	float4 PPGame;
	// x creative LUT strength (0 without one), y its size, z game 16^3 LUT blend (ISGamma), w SDR 8-bit TPDF dither amplitude (1/255 in SDR, 0 in HDR).
	float4 PPCreative;
	// x night vision's strength, y fade-in and z full levels (log2 adapted luminance), w night tint weight.
	float4 PPNight;
	// xyz night tint color with luminance 1, w luminance-driven night exposure offset in EV (0 indoors or manual exposure).
	float4 PPNightTint;
	// Local exposure: x strength (0 off), y highlight and z shadow contrast, w detail strength.
	float4 PPLocal0;
	// x broad base blend, y middle grey bias, z highlight and w shadow threshold.
	float4 PPLocal1;
	// x knee width, y halo limit (stops; 8 or more is off), z and w the log luminance range.
	float4 PPLocal2;
	// xy analysed size, z 1 = Exposure Fusion Laplacian pyramid in PostProcessLocalBlurred (0 = bilateral grid).
	float4 PPLocal3;
	// The camera's glare (Glare): x strength (0 off), y one over the reach squared (per square degree), w the number of
	// sources.
	float4 PPGlare;
	// xy the view's half extents at unit depth (one over the projection's x and y scales).
	float4 PPGlareView;
	// Per source: xyz its unit direction in view space (x right, y up, z forward), w its disc's angular radius (radians).
	float4 PPGlareSource[2];
	// Camera optics 0 (all 0.0 by default): x CAS sharpening (0..1), y optical vignette (0..1), z vignette softness (0.1..1), w film halation (0..1).
	float4 PPCamera0;
	// Camera optics 1 (all 0.0 by default): x film grain strength (0..1), y film grain size (0.5..3), z chromatic aberration (0..1), w temporal grain phase.
	float4 PPCamera1;
	// Camera optics 2 (modern camera lens, all 0.0 by default): x lensFlareIntensity (0 off), y lensFlareDirt (0..1), z lensDistortion (-0.35..0.35), w chromaticFalloff (1..6).
	float4 PPCamera2;
	// Camera optics 3 (modern camera lens, all 0.0 by default): x peripheralSoftness (0..1), y peripheralFalloff (1..6), z vignetteApertureBoost (0..0.6), w aspectRatio (W/H).
	float4 PPCamera3;
	// Live split-screen compare & output metrics: x split divider X in [0..1] (<= 0 off), yz 1/outputWidth and 1/outputHeight, w baseline LUT valid (1 = valid).
	float4 PPSplit;
};

#endif
