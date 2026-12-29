// A test-only shader: Post Processing's ISHDR tonemap constants (FO4/PostProcessing/Tonemap.hlsli) for
// tests/ShaderABIChecks.cpp, which compares them with cs::features::post_processing::TonemapConstants.

#include "FO4/PostProcessing/Tonemap.hlsli"

float4 main() : SV_Target
{
	return PPExposure + PPBloom + PPGame + PPCreative + PPNight + PPNightTint + PPLocal0 + PPLocal1 + PPLocal2 + PPLocal3 + PPGlare + PPGlareView + PPGlareSource[0] +
	       PPGlareSource[1] + PPCamera0 + PPCamera1 + PPCamera2 + PPCamera3 + PPSplit;
}
