#ifndef FO4_SSR_RAYCAST_HLSLI
#define FO4_SSR_RAYCAST_HLSLI

#include "FO4/ScreenSpaceReflections/SSRCommon.hlsli"

namespace SSR
{
	struct RayHit
	{
		bool found;
		float2 hitUV;          // Normalized [0, 1] screen UV inside RenderDim
		float hitDepth;        // Canonical NDC depth at hit point
		float hitDistMeters;   // Linear 3D ray travel distance in meters
		float screenTravelPx;  // Screen-space travel distance in mip-0 pixels
		float confidence;      // Combined angle, roughness, vignette, travel confidence
	};

	// Duff et al. 2017 (JCGT), "Building an Orthonormal Basis, Revisited" - pole-free tangent frame.
	void BuildOrthonormalBasis(float3 n, out float3 t, out float3 b)
	{
		float signZ = n.z >= 0.0 ? 1.0 : -1.0;
		float a = -rcp(signZ + n.z);
		float k = n.x * n.y * a;
		t = float3(1.0 + signZ * n.x * n.x * a, signZ * k, -signZ * n.x);
		b = float3(k, signZ + n.y * n.y * a, -n.y);
	}

	// Heitz 2018 (JCGT), "Sampling the GGX Distribution of Visible Normals" (Listing 1)
	// with Stachowiak 2015 / UE 5.6 tail truncation bias to suppress extreme grazing variance.
	float3 SampleGGXVNDF(float3 viewDirVS, float3 normalVS, float roughness, float2 u, float bias)
	{
		// Mirror-smooth surfaces skip stochastic perturbation for zero-noise crisp reflections.
		if (roughness < 0.06)
			return reflect(-viewDirVS, normalVS);

		float alpha = max(roughness * roughness, 0.002);
		float3 T, B;
		BuildOrthonormalBasis(normalVS, T, B);

		// Transform outgoing view direction into tangent space (Z = normal).
		float3 Vlocal = float3(dot(viewDirVS, T), dot(viewDirVS, B), max(dot(viewDirVS, normalVS), 1e-4));
		float3 Vh = normalize(float3(alpha * Vlocal.x, alpha * Vlocal.y, Vlocal.z));

		float lensq = Vh.x * Vh.x + Vh.y * Vh.y;
		float3 T1 = lensq > 1e-7 ? float3(-Vh.y, Vh.x, 0.0) * rsqrt(lensq) : float3(1.0, 0.0, 0.0);
		float3 T2 = cross(Vh, T1);

		// Tail truncation (Stachowiak 2015 / UE 5.6 SSRTReflections.usf): clamp top fraction of lobe energy.
		float u1 = saturate(u.x);
		float u2 = saturate(u.y) * (1.0 - saturate(bias));
		float r = sqrt(u2);
		float phi = 2.0 * kPi * u1;
		float t1 = r * cos(phi);
		float t2 = r * sin(phi);
		float s = 0.5 * (1.0 + Vh.z);
		t2 = (1.0 - s) * sqrt(max(1.0 - t1 * t1, 0.0)) + s * t2;

		float3 Nh = t1 * T1 + t2 * T2 + sqrt(max(0.0, 1.0 - t1 * t1 - t2 * t2)) * Vh;
		float3 Hlocal = normalize(float3(alpha * Nh.x, alpha * Nh.y, max(0.0, Nh.z)));
		float3 Hvs = normalize(Hlocal.x * T + Hlocal.y * B + Hlocal.z * normalVS);

		float3 Rvs = reflect(-viewDirVS, Hvs);
		if (dot(Rvs, normalVS) <= 0.01)
			Rvs = reflect(-viewDirVS, normalVS);
		return normalize(Rvs);
	}

