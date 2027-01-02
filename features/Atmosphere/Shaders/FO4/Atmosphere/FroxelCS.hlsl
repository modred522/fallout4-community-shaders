// Near-field volumetric lighting (froxels, after Wronski 2014 and Hillaire 2015): screen tiles by depth slices out to
// the volumetric range, slices ending at range * ((k + 1) / D)^2. The inject pass evaluates the weather's height fog
// (with wind-driven noise) lit by the sun and moon through the transmittance LUT and the Focus-Shadow-safe 2-slice sun
// cascade mirror (direct GatherRed 2x2 PCF), plus the sky's ambient, at a per-frame jittered point, and blends it with
// the previous frame's reprojected froxel. The integrate pass accumulates in-scattering and transmittance front to back
// with the energy-conserving step. Built at PreDeferredComposite with the substrate bound.

#include "FO4/Atmosphere/Clouds.hlsli"
#include "FO4/Atmosphere/Deck.hlsli"
#include "FO4/Atmosphere/FogModel.hlsli"
#include "FO4/Atmosphere/Lut.hlsli"
#include "FO4/FO4ShaderData.hlsli"
#include "FO4/GlobalIllumination/GIDDGICommon.hlsli"
#include "FO4/GlobalIllumination/GIVoxelTrace.hlsli"
#include "FO4/SunCascadeShadow.hlsli"
// Local lights from Light Limit Fix's clusters, with its local shadows.
#include "FO4/LightLimitFixForward.hlsli"

cbuffer Froxel : register(b0)
{
	// xyz froxel counts, w frame index.
	uint4 Dims;
	// x range (km), y depth jitter (slices), zw screen jitter (froxels).
	float4 Placement;
	// x history weight (0 without history), y noise amount, z noise frequency (per km), w 1 = checkerboard injection.
	float4 Temporal;
	// xyz noise offset (wind, km), w 1 = sun cascades available.
	float4 Wind;
	// x 1 = clustered local lights, y their scattering scale, z their anisotropy, w the froxel tile in pixels.
	float4 LocalLights;
	// x asfloat(flags: bit0=interiorOverhaul, bit1=voxelOcc, bit2=ddgiAir, bit3=interiorSkylight), y airBounce, z skylightGain, w reserved.
	float4 InteriorParams;
	// C0 (0.15 m) & C1 (0.30 m) GI voxel brick origins for anti-wall-leak local light occlusion indoors.
	int4 GiBrickOrigin[2];
	// x C0 voxel size (FO4 units), y C1 voxel size (FO4 units), zw unused.
	float4 GiVoxelSizes;
	// Phase O1-3: SharedHiZMax depth-bounds culling (x asfloat(flags: bit0=curr, bit1=prev), y mip, zw maxMipTexel).
	float4 HiZParams;
	// xy activeRenderDim, z cellPx (2 << mip), w halfCellPx.
	float4 HiZViewport;
};

cbuffer BeerShadow : register(b1)
{
	float4 BsmAnchor;
	float4 BsmRight;
	float4 BsmUp;
	float4 BsmLight;
};

Texture2D<float4> TransmittanceLut : register(t0);
Texture2D<float4> AmbientTexture : register(t1);
Texture3D<float4> History : register(t2);
// The integrate pass reads this frame's scattering through an SRV (no typed RGBA16F UAV loads in cs_5_0).
Texture3D<float4> Scattering : register(t3);
Texture2D<float> CloudShadowMap : register(t4);
Texture2D<float4> BeerShadowMap : register(t6);
// Phase 5 read-only GI voxel & DDGI views (zero extra VRAM, unbound outdoors).
Texture3D<uint> GiSolidBricks : register(t7);
Texture3D<uint> GiOccupancyMip0 : register(t8);
Texture2D<float3> GiBounceAtlas : register(t9);
Texture2D<float2> GiVisibilityAtlas : register(t10);
Texture2D<float4> GiProbeState : register(t11);
Texture2D<float> CurrHiZMax : register(t12);
Texture2D<float> PrevHiZMax : register(t13);
SamplerState LutSampler : register(s0);
RWTexture3D<float4> OutScattering : register(u0);
RWTexture3D<float4> OutIntegrated : register(u1);

float SliceDistance(float a_slice)
{
	const float s = saturate(a_slice / Dims.z);
	return Placement.x * s * s;
}

