// Pass 2 (PreDeferredComposite): Deferred & Stage C1/C2 Wetness/Puddle SSR Trace.
// Uses Heitz 2018 GGX VNDF + EA STBN blue noise + unified conservative Min-Depth Hi-Z raymarch
// + Frame N-1 PreImagespace Karis HDR color pyramid with PrevLinearDepth disocclusion validation.

#include "FO4/ScreenSpaceReflections/RayCast.hlsli"

Texture2D<float> HiZDepth : register(t0);
Texture2D<float4> GBufferNormal : register(t1);
Texture2D<float4> GBufferAmbient : register(t2);
Texture2D<float4> GBufferEnvironment : register(t3);
Texture2D<float3> PrevSceneColor : register(t4);
Texture2D<float> PrevLinearDepth : register(t5);
Texture2D<float4> MotionVectors : register(t6);
Texture2D<unorm float2> STBNNoise : register(t7);
Texture2D<float> RawMainDepth : register(t8);

SamplerState LinearClamp : register(s0);

RWTexture2D<float4> OutTraceRaw : register(u0);
RWTexture2D<float2> OutHitData : register(u1);

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	uint2 traceDim = uint2(TraceDim.xy);
	if (any(dtid >= traceDim))
		return;

	uint2 fullPx = SSR::TraceToFullPixel(dtid);
	float rawDepth = RawMainDepth.Load(int3(fullPx, 0));
	// Exclude sky and first-person viewmodel depth partition (FO4Depth::IsFirstPerson).
	if (rawDepth >= SSR::kSkyDepth || FO4Depth::IsFirstPerson(rawDepth)) {
		OutTraceRaw[dtid] = 0.0;
		OutHitData[dtid] = float2(0.0, 1.0);
		return;
	}

	float canonicalDepth = HiZDepth.Load(int3(fullPx, 0));
	if (canonicalDepth >= SSR::kSkyDepth) {
		OutTraceRaw[dtid] = 0.0;
		OutHitData[dtid] = float2(0.0, 1.0);
		return;
	}

	float4 envMat = GBufferEnvironment.Load(int3(fullPx, 0));
	float4 ambMat = GBufferAmbient.Load(int3(fullPx, 0));
	float gloss = ambMat.x;
	float matClass = ambMat.w;
	float matId = matClass * 255.0;

	const bool isUnifiedPbr = FO4PBR::IsPBRMaterial(matClass);
	bool isWaterSurface = !isUnifiedPbr && ((FO4SharedData::EnabledWetnessEffects & 8u) != 0u) && (envMat.y > 253.5 / 255.0);
	bool hasAuthoredEnv = !isUnifiedPbr && (envMat.y > 0.5 / 255.0) && !isWaterSurface;
	bool hasSSRMask = !isUnifiedPbr && (envMat.x > 0.01) && !isWaterSurface;
	bool isEye = abs(matId - 254.0) < 0.5;

	float roughness = SSR::SurfaceRoughness(gloss, matClass, isWaterSurface);
	if (FO4PBR::IsClearCoat(matClass))
		roughness = min(roughness, clamp(envMat.y, 0.04, 1.0));
	OutHitData[dtid] = float2(0.0, roughness);

	bool eligible = false;
	if (isUnifiedPbr) {
		eligible = (roughness < RayParams.y);
	} else if (isWaterSurface) {
		eligible = (envMat.x > 0.01) && (roughness < RayParams.y);
	} else if (hasAuthoredEnv || hasSSRMask) {
		eligible = !isEye && (roughness < RayParams.y);
	}

	if (!eligible) {
		OutTraceRaw[dtid] = 0.0;
		return;
	}

	float2 screenUV = (float2(fullPx) + 0.5) * RenderDim.zw;
	float3 originVS = SSR::ReconstructViewPos(screenUV, canonicalDepth);
	float3 normalVS = SSR::DecodeNormalView(GBufferNormal.Load(int3(fullPx, 0)).xy);
	float3 viewDirVS = normalize(-originVS);

	if (dot(normalVS, viewDirVS) <= 1e-4) {
		OutTraceRaw[dtid] = 0.0;
		return;
	}

	float2 noise = SSR::SampleSTBN(STBNNoise, dtid, Control.x);
	float3 rayDirVS = SSR::SampleGGXVNDF(viewDirVS, normalVS, roughness, noise, RayParams.z);

	// On horizontal rain-soaked surfaces & puddles, strong capillary raindrop ripples can tilt reflection rays
	// downward into the asphalt itself; smoothly hand off below-horizon rays to DynamicCubemaps (matches WaterTraceCS).
	float3 originNormalWS = normalize(FrameBuffer::ViewToWorld(normalVS, false));
	float3 rayDirWS = normalize(FrameBuffer::ViewToWorld(rayDirVS, false));
	float wetPuddleMask = isUnifiedPbr ? saturate(envMat.w) : (isWaterSurface ? saturate(envMat.x) : 0.0);
	float flatHoriz = smoothstep(0.72, 0.90, originNormalWS.z);
	float horizonFade = lerp(1.0, smoothstep(-0.02, 0.08, rayDirWS.z), flatHoriz * saturate(wetPuddleMask * 2.5));
	if (horizonFade <= 1e-4) {
		OutTraceRaw[dtid] = 0.0;
		return;
	}

	// Sub-pixel starting jitter from second decorrelated STBN sample eliminates banding on shallow slopes.
	float startJitter = frac(noise.x + noise.y * 1.61803398875);
	SSR::RayHit hit = SSR::TraceHiZRay(HiZDepth, originVS, normalVS, rayDirVS, roughness, startJitter, false);

	if (!hit.found) {
		OutTraceRaw[dtid] = 0.0;
		return;
	}

	OutHitData[dtid] = float2(hit.hitDistMeters, roughness);

	// Without a valid previous HDR frame (load/teleport/cut/first frame), fall back cleanly to DynamicCubemaps.
	if ((Control.y & SSR_CTRL_PREV_SCENE_VALID) == 0u) {
		OutTraceRaw[dtid] = 0.0;
		return;
	}

	uint2 hitPx = min(uint2(hit.hitUV * RenderDim.xy), max(uint2(RenderDim.xy), uint2(1u, 1u)) - 1u);

	// Physical front-face & coplanar ground validation:
	// - Reject hits against the BACKSIDE of foreground occluders (3rd-person player, curbs, walls, pillars) while
	//   keeping two-sided foliage/branches (class 253) eligible.
	// - Reject physically impossible flat-ground -> same-height flat-ground self-intersections on wet roads/mud.
	float3 hitVS = SSR::ReconstructViewPos(hit.hitUV, hit.hitDepth);
	float3 hitNormalVS = SSR::DecodeNormalView(GBufferNormal.Load(int3(hitPx, 0)).xy);
	float hitMatId = GBufferAmbient.Load(int3(hitPx, 0)).w * 255.0;
	bool hitIsFoliage = abs(hitMatId - 253.0) < 0.5;
	float hitFacing = dot(hitNormalVS, -rayDirVS);
	float backfaceWeight = hitIsFoliage ? 1.0 : smoothstep(-0.22, 0.06, hitFacing);

	float coplanarWeight = 1.0;
	if (flatHoriz > 0.01) {
		float3 hitNormalWS = normalize(FrameBuffer::ViewToWorld(hitNormalVS, false));
		float hitFlatHoriz = smoothstep(0.76, 0.92, hitNormalWS.z);
		if (hitFlatHoriz > 0.01) {
			float hitDeltaZ = FrameBuffer::ViewToWorld(hitVS - originVS, false).z;
			coplanarWeight = lerp(1.0, smoothstep(2.0, 14.0, hitDeltaZ), flatHoriz * hitFlatHoriz);
		}
	}

	float geomWeight = horizonFade * backfaceWeight * coplanarWeight;
	if (geomWeight <= 1e-4) {
		OutTraceRaw[dtid] = 0.0;
		return;
	}

	float2 mv = MotionVectors.Load(int3(hitPx, 0)).xy;
	float2 prevUV = hit.hitUV + mv;

	if (any(prevUV < 0.0) || any(prevUV > 1.0)) {
		OutTraceRaw[dtid] = 0.0;
		return;
	}

	// Disocclusion validation against Frame N-1 linear depth (prevents ghosting/wrong color on newly disoccluded hits).
	float3 hitWS = FrameBuffer::ViewToWorld(hitVS, true);
	float3 hitWSPrev = hitWS + CameraDelta.xyz;
	float3 prevHitVS = mul(PrevView, float4(hitWSPrev, 1.0)).xyz;
	float expectedPrevDepthM = prevHitVS.z * CameraDelta.w;

	float2 prevTexUV = SSR::PrevScreenToTextureUV(prevUV);
	float actualPrevDepthM = PrevLinearDepth.SampleLevel(LinearClamp, prevTexUV, 0.0);
	float relDepthDiff = abs(actualPrevDepthM - expectedPrevDepthM) / max(expectedPrevDepthM, 0.5);
	// Smooth disocclusion fade (estimate [0.08, 0.22], FidelityFX SSSR tolerance range).
	float disoccWeight = 1.0 - smoothstep(0.08, 0.22, relDepthDiff);

	float finalConf = hit.confidence * geomWeight * disoccWeight;
	if (finalConf <= 1e-4) {
		OutTraceRaw[dtid] = 0.0;
		return;
	}

	// Stachowiak 2015 cone footprint mip selection from Karis-filtered HDR color pyramid.
	float coneRadiusPx = roughness * roughness * hit.screenTravelPx * 0.5;
	float coneMip = clamp(log2(max(coneRadiusPx, 1.0)), 0.0, 5.0);
	float3 radiance = SSR::SanitizeHDR(PrevSceneColor.SampleLevel(LinearClamp, prevTexUV, coneMip));

	// Premultiplied HDR output (rgb * conf, conf) guarantees halo-free filtering & upsampling.
	OutTraceRaw[dtid] = float4(radiance * finalConf, finalConf);
}
