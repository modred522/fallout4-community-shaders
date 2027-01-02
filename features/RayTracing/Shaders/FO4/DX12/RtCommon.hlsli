// SPDX-License-Identifier: GPL-3.0-only
// Phase D2 SM6.6 Bindless DXR 1.1 shared helpers, FO4 G-Buffer decoding,
// single-RayQuery inline traversal, local-light shading, and surface-anchored spatial hash cache.

#ifndef FO4_DX12_RT_COMMON_HLSLI
#define FO4_DX12_RT_COMMON_HLSLI

static const float kPi = 3.14159265359;
static const float kTwoPi = 6.28318530718;
static const float kUnitsPerMeter = 70.0;
static const uint kInvalidDescriptor = 0xFFFFFFFFu;
static const uint kInvalidAlphaSlice = 0xFFFFu;
static const uint kLinearWrapSampler = 3u;
static const uint kLinearClampSampler = 1u;
static const uint kRtMaskNonShadowCaster = 1u << 6;  // Matches RayTracingScene.h kRtMaskNonShadowCaster
static const uint kRtMatTwoSided = 1u << 0;          // Matches RayTracingMaterialTable.h kRtMatTwoSided
static const uint kRtMatFoliage = 1u << 2;           // Matches RayTracingMaterialTable.h kRtMatFoliage

// LightLimitFix LightFlags bits (matches LightData.h)
static const uint kLightFlagShadowCaster = 1u << 3;
static const uint kLightFlagDisabled = 1u << 9;
static const uint kLightFlagInverseSquare = 1u << 10;
static const uint kLightFlagLinear = 1u << 11;
static const uint kLightFlagFO4FakeFill = 1u << 12;
static const uint kLightFlagFO4NoVoxelShadow = 1u << 13;

// Spatial hash radiance cache constants (16-unit near cube, 8 LOD rings, 6 normal faces, 2 tenants)
static const uint kCacheNumSlots = 262144u;  // 2^18 entries -> ~18 MiB total
static const uint kCacheSlotMask = kCacheNumSlots - 1u;
static const uint kCacheProbeSteps = 4u;
static const float kCacheBaseCellUnits = 16.0;   // ~0.23 m near camera (matches FO4 interior walls)
static const float kCacheLevel0Radius = 1024.0;  // ~14.6 m before doubling cell size

// Mirrors RtFrameCB (400 bytes, b1 space0; 256B-aligned upload slot stays 512 bytes).
struct RtFrameCB
{
	float4 ViewToWorld[3];       // rows 0..2: xyz = basis rows, w = local camera pos
	float4 PrevViewProj[4];      // row-major CameraPreviousViewProjUnjittered (camera-relative world -> prev clip)
	float4 PosAdjust;            // xyz = FO4 PosAdjust
	float4 PrevPosAdjust;        // xyz = previous frame PosAdjust
	float4 ProjMulAdd;           // xy = projMul, zw = projAdd
	float4 DepthParams;          // x = farZ, y = nearZ, z = farZ - nearZ, w = farZ * nearZ
	float4 SunDirAndTanRadius;   // xyz = unit dir toward sun/moon, w = tan(angularHalfAngle)
	float4 SunColorAndMaxDist;   // rgb = linear DirLightColor (already pi-scaled), w = sunShadowMaxDistUnits
	float4 SkyZenithAndInInt;    // rgb = upper sky linear color, w = inInterior (0/1)
	float4 SkyHorizonAndGiDist;  // rgb = horizon linear color, w = giMaxDistUnits
	float4 Dalc[3];              // FO4 DirectionalAmbient[3] rows
	uint4 RenderAndPrevDims;     // xy = renderW/H, zw = prevRenderW/H
	uint4 FrameAndCounts;        // x = frameIdx, y = lightCount, z = rayInstanceMask, w = flags
	uint4 SceneSrvs;             // x = instanceMetaSrv, y = materialSrv, z = alphaAtlasSrv, w = canonDepthSrv
	uint4 GBufferSrvs;           // x = albedoSrv, y = normalSrv, z = envSrv, w = motionSrv
	uint4 ExtraSrvs;             // x = matAmbientSrv, y = worldLightsSrv, z = worldConesSrv, w = prevCanonDepthSrv
	uint4 ExtraSrvs2;            // x = skyIblSrv, y = prevSceneColorSrv, z = prevSceneColorW, w = prevSceneColorH
	float4 CloudTransmittance;   // x = directBeamTrans [0..1], y = skyTrans, z = deckShare, w = cloudShadowStrength
};

uint GetPrimaryInstanceMask(RtFrameCB cam)
{
	return (cam.FrameAndCounts.z != 0u) ? cam.FrameAndCounts.z : 0xFFu;
}

uint GetShadowInstanceMask(RtFrameCB cam)
{
	return GetPrimaryInstanceMask(cam) & ~kRtMaskNonShadowCaster;
}

bool HasActiveSun(RtFrameCB cam)
{
	bool inInt = cam.SkyZenithAndInInt.w > 0.5;
	bool intHasSun = (cam.FrameAndCounts.w & 256u) != 0u;
	return (!inInt || intHasSun) && (dot(cam.SunColorAndMaxDist.rgb, float3(1.0, 1.0, 1.0)) > 1e-4);
}

// Unified physical sun/moon beam radiance attenuated by Atmosphere cloud-deck transmittance (DXR 2.0 foundation).
float3 EffectiveSunColor(RtFrameCB cam)
{
	return cam.SunColorAndMaxDist.rgb * saturate(cam.CloudTransmittance.x);
}

bool HasActiveSunBeam(RtFrameCB cam)
{
	return HasActiveSun(cam) && (dot(EffectiveSunColor(cam), float3(1.0, 1.0, 1.0)) > 1e-4);
}

// Mirrors RayTracingScene.h RtInstanceMeta (32 bytes).
struct RtInstanceMeta
{
	uint VertexBase;
	uint IndexBase;  // 0xFFFFFFFF if non-indexed
	uint MaterialId;
	uint FlagsAndKind;  // [0..3]=layerKind, [4]=twoSided, [5]=alphaTest, [6]=indexed, [7]=worldSpaceVerts
	uint PosBufSrv;
	uint AttrBufSrv;
	uint IdxBufSrv;
	uint TriCount;
};

// Mirrors RayTracingMaterialTable.h RtMaterialSummary (64 bytes).
struct RtMaterialSummary
{
	float4 AlbedoRoughness;   // rgb = linear albedo, a = roughness
	float4 EmissiveMetallic;  // rgb = linear emissive, a = metallic
	float4 UvTransform;       // xy = offset, zw = scale
	uint4 FlagsAndSlice;      // x = alphaSlice (0xFFFF=none), y = asuint(alphaRef), z = matFlags, w = shadingModel
};

// Mirrors LightLimitFix LightData (80 bytes).
struct RtWorldLight
{
	float3 Color;
	float Fade;
	float Radius;
	float InvRadius;
	float FadeZone;
	float SizeBias;
	float3 PositionCamRel;
	uint PadPos;
	uint4 RoomFlags;
	uint LightFlags;
	uint ShadowMaskIndex;
	uint LocalShadowIndex;
	uint RtLightId;  // Deterministic non-zero 16-bit ID per RE::BSLight* (LightData::pad1)
};

// Mirrors LightLimitFix ConeData (32 bytes, exact byte-for-byte layout).
struct RtWorldCone
{
	float3 Direction;
	float CosHalfAngle;
	float Exponent;  // 0.0 means omnidirectional point light (no spotlight cone)
	uint3 Pad;
};

// Phase O3-2: Camera-centered 16x16x8 coarse 3D world-light grid cell (32 bytes/cell, 64 KiB total).
// Built on CPU during light sorting (< 0.015 ms); cuts RtRadianceCacheCS interior light scans 20x-60x.
static const uint kLightGridDimX = 16u;
static const uint kLightGridDimY = 16u;
static const uint kLightGridDimZ = 8u;
static const uint kLightGridMaxPerCell = 14u;