float3 ViewRay(float2 a_uv)
{
	const float4 viewPoint = mul(FrameBuffer::CameraProjInverse, float4(a_uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.5, 1.0));
	return normalize(FrameBuffer::ViewToWorld(viewPoint.xyz / viewPoint.w, false));
}

// Conservative 2x2 integer max-depth tap over SharedHiZMax covering [a_pixelCenter - halfCell, a_pixelCenter + halfCell],
// strictly enclosing the froxel tile and its 1-froxel bilinear neighborhood (works identically under DLSS dynamic res).
float SampleHiZMax2x2(Texture2D<float> a_hiz, float2 a_pixelCenter)
{
	const int mip = int(HiZParams.y + 0.5);
	const int2 maxTexel = int2(HiZParams.zw + 0.5);
	const int2 t0 = clamp(int2(floor((a_pixelCenter - HiZViewport.w) / HiZViewport.z)), int2(0, 0), maxTexel);
	const int2 t1 = min(t0 + int2(1, 1), maxTexel);
	const float d00 = a_hiz.Load(int3(t0.x, t0.y, mip));
	const float d10 = a_hiz.Load(int3(t1.x, t0.y, mip));
	const float d01 = a_hiz.Load(int3(t0.x, t1.y, mip));
	const float d11 = a_hiz.Load(int3(t1.x, t1.y, mip));
	return max(max(d00, d10), max(d01, d11));
}

float Hash(float3 a_p)
{
	a_p = frac(a_p * 0.3183099 + 0.1);
	a_p *= 17.0;
	return frac(a_p.x * a_p.y * a_p.z * (a_p.x + a_p.y + a_p.z));
}

float ValueNoise(float3 a_x)
{
	const float3 i = floor(a_x);
	float3 f = frac(a_x);
	f = f * f * (3.0 - 2.0 * f);
	return lerp(lerp(lerp(Hash(i), Hash(i + float3(1, 0, 0)), f.x), lerp(Hash(i + float3(0, 1, 0)), Hash(i + float3(1, 1, 0)), f.x), f.y),
		lerp(lerp(Hash(i + float3(0, 0, 1)), Hash(i + float3(1, 0, 1)), f.x), lerp(Hash(i + float3(0, 1, 1)), Hash(i + float3(1, 1, 1)), f.x), f.y), f.z);
}

