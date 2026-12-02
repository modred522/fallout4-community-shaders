// A test-only shader: Post Processing's ISHDR tonemap constants (FO4/PostProcessing/Tonemap.hlsli) for
// tests/ShaderABIChecks.cpp, which compares them with cs::features::post_processing::TonemapConstants.

#include "FO4/PostProcessing/Tonemap.hlsli"

float4 main() : SV_Target
{
	return PPExposure + PPBloom + PPGame + PPCreative + PPNight + PPNightTint + PPLocal0 + PPLocal1 + PPLocal2 + PPLocal3 + PPGrade + PPWhiteBalance[0] + PPWhiteBalance[1] +
	       PPWhiteBalance[2] + PPGradeTint + PPGlare + PPGlareView + PPGlareSource[0] + PPGlareSource[1];
}