struct RtLightGridCell
{
	uint CountAndFlags;  // [0..15] = count (0..14), bit 16 = overflowed (fallback to full list)
	uint PackedIdx[7];   // 14 packed uint16 indices into sorted RtWorldLight[]
};

uint UnpackLightGridIndex(RtLightGridCell cell, uint slot)
{
	uint word = cell.PackedIdx[slot >> 1u];
	return ((slot & 1u) == 0u) ? (word & 0xFFFFu) : (word >> 16u);
}

// Surface-anchored world-space spatial hash radiance cache slot (64 bytes, 2 visibility-anchored tenants per cube+face).
struct RtCacheSlot
{
	uint KeyLo;
	uint KeyHi;
	uint LastUsedFrame;
	uint FlagsAndHist;       // [0..15]=historyCount, [16..23]=openStreak, [24]=closedFlag
	float4 AnchorPosAndPad;  // xyz = absolute world anchor pos, w = asfloat(PackOctNormal16x2(surfaceNormalWS))
	float4 SamplePosAndPad;  // xyz = latest surface pos offered by hit, w = valid (0/1)
	float4 RadianceAndPad;   // rgb = cosine-weighted incoming indirect irradiance, w = variance
};

// Pure GPL-3.0 ReSTIR GI compact 32-byte spatio-temporal reservoir (Ouyang et al. 2021).
// Stored per active GI texel; VRAM Guard L2+ auto-retires these buffers cleanly (0 MiB).
struct RtGiReservoir
{
	float3 SamplePosAbs;        // absolute world-space secondary hit point
	float HitDist;              // primary ray distance in FO4 units (0.0 on sky miss / empty reservoir)
	uint RadRG;                 // f32tof16(rad.r) | (f32tof16(rad.g) << 16)
	uint RadBAndW;              // f32tof16(rad.b) | (f32tof16(W) << 16)
	uint PackedHitNormal;       // PackOctNormal16x2(hitNormalWS) for Jacobian cos_q
	uint PackedSurfNormalAndM;  // [0..15]=PackOctNormal8x2(surfNormalWS), [16..31]=sample count M
};

uint PackOctNormal16x2(float3 n)
{
	float lenSq = dot(n, n);
	n = (lenSq > 1e-10) ? (n * rsqrt(lenSq)) : float3(0.0, 0.0, 1.0);
	float sum = abs(n.x) + abs(n.y) + abs(n.z);
	n = (sum > 1e-6) ? (n / sum) : float3(0.0, 0.0, 1.0);
	if (n.z < 0.0) {
		float2 sgn = float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
		n.xy = (1.0 - abs(n.yx)) * sgn;
	}
	int ix = (int)clamp(round(n.x * 32767.0), -32767.0, 32767.0);
	int iy = (int)clamp(round(n.y * 32767.0), -32767.0, 32767.0);
	return (asuint(ix) & 0xFFFFu) | ((asuint(iy) & 0xFFFFu) << 16u);
}

uint PackOctNormal8x2(float3 n)
{
	float lenSq = dot(n, n);
	n = (lenSq > 1e-10) ? (n * rsqrt(lenSq)) : float3(0.0, 0.0, 1.0);
	float sum = abs(n.x) + abs(n.y) + abs(n.z);
	n = (sum > 1e-6) ? (n / sum) : float3(0.0, 0.0, 1.0);
	if (n.z < 0.0) {
		float2 sgn = float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
		n.xy = (1.0 - abs(n.yx)) * sgn;
	}
	uint ux = (uint)clamp(round((n.x * 0.5 + 0.5) * 255.0), 0.0, 255.0);
	uint uy = (uint)clamp(round((n.y * 0.5 + 0.5) * 255.0), 0.0, 255.0);
	return (ux & 0xFFu) | ((uy & 0xFFu) << 8u);
}

float3 UnpackOctNormal8x2(uint packed16)
{
	float2 e = float2(float(packed16 & 0xFFu), float((packed16 >> 8u) & 0xFFu)) * (2.0 / 255.0) - 1.0;
	float3 n = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
	if (n.z < 0.0) {
		float2 sgn = float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
		n.xy = (1.0 - abs(n.yx)) * sgn;
	}
	float lenSq = dot(n, n);
	return (lenSq > 1e-10) ? (n * rsqrt(lenSq)) : float3(0.0, 0.0, 1.0);
}

RtGiReservoir PackGiReservoir(float3 samplePosAbs, float hitDist, float3 rad, float W, float3 hitNormalWS, float3 surfNormalWS, uint M)
{
	RtGiReservoir r;
	r.SamplePosAbs = samplePosAbs;
	r.HitDist = hitDist;
	float3 c = (any(isnan(rad)) || any(isinf(rad))) ? float3(0.0, 0.0, 0.0) : clamp(rad, 0.0, 32.0);
	float safeW = (isnan(W) || isinf(W)) ? 0.0 : clamp(W, 0.0, 64.0);
	r.RadRG = (f32tof16(c.r) & 0xFFFFu) | ((f32tof16(c.g) & 0xFFFFu) << 16u);
	r.RadBAndW = (f32tof16(c.b) & 0xFFFFu) | ((f32tof16(safeW) & 0xFFFFu) << 16u);
	r.PackedHitNormal = PackOctNormal16x2(hitNormalWS);
	r.PackedSurfNormalAndM = (PackOctNormal8x2(surfNormalWS) & 0xFFFFu) | (min(M, 65535u) << 16u);
	return r;
}

float3 UnpackReservoirRad(RtGiReservoir r)
{
	float3 c = float3(f16tof32(r.RadRG), f16tof32(r.RadRG >> 16u), f16tof32(r.RadBAndW));
	return (any(isnan(c)) || any(isinf(c))) ? float3(0.0, 0.0, 0.0) : clamp(c, 0.0, 32.0);
}

float UnpackReservoirW(RtGiReservoir r)
{
	float w = f16tof32(r.RadBAndW >> 16u);
	return (isnan(w) || isinf(w)) ? 0.0 : clamp(w, 0.0, 64.0);
}

uint UnpackReservoirM(RtGiReservoir r)
{
	return r.PackedSurfNormalAndM >> 16u;
}

// -------------------------------------------------------------------------
// Color-space, Karis Tone Compression, & DLSS Dynamic-Resolution UV Helpers
// -------------------------------------------------------------------------
float Luminance(float3 c)
{
	return dot(max(c, 0.0), float3(0.2126, 0.7152, 0.0722));
}

float3 SanitizeHdr(float3 c)
{
	return (any(isnan(c)) || any(isinf(c))) ? float3(0.0, 0.0, 0.0) : clamp(c, 0.0, 32.0);
}

float3 ApplySoftFireflyClamp(float3 rad, float knee, float ceiling)
{
	float3 c = SanitizeHdr(rad);
	float luma = Luminance(c);
	if (luma > knee) {
		float span = max(ceiling - knee, 1e-3);
		float compressed = knee + span * ((luma - knee) / (luma - knee + span));
		c *= compressed / max(luma, 1e-5);
	}
	return c;
}

// Matches GISurfaceRelightCS.hlsl linear decode for FO4 LightLimitFix local lights.
float3 DecodeWorldLightColor(RtWorldLight light)
{
	float3 c = max(light.Color, 0.0);
	return ((light.LightFlags & kLightFlagLinear) != 0u) ? c : pow(c, 2.2);
}

float3 ToneCompress(float3 hdr)
{
	float l = Luminance(hdr);
	return max(hdr, 0.0) / (1.0 + l);
}

float3 ToneDecompress(float3 comp)
{
	float l = Luminance(comp);
	return max(comp, 0.0) / max(1.0 - l, 0.08);
}

float3 RGBToYCoCg(float3 rgb)
{
	float y = 0.25 * rgb.r + 0.50 * rgb.g + 0.25 * rgb.b;
	float co = 0.50 * rgb.r - 0.50 * rgb.b;
	float cg = -0.25 * rgb.r + 0.50 * rgb.g - 0.25 * rgb.b;
	return float3(y, co, cg);
}

