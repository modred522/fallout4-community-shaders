#ifndef FO4_ATMOSPHERE_CELESTIAL_HLSLI
#define FO4_ATMOSPHERE_CELESTIAL_HLSLI

// The sun's disc as the sky draws it (FO4/Atmosphere/Sky.hlsli Sun): a limb-darkened disc of a given angular radius,
// anti-aliased over one pixel. Functions of directions only.

namespace Atmosphere
{
	namespace Celestial
	{
		// Angle between two unit directions, precise at the sub-degree angles a disc spans: the cross product's length is
		// the sine, where acos of the dot product loses most of its bits.
		float Angle(float3 a_a, float3 a_b)
		{
			const float s = asin(saturate(length(cross(a_a, a_b))));
			return dot(a_a, a_b) >= 0.0 ? s : 3.14159265 - s;
		}

		// Linear limb darkening I(mu) = 1 - u (1 - mu) over the disc's normalized radius, divided by the disc's mean
		// (1 - u / 3) so the disc carries its luminance; u is the Sun's per channel (about 0.5 at 620 nm, 0.6 at 540 nm,
		// 0.75 at 460 nm).
		float3 LimbDarkening(float a_normalizedRadius)
		{
			const float3 u = float3(0.5, 0.6, 0.75);
			const float mu = sqrt(saturate(1.0 - a_normalizedRadius * a_normalizedRadius));
			return (1.0 - u * (1.0 - mu)) / (1.0 - u / 3.0);
		}

		// The disc of angular radius a_radius around a_center toward a_dir: its limb darkening times its coverage of the
		// pixel, which ramps over one pixel at the edge (the angle's screen derivative); zero outside. Call it in uniform
		// control flow.
		float3 Disc(float3 a_dir, float3 a_center, float a_radius)
		{
			const float angle = Angle(a_dir, a_center);
			const float pixel = max(fwidth(angle), 1e-6);
			const float coverage = saturate((a_radius - angle) / pixel + 0.5);
			return coverage > 0.0 ? LimbDarkening(saturate(angle / max(a_radius, 1e-6))) * coverage : 0.0;
		}
	}
}

#endif
