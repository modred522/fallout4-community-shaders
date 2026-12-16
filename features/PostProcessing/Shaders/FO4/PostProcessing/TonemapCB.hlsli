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
	// x creative LUT strength (0 without one), y its size, z game 16^3 LUT blend (ISGamma).
	float4 PPCreative;
	// x night vision's strength, y fade-in and z full levels (log2 adapted luminance), w night tint weight.
	float4 PPNight;
	// Night tint color with luminance 1.
	float4 PPNightTint;
	// Local exposure: x strength (0 off), y highlight and z shadow contrast, w detail strength.
	float4 PPLocal0;
	// x broad base blend, y middle grey bias, z highlight and w shadow threshold.
	float4 PPLocal1;
	// x knee width, y halo limit (stops; 8 or more is off), z and w the log luminance range.
	float4 PPLocal2;
	// xy analysed size.
	float4 PPLocal3;
	// Scene grade (SceneGrade): x exposure scale, y luminance contrast around the exposed middle grey, z saturation, w 1 =
	// on (neutral is skipped).
	float4 PPGrade;
	// The white balance: rows of a BT.709 3x3 matrix.
	float4 PPWhiteBalance[3];
	// rgb tint color (luminance 1), a its strength.
	float4 PPGradeTint;
	// The camera's glare (Glare): x strength (0 off), y one over the reach squared (per square degree), w the number of
	// sources.
	float4 PPGlare;
	// xy the view's half extents at unit depth (one over the projection's x and y scales).
	float4 PPGlareView;
	// Per source: xyz its unit direction in view space (x right, y up, z forward), w its disc's angular radius (radians).
	float4 PPGlareSource[2];
};

#endif
