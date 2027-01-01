#ifndef FO4_LIGHT_LIMIT_FIX_CONSUMER_HLSLI
#define FO4_LIGHT_LIMIT_FIX_CONSUMER_HLSLI

#include "FO4/FO4SharedData.hlsli"

#include "Common/ColorManagement.hlsli"
#include "LightLimitFix/Attenuation.hlsli"

namespace FO4LightLimitFix
{
	// FO4-native flag (bit 12, outside upstream LightFlags 0..11):
	// Marks vanilla NonSpecular, non-shadow, non-carryable, non-negative, non-XEMI interior fake bounce/fill bulbs.
	static const uint kLightFlagFakeFill = (1u << 12);
	// FO4-native flag (bit 13): marks player-attached diffuse omni lights (Pip-Boy wrist glow & body lights)
	// that sit inside the player silhouette and must not project coarse 0.15 m voxel shadows onto nearby props.
	static const uint kLightFlagNoVoxelShadow = (1u << 13);
	// FO4-native flag (bit 14): marks any non-shadow, non-carryable, non-negative kNonSpecular bounce/fill bulb
	// (including XEMI window bounce fillers) so interior volumetric fog excludes them cleanly.
	static const uint kLightFlagNonSpecular = (1u << 14);

	float GetInteriorFakeFillScale(uint lightFlags)
	{
		if ((lightFlags & kLightFlagFakeFill) == 0u)
			return 1.0;
		// Bit 6 of GIParams.w signals active interior fake-fill decoupling (fail-safe 1.0 when GI is inactive/outdoors).
		if ((asuint(FO4SharedData::GIParams.w) & 64u) == 0u)
			return 1.0;
		return FO4SharedData::GIInteriorParams.y;
	}

	float3 GetLinearColor(float3 color, uint lightFlags)
	{
		// FO4: native color stays gamma 2.2; signed so kNegative lights subtract.
		return (lightFlags & LightLimitFix::LightFlags::Linear) != 0 ?
		           color :
		           TransferFunctions::SignedGamma22ToLinear(color);
	}

	float3 GetColor(float3 nativeColor, LightLimitFix::Light data)
	{
		// FO4: the health-gated flag bypasses stale metadata after quarantine.
		[branch] if (FO4SharedData::EnabledLightLimitFix == 0) return nativeColor;
		if ((data.lightFlags & LightLimitFix::LightFlags::Disabled) != 0)
			return 0.0;
		const float fakeFillScale = GetInteriorFakeFillScale(data.lightFlags);
		if ((data.lightFlags & LightLimitFix::LightFlags::InverseSquare) == 0)
			return nativeColor * fakeFillScale;
		float3 color = GetLinearColor(data.color, data.lightFlags);
		// FO4: native local BRDF lacks upstream's 1/pi; apply it here.
		return Color::PointLight(color) * (data.fade * fakeFillScale) * Color::BRDFScale;
	}

	float GetAttenuation(LightLimitFix::Light data, float distance, float nativeAttenuation)
	{
		[branch] if (FO4SharedData::EnabledLightLimitFix == 0) return nativeAttenuation;
		if ((data.lightFlags & LightLimitFix::LightFlags::Disabled) != 0)
			return 0.0;
		// FO4: unflagged lights keep the native radial curve.
		if ((data.lightFlags & LightLimitFix::LightFlags::InverseSquare) == 0)
			return nativeAttenuation;
		return LightLimitFix::GetAttenuation(distance, data);
	}
}
#endif
