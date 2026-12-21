// SPDX-License-Identifier: GPL-3.0-only
// Stage R1: World-Space 512x512 60 Hz GPU 2D Interactive Wading Ripple Simulator
// Architecture aligned to FluidFlux (UE 5.7):
//   - M_InteractionSolverRipple  : Integer-texel world-scrolling 2nd-order Verlet wave equation
//                                  (WaveDamping = 0.990) upgraded to O(h^4) 9-point isotropic Laplacian
//                                  (0.20 ortho / 0.05 diag) + 5-tap Catmull-Rom WaterFlowMap advection.
//   - M_InteractionInputSphereRipple : Velocity-driven dipole (bow wave + stern trough), alternating
//                                      wading footstep pulses, water-entry splash rings, and stationary
//                                      in-current actor obstacle wake.
//   - MF_FluxInteractionMask / MF_TextureBorderFalloff : WaterHydroInput shoreline absorption + border sponge.
//   - M_GenerateNormalMap / MF_NormalSobel3 : Exact Sobel 3x3 metric slopes (dH/dx, dH/dy) + wakeFoam resolve.

static const uint kRippleRes = 512u;
static const float kInvRippleRes = 1.0 / 512.0;
static const uint kMaxRippleEmitters = 32u;
static const float kMetersToUnits = 70.0;

cbuffer RippleParams : register(b0)
{
	float4 SimParams;                             // x = texelMeters (24/512), y = substepDt (1/60), z = waveBeta (0.65), w = waveDamping (0.990)
	float4 OriginAndShift;                        // xy = ripple SW world origin (FO4 units), zw = integer texel scroll shift (step 0 only)
	float4 HydroOriginAndFlow;                    // xy = hydro SW world origin (FO4 units), z = hydroInvExtent, w = hasHydro ? riverFlowScale : 0
	float4 ControlParams;                         // x = emitterCount, y = clearState (0/1), z = simTimeSec, w = foamDecayPerStep
	float4 EmitterPosRadius[kMaxRippleEmitters];  // xy = rel world pos (m), z = radius (m), w = submersionWeight [0..1]
	float4 EmitterVelMisc[kMaxRippleEmitters];    // xy = actor velocity (m/s), z = splash impulse (step 0 only), w = stridePhase (rad)
};

Texture2D<float4> gStateIn : register(t0);     // R = H_curr (m), G = H_prev (m), B = wakeFoam [0..1]
Texture2D<float4> gFlowMap : register(t1);     // WaterFlowMap (RG = river velocity m/s, B = turbulence, A = riffleMask)
Texture2D<float4> gHydroInput : register(t2);  // WaterHydroInput (R = signed TESObjectLAND water depth m)
SamplerState gLinearClamp : register(s0);

RWTexture2D<float4> gStateOut : register(u0);

// 5-tap sharpened Catmull-Rom bicubic filter (Jimenez / UE5 TAA style) using hardware bilinear taps:
// preserves crisp ripple crests during sub-texel WaterFlowMap semi-Lagrangian advection without bilinear smearing.
float3 SampleStateCatmullRom5(float2 a_texPos)
{
	const float2 centerPos = floor(a_texPos - 0.5) + 0.5;
	const float2 f = a_texPos - centerPos;
	const float2 f2 = f * f;
	const float2 f3 = f2 * f;

	const float2 w0 = f2 - 0.5 * (f3 + f);
	const float2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
	const float2 w3 = 0.5 * (f3 - f2);
	const float2 w2 = 1.0 - w0 - w1 - w3;

	const float2 w12 = w1 + w2;
	const float2 tc0 = (centerPos - 1.0) * kInvRippleRes;
	const float2 tc12 = (centerPos + w2 / max(w12, 1e-5)) * kInvRippleRes;
	const float2 tc3 = (centerPos + 2.0) * kInvRippleRes;

	const float wA = w12.x * w0.y;
	const float wB = w0.x * w12.y;
	const float wC = w12.x * w12.y;
	const float wD = w3.x * w12.y;
	const float wE = w12.x * w3.y;

	const float3 s =
		gStateIn.SampleLevel(gLinearClamp, float2(tc12.x, tc0.y), 0.0).rgb * wA +
		gStateIn.SampleLevel(gLinearClamp, float2(tc0.x, tc12.y), 0.0).rgb * wB +
		gStateIn.SampleLevel(gLinearClamp, float2(tc12.x, tc12.y), 0.0).rgb * wC +
		gStateIn.SampleLevel(gLinearClamp, float2(tc3.x, tc12.y), 0.0).rgb * wD +
		gStateIn.SampleLevel(gLinearClamp, float2(tc12.x, tc3.y), 0.0).rgb * wE;

	return s / max(wA + wB + wC + wD + wE, 1e-5);
}