// Phase 5 anti-wall-leak visibility ray for unshadowed interior local lights using Phase 2's 0.15/0.30 m GI brickmap.
// Clears a 0.55 m bulb housing radius at the lamp end so fixtures never self-occlude while thin interior walls stop bleed.
float TraceFroxelVoxelVisibility(float3 a_startAbs, float3 a_toLightDir, float a_distUnits)
{
	const float bulbClearance = 0.55 * kGiUnitsPerMeter;
	const float maxDist = a_distUnits - bulbClearance;
	if (maxDist <= 4.0)
		return 1.0;

	// Choose C0 (0.15 m voxels, 0.60 m bricks) for near segments inside C0 bounds, else C1 (0.30 m voxels, 1.20 m bricks).
	uint cascade = 1u;
	float voxSize = GiVoxelSizes.y;
	int3 minVox = GiBrickOrigin[1].xyz << 2;
	int3 maxVox = minVox + int3(128, 128, 128);
	if (GiVoxelSizes.x > 0.0 && a_distUnits <= 8.5 * kGiUnitsPerMeter) {
		int3 minC0 = GiBrickOrigin[0].xyz << 2;
		int3 maxC0 = minC0 + int3(128, 128, 128);
		int3 startVoxC0 = int3(floor(a_startAbs / GiVoxelSizes.x));
		if (all(startVoxC0 >= minC0) && all(startVoxC0 < maxC0)) {
			cascade = 0u;
			voxSize = GiVoxelSizes.x;
			minVox = minC0;
			maxVox = maxC0;
		}
	}
	if (voxSize <= 0.0)
		return 1.0;

	const float invVox = 1.0 / voxSize;
	float3 safeDir = float3(
		abs(a_toLightDir.x) < 1e-6 ? (a_toLightDir.x >= 0.0 ? 1e-6 : -1e-6) : a_toLightDir.x,
		abs(a_toLightDir.y) < 1e-6 ? (a_toLightDir.y >= 0.0 ? 1e-6 : -1e-6) : a_toLightDir.y,
		abs(a_toLightDir.z) < 1e-6 ? (a_toLightDir.z >= 0.0 ? 1e-6 : -1e-6) : a_toLightDir.z);
	float3 invDir = 1.0 / safeDir;
	int3 stepSign = int3(safeDir.x >= 0.0 ? 1 : -1, safeDir.y >= 0.0 ? 1 : -1, safeDir.z >= 0.0 ? 1 : -1);

	float3 originVox = a_startAbs * invVox;
	int3 voxel = int3(floor(originVox));
	float tVox = 0.0;
	float tMaxVox = maxDist * invVox;
	uint dummyAxis = 0u;

	// Traverse up to 24 bricks, handing off from C0 (0.60 m bricks) to C1 (1.20 m bricks) if the ray exits C0
	// before reaching the lamp so distant 15-30 m interior hall lamps never leak through walls into dark corners.
	[loop] for (uint iter = 0u; iter < 24u; ++iter)
	{
		if (tVox >= tMaxVox)
			break;
		if (any(voxel < minVox) || any(voxel >= maxVox)) {
			if (cascade == 0u && GiVoxelSizes.y > 0.0) {
				const float distSoFar = tVox * voxSize;
				cascade = 1u;
				voxSize = GiVoxelSizes.y;
				minVox = GiBrickOrigin[1].xyz << 2;
				maxVox = minVox + int3(128, 128, 128);
				const float invVox1 = 1.0 / voxSize;
				originVox = (a_startAbs + a_toLightDir * distSoFar) * invVox1;
				voxel = int3(floor(originVox));
				tVox = 0.0;
				tMaxVox = max(maxDist - distSoFar, 0.0) * invVox1;
				if (any(voxel < minVox) || any(voxel >= maxVox))
					break;
			} else {
				break;
			}
		}
		int3 worldBrick = voxel >> 2;
		uint3 physBrick = GiWorldBrickToPhys(worldBrick, cascade);
		if ((GiOccupancyMip0.Load(int4(physBrick, 0)) & kGiOccSolidBit) == 0u) {
			GiAdvanceCell(originVox, safeDir, invDir, stepSign, 4, voxel, tVox, dummyAxis);
			continue;
		}
		uint2 mask64 = GiLoadBrick64(GiSolidBricks, physBrick);
		int3 brickMinVox = worldBrick << 2;
		int3 brickMaxVox = brickMinVox + int3(4, 4, 4);
		[loop] for (uint b = 0u; b < 8u; ++b)
		{
			if (GiTestBrick64(mask64, uint3(voxel - brickMinVox)))
				return 0.0;
			GiAdvanceCell(originVox, safeDir, invDir, stepSign, 1, voxel, tVox, dummyAxis);
			if (any(voxel < brickMinVox) || any(voxel >= brickMaxVox) || tVox >= tMaxVox)
				break;
		}
	}
	return 1.0;
}

// Round-3 #12: Spotlight local shadows return 0 for points inside the cone BEFORE the shadow map near plane
// (posLS.z < 0, ~60 u below hanging bulbs). Evaluate unoccluded cone falloff in that air gap so volumetric shafts
// connect cleanly to the lamp without modifying shared LightLimitFixForward.hlsli (keeping all 1,442 Effect shaders fast).
float3 GetVolumetricEffectLightColor(uint lightIndex, LightLimitFix::Light light, float3 viewPosition, float3 worldPosition, float2 screenPosition)
{
	[branch] if (FO4LightLimitFix::HasLocalShadow(light))
	{
		const LightLimitFix::LocalShadowData data = LightLimitFix::LocalShadows[light.localShadowIndex];
		[branch] if (data.Params.y > 0.0 && (uint)data.Params.x == LightLimitFix::LOCAL_SHADOW_TYPE_SPOT)
		{
			const float3 shadowPos = worldPosition + (FrameBuffer::CameraPosAdjust.xyz - data.Origin.xyz);
			float4 posLS = mul(data.ShadowProj, float4(shadowPos, 1.0));
			if (posLS.w > 1e-4) {
				posLS.xyz /= posLS.w;
				if (posLS.z < 0.0 && all(abs(posLS.xy) < 1.0)) {
					const float3 lightDirection = light.positionWS.xyz - worldPosition;
					const float distance = length(lightDirection);
					const float x = saturate(distance * light.invRadius);
					const float attenuation = FO4LightLimitFix::GetAttenuation(light, distance, pow(1.0 - x * x, 2.2));
					const float3 baseColor = FO4LightLimitFix::GetLinearColor(light.color, light.lightFlags) *
					                         (light.fade * FO4LightLimitFix::GetInteriorFakeFillScale(light.lightFlags)) * attenuation;
					const float spotFalloff = saturate(1.0 - pow(length(posLS.xy), data.Params2.x));
					float distanceFade = saturate(dot(viewPosition, viewPosition) / data.Params2.z);
					distanceFade *= distanceFade;
					distanceFade *= distanceFade;
					distanceFade *= distanceFade;
					return baseColor * (data.Params.w * spotFalloff * (1.0 - distanceFade));
				}
			}
		}
	}
	return FO4LightLimitFix::GetEffectLightColor(lightIndex, light, viewPosition, worldPosition, screenPosition);
}