float3 YCoCgToRGB(float3 ycocg)
{
	float y = ycocg.x;
	float co = ycocg.y;
	float cg = ycocg.z;
	return float3(y + co - cg, y + cg, y - co - cg);
}

// Maps normalized previous-frame render UV [0..1] into allocated RT trace texture UV with ZERO half-res drift!
// Half-res RT texel h traces full-res pixel (h * scale) whose center sits at (h * scale + 0.5) / renderDim.
// Inverting prevFullPx = prevUV * prevRenderDim - 0.5 -> halfPx = prevFullPx / scale + 0.5 guarantees exact
// (h + 0.5) texel-center alignment on static cameras (mv == 0 -> 0.0000 px drift!).
float2 PrevRenderUVToTexUV(float2 prevUV, uint2 prevRenderDim, uint scale, uint2 texAllocDim)
{
	float s = float(max(scale, 1u));
	float2 prevActive = max(ceil(float2(prevRenderDim) / s), float2(1.0, 1.0));
	float2 prevFullPx = prevUV * max(float2(prevRenderDim), float2(1.0, 1.0)) - 0.5;
	float2 halfPx = prevFullPx / s + 0.5;
	float2 clampedPx = clamp(halfPx, float2(0.5, 0.5), prevActive - 0.5);
	return clampedPx / max(float2(texAllocDim), float2(1.0, 1.0));
}

int2 PrevRenderUVToTexCoord(float2 prevUV, uint2 prevRenderDim, uint scale, uint2 texAllocDim)
{
	float s = float(max(scale, 1u));
	int2 prevActive = max(int2(ceil(float2(prevRenderDim) / s)), int2(1, 1));
	int2 maxValid = min(prevActive, int2(texAllocDim)) - 1;
	float2 prevFullPx = prevUV * max(float2(prevRenderDim), float2(1.0, 1.0)) - 0.5;
	int2 coord = int2(round(prevFullPx / s));
	return clamp(coord, int2(0, 0), max(maxValid, int2(0, 0)));
}

// Maps normalized previous-frame render UV [0..1] into the 2x2 box-downsampled PrevSceneColor texture
// using its exact active dimensions (ExtraSrvs2.zw) to prevent stale DLSS border leaks.
float2 PrevSceneColorUV(float2 prevUV, uint2 activeDim, uint2 allocDim)
{
	float2 act = max(float2(activeDim), float2(1.0, 1.0));
	float2 px = clamp(prevUV * act, float2(0.5, 0.5), act - 0.5);
	return px / max(float2(allocDim), float2(1.0, 1.0));
}

// -------------------------------------------------------------------------
// Deterministic R2 / PCG spatiotemporal low-discrepancy noise
// -------------------------------------------------------------------------
uint PcgHash(uint v)
{
	uint state = v * 747796405u + 2891336453u;
	uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}

uint InitPixelRng(uint2 px, uint frameIdx, uint salt)
{
	return PcgHash(px.x + PcgHash(px.y + PcgHash(frameIdx * 1664525u + salt * 1013904223u)));
}

float NextFloat01(inout uint rng)
{
	rng = PcgHash(rng);
	return float(rng >> 8u) * (1.0 / 16777216.0);
}

float2 VogelDiskSample(uint sampleIdx, uint numSamples, float phiOffset)
{
	float r = sqrt((float(sampleIdx) + 0.5) / max(float(numSamples), 1.0));
	float theta = float(sampleIdx) * 2.399963229728653 + phiOffset;
	float s, c;
	sincos(theta, s, c);
	return float2(c, s) * r;
}

void BuildOrthonormalBasis(float3 n, out float3 t, out float3 b)
{
	// Duff et al. 2017 branchless ONB
	float s = (n.z >= 0.0) ? 1.0 : -1.0;
	float a = -1.0 / (s + n.z);
	float c = n.x * n.y * a;
	t = float3(1.0 + s * n.x * n.x * a, s * c, -s * n.x);
	b = float3(c, s + n.y * n.y * a, -n.y);
}

float3 SampleCosineHemisphere(float3 n, float2 u)
{
	float r = sqrt(saturate(u.x));
	float phi = kTwoPi * u.y;
	float s, c;
	sincos(phi, s, c);
	float3 localDir = float3(r * c, r * s, sqrt(max(0.0, 1.0 - u.x)));
	float3 t, b;
	BuildOrthonormalBasis(n, t, b);
	return normalize(t * localDir.x + b * localDir.y + n * localDir.z);
}

// Heitz 2018 "Sampling the GGX Distribution of Visible Normals"
float3 SampleGgxVndf(float3 V_ws, float3 N_ws, float roughness, float2 u)
{
	float alpha = max(roughness * roughness, 0.002);
	float3 T, B;
	BuildOrthonormalBasis(N_ws, T, B);
	float3 Ve = float3(dot(V_ws, T), dot(V_ws, B), max(dot(V_ws, N_ws), 1e-4));

	float3 Vh = normalize(float3(alpha * Ve.x, alpha * Ve.y, Ve.z));
	float lensq = Vh.x * Vh.x + Vh.y * Vh.y;
	float3 T1 = lensq > 1e-7 ? float3(-Vh.y, Vh.x, 0.0) * rsqrt(lensq) : float3(1.0, 0.0, 0.0);
	float3 T2 = cross(Vh, T1);

	float r = sqrt(saturate(u.x));
	float phi = kTwoPi * u.y;
	float t1 = r * cos(phi);
	float t2 = r * sin(phi);
	float s = 0.5 * (1.0 + Vh.z);
	t2 = (1.0 - s) * sqrt(max(0.0, 1.0 - t1 * t1)) + s * t2;

	float3 Nh = t1 * T1 + t2 * T2 + sqrt(max(0.0, 1.0 - t1 * t1 - t2 * t2)) * Vh;
	float3 Ne = normalize(float3(alpha * Nh.x, alpha * Nh.y, max(1e-5, Nh.z)));
	float3 H_ws = normalize(T * Ne.x + B * Ne.y + N_ws * Ne.z);
	return reflect(-V_ws, H_ws);
}

// -------------------------------------------------------------------------
// FO4 G-Buffer & Camera Reconstruction (fo4-skyrim-shared-pitfalls compliant!)
// -------------------------------------------------------------------------
float HwDepthToViewZ(RtFrameCB cam, float hwDepth)
{
	return cam.DepthParams.w / max(cam.DepthParams.x - hwDepth * cam.DepthParams.z, 1e-4);
}

bool IsValidWorldDepth(float hwDepth)
{
	return hwDepth > 0.01 && hwDepth < 0.99995;
}

float3 ReconstructViewPos(RtFrameCB cam, float2 fullPixelCenter, float hwDepth)
{
	float2 uv = fullPixelCenter / max(float2(cam.RenderAndPrevDims.xy), float2(1.0, 1.0));
	float3 viewRay = float3(uv * cam.ProjMulAdd.xy + cam.ProjMulAdd.zw, 1.0);
	return viewRay * HwDepthToViewZ(cam, hwDepth);
}

float3 ViewPosToAbsWorld(RtFrameCB cam, float3 viewPos)
{
	float3 camRel = float3(
		dot(cam.ViewToWorld[0], float4(viewPos, 1.0)),
		dot(cam.ViewToWorld[1], float4(viewPos, 1.0)),
		dot(cam.ViewToWorld[2], float4(viewPos, 1.0)));
	return camRel + cam.PosAdjust.xyz;
}

float3 ViewDirToWorld(RtFrameCB cam, float3 viewDir)
{
	return normalize(float3(
		dot(cam.ViewToWorld[0].xyz, viewDir),
		dot(cam.ViewToWorld[1].xyz, viewDir),
		dot(cam.ViewToWorld[2].xyz, viewDir)));
}