// Smooth C1 compactly supported radial kernel on [0, 1] (zero derivative at r=0 and r=1 -> zero ringing).
float SmoothKernel(float a_distSq, float a_radius)
{
	const float invR2 = 1.0 / max(a_radius * a_radius, 1e-5);
	const float q = 1.0 - a_distSq * invR2;
	if (q <= 0.0)
		return 0.0;
	return q * q;
}

[numthreads(8, 8, 1)] void CS_RippleStep(uint3 id : SV_DispatchThreadID) {
	if (id.x >= kRippleRes || id.y >= kRippleRes)
		return;

	if (ControlParams.y > 0.5) {
		gStateOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	const float dx = SimParams.x;
	const float2 texPosM = (float2(id.xy) + 0.5) * dx;
	const float2 worldUnits = OriginAndShift.xy + texPosM * kMetersToUnits;

	// Shoreline dry-bank absorption & downstream river velocity from world-space hydrology (when available).
	float2 flowMps = float2(0.0, 0.0);
	float wetMask = 1.0;
	if (HydroOriginAndFlow.w > 0.001) {
		const float2 huv = (worldUnits - HydroOriginAndFlow.xy) * HydroOriginAndFlow.z;
		if (all(huv >= 0.0) && all(huv <= 1.0)) {
			const float2 clampedHuv = clamp(huv, 0.004, 0.996);
			const float landDepthM = gHydroInput.SampleLevel(gLinearClamp, clampedHuv, 0.0).r;
			// Generous dry-bank apron (-0.25..+0.15 m) keeps ankle-deep wading crisp while softly absorbing shore bounces.
			wetMask = smoothstep(-0.25, 0.15, landDepthM);
			if (wetMask > 0.01) {
				flowMps = gFlowMap.SampleLevel(gLinearClamp, clampedHuv, 0.0).xy * HydroOriginAndFlow.w;
			}
		}
	}

	// Integer-texel world scroll shift + river semi-Lagrangian upstream backtrace.
	const int2 shift = int2(round(OriginAndShift.zw));
	const int2 srcCoord = int2(id.xy) + shift;
	const float2 advectTexels = flowMps * (SimParams.y / max(dx, 1e-5));
	const float2 srcPos = float2(srcCoord) + 0.5 - advectTexels;

	float hCurr = 0.0;
	float hPrev = 0.0;
	float foamPrev = 0.0;
	float foamAvg9 = 0.0;
	float lap = 0.0;

	if (all(srcPos >= 1.5) && all(srcPos <= float(kRippleRes) - 1.5)) {
		if (dot(advectTexels, advectTexels) < 1e-5) {
			// Exact integer-texel path (still water, ocean, interiors): zero interpolation diffusion on H,
			// while wakeFoam gets mild isotropic turbulent diffusion so trails bloom softly instead of forming hard stripes.
			const float4 c = gStateIn.Load(int3(srcCoord, 0));
			hCurr = c.r;
			hPrev = c.g;
			foamPrev = c.b;
			const float4 nW = gStateIn.Load(int3(srcCoord + int2(-1, 0), 0));
			const float4 nE = gStateIn.Load(int3(srcCoord + int2(1, 0), 0));
			const float4 nS = gStateIn.Load(int3(srcCoord + int2(0, -1), 0));
			const float4 nN = gStateIn.Load(int3(srcCoord + int2(0, 1), 0));
			const float4 nSW = gStateIn.Load(int3(srcCoord + int2(-1, -1), 0));
			const float4 nSE = gStateIn.Load(int3(srcCoord + int2(1, -1), 0));
			const float4 nNW = gStateIn.Load(int3(srcCoord + int2(-1, 1), 0));
			const float4 nNE = gStateIn.Load(int3(srcCoord + int2(1, 1), 0));
			const float orthoH = nW.r + nE.r + nS.r + nN.r;
			const float diagH = nSW.r + nSE.r + nNW.r + nNE.r;
			// O(h^4) 9-point isotropic Laplacian (Patra & Karttunen: w_ortho = 4 * w_diag -> 0.20 / 0.05).
			lap = (0.20 * orthoH + 0.05 * diagH) - hCurr;
			foamAvg9 = 0.20 * (nW.b + nE.b + nS.b + nN.b) + 0.05 * (nSW.b + nSE.b + nNW.b + nNE.b);
		} else {
			// Flowing river path: Catmull-Rom transport preserves wave energy while centered bilinear Laplacian stays unbiased.
			const float2 srcUv = srcPos * kInvRippleRes;
			const float3 advCR = SampleStateCatmullRom5(srcPos);
			hCurr = advCR.r;
			hPrev = advCR.g;
			foamPrev = saturate(advCR.b);

			const float4 sC = gStateIn.SampleLevel(gLinearClamp, srcUv, 0.0);
			const float4 nW = gStateIn.SampleLevel(gLinearClamp, srcUv + float2(-kInvRippleRes, 0.0), 0.0);
			const float4 nE = gStateIn.SampleLevel(gLinearClamp, srcUv + float2(kInvRippleRes, 0.0), 0.0);
			const float4 nS = gStateIn.SampleLevel(gLinearClamp, srcUv + float2(0.0, -kInvRippleRes), 0.0);
			const float4 nN = gStateIn.SampleLevel(gLinearClamp, srcUv + float2(0.0, kInvRippleRes), 0.0);
			const float4 nSW = gStateIn.SampleLevel(gLinearClamp, srcUv + float2(-kInvRippleRes, -kInvRippleRes), 0.0);
			const float4 nSE = gStateIn.SampleLevel(gLinearClamp, srcUv + float2(kInvRippleRes, -kInvRippleRes), 0.0);
			const float4 nNW = gStateIn.SampleLevel(gLinearClamp, srcUv + float2(-kInvRippleRes, kInvRippleRes), 0.0);
			const float4 nNE = gStateIn.SampleLevel(gLinearClamp, srcUv + float2(kInvRippleRes, kInvRippleRes), 0.0);
			const float orthoH = nW.r + nE.r + nS.r + nN.r;
			const float diagH = nSW.r + nSE.r + nNW.r + nNE.r;
			lap = (0.20 * orthoH + 0.05 * diagH) - sC.r;
			foamAvg9 = 0.20 * (nW.b + nE.b + nS.b + nN.b) + 0.05 * (nSW.b + nSE.b + nNW.b + nNE.b);
		}
	}

	// FluidFlux MF_TextureBorderFalloff sponge boundary (1.44 m outer apron) + shoreline damping.
	const float2 uv = (float2(id.xy) + 0.5) * kInvRippleRes;
	const float edgeDist = min(min(uv.x, 1.0 - uv.x), min(uv.y, 1.0 - uv.y));
	const float borderSponge = smoothstep(0.0, 0.06, edgeDist);
	const float localDamp = lerp(0.72, SimParams.w, wetMask) * lerp(0.76, 1.0, borderSponge);

	float hNext = (2.0 * hCurr - hPrev + SimParams.z * lap) * localDamp;
	// Isotropic turbulent wake diffusion (0.16/substep) spreads & softens aerated bubbles organically.
	float foamNext = lerp(foamPrev, foamAvg9, 0.16) * ControlParams.w * wetMask * borderSponge;

	// Inject up to 32 wading/swimming actors (velocity-driven dipole + alternating footsteps + splash + current wake).
	const uint emitterCount = min(uint(ControlParams.x + 0.5), kMaxRippleEmitters);
	if (wetMask > 0.05 && emitterCount > 0u) {
		[loop] for (uint i = 0u; i < emitterCount; ++i)
		{
			const float4 pr = EmitterPosRadius[i];
			const float submersionW = pr.w;
			if (submersionW <= 1e-3)
				continue;

			const float r = max(pr.z, 0.14);
			const float2 delta = texPosM - pr.xy;
			const float maxInfluence = r * 2.5;
			if (dot(delta, delta) > maxInfluence * maxInfluence)
				continue;

			const float4 vm = EmitterVelMisc[i];
			const float2 actorVel = vm.xy;
			const float splash = vm.z;
			const float stridePhase = vm.w;

			// Relative velocity of actor through local river water drives both moving bow/V-wake and standing-in-current wake.
			const float2 relVel = actorVel - flowMps;
			const float relSpeed = length(relVel);
			const float actorSpeed = length(actorVel);

			if (relSpeed > 0.14) {
				const float2 dir = relVel / relSpeed;
				const float2 right = float2(-dir.y, dir.x);
				const float speedAmp = smoothstep(0.14, 4.2, relSpeed);
				const bool isStandingInCurrent = (actorSpeed < 0.15);

				// Forward bow crest (+) and deeper trailing stern trough (-) -> crisp Kelvin V-wake, bow wave,
				// and physical parting channel that visibly splits & pushes river foam apart when running through rapids.
				const float2 dBow = delta - dir * (r * 0.52);
				const float2 dStern = delta + dir * (r * 0.58);
				const float kBow = SmoothKernel(dot(dBow, dBow), r * 0.84);
				const float kStern = SmoothKernel(dot(dStern, dStern), r * 0.96);

				float dipoleAmp = 0.0092 * submersionW * speedAmp;
				if (isStandingInCurrent) {
					// Restrained stationary-obstacle wake with subtle Karman/Strouhal alternating downstream shedding.
					dipoleAmp *= 0.45;
					const float vortexSgn = sin(ControlParams.z * 3.8 + stridePhase);
					const float2 dVortex = delta + dir * (r * 0.95) - right * (r * 0.45 * vortexSgn);
					hNext -= SmoothKernel(dot(dVortex, dVortex), r * 0.68) * (0.0028 * submersionW * speedAmp);
				} else if (actorSpeed > 0.45) {
					// Active wading/running: alternating left/right Karman vortex eddies + deeper stern trough
					// generate outward radiating slopes (dH/dx, dH/dy) that physically swirl & part river foam behind the legs.
					const float runDrive = smoothstep(0.45, 2.8, actorSpeed);
					const float vortexSgn = sin(stridePhase * 1.0 + ControlParams.z * 4.5);
					const float2 dVortexL = delta + dir * (r * 1.15) + right * (r * 0.62);
					const float2 dVortexR = delta + dir * (r * 1.15) - right * (r * 0.62);
					const float kVL = SmoothKernel(dot(dVortexL, dVortexL), r * 0.78);
					const float kVR = SmoothKernel(dot(dVortexR, dVortexR), r * 0.78);
					hNext += (kVL * vortexSgn - kVR * vortexSgn) * (0.0052 * submersionW * runDrive);
					hNext -= kStern * (0.0042 * submersionW * runDrive);
				}
				hNext += (kBow - 0.85 * kStern) * dipoleAmp;

				// Alternating left/right wading footstep impulses when actively walking/jogging in water.
				float footPulse = 0.0;
				float footSide = 1.0;
				if (actorSpeed > 0.25) {
					const float s = sin(stridePhase);
					footPulse = pow(abs(s), 3.0);
					footSide = (s >= 0.0) ? 1.0 : -1.0;
					const float2 dFoot = delta - right * (r * 0.48 * footSide);
					const float kFoot = SmoothKernel(dot(dFoot, dFoot), r * 0.62);
					hNext -= kFoot * (0.0062 * submersionW * smoothstep(0.25, 2.5, actorSpeed) * footPulse);
				}

				// High-energy wading/sprinting (relSpeed > 0.75 m/s) churns organic footstep-pulsed frothy wake puffs
				// (eliminating continuous ruler-straight spray rails while leaving a visibly parted center lane behind legs).
				const float wakeEnergy = smoothstep(0.75, 3.6, relSpeed) * 0.044 * submersionW;
				if (wakeEnergy > 1e-4) {
					const float2 wpM = worldUnits * (1.0 / kMetersToUnits);
					const float cellA = 0.5 + 0.5 * sin(wpM.x * 11.3 + wpM.y * 5.7 + ControlParams.z * 3.1) *
					                              cos(wpM.y * 10.7 - wpM.x * 6.1 - ControlParams.z * 2.3);
					const float cellB = 0.5 + 0.5 * sin(wpM.x * 19.1 - wpM.y * 14.3 - ControlParams.z * 4.2) *
					                              cos(wpM.y * 17.9 + wpM.x * 12.7 + ControlParams.z * 2.9);
					const float organicBurst = saturate(cellA * 0.65 + cellB * 0.65);
					const float2 dFootSplash = delta + dir * (r * 0.65) - right * (r * 0.60 * footSide);
					const float kFootBurst = SmoothKernel(dot(dFootSplash, dFootSplash), r * 0.92) * (0.25 + 0.95 * footPulse);
					foamNext += (kBow * 0.36 + kFootBurst * 0.85) * wakeEnergy * (organicBurst * organicBurst);
				}
			}

			// True 360-degree world-space waterline foam collar tightly hugging the wading actor's legs on the open
			// water surface (matching natural shoreline lapping rather than screen-space silhouette masking or a wide
			// misty halo), organically broken up and advected/diffused downstream by WaterFlowMap.
			{
				const float dist = length(delta);
				const float rCollar = r * 0.68;
				const float wCollar = max(r * 0.36, 0.080);
				const float ringU = (dist - rCollar) / wCollar;
				if (abs(ringU) < 1.0) {
					const float ringEnv = 1.0 - ringU * ringU;
					const float kCollar = ringEnv * ringEnv;
					const float2 wpM = worldUnits * (1.0 / kMetersToUnits);
					const float angle = atan2(delta.y, delta.x);
					const float angWave = 0.5 + 0.5 * sin(angle * 5.0 + ControlParams.z * 2.4 + wpM.x * 4.5) *
					                                cos(angle * 3.0 - ControlParams.z * 1.7 + wpM.y * 4.1);
					const float fineBreakup = 0.5 + 0.5 * sin(wpM.x * 13.5 + wpM.y * 8.2 + ControlParams.z * 2.1) *
					                                    cos(wpM.y * 12.1 - wpM.x * 7.6 - ControlParams.z * 1.6);
					const float organic = 0.34 + 0.66 * saturate(angWave * 0.60 + fineBreakup * 0.65);
					const float collarActivity = lerp(0.55, 1.15, smoothstep(0.08, 1.35, relSpeed));
					foamNext += kCollar * (0.114 * submersionW * collarActivity * organic);
				}
			}

			// One-shot water-entry jump/drop splash ring (center depression + outer raised collar + soft froth burst).
			if (splash > 0.01) {
				const float d2 = dot(delta, delta);
				const float kCore = SmoothKernel(d2, r * 0.95);
				const float kRing = SmoothKernel(d2, r * 1.65) - kCore * 0.65;
				hNext += (-0.048 * kCore + 0.024 * max(kRing, 0.0)) * splash;
				foamNext += SmoothKernel(d2, r * 1.50) * (0.36 * splash);
			}
		}
	}

	hNext = clamp(hNext, -0.35, 0.35);
	foamNext = saturate(foamNext);
	gStateOut[id.xy] = float4(hNext, hCurr, foamNext, 0.0);
}

	// -----------------------------------------------------------------------------
	// Resolve Pass (once per frame): Sobel 3x3 exact metric slopes + smoothed wakeFoam
	// Output WaterInteractionMap (t116): R = dH/dx, G = dH/dy, B = H (m), A = wakeFoam [0..1]
	// -----------------------------------------------------------------------------
	[numthreads(8, 8, 1)] void CS_RippleResolve(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= kRippleRes || id.y >= kRippleRes)
		return;

	const int2 c = int2(id.xy);
	const int maxC = int(kRippleRes) - 1;
	const float inv8Dx = 1.0 / max(8.0 * SimParams.x, 1e-5);

	// World-space axis convention (shared 1:1 with WaterHydroCS): +x = East (+worldX), +y = North (+worldY).
	const float4 sNW = gStateIn.Load(int3(clamp(c + int2(-1, 1), 0, maxC), 0));
	const float4 sN = gStateIn.Load(int3(clamp(c + int2(0, 1), 0, maxC), 0));
	const float4 sNE = gStateIn.Load(int3(clamp(c + int2(1, 1), 0, maxC), 0));
	const float4 sW = gStateIn.Load(int3(clamp(c + int2(-1, 0), 0, maxC), 0));
	const float4 sC = gStateIn.Load(int3(c, 0));
	const float4 sE = gStateIn.Load(int3(clamp(c + int2(1, 0), 0, maxC), 0));
	const float4 sSW = gStateIn.Load(int3(clamp(c + int2(-1, -1), 0, maxC), 0));
	const float4 sS = gStateIn.Load(int3(clamp(c + int2(0, -1), 0, maxC), 0));
	const float4 sSE = gStateIn.Load(int3(clamp(c + int2(1, -1), 0, maxC), 0));

	const float dHdx = ((sNE.r + 2.0 * sE.r + sSE.r) - (sNW.r + 2.0 * sW.r + sSW.r)) * inv8Dx;
	const float dHdy = ((sNW.r + 2.0 * sN.r + sNE.r) - (sSW.r + 2.0 * sS.r + sSE.r)) * inv8Dx;

	// 3x3 Gaussian pre-filter on wakeFoam prevents single-texel stairstepping in near-field wading froth.
	const float foamSmooth =
		(4.0 * sC.b + 2.0 * (sN.b + sS.b + sE.b + sW.b) + (sNW.b + sNE.b + sSW.b + sSE.b)) * (1.0 / 16.0);

	// Clamp to physical Stokes non-breaking gravity-wave steepness (~33 deg, tan = 0.65) so fast sprinting
	// produces crisp sparkling ripples rather than unreal 68-degree glossy sky-mirror domes.
	gStateOut[id.xy] = float4(
		clamp(dHdx, -0.65, 0.65),
		clamp(dHdy, -0.65, 0.65),
		sC.r,
		saturate(foamSmooth));
}