[numthreads(8, 8, 1)] void CS_FroxelInject(uint3 a_id : SV_DispatchThreadID) {
	if (any(a_id >= Dims.xyz))
		return;
	const Atmosphere::Frame f = Atmosphere::MakeFrame(FO4SharedData::AtmosphereData);
	const float unitsToKm = f.unitsToKm;

	// The froxel's center (unjittered) for the history, and the jittered sample for the new estimate.
	const float2 centerUV = (a_id.xy + 0.5) / float2(Dims.xy);
	const float4 centerViewPt = mul(FrameBuffer::CameraProjInverse, float4(centerUV * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.5, 1.0));
	const float3 centerViewDirVS = normalize(centerViewPt.xyz / centerViewPt.w);
	const float3 centerViewDirWS = normalize(FrameBuffer::ViewToWorld(centerViewDirVS, false));
	const float invCosView = rcp(max(abs(centerViewDirVS.z) * 0.90, 0.25));

	// Phase O1-3: Depth-bounds early-out via SharedHiZMax (strictly 1 slice behind farthest visible surface in bilinear footprint).
	const uint hizFlags = asuint(HiZParams.x);
	const bool hasCurrHiZ = (hizFlags & 1u) != 0u;
	const bool hasPrevHiZ = (hizFlags & 2u) != 0u;
	[branch] if (hasCurrHiZ && a_id.z >= 2u)
	{
		const float maxDepthNdc = SampleHiZMax2x2(CurrHiZMax, centerUV * HiZViewport.xy);
		if (maxDepthNdc < 0.9999) {
			const float maxRayKm = SharedData::GetScreenDepth(maxDepthNdc) * unitsToKm * invCosView;
			if (SliceDistance(float(a_id.z) - 1.0) > maxRayKm) {
				OutScattering[a_id] = 0.0;
				return;
			}
		}
	}

	const float centerDistance = SliceDistance(a_id.z + 0.5);
	const float3 centerOffsetKm = centerViewDirWS * centerDistance;

	float4 history = 0.0;
	bool historyValid = false;
	if (Temporal.x > 0.0) {
		// FrameBuffer positions are camera-relative world units; the previous camera sat at the previous adjust.
		const float3 previousOffset = centerOffsetKm / unitsToKm + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz;
		const float4 clip = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(previousOffset, 1.0));
		if (clip.w > 0.0) {
			const float2 previousUV = clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
			const float prevRayKm = sqrt(dot(previousOffset, previousOffset)) * unitsToKm;
			const float w = sqrt(prevRayKm / Placement.x);
			const float3 coord = float3(previousUV, w);
			if (all(coord >= 0.0) && all(coord <= 1.0)) {
				bool prevOccluded = false;
				[branch] if (hasPrevHiZ)
				{
					const float prevMaxNdc = SampleHiZMax2x2(PrevHiZMax, previousUV * HiZViewport.xy);
					if (prevMaxNdc < 0.9999) {
						const float prevMaxKm = SharedData::GetScreenDepth(prevMaxNdc) * unitsToKm * invCosView;
						if (prevRayKm > prevMaxKm)
							prevOccluded = true;
					}
				}
				if (!prevOccluded) {
					history = History.SampleLevel(LutSampler, coord, 0);
					historyValid = true;
				}
			}
		}
	}
	if (Temporal.w > 0.5 && historyValid && ((a_id.x + a_id.y + a_id.z + Dims.w) & 1u)) {
		OutScattering[a_id] = history;
		return;
	}

	const float2 uv = (a_id.xy + 0.5 + Placement.zw) / float2(Dims.xy);
	const float distance = SliceDistance(a_id.z + Placement.y);
	const float3 view = ViewRay(uv);
	const float3 offsetKm = view * distance;
	// The fog's height reference is the camera's world z (Frame.cameraZ); the LUTs' camera altitude is clamped above
	// the ground.
	const float heightKm = f.cameraZ + offsetKm.z;

	// The weather's height fog, broken up by drifting noise. The near veil is spread exactly over this slice's depth.
	// Indoors with InteriorVolumetricOverhaul, respect cell fogNear (veil.y) so heavy cell distance fog ramps in past
	// fogNear rather than washing out foreground corners at 0 m, while keeping a subtle 1.5/km dust floor for light cones.
	const uint interiorFlags = asuint(InteriorParams.x);
	const bool interiorOverhaul = (interiorFlags & 1u) != 0u;
	const float4 veil = f.veil;
	const float sliceStart = SliceDistance(a_id.z), sliceEnd = SliceDistance(a_id.z + 1.0);
	const float veilDensity = veil.x * (saturate((sliceEnd - veil.y) * veil.z) - saturate((sliceStart - veil.y) * veil.z)) / max(sliceEnd - sliceStart, 1e-6);
	float baseFogSigma = f.heightFog.x;
	if (interiorOverhaul && veil.y > 0.001) {
		const float dustFloor = min(baseFogSigma, 1.5);
		const float nearRamp = smoothstep(veil.y * 0.5, veil.y * 1.15, distance);
		baseFogSigma = lerp(dustFloor, baseFogSigma, nearRamp);
	}
	const float hazeDensity = (baseFogSigma + veilDensity) * Atmosphere::FogProfile(f, Atmosphere::FogLayer(f, heightKm));
	// The fog layer's droplets (W3.3 step 4), and how much of them lies above the froxel.
	float dropletDensity;
	const Atmosphere::LayerPoint layer = Atmosphere::FogLayerAt(f, hazeDensity, heightKm, dropletDensity);
	float density = hazeDensity + dropletDensity;
	[branch] if (Temporal.y > 0.0)
	{
		const float3 world = offsetKm + FrameBuffer::CameraPosAdjust.xyz * unitsToKm;
		const float3 p = world * Temporal.z + Wind.xyz;
		const float noise = 0.6 * ValueNoise(p) + 0.3 * ValueNoise(p * 2.03 + 17.1) + 0.1 * ValueNoise(p * 4.1 + 31.7);
		density *= max(lerp(1.0, noise * 2.0, Temporal.y), 0.0);
	}

	float3 light = 0.0;
	[branch] if (density > 0.0)
	{
		const float3 world = offsetKm / unitsToKm;
		float shadow = 1.0;
		[branch] if (Wind.w > 0.5)
		{
			shadow = FO4SunCascadeShadow::SamplePointPCF(world, LutSampler);
		}

		[branch] if (interiorOverhaul)
		{
			// Phase 5 cinematic interior volume: strictly isolated from outdoor sky ambient.
			// 1) Synced skylight volumetric godrays cut by live sun cascades (kUseSkyLighting halls only).
			[branch] if ((interiorFlags & 8u) != 0u)
			{
				const float3 skyDir = normalize(SharedData::DirLightDirection.xyz);
				const float skyCos = dot(view, skyDir);
				light += max(SharedData::DirLightColor.rgb, 0.0) * shadow * Atmosphere::FogPhase(f, 0.0, skyCos) * Atmosphere::PI * InteriorParams.z;
			}
			// 2) Low-frequency indirect room air scattering from live 3-cascade DDGI probes (Chebyshev wall-isolated).
			[branch] if ((interiorFlags & 4u) != 0u)
			{
				const float3 worldAbs = world + FrameBuffer::CameraPosAdjust.xyz;
				const float3 airBounce = GiSampleAirIrradiance(
					worldAbs,
					view,
					FO4SharedData::GIProbeOrigin,
					FO4SharedData::GIProbeSpacingAndIntensity.xyz,
					FO4SharedData::GIParams.z,
					GiBounceAtlas,
					GiVisibilityAtlas,
					GiProbeState,
					LutSampler);
				light += airBounce * FO4SharedData::GIProbeSpacingAndIntensity.w * f.fogAlbedo * InteriorParams.y;
			}
		}
		else
		{
			const Atmosphere::Params p = Atmosphere::MakeParams(FO4SharedData::AtmosphereData);
			const float r = Atmosphere::CameraRadius(p) + offsetKm.z;
			const float3 sunDir = f.skySun;
			const float3 moonDir = f.moonDirection;
			// The sun through the clouds' shadow map (light-space Beer Shadow Map under volumetric clouds, else the 2D
			// cloud-layer fallback map), past it through the cloud deck's mean; the moon through the deck.
			const float deckShare = Atmosphere::DeckShareAt(f);
			const float deckSun = Atmosphere::DeckShadow(f, heightKm, f.deckSun.x);
			const float atmShadowStrength = Atmosphere::AtmosphereCloudShadowStrength(f.cloudShadowStrength, deckShare);
			float cloudTau = 0.0;
			const float clouds = BsmUp.w > 0.5 ? Atmosphere::BeerCloudShadow(BeerShadowMap, LutSampler, BsmAnchor, BsmRight, BsmUp, BsmLight,
													 atmShadowStrength, offsetKm, deckSun, cloudTau) :
			                                     Atmosphere::CloudShadow(CloudShadowMap, LutSampler, f.cloudMap, f.cloudShadowStrength, world,
													 FrameBuffer::CameraPosAdjust.xy, sunDir, deckSun);
			const float cloudDiffuse = BsmUp.w > 0.5 ? Atmosphere::CloudDiffuseTransmission(cloudTau, f.cloudShadowStrength, deckShare) : 0.0;
			const float3 ambient = Atmosphere::SkyLight(f, AmbientTexture, heightKm, view, Atmosphere::FogScattering(f, layer.droplets).y);
			const float3 physical = Atmosphere::FogLight(f, view, Atmosphere::SunTransmittance(TransmittanceLut, LutSampler, p, r, sunDir.z),
				Atmosphere::SunTransmittance(TransmittanceLut, LutSampler, p, r, moonDir.z), clouds, Atmosphere::DeckShadow(f, heightKm, f.deckMoon.x), shadow, ambient, layer,
				p.groundAlbedo, cloudDiffuse, Atmosphere::HazeSpectralTint(p));
			// The kept weathers' authored share is the consumers' (with the stock fog color at each site); the volume keeps
			// the physical share and the local lights.
			light = physical * (1.0 - f.authoredShare);
		}

		// Lamps and fires: the froxel's cluster, each light's color at the point (attenuation, cone, local shadow).
		[branch] if (LocalLights.x > 0.5)
		{
			const float3 viewPosition = FrameBuffer::WorldToView(world);
			const bool useVoxelOcc = interiorOverhaul && ((interiorFlags & 2u) != 0u);
			const bool excludeFakeFill = interiorOverhaul && ((asuint(FO4SharedData::GIParams.w) & 64u) != 0u);
			const float3 worldAbs = world + FrameBuffer::CameraPosAdjust.xyz;
			uint lightOffset, lightCount;
			float3 local = 0.0;
			if (FO4LightLimitFix::GetClusterLights(viewPosition, lightOffset, lightCount)) {
				[loop] for (uint i = 0; i < min(lightCount, 32u); ++i)
				{
					const uint index = LightLimitFix::lightList[lightOffset + i];
					const LightLimitFix::Light lamp = LightLimitFix::lights[index];
					// Shadow casters without a local shadow still light the fog (unshadowed).
					if (LightLimitFix::IsLightIgnored(lamp))
						continue;
					// Exclude decoupled vanilla NonSpec fake-bounce fill bulbs (including XEMI NonSpec bounce fillers)
					// so mid-air fill lights never flood dark interior rooms with glowing volumetric fog orbs.
					if (excludeFakeFill && (lamp.lightFlags & (FO4LightLimitFix::kLightFlagFakeFill | FO4LightLimitFix::kLightFlagNonSpecular)) != 0u)
						continue;
					const float3 deltaL = lamp.positionWS.xyz - world;
					const float distL = length(deltaL);
					const float3 toLight = deltaL / max(distL, 1e-5);
					float3 color = GetVolumetricEffectLightColor(index, lamp, viewPosition, world, uv * Dims.xy * LocalLights.w);
					// Phase 5 anti-wall-leak occlusion: hardware LocalShadowMaps already cut shadowed lights; unshadowed
					// interior lamps above visible scattering threshold test our 0.15/0.30 m GI brickmap to block cross-wall fog glow.
					[branch] if (useVoxelOcc && !FO4LightLimitFix::HasLocalShadow(lamp) && max(color.x, max(color.y, color.z)) > 1e-3)
						color *= TraceFroxelVoxelVisibility(worldAbs, toLight, distL);
					// Near-field local lights use the Delta-Eddington peak-free phase (FogModel.hlsli FogLocalPhase) so the
					// narrow f = g^2 forward diffraction peak of rain droplets / Mie haze does not double-count direct lamp
					// light as a blinding 20x volumetric fireball along the camera-to-lamp ray.
					const float cosine = dot(view, toLight);
					local += max(color, 0.0) * Atmosphere::FogLocalPhase(f, layer.droplets, cosine);
				}
			}
			const float3 localTint = SharedData::InInterior ? 1.0 : Atmosphere::HazeSpectralTint(Atmosphere::MakeParams(FO4SharedData::AtmosphereData));
			light += local * Atmosphere::PI * LocalLights.y * localTint;
		}
	}
	const float4 current = float4(light * density, density);
	OutScattering[a_id] = historyValid ? lerp(current, history, Temporal.x) : current;
}

	// Front to back along each column: in-scattered radiance (FO4 units) and transmittance up to each slice's end.
	// Analytic lightning single-scattering is added here (non-temporal!) using the already-smoothed slice extinction
	// Scattering.a so flashes hit full brightness on frame 1 and leave zero post-flash temporal ghosting (W6.1).
	[numthreads(8, 8, 1)] void CS_FroxelIntegrate(uint2 a_id : SV_DispatchThreadID)
{
	if (any(a_id >= Dims.xy))
		return;
	const float4 lightningPos = FO4SharedData::WeatherLightningPos;
	const float4 lightningLight = FO4SharedData::WeatherLightningLight;
	const bool hasLightning = lightningLight.w > 0.0 && lightningPos.w > 0.0;
	Atmosphere::Frame f = (Atmosphere::Frame)0;
	float3 view = float3(0.0, 1.0, 0.0);
	[branch] if (hasLightning)
	{
		f = Atmosphere::MakeFrame(FO4SharedData::AtmosphereData);
		view = ViewRay((a_id + 0.5) / float2(Dims.xy));
	}
	float3 luminance = 0.0;
	float transmittance = 1.0;
	float previous = 0.0;
	for (uint k = 0; k < Dims.z; ++k) {
		const float next = SliceDistance(k + 1.0);
		const float dt = next - previous;
		const float dMid = 0.5 * (previous + next);
		previous = next;
		const float4 scattering = Scattering.Load(int4(a_id, k, 0));
		if (scattering.a <= 1e-6 && !hasLightning) {
			OutIntegrated[uint3(a_id, k)] = float4(luminance, transmittance);
			continue;
		}
		float3 scatRgb = scattering.rgb;
		[branch] if (hasLightning && scattering.a > 1e-5)
		{
			const float3 pRel = view * dMid;
			const float3 toBolt = lightningPos.xyz - pRel;
			const float dist2 = dot(toBolt, toBolt);
			const float boltCos = dot(view, toBolt * rsqrt(max(dist2, 1e-6)));
			const float boltAlt = max(f.cameraZ, 0.0) + lightningPos.z;
			// Photons from an in-cloud discharge exit the cloud base diffusely (multiple-scattered through tau >> 1)
			// across a broad canopy rather than as a collimated forward spotlight cone (avoids a circular fog orb).
			const float inCloud = smoothstep(f.deckBottom - 0.1, f.deckBottom + 0.2, boltAlt);
			const float deckAtt = lerp(1.0, lerp(1.0, f.deckSkyTransmittance, Atmosphere::DeckShareAt(f)), inCloud);
			const float airRadius = lerp(lightningPos.w, max(lightningPos.w, 2.5), inCloud);
			const float att = deckAtt / (dist2 + airRadius * airRadius);
			const float droplets = (pRel.z < f.fogLayer.y && f.fogLayer.x > 0.0) ? saturate(f.fogLayer.x / scattering.a) : 0.0;
			const float phase = lerp(Atmosphere::FogPhase(f, droplets, boltCos), 0.25 / Atmosphere::PI, inCloud);
			scatRgb += lightningLight.rgb * att * phase * Atmosphere::PI * scattering.a;
		}
		const float extinction = max(scattering.a, 1e-6);
		const float step = exp(-extinction * dt);
		luminance += transmittance * (scatRgb - scatRgb * step) / extinction;
		transmittance *= step;
		OutIntegrated[uint3(a_id, k)] = float4(luminance, transmittance);
	}
}