// Orthonormal inverse of ViewDirToWorld (ViewToWorld[0..2].xyz rows form an orthonormal 3x3 basis).
float3 WorldDirToView(RtFrameCB cam, float3 worldDir)
{
	return normalize(
		cam.ViewToWorld[0].xyz * worldDir.x +
		cam.ViewToWorld[1].xyz * worldDir.y +
		cam.ViewToWorld[2].xyz * worldDir.z);
}

float3 CameraWorldOrigin(RtFrameCB cam)
{
	return float3(
		cam.ViewToWorld[0].w + cam.PosAdjust.x,
		cam.ViewToWorld[1].w + cam.PosAdjust.y,
		cam.ViewToWorld[2].w + cam.PosAdjust.z);
}

// Exact inverse of ViewPosToAbsWorld (ViewToWorld[0..2].xyz rows form an orthonormal 3x3 basis).
float3 AbsWorldToViewPos(RtFrameCB cam, float3 worldPosAbs)
{
	float3 d = worldPosAbs - CameraWorldOrigin(cam);
	return cam.ViewToWorld[0].xyz * d.x +
	       cam.ViewToWorld[1].xyz * d.y +
	       cam.ViewToWorld[2].xyz * d.z;
}

// Exact inverse of ReconstructViewPos: projects view-space position to current-frame normalized UV [0..1].
bool ProjectViewPosToCurrUV(RtFrameCB cam, float3 viewPos, out float2 outUV)
{
	outUV = 0.0;
	if (viewPos.z <= cam.DepthParams.y)
		return false;
	float2 rayXY = viewPos.xy / viewPos.z;
	outUV = (rayXY - cam.ProjMulAdd.zw) / cam.ProjMulAdd.xy;
	return all(outUV >= 0.002) && all(outUV <= 0.998);
}

// Exact FO4 Sphere-Map view normal decode (package/Shaders/FO4/GBuffer.hlsli — NEVER Skyrim octahedral!).
float3 DecodeFO4ViewNormal(float2 encoded)
{
	float2 f = encoded * 4.0 - 2.0;
	float l2 = dot(f, f);
	if (l2 > 4.0)
		return float3(0.0, 0.0, -1.0);
	return normalize(float3(f * sqrt(max(1.0 - l2 * 0.25, 0.0)), l2 * 0.5 - 1.0));
}

float3 LoadShadingNormalWS(RtFrameCB cam, int2 fullPx)
{
	if ((cam.FrameAndCounts.w & 2u) == 0u || cam.GBufferSrvs.y == kInvalidDescriptor)
		return float3(0.0, 0.0, 1.0);
	Texture2D<float4> normalTex = ResourceDescriptorHeap[cam.GBufferSrvs.y];
	float3 nVS = DecodeFO4ViewNormal(normalTex.Load(int3(fullPx, 0)).xy);
	return ViewDirToWorld(cam, nVS);
}

// Shared geometric face normal reconstruction from 4-neighbor depths (supports both global texture & LDS tile fast-path).
float3 ReconstructGeoNormalVSFrom4(
	RtFrameCB cam,
	int2 fullPx,
	float centerDepth,
	float3 centerViewPos,
	float3 shadingNormalVS,
	float dL,
	float dR,
	float dU,
	float dD)
{
	int2 maxPx = max(int2(cam.RenderAndPrevDims.xy) - 1, int2(0, 0));
	int2 pxL = int2(max(fullPx.x - 1, 0), fullPx.y);
	int2 pxR = int2(min(fullPx.x + 1, maxPx.x), fullPx.y);
	int2 pxU = int2(fullPx.x, max(fullPx.y - 1, 0));
	int2 pxD = int2(fullPx.x, min(fullPx.y + 1, maxPx.y));

	bool vL = (fullPx.x > 0) && IsValidWorldDepth(dL);
	bool vR = (fullPx.x < maxPx.x) && IsValidWorldDepth(dR);
	bool vU = (fullPx.y > 0) && IsValidWorldDepth(dU);
	bool vD = (fullPx.y < maxPx.y) && IsValidWorldDepth(dD);

	if ((vL || vR) && (vU || vD)) {
		bool useR = vR && (!vL || abs(dR - centerDepth) <= abs(centerDepth - dL));
		bool useD = vD && (!vU || abs(dD - centerDepth) <= abs(centerDepth - dU));
		float3 pX = ReconstructViewPos(cam, float2(useR ? pxR : pxL) + 0.5, useR ? dR : dL);
		float3 pY = ReconstructViewPos(cam, float2(useD ? pxD : pxU) + 0.5, useD ? dD : dU);
		float3 dPdx = useR ? (pX - centerViewPos) : (centerViewPos - pX);
		float3 dPdy = useD ? (pY - centerViewPos) : (centerViewPos - pY);
		float maxStep = max(28.0, abs(centerViewPos.z) * 0.06);
		float maxStepSq = maxStep * maxStep;
		if (dot(dPdx, dPdx) < maxStepSq && dot(dPdy, dPdy) < maxStepSq) {
			float3 geoVS = cross(dPdy, dPdx);
			float lenSq = dot(geoVS, geoVS);
			if (lenSq > 1e-8) {
				geoVS *= rsqrt(lenSq);
				if (dot(geoVS, shadingNormalVS) < 0.0)
					geoVS = -geoVS;
				if (dot(geoVS, shadingNormalVS) > 0.20)
					return geoVS;
			}
		}
	}
	return shadingNormalVS;
}

// Reconstructs smooth geometric face normal in VIEW SPACE from 4-neighbor CanonicalDepth taps (one-sided min-jump).
// Used both for ray-origin biasing and 5x-faster plane-distance A-Trous denoising (1 depth load per neighbor!).
float3 ReconstructGeoNormalVS(RtFrameCB cam, Texture2D<float> depthTex, int2 fullPx, float centerDepth, float3 centerViewPos, float3 shadingNormalVS)
{
	int2 maxPx = max(int2(cam.RenderAndPrevDims.xy) - 1, int2(0, 0));
	float dL = depthTex.Load(int3(max(fullPx.x - 1, 0), fullPx.y, 0));
	float dR = depthTex.Load(int3(min(fullPx.x + 1, maxPx.x), fullPx.y, 0));
	float dU = depthTex.Load(int3(fullPx.x, max(fullPx.y - 1, 0), 0));
	float dD = depthTex.Load(int3(fullPx.x, min(fullPx.y + 1, maxPx.y), 0));
	return ReconstructGeoNormalVSFrom4(cam, fullPx, centerDepth, centerViewPos, shadingNormalVS, dL, dR, dU, dD);
}

float3 LoadShadingNormalVS(RtFrameCB cam, int2 fullPx)
{
	if ((cam.FrameAndCounts.w & 2u) == 0u || cam.GBufferSrvs.y == kInvalidDescriptor)
		return float3(0.0, 0.0, -1.0);
	Texture2D<float4> normalTex = ResourceDescriptorHeap[cam.GBufferSrvs.y];
	return DecodeFO4ViewNormal(normalTex.Load(int3(fullPx, 0)).xy);
}

// Reconstructs smooth geometric face normal in WORLD SPACE from 4-neighbor CanonicalDepth taps (one-sided min-jump).
// Phase P5-D (C-7): Transforms already-loaded shadingNormalWS via orthonormal transpose (0 extra GBufferNormal loads!).
float3 ReconstructGeoNormalWS(RtFrameCB cam, Texture2D<float> depthTex, int2 fullPx, float centerDepth, float3 centerViewPos, float3 shadingNormalWS)
{
	float3 shadingVS = WorldDirToView(cam, shadingNormalWS);
	float3 geoVS = ReconstructGeoNormalVS(cam, depthTex, fullPx, centerDepth, centerViewPos, shadingVS);
	float3 geoWS = ViewDirToWorld(cam, geoVS);
	if (dot(geoWS, shadingNormalWS) < 0.0)
		geoWS = -geoWS;
	return (dot(geoWS, shadingNormalWS) > 0.20) ? geoWS : shadingNormalWS;
}

