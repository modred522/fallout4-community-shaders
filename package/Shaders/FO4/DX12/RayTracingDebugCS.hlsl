// SPDX-License-Identifier: GPL-3.0-only
// Phase D1 SM6.6 DXR 1.1 Inline RayQuery 1:1 Geometry & Alignment Debug View.
// Traces primary rays directly against the 5-layer Scene TLAS and validates:
//   mode 1 (dxr-normal):     world-space hit normal (interpolated + front-face oriented)
//   mode 2 (dxr-albedo):     RayTracingMaterialTable linear albedo (shaded with key directional)
//   mode 3 (dxr-kind):       5-layer TLAS classification (Static / AlphaTest / Moving / Actor / DistantSnan)
//   mode 4 (dxr-depth-diff): 1:1 depth delta heatmap vs zero-copy CanonicalDepth (green=<1.5%, red=missing, magenta=ghost)

struct DebugRootConstants
{
	uint debugMode;
	uint width;
	uint height;
	uint instanceMetaSrv;
	uint materialSrv;
	uint alphaAtlasSrv;
	uint canonicalDepthSrv;
	uint outUav;
	uint renderActiveW;
	uint renderActiveH;
	uint canonicalAllocW;
	uint canonicalAllocH;
	uint flags;            // bit 0 = hasAlphaAtlas, bit 1 = hasCanonicalDepth
	uint rayInstanceMask;  // 0x1F in 1st-person (skip self head), 0xFF in 3rd-person
	uint pad1;
	uint pad2;
};

struct DebugCameraCB
{
	float4 ViewToWorld[3];  // rows 0..2: xyz = basis rows, w = local camera pos
	float4 PosAdjust;       // xyz = FO4 PosAdjust, w = 0
	float4 ProjMulAdd;      // xy = projMul (topLeft->bottomRight span at z=1), zw = projAdd (topLeft at z=1)
	float4 DepthParams;     // x = farZ, y = nearZ, z = farZ - nearZ, w = farZ * nearZ
};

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

ConstantBuffer<DebugRootConstants> g_rc : register(b0, space0);
ConstantBuffer<DebugCameraCB> g_cam : register(b1, space0);
RaytracingAccelerationStructure g_sceneTlas : register(t0, space0);

