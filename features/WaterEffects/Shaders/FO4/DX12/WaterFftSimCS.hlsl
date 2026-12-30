// SPDX-License-Identifier: GPL-3.0-only
// Phase D3-B: D3D12 AsyncCompute SM6.6 Water FFT Simulation, Assembly, Foam & Mip Downsample.
//   Mode 0: InitSpectrum (writes H0)
//   Mode 1: UpdateSpectrum (H0 -> Spec)
//   Mode 2: Assemble (Spec spatial -> Displacement + Derivatives mip 0)
//   Mode 3: UpdateFoam (Displacement + PrevFoam -> OutFoam mip 0)
//   Mode 4: Downsample2x2 RGBA16F (Param0=srcSrv, Param1=dstUav, Param2=(srcMip<<16)|dstDim)
//   Mode 5: Downsample2x2 RG16F   (Param0=srcSrv, Param1=dstUav, Param2=(srcMip<<16)|dstDim)

#include "WaterFftCommon.hlsli"

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (Mode == 4u) {
		const uint srcMip = Param2 >> 16u;
		const uint dstDim = Param2 & 0xFFFFu;
		if (id.x >= dstDim || id.y >= dstDim)
			return;
		Texture2D<float4> srcTex = ResourceDescriptorHeap[Param0];
		RWTexture2D<float4> dstTex = ResourceDescriptorHeap[Param1];
		const int sx = int(id.x << 1u);
		const int sy = int(id.y << 1u);
		const int mp = int(srcMip);
		float4 sum = srcTex.Load(int3(sx, sy, mp)) +
		             srcTex.Load(int3(sx + 1, sy, mp)) +
		             srcTex.Load(int3(sx, sy + 1, mp)) +
		             srcTex.Load(int3(sx + 1, sy + 1, mp));
		dstTex[id.xy] = sum * 0.25;
		return;
	}

	if (Mode == 5u) {
		const uint srcMip = Param2 >> 16u;
		const uint dstDim = Param2 & 0xFFFFu;
		if (id.x >= dstDim || id.y >= dstDim)
			return;
		Texture2D<float2> srcTex = ResourceDescriptorHeap[Param0];
		RWTexture2D<float2> dstTex = ResourceDescriptorHeap[Param1];
		const int sx = int(id.x << 1u);
		const int sy = int(id.y << 1u);
		const int mp = int(srcMip);
		float2 sum = srcTex.Load(int3(sx, sy, mp)) +
		             srcTex.Load(int3(sx + 1, sy, mp)) +
		             srcTex.Load(int3(sx, sy + 1, mp)) +
		             srcTex.Load(int3(sx + 1, sy + 1, mp));
		dstTex[id.xy] = sum * 0.25;
		return;
	}

	if (id.x >= kWaveN || id.y >= kWaveN || id.z >= kWaveCascades)
		return;

	if (Mode == 0u) {
		const int2 m = int2(
			(id.x < (kWaveN >> 1u)) ? int(id.x) : (int(id.x) - int(kWaveN)),
			(id.y < (kWaveN >> 1u)) ? int(id.y) : (int(id.y) - int(kWaveN)));
		const float2 h0Pos = ComputeH0At(m, id.z);
		const float2 h0Neg = ComputeH0At(-m, id.z);
		RWTexture2DArray<float4> outH0 = ResourceDescriptorHeap[UavIndices.x];
		outH0[id] = float4(h0Pos, h0Neg.x, -h0Neg.y);
		return;
	}

	if (Mode == 1u) {
		RWTexture2DArray<float4> outSpec = ResourceDescriptorHeap[UavIndices.y];
		const int2 m = int2(
			(id.x < (kWaveN >> 1u)) ? int(id.x) : (int(id.x) - int(kWaveN)),
			(id.y < (kWaveN >> 1u)) ? int(id.y) : (int(id.y) - int(kWaveN)));
		if (m.x == 0 && m.y == 0) {
			outSpec[id] = 0.0;
			return;
		}
		const float L = CascadeDomainLength(id.z);
		const float2 kVec = float2(m) * (kTwoPi / L);
		const float k = length(kVec);
		const float invK = rcp(max(k, 1e-6));

		float unusedD;
		const float omegaRaw = DispersionOmega(k, CascadeKMinAndDepth.w, unusedD);
		const float omega = max(floor(omegaRaw / kWaveBaseFreq + 0.5), 1.0) * kWaveBaseFreq;
		const float phase = omega * WindAndTime.w;
		float s, c;
		sincos(phase, s, c);

		Texture2DArray<float4> inH0 = ResourceDescriptorHeap[SrvIndices.x];
		const float4 h0 = inH0.Load(int4(id, 0));
		const float2 h = ComplexMul(h0.xy, float2(c, s)) + ComplexMul(h0.zw, float2(c, -s));
		const float2 ih = float2(-h.y, h.x);
		const float2 Dx = ih * (kVec.x * invK);
		const float2 Dy = ih * (kVec.y * invK);
		const float2 c0 = float2(h.x - Dx.y, h.y + Dx.x);
		outSpec[id] = float4(c0, Dy);
		return;
	}

	if (Mode == 2u) {
		Texture2DArray<float4> inSpatial = ResourceDescriptorHeap[SrvIndices.y];

		const uint mask = kWaveN - 1u;
		const uint xL = (id.x + mask) & mask;
		const uint xR = (id.x + 1u) & mask;
		const uint yD = (id.y + mask) & mask;
		const uint yU = (id.y + 1u) & mask;

		const float3 cC = inSpatial.Load(int4(id, 0)).xyz;
		const float3 cL = inSpatial.Load(int4(xL, id.y, id.z, 0)).xyz;
		const float3 cR = inSpatial.Load(int4(xR, id.y, id.z, 0)).xyz;
		const float3 cD = inSpatial.Load(int4(id.x, yD, id.z, 0)).xyz;
		const float3 cU = inSpatial.Load(int4(id.x, yU, id.z, 0)).xyz;

		const float L = CascadeDomainLength(id.z);
		const float invStep2 = float(kWaveN) / (2.0 * L);
		const float chop = DomainLengthsAndChop.w * ((id.z == 0u) ? 1.0 : 0.45);
		const float chopInvStep2 = chop * invStep2;

		const float dZ_dx = (cR.x - cL.x) * invStep2;
		const float dZ_dy = (cU.x - cD.x) * invStep2;
		const float dDx_dx = (cR.y - cL.y) * chopInvStep2;
		const float dDy_dx = (cR.z - cL.z) * chopInvStep2;
		const float dDx_dy = (cU.y - cD.y) * chopInvStep2;
		const float dDy_dy = (cU.z - cD.z) * chopInvStep2;

		const float jxx = 1.0 + dDx_dx;
		const float jyy = 1.0 + dDy_dy;
		const float jacobian = jxx * jyy - dDx_dy * dDy_dx;

		const float normalStr = clamp(CascadeKMaxAndNormalStrength.w, 0.3, 1.3);
		const float3 nHeight = normalize(float3(-dZ_dx * normalStr, -dZ_dy * normalStr, 1.0));

		const float3 tx = float3(jxx, dDy_dx, dZ_dx);
		const float3 ty = float3(dDx_dy, jyy, dZ_dy);
		float3 nChopRaw = cross(tx, ty);
		const float nChopLen = length(nChopRaw);
		nChopRaw = (nChopLen > 1e-5) ? (nChopRaw / nChopLen) : float3(0.0, 0.0, 1.0);
		float2 nChopXY = nChopRaw.xy * normalStr;
		const float xyLen2 = dot(nChopXY, nChopXY);
		if (xyLen2 > 0.78) {
			nChopXY *= rsqrt(xyLen2) * sqrt(0.78);
		}
		const float3 nChop = float3(nChopXY, sqrt(max(1.0 - dot(nChopXY, nChopXY), 0.05)));

		const float jBlend = saturate(jacobian * 2.0 + 0.5);
		const float3 nFinal = normalize(lerp(nHeight, nChop, jBlend));

		const float invNz = rcp(max(nFinal.z, 0.34));
		const float slopeX = clamp(-nFinal.x * invNz, -1.85, 1.85);
		const float slopeY = clamp(-nFinal.y * invNz, -1.85, 1.85);

		const uint dispUavIdx = (id.z == 0u) ? UavIndices.w : ExtraIndices.x;
		const uint derivUavIdx = (id.z == 0u) ? ExtraIndices.y : ExtraIndices.z;
		RWTexture2D<float4> outDisp = ResourceDescriptorHeap[dispUavIdx];
		RWTexture2D<float4> outDeriv = ResourceDescriptorHeap[derivUavIdx];
		outDisp[id.xy] = float4(cC.y * chop, cC.z * chop, cC.x, jacobian);
		outDeriv[id.xy] = float4(slopeX, slopeY, dDx_dx + dDy_dy, jacobian);
		return;
	}

	// Mode 3: Persistent whitecap foam update on Slice 0 (exact parity with WaterWaveCS.hlsl CS_UpdateFoam)
	if (id.z > 0u)
		return;
	RWTexture2D<float2> outFoam = ResourceDescriptorHeap[FoamIndices.y];

	const bool clearPrev = (ExtraIndices.w & 1u) != 0u;
	Texture2D<float4> inDisp = ResourceDescriptorHeap[SrvIndices.w];
	Texture2D<float2> prevFoamTex = ResourceDescriptorHeap[FoamIndices.x];

	const uint mask = kWaveN - 1u;
	const uint xL2 = (id.x + kWaveN - 2u) & mask;
	const uint xR2 = (id.x + 2u) & mask;
	const uint yD2 = (id.y + kWaveN - 2u) & mask;
	const uint yU2 = (id.y + 2u) & mask;

	const float4 dispC = inDisp.Load(int3(id.xy, 0));
	const float2 dL2 = inDisp.Load(int3(xL2, id.y, 0)).xy;
	const float2 dR2 = inDisp.Load(int3(xR2, id.y, 0)).xy;
	const float2 dD2 = inDisp.Load(int3(id.x, yD2, 0)).xy;
	const float2 dU2 = inDisp.Load(int3(id.x, yU2, 0)).xy;

	const float dt = max(FoamParams.x, 0.0);
	const float seaState = saturate(FoamParams.y);
	const float dtFrames = dt / 0.01667;

	const float foamChopBoost = InterpSeaState4(seaState, 1.10, 1.66, 1.84, 1.98);
	const float invSpan = (float(kWaveN) / (4.0 * CascadeDomainLength(0u))) * foamChopBoost;
	const float dDx_dx = (dR2.x - dL2.x) * invSpan;
	const float dDy_dx = (dR2.y - dL2.y) * invSpan;
	const float dDx_dy = (dU2.x - dD2.x) * invSpan;
	const float dDy_dy = (dU2.y - dD2.y) * invSpan;
	const float jFoam = (1.0 + dDx_dx) * (1.0 + dDy_dy) - dDx_dy * dDy_dx;
	const float waveZ = dispC.z;

	const float prevOpen = clearPrev ? 0.0 : prevFoamTex.Load(int3(id.xy, 0)).x;
	const float openDecayBase = clamp(FoamParams.z, 0.92, 0.985);
	const float openDecay = (dt > 1e-5) ? pow(openDecayBase, dtFrames) : 1.0;

	const float jThreshOpen = InterpSeaState4(seaState, 0.20, 0.37, 0.42, 0.46);
	const float jSpanOpen = lerp(0.58, 0.64, seaState);
	const float crestZOpen = smoothstep(lerp(0.18, 0.04, seaState), lerp(0.40, 0.26, seaState), waveZ);
	const float rawOpen = saturate((jThreshOpen - jFoam) / max(jSpanOpen, 1e-3)) * crestZOpen;
	const float spawnOpen = pow(rawOpen, lerp(1.12, 0.90, seaState));

	const float nextOpen = max(spawnOpen, prevOpen * openDecay);
	outFoam[id.xy] = float2(nextOpen, 0.0);
}