// Exact 1:1 match with FO4 ScreenSpaceReflections TraceCS.hlsl & WetnessEffects SurfaceWetness.hlsl:
//   - Unified PBR (240..243): mat.x = linear roughness, mat.y = metallic, env.y = clearcoat roughness (241), env.w = WetPuddleMask
//   - Legacy / Wetness water surface: env.y > 253.5/255 && env.x > 0.01 -> waterRough = pow(1 - gloss, 1.5)
//   - Legacy specular/envmap: gloss -> Blinn-Phong GGX roughness; excludes dry foliage (253) & eye (254)!
bool LoadSurfaceReflectionMaterial(RtFrameCB cam, int2 fullPx, out float outRoughness, out float outMetallic, out float outWetPuddle)
{
	outRoughness = 0.85;
	outMetallic = 0.0;
	outWetPuddle = 0.0;
	if ((cam.FrameAndCounts.w & 4u) == 0u || cam.ExtraSrvs.x == kInvalidDescriptor)
		return false;

	Texture2D<float4> matTex = ResourceDescriptorHeap[cam.ExtraSrvs.x];
	float4 mat = matTex.Load(int3(fullPx, 0));
	float4 env = float4(0.0, 0.0, 0.0, 0.0);
	if ((cam.FrameAndCounts.w & 16u) != 0u && cam.GBufferSrvs.z != kInvalidDescriptor) {
		Texture2D<float4> envTex = ResourceDescriptorHeap[cam.GBufferSrvs.z];
		env = envTex.Load(int3(fullPx, 0));
	}

	float cls = mat.w * 255.0;
	bool isUnifiedPbr = (cls >= 239.5 && cls <= 243.5);
	if (isUnifiedPbr) {
		outRoughness = clamp(mat.x, 0.04, 1.0);
		outMetallic = saturate(mat.y);
		// ClearCoat (241): env.y stores coat roughness (e.g., glossy car paint / wet varnish)
		if (abs(cls - 241.0) < 0.5) {
			outRoughness = min(outRoughness, clamp(env.y, 0.04, 1.0));
		}
		outWetPuddle = saturate(env.w);
		if (outWetPuddle > 0.02) {
			outRoughness = lerp(outRoughness, min(outRoughness, 0.05), smoothstep(0.02, 0.45, outWetPuddle));
		}
		return true;
	}

	// Non-PBR legacy materials: match HairSpecularConsumer.hlsli:79, SurfaceWetness.hlsl:12 & TraceCS.hlsl!
	// Hair (1), Pip-Boy screen (4), Skin/Face (5), Foliage (253), and Eye (254) never receive deferred RT reflections.
	bool isHair = abs(cls - 1.0) < 0.5;
	bool isPipBoy = abs(cls - 4.0) < 0.5;
	bool isSkin = abs(cls - 5.0) < 0.5;
	bool isFoliage = abs(cls - 253.0) < 0.5;
	bool isEye = abs(cls - 254.0) < 0.5;
	if (isHair || isPipBoy || isSkin || isFoliage || isEye)
		return false;

	bool isWaterSurface = (env.y > 253.5 / 255.0) && (env.x > 0.01);
	if (isWaterSurface) {
		outRoughness = clamp(pow(saturate(1.0 - mat.x), 1.5), 0.04, 1.0);
		outWetPuddle = saturate(env.x);
		return true;
	}

	bool hasAuthoredEnv = (env.y > 0.5 / 255.0);
	bool hasSSRMask = (env.x > 0.01);
	if (!hasAuthoredEnv && !hasSSRMask)
		return false;

	float exponent = exp2(10.0 * mat.x + 1.0);
	outRoughness = clamp(pow(2.0 / (exponent + 2.0), 0.25), 0.04, 1.0);
	return true;
}

// Physical normal ray-origin offset scaled with view distance in FO4 units (70 units = 1 m):
// stays razor-sharp (5 mm) up close and clears coarse distant .snan LOD triangles cleanly at 300-2000 m.
float3 OffsetRayOrigin(float3 worldPosAbs, float3 geoNormalWS, float viewZ)
{
	float distBias = clamp(viewZ * 0.0028, 0.35, 56.0);
	return worldPosAbs + geoNormalWS * distBias;
}

float ComputeRayTMin(float viewZ)
{
	return clamp(viewZ * 0.0012, 0.5, 24.0);
}

float2 ProjectWorldToPrevUV(RtFrameCB cam, float3 worldPosAbs, out float outPrevDepth)
{
	float3 rel = worldPosAbs - cam.PrevPosAdjust.xyz;
	float4 clip = float4(
		dot(cam.PrevViewProj[0], float4(rel, 1.0)),
		dot(cam.PrevViewProj[1], float4(rel, 1.0)),
		dot(cam.PrevViewProj[2], float4(rel, 1.0)),
		dot(cam.PrevViewProj[3], float4(rel, 1.0)));
	// Reject points behind or on the previous camera near plane instead of mirroring via abs(clip.w)!
	if (clip.w <= 1e-4) {
		outPrevDepth = 1.0;
		return float2(-2.0, -2.0);
	}
	float invW = 1.0 / clip.w;
	outPrevDepth = saturate(clip.z * invW);
	float2 ndc = clip.xy * invW;
	return float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
}

// Projects a world-space point into the previous frame to obtain its true expected previous view-space Z,
// preventing temporal history resets whenever the camera walks forward/backward.
float ExpectedPrevViewZ(RtFrameCB cam, float3 worldPosAbs, float fallbackCenterZ)
{
	float prevHw = 0.0;
	float2 uv = ProjectWorldToPrevUV(cam, worldPosAbs, prevHw);
	if (uv.x < -1.5 || !IsValidWorldDepth(prevHw))
		return fallbackCenterZ;
	return HwDepthToViewZ(cam, prevHw);
}

// -------------------------------------------------------------------------
// DXR 1.1 Inline Geometry & Material Helpers (matches RayTracingDebugCS.hlsl)
// -------------------------------------------------------------------------
uint3 LoadTriIndices(RtInstanceMeta meta, uint primIdx)
{
	bool isIndexed = (meta.FlagsAndKind & (1u << 6)) != 0u;
	if (!isIndexed || meta.IndexBase == 0xFFFFFFFFu) {
		uint base = meta.VertexBase + primIdx * 3u;
		return uint3(base, base + 1u, base + 2u);
	}
	ByteAddressBuffer idxBuf = ResourceDescriptorHeap[meta.IdxBufSrv];
	uint i0 = meta.IndexBase + primIdx * 3u;
	uint byteOff0 = i0 * 2u;
	uint aligned0 = byteOff0 & ~3u;
	uint2 words = idxBuf.Load2(aligned0);
	uint v0, v1, v2;
	if ((byteOff0 & 2u) == 0u) {
		v0 = words.x & 0xFFFFu;
		v1 = words.x >> 16u;
		v2 = words.y & 0xFFFFu;
	} else {
		v0 = words.x >> 16u;
		v1 = words.y & 0xFFFFu;
		v2 = words.y >> 16u;
	}
	return uint3(meta.VertexBase + v0, meta.VertexBase + v1, meta.VertexBase + v2);
}

float3 UnpackOctNormal16x2(uint packed)
{
	int ix = (int)(packed << 16u) >> 16;
	int iy = (int)packed >> 16;
	float2 e = float2(ix, iy) * (1.0 / 32767.0);
	float3 n = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
	if (n.z < 0.0) {
		float2 sgn = float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
		n.xy = (1.0 - abs(n.yx)) * sgn;
	}
	return normalize(n);
}

float2 UnpackHalf2(uint packed)
{
	return float2(f16tof32(packed), f16tof32(packed >> 16u));
}