static const uint kLinearWrapSampler = 3u;
static const uint kInvalidSlice = 0xFFFFu;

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
	uint w0 = idxBuf.Load(aligned0);
	uint w1 = idxBuf.Load(aligned0 + 4u);
	uint v0, v1, v2;
	if ((byteOff0 & 2u) == 0u) {
		v0 = w0 & 0xFFFFu;
		v1 = w0 >> 16u;
		v2 = w1 & 0xFFFFu;
	} else {
		v0 = w0 >> 16u;
		v1 = w1 & 0xFFFFu;
		v2 = w1 >> 16u;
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

bool TestAlphaCutout(
	StructuredBuffer<RtInstanceMeta> instances,
	StructuredBuffer<RtMaterialSummary> materials,
	uint instId,
	uint primIdx,
	float2 bary)
{
	if ((g_rc.flags & 1u) == 0u)
		return true;
	RtInstanceMeta meta = instances[instId];
	RtMaterialSummary mat = materials[meta.MaterialId];
	uint slice = mat.FlagsAndSlice.x;
	if (slice == kInvalidSlice)
		return true;

	uint3 vIdx = LoadTriIndices(meta, primIdx);
	ByteAddressBuffer attrBuf = ResourceDescriptorHeap[meta.AttrBufSrv];
	float2 uv0 = UnpackHalf2(attrBuf.Load2(vIdx.x * 8u).y);
	float2 uv1 = UnpackHalf2(attrBuf.Load2(vIdx.y * 8u).y);
	float2 uv2 = UnpackHalf2(attrBuf.Load2(vIdx.z * 8u).y);
	float b0 = 1.0 - bary.x - bary.y;
	float2 uv = uv0 * b0 + uv1 * bary.x + uv2 * bary.y;
	uv = uv * mat.UvTransform.zw + mat.UvTransform.xy;

	Texture2DArray<float> alphaAtlas = ResourceDescriptorHeap[g_rc.alphaAtlasSrv];
	SamplerState samp = SamplerDescriptorHeap[kLinearWrapSampler];
	float alpha = alphaAtlas.SampleLevel(samp, float3(uv, float(slice)), 0.0);
	float alphaRef = asfloat(mat.FlagsAndSlice.y);
	return alpha >= alphaRef;
}

[numthreads(8, 8, 1)] void main(uint3 a_dtid : SV_DispatchThreadID) {
	if (a_dtid.x >= g_rc.width || a_dtid.y >= g_rc.height)
		return;

	RWTexture2D<float4> outTex = ResourceDescriptorHeap[g_rc.outUav];
	StructuredBuffer<RtInstanceMeta> instances = ResourceDescriptorHeap[g_rc.instanceMetaSrv];
	StructuredBuffer<RtMaterialSummary> materials = ResourceDescriptorHeap[g_rc.materialSrv];

	float2 uv = (float2(a_dtid.xy) + 0.5) / float2(g_rc.width, g_rc.height);
	// Exact FO4 view-space ray matching FrameBuffer.h GetWorldSceneProjection:
	// viewRayAtZ1 = float3(uv * projMul + projAdd, 1.0)
	float3 viewDir = float3(uv * g_cam.ProjMulAdd.xy + g_cam.ProjMulAdd.zw, 1.0);
	float viewLen = length(viewDir);
	float3 viewDirNorm = viewDir / max(viewLen, 1e-6);

	float3 rayOrigin = float3(
		g_cam.ViewToWorld[0].w + g_cam.PosAdjust.x,
		g_cam.ViewToWorld[1].w + g_cam.PosAdjust.y,
		g_cam.ViewToWorld[2].w + g_cam.PosAdjust.z);
	float3 rayDir = normalize(float3(
		dot(g_cam.ViewToWorld[0].xyz, viewDirNorm),
		dot(g_cam.ViewToWorld[1].xyz, viewDirNorm),
		dot(g_cam.ViewToWorld[2].xyz, viewDirNorm)));

	RayDesc ray;
	ray.Origin = rayOrigin;
	ray.Direction = rayDir;
	ray.TMin = max(g_cam.DepthParams.y, 1.0);
	ray.TMax = min(g_cam.DepthParams.x, 350000.0);

	RayQuery<RAY_FLAG_NONE> q;
	uint instMask = (g_rc.rayInstanceMask != 0u) ? g_rc.rayInstanceMask : 0xFFu;
	q.TraceRayInline(g_sceneTlas, RAY_FLAG_NONE, instMask, ray);
	while (q.Proceed()) {
		if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
			if (TestAlphaCutout(instances, materials, q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics())) {
				q.CommitNonOpaqueTriangleHit();
			}
		}
	}

	float3 outColor = float3(0.04, 0.06, 0.12);
	bool hit = (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT);

	if (g_rc.debugMode == 4u) {
		// Mode 4: 1:1 Alignment Heatmap vs zero-copy CanonicalDepth
		float gbufT = ray.TMax;
		bool gbufHit = false;
		if ((g_rc.flags & 2u) != 0u) {
			Texture2D<float> canonDepth = ResourceDescriptorHeap[g_rc.canonicalDepthSrv];
			int2 dCoord = int2(uv * float2(g_rc.renderActiveW, g_rc.renderActiveH));
			dCoord = clamp(dCoord, int2(0, 0), int2(max(g_rc.renderActiveW, 1u) - 1u, max(g_rc.renderActiveH, 1u) - 1u));
			float hwDepth = canonDepth.Load(int3(dCoord, 0));
			if (hwDepth > 0.0 && hwDepth < 0.99995) {
				// Standard FO4 depth -> viewZ = far*near / (far - hwDepth*(far - near))
				float viewZ = g_cam.DepthParams.w / max(g_cam.DepthParams.x - hwDepth * g_cam.DepthParams.z, 1e-4);
				gbufT = viewZ * viewLen;
				gbufHit = true;
			}
		}
		if (!hit && !gbufHit) {
			outColor = float3(0.08, 0.10, 0.16);  // Both sky
		} else if (!hit && gbufHit) {
			outColor = float3(0.95, 0.12, 0.10);  // Missing BLAS geometry (red)
		} else if (hit && !gbufHit) {
			outColor = float3(0.95, 0.15, 0.85);  // Ghost BLAS geometry over sky (magenta)
		} else {
			float rayT = q.CommittedRayT();
			float relErr = abs(rayT - gbufT) / max(gbufT, 14.0);
			if (relErr < 0.015) {
				outColor = float3(0.10, 0.85, 0.25);  // Exact 1:1 match (<1.5%)
			} else if (relErr < 0.08) {
				float f = saturate((relErr - 0.015) / 0.065);
				outColor = lerp(float3(0.20, 0.85, 0.25), float3(0.95, 0.85, 0.10), f);
			} else if (rayT < gbufT) {
				outColor = float3(0.95, 0.18, 0.85);  // Ghost nearer than G-Buffer (magenta)
			} else {
				outColor = float3(0.95, 0.18, 0.10);  // Missing nearer surface (red)
			}
		}
		outTex[a_dtid.xy] = float4(outColor, 1.0);
		return;
	}

	if (hit) {
		RtInstanceMeta meta = instances[q.CommittedInstanceID()];
		RtMaterialSummary mat = materials[meta.MaterialId];
		uint3 vIdx = LoadTriIndices(meta, q.CommittedPrimitiveIndex());
		ByteAddressBuffer attrBuf = ResourceDescriptorHeap[meta.AttrBufSrv];

		float2 bary = q.CommittedTriangleBarycentrics();
		float b0 = 1.0 - bary.x - bary.y;
		float3 n0 = UnpackOctNormal16x2(attrBuf.Load2(vIdx.x * 8u).x);
		float3 n1 = UnpackOctNormal16x2(attrBuf.Load2(vIdx.y * 8u).x);
		float3 n2 = UnpackOctNormal16x2(attrBuf.Load2(vIdx.z * 8u).x);
		float3 objN = normalize(n0 * b0 + n1 * bary.x + n2 * bary.y);

		float3x4 o2w = q.CommittedObjectToWorld3x4();
		float3 worldN = normalize(float3(
			dot(objN, float3(o2w[0].x, o2w[0].y, o2w[0].z)),
			dot(objN, float3(o2w[1].x, o2w[1].y, o2w[1].z)),
			dot(objN, float3(o2w[2].x, o2w[2].y, o2w[2].z))));
		if (!q.CommittedTriangleFrontFace()) {
			worldN = -worldN;
		}

		float shade = 0.30 + 0.70 * saturate(dot(worldN, normalize(float3(0.35, 0.55, 0.75))));
		float viewShade = 0.35 + 0.65 * saturate(abs(dot(worldN, -rayDir)));

		if (g_rc.debugMode == 1u) {
			// Mode 1: World-space hit normal
			outColor = saturate(worldN * 0.5 + 0.5);
		} else if (g_rc.debugMode == 2u) {
			// Mode 2: Material summary linear albedo (PostTonemap target is linear before final sRGB encode)
			float3 lin = mat.AlbedoRoughness.rgb * shade + mat.EmissiveMetallic.rgb * 0.5;
			outColor = saturate(lin);
		} else {
			// Mode 3: 5-layer TLAS instance classification
			uint kind = meta.FlagsAndKind & 0xFu;
			float3 baseCol = float3(0.22, 0.68, 0.95);  // 0: Static World (cyan-blue)
			if (kind == 1u)
				baseCol = float3(0.18, 0.88, 0.32);  // 1: Alpha-Test / Foliage (green)
			else if (kind == 2u)
				baseCol = float3(0.98, 0.78, 0.12);  // 2: Moving Door / Elevator (gold)
			else if (kind == 3u)
				baseCol = float3(0.96, 0.22, 0.68);  // 3: Player / NPC Dynamic Refit (magenta)
			else if (kind == 4u)
				baseCol = float3(0.62, 0.34, 0.96);  // 4: Distant .snan Skyline (violet)
			outColor = baseCol * viewShade;
		}
	}

	outTex[a_dtid.xy] = float4(outColor, 1.0);
}