	// Unified conservative Min-Depth Hi-Z hierarchical raymarch (FidelityFX SSSR / Uludag 2014).
	// Eliminates vanilla pitch pops (smooth angle fade + exact near-plane clip), checkerboard flicker
	// (power-of-two exact conservative min-depth mip traversal down to mip 0), thin-foreground black holes
	// (perspective-proportional linear thickness + pass-through), and 16:9 corner/Y-axis cutoffs (UE 5.6 vignette).
	// fadeTravel: fades hits in the last quarter of the ray's way across the screen. A ray that runs away from the camera
	// covers most of that way within a few times its own distance, so callers without a denoiser keep those hits.
	RayHit TraceHiZRay(
		Texture2D<float> hizDepth,
		float3 originVS,
		float3 normalVS,
		float3 rayDirVS,
		float roughness,
		float jitter,
		bool isWater,
		bool fadeTravel = true,
		uint maxStepsOverride = 0u,
		int startMip = 0)
	{
		RayHit hit;
		hit.found = false;
		hit.hitUV = 0.0;
		hit.hitDepth = 1.0;
		hit.hitDistMeters = 0.0;
		hit.screenTravelPx = 0.0;
		hit.confidence = 0.0;

		// Smooth camera-facing reflection fade replaces vanilla ISSSLRPrepass's hard binary cutoff (root cause R1).
		// Estimate interval [-0.15, 0.25]: smooth handoff to DynamicCubemaps when looking steeply down or up.
		float angleWeight = smoothstep(-0.15, 0.25, rayDirVS.z);
		if (angleWeight <= 1e-4)
			return hit;

		float roughnessFade = isWater ? 1.0 : (1.0 - smoothstep(RayParams.y * 0.70, RayParams.y, roughness));
		if (roughnessFade <= 1e-4)
			return hit;

		float nearZ = max(SharedData::CameraData.y, 1.0);
		float farZ = max(SharedData::CameraData.x, nearZ + 1.0);
		float maxRayDist = min(farZ * 0.5, max(originVS.z * 12.0, 12000.0));

		// Exact view-space near-plane clipping prevents clip.w <= 0 180-degree direction flips & division explosions.
		float zClipNear = nearZ * 1.05;
		if (rayDirVS.z < -1e-5) {
			float tNear = (zClipNear - originVS.z) / rayDirVS.z;
			if (tNear <= 1e-3)
				return hit;
			maxRayDist = min(maxRayDist, tNear);
		}
		if (rayDirVS.z > 1e-5) {
			float tFar = (farZ * 0.995 - originVS.z) / rayDirVS.z;
			maxRayDist = min(maxRayDist, max(tFar, 0.0));
		}

		// Surface normal bias avoids self-intersection on curved/sloped geometry.
		float biasUnits = max(originVS.z * 0.0025, 0.35);
		float3 startVS = originVS + normalVS * biasUnits;
		float3 endVS = startVS + rayDirVS * maxRayDist;

		float4 startClip = mul(FrameBuffer::CameraProj, float4(startVS, 1.0));
		float4 endClip = mul(FrameBuffer::CameraProj, float4(endVS, 1.0));
		if (startClip.w <= 1e-5 || endClip.w <= 1e-5)
			return hit;

		float3 startNDC = startClip.xyz / startClip.w;
		float3 endNDC = endClip.xyz / endClip.w;
		float3 startSS = float3(startNDC.xy * float2(0.5, -0.5) + 0.5, startNDC.z);
		float3 endSS = float3(endNDC.xy * float2(0.5, -0.5) + 0.5, endNDC.z);

		float3 rayOrigin = float3(startSS.xy * RenderDim.xy, startSS.z);
		float3 rayEnd = float3(endSS.xy * RenderDim.xy, endSS.z);
		float3 rayDelta = rayEnd - rayOrigin;

		float screenLenPx = length(rayDelta.xy);
		if (screenLenPx < 0.5)
			return hit;

		// Clip ray parameter [0, tMax] strictly inside the active render viewport & valid depth range.
		float tMax = 1.0;
		if (rayDelta.x > 1e-5)
			tMax = min(tMax, (RenderDim.x - 1e-3 - rayOrigin.x) / rayDelta.x);
		else if (rayDelta.x < -1e-5)
			tMax = min(tMax, (1e-3 - rayOrigin.x) / rayDelta.x);

		if (rayDelta.y > 1e-5)
			tMax = min(tMax, (RenderDim.y - 1e-3 - rayOrigin.y) / rayDelta.y);
		else if (rayDelta.y < -1e-5)
			tMax = min(tMax, (1e-3 - rayOrigin.y) / rayDelta.y);

		if (rayDelta.z > 1e-7)
			tMax = min(tMax, (kSkyDepth - rayOrigin.z) / rayDelta.z);
		else if (rayDelta.z < -1e-7)
			tMax = min(tMax, (1e-6 - rayOrigin.z) / rayDelta.z);

		if (tMax <= 0.0)
			return hit;

		float tPixel = rcp(max(screenLenPx, 1.0));
		float t = min((1.25 + jitter * 0.75) * tPixel, tMax);

		bool hasDx = abs(rayDelta.x) > 1e-6;
		bool hasDy = abs(rayDelta.y) > 1e-6;
		float2 invDir = float2(
			hasDx ? rcp(rayDelta.x) : 0.0,
			hasDy ? rcp(rayDelta.y) : 0.0);
		float2 stepSign = float2(rayDelta.x >= 0.0 ? 1.0 : 0.0, rayDelta.y >= 0.0 ? 1.0 : 0.0);
		float2 boundaryPush = float2(rayDelta.x >= 0.0 ? 1e-3 : -1e-3, rayDelta.y >= 0.0 ? 1e-3 : -1e-3);

		// Resolution-proportional pass-through stride keeps 1440p/4K foreground crossing (3rd-person player,
		// curbs, grass tufts, shoreline rocks) within the same step budget as 1080p.
		// Scale 4K water ray budget with resScale so crossing foreground ship/wave occluders never exhausts steps!
		float resScale = max(RenderDim.y / 1080.0, 1.0);
		uint maxSteps = maxStepsOverride > 0u ? maxStepsOverride : (isWater ? max((uint)(RayParams.x * 2.0 * resScale), 160u) : max((uint)RayParams.x, 64u));
		int maxMip = (int)HiZInfo.z;
		int mip = clamp(startMip, 0, maxMip);
		uint clearStreak = 0u;
		uint passThruRun = 0u;
		float tPrev = t;

		[loop] for (uint iter = 0u; iter < maxSteps; ++iter)
		{
			if (t >= tMax)
				break;

			float3 cur = rayOrigin + rayDelta * t;
			if (any(cur.xy < 0.0) || any(cur.xy >= RenderDim.xy) || cur.z <= 0.0 || cur.z >= kSkyDepth)
				break;

			float cellSize = exp2((float)mip);
			uint2 cell = uint2(cur.xy) >> (uint)mip;
			float cellMinZ = hizDepth.Load(int3(cell, mip));

			float2 nextPlane = (float2(cell) + stepSign) * cellSize + boundaryPush;
			float2 tEdge = float2(
				hasDx ? (nextPlane.x - rayOrigin.x) * invDir.x : 1e12,
				hasDy ? (nextPlane.y - rayOrigin.y) * invDir.y : 1e12);
			float tCellExit = max(min(tEdge.x, tEdge.y), t + tPixel * 0.25);
			float tNext = min(tCellExit, tMax);
			float zExit = rayOrigin.z + rayDelta.z * tNext;

			// Standard forward Z (0 = near, 1 = far): ray is strictly in front of every surface in the cell iff max(cur.z, zExit) < cellMinZ.
			float zRayMax = max(cur.z, zExit);
			if (zRayMax < cellMinZ) {
				float2 nextXY = rayOrigin.xy + rayDelta.xy * tNext;
				uint2 nextCell = uint2(max(nextXY, 0.0)) >> (uint)mip;
				tPrev = t;
				t = tNext;
				passThruRun = 0u;
				clearStreak++;
				// Promote mip only when entering a new parent cell after >=2 clear steps (or immediately from mip 0);
				// eliminates coarse-mip ping-ponging when marching parallel to tall vertical foreground silhouettes.
				if (any((nextCell >> 1u) != (cell >> 1u)) && (mip == 0 || clearStreak >= 2u)) {
					mip = min(mip + 1, maxMip);
					clearStreak = 0u;
				}
				continue;
			}

			if (mip > 0) {
				// Advance ray to the conservative front depth plane if heading into the scene, then refine mip.
				if (cur.z < cellMinZ && rayDelta.z > 1e-7) {
					float tPlane = (cellMinZ - rayOrigin.z) / rayDelta.z;
					t = clamp(tPlane, t, tNext);
				}
				mip -= 1;
				clearStreak = 0u;
				continue;
			}

			// Exact mip 0 pixel intersection test.
			if (cellMinZ >= kSkyDepth) {
				// Sky pixel: do not stop; skip ahead so distant skyline/objects or cubemap fallback stay seamless.
				tPrev = t;
				t = tNext;
				mip = min(mip + 1, maxMip);
				continue;
			}

			float tCross = t;
			if (cur.z < cellMinZ && zExit >= cellMinZ && rayDelta.z > 1e-7)
				tCross = clamp((cellMinZ - rayOrigin.z) / rayDelta.z, t, tNext);

			float3 hitPos = rayOrigin + rayDelta * tCross;
			float dRayM = LinearDepthMeters(hitPos.z);
			float dSceneM = LinearDepthMeters(cellMinZ);
			float deltaM = dRayM - dSceneM;
			// Perspective-proportional thickness (meters): prevents near-field holes & far-field stretching.
			// Water rays keep their signed-off empirical shell (0.14 + 0.038 * d) so rippled water reflections
			// stay completely unchanged regardless of tighter deferred SSR thickness defaults.
			float thicknessM = isWater ? (0.14 + 0.038 * dSceneM) : (RayParams.w + FilterParams.x * dSceneM);

			// 3-step binary refinement after coarse pass-through jumps so entry crossings land on the true front face
			// (enabled for both water and full-budget deferred SSR; skipped on lightweight glass override rays).
			if (maxStepsOverride == 0u && passThruRun > 0u && deltaM > thicknessM * 0.35 && deltaM <= thicknessM * 2.0 && tPrev < tCross) {
				float lo = tPrev;
				float hi = tCross;
				uint2 maxRenderPx = max(uint2(RenderDim.xy), uint2(1u, 1u)) - 1u;
				[unroll] for (uint b = 0u; b < 3u; ++b)
				{
					float mid = 0.5 * (lo + hi);
					float3 mPos = rayOrigin + rayDelta * mid;
					uint2 mPx = clamp(uint2(max(mPos.xy, 0.0)), uint2(0u, 0u), maxRenderPx);
					float mSceneZ = hizDepth.Load(int3(mPx, 0));
					if (mSceneZ < kSkyDepth && mPos.z >= mSceneZ) {
						float mDeltaM = LinearDepthMeters(mPos.z) - LinearDepthMeters(mSceneZ);
						if (mDeltaM >= -0.02 && mDeltaM <= thicknessM) {
							hi = mid;
							tCross = mid;
							hitPos = mPos;
							cellMinZ = mSceneZ;
							dRayM = LinearDepthMeters(mPos.z);
							dSceneM = LinearDepthMeters(mSceneZ);
							deltaM = mDeltaM;
							continue;
						}
					}
					lo = mid;
				}
			}

			if (deltaM >= -0.02 && deltaM <= thicknessM) {
				float2 hitUV = saturate(hitPos.xy * RenderDim.zw);
				float2 edgeDist = min(hitUV, 1.0 - hitUV);
				// UE 5.6 ComputeHitVignetteFromScreenPos rectangular smooth vignette.
				// Use a tighter horizontal margin on water (2.5% = ~96 px at 4K instead of ~307 px) so coastal rocks
				// near screen edges do not prematurely dissolve into blinding sunset sky.
				float edgeFadeX = isWater ? min(max(FilterParams.y, 1e-3), 0.025) : max(FilterParams.y, 1e-3);
				float edgeX = smoothstep(0.0, edgeFadeX, edgeDist.x);
				float edgeY = smoothstep(0.0, max(FilterParams.z, 1e-3), edgeDist.y);
				float3 hitVS = ReconstructViewPos(hitUV, cellMinZ);
				float hitDistUnits = length(hitVS - originVS);
				// Fade by physical 3D ray distance (pitch-invariant) rather than screen-clipped tMax;
				// screen-edge transitions are already handled smoothly by edgeX/edgeY.
				float distFrac = saturate(hitDistUnits / max(maxRayDist, 1.0));
				float travelFade = fadeTravel ? 1.0 - smoothstep(0.75, 1.0, distFrac) : 1.0;
				float thickStart = thicknessM * 0.65;
				float thicknessConfidence = 1.0 - smoothstep(thickStart, thicknessM, max(deltaM, 0.0));
				float conf = angleWeight * roughnessFade * edgeX * edgeY * travelFade * thicknessConfidence;

				if (conf > 1e-4) {
					hit.found = true;
					hit.hitUV = hitUV;
					hit.hitDepth = cellMinZ;
					hit.hitDistMeters = hitDistUnits * CameraDelta.w;
					hit.screenTravelPx = length(hitPos.xy - rayOrigin.xy);
					hit.confidence = conf;
					return hit;
				}
			}

			// Thin foreground pass-through: deltaM > thicknessM means the ray passed behind a foreground occluder
			// (player body/grass/curb/railing/post/rock). Cap water stride tighter (<= 6*resScale px) so ship/rock
			// silhouettes never skip 24 px into coarse 8 px staircase blocks.
			tPrev = t;
			if (deltaM > thicknessM) {
				float maxPassPx = isWater ? (6.0 * resScale) : (12.0 * resScale);
				float stridePx = min(2.0 * resScale * exp2((float)min(passThruRun, 2u)), maxPassPx);
				passThruRun++;
				t = min(max(tNext, t + tPixel * stridePx), tMax);
			} else {
				passThruRun = 0u;
				t = tNext;
			}
			clearStreak = 0u;
		}

		return hit;
	}
}

#endif