bool TestAlphaCutoutHit(
	RtFrameCB cam,
	StructuredBuffer<RtInstanceMeta> instances,
	StructuredBuffer<RtMaterialSummary> materials,
	uint instId,
	uint primIdx,
	float2 bary)
{
	if ((cam.FrameAndCounts.w & 1u) == 0u || cam.SceneSrvs.z == kInvalidDescriptor)
		return true;
	RtInstanceMeta meta = instances[instId];
	RtMaterialSummary mat = materials[meta.MaterialId];
	uint slice = mat.FlagsAndSlice.x;
	if (slice == kInvalidAlphaSlice)
		return true;

	uint3 vIdx = LoadTriIndices(meta, primIdx);
	ByteAddressBuffer attrBuf = ResourceDescriptorHeap[meta.AttrBufSrv];
	// Phase P6-P1: Load only the 4-byte packed UV lane (+4B) instead of full 8B (Normal+UV) -> 50% less alpha-test BW!
	float2 uv0 = UnpackHalf2(attrBuf.Load(vIdx.x * 8u + 4u));
	float2 uv1 = UnpackHalf2(attrBuf.Load(vIdx.y * 8u + 4u));
	float2 uv2 = UnpackHalf2(attrBuf.Load(vIdx.z * 8u + 4u));
	float b0 = 1.0 - bary.x - bary.y;
	float2 uv = (uv0 * b0 + uv1 * bary.x + uv2 * bary.y) * mat.UvTransform.zw + mat.UvTransform.xy;

	Texture2DArray<float> alphaAtlas = ResourceDescriptorHeap[cam.SceneSrvs.z];
	SamplerState samp = SamplerDescriptorHeap[kLinearWrapSampler];
	float alpha = alphaAtlas.SampleLevel(samp, float3(uv, float(slice)), 0.0);
	float alphaRef = asfloat(mat.FlagsAndSlice.y);
	return alpha >= alphaRef;
}

struct RtHitSurface
{
	bool hit;
	bool isFoliage;
	bool backFaceOccluded;
	float t;
	float3 worldPos;
	float3 worldNormal;
	float3 albedo;
	float3 emissive;
	float roughness;
	float metallic;
};

// Reuses ONE caller-provided RayQuery<RAY_FLAG_NONE> local variable (optimal on both RTX and AMD RDNA).
void TraceSurface(
	inout RayQuery<RAY_FLAG_NONE> q,
	RaytracingAccelerationStructure tlas,
	RtFrameCB cam,
	StructuredBuffer<RtInstanceMeta> instances,
	StructuredBuffer<RtMaterialSummary> materials,
	float3 origin,
	float3 dir,
	float tMin,
	float tMax,
	uint instMask,
	out RtHitSurface outHit)
{
	outHit = (RtHitSurface)0;
	RayDesc ray;
	ray.Origin = origin;
	ray.Direction = dir;
	ray.TMin = tMin;
	ray.TMax = tMax;

	q.TraceRayInline(tlas, RAY_FLAG_NONE, instMask, ray);
	while (q.Proceed()) {
		if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
			if (TestAlphaCutoutHit(cam, instances, materials, q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics())) {
				q.CommitNonOpaqueTriangleHit();
			}
		}
	}

	if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) {
		outHit.hit = false;
		outHit.t = tMax;
		return;
	}

	outHit.hit = true;
	outHit.t = q.CommittedRayT();
	outHit.worldPos = origin + dir * outHit.t;

	RtInstanceMeta meta = instances[q.CommittedInstanceID()];
	RtMaterialSummary mat = materials[meta.MaterialId];
	uint3 vIdx = LoadTriIndices(meta, q.CommittedPrimitiveIndex());
	ByteAddressBuffer attrBuf = ResourceDescriptorHeap[meta.AttrBufSrv];

	float2 bary = q.CommittedTriangleBarycentrics();
	float b0 = 1.0 - bary.x - bary.y;
	// Phase P6-P1: Load only the 4-byte octahedral normal lane (+0B) instead of full 8B (Normal+UV) -> 50% less hit BW!
	float3 n0 = UnpackOctNormal16x2(attrBuf.Load(vIdx.x * 8u));
	float3 n1 = UnpackOctNormal16x2(attrBuf.Load(vIdx.y * 8u));
	float3 n2 = UnpackOctNormal16x2(attrBuf.Load(vIdx.z * 8u));
	float3 rawObjN = n0 * b0 + n1 * bary.x + n2 * bary.y;
	float objLenSq = dot(rawObjN, rawObjN);
	float3 objN = (objLenSq > 1e-10) ? (rawObjN * rsqrt(objLenSq)) : float3(0.0, 0.0, 1.0);

	float3x4 o2w = q.CommittedObjectToWorld3x4();
	float3 col0 = float3(o2w[0].x, o2w[1].x, o2w[2].x);
	float3 col1 = float3(o2w[0].y, o2w[1].y, o2w[2].y);
	float3 col2 = float3(o2w[0].z, o2w[1].z, o2w[2].z);
	float det3 = dot(cross(col0, col1), col2);
	float3 rawWorldN = float3(
		dot(objN, float3(o2w[0].x, o2w[0].y, o2w[0].z)),
		dot(objN, float3(o2w[1].x, o2w[1].y, o2w[1].z)),
		dot(objN, float3(o2w[2].x, o2w[2].y, o2w[2].z)));
	float worldLenSq = dot(rawWorldN, rawWorldN);
	float3 worldN = (worldLenSq > 1e-10) ? (rawWorldN * rsqrt(worldLenSq)) : float3(0.0, 0.0, 1.0);
	bool isFoliageMat = (mat.FlagsAndSlice.z & kRtMatFoliage) != 0u;
	bool isTwoSidedMat = ((mat.FlagsAndSlice.z & kRtMatTwoSided) != 0u) || ((meta.FlagsAndKind & (1u << 4)) != 0u);
	// Account for mirrored FO4 NIF transforms (det3 < 0) before testing back-face occlusion!
	bool frontFace = (det3 < 0.0) ? !q.CommittedTriangleFrontFace() : q.CommittedTriangleFrontFace();
	if (!frontFace) {
		worldN = -worldN;
		if (!isTwoSidedMat && !isFoliageMat) {
			// Single-sided architectural back-face (inside hollow cliff / thin wall): occlude light leaks cleanly.
			outHit.worldNormal = worldN;
			outHit.isFoliage = false;
			outHit.backFaceOccluded = true;
			outHit.albedo = float3(0.0, 0.0, 0.0);
			outHit.emissive = float3(0.0, 0.0, 0.0);
			outHit.roughness = 1.0;
			outHit.metallic = 0.0;
			return;
		}
	}
	outHit.worldNormal = worldN;
	outHit.isFoliage = isFoliageMat;
	outHit.backFaceOccluded = false;
	outHit.albedo = mat.AlbedoRoughness.rgb;
	outHit.roughness = mat.AlbedoRoughness.a;
	outHit.emissive = mat.EmissiveMetallic.rgb;
	outHit.metallic = mat.EmissiveMetallic.a;
}

