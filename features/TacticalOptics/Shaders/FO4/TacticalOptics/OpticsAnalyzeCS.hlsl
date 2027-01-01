// FO4 Tactical Optics - Render-Resolution Physical Analysis (NV1 Low-Light NVG + NV2 LWIR Thermal).
// Runs in PreImagespace (HookPriority::Late) at exact active render resolution (activeW x activeH) so
// linear HDR kMain, CanonicalDepth, raw kMain depth, GBuffer Normal/Material/Env/Emissive, and PostProcessing
// Adaptation/Bloom align 1:1 under native TAA, built-in DLSS/FSR, and Upscaling Custom.

#ifdef COPY_STENCIL_CS
Texture2D<uint2> TexRawMainStencil : register(t0);
RWTexture2D<uint> OutStencil : register(u0);

// Full-resolution snapshot of FO4 DeferredPrePass kMain stencil (bit 7 = 0x80 marks dynamic actors/creatures/robots)
// captured before DeferredLights clears kMain stencil.
[numthreads(8, 8, 1)] void CS_CopyStencil(uint2 a_tid : SV_DispatchThreadID) {
	uint dstW, dstH;
	OutStencil.GetDimensions(dstW, dstH);
	if (a_tid.x >= dstW || a_tid.y >= dstH)
		return;
	OutStencil[a_tid] = TexRawMainStencil.Load(int3(a_tid, 0)).y & 0xFFu;
}
#else
#	include "Common/Color.hlsli"
#	include "Common/FrameBuffer.hlsli"
#	include "Common/SharedData.hlsli"
#	include "FO4/Depth.hlsli"
#	include "FO4/GBuffer.hlsli"

struct ThermalCapsule
{
	float3 P0;
	float Radius;
	float3 P1;
	float Temperature;  // >0 warm organic/open surface, <0 metal/power-armor insulated shell (-temp)
};

cbuffer TacticalOpticsAnalyzeCB : register(b1)
{
	uint2 ActiveSize;
	uint Mode;
	uint CapsuleCount;

	float NvgGainLinear;
	float NvgAutoGate;
	float NvgBloom;
	float NvgIrIlluminator;

	float ThermalSensitivity;
	float ThermalContrast;
	float AmbientTemp;
	float DaylightFactor;

	uint HasAdaptation;
	uint HasBloom;
	uint IsInterior;
	float SunElevation;
};

Texture2D<float4> TexScene : register(t0);
Texture2D<float> TexCanonicalDepth : register(t1);
Texture2D<float> TexRawDepth : register(t2);
Texture2D<float2> TexGBufferNormal : register(t3);
Texture2D<float4> TexGBufferMaterial : register(t4);
Texture2D<float4> TexGBufferEnv : register(t5);
Texture2D<float4> TexGBufferEmissive : register(t6);
StructuredBuffer<float> AdaptationBuffer : register(t7);
Texture2D<float4> TexBloom : register(t8);
StructuredBuffer<ThermalCapsule> ThermalCapsules : register(t9);
Texture2D<uint> TexPrepassStencil : register(t10);

SamplerState LinearSampler : register(s0);

// Output signal (R16G16B16A16_FLOAT):
//   R = Gen 3+ photocathode linear luminance signal
//   G = Physical LWIR relative temperature [0..1]
//   B = Hot-target thermal mask [0..1] (for ENVG-B Fusion core & outline)
//   A = World mask (0.0 on Pip-Boy screen materialClass == 4, 1.0 on world)
RWTexture2D<float4> OutSignal : register(u0);

static const uint kModeNvgGreen = 1u;
static const uint kModeNvgWhite = 2u;
static const uint kModeThermalWhiteHot = 3u;
static const uint kModeThermalBlackHot = 4u;
static const uint kModeThermalIronbow = 5u;
static const uint kModeEnvgFusion = 6u;

static const float kUnitsPerMeter = 70.0;