// Phase FL2-2: Physical Beer-Lambert porous canopy transmittance for foliage sun shadow rays.
// Solid occluders (buildings, hills, rocks, tree trunks) commit immediately -> 0.0 umbra;
// thin alpha-tested foliage leaf cards attenuate continuously via Beer-Lambert exp(-0.36 * n) down to
// a 0.14 multi-scattered canopy floor so dense sunlit tree crowns never snap to pitch black!
float TraceFoliageSunVisibility(
	inout RayQuery<RAY_FLAG_NONE> q,
	RaytracingAccelerationStructure tlas,
	RtFrameCB cam,
	StructuredBuffer<RtInstanceMeta> instances,
	StructuredBuffer<RtMaterialSummary> materials,
	float3 origin,
	float3 dir,
	float tMin,
	float tMax,
	uint instMask,
	out float outHitT,
	bool a_needHitT = true)
{
	RayDesc ray;
	ray.Origin = origin;
	ray.Direction = dir;
	ray.TMin = tMin;
	ray.TMax = tMax;

	uint foliageHits = 0u;
	float nearestLeafT = -1.0;
	q.TraceRayInline(tlas, RAY_FLAG_NONE, instMask, ray);
	while (q.Proceed()) {
		if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
			uint instId = q.CandidateInstanceID();
			RtInstanceMeta meta = instances[instId];
			RtMaterialSummary mat = materials[meta.MaterialId];
			bool hitLeaf = (mat.FlagsAndSlice.z & kRtMatFoliage) != 0u;
			// Phase P6-P1: Once 6 leaf hits saturate Beer-Lambert exp(-0.36*6) = 0.115 < 0.14 floor, skip redundant
			// vertex+alpha-atlas fetches on further leaf cards (solid houses/hills behind still test & commit normally!).
			if (hitLeaf && foliageHits >= 6u && (!a_needHitT || (nearestLeafT > 0.0 && q.CandidateTriangleRayT() >= nearestLeafT))) {
				continue;
			}
			if (TestAlphaCutoutHit(cam, instances, materials, instId, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics())) {
				if (hitLeaf) {
					foliageHits = min(foliageHits + 1u, 8u);
					if (a_needHitT) {
						float candT = q.CandidateTriangleRayT();
						nearestLeafT = (nearestLeafT < 0.0) ? candT : min(nearestLeafT, candT);
					}
					// Thin porous leaf cards never commit as solid brick walls; any solid house/hill/trunk behind still shadows 0.0!
				} else {
					q.CommitNonOpaqueTriangleHit();
				}
			}
		}
	}

	if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
		outHitT = q.CommittedRayT();
		return 0.0;
	}
	if (foliageHits == 0u) {
		outHitT = -1.0;
		return 1.0;
	}
	outHitT = nearestLeafT;
	// Beer-Lambert canopy transmittance (1: 0.70, 2: 0.49, 3: 0.34, 4: 0.24, 5: 0.17, 6+: 0.14 sunlit multi-scatter floor).
	return max(exp(-0.36 * float(foliageHits)), 0.14);
}

// Visibility ray returning hitT (-1.0 if completely unoccluded). Reuses caller's single RayQuery!
float TraceVisibilityDist(
	inout RayQuery<RAY_FLAG_NONE> q,
	RaytracingAccelerationStructure tlas,
	RtFrameCB cam,
	StructuredBuffer<RtInstanceMeta> instances,
	StructuredBuffer<RtMaterialSummary> materials,
	float3 origin,
	float3 dir,
	float tMin,
	float tMax,
	uint instMask,
	bool anyHitFast)
{
	RayDesc ray;
	ray.Origin = origin;
	ray.Direction = dir;
	ray.TMin = tMin;
	ray.TMax = tMax;

	uint flags = anyHitFast ? RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH : RAY_FLAG_NONE;
	q.TraceRayInline(tlas, flags, instMask, ray);
	while (q.Proceed()) {
		if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
			if (TestAlphaCutoutHit(cam, instances, materials, q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics())) {
				q.CommitNonOpaqueTriangleHit();
				if (anyHitFast)
					break;
			}
		}
	}
	return (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) ? q.CommittedRayT() : -1.0;
}

// -------------------------------------------------------------------------
// FO4 Physical Sky Miss & Local-Light Evaluation
// -------------------------------------------------------------------------
float3 EvaluateDalcLinear(RtFrameCB cam, float3 normalWS)
{
	float3 c = float3(
		max(0.0, dot(cam.Dalc[0], float4(normalWS, 1.0))),
		max(0.0, dot(cam.Dalc[1], float4(normalWS, 1.0))),
		max(0.0, dot(cam.Dalc[2], float4(normalWS, 1.0))));
	return pow(c, 2.2);
}

// Evaluates ImageBasedLighting's physical 4x1 SkyIBL L1 SH at -rayDir (fo4-skyrim-shared-pitfalls Rule 3!).
float3 EvaluateSkyIBLRadiance(RtFrameCB cam, float3 rayDir)
{
	Texture2D<float4> skyIbl = ResourceDescriptorHeap[cam.ExtraSrvs2.x];
	float4 shR = skyIbl.Load(int3(0, 0, 0));
	float4 shG = skyIbl.Load(int3(1, 0, 0));
	float4 shB = skyIbl.Load(int3(2, 0, 0));
	// DiffuseIBLCS projects Sample(-d), so evaluate SH basis at -rayDir!
	float3 d = -rayDir;
	float4 basis = float4(
		0.28209479177,
		-0.48860251190 * d.y,
		0.48860251190 * d.z,
		-0.48860251190 * d.x);
	float3 sky = max(float3(dot(shR, basis), dot(shG, basis), dot(shB, basis)), 0.0);
	if (rayDir.z < 0.0) {
		// Soft physical ground floor when exterior rays escape beyond .snan range
		float3 hCol = max(cam.SkyHorizonAndGiDist.rgb, 0.0);
		sky = max(sky, hCol * (0.22 + 0.10 * saturate(1.0 + rayDir.z)));
	}
	return sky;
}

float3 EvaluateSkyMissRadiance(RtFrameCB cam, float3 rayDir)
{
	bool inInt = cam.SkyZenithAndInInt.w > 0.5;
	bool intHasSun = (cam.FrameAndCounts.w & 256u) != 0u;
	if (inInt && !intHasSun) {
		// Closed interiors have zero sky dome; never inject flat gray DALC fog (matches GISurfaceRelightCS.hlsl:579!).
		return float3(0.0, 0.0, 0.0);
	}
	if ((cam.FrameAndCounts.w & 512u) != 0u && cam.ExtraSrvs2.x != kInvalidDescriptor) {
		float3 sky = EvaluateSkyIBLRadiance(cam, rayDir);
		if (dot(sky, float3(1.0, 1.0, 1.0)) > 1e-4)
			return sky;
	}
	float up = saturate(rayDir.z);
	float horizonFactor = pow(1.0 - up, 3.0);
	float3 sky = lerp(cam.SkyZenithAndInInt.rgb, cam.SkyHorizonAndGiDist.rgb, horizonFactor);
	if (rayDir.z < 0.0) {
		sky = cam.SkyHorizonAndGiDist.rgb * (0.22 + 0.10 * saturate(1.0 + rayDir.z));
	}
	return max(sky, 0.0);
}

// Exact 1:1 FO4 local light distance + spotlight cone attenuation matching LightLimitFix/Attenuation.hlsli
// (SCALE=0.8, SCALED_UNITS_SQ = 0.8 * 70^2 = 3920.0, SizeBias in FO4 units^2, exact fadeZone smoothstep, pow(1-d^2, 2.2)!).
float EvaluateWorldLightAttenuationNoNdotL(
	RtFrameCB cam,
	RtWorldLight light,
	RtWorldCone cone,
	float3 surfPosAbs,
	out float3 outLightPosAbs,
	out float3 outLightDir,
	out float outDist)
{
	outLightPosAbs = light.PositionCamRel + cam.PosAdjust.xyz;
	float3 toLight = outLightPosAbs - surfPosAbs;
	float distSq = dot(toLight, toLight);
	float maxR = max(light.Radius, 1.0);
	if (distSq >= maxR * maxR || distSq < 1e-4) {
		outDist = maxR;
		outLightDir = float3(0.0, 0.0, 1.0);
		return 0.0;
	}
	outDist = sqrt(distSq);
	outLightDir = toLight / outDist;

	float atten = 0.0;
	if ((light.LightFlags & kLightFlagInverseSquare) != 0u) {
		// Exact LightLimitFix::GetAttenuation (SCALED_UNITS_SQ = 0.8 * 70 * 70 = 3920.0; SizeBias is in FO4 units^2!)
		float invSq = 3920.0 * rcp(distSq + max(light.SizeBias, 1.0));
		float t = saturate((maxR - outDist) * light.FadeZone);
		float smoothWin = t * t * (3.0 - 2.0 * t);
		atten = invSq * smoothWin;
	} else {
		float dNorm = saturate(outDist * light.InvRadius);
		atten = pow(max(0.0, 1.0 - dNorm * dNorm), 2.2);
	}

	// Optional spotlight cone attenuation (exact match to LightLimitFix ConeData & GISurfaceRelightCS.hlsl:470)
	if (cone.Exponent > 0.0) {
		float coneLenSq = dot(cone.Direction, cone.Direction);
		if (coneLenSq > 1e-8) {
			float cosAngle = saturate(dot(-outLightDir, cone.Direction * rsqrt(coneLenSq)));
			if (cosAngle <= cone.CosHalfAngle)
				return 0.0;
			float spot = saturate((cosAngle - cone.CosHalfAngle) / max(1.0 - cone.CosHalfAngle, 1e-4));
			atten *= min(pow(spot, cone.Exponent), 1.0);
		}
	}

	return atten * max(light.Fade, 0.0);
}

float EvaluateWorldLightContribution(
	RtFrameCB cam,
	RtWorldLight light,
	RtWorldCone cone,
	float3 surfPosAbs,
	float3 surfNormalWS,
	out float3 outLightPosAbs,
	out float outDist)
{
	float3 L;
	float atten = EvaluateWorldLightAttenuationNoNdotL(cam, light, cone, surfPosAbs, outLightPosAbs, L, outDist);
	if (atten <= 1e-5)
		return 0.0;
	float NdotL = dot(surfNormalWS, L);
	if (NdotL <= 0.001)
		return 0.0;
	return atten * NdotL;
}

// -------------------------------------------------------------------------
// Surface-Anchored World-Space Spatial Hash Radiance Cache Lookup
// -------------------------------------------------------------------------
uint DominantNormalFace(float3 n)
{
	float3 a = abs(n);
	if (a.x >= a.y && a.x >= a.z)
		return (n.x >= 0.0) ? 0u : 1u;
	if (a.y >= a.z)
		return (n.y >= 0.0) ? 2u : 3u;
	return (n.z >= 0.0) ? 4u : 5u;
}

uint ComputeCacheLevel(float3 worldPosAbs, float3 camPosAbs)
{
	float dist = length(worldPosAbs - camPosAbs);
	if (dist <= kCacheLevel0Radius)
		return 0u;
	return min(uint(floor(log2(dist / kCacheLevel0Radius))) + 1u, 7u);
}

void ComputeCacheKey(float3 worldPosAbs, float3 normalWS, float3 camPosAbs, uint tenant, out uint keyLo, out uint keyHi, out uint hashSlot, out uint faceIdx)
{
	uint level = ComputeCacheLevel(worldPosAbs, camPosAbs);
	float cellSize = kCacheBaseCellUnits * exp2(float(level));
	int3 q = int3(floor(worldPosAbs / cellSize));
	faceIdx = DominantNormalFace(normalWS);

	// 19b X + 19b Y + 18b Z + 3b LOD level + 3b normal face + 1b tenant = 63 bits (zero cross-LOD key collisions!).
	uint ux = asuint(q.x) & 0x7FFFFu;
	uint uy = asuint(q.y) & 0x7FFFFu;
	uint uz = asuint(q.z) & 0x3FFFFu;
	keyLo = ux | ((uy & 0x1FFFu) << 19u);
	keyHi = ((uy >> 13u) & 0x3Fu) |
	        (uz << 6u) |
	        ((level & 7u) << 24u) |
	        ((faceIdx & 7u) << 27u) |
	        ((tenant & 1u) << 30u);
	// Guarantee keyLo != 0 (0 is the InterlockedCompareExchange empty-slot sentinel!).
	uint h = PcgHash(keyLo ^ PcgHash(keyHi ^ (level * 2654435761u + 1u)));
	if (keyLo == 0u)
		keyLo = 1u;
	hashSlot = h & kCacheSlotMask;
}

float3 LookupRadianceCache(
	inout RayQuery<RAY_FLAG_NONE> q,
	RaytracingAccelerationStructure tlas,
	RtFrameCB cam,
	StructuredBuffer<RtInstanceMeta> instances,
	StructuredBuffer<RtMaterialSummary> materials,
	RWStructuredBuffer<RtCacheSlot> cacheSlots,
	float3 hitPosAbs,
	float3 hitNormalWS,
	float3 camPosAbs,
	inout uint rng,
	bool allowAllocate)
{
	if ((cam.FrameAndCounts.w & 128u) == 0u)
		return 0.0;

	uint level = ComputeCacheLevel(hitPosAbs, camPosAbs);
	float cellSize = kCacheBaseCellUnits * exp2(float(level));
	float maxPlaneOffset = max(cellSize * 0.40, 12.0);
	float3 liftedHit = hitPosAbs + hitNormalWS * 2.0;

	// Stochastic tangential cell jitter (+/-0.40 * cellSize along the hit surface plane) turns quantized
	// world-space hash cubes into continuous Monte Carlo bilinear filtering with zero visible grid seams!
	// AnchorPos / SamplePos always store the true unjittered hitPosAbs so cells never drift off surfaces.
	float3 tVec, bVec;
	BuildOrthonormalBasis(hitNormalWS, tVec, bVec);
	float2 jitter = (float2(NextFloat01(rng), NextFloat01(rng)) - 0.5) * (cellSize * 0.80);
	float3 queryPos = hitPosAbs + tVec * jitter.x + bVec * jitter.y;

	// Try tenant 0 first, then tenant 1 (separates parallel co-facing surfaces inside the same cell;
	// opposite sides of thin interior walls are already separated by 6-face normal quantization).
	[unroll] for (uint tenant = 0u; tenant < 2u; ++tenant)
	{
		uint keyLo, keyHi, baseSlot, faceIdx;
		ComputeCacheKey(queryPos, hitNormalWS, camPosAbs, tenant, keyLo, keyHi, baseSlot, faceIdx);

		int emptySlot = -1;
		[unroll] for (uint p = 0u; p < kCacheProbeSteps; ++p)
		{
			uint slotIdx = (baseSlot + p) & kCacheSlotMask;
			RtCacheSlot s = cacheSlots[slotIdx];
			if (s.KeyLo == keyLo && s.KeyHi == keyHi) {
				float planeOffset = abs(dot(liftedHit - s.AnchorPosAndPad.xyz, hitNormalWS));
				bool visible = (planeOffset <= maxPlaneOffset);
				if (visible) {
					// Atomic first-writer-wins update per frame prevents torn SamplePos/OctNormal writes across threads!
					if (cam.FrameAndCounts.x != s.LastUsedFrame) {
						uint prevFrame = 0u;
						InterlockedCompareExchange(cacheSlots[slotIdx].LastUsedFrame, s.LastUsedFrame, cam.FrameAndCounts.x, prevFrame);
						if (prevFrame == s.LastUsedFrame) {
							cacheSlots[slotIdx].SamplePosAndPad = float4(hitPosAbs, 1.0);
							cacheSlots[slotIdx].AnchorPosAndPad.w = asfloat(PackOctNormal16x2(hitNormalWS));
						}
					}
					uint hist = s.FlagsAndHist & 0xFFFFu;
					return (hist > 0u) ? s.RadianceAndPad.rgb : 0.0;
				}
				break;
			}
			if (s.KeyLo == 0u && emptySlot < 0) {
				emptySlot = int(slotIdx);
			}
		}

		if (allowAllocate && emptySlot >= 0) {
			uint orig = 0u;
			InterlockedCompareExchange(cacheSlots[uint(emptySlot)].KeyLo, 0u, keyLo, orig);
			if (orig == 0u) {
				cacheSlots[uint(emptySlot)].KeyHi = keyHi;
				cacheSlots[uint(emptySlot)].LastUsedFrame = cam.FrameAndCounts.x;
				cacheSlots[uint(emptySlot)].FlagsAndHist = 0u;
				cacheSlots[uint(emptySlot)].AnchorPosAndPad = float4(liftedHit, asfloat(PackOctNormal16x2(hitNormalWS)));
				cacheSlots[uint(emptySlot)].SamplePosAndPad = float4(hitPosAbs, 1.0);
				cacheSlots[uint(emptySlot)].RadianceAndPad = float4(0.0, 0.0, 0.0, 0.0);
			}
			return 0.0;
		}
	}

	return 0.0;
}

#endif