float DistToSegment(float3 a_p, float3 a_a, float3 a_b, out float3 a_closest)
{
	const float3 ab = a_b - a_a;
	const float abLenSq = dot(ab, ab);
	const float t = abLenSq > 1e-4 ? saturate(dot(a_p - a_a, ab) / abLenSq) : 0.0;
	a_closest = a_a + ab * t;
	return length(a_p - a_closest);
}

float3 ReconstructViewPos(float2 a_uvNorm, float a_canonicalDepth)
{
	const float2 ndc = a_uvNorm * float2(2.0, -2.0) + float2(-1.0, 1.0);
	const float4 view = mul(FrameBuffer::CameraProjInverse, float4(ndc, a_canonicalDepth, 1.0));
	return view.xyz / max(abs(view.w), 1e-6);
}

[numthreads(8, 8, 1)] void CS_OpticsAnalyze(uint2 a_tid : SV_DispatchThreadID) {
	if (any(a_tid >= ActiveSize))
		return;

	const float2 uvNorm = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition((float2(a_tid) + 0.5) * SharedData::BufferDim.zw);
	const float2 uvActive = (float2(a_tid) + 0.5) / float2(ActiveSize);
	const float3 hdrScene = max(TexScene.Load(int3(a_tid, 0)).rgb, 0.0);
	const float canonicalDepth = TexCanonicalDepth.Load(int3(a_tid, 0));
	const float rawDepth = TexRawDepth.Load(int3(a_tid, 0));
	const float4 matSample = TexGBufferMaterial.Load(int3(a_tid, 0));
	const float matClass = matSample.w * 255.0;

	// Pip-Boy screen (class 4) passes through crisp and unmodified.
	const bool isPipboy = abs(matClass - 4.0) < 0.35;
	if (isPipboy) {
		OutSignal[a_tid] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	const bool isSky = canonicalDepth >= 0.999995;
	const bool isFirstPerson = FO4Depth::IsFirstPerson(rawDepth);
	const bool isSkin = abs(matClass - 5.0) < 0.35;
	const bool isHair = abs(matClass - 1.0) < 0.35;
	const bool isEye = abs(matClass - 254.0) < 0.35;
	const bool isFoliage = abs(matClass - 253.0) < 0.35;
	const bool isWater = (matClass >= 1.65 && matClass <= 3.35);
	const bool isPbr = (matClass >= 239.5 && matClass <= 243.5);

	const float3 viewPos = isSky ? float3(0.0, 0.0, 10000.0) : ReconstructViewPos(uvNorm, canonicalDepth);
	const float3 worldPosRel = isSky ? normalize(FrameBuffer::ViewToWorld(ReconstructViewPos(uvNorm, 0.999), false)) :
	                                   mul(FrameBuffer::CameraViewInverse, float4(viewPos, 1.0)).xyz;
	const float3 viewDirVS = normalize(viewPos);
	const float3 viewDirWS = isSky ? worldPosRel : normalize(worldPosRel);
	const float distMeters = isSky ? 1000.0 : (length(viewPos) / kUnitsPerMeter);

	// Pitfall #1: FO4 native G-Buffer normal is Sphere-Map XY (NOT Skyrim octahedral).
	const float2 encNormal = TexGBufferNormal.Load(int3(a_tid, 0));
	const float3 normalVS = isSky ? -viewDirVS : normalize(FO4GBuffer::DecodeViewNormal(encNormal));
	const float3 normalWS = normalize(FrameBuffer::ViewToWorld(normalVS, false));
	const float NdotV = saturate(dot(normalVS, -viewDirVS));

	// ---- NV1: Gen 3+ GaAs Photocathode Low-Light Signal ----
	float nvgSignal = 0.0;
	const bool needNvg = (Mode == kModeNvgGreen || Mode == kModeNvgWhite || Mode == kModeEnvgFusion);
	if (needNvg) {
		// GaAs photocathode spectral response (600-900 nm slightly favors red/NIR reflectance).
		float photoLuma = dot(hdrScene, float3(0.32, 0.56, 0.12));

		// Automatic Brightness Control (Auto-Gating) driven by GPU luminance adaptation buffer.
		// Calibrated so moonlit/dark nights lift clearly above naked-eye visibility while bright lamps/daylight gate down cleanly.
		const float adapted = HasAdaptation != 0u ? clamp(AdaptationBuffer[0], 2e-4, 4.0) : 0.025;
		const float targetAutoGain = clamp(1.15 / max(adapted, 2e-4), 1.8, NvgGainLinear * 1.65);
		const float effGain = lerp(NvgGainLinear, targetAutoGain, NvgAutoGate);

		// Coaxial short-range IR illuminator (only visible through NVG; Lambertian + inverse-square + beam cone).
		float irBounce = 0.0;
		if (NvgIrIlluminator > 0.001 && !isSky && distMeters < 35.0) {
			const float2 centered = (uvNorm - 0.5) * float2(1.55, 1.0);
			const float cone = smoothstep(0.72, 0.06, length(centered));
			const float atten = rcp(1.0 + 0.042 * distMeters * distMeters) * smoothstep(35.0, 15.0, distMeters);
			const float facing = lerp(0.30, 1.0, NdotV);
			const float irReflectance = isFoliage ? 0.62 : (isSkin ? 0.52 : 0.38);
			irBounce = NvgIrIlluminator * cone * atten * facing * irReflectance * 0.72;
		}

		// High-intensity photocathode blooming halo from PostProcessing's Jimenez bloom pyramid.
		float tubeHalo = 0.0;
		if (HasBloom != 0u && NvgBloom > 0.001) {
			const float3 bloomCol = max(TexBloom.SampleLevel(LinearSampler, uvActive, 0).rgb, 0.0);
			const float bloomLuma = dot(bloomCol, float3(0.32, 0.56, 0.12));
			tubeHalo = bloomLuma * effGain * 0.28 * NvgBloom;
		}

		// Gen 3+ photocathode response: luminous dark-shadow amplification with smooth highlight shoulder compression.
		const float exposed = photoLuma * effGain + irBounce + tubeHalo;
		const float compressed = exposed / (exposed + 0.42);
		nvgSignal = saturate(pow(max(compressed, 1e-6), 0.62));
	}

	// ---- NV2: Physical LWIR Thermal Field (8-14 um) ----
	float thermalTemp = 0.0;
	float hotTargetMask = 0.0;
	const bool needThermal = (Mode == kModeThermalWhiteHot || Mode == kModeThermalBlackHot || Mode == kModeThermalIronbow || Mode == kModeEnvgFusion);
	if (needThermal) {
		const float4 envSample = TexGBufferEnv.Load(int3(a_tid, 0));
		const float3 emissiveSample = max(TexGBufferEmissive.Load(int3(a_tid, 0)).rgb, 0.0);
		const float hdrLuma = Color::RGBToLuminance(hdrScene);

		if (isSky) {
			// Clear LWIR zenith sky is radiatively very cold (~-30 C); horizon atmospheric water vapor is warmer.
			const float elev = saturate(viewDirWS.z);
			thermalTemp = lerp(0.15, 0.02, pow(elev, 0.45));
			if (IsInterior == 0u && DaylightFactor > 0.05) {
				const float sunAlign = saturate(dot(viewDirWS, normalize(SharedData::DirLightDirection.xyz)));
				thermalTemp += pow(sunAlign, 96.0) * 0.70 * DaylightFactor;
			}
		} else {
			const float metallic = isPbr ? saturate(matSample.y) : 0.0;
			const float roughness = isPbr ? saturate(matSample.x) : saturate(1.0 - matSample.x);
			const float materialAO = isPbr ? saturate(matSample.z) : 1.0;
			const float wetMask = saturate(envSample.w);

			// 1. Ambient LWIR temperature with physical sky-view radiative cooling & micro-emissivity structure.
			//    Outdoors at night, upward-facing rooftops/roads radiate heat to cold zenith sky while sheltered
			//    vertical walls, overhangs, and carport ceilings retain noticeably more warmth.
			float skyCooling = 0.0;
			if (IsInterior == 0u) {
				const float nightFactor = 1.0 - DaylightFactor;
				skyCooling = lerp(0.045, -0.055, saturate(normalWS.z * 0.65 + 0.35)) * nightFactor;
			}
			const float emissivityMicro = (roughness - 0.5) * 0.05 + (NdotV - 0.5) * 0.075 + (materialAO - 0.8) * 0.055;
			float temp = AmbientTemp + 0.03 + skyCooling + emissivityMicro;

			// 2. Outdoor solar surface warming (sunlit faces warmer than shaded faces; radiance confirms sunlit vs shadow).
			if (IsInterior == 0u && DaylightFactor > 0.02) {
				const float3 sunDir = normalize(SharedData::DirLightDirection.xyz);
				const float sunFacing = saturate(dot(normalWS, sunDir));
				const float sunlitProxy = saturate(hdrLuma * 2.2);
				temp += sunFacing * sunlitProxy * 0.18 * DaylightFactor;
			}

			// 3. Evaporative & water cooling (rivers, puddles, rain-soaked roads, transpiring leaves read cooler in LWIR).
			if (isWater) {
				temp = min(temp, 0.09);
			} else {
				temp -= wetMask * 0.085;
			}
			if (isFoliage) {
				temp -= 0.065;
			}

			// 4. Kirchhoff's law in LWIR: polished metals have low emissivity and reflect cold zenith sky.
			if (metallic > 0.25) {
				const float3 reflWS = reflect(viewDirWS, normalWS);
				const float reflCold = lerp(0.16, 0.03, saturate(reflWS.z));
				temp = lerp(temp, reflCold, saturate((metallic - 0.25) * 0.72));
			}

			// 5. Radiant hot sources: fires, explosions, muzzle flashes, glowing lamps, warm lamp-heated fixtures.
			const float emissiveLuma = Color::RGBToLuminance(emissiveSample);
			const float emissiveHeat = saturate(log2(1.0 + emissiveLuma * 8.0) * 0.44);
			// Night/interior bright HDR lights (lanterns, bulbs, fires) vs daytime sunlit surfaces.
			const float brightThreshold = (IsInterior == 0u && DaylightFactor > 0.15) ? 1.55 : 0.10;
			const float radiantSpike = saturate((hdrLuma - brightThreshold) / max(brightThreshold * 2.6, 0.30));
			// Subtle radiative/conductive warmth on surfaces right next to warm night/interior lamps.
			const float nearLampWarmth = (IsInterior != 0u || DaylightFactor < 0.15) ? saturate((hdrLuma - 0.035) * 1.6) * 0.16 : 0.0;
			temp += nearLampWarmth;

			const float radiantHeat = max(emissiveHeat, radiantSpike * 0.94);
			if (radiantHeat > 0.01) {
				temp = max(temp, lerp(0.48, 1.00, radiantHeat));
				hotTargetMask = max(hotTargetMask, saturate(radiantHeat * 1.15));
			}

			// 6. Live 3D depth-occluded actor / creature / robot / turret thermal signatures.
			uint stencilW = 0u, stencilH = 0u;
			TexPrepassStencil.GetDimensions(stencilW, stencilH);
			const bool hasStencil = (stencilW > 0u && stencilH > 0u);
			const uint prepassStencil = hasStencil ? TexPrepassStencil.Load(int3(a_tid, 0)) : 0u;
			// Hardware FO4 DeferredPrePass bit 7 (0x80) tags every dynamic actor/creature/robot pixel exactly
			// (skin, horns, claws, jaw, dorsal crest, tail, gear) and is strictly 0 on ground, roads, and buildings.
			const bool isActorStencil = hasStencil && !isFirstPerson && !isWater && !isFoliage && ((prepassStencil & 0x80u) != 0u);

			float entityHeat = 0.0;
			if (isFirstPerson) {
				// First-person player hands glow warm; weapon steel stays cool ambient unless emissive/muzzle-hot.
				if (isSkin) {
					entityHeat = 0.88;
				}
			} else if (CapsuleCount > 0u && !isFoliage && !isWater) {
				const uint count = min(CapsuleCount, 256u);
				for (uint i = 0u; i < count; ++i) {
					const ThermalCapsule cap = ThermalCapsules[i];
					float3 closestAxis = cap.P0;
					const float d = DistToSegment(worldPosRel, cap.P0, cap.P1, closestAxis);
					// For hardware-tagged actor pixels (0x80 stencil), use a generous association envelope with smooth
					// asymptotic conduction cooling (never dropping to background cold!) so horns, claws, toes, jaws,
					// and dorsal crests glow naturally warm without any circular cutoff; non-actor pixels keep tight
					// 1.14x ground-rejected capsules so pavement stays 100% cold.
					const float outerR = isActorStencil ? max(cap.Radius * 5.0, 140.0) : (cap.Radius * 1.14);
					if (d < outerR) {
						float hit = 0.0;
						float extCool = 1.0;
						if (isActorStencil) {
							// Physical thermal conduction decay from warm core toward keratin horns, claws, toes & crests:
							// cools smoothly toward 62% of core body delta above ambient with zero circular step edge.
							const float excessR = max(d - cap.Radius * 0.85, 0.0) / max(cap.Radius * 1.35, 14.0);
							extCool = lerp(0.62, 1.0, exp(-excessR * 0.55));
							// Gentle fade only near the far association horizon (never inside the creature's own silhouette).
							hit = smoothstep(outerR, outerR * 0.78, d);
						} else {
							// Geometric ground-exclusion invariant: flat horizontal ground/road/floor pixels
							// cutting strictly below a capsule's lowest bone endpoint cannot be the capsule's own
							// exterior surface.
							const float minCapZ = min(cap.P0.z, cap.P1.z);
							const float belowBottomFrac = (minCapZ - worldPosRel.z) / max(cap.Radius, 1.0);
							const float groundReject = 1.0 - smoothstep(0.86, 0.95, normalWS.z) * smoothstep(0.12, 0.42, belowBottomFrac);
							hit = smoothstep(outerR, cap.Radius * 0.86, d) * groundReject;
						}
						if (hit <= 1e-4)
							continue;
						const bool insulatedShell = cap.Temperature < 0.0;
						const float capTemp = abs(cap.Temperature);

						// Modulate by surface material: bare skin hottest, cloth warm with 3D fold shading, metal/PA insulated.
						float matScale = 0.86;
						if (isSkin || isEye)
							matScale = 1.00;
						else if (isHair)
							matScale = 0.72;
						else if (insulatedShell || metallic > 0.45)
							matScale = 0.54;

						// Realistic 3D thermal limb-darkening / cloth fold shading so actors never look like flat paper cutouts.
						const float volumeShade = lerp(0.86, 1.04, pow(NdotV, 0.50));
						const float localTemp = AmbientTemp + (capTemp - AmbientTemp) * matScale * volumeShade * extCool;
						entityHeat = max(entityHeat, isActorStencil ? lerp(AmbientTemp, localTemp, hit) : (localTemp * hit));
					}
				}
			}

			// Guarantee any un-capsuled close bare skin (e.g., scripted dialogue NPC) still radiates warm body heat.
			if (isSkin && !isFirstPerson && entityHeat < 0.65) {
				entityHeat = max(entityHeat, 0.78 * lerp(0.86, 1.02, NdotV));
			}

			if (entityHeat > temp) {
				const float delta = entityHeat - temp;
				temp = entityHeat;
				hotTargetMask = max(hotTargetMask, saturate(delta * 2.4));
			}

			// Apply user thermal sensitivity & contrast around ambient pivot.
			const float centered = (temp - AmbientTemp) * ThermalContrast * ThermalSensitivity + AmbientTemp * ThermalSensitivity;
			// Gentle distance atmospheric LWIR attenuation past 80 m.
			const float atmoAtten = lerp(1.0, 0.82, saturate((distMeters - 80.0) / 180.0));
			thermalTemp = saturate(lerp(AmbientTemp, centered, atmoAtten));
		}
	}

	OutSignal[a_tid] = float4(nvgSignal, thermalTemp, saturate(hotTargetMask), 1.0);
}
#endif
